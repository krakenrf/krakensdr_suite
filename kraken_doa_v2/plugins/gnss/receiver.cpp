// The GPS receiver: rings, tracking, bit / frame sync, acquisition scheduling
// (receiver.hpp)

#include "receiver.hpp"
#include "linalg.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace gnss {

namespace {

constexpr double CN0_LOCK = 25.0;      // dB-Hz: under this for LOSS_MS = lost
constexpr double LOSS_MS = 1500;
constexpr double PULL_IN_MS = 300;     // FLL alone, then the PLL
constexpr double PULL_IN_MAX_MS = 2500;
constexpr int CN0_WIN = 100;           // epochs per C/N0 estimate
constexpr size_t MAX_BITS = 1500;
constexpr double ACQ_MAX_AGE_S = 0.8;  // a collected block is searched for at most this long
constexpr double SECOND_EVERY_MS = 2500;
constexpr int NOISE_PRN = 36;          // a code nobody sends (IS-GPS-200: 33-37 reserved): the noise correlator

void make_ext(const std::array<float, CODE_LEN>& code, std::vector<float>& ext) {
    ext.resize(CODE_LEN + 3);
    ext[0] = code[CODE_LEN - 1];
    for (int i = 0; i < CODE_LEN; i++) ext[static_cast<size_t>(i) + 1] = code[static_cast<size_t>(i)];
    ext[CODE_LEN + 1] = code[0];
    ext[CODE_LEN + 2] = code[1];
}

double wrap_mod(double x, double m) {
    x = std::fmod(x, m);
    return x < 0 ? x + m : x;
}

}  // namespace

Receiver::Receiver() { reset(); }

void Receiver::reset() {
    ch.assign(MAX_CH, Channel{});
    iu = IonoUtc{};
    eph_store_.clear();
    clock_hz = NAN;
    bad_.clear();
    acq_k_ = acq_want_ = 0;
    acq_list_.clear();
    acq_i_ = 0;
    acq_pass_ = 0;
    pass0_next_ = 1;
    shallow_ms_ = -1e18;
    loss_ms_.clear();
    acq_active_ = false;
    acq_credit_ = 0;
    acq_credit_end_ = end_;
    acq_next_pass_ms_ = 0;
    retry_at_.assign(80, 0);
    second_prn_ = -1;
    second_next_ms_ = 0;
    seconds.clear();
    reacq_.clear();
    acq_stats = AcqStats{};
}

bool Receiver::tracked(int prn) const {
    for (const auto& c : ch)
        if (c.st != ChState::IDLE && c.prn == prn) return true;
    return false;
}

void Receiver::push(const cf* const* x, int m, size_t n, bool cal) {
    if (m != m_) {
        m_ = std::clamp(m, 1, MAX_ANT);
        ant_.clear();
        if (m_ >= 2) ant_.resize(static_cast<size_t>(m_));
        weights_.clear();
        racc_.clear();
        rcov_.clear();
        rcnt_ = 0;
        excess_ = 0;
        coh_jn_db_ = -99;
        for (auto& c : ch) c.cap_left = 0;
    }
    // narrowband interference: notched out of every antenna with the same
    // filter (the satellites' phases across the array stay as they were)
    const cf* xs[MAX_ANT];
    for (int k = 0; k < m_; k++) xs[k] = x[k];
    if (!notch_.empty()) {
        for (int k = 0; k < m_; k++) {
            std::vector<cf>& b = nb_[k];
            b.assign(x[k], x[k] + n);
            for (auto& nt : notch_) {
                cf xp = nt.xp[k], yp = nt.yp[k];
                const cf rot = nt.rot, rr = nt.rot * nt.r;
                for (size_t i = 0; i < n; i++) {
                    const cf v = b[i];
                    const cf y = v - cmul(rot, xp) + cmul(rr, yp);
                    xp = v;
                    yp = y;
                    b[i] = y;
                }
                nt.xp[k] = xp;
                nt.yp[k] = yp;
            }
            xs[k] = b.data();
        }
    }
    // the antennas' covariance (every 8th sample): interference above the
    // noise, the power-inversion weights, the captures' noise correction
    if (!cal && m_ >= 2) {
        if (racc_.size() != static_cast<size_t>(m_ * m_)) {
            racc_.assign(static_cast<size_t>(m_ * m_), 0.0);
            rcnt_ = 0;
        }
        for (size_t i = (8 - (end_ & 7)) & 7; i < n; i += 8) {
            for (int a = 0; a < m_; a++) {
                const cf va = xs[a][i];
                for (int b = a; b < m_; b++) {
                    const cf vb = xs[b][i];
                    racc_[static_cast<size_t>(a * m_ + b)] +=
                        cd(va.real() * vb.real() + va.imag() * vb.imag(), va.imag() * vb.real() - va.real() * vb.imag());
                }
            }
            rcnt_++;
        }
        if (rcnt_ >= 0.25 * FS / 8) cov_update();
    }
    const bool pi = m_ >= 2 && static_cast<int>(weights_.size()) == m_;
    cf w[MAX_ANT];
    if (pi)
        for (int k = 0; k < m_; k++) w[k] = std::conj(weights_[static_cast<size_t>(k)]);
    for (size_t i = 0; i < n; i++) {
        const size_t p = static_cast<size_t>((end_ + i) & Ring::MASK);
        cf y;
        if (pi) {
            y = 0;
            for (int k = 0; k < m_; k++) y += cmul(w[k], xs[k][i]);
        } else {
            y = xs[0][i];
        }
        trk_.b[p] = y;
    }
    if (m_ >= 2)
        for (int k = 0; k < m_; k++) {
            Ring& r = ant_[static_cast<size_t>(k)];
            for (size_t i = 0; i < n; i++) r.b[static_cast<size_t>((end_ + i) & Ring::MASK)] = xs[k][i];
        }
    if (cal) {
        if (!bad_.empty() && bad_.back().second == end_) bad_.back().second = end_ + n;
        else bad_.push_back({end_, end_ + n});
    }
    while (!bad_.empty() && bad_.front().second + Ring::SZ < end_) bad_.pop_front();
    // acquisition block collection (calibration noise restarts it)
    if (acq_want_ > 0 && acq_k_ < acq_want_) {
        if (cal) {
            acq_k_ = 0;
            acq_buf_.clear();
        } else {
            if (acq_buf_.empty()) acq_t0_ = end_;
            const size_t want = static_cast<size_t>(acq_want_) * NS;
            const size_t take = std::min(n, want - acq_buf_.size());
            for (size_t i = 0; i < take; i++) acq_buf_.push_back(trk_.b[static_cast<size_t>((end_ + i) & Ring::MASK)]);
            acq_k_ = static_cast<int>(acq_buf_.size() / NS);
        }
    }
    end_ += n;
}

