// The band monitor: interference / jamming in the 2.4 MHz around L1 (monitor.hpp)

#include "monitor.hpp"
#include "linalg.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace gnss {

// a namespace of the file's own inside the anonymous one: tools/gnss_gen.cpp
// #includes plugin .cpp files into one translation unit, where every file's
// anonymous namespace is the same one (spoof.cpp has an fmt of its own)
namespace {
namespace monitor_impl {

std::string fmt(const char* f, double v) {
    char b[96];
    snprintf(b, sizeof b, f, v);
    return b;
}
double db(double x) { return 10 * std::log10(std::max(x, 1e-30)); }
constexpr double CLIP = 0.98;          // |I| or |Q| of a clipped 8-bit sample (the input's +-1 scale)
constexpr double LINE_DB = 12;         // a spectrum bin this far over the floor = a line
constexpr double ENV_RATIO = 5;        // envelope spectrum peak / median = periodic pulses

}  // namespace monitor_impl
}  // namespace

Monitor::Monitor() {
    fin_ = kfft_alloc_complex(NF);
    fout_ = kfft_alloc_complex(NF);
    fft_ = kfft_plan_dft_1d(NF, fin_, fout_, KFFT_FORWARD);
    ein_ = kfft_alloc_real(NE);
    eout_ = kfft_alloc_complex(NE / 2 + 1);
    efft_ = kfft_plan_dft_r2c_1d(NE, ein_, eout_);
    win_.resize(NF);
    for (int i = 0; i < NF; i++) win_[static_cast<size_t>(i)] = static_cast<float>(0.5 - 0.5 * std::cos(2 * M_PI * (i + 0.5) / NF));
    reset();
}

Monitor::~Monitor() {
    kfft_destroy_plan(fft_);
    kfft_destroy_plan(efft_);
    kfft_free(fin_);
    kfft_free(fout_);
    kfft_free(ein_);
    kfft_free(eout_);
}

void Monitor::reset() {
    st_ = Interference{};
    held_.clear();
    rcov_.clear();
    have_floor_ = false;
    floor_ = -1;
    since_ = last_seen_ = -1;
    last_kind_.clear();
    line_bins_.clear();
    line_R_.clear();
    pending_.clear();
    plot_y_.clear();
    m_ = 0;
    dme_last_ = dme_prev_ = 0;
    dme_since_ = dme_seen_ = -1;
    reset_window();
}

void Monitor::reset_window() {
    psd_.assign(NF, 0.0);
    frames_ = 0;
    R_.assign(static_cast<size_t>(std::max(1, m_) * std::max(1, m_)), 0.0);
    rn_ = 0;
    p2_ = p4_ = np_ = clipn_ = 0;
    envs_.assign(NE / 2 + 1, 0.0);
    env_n_ = 0;
    ebuf_.clear();
    sweep_acc_ = sweep_w_ = 0;
    dme_pulses_ = dme_x_ = dme_y_ = 0;
    dme_peak_ = 0;
    win_samples_ = 0;
    for (auto& R : line_R_) std::fill(R.begin(), R.end(), cd(0));
}

