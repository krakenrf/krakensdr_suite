#include "signal_processing/fft_processor.hpp"
#include "signal_processing/beamformer.hpp"
#include "signal_processing/noise_floor.hpp"
#include "globals.hpp"
#include "config.hpp"
#include "utils/fast_log.hpp"
#include "utils/parse_num.hpp"
#include <cmath>
#include <iostream>
#include <algorithm>
#include <limits>
#include <cstring>

// External global for user-adjustable edge clip (defined in main.cpp)
extern std::atomic<float> current_edge_clip;

namespace {
    // count FFT bins from src -> dB (power x scale + a 1e-15 floor) into
    // mag, and their exponential average into avg (alpha 1 = a copy). A
    // straight loop the compiler vectorizes with fast_db10 (utils/
    // fast_log.hpp); the callers do the DC-centring wrap as two runs - the
    // wrapped index (a mask) kept the old loop scalar, a libm log2f per bin.
    // Returns the bins' summed power (📏 band_power's ADC load)
    float bins_to_db(const kfft_complex* src, int count, float scale, float alpha, float* mag, float* avg) {
        float sum = 0.0f;
        for (int i = 0; i < count; i++) {
            const float power = (src[i][0] * src[i][0] + src[i][1] * src[i][1]) * scale + 1e-15f;
            sum += power;
            const float db = fast_db10(power);
            mag[i] = db;
            avg[i] = alpha * db + (1.0f - alpha) * avg[i];
        }
        return sum;
    }

    // 📏 each channel's latest frame: the sum of its bins' power (the scale's
    // units, the window in it) - band_power's ADC load. Under fft_mutex
    float channel_frame_power[MAX_CHANNELS] = {};
    // ... and the samples in it (fewer than the FFT size = zero-padded: the
    // bins are correlated further apart - band_power's noise quantile)
    int channel_frame_samples[MAX_CHANNELS] = {};

    // 📏 the band power a band of n raw bins must exceed to be a signal, as a
    // multiple of its mean noise: the noise's own upper quantile for a false
    // alarm probability of ~1e-5 per sample (10 / s: one false moment in ~3 h).
    // A raw bin's power is exponential, n of them sum to ~Gamma - shape
    // n_eff < n, from the sum's variance: neighbouring Hamming bins are
    // correlated (power rho 0.39 / 0.018 at 1 / 2 bins; zero-padded by `pad`
    // the window's w^2 spectrum is sampled pad times finer). The quantile by
    // Wilson-Hilferty (normal in the cube root; above the exact Gamma's for
    // shapes 1-10), Z for 4e-6: the correlated sum's tail is heavier than the
    // moment-matched Gamma's - twice the false moments at 3-80 bins (measured,
    // the true noise). Plus the mean noise's own error: nfloor's 10th
    // percentile of 0.8 fft / pad independent bins, sd sqrt(0.09 / M) /
    // (0.9 x 0.1054) relative - 11 % at FFT 1024 (3x the false moments
    // without it), 2.8 % at 16384 - in the cube root's spread
    double noise_quantile(int n, double pad, int fft_size) {
        auto sinc = [](double x) { return std::fabs(x) < 1e-9 ? 1.0 : std::sin(M_PI * x) / (M_PI * x); };
        // w^2 = 0.3974 - 0.4968 cos + 0.1058 cos 2x over the frame: its spectrum
        // at f resolution bins
        auto w2 = [&](double f) {
            return 0.3974 * sinc(f) + 0.2484 * (sinc(f - 1) + sinc(f + 1)) + 0.0529 * (sinc(f - 2) + sinc(f + 2));
        };
        double var = n;   // in mean^2: n + 2 sum (n - d) rho(d)
        const int dmax = std::min(n - 1, static_cast<int>(std::ceil(4 * pad)));
        for (int d = 1; d <= dmax; d++) {
            const double r = w2(d / pad) / 0.3974;
            var += 2.0 * (n - d) * r * r;
        }
        const double k = static_cast<double>(n) * n / var;
        constexpr double Z = 4.4654;   // the normal's 1 - 4e-6 quantile
        const double m = 1 - 1 / (9 * k), v = 1 / (9 * k);   // the cube root's mean / variance
        const double s = 3.164 * std::sqrt(pad / (0.8 * fft_size));
        // y = m + Z sqrt(v + y^2 s^2 / 9): the estimate's error scales the quantile
        const double a = Z * Z * s * s / 9;
        const double y = (m + std::sqrt(a * m * m + (1 - a) * Z * Z * v)) / (1 - a);
        return y * y * y;
    }

    // Helper: Calculate noise floor from FFT data using 10th percentile method
    // Uses the center 80% of bins to avoid edge rolloff
    // Returns noise floor in dB
    float calculate_noise_floor(const std::vector<float>& fft_data) {
        const int fft_size = current_fft_size.load();
        if (fft_data.size() < static_cast<size_t>(fft_size)) {
            return -200.0f; // Invalid
        }

        const int total_bins = fft_size;
        const int usable_bins = static_cast<int>(total_bins * 0.8f);  // Center 80%
        const int skip_bins = (total_bins - usable_bins) / 2;  // Skip 10% on each side

        // Extract magnitudes from usable region into per-thread scratch: this
        // runs per decimator per packet (squelch, auto-eigen, FM path), often
        // under the global fft_mutex, so skip the heap allocation each call.
        thread_local std::vector<float> mags;
        mags.assign(fft_data.begin() + skip_bins, fft_data.begin() + skip_bins + usable_bins);

        // Use nth_element O(n) instead of sort O(n log n) to find 10th percentile
        int percentile_idx = static_cast<int>(mags.size() * 0.10f);
        std::nth_element(mags.begin(), mags.begin() + percentile_idx, mags.end());
        return mags[percentile_idx];
    }