void Receiver::cov_update() {
    const int m = m_;
    std::vector<cd> R(static_cast<size_t>(m * m));
    for (int a = 0; a < m; a++)
        for (int b = a; b < m; b++) {
            const cd v = racc_[static_cast<size_t>(a * m + b)] / std::max(1.0, rcnt_);
            R[static_cast<size_t>(a * m + b)] = v;
            R[static_cast<size_t>(b * m + a)] = std::conj(v);
        }
    std::fill(racc_.begin(), racc_.end(), cd(0));
    rcnt_ = 0;
    if (rcov_.size() != R.size()) rcov_ = R;
    else
        for (size_t i = 0; i < R.size(); i++) rcov_[i] = 0.5 * rcov_[i] + 0.5 * R[i];
    std::vector<double> lam;
    std::vector<cd> V;
    herm_eig(rcov_, m, &lam, &V);
    double noise = 0;
    const int nn = m >= 3 ? m - 1 : 1;
    for (int i = 0; i < nn; i++) noise += lam[static_cast<size_t>(i)];
    noise /= nn;
    if (m >= 3 && lam[static_cast<size_t>(m - 2)] > 1.3 * lam[0]) noise = lam[0];   // more than one source
    noise_ = std::max(noise, 1e-30);
    double tr = 0;
    for (int i = 0; i < m; i++) tr += rcov_[static_cast<size_t>(i * m + i)].real();
    excess_ = std::max(0.0, tr / m - noise_);
    coh_jn_db_ = 10 * std::log10(std::max(1e-6, (lam[static_cast<size_t>(m - 1)] - noise_) / (m * noise_)));
    // power inversion: on above +3 dB coherent J/N for 0.5 s, off under -3 dB for 2 s
    if (coh_jn_db_ > 3) {
        pi_on_ += 0.25;
        pi_off_ = 0;
    } else if (coh_jn_db_ < -3) {
        pi_off_ += 0.25;
        pi_on_ = 0;
    }
    // (on after 1 s: a narrowband line is notched within ~0.5 s and needs no null)
    const bool want = anti_jam && (weights_.empty() ? pi_on_ >= 1.0 : pi_off_ < 2);
    if (want) {
        std::vector<cd> Rl = rcov_;
        for (int i = 0; i < m; i++) Rl[static_cast<size_t>(i * m + i)] += 0.1 * noise_;
        std::vector<cd> e0(static_cast<size_t>(m), 0.0), w;
        e0[0] = 1;
        if (herm_solve(Rl, m, e0, &w) && std::abs(w[0]) > 0) {
            if (weights_.empty()) {
                char b[128];
                snprintf(b, sizeof b, "Anti-jam on: the array nulls the interference (J/N %+.1f dB)", coh_jn_db_);
                notes.push_back(b);
            }
            const cd s0 = w[0];
            weights_.resize(static_cast<size_t>(m));
            for (int i = 0; i < m; i++) {
                const cd v = w[static_cast<size_t>(i)] / s0;   // antenna 0's gain and phase kept
                weights_[static_cast<size_t>(i)] = cf(static_cast<float>(v.real()), static_cast<float>(v.imag()));
            }
        }
    } else if (!weights_.empty()) {
        weights_.clear();
        notes.push_back("Anti-jam off (no interference above the noise)");
    }
}

void Receiver::set_notches(const std::vector<double>& f) {
    std::vector<NotchSt> keep;
    for (double fz : f) {
        bool found = false;
        for (auto& nt : notch_)
            if (std::fabs(nt.f - fz) < 600) {
                keep.push_back(nt);
                found = true;
                break;
            }
        if (found || keep.size() >= 4) continue;
        NotchSt nt;
        nt.f = fz;
        nt.rot = std::polar(1.0f, static_cast<float>(2 * M_PI * fz / FS));
        for (int k = 0; k < MAX_ANT; k++) nt.xp[k] = nt.yp[k] = 0;
        keep.push_back(nt);
        char b[96];
        snprintf(b, sizeof b, "Notch on at %+.1f kHz (every antenna alike)", fz / 1e3);
        notes.push_back(b);
    }
    bool changed = keep.size() != notch_.size();
    for (const auto& nt : notch_) {
        bool still = false;
        for (const auto& k : keep) still = still || std::fabs(k.f - nt.f) < 1;
        if (!still) {
            changed = true;
            char b[96];
            snprintf(b, sizeof b, "Notch off at %+.1f kHz", nt.f / 1e3);
            notes.push_back(b);
        }
    }
    notch_ = keep;
    // the antennas' covariance from before is another signal: started anew
    // (else its average would call for a null the notch made needless)
    if (changed) {
        rcov_.clear();
        std::fill(racc_.begin(), racc_.end(), cd(0));
        rcnt_ = 0;
        pi_on_ = 0;
    }
}

bool Receiver::overlaps_bad(uint64_t a, uint64_t b) const {
    for (const auto& r : bad_)
        if (r.first < b && a < r.second) return true;
    return false;
}

void Receiver::step(double host_t) {
    (void)host_t;
    const auto t0 = std::chrono::steady_clock::now();
    for (auto& c : ch)
        if (c.st != ChState::IDLE) track(c);
    housekeeping();
    const auto t1 = std::chrono::steady_clock::now();
    acquisition();
    const auto t2 = std::chrono::steady_clock::now();
    cpu_track += std::chrono::duration<double>(t1 - t0).count();
    cpu_acq += std::chrono::duration<double>(t2 - t1).count();
}

void Receiver::track(Channel& c) {
    for (int guard = 0; guard < 200 && c.st != ChState::IDLE; guard++)
        if (!epoch(c)) break;
}

