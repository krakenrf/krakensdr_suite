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
#include <string>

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
        wp_ = (wp_ + 1) % NW;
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
// (decode_run): marks +-5 % and jitter, the detector's edges
constexpr double SL_DOT_TOL = 0.5, SL_DASH_TOL = 1.2, SL_INTRA_TOL = 0.6, SL_CHAR_TOL = 1.5;
// how far back the look may reach, dots (a word gap stops it first; more
// than 3 letters of the heaviest kind)
constexpr double SL_LOOKBACK_U = 40;
constexpr double SL_LOOKBACK_S = 0.3;
// runs shorter than this many dots are flipped (the stream's key debounce)
constexpr double SL_DEBOUNCE_U = 0.2;
// a word shorter than a callsign (3 letters) is not looked at again
constexpr int SL_MIN_LETTERS = 3;
// a mark reaches the word's mark level: its mean over its middle half >= hi -
// a quarter of the contrast (one transmitter at one deviation: its marks share
// one level; a note leaking in from another pitch through the +-125 Hz filter,
// or a mark half in noise, does not)
constexpr double SL_LEVEL_FRAC = 0.25;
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
constexpr double SL_PITCH_SEP_HZ = 300;
// a word's end is seen after this much quiet (dots): over a letter gap (3,
// +5 %), and the stream's own shortest word cut (estimate: 4) - it gave the
// word after its own cut, which at book timing is sqrt(3 x 7) = 4.6, under
// SL_WCUT: with 5 no word's end was ever seen when it was given
constexpr double SL_END_U = 4.0;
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