void Monitor::feed(const cf* const* x, int m, size_t n, bool cal, double t, uint64_t abs) {
    using namespace monitor_impl;
    t_now_ = t + static_cast<double>(n) / FS;
    abs_end_ = abs + n;
    st_.cal = cal;
    if (m != m_) {
        m_ = std::clamp(m, 1, 8);
        line_bins_.clear();
        line_R_.clear();
        rcov_.clear();
        for (auto& b : xbuf_) b.assign(NF, cf(0));
        fill_ = since_frame_ = 0;
        reset_window();
    }
    if (cal) {   // heimdall's noise source, not the antennas: nothing learned from it
        reset_window();
        fill_ = since_frame_ = 0;
        return;
    }
    if (win_samples_ == 0) {
        abs_win0_ = abs;
        t_win_ = t;
    }
    const cf* x0 = x[0];
    // power, kurtosis, clipping (antenna 0; 8 lanes of float partial sums -
    // a block is a few thousand samples); covariance every 8th sample
    {
        constexpr size_t LN = 8;
        float s2[LN] = {}, s4[LN] = {}, sc[LN] = {};
        const float* __restrict xf = reinterpret_cast<const float*>(x0);
        size_t i = 0;
        for (; i + LN <= n; i += LN)
            for (size_t l = 0; l < LN; l++) {
                const float re = xf[2 * (i + l)], im = xf[2 * (i + l) + 1];
                const float p = re * re + im * im;
                s2[l] += p;
                s4[l] += p * p;
                sc[l] += (std::fabs(re) >= static_cast<float>(CLIP) || std::fabs(im) >= static_cast<float>(CLIP)) ? 1.0f : 0.0f;
            }
        for (; i < n; i++) {
            const float re = xf[2 * i], im = xf[2 * i + 1];
            const float p = re * re + im * im;
            s2[0] += p;
            s4[0] += p * p;
            if (std::fabs(re) >= static_cast<float>(CLIP) || std::fabs(im) >= static_cast<float>(CLIP)) sc[0] += 1;
        }
        for (size_t l = 0; l < LN; l++) {
            p2_ += s2[l];
            p4_ += s4[l];
            clipn_ += sc[l];
        }
    }
    np_ += static_cast<double>(n);
    for (size_t i = (8 - (abs & 7)) & 7; i < n; i += 8) {
        for (int a = 0; a < m_; a++) {
            const cf va = x[a][i];
            for (int b = a; b < m_; b++) {
                const cf vb = x[b][i];
                R_[static_cast<size_t>(a * m_ + b)] += cd(va.real() * vb.real() + va.imag() * vb.imag(),
                                                         va.imag() * vb.real() - va.real() * vb.imag());
            }
        }
        rn_++;
    }
    // envelope samples (antenna 0): up to 8 segments of NE per evaluation window
    for (size_t i = 0; i < n && env_n_ < 8; i++) {
        ebuf_.push_back(std::norm(x0[i]));
        if (ebuf_.size() == static_cast<size_t>(NE)) {
            double mean = 0;
            for (float v : ebuf_) mean += v;
            mean /= NE;
            for (int k = 0; k < NE; k++) ein_[k] = static_cast<float>(ebuf_[static_cast<size_t>(k)] - mean);
            kfft_execute(efft_);
            for (int k = 0; k <= NE / 2; k++) envs_[static_cast<size_t>(k)] += eout_[k][0] * eout_[k][0] + eout_[k][1] * eout_[k][1];
            env_n_++;
            ebuf_.clear();
        }
    }
    // the chirp rate: runs of strong samples in this block, phase steps fitted
    // against time (only once the envelope showed pulses)
    if (st_.env_ratio > ENV_RATIO) {
        const double mean = np_ > 0 ? p2_ / np_ : 0;
        size_t i = 1;
        while (i < n) {
            if (std::norm(x0[i]) < 8 * mean || mean <= 0) {
                i++;
                continue;
            }
            size_t j = i;
            while (j < n && std::norm(x0[j]) >= 3 * mean) j++;
            const size_t len = j - i;
            if (len >= 6 && len < 2000) {
                // phase step per sample, then its slope (Hz / s)
                double st = 0, sf = 0, stt = 0, stf = 0;
                int k = 0;
                for (size_t q = i + 1; q < j; q++, k++) {
                    const cf d = cmul(x0[q], std::conj(x0[q - 1]));
                    const double f = std::arg(d) / (2 * M_PI) * FS;
                    const double tt = k / FS;
                    st += tt;
                    sf += f;
                    stt += tt * tt;
                    stf += tt * f;
                }
                const double den = k * stt - st * st;
                if (k >= 5 && den > 0) {
                    const double slope = (k * stf - st * sf) / den;   // Hz / s
                    sweep_acc_ += slope * len;
                    sweep_w_ += static_cast<double>(len);
                }
            }
            i = j + 1;
        }
    }
    // DME / TACAN pulse pairs (ICAO Annex 10 Vol I 3.5: Gaussian pulses of 3.5 us
    // half-amplitude width - a strong one stays over 3x the mean power for < 8 us - 12 us
    // apart in X mode, 30 us in Y; a pair stands apart from the pulse before it): the
    // strong pulses of antenna 0 and how many of them pair so (evaluate() decides)
    {
        const double mean = np_ > 0 ? p2_ / np_ : 0;
        for (size_t i = 0; i < n && mean > 0; i++) {
            if (std::norm(x0[i]) < 8 * mean) continue;
            size_t j = i, pk = i;
            for (; j < n && std::norm(x0[j]) >= 3 * mean; j++)
                if (std::norm(x0[j]) > std::norm(x0[pk])) pk = j;
            if (j - i <= 20) {
                const uint64_t pa = abs + pk;
                const double sp = static_cast<double>(pa - dme_last_), before = static_cast<double>(dme_last_ - dme_prev_);
                if (dme_last_ && before > 2.2 * sp) {
                    if (std::fabs(sp - 12e-6 * FS) <= 3) dme_x_++;
                    else if (std::fabs(sp - 30e-6 * FS) <= 3) dme_y_++;
                }
                dme_pulses_++;
                dme_peak_ = std::max(dme_peak_, std::norm(x0[pk]) / mean);
                dme_prev_ = dme_last_;
                dme_last_ = pa;
            }
            i = j;
        }
    }
    // spectrum frames (NF points every 4 NF samples): antenna 0, the others
    // only while lines are watched (their cross spectra)
    const int mk = line_bins_.empty() ? 1 : m_;
    for (size_t i = 0; i < n; i++) {
        for (int k = 0; k < mk; k++) xbuf_[k][fill_] = x[k][i];
        fill_ = (fill_ + 1) & (NF - 1);
        if (++since_frame_ >= 4 * NF) {
            since_frame_ = 0;
            frame(m_);
        }
    }
    win_samples_ += n;
    if (static_cast<double>(win_samples_) >= EVAL_S * FS) evaluate();
}

