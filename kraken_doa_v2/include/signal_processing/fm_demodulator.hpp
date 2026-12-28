#pragma once

#include <vector>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <complex>
#include <liquid/liquid.h>
#include <opus/opus.h>
#include "config.hpp"
#include "utils/ring_buffer.hpp"
#include "signal_processing/ssb_demod.hpp"

// Demodulator mode enum
enum class DemodulatorMode {
    WBFM,   // Wideband FM (broadcast FM, 75kHz deviation)
    NBFM,   // Narrowband FM (voice comms, ~5kHz deviation)
    AM,     // Amplitude Modulation (envelope detection)
    DIGITAL,// Decoded digital voice from the VFO's digital decoder (the FM
            // path runs as NBFM only to clock the audio; its output is replaced)
    // single sideband: the VFO on the suppressed carrier, the voice above
    // (USB) / below (LSB) it; CW: the VFO on the carrier, heard at the BFO
    // pitch through a narrow filter (ssb_demod.hpp). After DIGITAL: the
    // older values keep their numbers
    USB,
    LSB,
    CW
};

inline bool is_ssb_mode(DemodulatorMode m) {
    return m == DemodulatorMode::USB || m == DemodulatorMode::LSB || m == DemodulatorMode::CW;
}

class FMDemodulatorRobust {
private:
    // liquid-dsp objects. Must be null-initialized: recreateFilters() and the
    // destructor call *_destroy() on any non-null pointer, which would free
    // garbage for a stack/heap-constructed instance.
    agc_crcf rf_agc = nullptr;   // AM only
    iirfilt_rrrf deemphasis = nullptr;
    iirfilt_rrrf dc_blocker = nullptr;

    // Audio buffer
    AudioRingBuffer audio_ring_buffer;
    std::atomic<bool> initial_fill_complete{false};
    std::atomic<bool> first_fill_logged_{false};
    // Latency control - get_audio_buffer's thread (the ring's reader) only
    size_t lat_min_ = SIZE_MAX;   // the least fill before a read this window
    int lat_reads_ = 0;
    bool fade_in_ = false;        // the first read after (re)buffering
    std::vector<float> xfade_;

    // Opus encoder for audio compression
    OpusEncoder* opus_encoder = nullptr;   // made by the first get_opus_packet()
    bool opus_failed_ = false;
    std::vector<opus_int16> opus_input_buffer;  // int16 input for Opus
    std::vector<unsigned char> opus_output_buffer;  // Encoded Opus packet
    static constexpr int OPUS_BITRATE = 32000;  // 32 kbps (good quality for FM)
    static constexpr int OPUS_COMPLEXITY = 5;   // 0-10, 5 is balanced

    // Monitoring
    std::atomic<float> signal_strength{0.0f};
    std::atomic<float> audio_level{0.0f};

    // Thread safety
    mutable std::mutex process_mutex;
    std::atomic<bool> processing_enabled{true};

    // Configuration - proper FM handling
    std::atomic<float> input_sample_rate{240000.0f};
    static constexpr float WBFM_DEVIATION_HZ = 75000.0f;  // 75kHz for wideband FM (broadcast)
    static constexpr float NBFM_DEVIATION_HZ = 5000.0f;   // 5kHz for narrowband FM (voice comms)
    std::atomic<DemodulatorMode> current_mode{DemodulatorMode::WBFM};

    // DC removal for NBFM/AM (simple IIR high-pass, faster than WBFM DC blocker)
    float nbfm_dc_alpha{0.995f};  // NBFM DC removal (10 Hz corner, set per rate in recreateFilters)
    float nbfm_dc_state{0.0f};    // DC filter state

    // AM demodulation state
    float am_dc_alpha{0.99f};     // DC removal for AM (30 Hz corner, set per rate in recreateFilters)
    float am_dc_state{0.0f};      // AM DC filter state
    float am_agc_gain{1.0f};      // AM AGC gain
    float am_agc_alpha{0.05f};    // AM envelope AGC rate (tau 0.5 s, set per rate in recreateFilters)
    