    // Helper: Initialize a single channel's FFT context (caller holds its mutex)
    void initialize_channel_context_locked(ChannelFFTContext& ctx, int fft_size) {
        // Cleanup any existing resources
        kfft_destroy_plan(ctx.plan);
        ctx.plan = nullptr;
        kfft_free(ctx.fft_in);
        ctx.fft_in = nullptr;
        kfft_free(ctx.fft_out);
        ctx.fft_out = nullptr;

        // Allocate new buffers + the plan (pffft: nothing to measure)
        ctx.fft_in = kfft_alloc_complex(fft_size);
        ctx.fft_out = kfft_alloc_complex(fft_size);
        ctx.plan = kfft_plan_dft_1d(fft_size, ctx.fft_in, ctx.fft_out, KFFT_FORWARD);

        // Pre-compute Hamming window for this channel
        ctx.window_lut.resize(fft_size);
        for (int i = 0; i < fft_size; i++) {
            ctx.window_lut[i] = 0.54f - 0.46f * cosf(2.0f * M_PI * i / (fft_size - 1));
        }

        ctx.current_size = fft_size;
        ctx.initialized = true;
    }
}

void FFTProcessor::initialize() {
    // Initialize per-channel FFT contexts for TRUE PARALLEL processing
    // Each channel gets its own FFT plan and buffers (pffft - kraken_fft.hpp)
    std::cout << "Initializing " << MAX_CHANNELS << " per-channel FFT contexts (pffft, "
              << kfft_simd() << ")..." << std::endl;

    for (int ch = 0; ch < MAX_CHANNELS; ch++) {
        std::lock_guard<std::mutex> lock(channel_fft_contexts[ch].mutex);
        initialize_channel_context_locked(channel_fft_contexts[ch], FFT_SIZE);
    }

    // Initialize magnitude storage arrays
    for (int i = 0; i < MAX_CHANNELS; i++) {
        fft_magnitudes[i].resize(FFT_SIZE);
        fft_averaged[i].resize(FFT_SIZE);
        std::fill(fft_averaged[i].begin(), fft_averaged[i].end(), -80.0f);
        std::fill(fft_magnitudes[i].begin(), fft_magnitudes[i].end(), -80.0f);
    }

    std::cout << "FFT Processor initialized with PER-CHANNEL PARALLELISM: " << FFT_SIZE << " points, "
              << MAX_CHANNELS << " independent channels" << std::endl;
    std::cout << "  TRUE PARALLEL: Each channel has dedicated FFT plan - no serialization!" << std::endl;
    std::cout << "  Expected performance: 5-8x throughput improvement in wideband mode" << std::endl;
}

void FFTProcessor::cleanup() {
    std::cout << "Cleaning up " << MAX_CHANNELS << " per-channel FFT contexts..." << std::endl;

    for (int ch = 0; ch < MAX_CHANNELS; ch++) {
        std::lock_guard<std::mutex> lock(channel_fft_contexts[ch].mutex);
        ChannelFFTContext& ctx = channel_fft_contexts[ch];

        kfft_destroy_plan(ctx.plan);
        ctx.plan = nullptr;
        kfft_free(ctx.fft_in);
        ctx.fft_in = nullptr;
        kfft_free(ctx.fft_out);
        ctx.fft_out = nullptr;
        ctx.window_lut.clear();
        ctx.initialized = false;
    }

    std::cout << "FFT Processor cleanup complete" << std::endl;
}

int FFTProcessor::get_current_size() {
    return current_fft_size.load();
}

void FFTProcessor::resize(int new_fft_size) {
    // Validate: must be power of 2 and within range
    if (new_fft_size < 1024 || new_fft_size > 65536) {
        std::cout << "FFT Resize: Invalid size " << new_fft_size << " (must be 1024-65536)" << std::endl;
        return;
    }
    // Check power of 2
    if ((new_fft_size & (new_fft_size - 1)) != 0) {
        std::cout << "FFT Resize: Invalid size " << new_fft_size << " (must be power of 2)" << std::endl;
        return;
    }

    int old_size = current_fft_size.load();
    if (new_fft_size == old_size) {
        std::cout << "FFT Resize: Already at size " << new_fft_size << std::endl;
        return;
    }

    std::cout << "FFT Resize: " << old_size << " -> " << new_fft_size << " points (resizing "
              << MAX_CHANNELS << " channel contexts)" << std::endl;

    // CRITICAL: We must wait for all in-flight FFT operations to complete before resizing.
    // kfft_execute() might be running concurrently, and destroying the plan/buffers
    // while it's executing causes heap corruption ("double free or corruption").

    // Step 1: Signal that resize is starting - new FFT work should not start.
    // seq_cst on both sides of this handshake (flag store -> counter load here,
    // counter increment -> flag load in the worker): with release/acquire the
    // store may be reordered after the load (x86 store buffer), so the resize
    // and a starting worker can each miss the other.
    fft_resize_in_progress.store(true, std::memory_order_seq_cst);

    // Step 2: Wait for all active FFT workers to finish
    {
        std::unique_lock<std::mutex> resize_lock(fft_resize_mutex);

        // Wait until no workers are active (with timeout to prevent deadlock)
        auto wait_start = std::chrono::steady_clock::now();
        constexpr auto MAX_WAIT = std::chrono::milliseconds(500);  // 500ms timeout

        while (fft_workers_active.load(std::memory_order_seq_cst) > 0) {
            auto status = fft_resize_complete.wait_for(resize_lock, std::chrono::milliseconds(10));

            // Check timeout
            if (std::chrono::steady_clock::now() - wait_start > MAX_WAIT) {
                std::cerr << "FFT Resize: Warning - timeout waiting for workers (active="
                          << fft_workers_active.load() << ")" << std::endl;
                break;
            }
            (void)status;  // Suppress unused warning
        }

        std::cout << "FFT Resize: All workers drained, proceeding with resize" << std::endl;
    }

    // Step 3: Resize all per-channel FFT contexts
    // Each channel is resized independently with its own lock
    for (int ch = 0; ch < MAX_CHANNELS; ch++) {
        std::lock_guard<std::mutex> lock(channel_fft_contexts[ch].mutex);
        initialize_channel_context_locked(channel_fft_contexts[ch], new_fft_size);
    }

    // Resize magnitude and averaged arrays
    {
        std::lock_guard<std::mutex> fft_lock(fft_mutex);
        for (int i = 0; i < MAX_CHANNELS; i++) {
            fft_magnitudes[i].resize(new_fft_size);
            fft_averaged[i].resize(new_fft_size);
            std::fill(fft_averaged[i].begin(), fft_averaged[i].end(), -80.0f);
            std::fill(fft_magnitudes[i].begin(), fft_magnitudes[i].end(), -80.0f);
        }
    }

    // Update atomic size AFTER all contexts are resized
    current_fft_size.store(new_fft_size);

    // Step 4: Clear resize flag to allow FFT processing to resume
    fft_resize_in_progress.store(false, std::memory_order_release);

    float scale_factor = 1.0f / (static_cast<float>(new_fft_size) * new_fft_size);
    std::cout << "FFT Resize complete: " << new_fft_size << " points, scale=" << scale_factor << std::endl;
}