void Monitor::frame(int m) {
    // antenna 0's spectrum (Hann); every antenna's at the line bins (cross spectra)
    std::vector<cf> bins(static_cast<size_t>(line_bins_.size()) * static_cast<size_t>(m));
    const int mk = line_bins_.empty() ? 1 : m;
    for (int k = 0; k < mk; k++) {
        const std::vector<cf>& b = xbuf_[k];
        for (int i = 0; i < NF; i++) {
            const cf v = b[(fill_ + static_cast<size_t>(i)) & (NF - 1)] * win_[static_cast<size_t>(i)];
            fin_[i][0] = v.real();
            fin_[i][1] = v.imag();
        }
        kfft_execute(fft_);
        if (k == 0)
            for (int i = 0; i < NF; i++) {
                const int s = (i + NF / 2) % NF;   // fftshift: index 0 = -1.2 MHz
                psd_[static_cast<size_t>(i)] += fout_[s][0] * fout_[s][0] + fout_[s][1] * fout_[s][1];
            }
        for (size_t l = 0; l < line_bins_.size(); l++) {
            const int s = (line_bins_[l] + NF / 2) % NF;
            bins[l * static_cast<size_t>(m) + static_cast<size_t>(k)] = cf(fout_[s][0], fout_[s][1]);
        }
    }
    for (size_t l = 0; l < line_bins_.size() && mk == m; l++) {
        std::vector<cd>& R = line_R_[l];
        for (int a = 0; a < m; a++)
            for (int b = 0; b < m; b++) {
                const cf va = bins[l * static_cast<size_t>(m) + static_cast<size_t>(a)];
                const cf vb = bins[l * static_cast<size_t>(m) + static_cast<size_t>(b)];
                R[static_cast<size_t>(a * m + b)] += cd(va) * std::conj(cd(vb));
            }
    }
    frames_++;
}