bool Receiver::epoch(Channel& c) {
    const double Ls = CODE_LEN / c.code_rate * FS;
    const double ce = std::ceil(c.t_epoch);
    if (ce < 0) {   // (never: a channel starts inside the ring)
        c.st = ChState::IDLE;
        return false;
    }
    const uint64_t n0 = static_cast<uint64_t>(ce);
    const uint64_t n1 = static_cast<uint64_t>(std::ceil(c.t_epoch + Ls));
    if (n1 > end_) return false;
    if (n0 + Ring::SZ < end_ + 16) {   // fell out of the ring (a stall)
        c.st = ChState::IDLE;
        notes.push_back(prn_name(c.prn) + ": dropped (fell behind the input)");
        return false;
    }
    const size_t len = static_cast<size_t>(n1 - n0);
    const bool coast = overlaps_bad(n0, n1);
    const bool want_ant = !coast && c.cap_left > 0 && m_ >= 2;
    if (!coast) {
        // code replicas for samples n0 - 1 .. n1 (prompt at [i + 1], early [i + 2], late [i])
        pc_.resize(len + 2);
        nc_.resize(len + 2);
        const double r = c.code_rate / FS;
        int64_t acc = std::llround((static_cast<double>(n0) - 1 - c.t_epoch) * r * 4294967296.0);
        const int64_t stp = std::llround(r * 4294967296.0);
        const float* ce_ = c.code_ext.data();
        const float* ne_ = c.noise_ext.data();
        for (size_t i = 0; i < len + 2; i++) {
            int idx = static_cast<int>(acc >> 32) + 1;
            idx = std::clamp(idx, 0, CODE_LEN + 2);
            pc_[i] = ce_[idx];
            nc_[i] = ne_[idx];
            acc += stp;
        }
        // carrier: z[i] = exp(-j 2 pi (phase + fc i / FS)), 16 at a time
        zr_.resize(len + 16);
        zi_.resize(len + 16);
        float tr[16], ti[16];
        for (int j = 0; j < 16; j++) {
            const double a = -2 * M_PI * c.fc * j / FS;
            tr[j] = static_cast<float>(std::cos(a));
            ti[j] = static_cast<float>(std::sin(a));
        }
        const std::complex<double> s16 = std::polar(1.0, -2 * M_PI * c.fc * 16 / FS);
        std::complex<double> base = std::polar(1.0, -2 * M_PI * c.phase);
        float* __restrict zr = zr_.data();
        float* __restrict zi = zi_.data();
        for (size_t b = 0; b < len; b += 16) {
            const float br = static_cast<float>(base.real()), bi = static_cast<float>(base.imag());
            for (int j = 0; j < 16; j++) {
                zr[b + static_cast<size_t>(j)] = br * tr[j] - bi * ti[j];
                zi[b + static_cast<size_t>(j)] = br * ti[j] + bi * tr[j];
            }
            base = base * s16;
        }
        const float* __restrict xf = reinterpret_cast<const float*>(trk_.get(n0, len, tmp_));
        float er = 0, ei = 0, pr = 0, pim = 0, lr = 0, li = 0, nr = 0, ni = 0;
        const float* __restrict pcp = pc_.data();
        const float* __restrict ncp = nc_.data();
        // 8 lanes of partial sums: each lane's order is fixed, so the compiler
        // vectorises it without -ffast-math's reassociation
        constexpr size_t LN = 8;
        float lane[8][LN] = {};
        size_t i = 0;
        for (; i + LN <= len; i += LN)
            for (size_t l = 0; l < LN; l++) {
                const size_t q = i + l;
                const float xr = xf[2 * q], xi = xf[2 * q + 1];
                const float a = xr * zr[q] - xi * zi[q], bq = xr * zi[q] + xi * zr[q];
                const float p = pcp[q + 1], e = pcp[q + 2], lt = pcp[q], nn = ncp[q + 1];
                lane[0][l] += a * p;
                lane[1][l] += bq * p;
                lane[2][l] += a * e;
                lane[3][l] += bq * e;
                lane[4][l] += a * lt;
                lane[5][l] += bq * lt;
                lane[6][l] += a * nn;
                lane[7][l] += bq * nn;
            }
        for (; i < len; i++) {
            const float xr = xf[2 * i], xi = xf[2 * i + 1];
            const float a = xr * zr[i] - xi * zi[i], bq = xr * zi[i] + xi * zr[i];
            pr += a * pcp[i + 1];
            pim += bq * pcp[i + 1];
            er += a * pcp[i + 2];
            ei += bq * pcp[i + 2];
            lr += a * pcp[i];
            li += bq * pcp[i];
            nr += a * ncp[i + 1];
            ni += bq * ncp[i + 1];
        }
        for (size_t l = 0; l < LN; l++) {
            pr += lane[0][l];
            pim += lane[1][l];
            er += lane[2][l];
            ei += lane[3][l];
            lr += lane[4][l];
            li += lane[5][l];
            nr += lane[6][l];
            ni += lane[7][l];
        }
        c.E = {er, ei};
        c.P = {pr, pim};
        c.L = {lr, li};
        c.N = {nr, ni};
        if (want_ant) {
            if (c.cap.epochs == 0) {
                c.cap.m = m_;
                c.cap.R.assign(static_cast<size_t>(m_ * m_), 0.0);
                c.cap.n0 = n0;
                c.cap.sig = c.cap.noise = c.cap.samples = 0;
            }
            std::complex<double> pa[MAX_ANT];
            for (int k = 0; k < m_; k++) {
                const float* __restrict xa = reinterpret_cast<const float*>(ant_[static_cast<size_t>(k)].get(n0, len, tmp2_[k]));
                float sr = 0, si = 0;
                float ar[LN] = {}, ai[LN] = {};
                size_t q0 = 0;
                for (; q0 + LN <= len; q0 += LN)
                    for (size_t l = 0; l < LN; l++) {
                        const size_t q = q0 + l;
                        const float xr = xa[2 * q], xi = xa[2 * q + 1];
                        ar[l] += (xr * zr[q] - xi * zi[q]) * pcp[q + 1];
                        ai[l] += (xr * zi[q] + xi * zr[q]) * pcp[q + 1];
                    }
                for (; q0 < len; q0++) {
                    const float xr = xa[2 * q0], xi = xa[2 * q0 + 1];
                    sr += (xr * zr[q0] - xi * zi[q0]) * pcp[q0 + 1];
                    si += (xr * zi[q0] + xi * zr[q0]) * pcp[q0 + 1];
                }
                for (size_t l = 0; l < LN; l++) {
                    sr += ar[l];
                    si += ai[l];
                }
                pa[k] = {sr, si};
            }
            for (int a = 0; a < m_; a++)
                for (int b = 0; b < m_; b++) c.cap.R[static_cast<size_t>(a * m_ + b)] += pa[a] * std::conj(pa[b]);
            c.cap.epochs++;
            c.cap.n1 = n1;
            c.cap.sig += std::norm(c.P);
            c.cap.noise += std::norm(c.N);
            c.cap.samples += static_cast<double>(len);
            if (--c.cap_left == 0) c.cap_ready = true;
        }
    } else if (c.cap_left > 0) {   // a capture broken by calibration noise: dropped
        c.cap_left = 0;
        c.cap.epochs = 0;
    }
    c.ms++;
    c.t_epoch += Ls;
    c.phase = wrap_mod(c.phase + c.fc * static_cast<double>(len) / FS, 1.0);
    // the carrier's cycles (the Doppler averaged over a second: the velocity)
    c.cyc += c.fc * static_cast<double>(len) / FS;
    if (c.ms % 100 == 0) {
        c.cyc_hist.push_back({c.t_epoch, c.cyc});
        if (c.cyc_hist.size() > 11) c.cyc_hist.pop_front();
    }
    if (coast) {
        c.fl_have = false;
        c.fl_n = 0;
        c.fl_sum = 0;
        c.bit_bad = true;
        // the bit clock keeps running through the gap
        if (c.bit_phase >= 0) {
            const uint64_t e = c.ms - 1;
            if (static_cast<int>(e % 20) == c.bit_phase) {
                c.bit_acc = 0;
                c.bit_cnt = 0;
                c.bit_bad = true;
            }
            c.bit_cnt++;
            if (c.bit_cnt == 20) nav_bit(c, 0, false, e - 19);
        }
        return true;
    }
    loops(c, static_cast<double>(len) / FS);
    return true;
}