void FFTProcessor::process_channel_fft(const std::complex<float>* iq_data, size_t num_samples, int channel,
                                       double freq_hz, uint64_t seq) {
    if (channel < 0 || channel >= MAX_CHANNELS) return;

    // CRITICAL: Check if resize is in progress - skip processing to allow safe resize
    // This prevents the race condition where we're executing kfft_execute while
    // the resize operation is destroying/recreating the FFT context
    if (fft_resize_in_progress.load(std::memory_order_acquire)) {
        return;  // Skip this FFT - resize is happening
    }

    // Increment active worker count before doing any real work
    // This must happen AFTER the resize check to avoid being counted during resize
    fft_workers_active.fetch_add(1, std::memory_order_seq_cst);  // see resize()

    // RAII guard to ensure we always decrement the counter and signal completion
    // even if we return early or an exception occurs
    struct WorkerGuard {
        ~WorkerGuard() {
            int remaining = fft_workers_active.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (remaining == 0) {
                // Last worker finished - signal the resize operation if it's waiting
                fft_resize_complete.notify_one();
            }
        }
    } guard;

    // Double-check resize flag after incrementing counter (race prevention)
    // If resize started between our check and increment, exit now
    if (fft_resize_in_progress.load(std::memory_order_seq_cst)) {
        return;  // Guard will decrement counter
    }

    // Get the per-channel FFT context - allows TRUE PARALLEL processing
    ChannelFFTContext& ctx = channel_fft_contexts[channel];

    // Lock only THIS channel's context - other channels can process in parallel!
    std::lock_guard<std::mutex> lock(ctx.mutex);

    // Check if context is initialized and get current FFT size
    if (!ctx.initialized) {
        std::cerr << "FFT ch" << channel << ": Context not initialized!" << std::endl;
        return;
    }

    const int fft_size = ctx.current_size;

    // Allow processing with fewer samples using zero-padding
    // Minimum 1024 samples for meaningful spectrum (less would be too noisy)
    constexpr size_t MIN_SAMPLES_FOR_FFT = 1024;
    if (num_samples < MIN_SAMPLES_FOR_FFT) return;

    // OPTIMIZATION: Work directly with complex<float> - no conversion needed!
    size_t max_samples = std::min(static_cast<size_t>(fft_size), num_samples);

    // Compute proper scale factor based on actual samples used (not FFT size)
    // When zero-padding, energy is proportional to actual_samples, not fft_size
    // scale = 1/(actual_samples * fft_size) for proper dB normalization
    float actual_scale = 1.0f / (static_cast<float>(max_samples) * fft_size);

    // When zero-padding (max_samples < fft_size), compute window on-the-fly
    // to properly taper the actual data length
    if (max_samples < static_cast<size_t>(fft_size)) {
        // Dynamic Hamming window for actual data length
        float inv_n_minus_1 = 1.0f / (max_samples - 1);
        for (size_t i = 0; i < max_samples; i++) {
            float win = 0.54f - 0.46f * cosf(2.0f * M_PI * i * inv_n_minus_1);
            ctx.fft_in[i][0] = iq_data[i].real() * win;
            ctx.fft_in[i][1] = iq_data[i].imag() * win;
        }
    } else {
        // Use pre-computed window (normal case, no zero-padding)
        for (size_t i = 0; i < max_samples; i++) {
            // OPTIMIZATION: Use per-channel pre-computed window LUT (eliminates cosf() call)
            float win = ctx.window_lut[i];
            ctx.fft_in[i][0] = iq_data[i].real() * win;
            ctx.fft_in[i][1] = iq_data[i].imag() * win;
        }
    }

    // OPTIMIZATION: Use memset for efficient zero-padding
    if (max_samples < static_cast<size_t>(fft_size)) {
        std::memset(&ctx.fft_in[max_samples], 0, (fft_size - max_samples) * sizeof(kfft_complex));
    }

    // Execute FFT using THIS channel's plan - TRUE PARALLEL with other channels!
    kfft_execute(ctx.plan);

    // Now lock the shared magnitude arrays for storage
    std::lock_guard<std::mutex> mag_lock(fft_mutex);

    // resize() reinitializes the channel contexts first and the magnitude
    // arrays after: a frame computed in between (or past the drain timeout)
    // would write fft_size bins into the old, smaller arrays. Drop it.
    if (fft_magnitudes[channel].size() != static_cast<size_t>(fft_size) ||
        fft_averaged[channel].size() != static_cast<size_t>(fft_size)) {
        return;
    }

    // EXPONENTIAL MOVING AVERAGE (EMA) with generation-based reset
    // Formula: fft_averaged = alpha * new_value + (1-alpha) * old_value
    //
    // On reset (generation change): alpha=1.0 → fft_averaged = new_value (direct copy)
    // This initializes the EMA with the first valid frame's data, then subsequent
    // frames blend from that starting point using the configured averaging_alpha.
    //
    // Each channel independently tracks its last processed generation to ensure
    // exactly one reset per frequency change (no race conditions).
    static uint32_t channel_last_reset_gen[MAX_CHANNELS] = {0};

    uint32_t current_gen = fft_reset_generation.load(std::memory_order_acquire);
    bool should_reset = (channel_last_reset_gen[channel] < current_gen);
    float alpha = should_reset ? 1.0f : averaging_alpha.load(std::memory_order_relaxed);

    if (should_reset) {
        channel_last_reset_gen[channel] = current_gen;
    }

    // Wideband scan mode: a tuner that retuned (a drag moves all five) keeps
    // its average where it was in RF - shifted by the move in whole bins, the
    // rest carried to the next move - instead of drawing the old band moved
    // with the tuner until the average forgets it. Bins whose frequencies the
    // old band didn't hold keep their old values (as without the shift; raw
    // frame values there would pull the floor's percentile down). A move past
    // the whole band: nothing to keep, averaged as before. A frame of an older
    // packet processed late (several FFT workers) doesn't move it back
    static double placed_hz[MAX_CHANNELS] = {};
    {
        static uint64_t placed_seq[MAX_CHANNELS] = {};
        const bool wb = wideband_mode_enabled.load(std::memory_order_relaxed);
        if (!wb) placed_hz[channel] = 0.0;   // the next wideband frame starts afresh
        if (freq_hz > 0.0 && wb && seq >= placed_seq[channel]) {
            placed_seq[channel] = seq;
            const double bin_hz = static_cast<double>(SAMPLE_RATE) / fft_size;
            const double d = (freq_hz - placed_hz[channel]) / bin_hz;
            if (should_reset || placed_hz[channel] <= 0.0 || std::fabs(d) >= fft_size) {
                placed_hz[channel] = freq_hz;
            } else if (const long long s = std::llround(d); s != 0) {
                // content at bin i + s before the move is at bin i now
                thread_local std::vector<float> old;
                std::vector<float>& avg = fft_averaged[channel];
                old = avg;
                const int lo = static_cast<int>(std::max(0LL, -s));
                const int hi = static_cast<int>(std::min<long long>(fft_size, fft_size - s));
                for (int i = lo; i < hi; i++) avg[i] = old[static_cast<size_t>(i + s)];
                placed_hz[channel] += static_cast<double>(s) * bin_hz;
            }
        }
    }

    // DC-centred: output bin i = FFT bin i + N/2 (mod N), as two straight
    // runs (actual_scale accounts for zero-padding; alpha 1 on a reset = a
    // copy into the average)
    const int half = fft_size / 2;
    float frame_power = bins_to_db(ctx.fft_out + half, half, actual_scale, alpha, fft_magnitudes[channel].data(),
                                   fft_averaged[channel].data());
    frame_power += bins_to_db(ctx.fft_out, half, actual_scale, alpha, fft_magnitudes[channel].data() + half,
                              fft_averaged[channel].data() + half);
    channel_frame_power[channel] = frame_power;   // (📏 the whole frame's power: band_power's ADC load)
    channel_frame_samples[channel] = static_cast<int>(max_samples);

    // The channel's noise floor for this frame (the 0 dB reference of the
    // display, squelch and scanner) - remembered when a signal fills the band
    nfloor::on_frame(channel, fft_magnitudes[channel], fft_averaged[channel], fft_size, should_reset,
                     placed_hz[channel]);

    // (the frame's RF and how many in a row at it - the search's clock)
    {
        const uint64_t fh = freq_hz > 0.0 ? static_cast<uint64_t>(std::llround(freq_hz)) : 0;
        if (fft_frame_hz[channel].load(std::memory_order_relaxed) != fh) {
            fft_frame_hz[channel].store(fh, std::memory_order_relaxed);
            fft_frames_here[channel].store(0, std::memory_order_relaxed);
        }
        fft_frames_here[channel].fetch_add(1, std::memory_order_release);
    }

    // Mark FFT data as valid now that we've written real data
    // This flag prevents build_fft_message from using stale/reset data
    if (!fft_data_valid.load(std::memory_order_relaxed)) {
        fft_data_valid.store(true, std::memory_order_release);
    }
}