void Monitor::evaluate() {
    using namespace monitor_impl;
    const int m = m_;
    Interference s;
    s.valid = true;
    s.cal = false;
    // covariance per sample (Hermitian fill)
    std::vector<cd> R(static_cast<size_t>(m * m));
    for (int a = 0; a < m; a++)
        for (int b = a; b < m; b++) {
            const cd v = rn_ > 0 ? R_[static_cast<size_t>(a * m + b)] / rn_ : cd(0);
            R[static_cast<size_t>(a * m + b)] = v;
            R[static_cast<size_t>(b * m + a)] = std::conj(v);
        }
    if (rcov_.size() != R.size()) rcov_ = R;
    else
        for (size_t i = 0; i < R.size(); i++) rcov_[i] = 0.5 * rcov_[i] + 0.5 * R[i];
    s.cov = R;
    const double P = np_ > 0 ? p2_ / np_ : 0;
    s.kurt = P > 0 ? (p4_ / np_) / (P * P) : 2;
    s.clip = np_ > 0 ? clipn_ / np_ : 0;
    // coherence: eigenvalues of R normalised by the antennas' noise
    double sig2 = P;
    if (m >= 2) {
        std::vector<double> lam;
        std::vector<cd> V;
        herm_eig(R, m, &lam, &V);   // ascending
        double noise = 0;
        const int nn = m >= 3 ? m - 1 : 1;
        for (int i = 0; i < nn; i++) noise += lam[static_cast<size_t>(i)];
        noise /= nn;
        // a single source leaves m - 1 eigenvalues at the noise; with more
        // sources the smallest one is the better estimate
        if (m >= 3 && lam[static_cast<size_t>(m - 2)] > 1.3 * lam[0]) noise = lam[0];
        sig2 = std::max(noise, 1e-30);
        const double l1 = lam[static_cast<size_t>(m - 1)];
        s.coh_jn_db = db((l1 - sig2) / (m * sig2));
        int src = 0;
        for (int i = 0; i < m; i++)
            if (lam[static_cast<size_t>(i)] > 1.25 * sig2) src++;
        s.sources = src;
    }
    // the receiver's own floor: follows a lower power at once; a higher one
    // only while the antennas see no coherent source (or slowly with one antenna)
    if (!have_floor_ || P < floor_) {
        floor_ = have_floor_ ? 0.5 * floor_ + 0.5 * P : P;
        have_floor_ = true;
    } else if (m >= 2 && s.coh_jn_db < -12) {
        floor_ *= std::pow(10.0, 0.05 / 10);   // 0.2 dB / s while it is noise
    } else if (m < 2) {
        floor_ *= std::pow(10.0, 0.002 / 10);  // 0.5 dB / min
    }
    s.power_db = db(P / std::max(floor_, 1e-30));
    // spectrum: floor = median bin, lines = bins LINE_DB over it
    std::vector<double> ps = psd_;
    std::vector<double> srt(ps.begin() + NF / 16, ps.end() - NF / 16);   // the band edges roll off
    std::nth_element(srt.begin(), srt.begin() + static_cast<long>(srt.size() / 2), srt.end());
    const double med = std::max(srt[srt.size() / 2], 1e-30);
    {
        double lg = 0, ar = 0;
        int k = 0;
        for (int i = NF / 16; i < NF - NF / 16; i++) {
            lg += std::log(std::max(ps[static_cast<size_t>(i)], 1e-30));
            ar += ps[static_cast<size_t>(i)];
            k++;
        }
        s.flatness = std::exp(lg / k) / std::max(ar / k, 1e-30);
    }
    const double noise_band = med * (NF - NF / 8) * 1.0;   // the noise's share of the band (median x bins)
    std::vector<int> new_bins;
    for (int i = NF / 16; i < NF - NF / 16;) {
        if (ps[static_cast<size_t>(i)] < med * std::pow(10.0, LINE_DB / 10)) {
            i++;
            continue;
        }
        int j = i, pk = i;
        double pw = 0;
        while (j < NF - NF / 16 && ps[static_cast<size_t>(j)] >= med * std::pow(10.0, (LINE_DB - 6) / 10)) {
            if (ps[static_cast<size_t>(j)] > ps[static_cast<size_t>(pk)]) pk = j;
            pw += ps[static_cast<size_t>(j)] - med;
            j++;
        }
        // its width: the bins within 25 dB of its peak (a strong CW's Hann
        // sidelobes reach far over the floor)
        int wa = pk, wb = pk;
        const double wlim = std::max(med * std::pow(10.0, (LINE_DB - 6) / 10), ps[static_cast<size_t>(pk)] * std::pow(10.0, -2.5));
        while (wa > i && ps[static_cast<size_t>(wa - 1)] >= wlim) wa--;
        while (wb < j - 1 && ps[static_cast<size_t>(wb + 1)] >= wlim) wb++;
        if (wb - wa + 1 <= 40) {   // narrower than ~94 kHz: a line
            Line L;
            // the peak between bins (a parabola on the dB values; a notch needs it to ~0.1 bin)
            double dpk = 0;
            if (pk > 0 && pk < NF - 1) {
                const double ym = db(ps[static_cast<size_t>(pk - 1)]), y0 = db(ps[static_cast<size_t>(pk)]),
                             yp = db(ps[static_cast<size_t>(pk + 1)]);
                const double den = ym - 2 * y0 + yp;
                if (den < 0) dpk = std::clamp(0.5 * (ym - yp) / den, -0.5, 0.5);
            }
            L.f_hz = (pk + dpk - NF / 2) * FS / NF;
            L.bw_hz = (wb - wa + 1) * FS / NF;
            L.jn_db = db(pw / noise_band);
            L.peak_db = db(ps[static_cast<size_t>(pk)] / med);
            char id[40];
            snprintf(id, sizeof id, "CW %+.0f kHz", std::round(L.f_hz / 1e3));
            L.id = id;
            // its covariance from the previous window's bins, when that bin was watched
            for (size_t l = 0; l < line_bins_.size(); l++)
                if (std::abs(line_bins_[l] - pk) <= 1 && m >= 2 && frames_ > 0) L.cov = line_R_[l];
            s.lines.push_back(L);
            new_bins.push_back(pk);
        }
        i = j + 1;
    }
    std::sort(s.lines.begin(), s.lines.end(), [](const Line& a, const Line& b) { return a.jn_db > b.jn_db; });
    // the envelope's spectrum: periodic pulses (a sweep through the band, or pulses)
    if (env_n_ > 0) {
        const int k0 = static_cast<int>(2000.0 / (FS / NE)), k1 = static_cast<int>(400000.0 / (FS / NE));
        std::vector<double> e(envs_.begin() + k0, envs_.begin() + k1);
        std::vector<double> es = e;
        std::nth_element(es.begin(), es.begin() + static_cast<long>(es.size() / 2), es.end());
        const double emed = std::max(es[es.size() / 2], 1e-30);
        size_t bi = 0;
        for (size_t i = 1; i < e.size(); i++)
            if (e[i] > e[bi]) bi = i;
        s.env_ratio = e[bi] / emed;
        // the fundamental: the lowest strong line (harmonics are at its multiples)
        size_t fi = bi;
        for (size_t i = 0; i < bi; i++)
            if (e[i] > 0.4 * e[bi] && e[i] > ENV_RATIO * emed) {
                fi = i;
                break;
            }
        s.env_f_hz = (static_cast<double>(fi) + k0) * FS / NE;
    }
    if (sweep_w_ > 0) s.sweep_mhz_us = sweep_acc_ / sweep_w_ / 1e12;
    // classification
    const double excess_db = m >= 2 ? s.coh_jn_db : db(std::pow(10.0, s.power_db / 10) - 1);
    const bool pulses = s.env_ratio > ENV_RATIO && (s.kurt > 2.4 || excess_db > -3);
    // a periodic pulse train's spectrum is a comb at the pulse rate: lines
    // weaker than the whole interference are its own, not CW jammers. Spread
    // over the band (a sweep through it) = swept; bunched around one carrier
    // = pulsed
    double comb_span = 0;
    if (pulses && !s.lines.empty()) {
        std::vector<Line> keep;
        double lo = 1e9, hi = -1e9;
        int n = 0;
        for (const auto& L : s.lines) {
            if (L.jn_db < excess_db - 3) {
                lo = std::min(lo, L.f_hz);
                hi = std::max(hi, L.f_hz);
                n++;
            } else {
                keep.push_back(L);
            }
        }
        if (n >= 2) comb_span = hi - lo;
        s.lines = keep;
    }
    if (s.lines.size() > 8) s.lines.resize(8);
    double line_jn = -99;
    for (const auto& L : s.lines) line_jn = std::max(line_jn, L.jn_db);
    // the pulses are DME / TACAN ground replies (962-1213 MHz - in NavIC L5's window
    // 89X / 90X at 1176 / 1177 MHz, 88X / 91X just outside): most strong pulses in pairs
    // 12 / 30 us apart. Aeronautical, not jamming - no interference kind (a CW line beside
    // them still is one)
    const int dme_pairs = dme_x_ + dme_y_;
    const bool dme = pulses && dme_pairs >= 20 && 2.0 * dme_pairs >= 0.6 * dme_pulses_;
    if (dme) {
        s.dme_pairs = dme_pairs;
        s.dme_mode = dme_x_ >= dme_y_ ? 'X' : 'Y';
        s.dme_rate = dme_pairs / std::max(1e-3, static_cast<double>(win_samples_) / FS);
        s.dme_peak_db = db(dme_peak_);
        if (!s.lines.empty() && line_jn > excess_db - 3 && line_jn > -15) s.kind = s.lines[0].bw_hz <= 5 * FS / NF ? "CW" : "narrowband";
    } else if (pulses && (std::fabs(s.sweep_mhz_us) > 0.02 || comb_span > 0.8e6 || (comb_span == 0 && s.flatness > 0.4)))
        s.kind = "swept (chirp)";
    else if (pulses) s.kind = "pulsed";
    else if (!s.lines.empty() && line_jn > excess_db - 3 && line_jn > -15) s.kind = s.lines[0].bw_hz <= 5 * FS / NF ? "CW" : "narrowband";
    else if (excess_db > 0 && s.flatness > 0.5) s.kind = "wideband noise";
    else if (excess_db > -6) s.kind = "in-band signal";
    s.jn_db = std::max(excess_db, line_jn);
    if (s.kind.empty()) s.jn_db = std::max(excess_db, -99.0);
    // a change of kind (not to / from none) only after 3 evaluations in a row
    if (!s.kind.empty() && !last_kind_.empty() && s.kind != last_kind_) {
        if (s.kind == kind_cand_) kind_n_++;
        else {
            kind_cand_ = s.kind;
            kind_n_ = 1;
        }
        if (kind_n_ < 3) s.kind = last_kind_;
    } else {
        kind_n_ = 0;
    }
    // events: start / end of the interference
    if (!s.kind.empty()) {
        if (since_ < 0) {
            since_ = t_now_;
            char b[200];
            snprintf(b, sizeof b, "%s in the GPS band: %s, J/N %+.1f dB%s", s.jn_db >= 10 ? "⚠ JAMMING" : "Interference",
                     s.kind.c_str(), s.jn_db, s.lines.empty() ? "" : (" (" + s.lines[0].id + ")").c_str());
            events.push_back(b);
        } else if (s.kind != last_kind_ && !last_kind_.empty()) {
            events.push_back("Interference now " + s.kind + fmt(", J/N %+.1f dB", s.jn_db));
        }
        last_seen_ = t_now_;
        last_kind_ = s.kind;
    } else if (since_ >= 0 && t_now_ - last_seen_ > 3) {
        events.push_back(fmt("Interference ended after %.0f s", last_seen_ - since_));
        since_ = -1;
        last_kind_.clear();
    }
    if (dme) {
        if (dme_since_ < 0) {
            char b[200];
            snprintf(b, sizeof b, "DME/TACAN pulses in the band (%c channel: pairs %d us apart, ~%.0f pairs / s, up to %+.0f dB) - "
                                  "aeronautical replies, not jamming",
                     s.dme_mode, s.dme_mode == 'X' ? 12 : 30, s.dme_rate, s.dme_peak_db);
            events.push_back(b);
            dme_since_ = t_now_;
        }
        dme_seen_ = t_now_;
    } else if (dme_since_ >= 0 && t_now_ - dme_seen_ > 10) {
        dme_since_ = -1;
    }
    // talkers: the coherent source (its covariance), and each line with one
    if (m >= 2) {
        const double a = std::max(t_win_, t_now_ - 0.24), e = t_now_;
        if (dme && s.kind.empty() && s.coh_jn_db > -10) {   // the DME station's bearing
            kp::Talker t;
            t.id = "DME/TACAN";
            t.label = std::string("DME/TACAN ") + s.dme_mode + fmt(" · J/N %+.0f dB", s.coh_jn_db);
            t.start_s = a;
            t.end_s = e;
            t.packet = true;
            t.avg_s = 3;
            t.keep_s = 1800;
            t.m = m;
            t.cov.resize(R.size());
            for (size_t i = 0; i < R.size(); i++) t.cov[i] = kp::cf(static_cast<float>(R[i].real()), static_cast<float>(R[i].imag()));
            pending_.push_back(t);
        }
        if (s.coh_jn_db > -10 && (s.kind == "swept (chirp)" || s.kind == "pulsed" || s.kind == "wideband noise" ||
                                  s.kind == "in-band signal")) {
            kp::Talker t;
            // a weak one (under the noise, no jammer's shape) is often a spoofer's PRNs together
            t.id = s.kind == "in-band signal" ? "In-band signal" : "Jammer";
            t.label = s.kind + fmt(" · J/N %+.0f dB", s.coh_jn_db);
            t.start_s = a;
            t.end_s = e;
            t.packet = true;
            t.avg_s = 3;
            t.keep_s = 1800;
            t.m = m;
            t.cov.resize(R.size());
            for (size_t i = 0; i < R.size(); i++) t.cov[i] = kp::cf(static_cast<float>(R[i].real()), static_cast<float>(R[i].imag()));
            pending_.push_back(t);
        }
        for (const auto& L : s.lines) {
            if (L.cov.empty() || L.jn_db < -15) continue;
            kp::Talker t;
            t.id = L.id;
            t.label = (L.bw_hz <= 5 * FS / NF ? std::string("CW") : std::string("narrowband")) + fmt(" · J/N %+.0f dB", L.jn_db);
            t.start_s = a;
            t.end_s = e;
            t.packet = true;
            t.freq_hz = L.f_hz;
            t.bw_hz = L.bw_hz + 5000;
            t.avg_s = 3;
            t.keep_s = 1800;
            t.m = m;
            t.cov.resize(L.cov.size());
            for (size_t i = 0; i < L.cov.size(); i++)
                t.cov[i] = kp::cf(static_cast<float>(L.cov[i].real()), static_cast<float>(L.cov[i].imag()));
            pending_.push_back(t);
        }
    }
    // lines that matter (J/N > -8 dB, narrower than 30 kHz) are notched; kept 2 s after they were last seen
    for (const auto& L : s.lines) {
        if (L.jn_db < -8 || L.bw_hz > 30e3) continue;
        bool f = false;
        for (auto& h : held_)
            if (std::fabs(h.f - L.f_hz) < 2500) {
                h.f = 0.7 * h.f + 0.3 * L.f_hz;
                h.last = t_now_;
                f = true;
            }
        if (!f && held_.size() < 4) held_.push_back({L.f_hz, t_now_});
    }
    held_.erase(std::remove_if(held_.begin(), held_.end(), [&](const Held& h) { return t_now_ - h.last > 2; }), held_.end());
    // the line bins to watch next window
    line_bins_ = new_bins;
    if (line_bins_.size() > 8) line_bins_.resize(8);
    line_R_.assign(line_bins_.size(), std::vector<cd>(static_cast<size_t>(m * m), 0.0));
    // the plot: the spectrum over the floor, 512 points (max of pairs)
    plot_y_.resize(NF / 2);
    for (int i = 0; i < NF / 2; i++)
        plot_y_[static_cast<size_t>(i)] =
            static_cast<float>(db(std::max(ps[static_cast<size_t>(2 * i)], ps[static_cast<size_t>(2 * i + 1)]) / med));
    st_ = s;
    reset_window();
}