void Receiver::loops(Channel& c, double T) {
    const double ms_track = static_cast<double>(c.ms) - c.t_start;
    // C/N0 and phase lock (every CN0_WIN epochs)
    const double I = c.P.real(), Q = c.P.imag();
    c.s_acc += std::norm(c.P);
    c.n_acc += std::norm(c.N);
    // phase lock: cos 2 phi from 10 ms coherent sums (a 1 ms one is too noisy
    // under ~40 dB-Hz; a bit edge inside 10 ms only shortens the sum)
    c.ic += I;
    c.qc += Q;
    if (++c.icn == 10) {
        const double ip = c.ic * c.ic + c.qc * c.qc;
        c.pli_acc += ip > 0 ? (c.ic * c.ic - c.qc * c.qc) / ip : 0;
        c.pli_n++;
        c.ic = c.qc = 0;
        c.icn = 0;
    }
    if (++c.acc_n >= CN0_WIN) {
        const double snr = (c.s_acc - c.n_acc) / std::max(1e-30, c.n_acc);
        const double cn0 = 10 * std::log10(std::max(1e-4, snr)) + 30;
        const double pli = c.pli_n ? c.pli_acc / c.pli_n : 0;
        c.pli_n = 0;
        if (c.cn0 == 0) {
            c.cn0 = cn0;
            c.pli = pli;
        } else {
            c.cn0 = 0.7 * c.cn0 + 0.3 * cn0;
            c.pli = 0.7 * c.pli + 0.3 * pli;
        }
        c.s_acc = c.n_acc = c.pli_acc = 0;
        c.acc_n = 0;
        if (c.cn0 < CN0_LOCK) c.low_ms += CN0_WIN;
        else c.low_ms = 0;
    }
    // carrier: FLL (pull-in), then the FLL-assisted Costas PLL. The FLL's
    // discriminator compares sums of fl_len ms (atan: a data bit's sign flip
    // between two sums doesn't matter; four quadrants for 1 ms in the pull-in).
    // While tracking the 10 ms sums keep to the bit edges once they are known
    // (1 ms products at 34 dB-Hz left ~7 Hz rms in the FLL assist: the PLL
    // never locked under ~35 dB-Hz)
    double fe = 0, Tf = 0;
    c.fl_sum += c.P;
    c.fl_n++;
    bool fdone;
    if (c.st == ChState::PULL_IN) {
        fdone = c.fl_n >= c.fl_len;
    } else {
        const uint64_t off = c.bit_phase >= 0 ? static_cast<uint64_t>(c.bit_phase) : 0;
        fdone = (c.ms + 20 - off) % 10 == 0;
        if (fdone && c.fl_n != 10) {   // (re)aligned to the bits: start over
            c.fl_sum = 0;
            c.fl_n = 0;
            c.fl_have = false;
            fdone = false;
        }
    }
    if (fdone) {
        if (c.fl_have) {
            const cf d = c.fl_sum * std::conj(c.fl_prev);
            Tf = c.fl_n * T;
            if (c.fl_n == 1) fe = std::atan2(d.imag(), d.real()) / (2 * M_PI * Tf);
            else if (d.real() != 0) fe = std::atan(d.imag() / d.real()) / (2 * M_PI * Tf);
        }
        c.fl_prev = c.fl_sum;
        c.fl_have = true;
        c.fl_sum = 0;
        c.fl_n = 0;
    }
    if (c.st == ChState::PULL_IN) {
        const double bf = c.fl_len > 1 ? 8.0 : ms_track < 100 ? 40.0 : 15.0;
        c.f_int += 4 * bf * Tf * fe;
        c.fc = c.f_int;
        if (ms_track >= PULL_IN_MS && c.cn0 >= CN0_LOCK + 1) {
            c.st = ChState::TRACK;
            if (!c.acq_note.empty()) notes.push_back(c.acq_note);
            c.acq_note.clear();
            c.fl_sum = 0;
            c.fl_n = 0;
            c.fl_have = false;
        }
        // never pulled in - or nothing there at all after half a second (a false
        // alarm of the search, a cross-correlation of strong signals)
        else if (ms_track > PULL_IN_MAX_MS || (ms_track >= 500 && c.cn0 < CN0_LOCK - 5)) c.low_ms = LOSS_MS + 1;
    } else {
        const double pe = (I != 0 ? std::atan(Q / I) : (Q > 0 ? M_PI / 2 : -M_PI / 2)) / (2 * M_PI);   // cycles
        const double bp = ms_track < 2000 ? 15.0 : 10.0;
        const double wp = bp / 0.53, wf = 4 * 1.0;
        c.f_int += T * wp * wp * pe + Tf * wf * fe;
        c.fc = c.f_int + 1.414 * wp * pe;
    }
    // code: early-minus-late envelope, carrier aided
    const double eE = std::abs(c.E), eL = std::abs(c.L);
    const double D = eE + eL > 0 ? (eE - eL) / (eE + eL) : 0;
    const double d = c.code_rate / FS;   // the E / L offset in chips (one sample)
    const double err = -(1 - d) * D;     // true minus local delay, chips
    const double bd = c.st == ChState::PULL_IN ? 3.0 : (ms_track < 3000 ? 1.0 : 0.5);
    c.code_rate = CHIP_HZ * (1 + c.doppler() / L1_HZ) - 4 * bd * err;
    // phase lock (for the bits)
    if (c.st == ChState::TRACK && c.pli > 0.6 && c.cn0 >= CN0_LOCK + 2) c.locked_ms++;
    else c.locked_ms = 0;
    // bit sync + bits (GPS LNAV, 50 bit/s; SBAS data is not decoded)
    if (c.sbas || c.st != ChState::TRACK) return;
    const uint64_t e = c.ms - 1;   // this epoch's index
    // a bit is only refused for a gap or a lost signal: the words' parity judges the rest
    const bool lk = c.cn0 >= CN0_LOCK;
    if (c.bit_phase < 0) {
        // the prompts are kept until the bit edges are known: the bits are then
        // rebuilt back to the lock (a subframe 1 that began meanwhile isn't lost)
        if (c.ih.empty() || c.ih_ms0 + c.ih.size() != e) {
            c.ih.clear();
            c.ih_ok.clear();
            c.ih_ms0 = e;
        }
        c.ih.push_back(static_cast<float>(I));
        c.ih_ok.push_back(lk ? 1 : 0);
        if (c.ih.size() > 8000) {
            c.ih.pop_front();
            c.ih_ok.pop_front();
            c.ih_ms0++;
        }
        // bit sync: the 20 ms windows without a bit edge inside sum the most
        // energy (a data transition inside one cancels part of it). Tried every
        // 200 ms over up to 3 s of the prompts since the phase lock; the same
        // phase three times in a row. (Counting 1 ms sign changes - the usual
        // way - fails under ~38 dB-Hz: noise flips every ~10 ms there)
        if (c.locked_ms < 100) {
            c.bs_hits = 0;
            return;
        }
        if (e % 200 != 0) return;
        const uint64_t locked = std::min<uint64_t>(static_cast<uint64_t>(c.locked_ms), 3000);
        const uint64_t a0 = std::max<uint64_t>(c.ih_ms0, e + 1 - std::min<uint64_t>(locked, e + 1));
        if (e + 1 - a0 < 600) return;
        double En[20] = {};
        for (uint64_t k = 0; k < 20; k++) {
            uint64_t s = a0 + (k + 20 - a0 % 20) % 20;
            int nbits = 0;
            for (; s + 20 <= e + 1; s += 20) {
                double acc = 0;
                bool ok = true;
                for (uint64_t q = s; q < s + 20; q++) {
                    acc += c.ih[static_cast<size_t>(q - c.ih_ms0)];
                    ok = ok && c.ih_ok[static_cast<size_t>(q - c.ih_ms0)];
                }
                if (!ok) continue;
                En[k] += acc * acc;
                nbits++;
            }
            if (nbits) En[k] /= nbits;
        }
        int b = 0;
        double mean = 0, lo = 1e300;
        for (int k = 0; k < 20; k++) {
            if (En[k] > En[b]) b = k;
            mean += En[k] / 20;
            lo = std::min(lo, En[k]);
        }
        // a peak, and enough data transitions to tell (not all bits alike)
        const bool peak = En[b] > En[(b + 1) % 20] && En[b] > En[(b + 19) % 20] && En[b] >= 1.15 * mean && lo <= 0.85 * En[b];
        if (!peak) c.bs_hits = 0;
        else if (c.bs_cand == b) c.bs_hits++;
        else {
            c.bs_cand = b;
            c.bs_hits = 1;
        }
        if (c.bs_hits < 3) return;
        c.bit_phase = b;
        // the bits since the history began, then the one in progress
        uint64_t s = c.ih_ms0;
        while (static_cast<int>(s % 20) != b) s++;
        for (; s + 20 <= e + 1; s += 20) {
            double acc = 0;
            bool ok = true;
            for (uint64_t q = s; q < s + 20; q++) {
                acc += c.ih[static_cast<size_t>(q - c.ih_ms0)];
                ok = ok && c.ih_ok[static_cast<size_t>(q - c.ih_ms0)];
            }
            nav_bit(c, acc < 0 ? 1 : 0, ok, s);
        }
        c.bit_acc = 0;
        c.bit_cnt = 0;
        c.bit_bad = false;
        for (uint64_t q = s; q <= e; q++) {
            c.bit_acc += c.ih[static_cast<size_t>(q - c.ih_ms0)];
            c.bit_cnt++;
            c.bit_bad = c.bit_bad || !c.ih_ok[static_cast<size_t>(q - c.ih_ms0)];
        }
        c.ih.clear();
        c.ih_ok.clear();
        return;
    }
    if (static_cast<int>(e % 20) == c.bit_phase) {
        c.bit_acc = 0;
        c.bit_cnt = 0;
        c.bit_bad = !lk;
    }
    c.bit_acc += I;
    c.bit_cnt++;
    if (!lk) c.bit_bad = true;
    if (c.bit_cnt == 20) nav_bit(c, c.bit_acc < 0 ? 1 : 0, !c.bit_bad, e - 19);
}