// Decimates FFT data with min/max envelopes, compressed to uint8 magnitudes
CompressedDecimatedFFT FFTProcessor::decimate_fft_compressed(const std::vector<float>& fft_data, float center_freq_mhz, int decimation) {
    CompressedDecimatedFFT result;

    if (fft_data.empty()) {
        std::cout << "FFT Decimation (Compressed): Empty input data" << std::endl;
        return result;
    }

    const int fft_size = current_fft_size.load();
    const float sample_rate_mhz = SAMPLE_RATE / 1e6f;
    const int decimated_size = fft_size / decimation;

    result.frequencies.reserve(decimated_size);
    std::vector<float> min_envelope_float;
    std::vector<float> max_envelope_float;
    min_envelope_float.reserve(decimated_size);
    max_envelope_float.reserve(decimated_size);

    for (int i = 0; i < decimated_size; i++) {
        int start_idx = i * decimation;
        int end_idx = std::min(start_idx + decimation, static_cast<int>(fft_data.size()));

        if (start_idx >= fft_data.size()) break;

        float min_val = std::numeric_limits<float>::max();
        float max_val = std::numeric_limits<float>::lowest();

        for (int j = start_idx; j < end_idx; j++) {
            if (j < fft_data.size()) {
                min_val = std::min(min_val, fft_data[j]);
                max_val = std::max(max_val, fft_data[j]);
            }
        }

        // Calculate frequency for this bin
        float freq = center_freq_mhz - sample_rate_mhz/2 + (i * decimation * sample_rate_mhz / fft_size);

        result.frequencies.push_back(freq);
        min_envelope_float.push_back(min_val);
        max_envelope_float.push_back(max_val);
    }

    // Compress magnitudes to uint8
    result.min_envelope = compress_magnitudes(min_envelope_float);
    result.max_envelope = compress_magnitudes(max_envelope_float);

    return result;
}

