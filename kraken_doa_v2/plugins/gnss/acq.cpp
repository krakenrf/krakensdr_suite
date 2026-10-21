// Acquisition: parallel code-phase search over Doppler bins (acq.hpp)

#include "acq.hpp"

#include <algorithm>
#include <cmath>

namespace gnss {

namespace {
// the fine-bin DFT's cost per ms term and lag, in 2400-point FFTs (measured
// 1 / 38000 on an x86-64-v3 desktop; NEON is 4 lanes wide - taken as half that)
constexpr double DFT_UNIT = 1.0 / 20000;
// fine bins per 500 Hz coarse bin: 2 Kc (Kc = 1: the coarse bin itself)
int fine_bins(int Kc) { return Kc > 1 ? 2 * Kc : 1; }
}  // namespace

Acquirer::Acquirer() {
    in_ = kfft_alloc_complex(NS);
    out_ = kfft_alloc_complex(NS);
    tmp_ = kfft_alloc_complex(NS);
    res_ = kfft_alloc_complex(NS);
    fwd_ = kfft_plan_dft_1d(NS, in_, out_, KFFT_FORWARD);
    inv_ = kfft_plan_dft_1d(NS, tmp_, res_, KFFT_BACKWARD);
}

Acquirer::~Acquirer() {
    kfft_destroy_plan(fwd_);
    kfft_destroy_plan(inv_);
    kfft_free(in_);
    kfft_free(out_);
    kfft_free(tmp_);
    kfft_free(res_);
}

const std::vector<cf>& Acquirer::code_fft(int prn) {
    std::vector<cf>& f = codef_[prn];
    if (!f.empty()) return f;
    const auto code = ca_code(prn);
    for (int n = 0; n < NS; n++) {
        const int chip = static_cast<int>(static_cast<int64_t>(n) * CODE_LEN / NS);
        in_[n][0] = code[static_cast<size_t>(chip)];
        in_[n][1] = 0;
    }
    kfft_execute(fwd_);
    f.resize(NS);
    for (int k = 0; k < NS; k++) f[static_cast<size_t>(k)] = std::conj(cf(out_[k][0], out_[k][1]));
    return f;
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

double Acquirer::cost(int K, double span, int Kc) {
    Kc = std::clamp(Kc, 1, KC_MAX);
    const int nbc = 2 * std::max(0, static_cast<int>(std::floor(span / 500.0))) + 1;
    const double per_block = 2.0 * Kc + nbc * Kc + (Kc > 1 ? nbc * fine_bins(Kc) * (Kc - 1) * NS * DFT_UNIT : 0.0);
    return K * per_block;
}

void Acquirer::search(int prn, const cf* x, int K, double f_center, double span, AcqResult* r, double mask_code,
                      double mask_w, int Kc) {
    Kc = std::clamp(Kc, 1, KC_MAX);
    const std::vector<cf>& C = code_fft(prn);
    const int J = std::max(0, static_cast<int>(std::floor(span / 500.0)));
    const int nbc = 2 * J + 1;      // coarse bins, 500 Hz apart
    const int nf = fine_bins(Kc);   // the fine ones in each, 500 / nf Hz apart: a carrier
    const int nbt = nbc * nf;       // between two loses <= 0.2 dB over the block, one at a
    const double h = 500.0 / nf;    // coarse bin's edge <= 0.9 dB within each ms
    grid_.assign(static_cast<size_t>(nbt) * NS, 0.0f);
    X0_.resize(static_cast<size_t>(Kc) * NS);
    X5_.resize(static_cast<size_t>(Kc) * NS);
    cre_.resize(static_cast<size_t>(Kc) * NS);
    cim_.resize(static_cast<size_t>(Kc) * NS);
    sre_.resize(NS);
    sim_.resize(NS);
    // fine bin i at (i - (nf - 1) / 2) x h from its coarse bin: the phase step
    // e^-j 2 pi delta x 1 ms from one ms to the next
    std::vector<float> twr(static_cast<size_t>(nf) * Kc), twi(static_cast<size_t>(nf) * Kc);
    for (int i = 0; i < nf; i++)
        for (int m = 0; m < Kc; m++) {
            const double d = (i - 0.5 * (nf - 1)) * h;
            const double a = -2 * M_PI * d * m * 1e-3;
            twr[static_cast<size_t>(i * Kc + m)] = static_cast<float>(std::cos(a));
            twi[static_cast<size_t>(i * Kc + m)] = static_cast<float>(std::sin(a));
        }
    // the mixers to the centre and to centre + 500 Hz (continuous over a block)
    const double w0 = -2 * M_PI * f_center / FS, w5 = -2 * M_PI * (f_center + 500) / FS;
    for (int k = 0; k < K; k++) {
        const cf* xb = x + static_cast<size_t>(k) * Kc * NS;
        for (int hh = 0; hh < 2; hh++) {
            const double w = hh ? w5 : w0;
            const cf step = std::polar(1.0f, static_cast<float>(w));
            cf z(1, 0);
            std::vector<cf>& X = hh ? X5_ : X0_;
            for (int m = 0; m < Kc; m++) {
                const cf* xm = xb + static_cast<size_t>(m) * NS;
                for (int n = 0; n < NS; n++) {
                    const cf v = cmul(xm[n], z);
                    in_[n][0] = v.real();
                    in_[n][1] = v.imag();
                    z = cmul(z, step);
                    if ((n & 255) == 255) z /= std::abs(z);
                }
                kfft_execute(fwd_);
                cf* Xm = X.data() + static_cast<size_t>(m) * NS;
                for (int n = 0; n < NS; n++) Xm[n] = cf(out_[n][0], out_[n][1]);
            }
        }
        for (int j = -J; j <= J; j++) {
            // coarse bin j = centre + j x 500 Hz: even j = X0 shifted by j / 2
            // kHz bins, odd = X5 by (j - 1) / 2
            const std::vector<cf>& X = (j & 1) ? X5_ : X0_;
            const int mb = (j & 1) ? (j - 1) / 2 : j / 2;
            const int mm = ((mb % NS) + NS) % NS;
            for (int m = 0; m < Kc; m++) {
                const cf* Xm = X.data() + static_cast<size_t>(m) * NS;
                // two runs without the wrap test
                auto mulrun = [&](int q0, int q1, int src0) {
                    const cf* __restrict xs = Xm + src0;
                    const cf* __restrict cs = C.data();
                    for (int q = q0; q < q1; q++) {
                        const cf a = xs[q - q0], b = cs[q];
                        tmp_[q][0] = a.real() * b.real() - a.imag() * b.imag();
                        tmp_[q][1] = a.real() * b.imag() + a.imag() * b.real();
                    }
                };
                mulrun(0, NS - mm, mm);
                mulrun(NS - mm, NS, 0);
                kfft_execute(inv_);
                float* __restrict cr = cre_.data() + static_cast<size_t>(m) * NS;
                float* __restrict ci = cim_.data() + static_cast<size_t>(m) * NS;
                for (int n = 0; n < NS; n++) {
                    cr[n] = res_[n][0];
                    ci[n] = res_[n][1];
                }
            }
            float* gj = &grid_[static_cast<size_t>((j + J) * nf) * NS];
            if (Kc == 1) {
                const float* __restrict cr = cre_.data();
                const float* __restrict ci = cim_.data();
                for (int n = 0; n < NS; n++) gj[n] += cr[n] * cr[n] + ci[n] * ci[n];
                continue;
            }
            for (int i = 0; i < nf; i++) {
                float* __restrict sr = sre_.data();
                float* __restrict si = sim_.data();
                std::copy(cre_.begin(), cre_.begin() + NS, sre_.begin());
                std::copy(cim_.begin(), cim_.begin() + NS, sim_.begin());
                for (int m = 1; m < Kc; m++) {
                    const float a = twr[static_cast<size_t>(i * Kc + m)], b = twi[static_cast<size_t>(i * Kc + m)];
                    const float* __restrict cr = cre_.data() + static_cast<size_t>(m) * NS;
                    const float* __restrict ci = cim_.data() + static_cast<size_t>(m) * NS;
                    for (int n = 0; n < NS; n++) {
                        sr[n] += cr[n] * a - ci[n] * b;
                        si[n] += cr[n] * b + ci[n] * a;
                    }
                }
                float* __restrict g = gj + static_cast<size_t>(i) * NS;
                for (int n = 0; n < NS; n++) g[n] += sr[n] * sr[n] + si[n] * si[n];
            }
        }
    }
    // peak, mean, and the best elsewhere
    auto cdist = [](double a, double b) {
        double d = std::fabs(a - b);
        return std::min(d, NS - d);
    };
    double sum = 0;
    float best = -1;
    int bj = 0, bn = 0;
    for (int j = 0; j < nbt; j++) {
        const float* g = &grid_[static_cast<size_t>(j) * NS];
        for (int n = 0; n < NS; n++) {
            sum += g[n];
            if (mask_code >= 0 && cdist(n, mask_code) <= mask_w) continue;
            if (g[n] > best) {
                best = g[n];
                bj = j;
                bn = n;
            }
        }
    }
    const double mean = sum / (static_cast<double>(nbt) * NS);
    float other = 0;
    for (int j = 0; j < nbt; j++) {
        const float* g = &grid_[static_cast<size_t>(j) * NS];
        for (int n = 0; n < NS; n++) {
            if (cdist(n, bn) <= 3.5) continue;
            if (mask_code >= 0 && cdist(n, mask_code) <= mask_w) continue;
            other = std::max(other, g[n]);
        }
    }
    r->prn = prn;
    r->metric = mean > 0 ? best / mean : 0;
    r->second_ratio = other > 0 ? best / other : 0;
    r->thresh = threshold(K, static_cast<double>(nbt) * NS, 1e-4);
    r->found = r->metric > r->thresh;
    // sub-sample code phase and sub-bin frequency (parabolas on the magnitude / power)
    const float* g = &grid_[static_cast<size_t>(bj) * NS];
    const double ym = std::sqrt(g[(bn + NS - 1) % NS]), y0 = std::sqrt(g[bn]), yp = std::sqrt(g[(bn + 1) % NS]);
    double dn = 0;
    const double den = ym - 2 * y0 + yp;
    if (den < 0) dn = std::clamp(0.5 * (ym - yp) / den, -0.5, 0.5);
    double cs = bn + dn;
    if (cs < 0) cs += NS;
    r->code_start = cs;
    double df = 0;
    if (bj > 0 && bj < nbt - 1) {
        const double fm = grid_[static_cast<size_t>(bj - 1) * NS + static_cast<size_t>(bn)];
        const double f0 = g[bn];
        const double fp = grid_[static_cast<size_t>(bj + 1) * NS + static_cast<size_t>(bn)];
        const double d2 = fm - 2 * f0 + fp;
        if (d2 < 0) df = std::clamp(0.5 * (fm - fp) / d2, -0.5, 0.5);
    }
    // the rows are evenly spaced: row r at f_center + (r - (nbt - 1) / 2) x h
    r->freq = f_center + h * (bj - 0.5 * (nbt - 1) + df);
    // SNR per Kc ms -> per Hz
    r->cn0 = 10 * std::log10(std::max(1e-3, r->metric - 1)) + 30 - 10 * std::log10(static_cast<double>(Kc));
}

}  // namespace gnss