void Receiver::nav_bit(Channel& c, uint8_t bit, bool ok, uint64_t start) {
    if (c.bits.empty()) c.bit_ms0 = start;
    else if (c.bit_ms0 + 20 * c.bits.size() != start) {   // a hole: start over
        c.bits.clear();
        c.bit_ok.clear();
        c.bit_ms0 = start;
        c.frame = false;
    }
    c.bits.push_back(bit);
    c.bit_ok.push_back(ok ? 1 : 0);
    c.bit_bad = false;
    while (c.bits.size() > MAX_BITS) {
        c.bits.pop_front();
        c.bit_ok.pop_front();
        c.bit_ms0 += 20;
        if (c.sf_pos > 0) c.sf_pos--;
        else c.frame = false;
    }
    if (!c.frame) frame_search(c);
    while (c.frame && c.bits.size() >= c.sf_pos + 300) {
        const size_t at = c.sf_pos;
        c.sf_pos += 300;
        subframe(c, at);
    }
}

namespace {
uint32_t word_at(const std::deque<uint8_t>& b, size_t at) {
    uint32_t w = 0;
    for (size_t i = 0; i < 30; i++) w = (w << 1) | b[at + i];
    return w;
}
}  // namespace

void Receiver::frame_search(Channel& c) {
    if (c.bits.size() < 62) return;
    const size_t s = c.bits.size() - 60;
    for (size_t i = s - 2; i < c.bits.size(); i++)
        if (!c.bit_ok[i]) return;
    const unsigned prev = (static_cast<unsigned>(c.bits[s - 2]) << 1) | c.bits[s - 1];
    uint32_t d1 = 0, d2 = 0;
    const uint32_t w1 = word_at(c.bits, s), w2 = word_at(c.bits, s + 30);
    if (!lnav_check(w1, prev, &d1) || (d1 >> 16) != 0x8B) return;
    if (!lnav_check(w2, w1 & 3, &d2)) return;
    const int sfid = static_cast<int>((d2 >> 2) & 7);
    const int tow = static_cast<int>(d2 >> 7);
    if (sfid < 1 || sfid > 5 || tow >= 100800) return;
    c.frame = true;
    c.sf_pos = s;
    c.sf_fail = 0;
}