bool FFTProcessor::stitch_wideband_fft(
    const std::vector<std::vector<float>>& channel_ffts,
    const std::array<uint64_t, MAX_CHANNELS>& tuner_hz,
    int num_tuners,
    std::vector<float>& output_fft,
    double& f0_hz,
    double& step_hz
) {
    output_fft.clear();
    const int fft_size = current_fft_size.load();
    if (fft_size < 2) return false;

    // the tuners with a spectrum, by frequency (heimdall spreads them in order;
    // nothing here relies on it - insertion: <= 8 tuners)
    int order[MAX_CHANNELS];
    int count = 0;
    for (int t = 0; t < std::min(num_tuners, MAX_CHANNELS); t++) {
        if (t >= static_cast<int>(channel_ffts.size()) ||
            channel_ffts[t].size() != static_cast<size_t>(fft_size) || tuner_hz[t] == 0) continue;
        int i = count++;
        for (; i > 0 && tuner_hz[order[i - 1]] > tuner_hz[t]; i--) order[i] = order[i - 1];
        order[i] = t;
    }
    if (count == 0) return false;

    // From the lowest tuner's edge-clipped band to the highest's (the tuners
    // are spaced by it), on the FFT's own bins: bin i of tuner t is centred on
    // its centre + (i - fft_size / 2) * bin
    const double bin = static_cast<double>(SAMPLE_RATE) / fft_size;
    const int usable_bins = std::max(1, static_cast<int>(fft_size * current_edge_clip.load()));
    const int skip_bins = (fft_size - usable_bins) / 2;
    const double first = static_cast<double>(tuner_hz[order[0]]);
    const double last = static_cast<double>(tuner_hz[order[count - 1]]);
    f0_hz = first + (skip_bins - fft_size / 2) * bin;
    const double end_hz = last + (skip_bins + usable_bins - 1 - fft_size / 2) * bin;
    const long long bins = std::llround((end_hz - f0_hz) / bin) + 1;
    // tuners far apart (a mode change on its way): nothing that stitches
    if (bins < 2 || bins > static_cast<long long>(MAX_CHANNELS) * fft_size) return false;
    step_hz = bin;
    output_fft.resize(static_cast<size_t>(bins));

    // The tuners' common response (tilt, roll-off) taken off: flat across each
    // band and every boundary (the stitch only runs under fft_mutex)
    static std::vector<float> shape;
    static uint32_t shape_ver = 0;
    nfloor::shape_db(fft_size, shape, &shape_ver);
    if (shape.size() != static_cast<size_t>(fft_size)) shape.assign(static_cast<size_t>(fft_size), 0.0f);

    // Each tuner up to half way to the next one's centre; a gap wider than a
    // tuner's band (none in heimdall's plan) stays at 0 dB
    size_t j = 0;
    for (int k = 0; k < count; k++) {
        const int t = order[k];
        const double fc = static_cast<double>(tuner_hz[t]);
        size_t end = output_fft.size();
        if (k + 1 < count) {
            const double mid = 0.5 * (fc + static_cast<double>(tuner_hz[order[k + 1]]));
            end = static_cast<size_t>(std::clamp<double>(std::ceil((mid - f0_hz) / bin), static_cast<double>(j),
                                                         static_cast<double>(output_fft.size())));
        }
        if (end <= j) continue;
        const std::vector<float>& s = channel_ffts[t];
        const float floor_db = channel_noise_floor(t, s);
        // grid bin j -> this tuner's bin (j - j0) + i0
        const long long i0 = fft_size / 2 + std::llround((f0_hz + static_cast<double>(j) * bin - fc) / bin);
        const size_t j0 = j;
        for (; j < end; j++) {
            const long long i = i0 + static_cast<long long>(j - j0);
            output_fft[j] = (i >= 0 && i < fft_size)
                                ? s[static_cast<size_t>(i)] - shape[static_cast<size_t>(i)] - floor_db : 0.0f;
        }
    }
    return true;
}

// Compress float magnitudes (dB) to uint8 for bandwidth reduction
// After noise floor normalization, values are 0dB (noise) to ~80dB (strong signals)
// Maps 0 dB to 120 dB → 0 to 255 (resolution: ~0.47 dB/step)
// This provides headroom for strong signals while keeping noise at 0
std::vector<uint8_t> FFTProcessor::compress_magnitudes(const std::vector<float>& magnitudes) {
    std::vector<uint8_t> compressed;
    compressed.reserve(magnitudes.size());

    constexpr float MIN_DB = 0.0f;     // Noise floor (normalized)
    constexpr float MAX_DB = 120.0f;   // Maximum expected signal
    constexpr float DB_RANGE = MAX_DB - MIN_DB;  // 120 dB
    constexpr float SCALE = 255.0f / DB_RANGE;   // 2.125

    for (float mag_db : magnitudes) {
        // Clamp to range and scale to 0-255
        float normalized = (mag_db - MIN_DB) * SCALE;
        int value = static_cast<int>(normalized + 0.5f);  // Round to nearest

        // Clamp to uint8 range
        if (value < 0) value = 0;
        if (value > 255) value = 255;

        compressed.push_back(static_cast<uint8_t>(value));
    }

    return compressed;
}

// Decompress uint8 back to float magnitudes (for testing)
std::vector<float> FFTProcessor::decompress_magnitudes(const std::vector<uint8_t>& compressed) {
    std::vector<float> magnitudes;
    magnitudes.reserve(compressed.size());

    constexpr float MIN_DB = 0.0f;     // Noise floor (normalized)
    constexpr float DB_RANGE = 120.0f;
    constexpr float SCALE = DB_RANGE / 255.0f;  // ~0.47 dB/step

    for (uint8_t val : compressed) {
        float mag_db = MIN_DB + (val * SCALE);
        magnitudes.push_back(mag_db);
    }

    return magnitudes;
}

// Decimate and compress wideband FFT for efficient transmission
CompressedFFT FFTProcessor::decimate_and_compress_wideband(
    const std::vector<float>& fft_data,
    float min_freq_mhz,
    float max_freq_mhz,
    int decimation_factor
) {
    CompressedFFT result;

    if (fft_data.empty() || decimation_factor < 1) {
        return result;
    }

    const size_t input_size = fft_data.size();
    const size_t output_size = (input_size + decimation_factor - 1) / decimation_factor;

    result.frequencies.reserve(output_size);
    std::vector<float> min_envelope_float;
    std::vector<float> max_envelope_float;
    min_envelope_float.reserve(output_size);
    max_envelope_float.reserve(output_size);

    const float freq_range = max_freq_mhz - min_freq_mhz;

    // Decimate using min/max envelope
    for (size_t i = 0; i < output_size; i++) {
        size_t start_idx = i * decimation_factor;
        size_t end_idx = std::min(start_idx + decimation_factor, input_size);

        if (start_idx >= input_size) break;

        float min_val = std::numeric_limits<float>::max();
        float max_val = std::numeric_limits<float>::lowest();

        for (size_t j = start_idx; j < end_idx; j++) {
            min_val = std::min(min_val, fft_data[j]);
            max_val = std::max(max_val, fft_data[j]);
        }

        // Calculate frequency for this decimated bin
        float freq = min_freq_mhz + (static_cast<float>(i * decimation_factor) / input_size) * freq_range;

        result.frequencies.push_back(freq);
        min_envelope_float.push_back(min_val);
        max_envelope_float.push_back(max_val);
    }

    // Compress magnitudes to uint8
    result.min_envelope = compress_magnitudes(min_envelope_float);
    result.max_envelope = compress_magnitudes(max_envelope_float);

    return result;
}

// Public wrapper for calculate_noise_floor helper function
// Calculates noise floor from FFT data using 10th percentile method
float FFTProcessor::calculate_noise_floor(const std::vector<float>& fft_data) {
    return ::calculate_noise_floor(fft_data);  // Call the helper in anonymous namespace
}

