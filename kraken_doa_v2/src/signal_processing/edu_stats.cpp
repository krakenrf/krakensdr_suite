// Educational mode: noise statistics of the raw 8091 samples (edu_stats.hpp;
// docs/dev/educational-doa.md)
#include "signal_processing/edu_stats.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <limits>

// pffft is linked statically; on _WIN32 its header declares dllimport unless
// told otherwise (the Makefile passes it; this covers another build line)
#if defined(_WIN32) && !defined(PFFFT_STATIC_DEFINE)
#define PFFFT_STATIC_DEFINE
#endif
#include "pffft.h"

namespace edu_stats {

namespace {

constexpr double PI = 3.14159265358979323846;
constexpr double RAD2DEG = 180.0 / PI;
const float NaNf = std::numeric_limits<float>::quiet_NaN();
const double NaN = std::numeric_limits<double>::quiet_NaN();

using clk = std::chrono::steady_clock;
double ms_since(clk::time_point& t) {
    const clk::time_point now = clk::now();
    const double ms = std::chrono::duration<double, std::milli>(now - t).count();
    t = now;
    return ms;
}

// population moments of the byte values from their histogram
Moments moments(const std::array<uint32_t, 256>& h, int n) {
    Moments m;
    double s1 = 0.0;
    for (int v = 0; v < 256; v++) s1 += static_cast<double>(h[v]) * v;
    m.mean = s1 / n;
    double c2 = 0.0, c3 = 0.0, c4 = 0.0;
    for (int v = 0; v < 256; v++) {
        if (!h[v]) continue;
        const double d = v - m.mean, d2 = d * d, w = static_cast<double>(h[v]);
        c2 += w * d2;
        c3 += w * d2 * d;
        c4 += w * d2 * d2;
    }
    c2 /= n;
    c3 /= n;
    c4 /= n;
    m.std = std::sqrt(c2);
    if (c2 > 0.0) {
        m.skew = c3 / (c2 * m.std);
        m.kurt = c4 / (c2 * c2) - 3.0;
    } else {
        m.skew = m.kurt = NaN;
    }
    return m;
}

// atan2 to ~1e-7 rad (float): atan on [0, 1] by Abramowitz & Stegun 4.4.49
// (|error| <= 2e-8), folded into the four quadrants. ~5x faster than
// std::atan2 here, where it runs once per FFT bin per channel
inline float fast_atan2(float y, float x) {
    const float ax = std::fabs(x), ay = std::fabs(y);
    const float mx = std::max(ax, ay), mn = std::min(ax, ay);
    if (!(mx > 0.0f)) return 0.0f;
    const float t = mn / mx, t2 = t * t;
    float a = 0.0028662257f;
    a = a * t2 - 0.0161657367f;
    a = a * t2 + 0.0429096138f;
    a = a * t2 - 0.0752896400f;
    a = a * t2 + 0.1065626393f;
    a = a * t2 - 0.1420889944f;
    a = a * t2 + 0.1999355085f;
    a = a * t2 - 0.3333314528f;
    a = (a * t2 + 1.0f) * t;
    if (ay > ax) a = 1.57079632679f - a;
    if (x < 0.0f) a = 3.14159265359f - a;
    return y < 0.0f ? -a : a;
}

}  // namespace

Workspace::Workspace() = default;

Workspace::~Workspace() {
    if (setup_) pffft_destroy_setup(static_cast<PFFFT_Setup*>(setup_));
    for (float* b : {ref_, buf_, prod_, work_})
        if (b) pffft_aligned_free(b);
}

bool Workspace::ensure(int m) {
    if (m == m_ && setup_) return true;
    if (setup_) pffft_destroy_setup(static_cast<PFFFT_Setup*>(setup_));
    for (float* b : {ref_, buf_, prod_, work_})
        if (b) pffft_aligned_free(b);
    setup_ = nullptr;
    ref_ = buf_ = prod_ = work_ = nullptr;
    m_ = 0;
    PFFFT_Setup* s = pffft_new_setup(m, PFFFT_COMPLEX);
    if (!s) return false;
    setup_ = s;
    const size_t bytes = sizeof(float) * 2 * static_cast<size_t>(m);
    ref_ = static_cast<float*>(pffft_aligned_malloc(bytes));
    buf_ = static_cast<float*>(pffft_aligned_malloc(bytes));
    prod_ = static_cast<float*>(pffft_aligned_malloc(bytes));
    work_ = static_cast<float*>(pffft_aligned_malloc(bytes));
    if (!ref_ || !buf_ || !prod_ || !work_) return false;
    m_ = m;
    return true;
}

bool compute(const uint8_t* const* iq, int channels, int n, const Params& p, Workspace& ws, Result& out,
             Timing* timing) {
    out.channels = 0;
    out.n = 0;
    if (timing) *timing = Timing();
    if (!iq || channels < 1 || channels > MAX_CHANNELS || n < 1 || n > MAX_SAMPLES) return false;
    for (int c = 0; c < channels; c++)
        if (!iq[c]) return false;
    if (p.acf_lags < 0 || p.acf_lags > MAX_ACF_LAG || p.xcorr_lags < 0 || p.xcorr_lags > MAX_XCORR_LAG ||
        p.window < 0 || p.window > MAX_WINDOW)
        return false;
    const int K = p.acf_lags, L = p.xcorr_lags;
    const int W = std::min(p.window, n);
    const int anchor = p.anchor < 0 ? n / 2 : std::min(p.anchor, n - 1);
    // linear correlation for every lag read: m >= n + max(L, K)
    const int m = pffft_nearest_transform_size(n + std::max(L, K), PFFFT_COMPLEX, 1);
    if (m < n + std::max(L, K) || !ws.ensure(m)) return false;
    PFFFT_Setup* setup = static_cast<PFFFT_Setup*>(ws.setup_);

    clk::time_point t0 = clk::now(), t = t0;
    Timing tm;
    out.ch.resize(static_cast<size_t>(channels));
    out.n = n;
    out.acf_lags = K;
    out.xcorr_lags = L;
    out.window = W;
    out.anchor = anchor;
    out.significance = 1.0 / std::sqrt(static_cast<double>(n));

    // histograms and moments
    for (int c = 0; c < channels; c++) {
        ChannelStats& cs = out.ch[c];
        cs.hist_i.fill(0);
        cs.hist_q.fill(0);
        const uint8_t* b = iq[c];
        for (int k = 0; k < n; k++) {
            cs.hist_i[b[2 * k]]++;
            cs.hist_q[b[2 * k + 1]]++;
        }
        cs.i = moments(cs.hist_i, n);
        cs.q = moments(cs.hist_q, n);
        cs.clipped_i = cs.hist_i[0] + cs.hist_i[255];
        cs.clipped_q = cs.hist_q[0] + cs.hist_q[255];
        cs.clip_frac = (static_cast<double>(cs.clipped_i) + cs.clipped_q) / (2.0 * n);
    }
    tm.hist_ms = ms_since(t);

    const double inv_m = 1.0 / m;
    double e0 = 0.0;
    for (int c = 0; c < channels; c++) {
        ChannelStats& cs = out.ch[c];
        // DC-removed samples, zero-padded, forward (channel 0 straight into ref_)
        float* x = c == 0 ? ws.ref_ : ws.buf_;
        const float mi = static_cast<float>(cs.i.mean), mq = static_cast<float>(cs.q.mean);
        const uint8_t* b = iq[c];
        double e = 0.0;
        for (int k = 0; k < n; k++) {
            const float re = static_cast<float>(b[2 * k]) - mi, im = static_cast<float>(b[2 * k + 1]) - mq;
            x[2 * k] = re;
            x[2 * k + 1] = im;
            e += static_cast<double>(re) * re + static_cast<double>(im) * im;
        }
        std::memset(x + 2 * static_cast<size_t>(n), 0, sizeof(float) * 2 * static_cast<size_t>(m - n));
        // alignment window (its start needs this channel's lag: filled below)
        pffft_transform_ordered(setup, x, x, ws.work_, PFFFT_FORWARD);
        if (c == 0) e0 = e;
        tm.fft_ms += ms_since(t);

        // autocorrelation: IFFT |X|^2
        float* pr = ws.prod_;
        for (int k = 0; k < m; k++) {
            const float re = x[2 * k], im = x[2 * k + 1];
            pr[2 * k] = re * re + im * im;
            pr[2 * k + 1] = 0.0f;
        }
        pffft_transform_ordered(setup, pr, pr, ws.work_, PFFFT_BACKWARD);
        cs.acf_mag.assign(static_cast<size_t>(K + 1), NaNf);
        cs.acf_re.assign(static_cast<size_t>(K + 1), NaNf);
        if (e > 0.0) {
            const double r0 = pr[0] * inv_m > 0.0 ? pr[0] * inv_m : e;
            for (int k = 0; k <= K; k++) {
                const double re = pr[2 * k] * inv_m / r0, im = pr[2 * k + 1] * inv_m / r0;
                cs.acf_mag[k] = static_cast<float>(std::sqrt(re * re + im * im));
                cs.acf_re[k] = static_cast<float>(re);
            }
        }

        if (c == 0) {
            cs.xcorr_mag.clear();
            cs.peak_lag = cs.peak_lag_parabolic = 0.0f;
            cs.peak_mag = e > 0.0 ? 1.0f : NaNf;
            cs.peak_phase_deg = e > 0.0 ? 0.0f : NaNf;
            tm.corr_ms += ms_since(t);
            continue;
        }

        // cross-correlation against channel 0: IFFT(X_i conj(X_0)) at lag l = index l mod m
        const float* r = ws.ref_;
        for (int k = 0; k < m; k++) {
            const float ar = x[2 * k], ai = x[2 * k + 1], br = r[2 * k], bi = r[2 * k + 1];
            pr[2 * k] = ar * br + ai * bi;
            pr[2 * k + 1] = ai * br - ar * bi;
        }
        pffft_transform_ordered(setup, pr, pr, ws.work_, PFFFT_BACKWARD);
        cs.xcorr_mag.assign(static_cast<size_t>(2 * L + 1), NaNf);
        cs.peak_lag = cs.peak_lag_parabolic = cs.peak_mag = cs.peak_phase_deg = NaNf;
        if (!(e > 0.0 && e0 > 0.0)) {
            tm.corr_ms += ms_since(t);
            continue;
        }
        const double scale = inv_m / std::sqrt(e * e0);
        int best = 0;
        double best_mag = -1.0;
        for (int l = -L; l <= L; l++) {
            const size_t idx = static_cast<size_t>(l < 0 ? l + m : l);
            const double re = pr[2 * idx] * scale, im = pr[2 * idx + 1] * scale;
            const double mag = std::sqrt(re * re + im * im);
            cs.xcorr_mag[static_cast<size_t>(l + L)] = static_cast<float>(mag);
            if (mag > best_mag) {
                best_mag = mag;
                best = l;
            }
        }
        {
            const size_t idx = static_cast<size_t>(best < 0 ? best + m : best);
            cs.peak_mag = static_cast<float>(best_mag);
            cs.peak_phase_deg = static_cast<float>(std::atan2(pr[2 * idx + 1], pr[2 * idx]) * RAD2DEG);
        }
        // parabola through |c| at the peak and its neighbours
        double frac = 0.0;
        if (best > -L && best < L) {
            const double y0 = cs.xcorr_mag[best - 1 + L], y1 = cs.xcorr_mag[best + L], y2 = cs.xcorr_mag[best + 1 + L];
            const double den = y0 - 2.0 * y1 + y2;
            if (den < 0.0) frac = std::clamp(0.5 * (y0 - y2) / den, -0.5, 0.5);
        }
        cs.peak_lag_parabolic = static_cast<float>(best + frac);
        tm.corr_ms += ms_since(t);

        // phase-slope refinement: G(k) = X_i conj(X_0) ~ |X|^2 e^(-j 2 pi f D)
        // (f = signed bin / m). Remove the integer lag and the mean phase, then
        // fit the residual phase against f (weighted least squares, weights
        // |G| capped at 4x their mean so a few strong bins can't dominate)
        {
            const double step = 2.0 * PI * best / m;   // e^(+j 2 pi k best / m) removes the integer lag
            const std::complex<double> rs(std::cos(step), std::sin(step));
            std::complex<double> rot(1.0, 0.0), acc(0.0, 0.0);
            double wsum = 0.0;
            // pass 1: derotated G into prod_ (it no longer holds anything needed), mean phase
            for (int k = 0; k < m; k++) {
                const double ar = x[2 * k], ai = x[2 * k + 1], br = r[2 * k], bi = r[2 * k + 1];
                const std::complex<double> g(ar * br + ai * bi, ai * br - ar * bi);
                const std::complex<double> h = g * rot;
                rot *= rs;
                if ((k & 1023) == 1023) rot /= std::sqrt(std::norm(rot));
                pr[2 * k] = static_cast<float>(h.real());
                pr[2 * k + 1] = static_cast<float>(h.imag());
                acc += h;
                wsum += std::sqrt(std::norm(h));
            }
            const double phi0 = std::arg(acc);
            const float c0 = static_cast<float>(std::cos(phi0)), s0 = static_cast<float>(-std::sin(phi0));
            const float cap = static_cast<float>(4.0 * wsum / m);
            // pass 2: weighted least squares of the residual phase against the signed bin
            double sw = 0.0, sf = 0.0, sp = 0.0, sff = 0.0, sfp = 0.0;
            for (int k = 0; k < m; k++) {
                const float hr = pr[2 * k] * c0 - pr[2 * k + 1] * s0, hi = pr[2 * k] * s0 + pr[2 * k + 1] * c0;
                const float w = std::min(std::sqrt(hr * hr + hi * hi), cap);
                if (!(w > 0.0f)) continue;
                const double ph = fast_atan2(hi, hr);
                const double f = (k < m / 2 ? k : k - m);
                sw += w;
                sf += w * f;
                sp += w * ph;
                sff += w * f * f;
                sfp += w * f * ph;
            }
            const double den = sff - sf * sf / std::max(sw, 1e-300);
            double lag = cs.peak_lag_parabolic;
            if (sw > 0.0 && den > 0.0) {
                const double slope = (sfp - sf * sp / sw) / den;   // rad per bin
                const double delta = -slope * m / (2.0 * PI);
                if (std::abs(delta) < 0.75) lag = best + delta;
            }
            cs.peak_lag = static_cast<float>(lag);
        }
        tm.refine_ms += ms_since(t);
    }

    // alignment windows: W DC-removed I values from anchor + round(lag)
    for (int c = 0; c < channels; c++) {
        ChannelStats& cs = out.ch[c];
        const double lag = c == 0 || !std::isfinite(cs.peak_lag) ? 0.0 : cs.peak_lag;
        long long start = anchor + std::llround(lag);
        start = std::clamp<long long>(start, 0, n - W);
        cs.window_start = static_cast<int>(start);
        cs.window.resize(static_cast<size_t>(W));
        const float mi = static_cast<float>(cs.i.mean);
        for (int w = 0; w < W; w++) cs.window[w] = static_cast<float>(iq[c][2 * (start + w)]) - mi;
    }
    out.channels = channels;
    tm.total_ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
    if (timing) *timing = tm;
    return true;
}

}  // namespace edu_stats
