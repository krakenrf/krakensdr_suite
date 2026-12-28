#pragma once
// Educational mode (docs/dev/educational-doa.md): noise statistics of the raw
// receiver samples - one block of heimdall's 8091 payload as kraken_doa
// receives it (uint8, interleaved I, Q per channel, channel-major:
// gr-krakensdr_v2/docs/heimdall_v2_data_protocol.md). Pure: no globals, no
// I/O, no locks; the FFT plans and buffers live in a Workspace the caller
// keeps (one per calling thread). Meant for a worker thread, about once a
// second, while the lab's panel is open.
//
// Per channel:
//   - 256-bin histograms of the raw I and Q bytes; mean, standard deviation,
//     skewness and excess kurtosis of I and Q (population moments of the byte
//     values); the clipped share (bytes at 0 or 255)
//   - the normalised complex autocorrelation of the DC-removed samples
//     x = (I - mean_I) + j (Q - mean_Q):
//         rho(k) = r(k) / r(0),  r(k) = sum_t x[t + k] conj(x[t])  (k = 0..K; biased:
//         the sum runs over the n - k overlapping samples, no 1 / (n - k))
// Per channel i >= 1, against channel 0:
//   - the normalised cross-correlation
//         c(l) = sum_t x_i[t + l] conj(x_0[t]) / sqrt(E_i E_0),  E = sum |x|^2,  l = -Lmax..Lmax
//     (linear, not circular: zero-padded FFTs of size >= n + Lmax), |c(l)|;
//     peak at the largest |c| with its sub-sample lag, |c| and phase
//
// LAG SIGN: c(l) is heimdall's own correlation (FftPlan::cross_correlate:
// IFFT(conj(X_ref) X_ch), lag = peak index - CS/2 after the reference's
// half-buffer offset), so a lag means the same thing as heimdall's
// `channel_lag`: POSITIVE peak_lag = channel i runs BEHIND channel 0 - its
// samples are channel 0's, delayed (x_i[t] = x_0[t - peak_lag]; channel i
// shows at index t + lag what channel 0 showed at t). kraken_doa's samples
// are already lag-compensated by heimdall, so a calibrated array reads ~0.
//
// SUB-SAMPLE LAG: `peak_lag` = the integer peak refined by the slope of the
// cross-spectrum phase (weighted least squares of arg G(f) against frequency
// after removing the integer lag; the textbook phase-slope delay estimator,
// e.g. Piersol, IEEE Trans. ASSP 29(3), 1981), used when it lands within
// 0.75 sample of the integer peak; else the parabola. `peak_lag_parabolic`
// is the plain 3-point parabola through |c| (biased towards the integer for
// a wide-band peak: a delay of 0.3 sample on white noise reads ~0.09).
//
// Significance: |c(l)| of two independent white channels is Rayleigh with
// rms 1 / sqrt(n) (= `significance`) and mean 0.89 / sqrt(n); the largest of
// the 2 Lmax + 1 lags is ~2.6 / sqrt(n) at Lmax 512, rarely above 4 / sqrt(n).
// (Coloured noise - a low-passed channel - widens that null distribution.)
//
// UNKNOWN = NaN: a channel whose DC-removed samples are all zero (n = 1, or a
// constant byte) has NaN rho, c, peak values and skew / kurt; a constant
// channel's std is 0 and its skew / kurt NaN.
//
// Alignment window: per channel, W consecutive DC-removed I values starting
// at anchor + round(peak_lag_i) (channel 0: anchor) - the same noise waveform
// on every channel when the lags are right. Clamped into the block
// (window_start says where it began).
#include <array>
#include <cstdint>
#include <vector>

namespace edu_stats {

constexpr int MAX_CHANNELS = 8;
constexpr int MAX_SAMPLES = 1 << 20;   // per channel (8091 blocks are <= 65536)
constexpr int MAX_ACF_LAG = 64;
constexpr int MAX_XCORR_LAG = 12288;
constexpr int MAX_WINDOW = 256;

struct Params {
    int acf_lags = 32;      // K (0..MAX_ACF_LAG)
    int xcorr_lags = 512;   // Lmax (0..MAX_XCORR_LAG)
    int window = 24;        // W (0..MAX_WINDOW)
    int anchor = -1;        // alignment anchor sample; < 0: n / 2
};

struct Moments {
    double mean = 0.0, std = 0.0, skew = 0.0, kurt = 0.0;   // kurt = excess (0 for a Gaussian)
};

struct ChannelStats {
    std::array<uint32_t, 256> hist_i{}, hist_q{};
    Moments i, q;
    uint32_t clipped_i = 0, clipped_q = 0;   // bytes at 0 or 255
    double clip_frac = 0.0;                  // (clipped_i + clipped_q) / (2 n)
    std::vector<float> acf_mag, acf_re;      // K + 1: |rho(k)|, Re rho(k)
    // against channel 0 (channel 0 itself: lag 0, |c| 1, phase 0, empty xcorr)
    std::vector<float> xcorr_mag;            // 2 Lmax + 1: |c(l)| at index l + Lmax
    float peak_lag = 0.0f;                   // samples, sub-sample (see LAG SIGN above)
    float peak_lag_parabolic = 0.0f;
    float peak_mag = 0.0f;                   // |c| at the integer peak
    float peak_phase_deg = 0.0f;             // arg c at the integer peak (-180..180)
    std::vector<float> window;               // W DC-removed I values
    int window_start = 0;
};

struct Result {
    int channels = 0, n = 0, acf_lags = 0, xcorr_lags = 0, window = 0, anchor = 0;
    double significance = 0.0;   // 1 / sqrt(n)
    std::vector<ChannelStats> ch;
};

// FFT plans and buffers, reused across calls (rebuilt when n or Lmax needs
// another FFT size). Not copyable; one per thread.
struct Workspace {
    Workspace();
    ~Workspace();
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
    int fft_size() const { return m_; }

    // internal
    int m_ = 0;
    void* setup_ = nullptr;     // PFFFT_Setup
    float* ref_ = nullptr;      // channel 0's spectrum (m complex)
    float* buf_ = nullptr;      // this channel's samples / spectrum (m complex)
    float* prod_ = nullptr;     // products / correlation (m complex)
    float* work_ = nullptr;     // pffft scratch (m complex)
    bool ensure(int m);
};

// Wall time of the stages of the last call (ms)
struct Timing {
    double hist_ms = 0.0;     // histograms + moments
    double fft_ms = 0.0;      // conversion + forward FFTs
    double corr_ms = 0.0;     // autocorrelation + cross-correlation inverse FFTs, peaks
    double refine_ms = 0.0;   // phase-slope lag refinement
    double total_ms = 0.0;
};

// The histograms, moments and clipped share alone (compute() without the
// correlations): n >= 1 interleaved I, Q byte pairs
void histogram(const uint8_t* iq, int n, ChannelStats& out);

// false (out cleared to channels = 0) for: iq null or a null channel pointer,
// channels < 1 or > MAX_CHANNELS, n < 1 or > MAX_SAMPLES, a parameter out of
// range, a failed FFT allocation. n = 1 works (see UNKNOWN). Lags longer than
// the block are computed as far as they go (zeros beyond n - 1). timing may
// be null.
bool compute(const uint8_t* const* iq, int channels, int n, const Params& p, Workspace& ws, Result& out,
             Timing* timing = nullptr);

}  // namespace edu_stats
