// Acquisition: parallel code-phase search over Doppler bins (acq.hpp)

#include "acq.hpp"
#include "replica.hpp"

#include <algorithm>
#include <cmath>

namespace gnss {

namespace {
// the fine-bin DFT's cost per period term and lag, in 2400-point FFTs per
// 2400 samples (measured 1 / 38000 on an x86-64-v3 desktop; NEON is 4 lanes
// wide - taken as half that)
constexpr double DFT_UNIT = 1.0 / 20000;
// fine bins per coarse bin: 2 Kc (Kc = 1: the coarse bin itself)
int fine_bins(int Kc) { return Kc > 1 ? 2 * Kc : 1; }
// a pilot + data signal whose pilot holds >= 70 % of the power in the band (B1C:
// 72.5 %) is searched on the pilot alone: the data's second component costs twice
// the FFTs for ~1 dB (Pd 0.78 vs 0.57 at 28 dB-Hz, 8 x 10 ms; twice the pilot's
// blocks instead: 0.997 - the receiver's aided searches of 10 ms codes take that)
bool pilot_only(const SigDef& d) { return d.pilot && d.data && d.loop_share >= 0.7; }
}  // namespace

Acquirer::Plan::~Plan() {
    kfft_destroy_plan(fwd);
    kfft_destroy_plan(inv);
    kfft_free(in);
    kfft_free(out);
    kfft_free(tmp);
    kfft_free(res);
}

Acquirer::Acquirer() { plan(NS); }

Acquirer::~Acquirer() = default;

Acquirer::Plan& Acquirer::plan(int ns) {
    std::unique_ptr<Plan>& p = plans_[ns];
    if (!p) {
        p = std::make_unique<Plan>();
        p->n = ns;
        p->in = kfft_alloc_complex(ns);
        p->out = kfft_alloc_complex(ns);
        p->tmp = kfft_alloc_complex(ns);
        p->res = kfft_alloc_complex(ns);
        p->fwd = kfft_plan_dft_1d(ns, p->in, p->out, KFFT_FORWARD);
        p->inv = kfft_plan_dft_1d(ns, p->tmp, p->res, KFFT_BACKWARD);
    }
    return *p;
}

int Acquirer::components(Sig s) {
    const SigDef& d = sig_def(s);
    return d.pilot && d.data && !pilot_only(d) ? 2 : 1;
}

const std::vector<std::vector<cf>>& Acquirer::code_fft(Sig s, int prn, Plan& p) {
    const long long key = static_cast<long long>(sig_index(s)) * 100000 + prn + 1000;
    std::vector<std::vector<cf>>& v = codef_[key];
    if (!v.empty()) return v;
    const SigDef& d = sig_def(s);
    const int ns = p.n;
    // the components: data (or the only one), then the pilot
    std::vector<bool> comp;
    if (!d.pilot) comp = {false};
    else if (d.data && !pilot_only(d)) comp = {false, true};
    else comp = {true};
    for (bool pilot : comp) {
        if (d.bandlimit) {
            const auto rep = get_replica(s, prn, pilot);
            const std::vector<float> smp = rep ? rep->sampled(ns) : std::vector<float>(static_cast<size_t>(ns), 0.0f);
            for (int n = 0; n < ns; n++) {
                p.in[n][0] = smp[static_cast<size_t>(n)];
                p.in[n][1] = 0;
            }
        } else {
            // hard chips at the nominal chip rate
            const auto code = primary_code(s, prn, pilot);
            const int chips = static_cast<int>(code.size());
            for (int n = 0; n < ns; n++) {
                const int chip = chips ? static_cast<int>(static_cast<int64_t>(n) * chips / ns) : 0;
                p.in[n][0] = chips ? static_cast<float>(code[static_cast<size_t>(chip)]) : 0.0f;
                p.in[n][1] = 0;
            }
        }
        kfft_execute(p.fwd);
        std::vector<cf> f(static_cast<size_t>(ns));
        for (int k = 0; k < ns; k++) f[static_cast<size_t>(k)] = std::conj(cf(p.out[k][0], p.out[k][1]));
        v.push_back(std::move(f));
    }
    return v;
}

double Acquirer::threshold(int K, double cells, double pfa) {
    // P(sum of K unit exponentials > y) = e^-y sum_{i<K} y^i / i!  (in logs)
    const double target = std::log(pfa / std::max(1.0, cells));
    auto logq = [K](double y) {
        double lt = 0, mx = -1e300;
        std::vector<double> terms(static_cast<size_t>(K));
        for (int i = 0; i < K; i++) {
            if (i) lt += std::log(y) - std::log(static_cast<double>(i));
            terms[static_cast<size_t>(i)] = lt;
            mx = std::max(mx, lt);
        }
        double s = 0;
        for (double t : terms) s += std::exp(t - mx);
        return -y + mx + std::log(s);
    };
    double lo = K, hi = 60.0 * K + 60;
    for (int it = 0; it < 80; it++) {
        const double mid = 0.5 * (lo + hi);
        if (logq(mid) > target) lo = mid;
        else hi = mid;
    }
    return hi / K;
}

double Acquirer::cost(int K, double span, int Kc, int ns, int comps) {
    Kc = std::clamp(Kc, 1, KC_MAX);
    const double hb = FS / (2.0 * ns);   // the coarse bins' spacing (500 Hz for 1 ms)
    const int nbc = 2 * std::max(0, static_cast<int>(std::floor(span / hb))) + 1;
    if (ns == NS && comps == 1) {
        const double per_block = 2.0 * Kc + nbc * Kc + (Kc > 1 ? nbc * fine_bins(Kc) * (Kc - 1) * NS * DFT_UNIT : 0.0);
        return K * per_block;
    }
    // an ns-point FFT against a 2400-point one
    const double f = ns * std::log2(static_cast<double>(ns)) / (NS * std::log2(static_cast<double>(NS)));
    const double per_block = (2.0 * Kc + comps * nbc * Kc) * f + (Kc > 1 ? comps * nbc * fine_bins(Kc) * (Kc - 1) * ns * DFT_UNIT : 0.0);
    return K * per_block;
}

void Acquirer::search(Sig s, int prn, const cf* x, int K, double f_center, double span, AcqResult* r, double mask_code,
                      double mask_w, int Kc, const int8_t* sec, int sec_len, int sec_c0) {
    Kc = std::clamp(Kc, 1, KC_MAX);
    const SigDef& sd = sig_def(s);
    Plan& pl = plan(period_samples(sd));
    const int ns = pl.n;
    const double T = ns / FS;              // the code period, s
    const double hb = FS / (2.0 * ns);     // half an FFT bin (500 Hz for 1 ms)
    const std::vector<std::vector<cf>>& CC = code_fft(s, prn, pl);
    const int nc = static_cast<int>(CC.size());
    const int J = std::max(0, static_cast<int>(std::floor(span / hb)));
    const int nbc = 2 * J + 1;      // coarse bins, hb apart
    const int nf = fine_bins(Kc);   // the fine ones in each, hb / nf apart: a carrier
    const int nbt = nbc * nf;       // between two loses <= 0.2 dB over the block, one at a
    const double h = hb / nf;       // coarse bin's edge <= 0.9 dB within each period
    grid_.assign(static_cast<size_t>(nbt) * ns, 0.0f);
    X0_.resize(static_cast<size_t>(Kc) * ns);
    X5_.resize(static_cast<size_t>(Kc) * ns);
    cre_.resize(static_cast<size_t>(Kc) * ns);
    cim_.resize(static_cast<size_t>(Kc) * ns);
    sre_.resize(static_cast<size_t>(ns));
    sim_.resize(static_cast<size_t>(ns));
    // fine bin i at (i - (nf - 1) / 2) x h from its coarse bin: the phase step
    // e^-j 2 pi delta x T from one period to the next
    std::vector<float> twr(static_cast<size_t>(nf) * Kc), twi(static_cast<size_t>(nf) * Kc);
    for (int i = 0; i < nf; i++)
        for (int m = 0; m < Kc; m++) {
            const double d = (i - 0.5 * (nf - 1)) * h;
            const double a = -2 * M_PI * d * m * T;
            twr[static_cast<size_t>(i * Kc + m)] = static_cast<float>(std::cos(a));
            twi[static_cast<size_t>(i * Kc + m)] = static_cast<float>(std::sin(a));
        }
    // the mixers to the centre and to centre + hb (continuous over a block)
    const double w0 = -2 * M_PI * f_center / FS, w5 = -2 * M_PI * (f_center + hb) / FS;
    for (int k = 0; k < K; k++) {
        const cf* xb = x + static_cast<size_t>(k) * Kc * ns;
        for (int hh = 0; hh < 2; hh++) {
            const double w = hh ? w5 : w0;
            const cf step = std::polar(1.0f, static_cast<float>(w));
            cf z(1, 0);
            std::vector<cf>& X = hh ? X5_ : X0_;
            for (int m = 0; m < Kc; m++) {
                const cf* xm = xb + static_cast<size_t>(m) * ns;
                for (int n = 0; n < ns; n++) {
                    const cf v = cmul(xm[n], z);
                    pl.in[n][0] = v.real();
                    pl.in[n][1] = v.imag();
                    z = cmul(z, step);
                    if ((n & 255) == 255) z /= std::abs(z);
                }
                kfft_execute(pl.fwd);
                cf* Xm = X.data() + static_cast<size_t>(m) * ns;
                for (int n = 0; n < ns; n++) Xm[n] = cf(pl.out[n][0], pl.out[n][1]);
            }
        }
        for (int j = -J; j <= J; j++) {
            // coarse bin j = centre + j x hb: even j = X0 shifted by j / 2
            // whole bins, odd = X5 by (j - 1) / 2
            const std::vector<cf>& X = (j & 1) ? X5_ : X0_;
            const int mb = (j & 1) ? (j - 1) / 2 : j / 2;
            const int mm = ((mb % ns) + ns) % ns;
            float* gj = &grid_[static_cast<size_t>((j + J) * nf) * ns];
            for (int c = 0; c < nc; c++) {
                const std::vector<cf>& C = CC[static_cast<size_t>(c)];
                for (int m = 0; m < Kc; m++) {
                    const cf* Xm = X.data() + static_cast<size_t>(m) * ns;
                    // two runs without the wrap test
                    auto mulrun = [&](int q0, int q1, int src0) {
                        const cf* __restrict xs = Xm + src0;
                        const cf* __restrict cs = C.data();
                        for (int q = q0; q < q1; q++) {
                            const cf a = xs[q - q0], b = cs[q];
                            pl.tmp[q][0] = a.real() * b.real() - a.imag() * b.imag();
                            pl.tmp[q][1] = a.real() * b.imag() + a.imag() * b.real();
                        }
                    };
                    mulrun(0, ns - mm, mm);
                    mulrun(ns - mm, ns, 0);
                    kfft_execute(pl.inv);
                    float* __restrict cr = cre_.data() + static_cast<size_t>(m) * ns;
                    float* __restrict ci = cim_.data() + static_cast<size_t>(m) * ns;
                    for (int n = 0; n < ns; n++) {
                        cr[n] = pl.res[n][0];
                        ci[n] = pl.res[n][1];
                    }
                }
                // the secondary code's chips off the periods (a sign: exact)
                if (sec && sec_len > 0)
                    for (int m = 0; m < Kc; m++) {
                        if (sec[(sec_c0 + k * Kc + m) % sec_len] >= 0) continue;
                        float* __restrict cr = cre_.data() + static_cast<size_t>(m) * ns;
                        float* __restrict ci = cim_.data() + static_cast<size_t>(m) * ns;
                        for (int n = 0; n < ns; n++) {
                            cr[n] = -cr[n];
                            ci[n] = -ci[n];
                        }
                    }
                if (Kc == 1) {
                    const float* __restrict cr = cre_.data();
                    const float* __restrict ci = cim_.data();
                    for (int n = 0; n < ns; n++) gj[n] += cr[n] * cr[n] + ci[n] * ci[n];
                    continue;
                }
                for (int i = 0; i < nf; i++) {
                    float* __restrict sr = sre_.data();
                    float* __restrict si = sim_.data();
                    std::copy(cre_.begin(), cre_.begin() + ns, sre_.begin());
                    std::copy(cim_.begin(), cim_.begin() + ns, sim_.begin());
                    for (int m = 1; m < Kc; m++) {
                        const float a = twr[static_cast<size_t>(i * Kc + m)], b = twi[static_cast<size_t>(i * Kc + m)];
                        const float* __restrict cr = cre_.data() + static_cast<size_t>(m) * ns;
                        const float* __restrict ci = cim_.data() + static_cast<size_t>(m) * ns;
                        for (int n = 0; n < ns; n++) {
                            sr[n] += cr[n] * a - ci[n] * b;
                            si[n] += cr[n] * b + ci[n] * a;
                        }
                    }
                    float* __restrict g = gj + static_cast<size_t>(i) * ns;
                    for (int n = 0; n < ns; n++) g[n] += sr[n] * sr[n] + si[n] * si[n];
                }
            }
        }
    }
    // peak, mean, and the best elsewhere
    auto cdist = [ns](double a, double b) {
        double d = std::fabs(a - b);
        return std::min(d, ns - d);
    };
    double sum = 0;
    float best = -1;
    int bj = 0, bn = 0;
    for (int j = 0; j < nbt; j++) {
        const float* g = &grid_[static_cast<size_t>(j) * ns];
        for (int n = 0; n < ns; n++) {
            sum += g[n];
            if (mask_code >= 0 && cdist(n, mask_code) <= mask_w) continue;
            if (g[n] > best) {
                best = g[n];
                bj = j;
                bn = n;
            }
        }
    }
    const double mean = sum / (static_cast<double>(nbt) * ns);
    float other = 0, masked = 0;
    for (int j = 0; j < nbt; j++) {
        const float* g = &grid_[static_cast<size_t>(j) * ns];
        for (int n = 0; n < ns; n++) {
            if (mask_code >= 0 && cdist(n, mask_code) <= mask_w) {
                masked = std::max(masked, g[n]);
                continue;
            }
            if (cdist(n, bn) <= 3.5) continue;
            other = std::max(other, g[n]);
        }
    }
    r->sig = s;
    r->prn = prn;
    r->metric = mean > 0 ? best / mean : 0;
    r->second_ratio = other > 0 ? best / other : 0;
    {
        double rs = 0;
        const float* gr = &grid_[static_cast<size_t>(bj) * ns];
        for (int n = 0; n < ns; n++) rs += gr[n];
        r->row_ratio = mean > 0 ? rs / ns / mean : 0;
    }
    r->thresh = threshold(K * nc, static_cast<double>(nbt) * ns, 1e-4);
    r->found = r->metric > r->thresh;
    // sub-sample code phase and sub-bin frequency (parabolas on the magnitude / power)
    const float* g = &grid_[static_cast<size_t>(bj) * ns];
    const double ym = std::sqrt(g[(bn + ns - 1) % ns]), y0 = std::sqrt(g[bn]), yp = std::sqrt(g[(bn + 1) % ns]);
    double dn = 0;
    const double den = ym - 2 * y0 + yp;
    if (den < 0) dn = std::clamp(0.5 * (ym - yp) / den, -0.5, 0.5);
    double cs = bn + dn;
    if (cs < 0) cs += ns;
    r->code_start = cs;
    double df = 0;
    if (bj > 0 && bj < nbt - 1) {
        const double fm = grid_[static_cast<size_t>(bj - 1) * ns + static_cast<size_t>(bn)];
        const double f0 = g[bn];
        const double fp = grid_[static_cast<size_t>(bj + 1) * ns + static_cast<size_t>(bn)];
        const double d2 = fm - 2 * f0 + fp;
        if (d2 < 0) df = std::clamp(0.5 * (fm - fp) / d2, -0.5, 0.5);
    }
    // the rows are evenly spaced: row r at f_center + (r - (nbt - 1) / 2) x h
    r->freq = f_center + h * (bj - 0.5 * (nbt - 1) + df);
    r->bin_hz = h;
    // SNR per Kc periods -> per Hz (1 / T: 30 dB for 1 ms); two components'
    // powers summed over twice the noise: the metric reads their sum's SNR / 2
    const double per_hz = ns == NS ? 30.0 : 10 * std::log10(FS / ns);
    r->cn0 = 10 * std::log10(std::max(1e-3, r->metric - 1)) + per_hz - 10 * std::log10(static_cast<double>(Kc));
    if (nc > 1) r->cn0 += 10 * std::log10(static_cast<double>(nc));
    else if (pilot_only(sd)) r->cn0 += 10 * std::log10(1 / sd.loop_share);   // (the whole signal's)
    // (on the same scale as cn0: the whole signal's)
    r->masked_cn0 = r->cn0 + 10 * std::log10(std::max(1e-3, (mean > 0 ? masked / mean : 0) - 1)) -
                    10 * std::log10(std::max(1e-3, r->metric - 1));
}

}  // namespace gnss