float FFTProcessor::channel_noise_floor(int channel, const std::vector<float>& fft_data) {
    float f;
    if (nfloor::floor_db(channel, &f)) return f;
    return ::calculate_noise_floor(fft_data);
}

// Reset all FFT buffers immediately (called on frequency change)
// This ensures no stale data from previous frequency is displayed
void FFTProcessor::reset_all_buffers() {
    std::lock_guard<std::mutex> lock(fft_mutex);

    // Reset all channel FFT buffers to noise floor level
    const float RESET_LEVEL = -100.0f;  // Below typical noise floor

    for (int ch = 0; ch < MAX_CHANNELS; ch++) {
        std::fill(fft_magnitudes[ch].begin(), fft_magnitudes[ch].end(), RESET_LEVEL);
        std::fill(fft_averaged[ch].begin(), fft_averaged[ch].end(), RESET_LEVEL);
    }
}

// Get peak magnitude from current FFT data for specified channel (in dB)
float FFTProcessor::get_peak_magnitude(int channel) {
    if (channel < 0 || channel >= MAX_CHANNELS) {
        return -120.0f;  // Return very low value for invalid channel
    }

    std::lock_guard<std::mutex> lock(fft_mutex);

    const auto& magnitudes = fft_averaged[channel];
    if (magnitudes.empty()) {
        return -120.0f;
    }

    // Find peak magnitude
    float peak = -120.0f;
    for (const float& mag : magnitudes) {
        if (mag > peak) {
            peak = mag;
        }
    }

    return peak;
}

// Check if signal exceeds squelch threshold
// Returns true if squelch is open (signal present), false if closed
// Note: squelch_threshold_db is relative to noise floor (0dB = noise floor)
bool FFTProcessor::check_squelch(int channel, float squelch_threshold_db) {
    if (channel < 0 || channel >= MAX_CHANNELS) {
        return false;
    }

    std::lock_guard<std::mutex> lock(fft_mutex);
    const auto& magnitudes = fft_averaged[channel];
    if (magnitudes.empty()) {
        return false;
    }

    // Calculate noise floor for this channel
    float noise_floor = channel_noise_floor(channel, magnitudes);

    // Find peak magnitude
    float peak = -120.0f;
    for (const float& mag : magnitudes) {
        if (mag > peak) {
            peak = mag;
        }
    }

    // Normalize peak relative to noise floor (so 0dB = noise floor)
    float normalized_peak = peak - noise_floor;

    return normalized_peak > squelch_threshold_db;
}

// Get peak magnitude within a specific frequency range (for per-decimator squelch)
// The range is specified as an offset from the center frequency and a bandwidth
// Note: This checks the fft_averaged data which is DC-centered
float FFTProcessor::get_peak_magnitude_in_range(int channel, float offset_hz, float bandwidth_hz) {
    if (channel < 0 || channel >= MAX_CHANNELS) {
        return -120.0f;
    }

    std::lock_guard<std::mutex> lock(fft_mutex);

    const auto& magnitudes = fft_averaged[channel];
    const int fft_size = current_fft_size.load();

    if (magnitudes.empty() || magnitudes.size() < static_cast<size_t>(fft_size)) {
        return -120.0f;
    }

    // FFT bins: DC at index 0, positive frequencies 1 to N/2, negative frequencies N/2+1 to N-1
    // After fftshift: negative frequencies first, then DC at N/2, then positive frequencies
    // Actually our FFT is stored with DC at center (bin N/2), negative freqs on left, positive on right

    const float sample_rate_hz = SAMPLE_RATE;  // 2.4 MHz
    const float hz_per_bin = sample_rate_hz / static_cast<float>(fft_size);

    // Calculate bin range for the specified frequency window
    // offset_hz is relative to tuner center (positive = higher freq)
    // bandwidth_hz is the total width to check

    float min_freq_hz = offset_hz - bandwidth_hz / 2.0f;
    float max_freq_hz = offset_hz + bandwidth_hz / 2.0f;

    // Convert to bin indices (DC is at center bin fft_size/2)
    int center_bin = fft_size / 2;
    int min_bin = center_bin + static_cast<int>(min_freq_hz / hz_per_bin);
    int max_bin = center_bin + static_cast<int>(max_freq_hz / hz_per_bin);

    // Clamp to valid range
    min_bin = std::max(0, min_bin);
    max_bin = std::min(fft_size - 1, max_bin);

    if (min_bin > max_bin) {
        return -120.0f;
    }

    // Find peak magnitude in the specified range
    float peak = -120.0f;
    for (int i = min_bin; i <= max_bin; i++) {
        if (magnitudes[i] > peak) {
            peak = magnitudes[i];
        }
    }

    return peak;
}

// Check squelch within a specific frequency range
// Note: squelch_threshold_db is relative to noise floor (0dB = noise floor)
float FFTProcessor::get_range_peak_db(int channel, float offset_hz, float bandwidth_hz,
                                      int exclude_dc_bins) {
    if (channel < 0 || channel >= MAX_CHANNELS) {
        return -999.0f;
    }

    std::lock_guard<std::mutex> lock(fft_mutex);

    const auto& magnitudes = fft_averaged[channel];
    const int fft_size = current_fft_size.load();

    if (magnitudes.empty() || magnitudes.size() < static_cast<size_t>(fft_size)) {
        return -999.0f;  // no valid FFT data (e.g. right after a retune reset)
    }

    // Calculate noise floor for this channel (for normalization)
    float noise_floor = channel_noise_floor(channel, magnitudes);

    // Calculate bin range for the specified frequency window
    const float sample_rate_hz = SAMPLE_RATE;
    const float hz_per_bin = sample_rate_hz / static_cast<float>(fft_size);

    float min_freq_hz = offset_hz - bandwidth_hz / 2.0f;
    float max_freq_hz = offset_hz + bandwidth_hz / 2.0f;

    int center_bin = fft_size / 2;
    int min_bin = center_bin + static_cast<int>(min_freq_hz / hz_per_bin);
    int max_bin = center_bin + static_cast<int>(max_freq_hz / hz_per_bin);

    min_bin = std::max(0, min_bin);
    max_bin = std::min(fft_size - 1, max_bin);

    if (min_bin > max_bin) {
        return -999.0f;
    }

    // Find peak magnitude in the specified range, optionally skipping the
    // bins around DC (residual center spike)
    float peak = -120.0f;
    for (int i = min_bin; i <= max_bin; i++) {
        if (exclude_dc_bins > 0 && std::abs(i - center_bin) <= exclude_dc_bins) {
            continue;
        }
        if (magnitudes[i] > peak) {
            peak = magnitudes[i];
        }
    }

    // Normalize peak relative to noise floor (so 0dB = noise floor)
    return peak - noise_floor;
}