void Receiver::subframe(Channel& c, size_t at) {
    if (at < 2) {
        c.frame = false;
        return;
    }
    uint32_t d[10];
    unsigned prev = (static_cast<unsigned>(c.bits[at - 2]) << 1) | c.bits[at - 1];
    bool all = true, tlm_how = true;
    for (int w = 0; w < 10; w++) {
        const size_t p = at + 30 * static_cast<size_t>(w);
        bool ok = true;
        for (size_t i = 0; i < 30; i++) ok = ok && c.bit_ok[p + i];
        const uint32_t raw = word_at(c.bits, p);
        if (!ok || !lnav_check(raw, prev, &d[w])) {
            all = false;
            if (w < 2) tlm_how = false;
            d[w] = 0;
        }
        prev = raw & 3;
    }
    if (!tlm_how || (d[0] >> 16) != 0x8B) {
        c.parity_fail++;
        if (++c.sf_fail >= 2) c.frame = false;
        return;
    }
    c.sf_fail = 0;
    if (!all) c.parity_fail++;
    int tow = 0, alert = 0;
    const int sfid = static_cast<int>((d[1] >> 2) & 7);
    // the subframe's first bit: its start epoch and GPS time
    const uint64_t ms_sf = c.bit_ms0 + 20 * at;
    const int tw = static_cast<int>(d[1] >> 7);
    double ts = (tw - 1) * 6.0;
    if (ts < 0) ts += WEEK_S;
    if (c.have_time) {
        const double pred = wrap_mod(c.tow_ref + static_cast<double>(ms_sf - c.ms_ref) / 1000.0, WEEK_S);
        const double dt = wrap_week(ts - pred);
        if (std::fabs(dt) > 0.0005) {
            c.time_jumps++;
            c.last_jump_s = dt;
            char b[160];
            snprintf(b, sizeof b, "%s: transmit time jumped %+.3f s (subframe %d says TOW %.0f s)", prn_name(c.prn).c_str(), dt,
                     sfid, ts);
            notes.push_back(b);
        }
    }
    c.have_time = true;
    c.ms_ref = ms_sf;
    c.tow_ref = ts;
    c.subframes++;
    if (!all) return;   // the fields only from a whole subframe
    Ephemeris before = c.eph_new;
    const int id = lnav_subframe(d, &c.eph_new, &iu, &tow, &alert);
    (void)before;
    if (id == 1 && c.eph_new.week10 >= 0) c.week = 2048 + c.eph_new.week10;   // weeks 2048.. = 2019-04-07 .. 2038
    if (id >= 1 && id <= 3 && c.eph_new.complete()) {
        Ephemeris n = c.eph_new;
        n.prn = c.prn;
        if (c.eph_ok && c.eph.iode2 == n.iode2) {
            // the same issue of data again: it must not have changed
            const bool same = std::fabs(c.eph.sqrta - n.sqrta) < 1e-6 && std::fabs(c.eph.m0 - n.m0) < 1e-9 &&
                              std::fabs(c.eph.omega0 - n.omega0) < 1e-9 && std::fabs(c.eph.toe - n.toe) < 1 &&
                              std::fabs(c.eph.af0 - n.af0) < 1e-12 && std::fabs(c.eph.e - n.e) < 1e-10;
            if (!same) {
                c.eph_mismatch++;
                notes.push_back(prn_name(c.prn) + ": ephemeris changed without a new issue of data (IODE " +
                                  std::to_string(n.iode2) + ")");
            }
        } else if (!c.eph_ok || c.eph.iode2 != n.iode2) {
            if (!c.eph_ok) notes.push_back(prn_name(c.prn) + ": ephemeris decoded (IODE " + std::to_string(n.iode2) + ")");
            else notes.push_back(prn_name(c.prn) + ": new ephemeris (IODE " + std::to_string(n.iode2) + ")");
        }
        n.t_complete = time_of(static_cast<double>(end_));
        c.eph = n;
        c.eph_ok = true;
        eph_store_[c.prn] = n;
    }
    c.last_sf_t = time_of(static_cast<double>(end_));
}

bool Receiver::tx_time(const Channel& c, double n, double* t) const {
    if (!c.have_time || c.st != ChState::TRACK) return false;
    const double tt = c.tow_ref + static_cast<double>(c.ms - c.ms_ref) / 1000.0 + (n - c.t_epoch) * c.code_rate / FS / CHIP_HZ;
    *t = wrap_mod(tt, WEEK_S);
    return true;
}

void Receiver::request_capture(Channel& c, int epochs) {
    if (m_ < 2 || c.cap_left > 0 || c.cap_ready) return;
    c.cap = SpatialCap{};
    c.cap_left = epochs;
}

void Receiver::start_channel(const AcqResult& r) {
    Channel* slotp = nullptr;
    int used = 0;
    for (auto& c : ch) {
        if (c.st != ChState::IDLE) used++;
        else if (!slotp) slotp = &c;
    }
    if (!slotp || used >= max_ch) return;
    Channel& c = *slotp;
    c = Channel{};
    c.prn = r.prn;
    c.sbas = is_sbas(r.prn);
    make_ext(ca_code(r.prn), c.code_ext);
    make_ext(ca_code(NOISE_PRN), c.noise_ext);
    c.f_off = f_off;
    c.fc = c.f_int = r.freq;
    c.fl_len = r.cn0 >= 37 ? 1 : 5;
    c.code_rate = CHIP_HZ * (1 + c.doppler() / L1_HZ);
    const double Ls = CODE_LEN / c.code_rate * FS;
    // the latest code period that starts with its samples still in the ring
    const double first = static_cast<double>(acq_t0_) + r.code_start;
    const double target = static_cast<double>(end_) - 2.0 * NS;
    const double k = std::max(0.0, std::floor((target - first) / Ls));
    c.t_epoch = first + k * Ls;
    c.st = ChState::PULL_IN;
    c.t_start = 0;
    c.ms = 0;
    // its ephemeris from before a loss (checked for its age at the fix)
    auto es = eph_store_.find(r.prn);
    if (es != eph_store_.end()) {
        c.eph = es->second;
        c.eph_ok = true;
    }
    char b[160];
    snprintf(b, sizeof b, "%s acquired: %+.0f Hz Doppler, ~%.0f dB-Hz (peak %.1f x the mean)", prn_name(r.prn).c_str(),
             r.freq - f_off, r.cn0, r.metric);
    c.acq_note = b;   // told once the pull-in succeeded (a false alarm leaves no trace in the event log)
    log.push_back(b);
}