    // Resampling support
    resamp_rrrf audio_resampler = nullptr;  // Real-to-real resampler for audio
    // Downsampling (input > 48 kHz): multi-stage half-band + arbitrary
    // resampler, used instead of audio_resampler (see recreateFilters)
    msresamp_rrrf audio_msresampler = nullptr;
    std::atomic<float> resampling_ratio{1.0f};
    // The ratio the current resampler was BUILT with (recreateFilters, under
    // process_mutex). Output buffers are sized from this: resampling_ratio
    // changes as soon as the rate does, before the resampler is rebuilt.
    float built_ratio_ = 1.0f;
    
    // Filter recreation tracking
    std::atomic<bool> need_filter_recreation{false};

    // clock_samples(): the fraction of an output sample carried over; the last
    // mode set was DIGITAL
    double clock_frac_ = 0.0;
    bool clocked_ = false;

    // FM discriminator state: the previous sample. Zero after a
    // reset, so the first output is 0 (atan2(0, 0)).
    std::complex<float> prev_sample{0.0f, 0.0f};

    // USB / LSB / CW (built by recreateFilters): its own working rate, which
    // the audio resampler then takes to 48 kHz
    SsbDemod ssb_;
    int cw_gen_seen_ = -1;
    static std::atomic<float> s_cw_pitch_, s_cw_width_;
    static std::atomic<int> s_cw_gen_;

    // Pre-allocated work buffers (avoid heap alloc per call in process_decimated_samples)
    std::vector<float> work_demod_audio_;
    std::vector<float> work_processed_audio_;

public:
    FMDemodulatorRobust();
    ~FMDemodulatorRobust();

    // Configuration methods
    void setInputSampleRate(float rate_hz);
    float getInputSampleRate() const;
    void updateFiltersIfNeeded();

    // Demodulator mode control
    void setDemodulatorMode(DemodulatorMode mode);
    // CW's BFO pitch and filter width for every CW demodulator (Hz; the
    // CW_PITCH / CW_WIDTH settings): each rebuilds with its next block
    static void set_cw(float pitch_hz, float width_hz);
    static float cw_pitch() { return s_cw_pitch_.load(); }
    static float cw_width() { return s_cw_width_.load(); }
    DemodulatorMode getDemodulatorMode() const;
    float getCurrentDeviation() const;
    
    // Process pre-decimated complex samples into 48 kHz audio. audio_out is
    // cleared and refilled; the caller keeps it across calls so its capacity is
    // reused (left empty when nothing was produced).
    void process_decimated_samples(std::vector<std::complex<float>>&& decimated_samples,
                                   std::vector<float>& audio_out);

    // DIGITAL: the VFO's audio is its decoder's voice - only the 48 kHz samples
    // this block is worth, as silence for the caller to fill. Nothing is
    // demodulated (a 2.4 MHz VFO's unheard NBFM took a quarter of a Pi 5 core)
    void clock_samples(const std::vector<std::complex<float>>& decimated_samples,
                       std::vector<float>& audio_out);
    
    void add_audio_samples(const std::vector<float>& samples);
    std::vector<float> get_audio_buffer(size_t requested_samples = 480);
    std::vector<unsigned char> get_opus_packet(size_t requested_samples = 480);

    float get_signal_strength() const;
    float get_audio_level() const;
    void get_buffer_stats(size_t& writes, size_t& reads, size_t& over, size_t& under) const;
    float get_buffer_fill() const;
    
    void disable_processing();
    void enable_processing();
    bool is_processing_enabled() const;
    void reset_audio_buffer();  // Clear audio buffer (call after FFT settings change)

    // Wideband mode support
    static int get_tuner_for_frequency(uint32_t target_freq_hz,
                                        const std::array<std::atomic<uint32_t>, MAX_CHANNELS>& tuner_freqs,
                                        int num_tuners);

private:
    void recreateFilters();
    void setupAudioProcessing(float input_rate);

};