bool FFTProcessor::band_power(int channel, float offset_hz, float bandwidth_hz, int exclude_dc_bins, BandPower* out) {
    if (channel < 0 || channel >= MAX_CHANNELS || !(bandwidth_hz > 0)) return false;
    std::lock_guard<std::mutex> lock(fft_mutex);
    const auto& raw = fft_magnitudes[channel];
    const int fft_size = current_fft_size.load();
    if (raw.size() < static_cast<size_t>(fft_size) || fft_size < 64) return false;
    float noise_db;
    if (!nfloor::bin_noise_db(channel, fft_size, &noise_db)) return false;
    const float hz_per_bin = static_cast<float>(SAMPLE_RATE) / static_cast<float>(fft_size);
    const int center_bin = fft_size / 2;
    const int min_bin = std::max(0, center_bin + static_cast<int>(std::lround((offset_hz - bandwidth_hz / 2.0f) / hz_per_bin)));
    const int max_bin = std::min(fft_size - 1, center_bin + static_cast<int>(std::lround((offset_hz + bandwidth_hz / 2.0f) / hz_per_bin)));
    if (min_bin > max_bin) return false;
    // sum_k |X_k|^2 scale = mean |x w|^2 (scale 1 / (samples x fft size) - also
    // when zero-padded); a Hamming window's mean w^2 = 0.54^2 + 0.46^2 / 2
    constexpr double WIN_POWER = 0.3974;
    constexpr float DB_TO_LN = 0.230258509f;   // ln(10) / 10
    double band = 0;
    int used = 0;
    const int in_band = max_bin - min_bin + 1;
    for (int i = min_bin; i <= max_bin; i++) {
        if (exclude_dc_bins > 0 && std::abs(i - center_bin) <= exclude_dc_bins) continue;
        band += std::exp(raw[i] * DB_TO_LN);
        used++;
    }
    if (!used) return false;
    band *= static_cast<double>(in_band) / used;
    const double noise = in_band * std::pow(10.0, noise_db / 10.0);
    out->sig = (band - noise) / WIN_POWER;
    out->noise = noise / WIN_POWER;
    // (the bins left out: the rest's quantile, scaled up with them)
    const int samples = channel_frame_samples[channel];
    const double pad = samples > 0 && samples < fft_size ? static_cast<double>(fft_size) / samples : 1.0;
    out->thresh = out->noise * std::max(1.0, noise_quantile(used, pad, fft_size) - 1.0);
    out->total = channel_frame_power[channel] / WIN_POWER;
    out->bins = in_band;
    return true;
}

bool FFTProcessor::check_squelch_in_range(int channel, float squelch_threshold_db,
                                          float offset_hz, float bandwidth_hz,
                                          int exclude_dc_bins) {
    const float peak_db = get_range_peak_db(channel, offset_hz, bandwidth_hz, exclude_dc_bins);
    if (peak_db <= -900.0f) {
        return false;  // no data -> squelch closed (legacy semantics)
    }
    return peak_db > squelch_threshold_db;
}


float FFTProcessor::beam_floor_db(const BeamformedFFTData& bf) {
    if (bf.averaged.empty()) return 0.0f;
    // Per-thread scratch: called per packet from the pipeline and FM threads.
    thread_local std::vector<float> sorted_mags;
    sorted_mags.assign(bf.averaged.begin(), bf.averaged.end());
    const auto p10 = sorted_mags.begin() + static_cast<std::ptrdiff_t>(sorted_mags.size() / 10);
    std::nth_element(sorted_mags.begin(), p10, sorted_mags.end());
    if (!bf.noise_known) return *p10;
    // The 10th percentile of noise averaged in dB: its mean lies 2.5 dB below the mean power,
    // a bin's spread is 5.57 dB, less the averaging
    const float alpha = std::clamp(averaging_alpha.load(std::memory_order_relaxed), 0.001f, 1.0f);
    return std::min(*p10, bf.noise_avg - 2.51f - 1.28f * 5.57f * std::sqrt(alpha / (2.0f - alpha)));
}

// Check squelch on one decimator's beamformed FFT data
// Note: bf.averaged contains RAW dB values, we must normalize here
bool FFTProcessor::check_squelch_beamformed(const BeamformedFFTData& bf, float squelch_threshold_db) {
    // Check if beamformed data is valid
    if (!bf.valid.load(std::memory_order_acquire)) {
        return false;  // No valid beamformed data, squelch closed
    }

    std::lock_guard<std::mutex> lock(bf.mutex);

    if (bf.averaged.empty()) {
        return false;  // No data, squelch closed
    }

    const float noise_floor = beam_floor_db(bf);

    // Find peak in beamformed FFT
    float raw_peak = -120.0f;
    for (const float& mag : bf.averaged) {
        if (mag > raw_peak) {
            raw_peak = mag;
        }
    }

    // Normalize peak relative to noise floor (so 0dB = noise floor, matching display)
    float normalized_peak = raw_peak - noise_floor;

    return normalized_peak > squelch_threshold_db;
}