std::vector<std::pair<std::string, std::string>> Monitor::facts(int m) const {
    using namespace monitor_impl;
    std::vector<std::pair<std::string, std::string>> f;
    const Interference& s = st_;
    if (!s.valid) return f;
    std::string intf;
    if (s.kind.empty()) {
        intf = "none";
        if (s.dme_pairs) {
            char b[160];
            snprintf(b, sizeof b, " (DME/TACAN pulses: %c channel, ~%.0f pairs / s, up to %+.0f dB - aeronautical, not jamming)", s.dme_mode,
                     s.dme_rate, s.dme_peak_db);
            intf += b;
        }
    } else {
        intf = s.kind + fmt(", J/N %+.1f dB", s.jn_db);
        if (s.kind == "swept (chirp)" || s.kind == "pulsed") {
            intf += fmt(", every %.1f us", 1e6 / std::max(1.0, s.env_f_hz));
            if (s.kind == "swept (chirp)" && std::fabs(s.sweep_mhz_us) > 0.02) intf += fmt(" (sweep %.2f MHz/us)", s.sweep_mhz_us);
        }
        if (!s.lines.empty())
            intf += ", lines at " + [&] {
                std::string l;
                for (size_t i = 0; i < s.lines.size() && i < 4; i++) l += (i ? ", " : "") + fmt("%+.1f kHz", s.lines[i].f_hz / 1e3);
                return l;
            }();
        if (since_ >= 0) intf += fmt(" (for %.0f s)", t_now_ - since_);
    }
    f.push_back({"Interference", intf});
    std::string fl = fmt("band power %+.1f dB over the receiver's floor", s.power_db);
    if (m >= 2) fl += fmt(", coherent source %+.1f dB J/N", s.coh_jn_db);
    fl += fmt(", kurtosis %.2f", s.kurt);
    if (s.clip > 0.001) fl += fmt(", %.1f %% clipped", 100 * s.clip);
    f.push_back({"Noise floor", fl});
    (void)m;
    return f;
}