bool Receiver::xcorr_suspect(const AcqResult& r) const {
    // a strong signal's code correlates with another code at -21..-24 dB on
    // lines a whole kHz apart: a deep search finds them (under ~30 dB-Hz)
    for (const auto& o : ch) {
        if (o.st == ChState::IDLE || o.prn == r.prn || o.cn0 < r.cn0 + 10) continue;
        const double df = r.freq - o.fc;
        if (std::fabs(df - 1000 * std::round(df / 1000)) < 30) return true;
    }
    return false;
}

void Receiver::housekeeping() {
    const double now = now_ms();
    for (auto& c : ch) {
        if (c.st == ChState::IDLE) continue;
        if (c.low_ms > LOSS_MS) {
            char b[96];
            snprintf(b, sizeof b, "%s lost (C/N0 %.0f dB-Hz)", prn_name(c.prn).c_str(), c.cn0);
            if (c.acq_note.empty()) notes.push_back(b);   // (a pull-in that never succeeded: only the debug log)
            else log.push_back(b);
            retry_at_[static_cast<size_t>(slot(c.prn))] = now + 500;
            // a satellite that was tracked is searched for first, around its
            // Doppler, for 4 s (dozens of tries; while any such is waiting the
            // passes don't run - 30 s held back the satellites a new signal
            // brought at other Dopplers: the debug playback switching scenes)
            if (c.st == ChState::TRACK) {
                reacq_.push_back({c.prn, c.fc, now + 4000});
                if (!c.sbas) loss_ms_.push_back(now);
            }
            c.st = ChState::IDLE;
        }
    }
    // three or more satellites lost within 2 s (a gap of the whole signal: a
    // blockage, a recording looping, the debug playback switching scenes):
    // the passes start over with the quick ones - the deep pass alone took
    // ~100 s over the PRNs, and a satellite whose Doppler moved waited for it
    while (!loss_ms_.empty() && now - loss_ms_.front() > 2000) loss_ms_.pop_front();
    if (loss_ms_.size() >= 3) {
        loss_ms_.clear();
        if (acq_pass_ >= 1) {
            acq_pass_ = 0;
            pass0_next_ = 1;
            acq_active_ = false;
            acq_next_pass_ms_ = now;
            acq_want_ = 0;
        }
    }
    // the same PRN twice, and cross-correlation: a channel 18 dB under another
    // whose Doppler is a whole number of kHz away, for half a second (a
    // jammer switching on dents C/N0 for a moment)
    for (auto& a : ch) {
        if (a.st == ChState::IDLE) continue;
        bool xc = false;
        for (auto& b : ch) {
            if (&a == &b || b.st == ChState::IDLE || b.cn0 == 0 || a.cn0 == 0) continue;
            if (a.prn == b.prn && a.cn0 < b.cn0) {
                a.st = ChState::IDLE;
                break;
            }
            // (a false lock happens at the acquisition: only young channels)
            const double df = a.fc - b.fc;
            const double r = std::fabs(df - 1000 * std::round(df / 1000));
            if (a.ms < 3000 && r < 40 && a.cn0 < b.cn0 - 18) {
                xc = true;
                if (a.xc_ms0 == 0) a.xc_ms0 = a.ms;
                if (a.ms - a.xc_ms0 >= 500) {
                    (a.acq_note.empty() ? notes : log).push_back(prn_name(a.prn) + " dropped: a cross-correlation of " + prn_name(b.prn));
                    retry_at_[static_cast<size_t>(slot(a.prn))] = now + 20000;
                    a.st = ChState::IDLE;
                }
                break;
            }
        }
        if (!xc) a.xc_ms0 = 0;
    }
}

