// The second look: see secondlook.hpp (what it is), docs/dev/plugin-morse.md
// (the measurements). Ported from the offline prototype (job e4d82b8e
// proto/secondlook.py); the constants are its, each with its reason.
#include "secondlook.hpp"

#include "kraken_dsp.hpp"
#include "kraken_fft.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <new>
#include <string>
#include <type_traits>

namespace morse {

namespace {

bool fdebug() {
    static const bool on = std::getenv("MORSE_FDEBUG") != nullptr;
    return on;
}
double db(double p) { return 10.0 * std::log10(p + 1e-30); }
double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// --- the receiver's own computations as rx.cpp does them (copies: rx.cpp's
// are internal to it and stay as they were) -----------------------------------
constexpr int WARM = 20;               // ticks before a fresh observable's levels are valid (rx.cpp)
constexpr double MIN_CONTRAST_DB = 4;  // (rx.cpp: levels_of)
constexpr double MAX_RANGE_DB = 60;
constexpr float GATED = -400;          // a level not counted (rx.cpp)
constexpr int NDT = 31;                // the discriminator's +-5 kHz filter (rx.cpp: Obs)
constexpr int NW = 3 * TICK;           // the observables' low-pass, +-125 Hz (rx.cpp: Obs)
const std::vector<float>& dtaps() {
    static const std::vector<float> t = kp::fir_lowpass(NDT, 5000.0f, static_cast<float>(FS2));
    return t;
}
const std::vector<float>& wtaps() {
    static const std::vector<float> t = kp::fir_lowpass(NW, 125.0f, static_cast<float>(FS2));
    return t;
}

// the FM observable (rx.cpp's Obs, its SRC_FM path) from discriminator
// samples: |sum d e^-jwt|^2 low-passed to +-125 Hz per tick, in the five
// variants (coherent over VC ticks, then the power averaged over VS)
class FmObs {
public:
    FmObs(double f, int64_t t0) : t_(t0) {
        wr_.assign(2 * NW, kp::cf(0, 0));
        stu_ = std::polar(1.0f, static_cast<float>(-2.0 * M_PI * f / FS2));
    }
    int64_t t() const { return t_; }
    bool push(float d, float* lvl) {
        wr_[static_cast<size_t>(wp_)] = wr_[static_cast<size_t>(wp_ + NW)] = d * ru_;
        if (++wp_ == NW) wp_ = 0;
        ru_ *= stu_;
        if (++tn_ < TICK) return false;
        tn_ = 0;
        ru_ /= std::abs(ru_);
        const auto& wt = wtaps();
        const kp::cf* h = &wr_[static_cast<size_t>(wp_)];
        float re = 0, im = 0;
        for (int k = 0; k < NW; k++) {
            re += wt[static_cast<size_t>(k)] * h[k].real();
            im += wt[static_cast<size_t>(k)] * h[k].imag();
        }
        const kp::cf v = kp::cf(re, im) * static_cast<float>(TICK);
        const int s32 = static_cast<int>(t_ % 32), s16 = static_cast<int>(t_ % 16);
        const bool exact = t_ % 1024 == 0;   // the running sums recomputed now and then (rounding)
        for (int q = 0; q < NVAR; q++) {
            const int C = VC[q], S = VS[q];
            kp::cf& cs = csum_[q];
            if (exact) {
                cs = v;
                for (int j = 1; j < C; j++) cs += cring_[(s32 + 32 - j) % 32];
            } else {
                cs += v - cring_[(s32 + 32 - C) % 32];
            }
            const float p = std::norm(cs) / (static_cast<float>(C) * C * TICK * TICK);
            double& ps = psum_[q];
            ps += p - pring_[q][(s16 + 16 - S) % 16];
            pring_[q][s16] = p;
            if (exact) {
                ps = 0;
                for (int j = 0; j < S; j++) ps += pring_[q][(s16 + 16 - j) % 16];
            }
            if (ps < 0) ps = 0;
            lvl[q] = static_cast<float>(db(ps / S));
        }
        cring_[s32] = v;
        t_++;
        return true;
    }

private:
    std::vector<kp::cf> wr_;
    int wp_ = 0, tn_ = 0;
    int64_t t_ = 0;
    std::complex<float> ru_{1, 0}, stu_{1, 0};
    kp::cf cring_[32] = {};
    kp::cf csum_[NVAR] = {};
    float pring_[NVAR][16] = {};
    double psum_[NVAR] = {};
};

// the two levels of a window by Otsu's threshold (rx.cpp: levels_of - its
// histogram of 0.25 dB bins, its d'; GATED values not counted); lo, hi and
// dprime only (dprime 0: no two levels - fewer than 100 values, or under
// MIN_CONTRAST_DB apart)
Levels levels_of(const float* v, int n) {
    Levels L;
    float vmin = 1e9f, vmax = -1e9f;
    int have = 0;
    for (int i = 0; i < n; i++) {
        if (v[i] <= GATED) continue;
        vmin = std::min(vmin, v[i]);
        vmax = std::max(vmax, v[i]);
        have++;
    }
    if (have < 100) return L;
    vmin = std::max(vmin, vmax - static_cast<float>(MAX_RANGE_DB));
    if (vmax - vmin < MIN_CONTRAST_DB) return L;
    const int NB = std::min(240, static_cast<int>((vmax - vmin) / 0.25f) + 1);
    const float bw = (vmax - vmin) / NB + 1e-6f;
    double hn[240] = {}, hs[240] = {}, hq[240] = {};
    for (int i = 0; i < n; i++) {
        if (v[i] <= GATED) continue;
        const float x = std::max(vmin, v[i]);
        const int b = std::min(NB - 1, static_cast<int>((x - vmin) / bw));
        hn[b] += 1;
        hs[b] += x;
        hq[b] += static_cast<double>(x) * x;
    }
    const double N = static_cast<double>(have);
    double tot = 0, totq = 0;
    for (int b = 0; b < NB; b++) tot += hs[b], totq += hq[b];
    double n0 = 0, s0 = 0, q0 = 0, best = -1;
    for (int b = 0; b + 1 < NB; b++) {
        n0 += hn[b];
        s0 += hs[b];
        q0 += hq[b];
        const double n1 = N - n0;
        if (n0 < 1 || n1 < 1) continue;
        const double m0 = s0 / n0, m1 = (tot - s0) / n1;
        const double bv = n0 * n1 * (m1 - m0) * (m1 - m0);
        if (bv > best) {
            best = bv;
            L.lo = m0;
            L.hi = m1;
            L.sd_hi = std::sqrt(std::max(0.0, (totq - q0) / n1 - m1 * m1));
            L.sd_lo = std::sqrt(std::max(0.0, q0 / n0 - m0 * m0));
        }
    }
    L.contrast = L.hi - L.lo;
    L.dprime = L.contrast / std::sqrt(0.5 * (L.sd_hi * L.sd_hi + L.sd_lo * L.sd_lo) + 0.01);
    return L;
}

// the letter / word gap cut, dots: between a letter gap (3) and a word gap (7)
constexpr double SL_WCUT = 5.0;
// the gap in a letter / between letters, dots: between 1 and 3
constexpr double SL_LETTER_CUT = 2.0;
// a mark is a dot when |m/u - 1| <= 0.5, a dash when |m/u - 3| <= 1.2; a gap
// fits 1 dot +-0.6 or 3 dots +-1.5 - the stream's own fit tolerances
// (decode_run): marks +-5 % and jitter, the detector's edges. A gap of 4.5 -
// 5 dots is no gap of a letter or between letters (3.8 WPM id, tune, id: a
// mark at the ID's pitch 4.9 dots before the second ID read "EPJ1S")
constexpr double SL_DOT_TOL = 0.5, SL_DASH_TOL = 1.2, SL_INTRA_TOL = 0.6, SL_CHAR_TOL = 1.5;
// how far back the look may reach, dots (a word gap stops it first; more
// than 3 letters of the heaviest kind)
constexpr double SL_LOOKBACK_U = 40;
constexpr double SL_LOOKBACK_S = 0.3;
// a word shorter than a callsign (3 letters) is not looked at again
constexpr int SL_MIN_LETTERS = 3;
// a mark's pitch is looked for within +-300 Hz of the word's (past the
// observable's filter) and must be the word's own: within 3 Hz or a quarter of
// its own resolution (1 / its length). One oscillator keys the ID; a tune's
// note at another pitch is further
constexpr double SL_PITCH_LOOK = 300, SL_PITCH_TOL_HZ = 3.0, SL_PITCH_TOL_BINS = 0.25;
// the head in question: the decoder's letters holding its first 3 marks (its
// levels turn valid ~3 marks into the ID - MIN_MARKS - and the start is
// replayed with what it knew then)
constexpr int SL_HEAD_MARKS = 3;
// no carrier: the channel's power 6 dB under the word's own carrier level -
// noise alone is >= 10 dB under it at the lowest C/N0 of the envelope
// (50 dBHz in +-5 kHz). Without a carrier the discriminator's noise is as loud
// as a mark: no mark there, and nothing before it is the word's
constexpr double SL_CARRIER_DOWN_DB = 6.0;
// the word's pitch: of its 3 strongest discriminator lines 300 Hz apart (past
// the observable's filter) the one whose levels are clearest (d') - a CTCSS
// line in the tone range is steady, not keyed
constexpr int SL_PITCH_CANDS = 3;
// the word's pitch and its candidates' clarity from its last 2^17 samples at
// most (8.2 s: a longer word - 5 characters under ~10 WPM - is not read whole
// for them; a keyed oscillator over 8 s still outweighs a tune's 0.4 s note).
// The look's worst cost: a 40 s word took 110 ms and 28 MB with the whole span
// in one transform (with the cap and the other cost work: 18 ms, least of 5,
// machine loaded). Without the cap set 3's LL7OHS was re-read "ETLL7OHS".
constexpr int SL_LINES_N = 1 << 17;
// a word read on the AM tone / sideband observable is an FM transmitter's
// when the discriminator's pitch is its tone or half of it within
// SL_FM_TONE_HZ (measured: 0.05 - 0.1 Hz apart; an A2A fox's discriminator
// lines: >= 300 Hz), or when the discriminator keys it: its clearest line's
// d' at least SL_FM_DPRIME (an A2A fox's lines: 2.5 - 3.4, noise; FM foxes
// read on the sideband observable with its tone 43 - 450 Hz from the pitch or
// its double: P7PKY, RV0GR, IY8QR - an FM ID through the discriminator: 10)
constexpr double SL_FM_TONE_HZ = 10.0, SL_FM_DPRIME = 5.0;
constexpr double SL_PITCH_SEP_HZ = 300;
// A note is preceded or followed at once by sound at another pitch; a mark of
// the code has quiet on EVERY pitch on both sides (or carrier-up). The walk
// takes a mark only if the stretch right before it and the gap after it are
// quiet in the discriminator's audio (SL_AUD_LO - SL_AUD_HI Hz: every pitch of
// the tone range, the sub-tone's band left out): their power under the middle
// (dB) of the word's own gaps and marks in that band. Edges: SL_QUIET_GUARD_U
// dots (2 ticks at least) off each mark; the stretch before: SL_QUIET_BEFORE_U
// dots. (3 WPM, tune, id: the tune's last note at the ID's pitch, a dot long,
// then a pause of a letter gap - "GF4R" read "EGF4R")
constexpr double SL_AUD_LO = 300, SL_AUD_HI = 3000;
constexpr double SL_QUIET_GUARD_U = 0.25, SL_QUIET_BEFORE_U = 0.5;
// the word's marks must stand this far over its gaps in that band, dB (else
// the test is not made for the word)
constexpr double SL_QUIET_MIN_DB = 6.0;
// No evidence is not evidence against: a stretch is measured on its clean
// ticks only - the carrier up, and not in the SL_QUIET_SETTLE ticks after a
// tick without it (the audio filters' tick of settling reaches back into the
// noise: 10 WPM keyed 0.05 s after carrier-up, the first tick up -6.6 dB
// against a quiet level of -9.8, the K's dash taken for a note and "K1ABC"
// published as "A1ABC") - and on SL_QUIET_MIN_TICKS of them at least, else
// it cannot tell. Carrier-up right before a mark is no sound at another pitch
constexpr int SL_QUIET_SETTLE = 3, SL_QUIET_MIN_TICKS = 2;
// sound beside a mark: its stretch SL_QUIET_OVER_DB over the loudest the
// word's own body shows between its marks (measured alike, SL_QUIET_MIN_GAPS
// stretches at least, else no test)
constexpr double SL_QUIET_OVER_DB = 3.0;
constexpr int SL_QUIET_MIN_GAPS = 3;
// No evidence is not evidence for either: a mark the stream's word does not
// have (one the walk would add in front of it) is quiet beside it only where
// a note would have shown - the threshold (reference + SL_QUIET_OVER_DB) this
// far under the word's own marks in that band. A tune's note can be weaker
// than the ID's marks (the kit's foxes: notes at 1500 Hz deviation, the ID at
// 2673 Hz, 5 dB) - 8 dB leaves 3 dB for such a note to stand over the
// threshold. No reference or no room: cannot tell (tune, id at 3 - 6 WPM, the
// tune's last note at the ID's pitch a dot long: "K1ABC" -> "EK1ABC")
constexpr double SL_QUIET_ROOM_DB = 8.0;
// samples used after the word's last mark: fewer than the 5 dots the stream
// waits before it gives the word
constexpr double SL_AFTER_U = 4.0;
// the spectra: 32768 points at 16 kHz, 0.49 Hz bins (a mark of the range,
// <= 1.82 s, fits one; the word's span: the next power of 2 over it, as the
// prototype's)
constexpr int SL_NFFT = 32768;
// the history kept for it per channel with a tone: 48 s (a 6-character
// callsign at 3 WPM takes up to ~40 s, plus the word gap before it)
constexpr int64_t SL_HIST_TICKS = 12000;
// the level index -> its centre, raw ticks: a level of span s (VC + VS - 1
// ticks, behind the observable's 1.5-tick low-pass) is centred (s + 1) / 2
// ticks back
constexpr int sl_shift(int span) { return (span + 1) / 2; }

// in[i] = (x[i] - m) * numpy's hanning(n)[i] = 0.5 - 0.5 cos(2 pi i / (n - 1)):
// the cosine by a rotation, renormalised every 1024 points (not a cos() per point)
void sl_hann(const float* x, int n, double m, float* in) {
    const std::complex<double> st = std::polar(1.0, 2 * M_PI / (n - 1));
    std::complex<double> z(1, 0);
    for (int i = 0; i < n; i++) {
        in[i] = static_cast<float>((x[i] - m) * (0.5 - 0.5 * z.real()));
        z *= st;
        if ((i & 1023) == 1023) z = std::polar(1.0, 2 * M_PI * (i + 1) / (n - 1));
    }
}

// a biquad (RBJ's cookbook, Q 1/sqrt 2) at FS2, transposed direct form II
struct SlBiquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    static SlBiquad make(double f, bool high) {
        const double w = 2 * M_PI * f / FS2, cw = std::cos(w), al = std::sin(w) / (2 * M_SQRT1_2), a0 = 1 + al;
        SlBiquad q;
        const double g = high ? (1 + cw) / 2 : (1 - cw) / 2;
        q.b0 = static_cast<float>(g / a0);
        q.b1 = static_cast<float>((high ? -2 * g : 2 * g) / a0);
        q.b2 = q.b0;
        q.a1 = static_cast<float>(-2 * cw / a0);
        q.a2 = static_cast<float>((1 - al) / a0);
        return q;
    }
    float step(float x) {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// an n-point real transform's buffers and plan, each freed by its own member
// (a throw while the next is allocated leaks none)
struct SlFft {
    struct FreeBuf {
        void operator()(void* p) const { kfft_free(p); }
    };
    struct FreePlan {
        void operator()(kfft_plan p) const { kfft_destroy_plan(p); }
    };
    const int n;
    std::unique_ptr<float, FreeBuf> in;
    std::unique_ptr<kfft_complex, FreeBuf> out;
    std::unique_ptr<std::remove_pointer_t<kfft_plan>, FreePlan> plan;
    explicit SlFft(int n_)
        : n(n_), in(kfft_alloc_real(static_cast<size_t>(n_))), out(kfft_alloc_complex(static_cast<size_t>(n_ / 2 + 1))),
          plan(kfft_plan_dft_r2c_1d(n_, in.get(), out.get())) {
        if (!in || !out || !plan) throw std::bad_alloc();
    }
    // |FFT|^2 of x[0..m) (mean removed, Hann over m, zero-padded to n), added into P (n / 2 + 1 bins)
    void power_add(const float* x, int m, std::vector<double>& P) {
        double mean = 0;
        for (int i = 0; i < m; i++) mean += x[i];
        mean /= m;
        float* a = in.get();
        sl_hann(x, m, mean, a);
        for (int i = m; i < n; i++) a[i] = 0;
        kfft_execute(plan.get());
        const kfft_complex* o = out.get();
        for (int k = 0; k <= n / 2; k++)
            P[static_cast<size_t>(k)] += static_cast<double>(o[k][0]) * o[k][0] + static_cast<double>(o[k][1]) * o[k][1];
    }
};
// the transforms, one per length, made once (not a plan's set-up - its
// twiddles - per look; a 40 s word's look 24 -> 18 ms, least of 5 under load):
// 32768 points (a mark's), 65536 and 131072 (a word's span), 3.4 MB together
SlFft& sl_fft(int n = SL_NFFT) {
    static SlFft f15(SL_NFFT), f16(2 * SL_NFFT), f17(4 * SL_NFFT);
    return n <= SL_NFFT ? f15 : n <= 2 * SL_NFFT ? f16 : f17;
}
constexpr double SL_DF = static_cast<double>(FS2) / SL_NFFT;

// the peak's frequency (Hz) around bin k of P (parabola through the logs)
double sl_peak(const std::vector<double>& P, int k) {
    const double a = std::log(P[static_cast<size_t>(k - 1)] + 1e-30), b = std::log(P[static_cast<size_t>(k)] + 1e-30),
                 c = std::log(P[static_cast<size_t>(k + 1)] + 1e-30);
    const double den = a - 2 * b + c;
    const double dk = den != 0 ? 0.5 * (a - c) / den : 0.0;
    return (k + std::clamp(dk, -0.5, 0.5)) * SL_DF;
}

// the strongest discriminator line of x[0..n) (one mark) within lo .. hi Hz (NaN: too short / long)
double sl_pitch_of(const float* x, int n, double lo, double hi) {
    if (n < 256 || n > SL_NFFT) return std::nan("");
    std::vector<double> P(SL_NFFT / 2 + 1, 0.0);
    sl_fft().power_add(x, n, P);
    // numpy searchsorted(f, lo) - the first bin at or above
    const int k0 = std::max(1, static_cast<int>(std::ceil(lo / SL_DF))), k1 = std::min(SL_NFFT / 2 - 1, static_cast<int>(std::ceil(hi / SL_DF)));
    if (k1 <= k0) return std::nan("");
    int k = k0;
    for (int i = k0; i < k1; i++)
        if (P[static_cast<size_t>(i)] > P[static_cast<size_t>(k)]) k = i;
    return sl_peak(P, k);
}

// the strongest SL_PITCH_CANDS lines of x[0..n) (the word's span) in the tone
// range, strongest first: ONE transform over the whole span (a keyed
// oscillator adds up coherently over all its marks, a tune's 0.4 s note does
// not - in Hann segments of 2 s, power-averaged, a note became a candidate
// keyed clearer than the ID, "EQ4BON" stayed). At most SL_LINES_N points (the
// caller's): its buffers, for this call only, 1.5 MB
std::vector<double> sl_lines(const float* x, int n) {
    std::vector<double> out;
    if (n < 256) return out;
    int nfft = SL_NFFT;
    while (nfft < n) nfft *= 2;
    const double df = static_cast<double>(FS2) / nfft;
    std::vector<double> P(static_cast<size_t>(nfft / 2 + 1), 0.0);
    if (nfft <= 4 * SL_NFFT) sl_fft(nfft).power_add(x, n, P);
    else SlFft(nfft).power_add(x, n, P);
    auto peak = [&](int k) {
        const double a = std::log(P[static_cast<size_t>(k - 1)] + 1e-30), b = std::log(P[static_cast<size_t>(k)] + 1e-30),
                     c = std::log(P[static_cast<size_t>(k + 1)] + 1e-30);
        const double den = a - 2 * b + c;
        const double dk = den != 0 ? 0.5 * (a - c) / den : 0.0;
        return (k + std::clamp(dk, -0.5, 0.5)) * df;
    };
    const int k0 = static_cast<int>(TONE_LO_HZ / df), k1 = static_cast<int>(TONE_HI_HZ / df);
    std::vector<double> Q(P.begin() + k0, P.begin() + k1);
    const int w = static_cast<int>(SL_PITCH_SEP_HZ / df);
    for (int c = 0; c < SL_PITCH_CANDS; c++) {
        int k = 0;
        for (int i = 1; i < static_cast<int>(Q.size()); i++)
            if (Q[static_cast<size_t>(i)] > Q[static_cast<size_t>(k)]) k = i;
        if (Q[static_cast<size_t>(k)] <= 0) break;
        out.push_back(peak(k0 + k));
        for (int i = std::max(0, k - w); i <= std::min(static_cast<int>(Q.size()) - 1, k + w); i++) Q[static_cast<size_t>(i)] = 0;
    }
    return out;
}

// runs of a key: (on, start, length)
struct SlRun { bool on; int a, n; };
std::vector<SlRun> sl_runs(const std::vector<uint8_t>& on) {
    std::vector<SlRun> r;
    int a = 0;
    for (int i = 1; i <= static_cast<int>(on.size()); i++)
        if (i == static_cast<int>(on.size()) || on[static_cast<size_t>(i)] != on[static_cast<size_t>(a)]) {
            r.push_back({on[static_cast<size_t>(a)] != 0, a, i - a});
            a = i;
        }
    return r;
}
// the dot length u and the lengthening b (ticks) of marks [a, e): dot = u + b,
// dash = 3u + b, gap in a letter u - b, between letters 3u - b (least squares,
// the classes at the running u, b; from the stream's unit u0)
void sl_fit_ub(const std::vector<std::pair<int, int>>& mk, double u0, double& u, double& b) {
    u = u0;
    b = 0;
    for (int it = 0; it < 4; it++) {
        double s11 = 0, s12 = 0, s22 = 0, r1 = 0, r2 = 0;
        int ny = 0;
        auto row = [&](double x1, double x2, double y) {
            s11 += x1 * x1, s12 += x1 * x2, s22 += x2 * x2, r1 += x1 * y, r2 += x2 * y;
            ny++;
        };
        for (size_t i = 0; i < mk.size(); i++) {
            const double L = mk[i].second - mk[i].first;
            row((L - b) < 2 * u ? 1 : 3, 1, L);
            if (i + 1 < mk.size()) {
                const double g = mk[i + 1].first - mk[i].second;
                const double gu = (g + b) / u;
                if (gu < SL_LETTER_CUT) row(1, -1, g);
                else if (gu < SL_WCUT) row(3, -1, g);
            }
        }
        if (ny < 4) break;
        const double det = s11 * s22 - s12 * s12;
        if (std::fabs(det) < 1e-9) break;
        const double un = (r1 * s22 - r2 * s12) / det, bn = (s11 * r2 - s12 * r1) / det;
        if (!(un >= 0.5 * u0 && un <= 2 * u0)) break;
        u = un;
        b = std::clamp(bn, -0.5 * un, 0.5 * un);
    }
}

constexpr float SL_Q = 32767.0f / static_cast<float>(M_PI);
// the history is kept this much longer than the look may use (ticks: 1 s) -
// the look's window is counted from the word, not from the end of the input
// block it came in (a live block is up to 16384 samples, 0.5 s), so what it
// sees does not depend on where the host's blocks end
constexpr int64_t SL_HIST_SLACK = 250;

// a word's second look
struct SlRes {
    int sl = 0;                      // 0 not looked at, 1 read the same, 2 a new reading
    bool start = false;              // its start seen: a word gap / carrier-up / a mark not its own before it
    std::string text, code;          // the new reading
    int64_t a = 0;                   // ... its first mark (stream ticks)
};

}  // namespace

class SecondLook {
public:
    explicit SecondLook(const SlView& v);
    // the channel's samples since the last call into the history
    void sync(const SlView& v);
    void look(const Word& w, const SlView& c, SlRes& r) const;

private:
    std::vector<int16_t> d_;         // the discriminator per sample (+-pi), SL_HIST_TICKS * TICK
    std::vector<float> p_;           // the power through its filter per tick (sum), SL_HIST_TICKS
    int64_t first_ = 0;              // the first sample index held
    int64_t next_ = 0;               // the next sample index to keep
    double acc_ = 0;
    std::vector<kp::cf> dh_;         // the discriminator's filter (rx.cpp's Obs: its own copy)
    int dp_ = 0;
    kp::cf zprev_{0, 0};
    void keep(int64_t n, kp::cf z);
};

// the calling thread's CPU time, ms (MORSE_FDEBUG's figure only - never a decision)
static double sl_cpu_ms() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
#else
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

bool second_off() {
    static const bool b = std::getenv("MORSE_NOSECOND") != nullptr;
    return b;
}

// the history from the channel's kept samples on (a fresh discriminator:
// valid after its filter's length)
SecondLook::SecondLook(const SlView& v) {
    d_.assign(static_cast<size_t>(SL_HIST_TICKS + SL_HIST_SLACK) * TICK, 0);
    p_.assign(static_cast<size_t>(SL_HIST_TICKS + SL_HIST_SLACK), 0.0f);
    dh_.assign(2 * NDT, kp::cf(0, 0));
    next_ = std::max<int64_t>(0, v.n2 - v.kept_n);
    first_ = next_ + NDT;
    sync(v);
}

void SecondLook::sync(const SlView& v) {
    // (a host block longer than the receiver's 9 s of kept samples - the host's
    // are 0.5 s at most: the history starts again)
    if (v.n2 - next_ > v.kept_n) {
        next_ = v.n2 - v.kept_n;
        first_ = next_ + NDT;
        acc_ = 0;
    }
    for (; next_ < v.n2; next_++) keep(next_, v.kept[static_cast<size_t>(next_ % v.kept_n)]);
}

// one sample: the discriminator (rx.cpp's Obs: its +-5 kHz filter, the
// phase step), kept as int16 (+-pi), and the power through that filter
// summed per tick (the carrier's level)
void SecondLook::keep(int64_t n, kp::cf z) {
    dh_[static_cast<size_t>(dp_)] = z;
    dh_[static_cast<size_t>(dp_ + NDT)] = z;
    dp_ = (dp_ + 1) % NDT;
    const kp::cf* h = &dh_[static_cast<size_t>(dp_)];
    const auto& t = dtaps();
    float re = 0, im = 0;
    for (int k = 0; k < NDT; k++) {
        re += t[static_cast<size_t>(k)] * h[k].real();
        im += t[static_cast<size_t>(k)] * h[k].imag();
    }
    const kp::cf zf(re, im);
    const float d = std::arg(zf * std::conj(zprev_));
    zprev_ = zf;
    const int64_t N = static_cast<int64_t>(d_.size());
    d_[static_cast<size_t>(n % N)] = static_cast<int16_t>(std::lround(std::clamp(d * SL_Q, -32767.0f, 32767.0f)));
    acc_ += std::norm(zf);
    if ((n + 1) % TICK == 0) {
        p_[static_cast<size_t>((n / TICK) % static_cast<int64_t>(p_.size()))] = static_cast<float>(acc_);
        acc_ = 0;
    }
}

void SecondLook::look(const Word& w, const SlView& c, SlRes& r) const {
    // an FM transmitter's word: keyed on the discriminator's tone, or on
    // its sidebands / AM-detected tone on a carrier whose keying the
    // discriminator has read, or under a sub-tone (an FM fox's 3 WPM ID
    // read on the AM tone observable, its discriminator vetoed for
    // minutes). Never a keyed carrier (A1A) or an AM tone with no FM
    // keying (A2A): those pass untouched
    const bool fm = c.src == SRC_FM || (c.src >= SRC_TONE && (c.fm_read || c.ctcss > 0));
    if (!fm || w.unit_ticks <= 0 || c.smooth <= 0) return;
    std::vector<std::string> Dl;
    {
        size_t p = 0;
        while (p < w.code.size()) {
            const size_t q = w.code.find(' ', p);
            const std::string x = w.code.substr(p, q == std::string::npos ? std::string::npos : q - p);
            if (!x.empty()) Dl.push_back(x);
            if (q == std::string::npos) break;
            p = q + 1;
        }
    }
    if (static_cast<int>(Dl.size()) < SL_MIN_LETTERS) return;
    const double clk0 = sl_cpu_ms();
    const char* why = "";
    const char* stop = "";
    double pitch = 0, hist_s = 0, bestd = 0;
    std::string own;
    int qneg = 0;                    // quiet tests that said "not quiet" inside the stream's word (debug: an invariant)
    auto done = [&]() {
        if (!fdebug()) return;
        const double ms = sl_cpu_ms() - clk0;
        // (times: input seconds, as the decoder's own log shows them)
        const double ta = (c.tick_origin + static_cast<double>(w.a) * TICK * DEC) / FS, te = (c.tick_origin + static_cast<double>(w.e) * TICK * DEC) / FS;
        std::fprintf(stderr, "SECOND ch%d %.3f..%.3f %s -> %s why %s stop %s pitch %.1f d' %.2f hist %.2f s start %d src %d tone %.1f%s%s qneg %d ms %.1f\n", c.chan,
                     ta, te, w.text.c_str(), r.sl == 2 ? r.text.c_str() : own.empty() ? "-" : own.c_str(), why, stop, pitch, bestd,
                     hist_s, r.start, c.src, c.tone, c.fm_read ? " fm-read" : "", c.ctcss > 0 ? " sub-tone" : "", qneg, ms);
    };
    const double u0 = w.unit_ticks;
    const int shw = sl_shift(c.smooth);
    // the widest level used: the candidates' (variant 1) and those under half a dot
    int shu = sl_shift(VC[1] + VS[1] - 1);
    for (int v = 0; v < NVAR; v++)
        if (VC[v] + VS[v] - 1 <= std::max(3.0, 0.5 * u0) || v == 0) shu = std::max(shu, sl_shift(VC[v] + VS[v] - 1));
    // raw ticks (tick r: samples [r TICK, (r + 1) TICK)); the word [k0, k1),
    // the window [kw0, kw1] - counted from the word, the same whatever the
    // input's blocks: from SL_LOOKBACK before it (within the history's last
    // SL_HIST_TICKS) to SL_AFTER_U dots after it, or the carrier's drop if
    // sooner (a word given at a transmission's end comes before 4 dots more)
    const int64_t k0 = w.a - shw, k1 = w.e - shw;
    const int64_t kwmax = k1 + static_cast<int64_t>(std::ceil(SL_AFTER_U * u0));
    const int64_t n_old = std::max({first_, c.n2 - static_cast<int64_t>(d_.size()), (kwmax + shu + 1 - SL_HIST_TICKS) * TICK});
    const int64_t r_old = (n_old + TICK - 1) / TICK;
    const int64_t h0 = std::max(r_old, k0 - static_cast<int64_t>(std::ceil(SL_LOOKBACK_U * u0 + SL_LOOKBACK_S / TICK_S)) - WARM);
    const int64_t kw0 = h0 + WARM;
    if (kw0 >= k0 || (k1 + shu + 1) * TICK > c.n2) {
        why = "no history";
        return done();
    }
    // the carrier: a tick SL_CARRIER_DOWN_DB under the word's own level (its
    // median over the word) has none
    auto pdb = [&](int64_t r) { return static_cast<float>(db(p_[static_cast<size_t>(r % static_cast<int64_t>(p_.size()))] / TICK)); };
    double ref;
    {
        std::vector<double> span;
        for (int64_t r = k0; r < k1; r++) span.push_back(pdb(r));
        ref = median_of(span);
    }
    int64_t kw1 = k1;
    while (kw1 < kwmax && !(pdb(kw1) < ref - SL_CARRIER_DOWN_DB)) {
        if ((kw1 + 1 + shu + 1) * TICK > c.n2) {
            why = "no history";
            return done();
        }
        kw1++;
    }
    const int nt = static_cast<int>(kw1 - kw0 + 1);
    const int ntw = nt;
    const int64_t r_end = kw1;
    // the discriminator over [h0, kw1 + shu] ticks
    const int64_t sa = h0 * TICK, se = (kw1 + shu + 1) * TICK;
    // (one buffer for every look, kept: no fresh pages per look)
    static std::vector<float> d;
    if (d.size() < static_cast<size_t>(se - sa)) d.resize(static_cast<size_t>(se - sa));
    {
        const int64_t N = static_cast<int64_t>(d_.size());
        // (the ring in at most two runs: no division per sample)
        for (int64_t n = sa; n < se;) {
            const int64_t q = n % N, run = std::min(se - n, N - q);
            const int16_t* src = &d_[static_cast<size_t>(q)];
            float* dst = &d[static_cast<size_t>(n - sa)];
            for (int64_t i = 0; i < run; i++) dst[i] = src[i] / SL_Q;
            n += run;
        }
    }
    auto dat = [&](int64_t n) { return d.data() + (n - sa); };
    std::vector<uint8_t> gated(static_cast<size_t>(nt), 0);
    for (int i = 0; i < nt; i++) gated[static_cast<size_t>(i)] = pdb(kw0 + i) < ref - SL_CARRIER_DOWN_DB;
    auto gat = [&](int64_t r) { return gated[static_cast<size_t>(r - kw0)] != 0; };
    // the FM observable at pitch f, every variant, centred on raw ticks [kw0, r_end]
    // ... from tick t0 (its levels valid WARM ticks later), stored for [ra, rb]
    auto observe_from = [&](double f, std::vector<float> (&V)[NVAR], int64_t t0, int64_t ra, int64_t rb) {
        for (auto& x : V) x.assign(static_cast<size_t>(nt), 0.0f);
        FmObs o(f, t0);
        float out[NVAR];
        const int64_t ne = std::min(se, (rb + shu + 1) * TICK);
        for (int64_t n = t0 * TICK; n < ne; n++) {
            if (!o.push(d[static_cast<size_t>(n - sa)], out)) continue;
            const int64_t j = o.t() - 1;
            for (int v = 0; v < NVAR; v++) {
                const int64_t r = j - sl_shift(VC[v] + VS[v] - 1);
                if (r >= ra && r <= rb) V[v][static_cast<size_t>(r - kw0)] = out[v];
            }
        }
    };
    auto observe = [&](double f, std::vector<float> (&V)[NVAR]) { observe_from(f, V, h0, kw0, r_end); };
    // the two levels of V over [ra, rb) (the word's span) where the carrier is up
    auto levels_in = [&](const std::vector<float>& V, int64_t ra, int64_t rb) {
        std::vector<float> b;
        for (int64_t r = ra; r < rb; r++)
            if (!gat(r)) b.push_back(V[static_cast<size_t>(r - kw0)]);
        return levels_of(b.data(), static_cast<int>(b.size()));
    };
    auto levels_span = [&](const std::vector<float>& V) { return levels_in(V, k0, k1); };
    // the pitch: of the strongest lines in the word's span (its last
    // SL_LINES_N samples at most: from tick g0 on), the one that keys clearest
    const int64_t g0 = std::max(k0, k1 - (SL_LINES_N - TICK / 2) / TICK);
    const bool part = g0 > k0;
    const int64_t i0 = g0 * TICK + TICK / 2, i1 = k1 * TICK + TICK / 2;
    std::vector<float> V[NVAR], Vc[NVAR];
    for (double f : sl_lines(dat(i0), static_cast<int>(i1 - i0))) {
        if (part) observe_from(f, Vc, std::max(h0, g0 - WARM), g0, k1 - 1);
        else observe(f, Vc);
        const Levels L = levels_in(Vc[1], g0, k1);
        if (fdebug() && std::getenv("MORSE_SLDEBUG"))
            std::fprintf(stderr, "  SL cand %.1f d' %.2f lo %.1f hi %.1f (window %.2f..%.2f, word %.2f..%.2f)\n", f, L.dprime, L.lo, L.hi, kw0 * TICK_S,
                         kw1 * TICK_S, k0 * TICK_S, k1 * TICK_S);
        if (L.dprime > 0 && L.dprime > bestd) {
            bestd = L.dprime;
            pitch = f;
            for (int v = 0; v < NVAR; v++) V[v].swap(Vc[v]);
        }
    }
    if (bestd <= 0) {
        why = "no pitch";
        return done();
    }
    if (part) observe(pitch, V);
    // a word not read on the discriminator: an FM transmitter's only if the
    // discriminator keys at its tone (an FM tone through the AM / sideband
    // detector shows at twice its pitch: 3 WPM, 721.3 Hz read at 1442.7) or
    // keys it clearly (SL_FM_DPRIME) -
    // the receiver's own "the discriminator read the keying" flag stays on
    // for an A2A fox after an FM one (its lines: 1333 - 2270 Hz, its tone 1000)
    if (c.src != SRC_FM && std::fabs(pitch - c.tone) > SL_FM_TONE_HZ && std::fabs(2 * pitch - c.tone) > SL_FM_TONE_HZ && bestd < SL_FM_DPRIME) {
        why = "not FM";
        return done();
    }
    // the variant: the clearest whose span keeps within half a dot
    int bv = -1;
    Levels L;
    for (int v = 0; v < NVAR; v++) {
        if (VC[v] + VS[v] - 1 > std::max(3.0, 0.5 * u0) && v != 0) continue;
        const Levels Lv = levels_span(V[v]);
        if (Lv.dprime > 0 && (bv < 0 || Lv.dprime > L.dprime)) bv = v, L = Lv;
    }
    if (bv < 0) {
        why = "no levels";
        return done();
    }
    const std::vector<float>& lv = V[bv];
    const double thr = 0.5 * (L.lo + L.hi);
    std::vector<uint8_t> on(static_cast<size_t>(ntw));
    for (int i = 0; i < ntw; i++) on[static_cast<size_t>(i)] = lv[static_cast<size_t>(i)] > thr && !gated[static_cast<size_t>(i)];
    std::vector<std::pair<int, int>> mk;           // raw ticks [a, e) - kw0
    for (const auto& r : sl_runs(on))
        if (r.on) mk.emplace_back(r.a, r.a + r.n);
    const int a0 = static_cast<int>(k0 - kw0), a1 = static_cast<int>(k1 - kw0);
    // the word's own marks: within its span (the first one left out: the head is what is in question)
    int nb = 0, ib = -1;
    for (int i = 0; i < static_cast<int>(mk.size()); i++)
        if (mk[static_cast<size_t>(i)].second > a0 && mk[static_cast<size_t>(i)].first < a1 + 1) {
            if (ib < 0) ib = i;
            nb++;
        }
    if (nb < 3) {
        why = "few marks";
        return done();
    }
    const std::vector<std::pair<int, int>> body1(mk.begin() + ib + 1, mk.begin() + ib + nb);
    double u = u0, b = 0;
    sl_fit_ub(body1, u0, u, b);
    // a mark's pitch: its distance from the word's (NaN: none)
    std::vector<double> m_dev(mk.size(), std::nan(""));
    std::vector<uint8_t> m_done(mk.size(), 0);
    auto props = [&](int i) {
        if (m_done[static_cast<size_t>(i)]) return;
        m_done[static_cast<size_t>(i)] = 1;
        const int a = mk[static_cast<size_t>(i)].first, e = mk[static_cast<size_t>(i)].second;
        const int64_t xa = (kw0 + a) * TICK + TICK / 2, xe = (kw0 + e) * TICK + TICK / 2;
        m_dev[static_cast<size_t>(i)] = sl_pitch_of(dat(xa), static_cast<int>(xe - xa), pitch - SL_PITCH_LOOK, pitch + SL_PITCH_LOOK) - pitch;
    };
    // the word's own pitch as its marks show it (each mark measured alike)
    std::vector<double> devs;
    for (int i = ib + 1; i < ib + nb; i++) {
        props(i);
        if (std::isfinite(m_dev[static_cast<size_t>(i)])) devs.push_back(m_dev[static_cast<size_t>(i)]);
    }
    if (devs.empty()) {
        why = "no mark pitch";
        return done();
    }
    const double p_ref = median_of(devs);
    // the discriminator's audio power per tick (every pitch, SL_AUD_LO -
    // SL_AUD_HI Hz), computed where asked: a tick of the filters' settling
    // first (the 300 Hz high-pass's start 46 dB down by then)
    auto aud = [&](int i) -> double {
        static const SlBiquad H = SlBiquad::make(SL_AUD_LO, true), Lp = SlBiquad::make(SL_AUD_HI, false);
        SlBiquad h1 = H, h2 = H, l1 = Lp;
        const int64_t t0 = (kw0 + i) * TICK, w0 = std::max(sa, t0 - TICK);
        double e = 0;
        for (int64_t n = w0; n < t0 + TICK; n++) {
            const float y = l1.step(h2.step(h1.step(d[static_cast<size_t>(n - sa)])));
            if (n >= t0) e += static_cast<double>(y) * y;
        }
        return e / TICK;
    };
    std::vector<float> audc(static_cast<size_t>(ntw), -1.0f);
    auto audt = [&](int i) {
        float& c = audc[static_cast<size_t>(i)];
        if (c < 0) c = static_cast<float>(aud(i));
        return static_cast<double>(c);
    };
    const int qg = std::max(2, static_cast<int>(std::lround(SL_QUIET_GUARD_U * u)));
    const int qb = std::max(1, static_cast<int>(std::lround(SL_QUIET_BEFORE_U * u)));
    // a tick with no carrier in the SL_QUIET_SETTLE ticks up to it (from the
    // window's start on)
    auto near_down = [&](int i) {
        for (int k = std::max(0, i - SL_QUIET_SETTLE); k <= std::min(i, ntw - 1); k++)
            if (gated[static_cast<size_t>(k)]) return true;
        return false;
    };
    // the mean power over the clean ticks of [a, e) (16 ticks at most, spread
    // over it), dB (NaN: fewer than SL_QUIET_MIN_TICKS clean ones)
    auto aud_db = [&](int a, int e) {
        double sum = 0;
        int n = 0;
        a = std::max(a, 0), e = std::min(e, ntw);
        const int step = std::max(1, (e - a) / 16);
        for (int i = a; i < e; i += step)
            if (!near_down(i)) sum += audt(i), n++;
        return n >= SL_QUIET_MIN_TICKS ? 10 * std::log10(sum / n + 1e-30) : std::nan("");
    };
    // the word's own gaps and marks in that band (the ticks off their edges,
    // 64 of each at most, spread over the word)
    double quiet_db = std::nan(""), mark_db = std::nan("");
    {
        std::vector<int> gt, mt;
        for (int i = ib; i < ib + nb; i++) {
            const auto& m = mk[static_cast<size_t>(i)];
            for (int k = m.first + qg; k < m.second - qg; k++) mt.push_back(k);
            if (i + 1 < ib + nb)
                for (int k = m.second + qg; k < mk[static_cast<size_t>(i + 1)].first - qg; k++) gt.push_back(k);
        }
        auto med_db = [&](const std::vector<int>& t) {
            std::vector<double> v;
            const size_t step = std::max<size_t>(1, t.size() / 64);
            for (size_t j = 0; j < t.size(); j += step)
                if (!gated[static_cast<size_t>(t[j])]) v.push_back(10 * std::log10(audt(t[j]) + 1e-30));
            return v.size() >= 8 ? median_of(v) : std::nan("");
        };
        const double gdb = med_db(gt), mdb = med_db(mt);
        mark_db = mdb;
        // the loudest the word's own body shows between its marks, measured
        // as the walk measures (the stretch before each mark, the gap after
        // the one before it): noise in a gap is not a note - only a level
        // over all of them is (A4DEF, 5 WPM, C/N0 40: a noisy gap inside the
        // "4" over the midpoint of the gaps' and marks' medians - "ADEF"
        // adopted, nothing named). The body: the marks after the head's
        // SL_HEAD_MARKS (what is in question)
        std::vector<double> G;
        for (int i = ib + SL_HEAD_MARKS; i < ib + nb; i++) {
            const auto& m = mk[static_cast<size_t>(i)];
            const int lo_b = i >= 2 ? mk[static_cast<size_t>(i - 2)].second + qg : 0;
            for (double v : {aud_db(std::max(lo_b, m.first - qg - qb), m.first - qg), aud_db(mk[static_cast<size_t>(i - 1)].second + qg, m.first - qg)})
                if (std::isfinite(v)) G.push_back(v);
        }
        if (std::isfinite(gdb) && std::isfinite(mdb) && mdb - gdb >= SL_QUIET_MIN_DB && static_cast<int>(G.size()) >= SL_QUIET_MIN_GAPS)
            quiet_db = *std::max_element(G.begin(), G.end());
    }
    // Each test of a mark: +1 the word's own, -1 not its own (measured), 0
    // cannot tell. The ticks [a, e) quiet on every pitch: their clean ticks'
    // power more than SL_QUIET_OVER_DB over the loudest the word's own body
    // shows between its marks: sound beside the mark (-1), else quiet (+1);
    // too few clean ticks: 0; with rise_ok, a stretch that holds the
    // carrier's rise: +1. No level for the word (its marks not
    // SL_QUIET_MIN_DB over its gaps in that band, or too few gaps): the test
    // is not made. A mark of the stream's word (added false): the stream's
    // own reading stands in for the missing measurement - +1 (E6TNE, a 5 Hz
    // deviation fox, keeps its cure); a mark the walk would add: 0
    auto quiet = [&](int a, int e, bool rise_ok, bool added) {
        if (!std::isfinite(quiet_db)) return added ? 0 : 1;
        if (rise_ok && !added) {
            // a stretch before the stream's mark that holds the carrier's
            // rise: carrier-up before it, quiet - its ticks after the rise
            // still settle (R3MVZ, 16 WPM, keyed 0.05 s after carrier-up,
            // C/N0 44: 4 clean ticks loud, the R's first dot "not own", N3MVZ
            // read from a right R3MVZ)
            for (int k = std::max(0, a); k < std::min(e, ntw); k++)
                if (gated[static_cast<size_t>(k)] || near_down(k)) return 1;
        } else if (rise_ok) {
            // before an added mark the rise is quiet only with no more than
            // the settling ticks after it to the stretch's end; else its clean
            // ticks are measured (carrier-up, 0.15 s of a buzz at another
            // pitch, a dot at the ID's: "EK1ABC")
            for (int k = std::min(e, ntw) - 1; k >= std::max(0, a - SL_QUIET_SETTLE); k--)
                if (gated[static_cast<size_t>(k)]) {
                    if (e - 1 - k <= SL_QUIET_SETTLE) return 1;
                    break;
                }
        }
        const double v = aud_db(a, e);
        if (!std::isfinite(v)) return 0;
        if (v > quiet_db + SL_QUIET_OVER_DB) return -1;
        if (added && !(mark_db - quiet_db - SL_QUIET_OVER_DB >= SL_QUIET_ROOM_DB)) return 0;
        return 1;
    };
    // a mark is the word's own: a dot or a dash long (-1 if not), at its pitch
    // (-1 off it, 0 if it could not be measured) - the prototype's mark-level
    // test changed no outcome: removed; in the walk the gap after it must fit
    // too. A run no longer than the level's smoothing (2 ticks at least) is
    // below what the level resolves: noise in a gap or a mark, cannot tell
    // (A4DEF, 5 WPM, C/N0 40: a 1-tick run inside the "4" taken as a mark not
    // the word's - "ADEF" adopted, nothing named)
    const int min_run = std::max(2, VC[bv] + VS[bv] - 1);
    auto own_mark = [&](int i) {
        const int a = mk[static_cast<size_t>(i)].first, e = mk[static_cast<size_t>(i)].second;
        if (e - a <= min_run) return 0;
        props(i);
        const double m = (e - a - b) / u;
        const bool fit_m = std::fabs(m - 1) <= SL_DOT_TOL || std::fabs(m - 3) <= SL_DASH_TOL;
        const double tol = std::max(SL_PITCH_TOL_HZ, SL_PITCH_TOL_BINS / ((e - a) * TICK_S));
        if (!fit_m) return -1;
        if (!std::isfinite(m_dev[static_cast<size_t>(i)])) return 0;
        return std::fabs(m_dev[static_cast<size_t>(i)] - p_ref) <= tol ? 1 : -1;
    };
    // the last mark of the word, then back while the gaps are no word gap
    // and every mark is the word's, with the carrier up all the way
    int last = -1;
    for (int i = 0; i < static_cast<int>(mk.size()); i++)
        if (mk[static_cast<size_t>(i)].first < a1 + 1) last = i;
    // a mark whose first tick follows a tick with no carrier started with
    // the carrier (its run trimmed by the gate, or keyed at carrier-up): it
    // has no length of its own
    auto touches_rise = [&](int i) {
        const int a = mk[static_cast<size_t>(i)].first;
        return a > 0 && gated[static_cast<size_t>(a - 1)] != 0;
    };
    int first = last;
    bool seen = false;
    while (first > 0) {
        const auto& prev = mk[static_cast<size_t>(first - 1)];
        const auto& cur = mk[static_cast<size_t>(first)];
        const double g = (cur.first - prev.second + b) / u;
        // carrier-down between the two: the word starts at cur - seen if cur
        // has its own length (it does not touch the carrier's rise; tested
        // before the word gap: a long gap with the carrier down in it says
        // nothing of cur's length)
        bool gap_down = false;
        for (int k = prev.second; k < cur.first && !gap_down; k++) gap_down = gated[static_cast<size_t>(k)];
        if (gap_down) {
            stop = "carrier";
            seen = !touches_rise(first);
            break;
        }
        if (g >= SL_WCUT) {
            stop = "word gap";
            seen = true;
            break;
        }
        if (touches_rise(first - 1)) {
            // prev starts at the carrier's rise: its length (dot or dash) is
            // not its own - the start is not seen (10 WPM keyed from
            // carrier-up: "K1ABC" -> "A1ABC", the K's dash cut to a dot)
            stop = "carrier touch";
            break;
        }
        if (prev.first == 0) {
            // it touches the start of the window: its start (so its length) is not seen
            stop = "samples start";
            break;
        }
        const bool fit_g = std::fabs(g - 1) <= SL_INTRA_TOL || std::fabs(g - 3) <= SL_CHAR_TOL;
        // quiet right before it (down to the mark before it; carrier-up there
        // is quiet) and in the gap after it
        const int lo_b = first >= 2 ? mk[static_cast<size_t>(first - 2)].second + qg : 0;
        const bool added = first - 1 < ib;
        const int q_b = quiet(std::max(lo_b, prev.first - qg - qb), prev.first - qg, true, added);
        const int q_a = quiet(prev.second + qg, cur.first - qg, false, added);
        const int o_m = own_mark(first - 1);
        if (!added && (q_b < 0 || q_a < 0)) qneg++;
        // a gap no longer than the level's smoothing between the two is below
        // what the level resolves (a dash split by a 1 - 2 tick dropout: A4DEF,
        // 5 WPM, C/N0 38, the 4's dash read 1.65 dots and a 0.14 dot gap - "not
        // own", EDEF adopted, nothing named): cannot tell
        const bool split = cur.first - prev.second <= min_run;
        // not its own on any measured test; else cannot tell on any: the walk
        // stops there, the start not seen (the stream's reading stays)
        const int own_prev = split ? 0 : (o_m < 0 || !fit_g || q_b < 0 || q_a < 0) ? -1 : (o_m == 0 || q_b == 0 || q_a == 0) ? 0 : 1;
        if (fdebug() && std::getenv("MORSE_SLDEBUG"))
            std::fprintf(stderr, "  SL walk mark %.3f..%.3f s (%.2f dots) gap %.2f dots, pitch %+.1f Hz (word %+.1f), audio before %.1f after %.1f dB (quiet < %.1f, marks %.1f): %s\n",
                         (kw0 + prev.first) * TICK_S, (kw0 + prev.second) * TICK_S, (prev.second - prev.first - b) / u, g,
                         m_dev[static_cast<size_t>(first - 1)], p_ref,
                         aud_db(std::max(first >= 2 ? mk[static_cast<size_t>(first - 2)].second + qg : 0, prev.first - qg - std::max(1, static_cast<int>(std::lround(SL_QUIET_BEFORE_U * u)))), prev.first - qg),
                         aud_db(prev.second + qg, cur.first - qg), quiet_db, mark_db, own_prev > 0 ? "own" : own_prev < 0 ? "not own" : "cannot tell");
        if (own_prev < 0) {
            stop = "not own";
            seen = true;
            break;
        }
        if (own_prev == 0) {
            stop = "cannot tell";
            break;
        }
        first--;
    }
    if (first == 0 && !*stop) {
        // no mark before it in the window: what is there - carrier-up, or a
        // word gap of quiet with the carrier up - or the window's start
        // (history or the look's reach) less than a word gap before it: not seen
        const int a = mk[0].first;
        bool down = false;
        for (int k = 0; k < a && !down; k++) down = gated[static_cast<size_t>(k)];
        if (down) {
            stop = "carrier";
            seen = !touches_rise(0);
        } else if ((a + b) / u >= SL_WCUT) {
            stop = "word gap";
            seen = true;
        } else {
            stop = "reach";
        }
    }
    // its letters
    std::vector<std::string> letters;
    std::string cur;
    for (int i = first; i <= last; i++) {
        const auto& m = mk[static_cast<size_t>(i)];
        cur += (m.second - m.first - b) < 2 * u ? '.' : '-';
        if (i < last && (mk[static_cast<size_t>(i + 1)].first - m.second + b) / u >= SL_LETTER_CUT) {
            letters.push_back(cur);
            cur.clear();
        }
    }
    letters.push_back(cur);
    std::string code;
    bool unknown = false;
    for (const auto& x : letters) {
        const char* c = morse_char(x);
        own += c ? c : "?";
        unknown |= !c;
        if (!code.empty()) code += ' ';
        code += x;
    }
    hist_s = static_cast<double>(k1 - mk[static_cast<size_t>(first)].first - kw0) * TICK_S + SL_AFTER_U * u0 * TICK_S;
    r.start = seen;
    if (letters == Dl) {
        r.sl = 1;
        why = "same";
        return done();
    }
    if (!seen) {
        // the walk ran out of history (or reach) before the word's start (3.4 WPM, "UTX" -> "AV6VTX")
        why = "start not seen";
        return done();
    }
    {
        // every mark of the new word is the word's own - its last one too
        // (5 WPM: a tune's first note on the end of a recovered "U0YN", "U0YNT")
        if (own_mark(last) <= 0) {
            why = "tail not own";
            return done();
        }
    }
    // the head decided again only where the rest of the word reads the
    // same: the decoder's letters after those holding its first
    // SL_HEAD_MARKS marks (what it decided before its levels were valid) -
    // at least one letter of it
    size_t k = 0;
    int n = 0;
    while (k < Dl.size() && n < SL_HEAD_MARKS) n += static_cast<int>(Dl[k++].size());
    const size_t nrest = Dl.size() - k;
    if (!unknown && static_cast<int>(letters.size()) >= SL_MIN_LETTERS && nrest > 0 && letters.size() >= nrest &&
        std::equal(Dl.begin() + static_cast<long>(k), Dl.end(), letters.end() - static_cast<long>(nrest))) {
        r.sl = 2;
        r.text = own;
        r.code = code;
        r.a = kw0 + mk[static_cast<size_t>(first)].first + shw;
        why = "head";
        return done();
    }
    why = "body differs";
    return done();
}

// MORSE_SLDUP=1: every word the second look read anew reported twice;
// MORSE_SLDUP=cut: the copy marked cut (decoder.cpp's cut branch)
static int sl_dup_test() {
    static const int b = [] {
        const char* e = std::getenv("MORSE_SLDUP");
        return !e ? 0 : std::strcmp(e, "cut") == 0 ? 2 : 1;
    }();
    return b;
}

// the transforms' plans made here, at the plugin's start, not in the first
// look (their set-up: ~1 ms)
SlRunner::SlRunner() {
    if (!second_off()) sl_fft();
}
SlRunner::~SlRunner() = default;

void SlRunner::reset() {
    ch_.clear();
    relooked_.clear();
}

// the receiver run over the host's block as it comes (as without the second
// look: the receiver's own reading depends a little on where its input blocks
// end - a fixed grid of its own changed what it read: CA6YX's ID read
// "CA6YXT" in every transmission at 10 ms blocks, the build without the look
// too); then the words it gave looked at
void SlRunner::process(Receiver& rx, const kp::cf* x, size_t n, std::vector<ChanReport>* out) {
    relooked_.clear();
    const size_t from = out->size();
    rx.process(x, n, out);
    refresh(rx);
    look(out, from);
}

// every channel's history brought up to now: a new channel gets one (from
// its kept samples on - its first, while they reach its start: the same
// whatever the input's blocks), a channel gone loses its
void SlRunner::refresh(const Receiver& rx) {
    views_.clear();
    for (size_t i = 0;; i++) {
        SlView v;
        if (!rx.sl_view(i, v)) break;
        views_[v.chan] = v;
        auto it = ch_.find(v.chan);
        if (it != ch_.end()) it->second->sync(v);
        else ch_.emplace(v.chan, std::make_unique<SecondLook>(v));
    }
    for (auto it = ch_.begin(); it != ch_.end();) it = views_.count(it->first) ? std::next(it) : ch_.erase(it);
}

// the words of the reports from `from` on looked at, the new readings put in
void SlRunner::look(std::vector<ChanReport>* out, size_t from) {
    for (size_t k = from; k < out->size(); k++) {
        ChanReport& r = (*out)[k];
        auto it = ch_.find(r.chan);
        if (it == ch_.end() || r.ev.words.empty()) continue;
        const SlView& v = views_[r.chan];
        for (Word& w : r.ev.words) {
            SlRes s;
            it->second->look(w, v, s);
            if (s.sl == 2) {
                const Word stream = w;
                w.text = s.text;
                w.code = s.code;
                w.a = s.a;
                w.unknown = 0;
                relooked_[{r.chan, w.a}] = stream;
            }
        }
        // (test hook: every word the second look read anew reported twice -
        // one transmission's ID read twice must give what it gives once:
        // decoder.cpp's sighting rule)
        if (sl_dup_test())
            for (size_t j = r.ev.words.size(); j-- > 0;)
                if (relooked(r.chan, r.ev.words[j].a)) {
                    Word copy = r.ev.words[j];
                    if (sl_dup_test() == 2) copy.cut = true;
                    r.ev.words.insert(r.ev.words.begin() + static_cast<long>(j) + 1, copy);
                }
    }
}

}  // namespace morse