// Process beamformed IQ data into one decimator's beamformed-FFT slice (out).
// Uses a shared FFT context for beamformed data (different sample rate); the
// context is mutex-guarded so this is safe even if called from multiple threads.
void FFTProcessor::process_beamformed_fft(BeamformedFFTData& out,
                                           const std::complex<float>* iq_data, size_t num_samples,
                                           float center_freq_hz, float sample_rate_hz,
                                           float bandwidth_hz, float noise_hz_db) {
    // Use a fixed FFT size for beamformed data (1024 is good for decimated data)
    constexpr int BEAMFORMED_FFT_SIZE = 1024;

    // Minimum samples per FFT. A block shorter than that (bandwidths of 8 kHz
    // and below: 16384 / 300 = ~55 samples per block at 8 kHz, ~7 at 1 kHz) is
    // collected in out.pending until there are enough - this used to skip
    // those blocks, so at <= 4 kHz the beamformed FFT never ran and its
    // squelch never updated. Zero-padding covers the rest of the 1024 points.
    constexpr size_t MIN_SAMPLES = 64;
    if (!iq_data || num_samples == 0) return;
    std::vector<std::complex<float>> gathered;
    if (num_samples < MIN_SAMPLES) {
        std::lock_guard<std::mutex> pl(out.mutex);
        if (out.pending_rate_hz != sample_rate_hz || out.pending_center_hz != center_freq_hz) {
            out.pending.clear();  // retune / bandwidth change: never mix the two
            out.pending_rate_hz = sample_rate_hz;
            out.pending_center_hz = center_freq_hz;
        }
        out.pending.insert(out.pending.end(), iq_data, iq_data + num_samples);
        if (out.pending.size() < MIN_SAMPLES) return;
        gathered.swap(out.pending);
        iq_data = gathered.data();
        num_samples = gathered.size();
    } else {
        std::lock_guard<std::mutex> pl(out.mutex);
        out.pending.clear();
    }

    // Use a static context for beamformed FFT (thread-safe via mutex)
    static kfft_plan bf_plan = nullptr;
    static kfft_complex* bf_fft_in = nullptr;
    static kfft_complex* bf_fft_out = nullptr;
    static std::vector<float> bf_window;
    static std::mutex bf_fft_mutex;
    static bool bf_initialized = false;

    std::lock_guard<std::mutex> lock(bf_fft_mutex);

    // Initialize on first call
    if (!bf_initialized) {
        bf_fft_in = kfft_alloc_complex(BEAMFORMED_FFT_SIZE);
        bf_fft_out = kfft_alloc_complex(BEAMFORMED_FFT_SIZE);
        bf_plan = kfft_plan_dft_1d(BEAMFORMED_FFT_SIZE, bf_fft_in, bf_fft_out, KFFT_FORWARD);

        // Pre-compute Hamming window
        bf_window.resize(BEAMFORMED_FFT_SIZE);
        for (int i = 0; i < BEAMFORMED_FFT_SIZE; i++) {
            bf_window[i] = 0.54f - 0.46f * cosf(2.0f * M_PI * i / (BEAMFORMED_FFT_SIZE - 1));
        }

        bf_initialized = true;
        std::cout << "Beamformed FFT initialized: " << BEAMFORMED_FFT_SIZE << " points" << std::endl;
    }

    // Determine how many samples to use
    size_t max_samples = std::min(static_cast<size_t>(BEAMFORMED_FFT_SIZE), num_samples);

    // Compute scale factor
    float scale = 1.0f / (static_cast<float>(max_samples) * BEAMFORMED_FFT_SIZE);

    // Copy data with windowing
    if (max_samples < static_cast<size_t>(BEAMFORMED_FFT_SIZE)) {
        // Dynamic window for smaller data
        float inv_n = 1.0f / (max_samples - 1);
        for (size_t i = 0; i < max_samples; i++) {
            float win = 0.54f - 0.46f * cosf(2.0f * M_PI * i * inv_n);
            bf_fft_in[i][0] = iq_data[i].real() * win;
            bf_fft_in[i][1] = iq_data[i].imag() * win;
        }
        // Zero-pad the rest
        std::memset(&bf_fft_in[max_samples], 0, (BEAMFORMED_FFT_SIZE - max_samples) * sizeof(kfft_complex));
    } else {
        // Use pre-computed window
        for (size_t i = 0; i < max_samples; i++) {
            bf_fft_in[i][0] = iq_data[i].real() * bf_window[i];
            bf_fft_in[i][1] = iq_data[i].imag() * bf_window[i];
        }
    }

    // Execute FFT
    kfft_execute(bf_plan);

    // Lock this decimator's beamformed FFT output mutex
    std::lock_guard<std::mutex> out_lock(out.mutex);

    // The bins within the VFO's bandwidth (all of them when it fills its rate)
    int kept = BEAMFORMED_FFT_SIZE;
    if (bandwidth_hz > 0 && bandwidth_hz < sample_rate_hz) {
        // a multiple of 8: the overlay message max-pools by powers of two
        kept = static_cast<int>(std::lround(BEAMFORMED_FFT_SIZE * bandwidth_hz / sample_rate_hz / 8.0)) * 8;
        kept = std::clamp(kept, 16, BEAMFORMED_FFT_SIZE);
    }
    const int first = (BEAMFORMED_FFT_SIZE - kept) / 2;

    // Resize output vectors if needed
    if (out.magnitudes.size() != static_cast<size_t>(kept)) {
        out.magnitudes.resize(kept);
        out.averaged.resize(kept);
        std::fill(out.averaged.begin(), out.averaged.end(), -80.0f);
    }

    // Get averaging alpha
    float alpha = averaging_alpha.load(std::memory_order_relaxed);

    // the noise in one of these bins (sample_rate / size wide), averaged as they are
    if (is_finite_value(noise_hz_db)) {
        const float bin_db = noise_hz_db + 10.0f * std::log10(sample_rate_hz / BEAMFORMED_FFT_SIZE);
        out.noise_avg = out.noise_known ? out.noise_avg + alpha * (bin_db - out.noise_avg) : bin_db;
        out.noise_known = true;
    } else {
        out.noise_known = false;
    }

    // DC-centred: point k = FFT bin first + k + N/2 (mod N), as two straight
    // runs - up to the wrap, then from bin 0
    const int k0 = std::min(kept, BEAMFORMED_FFT_SIZE / 2 - first);
    bins_to_db(bf_fft_out + first + BEAMFORMED_FFT_SIZE / 2, k0, scale, alpha, out.magnitudes.data(), out.averaged.data());
    bins_to_db(bf_fft_out, kept - k0, scale, alpha, out.magnitudes.data() + k0, out.averaged.data() + k0);

    // Update metadata (the span of the bins kept: point k sits at
    // centre - bandwidth / 2 + k * bandwidth / kept, as for the whole rate)
    out.center_freq_hz.store(center_freq_hz, std::memory_order_relaxed);
    out.bandwidth_hz.store(sample_rate_hz * kept / BEAMFORMED_FFT_SIZE, std::memory_order_relaxed);
    out.valid.store(true, std::memory_order_release);
}