std::vector<double> Monitor::notch_freqs() const {
    std::vector<double> f;
    for (const auto& h : held_) f.push_back(h.f);
    return f;
}

std::vector<kp::Talker> Monitor::talkers() {
    std::vector<kp::Talker> t;
    t.swap(pending_);
    return t;
}

bool Monitor::plot_due() {
    if (plot_y_.empty() || t_now_ - last_plot_ < 2) return false;
    last_plot_ = t_now_;
    return true;
}

kp::Plot Monitor::plot() const {
    using namespace monitor_impl;
    kp::Plot p;
    p.title = "GPS band spectrum (2.4 MHz around the VFO)";
    p.x_unit = "kHz";
    p.y_unit = "dB over the floor";
    p.x0 = -FS / 2 / 1e3;
    p.dx = 2 * FS / NF / 1e3;
    p.y = plot_y_;
    p.y_min = -6;
    p.threshold = LINE_DB;
    for (const auto& L : st_.lines) {
        kp::PlotMarker mk;
        mk.x = L.f_hz / 1e3;
        mk.label = L.bw_hz <= 5 * FS / NF ? "CW" : "NB";
        mk.talker = L.cov.empty() ? "" : L.id;
        p.markers.push_back(mk);
    }
    return p;
}

}  // namespace gnss