struct SlFft {
    float* in = nullptr;
    kfft_complex* out = nullptr;
    kfft_plan plan = nullptr;
    std::vector<float> han;          // Hann over n points, rebuilt per length
    SlFft() {
        in = kfft_alloc_real(SL_NFFT);
        out = kfft_alloc_complex(SL_NFFT / 2 + 1);
        plan = kfft_plan_dft_r2c_1d(SL_NFFT, in, out);
    }
    ~SlFft() {
        kfft_destroy_plan(plan);
        kfft_free(in);
        kfft_free(out);
    }
    // |FFT|^2 of x[0..n) (mean removed, Hann over n, zero-padded), added into P (SL_NFFT / 2 + 1 bins)
    void power_add(const float* x, int n, std::vector<double>& P) {
        double m = 0;
        for (int i = 0; i < n; i++) m += x[i];
        m /= n;
        for (int i = 0; i < n; i++) {
            // numpy's hanning: 0.5 - 0.5 cos(2 pi i / (n - 1))
            const double w = 0.5 - 0.5 * std::cos(2 * M_PI * i / (n - 1));
            in[i] = static_cast<float>((x[i] - m) * w);
        }
        for (int i = n; i < SL_NFFT; i++) in[i] = 0;
        kfft_execute(plan);
        for (int k = 0; k <= SL_NFFT / 2; k++)
            P[static_cast<size_t>(k)] += static_cast<double>(out[k][0]) * out[k][0] + static_cast<double>(out[k][1]) * out[k][1];
    }
};
SlFft& sl_fft() {
    static SlFft f;
    return f;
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
// keyed clearer than the ID, "EQ4BON" stayed). Its buffers live for this call
// only: up to 2^20 points (a 6-character callsign at 3 WPM, ~40 s), 16 MB
std::vector<double> sl_lines(const float* x, int n) {
    std::vector<double> out;
    if (n < 256) return out;
    int nfft = SL_NFFT;
    while (nfft < n) nfft *= 2;
    const double df = static_cast<double>(FS2) / nfft;
    std::vector<double> P(static_cast<size_t>(nfft / 2 + 1), 0.0);
    if (nfft == SL_NFFT) {
        sl_fft().power_add(x, n, P);
    } else {
        float* in = kfft_alloc_real(static_cast<size_t>(nfft));
        kfft_complex* fo = kfft_alloc_complex(static_cast<size_t>(nfft / 2 + 1));
        kfft_plan plan = kfft_plan_dft_r2c_1d(nfft, in, fo);
        double m = 0;
        for (int i = 0; i < n; i++) m += x[i];
        m /= n;
        for (int i = 0; i < n; i++) in[i] = static_cast<float>((x[i] - m) * (0.5 - 0.5 * std::cos(2 * M_PI * i / (n - 1))));
        for (int i = n; i < nfft; i++) in[i] = 0;
        kfft_execute(plan);
        for (int k = 0; k <= nfft / 2; k++) P[static_cast<size_t>(k)] = static_cast<double>(fo[k][0]) * fo[k][0] + static_cast<double>(fo[k][1]) * fo[k][1];
        kfft_destroy_plan(plan);
        kfft_free(in);
        kfft_free(fo);
    }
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
// the shortest inner run under mn flipped, again, up to 20 times (the stream's debounce, offline)
void sl_debounce(std::vector<uint8_t>& on, int mn) {
    if (mn <= 1) return;
    for (int it = 0; it < 20; it++) {
        const auto rs = sl_runs(on);
        int best = -1;
        for (int i = 1; i + 1 < static_cast<int>(rs.size()); i++)
            if (rs[static_cast<size_t>(i)].n < mn && (best < 0 || rs[static_cast<size_t>(i)].n < rs[static_cast<size_t>(best)].n)) best = i;
        if (best < 0) break;
        const SlRun& r = rs[static_cast<size_t>(best)];
        for (int k = r.a; k < r.a + r.n; k++) on[static_cast<size_t>(k)] = r.on ? 0 : 1;
    }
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
// the receiver is handed the input in blocks of a fixed grid: 10 ms (the live
// host's block), from the input's first sample
constexpr size_t SL_GRID = FS / 100;

// a word's second look
struct SlRes {
    int sl = 0;                      // 0 not looked at, 1 read the same, 2 a new reading
    bool start = false;              // its start seen: a word gap / carrier-up / a mark not its own before it
    bool end = false;                // its end seen: a word gap or carrier-down after its last mark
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

bool second_off() {
    static const bool b = std::getenv("MORSE_NOSECOND") != nullptr;
    return b;
}

// the history from the channel's kept samples on (a fresh discriminator:
// valid after its filter's length)
SecondLook::SecondLook(const SlView& v) {
    d_.assign(static_cast<size_t>(SL_HIST_TICKS) * TICK, 0);
    p_.assign(static_cast<size_t>(SL_HIST_TICKS), 0.0f);
    dh_.assign(2 * NDT, kp::cf(0, 0));
    next_ = std::max<int64_t>(0, v.n2 - v.kept_n);
    first_ = next_ + NDT;
    sync(v);
}

void SecondLook::sync(const SlView& v) {
    if (v.n2 - next_ > v.kept_n) {   // (never on the grid: the history starts again)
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
        p_[static_cast<size_t>((n / TICK) % SL_HIST_TICKS)] = static_cast<float>(acc_);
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
    const auto clk0 = std::chrono::steady_clock::now();
    const char* why = "";
    const char* stop = "";
    double pitch = 0, hist_s = 0;
    std::string own;
    auto done = [&]() {
        if (!fdebug()) return;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - clk0).count();
        // (times: input seconds, as the decoder's own log shows them)
        const double ta = (c.tick_origin + static_cast<double>(w.a) * TICK * DEC) / FS, te = (c.tick_origin + static_cast<double>(w.e) * TICK * DEC) / FS;
        std::fprintf(stderr, "SECOND ch%d %.3f..%.3f %s -> %s why %s stop %s pitch %.1f hist %.2f s start %d end %d ms %.1f\n", c.chan,
                     ta, te, w.text.c_str(), r.sl == 2 ? r.text.c_str() : own.empty() ? "-" : own.c_str(), why, stop, pitch,
                     hist_s, r.start, r.end, ms);
    };
    const double u0 = w.unit_ticks;
    const int shw = sl_shift(c.smooth);
    const int SHMAX = sl_shift(VC[NVAR - 1] + VS[NVAR - 1] - 1);
    // raw ticks (tick r: samples [r TICK, (r + 1) TICK)); the word [k0, k1)
    const int64_t k0 = w.a - shw, k1 = w.e - shw;
    const int64_t n_old = std::max(first_, c.n2 - static_cast<int64_t>(d_.size()));
    const int64_t r_old = (n_old + TICK - 1) / TICK;
    const int64_t r_end = c.n2 / TICK - 1 - SHMAX;     // the last tick every variant's level covers
    const int64_t h0 = std::max(r_old, k0 - static_cast<int64_t>(std::ceil(SL_LOOKBACK_U * u0 + SL_LOOKBACK_S / TICK_S)) - WARM);
    const int64_t kw0 = h0 + WARM;
    const int64_t kw1 = std::min(r_end, k1 + static_cast<int64_t>(std::ceil(SL_AFTER_U * u0)));
    if (kw0 >= k0 || kw1 < k1 || r_end < kw1) {
        why = "no history";
        return done();
    }
    const int nt = static_cast<int>(r_end - kw0 + 1);  // the levels: to r_end (the end's check), the marks to kw1
    const int ntw = static_cast<int>(kw1 - kw0 + 1);
    // the discriminator over [h0, r_end + SHMAX] ticks
    const int64_t sa = h0 * TICK, se = (r_end + SHMAX + 1) * TICK;
    std::vector<float> d(static_cast<size_t>(se - sa));
    {
        const int64_t N = static_cast<int64_t>(d_.size());
        for (int64_t n = sa; n < se; n++) d[static_cast<size_t>(n - sa)] = d_[static_cast<size_t>(n % N)] / SL_Q;
    }
    auto dat = [&](int64_t n) { return d.data() + (n - sa); };
    // the carrier: a tick SL_CARRIER_DOWN_DB under the word's own level has none
    std::vector<uint8_t> gated(static_cast<size_t>(nt), 0);
    {
        std::vector<float> pc(static_cast<size_t>(nt));
        for (int i = 0; i < nt; i++)
            pc[static_cast<size_t>(i)] = static_cast<float>(db(p_[static_cast<size_t>((kw0 + i) % SL_HIST_TICKS)] / TICK));
        std::vector<double> span(pc.begin() + (k0 - kw0), pc.begin() + (k1 - kw0));
        const double ref = median_of(span);
        for (int i = 0; i < nt; i++) gated[static_cast<size_t>(i)] = pc[static_cast<size_t>(i)] < ref - SL_CARRIER_DOWN_DB;
    }
    auto gat = [&](int64_t r) { return gated[static_cast<size_t>(r - kw0)] != 0; };
    // the FM observable at pitch f, every variant, centred on raw ticks [kw0, r_end]
    auto observe = [&](double f, std::vector<float> (&V)[NVAR]) {
        for (auto& x : V) x.assign(static_cast<size_t>(nt), 0.0f);
        FmObs o(f, h0);
        float out[NVAR];
        for (int64_t n = sa; n < se; n++) {
            if (!o.push(d[static_cast<size_t>(n - sa)], out)) continue;
            const int64_t j = o.t() - 1;
            for (int v = 0; v < NVAR; v++) {
                const int64_t r = j - sl_shift(VC[v] + VS[v] - 1);
                if (r >= kw0 && r <= r_end) V[v][static_cast<size_t>(r - kw0)] = out[v];
            }
        }
    };
    // the two levels of V over the word's span where the carrier is up
    auto levels_span = [&](const std::vector<float>& V) {
        std::vector<float> b;
        for (int64_t r = k0; r < k1; r++)
            if (!gat(r)) b.push_back(V[static_cast<size_t>(r - kw0)]);
        return levels_of(b.data(), static_cast<int>(b.size()));
    };
    // the pitch: of the strongest lines in the word's span, the one that keys clearest
    const int64_t i0 = k0 * TICK + TICK / 2, i1 = k1 * TICK + TICK / 2;
    std::vector<float> V[NVAR], Vc[NVAR];
    double bestd = 0;
    for (double f : sl_lines(dat(i0), static_cast<int>(i1 - i0))) {
        observe(f, Vc);
        const Levels L = levels_span(Vc[1]);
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
    sl_debounce(on, std::max(1, static_cast<int>(std::lround(SL_DEBOUNCE_U * u0))));
    for (int i = 0; i < ntw; i++) on[static_cast<size_t>(i)] = on[static_cast<size_t>(i)] && !gated[static_cast<size_t>(i)];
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
    // a mark's mean level (its middle half) and its pitch's distance from the word's (NaN: none)
    std::vector<double> m_lvl(mk.size(), std::nan("")), m_dev(mk.size(), std::nan(""));
    std::vector<uint8_t> m_done(mk.size(), 0);
    auto props = [&](int i) {
        if (m_done[static_cast<size_t>(i)]) return;
        m_done[static_cast<size_t>(i)] = 1;
        const int a = mk[static_cast<size_t>(i)].first, e = mk[static_cast<size_t>(i)].second;
        const int q = e - a > 2 ? std::max(1, (e - a) / 4) : 0;
        double s = 0;
        int n = 0;
        for (int k = a + q; k < e - q; k++) s += lv[static_cast<size_t>(k)], n++;
        m_lvl[static_cast<size_t>(i)] = n ? s / n : -1e9;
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
    // a mark is the word's own: a dot or a dash long, at its mark level and pitch
    auto own_mark = [&](int i, bool& fit_m, bool& fit_l, bool& fit_p) {
        props(i);
        const int a = mk[static_cast<size_t>(i)].first, e = mk[static_cast<size_t>(i)].second;
        const double m = (e - a - b) / u;
        fit_m = std::fabs(m - 1) <= SL_DOT_TOL || std::fabs(m - 3) <= SL_DASH_TOL;
        fit_l = m_lvl[static_cast<size_t>(i)] >= L.hi - SL_LEVEL_FRAC * (L.hi - L.lo);
        const double tol = std::max(SL_PITCH_TOL_HZ, SL_PITCH_TOL_BINS / ((e - a) * TICK_S));
        fit_p = std::isfinite(m_dev[static_cast<size_t>(i)]) && std::fabs(m_dev[static_cast<size_t>(i)] - p_ref) <= tol;
    };
    // the last mark of the word, then back while the gaps are no word gap
    // and every mark is the word's, with the carrier up all the way
    int last = -1;
    for (int i = 0; i < static_cast<int>(mk.size()); i++)
        if (mk[static_cast<size_t>(i)].first < a1 + 1) last = i;
    int first = last;
    bool seen = false;
    while (first > 0) {
        const auto& prev = mk[static_cast<size_t>(first - 1)];
        const auto& cur = mk[static_cast<size_t>(first)];
        const double g = (cur.first - prev.second + b) / u;
        if (g >= SL_WCUT) {
            stop = "word gap";
            seen = true;
            break;
        }
        bool gap_down = prev.first > 0 && gated[static_cast<size_t>(prev.first - 1)];
        for (int k = prev.first; k < cur.first && !gap_down; k++) gap_down = gated[static_cast<size_t>(k)];
        if (gap_down) {
            stop = "carrier";
            seen = true;
            break;
        }
        if (prev.first == 0) {
            // it touches the start of the window: its start (so its length) is not seen
            stop = "samples start";
            break;
        }
        bool fit_m, fit_l, fit_p;
        own_mark(first - 1, fit_m, fit_l, fit_p);
        const bool fit_g = std::fabs(g - 1) <= SL_INTRA_TOL || std::fabs(g - 3) <= SL_CHAR_TOL;
        if (!(fit_m && fit_g && fit_l && fit_p)) {
            static char sbuf[32];
            std::snprintf(sbuf, sizeof sbuf, "m%d g%d l%d p%d", fit_m, fit_g, fit_l, fit_p);
            stop = sbuf;
            if (fit_l && fit_p && prev.second > a0) {
                // a mark the decoder read, at the word's level and pitch, misfit
                // only in its timing: no evidence that it is not the word's
                why = "unsure";
                return done();
            }
            seen = true;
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
            seen = true;
        } else if ((a + b) / u >= SL_WCUT) {
            stop = "word gap";
            seen = true;
        } else {
            stop = "reach";
        }
    }
    // its end: a word gap of quiet (carrier up) or carrier-down after its
    // last mark, in what the stream had seen when it gave the word
    bool end_seen = false;
    {
        const int e = mk[static_cast<size_t>(last)].second;
        int k = e;
        while (k < nt && !gated[static_cast<size_t>(k)] && !(lv[static_cast<size_t>(k)] > thr)) k++;
        end_seen = (k < nt && gated[static_cast<size_t>(k)]) || (k - e + b) / u >= SL_END_U;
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
    r.end = end_seen;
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
        bool fit_m, fit_l, fit_p;
        own_mark(last, fit_m, fit_l, fit_p);
        if (!(fit_m && fit_l && fit_p)) {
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

static bool sl_dup_test() {
    static const bool b = std::getenv("MORSE_SLDUP") != nullptr;
    return b;
}

SlRunner::SlRunner() = default;
SlRunner::~SlRunner() = default;

void SlRunner::reset() {
    ch_.clear();
    held_.clear();
    relooked_.clear();
}

// the receiver handed the input on a fixed grid (SL_GRID): the words given in
// a grid block are looked at at its end, on the samples there are then -
// the same whatever the input's block size -, and the block's reports handed
// on then, at most 10 ms late (an input that ends inside a block keeps that
// block's reports)
void SlRunner::process(Receiver& rx, const kp::cf* x, size_t n, std::vector<ChanReport>* out) {
    relooked_.clear();
    size_t i = 0;
    while (i < n) {
        const size_t at = static_cast<size_t>(rx.samples() % static_cast<int64_t>(SL_GRID));
        const size_t take = std::min(n - i, SL_GRID - at);
        rx.process(x + i, take, &held_);
        i += take;
        if (at + take < SL_GRID) break;
        refresh(rx);
        look(&held_, 0);
        for (auto& r : held_) out->push_back(std::move(r));
        held_.clear();
    }
}

// every channel's history brought up to now: a channel with a tone gets one
// (from its kept samples on), a channel gone loses its
void SlRunner::refresh(const Receiver& rx) {
    views_.clear();
    for (size_t i = 0;; i++) {
        SlView v;
        if (!rx.sl_view(i, v)) break;
        views_[v.chan] = v;
        auto it = ch_.find(v.chan);
        if (it != ch_.end()) it->second->sync(v);
        else if (v.tone > 0) ch_.emplace(v.chan, std::make_unique<SecondLook>(v));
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
                w.text = s.text;
                w.code = s.code;
                w.a = s.a;
                w.unknown = 0;
                relooked_.insert({r.chan, w.a});
            }
            // a cut word (its first mark touched the start of what the stream
            // could see) whose start and end the look saw is whole: named as
            // any word (sets 1 + 3: 1,692 -> 1,699 transmissions named, no
            // wrong ID either way, none lost)
            if (w.cut && s.sl > 0 && s.start && s.end) w.cut = false;
        }
        // (test hook: every word the second look read anew reported twice -
        // one transmission's ID read twice must give what it gives once:
        // decoder.cpp's sighting rule)
        if (sl_dup_test())
            for (size_t j = r.ev.words.size(); j-- > 0;)
                if (relooked(r.chan, r.ev.words[j].a))
                    r.ev.words.insert(r.ev.words.begin() + static_cast<long>(j) + 1, r.ev.words[j]);
    }
}

}  // namespace morse