void Receiver::acquisition() {
    const double now = now_ms();
    // the CPU budget, in FFTs per second of input: 6x for the first two
    // passes and while fewer than 4 satellites are tracked (a cold start: the
    // sooner a satellite is tracked, the sooner its subframe 1 comes)
    int ntrk = 0;
    for (const auto& c : ch) ntrk += c.st != ChState::IDLE && !c.sbas;
    const double budget = (acq_pass_ < 2 || ntrk < 4) ? 6 * acq_budget : acq_budget;
    acq_credit_ += static_cast<double>(end_ - acq_credit_end_) / FS * budget;
    acq_credit_end_ = end_;
    acq_credit_ = std::min(acq_credit_, std::max(2 * budget, 12000.0));   // (the largest search fits)
    // passes over the PRNs not tracked (SBAS from the second pass); between the
    // deep ones a quick 8 x 1 ms sweep at least every 30 s (a satellite rising:
    // found in a second, not after the next ~100 s deep pass)
    if (!acq_active_ && now >= acq_next_pass_ms_) {
        if (acq_pass_ >= 2 && now - shallow_ms_ >= 30000) {
            acq_pass_ = 0;
            pass0_next_ = 2;
        }
        if (acq_pass_ == 0) shallow_ms_ = now;
        acq_list_.clear();
        for (int p = 1; p <= NUM_GPS; p++)
            if (!tracked(p) && retry_at_[static_cast<size_t>(slot(p))] <= now) acq_list_.push_back(p);
        if (sbas && acq_pass_ >= 1)
            for (int p = 120; p <= 158; p++)
                if (!tracked(p) && retry_at_[static_cast<size_t>(slot(p))] <= now) acq_list_.push_back(p);
        acq_i_ = 0;
        acq_active_ = true;
    }
    if (acq_active_ && acq_i_ >= acq_list_.size()) {
        acq_active_ = false;
        acq_stats.passes++;
        acq_next_pass_ms_ = now + (acq_pass_ == 0 ? 200 : acq_pass_ == 1 ? 1000 : 3000);
        acq_pass_ = acq_pass_ == 0 ? pass0_next_ : std::min(acq_pass_ + 1, 2);
    }
    // blocks x coherent ms: 8 x 1 (strong satellites, quickly), 8 x 4 (~33
    // dB-Hz), then 8 x 10 over and over (the deep search, ~29 dB-Hz: weak
    // satellites, low ones, the R820T's noise figure at L-band)
    const int K = 8;
    const int Kc = acq_pass_ == 0 ? 1 : acq_pass_ == 1 ? 4 : 10;
    // the band the satellites can be in: +-10 kHz, or +-5 kHz (a static
    // receiver's Doppler) around the receiver oscillator's offset once a fix
    // or a satellite's ephemeris gave it
    const bool clk = std::isfinite(clock_hz);
    const double center = clk ? f_off - clock_hz : f_off;
    const double span = clk ? 5000 : 10000;
    // first the satellites lost a moment ago: 10 ms, +-1 kHz around their Doppler
    reacq_.erase(std::remove_if(reacq_.begin(), reacq_.end(), [&](const Reacq& r) { return r.until < now || tracked(r.prn); }),
                 reacq_.end());
    if (!reacq_.empty()) {
        constexpr int KR = 10;
        const double age_r = static_cast<double>(end_ - acq_t0_) / FS;
        if (acq_want_ != KR || (acq_k_ >= acq_want_ && age_r > ACQ_MAX_AGE_S)) {
            acq_want_ = KR;
            acq_k_ = 0;
            acq_buf_.clear();
            acq_buf_.reserve(static_cast<size_t>(KR) * NS);
            return;
        }
        if (acq_k_ < acq_want_) return;
        const double cost = Acquirer::cost(KR, 1000, 1);
        if (acq_credit_ < cost) return;
        acq_credit_ -= cost;
        const Reacq r = reacq_.front();
        reacq_.erase(reacq_.begin());
        AcqResult a;
        acq_.search(r.prn, acq_buf_.data(), KR, r.fc, 1000, &a);
        acq_stats.searched++;
        if (a.found && a.second_ratio > 1.15 && !xcorr_suspect(a)) {
            acq_stats.found++;
            start_channel(a);
        } else {
            reacq_.push_back(r);   // again, until it expires
        }
        return;
    }
    // between passes: a second-signal search of a tracked GPS satellite (spoofing check)
    if (!acq_active_ && second_prn_ < 0 && now >= second_next_ms_ && acq_pass_ >= 2) {
        std::vector<const Channel*> cand;
        for (const auto& c : ch)
            if (c.st == ChState::TRACK && !c.sbas && c.cn0 > 30) cand.push_back(&c);
        if (!cand.empty()) {
            second_prn_ = cand[second_rr_++ % cand.size()]->prn;
            second_next_ms_ = now + SECOND_EVERY_MS;
        }
    }
    if (!acq_active_ && second_prn_ < 0) {
        acq_want_ = 0;
        return;
    }
    // the next PRN of the pass and its search (SBAS - geostationary, seldom
    // weak - keeps the 1 ms one); its block is only collected once the credit
    // for its search is there (it is searched right after)
    int prn = 0, Kp = 20, Kcp = 1;
    if (acq_active_) {
        while (acq_i_ < acq_list_.size() && tracked(acq_list_[acq_i_])) acq_i_++;
        if (acq_i_ >= acq_list_.size()) return;
        prn = acq_list_[acq_i_];
        Kp = acq_pass_ >= 1 && is_sbas(prn) ? 20 : K;
        Kcp = acq_pass_ >= 1 && is_sbas(prn) ? 1 : Kc;
        if (acq_credit_ < Acquirer::cost(Kp, span, Kcp)) {
            acq_want_ = 0;
            return;
        }
    }
    // collect a block of Kw ms (searched for at most ACQ_MAX_AGE_S)
    const int Kw = acq_active_ ? Kp * Kcp : 20;   // ms
    const double age_s = static_cast<double>(end_ - acq_t0_) / FS;
    if (acq_want_ != Kw || (acq_k_ >= acq_want_ && age_s > ACQ_MAX_AGE_S)) {
        acq_want_ = Kw;
        acq_k_ = 0;
        acq_buf_.clear();
        acq_buf_.reserve(static_cast<size_t>(Kw) * NS);
        return;
    }
    if (acq_k_ < acq_want_) return;
    if (acq_active_) {
        const double cost = Acquirer::cost(Kp, span, Kcp);
        if (acq_credit_ < cost) return;
        acq_i_++;
        acq_credit_ -= cost;
        AcqResult r;
        acq_.search(prn, acq_buf_.data(), Kp, center, span, &r, -1, 3.5, Kcp);
        acq_stats.searched++;
        if (r.found && r.second_ratio > 1.15 && !xcorr_suspect(r)) {
            acq_stats.found++;
            start_channel(r);
        } else if (acq_pass_ >= 2) {
            retry_at_[static_cast<size_t>(slot(prn))] = now + (is_sbas(prn) ? 60000 : 20000);
        }
        return;
    }
    // the second-signal search: the tracked signal's code phase masked out
    const Channel* c = nullptr;
    for (const auto& q : ch)
        if (q.st == ChState::TRACK && q.prn == second_prn_) c = &q;
    if (!c) {
        second_prn_ = -1;
        return;
    }
    const double span2 = 1500;
    const double cost = Acquirer::cost(20, span2, 1);
    if (acq_credit_ < cost) return;
    acq_credit_ -= cost;
    const double Ls = CODE_LEN / c->code_rate * FS;
    const double x = c->t_epoch - static_cast<double>(acq_t0_);
    const double code0 = x - std::floor(x / Ls) * Ls;
    AcqResult r;
    acq_.search(second_prn_, acq_buf_.data(), 20, c->fc, span2, &r, code0, 4.0);
    Second s;
    s.prn = second_prn_;
    s.t = time_of(static_cast<double>(end_));
    s.cn0 = r.cn0;
    s.cn0_main = c->cn0;
    double dc = r.code_start - code0;
    dc -= NS * std::round(dc / NS);
    s.dcode_chips = dc * CODE_LEN / NS;
    s.dfreq = r.freq - c->fc;
    // within 18 dB of the tracked one (its own correlation sidelobes are -24 dB)
    s.found = r.found && r.cn0 >= c->cn0 - 18;
    // and not a cross-correlation of another, far stronger signal
    for (const auto& o : ch) {
        if (o.st == ChState::IDLE || o.prn == second_prn_) continue;
        const double df = r.freq - o.fc;
        if (std::fabs(df - 1000 * std::round(df / 1000)) < 60 && o.cn0 > r.cn0 + 15) s.found = false;
    }
    seconds.push_back(s);
    second_prn_ = -1;
}

}  // namespace gnss
