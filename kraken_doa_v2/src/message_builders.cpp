#include "wb_board.hpp"
#include "load_guard.hpp"
#include "app_version.hpp"
#include "antenna_bias.hpp"
#include "cert_status.hpp"
#include "utils/version_info.hpp"
#include "utils/platform.hpp"
#include "message_builders.hpp"
#include "globals.hpp"
#include "config.hpp"
#include "signal_processing/fft_processor.hpp"
#include "signal_processing/fm_demodulator.hpp"
#include "signal_processing/audio_mixer.hpp"
#include "signal_processing/beamformer.hpp"
#include "decimator_manager.hpp"
#include "scanner_manager.hpp"
#include "networking/binary_message.hpp"
#include "networking/gpsd_client.hpp"
#include "networking/web_mapper.hpp"
#include "station_info.hpp"
#include "channel_manager.hpp"
#include "doa_logger.hpp"
#include "utils/system_stats.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"
#include "incidents.hpp"
#include "vfo_level.hpp"
#include "trunk_follow.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <iostream>
#include <iomanip>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <map>
#include <set>
#include <mutex>
#ifdef _WIN32
#include <filesystem>
#include <system_error>
#endif

using namespace std;
using namespace std::chrono;

extern DecimatorManager decimator_manager;

// Cached frequency arrays for scanner (avoid heap alloc every frame)
static std::vector<float> cached_wideband_freqs;
static float cached_wb_min_freq = 0, cached_wb_max_freq = 0;
static size_t cached_wb_size = 0;

static std::vector<float> cached_coherent_freqs;
static float cached_coh_center_freq = 0;
static size_t cached_coh_size = 0;
static int cached_coh_fft_size = 0;

// Downsampling of the old-format frames (types 0 / 6 / 4, pages without
// spectrum views): SPECTRUM_LEGACY_POINTS per tuner band, as the removed
// "Downsampling" setting's default gave (8 at 16384)
static int legacy_fft_decimation() {
    return std::max(1, current_fft_size.load() / SPECTRUM_LEGACY_POINTS);
}

// The same for one tuner channel's spectrum: its floor as the squelch sees it
// - the receiver's remembered floor while a signal fills the band
static void normalize_to_channel_floor(std::vector<float>& fft_data, int channel) {
    const float noise_floor = FFTProcessor::channel_noise_floor(channel, fft_data);
    for (float& mag : fft_data) {
        mag -= noise_floor;
    }
}

string MessageBuilders::build_fft_message(SpectrumSnapshot* snap, bool legacy) {
    lock_guard<mutex> lock(fft_mutex);
    if (snap) {
        for (auto& d : snap->disp) d.valid = false;
        snap->independent = false;
    }

    BinaryMessage msg;
    msg.add_value(uint32_t(0)); // FFT message type

    // Check for wideband mode
    bool wideband_active = wideband_mode_enabled.load();

    if (!data_ready || num_channels == 0) {
        msg.add_value(uint32_t(0));
        // Get decimation from first decimator if available
        int decimation = 1;
        if (decimator_manager.getDecimatorCount() > 0) {
            auto dec = decimator_manager.getDecimator(0);
            if (dec && dec->decimator) {
                decimation = dec->decimator->getDecimationFactor();
            }
        }
        msg.add_value(static_cast<uint32_t>(decimation));
        msg.add_value(100.0f);
        msg.add_value(49.6f);
        msg.add_value(0.1f);
        msg.add_value(uint32_t(0));
        msg.add_value(uint32_t(0));
        return msg.to_string();
    }

    int channels = num_channels.load();
    int current_active = active_channel.load();

    if (current_active >= channels || current_active >= MAX_CHANNELS) {
        current_active = 0;
        active_channel = 0;
    }

    // Independent mode: one spectrum per tuner, all in one message (type 6):
    //   u32 6, u32 nch, f32 avg_alpha, f32 sample_rate_hz, f32 bin_step_hz,
    //   per tuner: u32 center_hz, f32 gain_db, u32 ds, u8 min[ds], u8 max[ds]
    // Bin i sits at center - sample_rate/2 + i*bin_step (decimate_fft_compressed)
    if (independent_mode_enabled.load()) {
        BinaryMessage im;
        im.add_value(uint32_t(6));
        const int nch = min(channels, MAX_CHANNELS);
        const int dec = legacy_fft_decimation();
        im.add_value(static_cast<uint32_t>(nch));
        im.add_value(averaging_alpha.load());
        im.add_value(static_cast<float>(SAMPLE_RATE));
        im.add_value(static_cast<float>(SAMPLE_RATE * dec / max(1, current_fft_size.load())));
        static std::vector<float> norm;
        for (int ch = 0; ch < nch; ch++) {
            im.add_value(static_cast<uint32_t>(exact_tuner_hz(ch)));
            im.add_value(ChannelManager::get_gain(ch));
            if (ch >= static_cast<int>(fft_averaged.size()) || fft_averaged[ch].empty()) {
                im.add_value(uint32_t(0));
                continue;
            }
            norm = fft_averaged[ch];
            normalize_to_channel_floor(norm, ch);
            if (snap && norm.size() >= 2) {
                SpectrumDisplay& d = snap->disp[1 + ch];
                d.valid = true;
                d.center_hz = static_cast<double>(exact_tuner_hz(ch));
                d.step_hz = static_cast<double>(SAMPLE_RATE) / static_cast<double>(norm.size());
                d.f0_hz = d.center_hz - static_cast<double>(SAMPLE_RATE) / 2.0;  // as decimate_fft_compressed
                d.gain_db = ChannelManager::get_gain(ch);
                d.db = norm;
            }
            if (!legacy) continue;
            CompressedDecimatedFFT c = FFTProcessor::decimate_fft_compressed(
                norm, exact_tuner_hz(ch) / 1e6f, dec);
            im.add_value(static_cast<uint32_t>(c.min_envelope.size()));
            im.add_vector(c.min_envelope);
            im.add_vector(c.max_envelope);
        }
        if (snap) {
            snap->independent = true;
            snap->channels = static_cast<uint8_t>(nch);
            snap->avg_alpha = averaging_alpha.load();
        }
        return legacy ? im.to_string() : string();
    }

    // Wideband scan mode: the tuners' averaged spectra side by side, each
    // relative to its own floor - the one its VFOs' squelch uses (nfloor: a
    // tuner whose band a signal from its neighbours fills takes their floor,
    // so the signal goes on across the boundary instead of dropping to 0 dB
    // there). Every frame of every tuner is averaged by the FFT workers, as in
    // coherent mode - no second average here
    if (wideband_active) {
        // After an averaging reset the tuners hold the reset level until their
        // first new frame: the pages keep the last spectrum meanwhile (the
        // single-tuner display below would flash up for a frame)
        if (!fft_data_valid.load(std::memory_order_acquire)) return string();

        std::array<uint64_t, MAX_CHANNELS> tuner_hz;
        for (int i = 0; i < MAX_CHANNELS; i++) {
            tuner_hz[i] = tuner_frequencies[i].load(std::memory_order_relaxed);
        }

        static std::vector<float> normalized_wideband;
        double f0_hz = 0.0, step_hz = 0.0;
        if (FFTProcessor::stitch_wideband_fft(fft_averaged, tuner_hz, channels, normalized_wideband,
                                              f0_hz, step_hz)) {
            // bin i at min + i / size * (max - min) (the scanner's frequencies,
            // decimate_and_compress_wideband)
            const float min_freq_mhz = static_cast<float>(f0_hz / 1e6);
            const float max_freq_mhz = static_cast<float>(
                (f0_hz + static_cast<double>(normalized_wideband.size()) * step_hz) / 1e6);

            // Feed normalized FFT data to discrete scanner for signal detection
            if (scanner_manager.isRunning()) {
                // Rebuild frequency array only when parameters change
                size_t wb_size = normalized_wideband.size();
                if (wb_size != cached_wb_size || min_freq_mhz != cached_wb_min_freq || max_freq_mhz != cached_wb_max_freq) {
                    cached_wb_size = wb_size;
                    cached_wb_min_freq = min_freq_mhz;
                    cached_wb_max_freq = max_freq_mhz;
                    cached_wideband_freqs.resize(wb_size);
                    float freq_step_mhz = (max_freq_mhz - min_freq_mhz) / static_cast<float>(wb_size);
                    for (size_t i = 0; i < wb_size; i++) {
                        cached_wideband_freqs[i] = min_freq_mhz + (i * freq_step_mhz);
                    }
                }
                scanner_manager.updateFFTData(normalized_wideband, cached_wideband_freqs);
            }

            if (snap && normalized_wideband.size() >= 2) {
                SpectrumDisplay& d = snap->disp[0];
                d.valid = true;
                d.f0_hz = f0_hz;
                d.step_hz = step_hz;
                d.center_hz = f0_hz + static_cast<double>(normalized_wideband.size() - 1) * step_hz / 2.0;
                d.gain_db = ChannelManager::get_gain(0);
                d.db = normalized_wideband;
                snap->marker = 0xFE;
                snap->channels = static_cast<uint8_t>(channels);
                snap->avg_alpha = averaging_alpha.load();
            }
            if (!legacy) return string();

            // Decimate and compress the wideband FFT (old-format frames)
            const int wideband_decimation = legacy_fft_decimation();
            CompressedFFT compressed = FFTProcessor::decimate_and_compress_wideband(
                normalized_wideband,
                min_freq_mhz,
                max_freq_mhz,
                wideband_decimation
            );

            // Build message with compressed wideband data
            msg.add_value(static_cast<uint32_t>(channels));
            msg.add_value(uint32_t(1)); // Decimation (not applicable in wideband mode)
            msg.add_value((min_freq_mhz + max_freq_mhz) / 2.0f); // Center frequency
            msg.add_value(ChannelManager::get_gain(0)); // Use first channel gain
            msg.add_value(averaging_alpha.load());
            msg.add_value(uint32_t(0xFE)); // Special marker for compressed wideband mode (0xFE instead of 0xFF)

            msg.add_value(static_cast<uint32_t>(compressed.frequencies.size()));

            // Add compressed data (frequencies as float32, magnitudes as uint8)
            msg.add_vector(compressed.frequencies);
            msg.add_vector(compressed.min_envelope);  // uint8 compressed
            msg.add_vector(compressed.max_envelope);  // uint8 compressed

            return msg.to_string();
        }
        // Stitching failed - fall back to normal mode
        static int empty_warning_counter = 0;
        if ((empty_warning_counter++ % 50) == 0) {
            cerr << "WARNING: Wideband FFT stitching produced empty result! Falling back to single-channel display." << endl;
            cerr << "  Check that FFT data is available for all channels." << endl;
        }
        // Fall through to normal mode processing below
    }
    
    // Get decimation from first decimator
    int decimation = 1;
    if (decimator_manager.getDecimatorCount() > 0) {
        auto dec = decimator_manager.getDecimator(0);
        if (dec && dec->decimator) {
            decimation = dec->decimator->getDecimationFactor();
        }
    }

    if (current_active >= fft_averaged.size() || fft_averaged[current_active].empty()) {
        msg.add_value(static_cast<uint32_t>(channels));
        msg.add_value(static_cast<uint32_t>(decimation));
        msg.add_value(ChannelManager::get_frequency(current_active) / 1e6f);
        msg.add_value(ChannelManager::get_gain(current_active));
        msg.add_value(averaging_alpha.load());
        msg.add_value(static_cast<uint32_t>(current_active));
        msg.add_value(uint32_t(0));
        return msg.to_string();
    }

    msg.add_value(static_cast<uint32_t>(channels));
    msg.add_value(static_cast<uint32_t>(decimation));

    float active_freq_mhz = ChannelManager::get_frequency(current_active) / 1e6f;
    float active_gain_db = ChannelManager::get_gain(current_active);

    msg.add_value(active_freq_mhz);
    msg.add_value(active_gain_db);
    msg.add_value(averaging_alpha.load());

    // Use bit 7 (0x80) to indicate compressed format
    // Compressed channel: 0x80 | channel_id (128-135 for channels 0-7)
    // Uncompressed channel: channel_id (0-7)
    // Wideband compressed: 0xFE (254)
    // Wideband uncompressed: 0xFF (255)
    uint32_t channel_marker = 0x80 | current_active;  // Compressed single-channel format
    msg.add_value(channel_marker);

    float center_freq_mhz = active_freq_mhz;

    // Normalize noise floor to 0dB for consistent display and squelch detection
    static std::vector<float> normalized_fft;
    normalized_fft = fft_averaged[current_active];
    normalize_to_channel_floor(normalized_fft, current_active);

    // SIGNAL MONITORING IN LOCKED STATE:
    // Feed normalized coherent FFT to scanner to monitor signal presence
    // Scanner will automatically resume scanning if signal drops below squelch
    if (scanner_manager.isRunning() && scanner_manager.getState() == ScannerState::LOCKED) {
        // Rebuild coherent frequency array only when parameters change
        size_t coh_size = normalized_fft.size();
        int coh_fft_size = current_fft_size.load();
        if (coh_size != cached_coh_size || center_freq_mhz != cached_coh_center_freq || coh_fft_size != cached_coh_fft_size) {
            cached_coh_size = coh_size;
            cached_coh_center_freq = center_freq_mhz;
            cached_coh_fft_size = coh_fft_size;
            cached_coherent_freqs.resize(coh_size);
            float freq_step_mhz = (SAMPLE_RATE / static_cast<float>(coh_fft_size)) / 1e6f;
            float start_freq_mhz = center_freq_mhz - (SAMPLE_RATE / 2.0f) / 1e6f;
            for (size_t i = 0; i < coh_size; i++) {
                cached_coherent_freqs[i] = start_freq_mhz + (i * freq_step_mhz);
            }
        }
        scanner_manager.updateFFTData(normalized_fft, cached_coherent_freqs);
    }

    if (snap && normalized_fft.size() >= 2) {
        // the exact centre (the header's float MHz is ~30 Hz coarse at 400 MHz,
        // more than a bin at full zoom)
        SpectrumDisplay& d = snap->disp[0];
        const uint64_t hz = coherent_tuner_hz();
        d.valid = true;
        d.center_hz = hz ? static_cast<double>(hz)
                         : static_cast<double>(ChannelManager::get_frequency(current_active));
        d.step_hz = static_cast<double>(SAMPLE_RATE) / static_cast<double>(normalized_fft.size());
        d.f0_hz = d.center_hz - static_cast<double>(SAMPLE_RATE) / 2.0;  // as decimate_fft_compressed
        d.gain_db = active_gain_db;
        d.db = normalized_fft;
        snap->marker = static_cast<uint8_t>(0x80 | current_active);
        snap->channels = static_cast<uint8_t>(channels);
        snap->avg_alpha = averaging_alpha.load();
    }
    if (!legacy) return string();

    CompressedDecimatedFFT compressed = FFTProcessor::decimate_fft_compressed(normalized_fft, center_freq_mhz, legacy_fft_decimation());

    msg.add_value(static_cast<uint32_t>(compressed.frequencies.size()));

    // Add compressed data (frequencies as float32, magnitudes as uint8)
    msg.add_vector(compressed.frequencies);
    msg.add_vector(compressed.min_envelope);  // uint8 compressed
    msg.add_vector(compressed.max_envelope);  // uint8 compressed

    return msg.to_string();
}

// Spectrum view (type 7), little-endian, 64-byte header:
//   u32 7 | u8 display (0 main, 1 + ch tuner) | u8 marker (0x80|ch coherent,
//   0xFE wideband scan, ch independent) | u8 channels | u8 flags (1 = the
//   requested window, else the whole band) | u32 view seq |
//   f64 centre Hz | f64 band lo Hz | f64 band hi Hz (first / last bin of the
//   whole spectrum) | f64 start Hz (point 0) | f64 step Hz | f32 gain dB |
//   f32 averaging alpha | u32 n | u8 level[n] (0..255 = 0..120 dB, max-pooled)
// No per-point frequencies (the old type 0 sent a float32 for every point:
// two thirds of it) and no min envelope (no page ever drew it).
static SpectrumSnapshot g_spectrum_snapshot;
static std::atomic<int64_t> g_spectrum_ms{0};
static std::atomic<double> g_spectrum_center_hz{0};

SpectrumSnapshot& MessageBuilders::spectrum_snapshot() { return g_spectrum_snapshot; }

void MessageBuilders::note_spectrum() {
    const SpectrumDisplay& d = g_spectrum_snapshot.disp[0];
    if (!g_spectrum_snapshot.independent && d.valid) g_spectrum_center_hz.store(d.center_hz);
    g_spectrum_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count());
}

int64_t MessageBuilders::spectrum_ms() { return g_spectrum_ms.load(); }
double MessageBuilders::spectrum_center_hz() { return g_spectrum_center_hz.load(); }

string MessageBuilders::build_spectrum_view(const SpectrumSnapshot& snap, int display, double lo_off_hz,
                                            double hi_off_hz, uint32_t bins, uint32_t seq,
                                            double* point_step_hz, SpectrumViewCut* cut) {
    if (display < 0 || display > MAX_CHANNELS) return string();
    const SpectrumDisplay& d = snap.disp[display];
    const size_t L = d.db.size();
    if (!d.valid || L < 2 || !(d.step_hz > 0)) return string();

    // bins whose centres lie in the window (at least 2), else the whole band
    size_t i0 = 0, i1 = L - 1;
    bool windowed = false;
    if (hi_off_hz > lo_off_hz) {
        const double a = std::ceil((d.center_hz + lo_off_hz - d.f0_hz) / d.step_hz - 1e-6);
        const double b = std::floor((d.center_hz + hi_off_hz - d.f0_hz) / d.step_hz + 1e-6);
        const double last = static_cast<double>(L - 1);
        const double ca = std::clamp(a, 0.0, last), cb = std::clamp(b, 0.0, last);
        if (cb - ca >= 1.0) {
            i0 = static_cast<size_t>(ca);
            i1 = static_cast<size_t>(cb);
            windowed = true;
        }
    }
    const size_t count = i1 - i0 + 1;
    // points: what the page asks for (its plot's width in device pixels),
    // never more than SPECTRUM_VIEW_MAX_POINTS - zoomed in, the same number
    // of points cover less spectrum (down to one FFT bin each)
    const size_t budget = SPECTRUM_VIEW_MAX_POINTS;
    const size_t want = std::clamp<size_t>(bins ? bins : SPECTRUM_LEGACY_POINTS, 16, budget);
    // the pool nearest to `want` points (0.67 - 1.5x of it: rounding up made
    // 819 bins in an 816-pixel plot 410 points - half the resolution), never
    // past the budget
    const size_t pool = std::max({size_t(1), (count + budget - 1) / budget, (count + want / 2) / want});
    const size_t n = (count + pool - 1) / pool;
    if (point_step_hz) *point_step_hz = d.step_hz * static_cast<double>(pool);
    if (cut) *cut = {i0, i1, pool, n};   // 🎨 the bearing spectrum's points (bin_doa.hpp)

    string out;
    out.resize(64 + n);
    char* p = out.data();
    auto put = [&p](const auto& v) { std::memcpy(p, &v, sizeof v); p += sizeof v; };
    put(uint32_t(7));
    put(static_cast<uint8_t>(display));
    put(display == 0 ? snap.marker : static_cast<uint8_t>(display - 1));
    put(snap.channels);
    put(static_cast<uint8_t>(windowed ? 1 : 0));
    put(seq);
    put(d.center_hz);
    put(d.f0_hz);
    put(d.f0_hz + static_cast<double>(L - 1) * d.step_hz);
    // a point stands for its pooled bins: at their middle
    put(d.f0_hz + (static_cast<double>(i0) + (static_cast<double>(pool) - 1.0) / 2.0) * d.step_hz);
    put(d.step_hz * static_cast<double>(pool));
    put(d.gain_db);
    put(snap.avg_alpha);
    put(static_cast<uint32_t>(n));
    // max of each pool (keeps narrow peaks), quantised as compress_magnitudes
    constexpr float SCALE = 255.0f / 120.0f;
    const float* src = d.db.data();
    for (size_t j = 0; j < n; j++) {
        const size_t a = i0 + j * pool, b = std::min(a + pool, i1 + 1);
        float m = src[a];
        for (size_t k = a + 1; k < b; k++) m = std::max(m, src[k]);
        const int q = static_cast<int>(m * SCALE + 0.5f);
        *p++ = static_cast<char>(static_cast<uint8_t>(std::clamp(q, 0, 255)));
    }
    return out;
}

string MessageBuilders::build_audio_message() {
    if (!fm_enabled.load() || !audio_mixer.is_processing_enabled()) {
        return string();
    }

    // every VFO heard, mixed (audio_mixer.hpp)
    auto opus_packet = audio_mixer.get_opus_packet(AUDIO_SAMPLES_PER_PACKET);
    if (opus_packet.empty()) {
        return string();
    }

    BinaryMessage msg;
    msg.add_value(uint32_t(1)); // Audio message type
    msg.add_value(static_cast<uint32_t>(AUDIO_SAMPLES_PER_PACKET));  // Original sample count
    msg.add_value(AUDIO_SAMPLE_RATE);  // Sample rate
    msg.add_value(uint32_t(opus_packet.size()));  // Opus packet size

    // Add Opus packet data
    msg.add_vector(opus_packet);

    return msg.to_string();
}

string MessageBuilders::build_multi_doa_message() {
    if (!doa_enabled.load()) {
        return string();
    }

    auto all_decimators = decimator_manager.getAllDecimators();
    if (all_decimators.empty()) {
        return string();
    }

    // Build decimator data first, then prepend count
    // This avoids count mismatch if some decimators are skipped during transitions
    struct DecimatorData {
        uint32_t id;
        float freq_offset_khz;
        uint32_t bandwidth_index;
        uint32_t num_angles;
        float array_radius;
        uint32_t blocks_processed;
        float resolution;
        vector<float> spectrum;
        // 2D MUSIC elevation data (for 3D arrays)
        bool is_3d;
        uint32_t num_elevation_angles;
        float elevation_resolution;
        int peak_elevation;
        vector<float> elevation_spectrum;
        // Educational mode: Bartlett / Capon / MEM from the same R (the trailer)
        bool has_edu = false;
        MUSICProcessor::EduSpectra edu;
    };
    vector<DecimatorData> valid_decimators;

    for (const auto& decimator_inst : all_decimators) {
        if (!decimator_inst || !decimator_inst->music_processor || decimator_inst->being_deleted.load()) continue;

        try {
            auto spectrum = decimator_inst->music_processor->getPseudospectrum();
            int num_angles = decimator_inst->music_processor->getNumAngles();
            float resolution = decimator_inst->music_processor->getAngularResolution();

            // Skip if spectrum size doesn't match expected (resolution transition in progress)
            if (spectrum.size() != num_angles || num_angles <= 0) {
                continue;
            }

            DecimatorData data;
            data.id = decimator_inst->id;
            data.freq_offset_khz = decimator_inst->frequency_offset_hz / 1000.0f;
            data.bandwidth_index = nearest_bandwidth_index(decimator_inst->bandwidth_hz.load(std::memory_order_relaxed));
            data.num_angles = num_angles;
            data.array_radius = decimator_inst->music_processor->getArrayRadius();
            data.blocks_processed = decimator_inst->music_processor->getBlocksProcessed();
            data.resolution = resolution;
            data.spectrum.resize(spectrum.size());
            for (int i = 0; i < spectrum.size(); i++) {
                data.spectrum[i] = static_cast<float>(spectrum(i));
            }

            // Get 2D MUSIC elevation data if 3D array
            data.is_3d = decimator_inst->music_processor->is3DArray();
            data.num_elevation_angles = 0;
            data.elevation_resolution = 1.0f;
            data.peak_elevation = 0;
            if (data.is_3d) {
                auto el_spectrum = decimator_inst->music_processor->getElevationPseudospectrum();
                data.num_elevation_angles = decimator_inst->music_processor->getNumElevationAngles();
                data.elevation_resolution = decimator_inst->music_processor->getElevationResolution();
                auto [az, el] = decimator_inst->music_processor->getPeakAzimuthElevation();
                data.peak_elevation = el;
                data.elevation_spectrum.resize(el_spectrum.size());
                for (size_t i = 0; i < static_cast<size_t>(el_spectrum.size()); i++) {
                    data.elevation_spectrum[i] = static_cast<float>(el_spectrum(i));
                }
            }

            // Educational mode (one atomic load when off; nothing else is read then)
            if (doa_educational.load(std::memory_order_relaxed)) {
                data.has_edu = decimator_inst->music_processor->getEducational(&data.edu) &&
                               data.edu.bartlett.size() == num_angles;
            }

            valid_decimators.push_back(std::move(data));
        } catch (const std::exception& e) {
            continue;
        }
    }

    if (valid_decimators.empty()) {
        return string();
    }

    // Now build the message with correct count
    BinaryMessage msg;
    msg.add_value(uint32_t(3)); // Multi-DoA message type
    msg.add_value(static_cast<uint32_t>(valid_decimators.size()));

    for (const auto& data : valid_decimators) {
        msg.add_value(data.id);
        msg.add_value(data.freq_offset_khz);
        msg.add_value(data.bandwidth_index);
        msg.add_value(data.num_angles);
        msg.add_value(data.array_radius);
        msg.add_value(data.blocks_processed);
        msg.add_value(data.resolution);
        msg.add_vector(data.spectrum);
        // Add 2D MUSIC elevation data
        msg.add_value(data.is_3d ? uint32_t(1) : uint32_t(0));
        if (data.is_3d) {
            msg.add_value(data.num_elevation_angles);
            msg.add_value(data.elevation_resolution);
            msg.add_value(static_cast<int32_t>(data.peak_elevation));
            msg.add_vector(data.elevation_spectrum);
        }
    }

    // Educational mode's trailer (NATIVE_APP_API.md 5.4, docs/dev/educational-doa.md):
    // after the last VFO block, only while the mode is on and only for VFOs that
    // have the extras - a reader that stops after decimator_count blocks (an
    // older page) never sees it. magic "EDU1" | count | per VFO: id, n, M,
    // topology, half-plane, flags (1 = 3D: max over elevation), signal
    // dimension, auto estimate (-1 manual), 2 reserved, offset deg, M
    // eigenvalues (largest first), Bartlett[n], Capon[n], MEM[n] (linear f32);
    // with flag 2: phase[M] (deg, each channel against element 0), coherence[M]
    // (0..1), expected phase[M] (deg, a plane wave from MUSIC's peak; NaN: none);
    // flag 4: the frame came from noise-source samples, flag 16: the Virtual
    // source's offsets applied (neither has a payload). Flags 8 / 32 / 64 have
    // their payloads in the "EDX1" block after every EDU1 entry (an older page
    // walks the entries knowing only flag 2's payload, and stops after them):
    // "EDX1" | count | per VFO: id, u32 bytes (skip what you don't know), then
    // in flag order - 8: R[M*M] row-major as f32 re, im (MUSIC's covariance);
    // 32: u8 count, u8 x3 0, per estimate u8 method, source, flags, 0, f32 az,
    // quality; 64: u8 L, u8 x3 0, f32 MUSIC from the smoothed R [n]
    // bytes of a VFO's entry in the EDX1 block (0: none)
    auto edu_ext_bytes = [](const MUSICProcessor::EduSpectra& e) -> uint32_t {
        const size_t Me = e.eig.size();
        uint32_t b = 0;
        if (Me > 0 && e.R.size() == Me * Me) b += static_cast<uint32_t>(8 * Me * Me);
        if (!e.est.empty()) b += 4 + 12 * static_cast<uint32_t>(std::min<size_t>(e.est.size(), 32));
        if (e.smooth_L > 0 && e.music_s.size() == e.bartlett.size()) b += 4 + 4 * static_cast<uint32_t>(e.music_s.size());
        return b;
    };
    uint32_t n_edu = 0;
    for (const auto& data : valid_decimators) n_edu += data.has_edu ? 1u : 0u;
    if (n_edu) {
        msg.add_value(uint32_t(0x31554445));   // "EDU1"
        msg.add_value(n_edu);
        for (const auto& data : valid_decimators) {
            if (!data.has_edu) continue;
            const auto& e = data.edu;
            msg.add_value(data.id);
            msg.add_value(data.num_angles);
            msg.add_value(static_cast<uint8_t>(e.eig.size()));
            msg.add_value(static_cast<uint8_t>(e.topology == ArrayTopology::ULA ? 1 : e.topology == ArrayTopology::CUSTOM ? 2 : 0));
            msg.add_value(static_cast<uint8_t>(e.half == ULAOutputMode::FORWARD ? 1 : e.half == ULAOutputMode::BACKWARD ? 2 : 0));
            const size_t Me = e.eig.size();
            const bool ph = Me > 0 && e.phase_deg.size() == Me && e.coherence.size() == Me && e.expected_deg.size() == Me;
            const bool cov = Me > 0 && e.R.size() == Me * Me;
            const bool est = !e.est.empty(), sm = e.smooth_L > 0 && e.music_s.size() == e.bartlett.size();
            msg.add_value(static_cast<uint8_t>((e.is3d ? 1 : 0) | (ph ? 2 : 0) | (e.noise ? 4 : 0) | (cov ? 8 : 0) |
                                               (e.offsets ? 16 : 0) | (est ? 32 : 0) | (sm ? 64 : 0)));
            msg.add_value(static_cast<int8_t>(std::clamp(e.signal_dim, -1, 127)));
            msg.add_value(static_cast<int8_t>(std::clamp(e.est_sources, -1, 127)));
            msg.add_value(uint16_t(0));
            msg.add_value(e.offset_deg);
            for (float l : e.eig) msg.add_value(l);
            for (const Eigen::VectorXd* v : {&e.bartlett, &e.capon, &e.mem})
                for (Eigen::Index i = 0; i < v->size(); i++) msg.add_value(static_cast<float>((*v)(i)));
            if (ph)
                for (const std::vector<float>* v : {&e.phase_deg, &e.coherence, &e.expected_deg})
                    for (float x : *v) msg.add_value(x);
        }
        // The extension block (flags 8 / 32 / 64)
        uint32_t n_ext = 0;
        for (const auto& data : valid_decimators) n_ext += data.has_edu && edu_ext_bytes(data.edu) ? 1u : 0u;
        if (n_ext) {
            msg.add_value(uint32_t(0x31584445));   // "EDX1"
            msg.add_value(n_ext);
        }
        for (const auto& data : valid_decimators) {
            if (!data.has_edu) continue;
            const uint32_t bytes = edu_ext_bytes(data.edu);
            if (!bytes) continue;
            const auto& e = data.edu;
            const size_t Me = e.eig.size();
            const bool cov = Me > 0 && e.R.size() == Me * Me;
            const bool est = !e.est.empty(), sm = e.smooth_L > 0 && e.music_s.size() == e.bartlett.size();
            msg.add_value(data.id);
            msg.add_value(bytes);
            if (cov)
                for (const std::complex<float>& z : e.R) { msg.add_value(z.real()); msg.add_value(z.imag()); }
            if (est) {
                const size_t k = std::min<size_t>(e.est.size(), 32);
                msg.add_value(static_cast<uint8_t>(k));
                for (int z = 0; z < 3; z++) msg.add_value(uint8_t(0));
                for (size_t j = 0; j < k; j++) {
                    const auto& x = e.est[j];
                    msg.add_value(x.method); msg.add_value(x.source); msg.add_value(x.flags); msg.add_value(uint8_t(0));
                    msg.add_value(x.az); msg.add_value(x.quality);
                }
            }
            if (sm) {
                msg.add_value(static_cast<uint8_t>(e.smooth_L));
                for (int z = 0; z < 3; z++) msg.add_value(uint8_t(0));
                for (Eigen::Index i = 0; i < e.music_s.size(); i++) msg.add_value(static_cast<float>(e.music_s(i)));
            }
        }
    }

    return msg.to_string();
}

string MessageBuilders::build_system_status_message() {
    extern ScannerManager scanner_manager;

    uint32_t phase_state = scanner_manager.getPhaseState();

    stringstream json;
    json << "{\"system_status\":{";
    json << "\"wideband\":" << (wideband_mode_enabled.load() ? "true" : "false");
    json << ",\"independent\":" << (independent_mode_enabled.load() ? "true" : "false");
    json << ",\"sweep\":" << (sweep_mode_enabled.load() ? "true" : "false");
    json << ",\"phase_state\":" << phase_state;
    json << ",\"noise_source\":" << (scanner_manager.isNoiseSourceActive() ? "true" : "false");
    json << ",\"active_elements\":" << active_num_elements.load();
    // generic RTL-SDRs, no KrakenSDR: no coherent mode (operating_mode has it too)
    json << ",\"generic_rtlsdr\":" << (server_generic_rtlsdr.load(std::memory_order_relaxed) ? "true" : "false");
    json << ",\"platform\":\"" << platform::os_name() << "\"";   // the UI's per-OS instructions
    // Educational mode (EDU_DOA:): its state; the key itself tells the page this receiver has it
    json << ",\"edu_doa\":" << (doa_educational.load(std::memory_order_relaxed) ? "true" : "false");
    // The suite's version (utils/version_info.hpp; the sidebar's footer line) and
    // heimdall's, from its control-port status (app_version.hpp; absent until heard)
    json << ",\"version\":" << appver::json();
    if (const std::string hv = heimdall_version_json(); !hv.empty()) json << ",\"heimdall_version\":" << hv;
    // heimdall's antenna bias tees, from its control-port status (antenna_bias.hpp;
    // state "none" / "old" when it isn't there or doesn't have them)
    json << ",\"antenna_bias\":" << antbias::state_json();
    // the web UI's certificate: names, expiry, CA, scope, notices (cert_status.hpp:
    // cached text, rebuilt by its 60 s check and by CERT_SCOPE:)
    if (const std::string cert = certstatus::json(); !cert.empty()) json << ",\"cert\":" << cert;
#ifdef _WIN32
    // running from the source folder (kraken_doa_v2/Makefile in the cwd) or
    // from a package (windows/package.sh: no sources, Makefile or MSYS2) -
    // the UI's build steps differ. Once: the cwd doesn't change
    static const bool source_tree = [] {
        std::error_code ec;
        return std::filesystem::is_regular_file("Makefile", ec);
    }();
    json << ",\"source_tree\":" << (source_tree ? "true" : "false");
#endif

    // KerberosSDR support mode (heimdall --kerberos): calibration is manual,
    // so the UI must warn when the server is uncalibrated or the calibration
    // went stale after a settings change. State derived from the masked phase
    // state + the header flag bits (see data_receiver.cpp).
    // heimdall's manual calibration mode (header bit 14) gets the same
    // cal_state, under its own flag (no KerberosSDR wording on the page)
    json << ",\"kerberos\":" << (server_kerberos_mode.load(std::memory_order_relaxed) ? "true" : "false");
    json << ",\"manual_cal\":" << (server_manual_cal.load(std::memory_order_relaxed) ? "true" : "false");
    if (server_manual_calibration()) {
        const char* cal_state;
        if (phase_state == 4) {  // CONVERGED
            cal_state = server_cal_stale.load(std::memory_order_relaxed) ? "stale" : "calibrated";
        } else if (scanner_manager.isNoiseSourceActive()) {
            cal_state = "calibrating";
        } else {
            cal_state = "uncalibrated";
        }
        json << ",\"cal_state\":\"" << cal_state << "\"";
    }

    // Per-decimator squelch states (+ MUSIC's auto source estimate, + 📏 the
    // received level and the SNR on the spectrum - vfo_level.hpp: the page's
    // hover readout on each VFO)
    json << ",\"decimator_squelch\":[";
    auto info_list = decimator_manager.getDecimatorInfoList();
    bool first = true;
    for (const auto& info : info_list) {
        if (!first) json << ",";
        first = false;
        int est_sources = -1;    // -1 = auto mode off / no estimate
        auto decimator = decimator_manager.getDecimator(info.id);
        if (decimator && decimator->music_processor) est_sources = decimator->music_processor->getEstimatedNumSources();
        // power_dbfs: DOA_value.html field 4 for the app's V2 connection
        // (vfo_power_dbfs; added 2026-11, older clients ignore it)
        char power[16] = "-100.0";
        if (decimator)
            std::snprintf(power, sizeof(power), "%.1f",
                          vfo_power_dbfs(decimator->tuner_channel.load(std::memory_order_relaxed),
                                         info.frequency_offset_hz, info.bandwidth_hz));
        json << "{\"id\":" << info.id
             << ",\"open\":" << (info.squelch_open ? "true" : "false")
             << ",\"est_sources\":" << est_sources
             << ",\"power_dbfs\":" << power;
        // snr_db: the VFO's band as the spectrum shows it - its peak over the
        // floor (the hover readout's SNR; there with or without a level)
        if (float snr; vlvl::snr_db(info.id, &snr)) {
            char b[24];
            std::snprintf(b, sizeof(b), ",\"snr_db\":%.1f", snr);
            json << b;
        }
        vlvl::Level lv;
        if (vlvl::level(info.id, &lv)) vlvl::write_json(json, lv);
        json << "}";
    }
    json << "]";

    // KrakenSDR Wideband board: heimdall's "downconverter" object (fw, LO,
    // telemetry with alarm states) as received, plus its age (wb_board.cpp)
    if (const std::string wb = wb_board_json(); !wb.empty()) json << ",\"wb_telemetry\":" << wb;

    // Include hardware stats (CPU temp, CPU usage, RAM)
    auto hw = get_hardware_stats();
    json << ",\"hw\":{";
    json << "\"cpu_temp\":" << fixed << setprecision(1) << hw.cpu_temp_c;
    json << ",\"cpu_pct\":" << fixed << setprecision(1) << hw.cpu_usage_pct;
    json << ",\"ram_used\":" << fixed << setprecision(0) << hw.ram_used_mb;
    json << ",\"ram_total\":" << fixed << setprecision(0) << hw.ram_total_mb;
    if (!hw.model.empty()) json << ",\"model\":\"" << hw.model << "\"";   // e.g. "Raspberry Pi 5 Model B Rev 1.1"
    // storage, alarm levels and the log settings; also writes the host log (wb_board.hpp)
    host_log_tick(hw.cpu_temp_c, hw.cpu_usage_pct, hw.ram_used_mb, hw.ram_total_mb);
    json << host_log_json_fields();
    json << "}";

    // load saving (load_guard.hpp): on, its level and why
    json << ",\"load\":" << loadguard::state_json();

    // Include GPS status (from gpsd). Field names lat/lon/heading/speed/timestamp
    // are part of the API contract for downstream consumers.
    GpsFix gps = gps_client.get();
    json << ",\"gps\":{";
    json << "\"connected\":" << (gps.connected ? "true" : "false");
    json << ",\"device\":" << (gps.device_present ? "true" : "false");
    json << ",\"fix\":\"" << gps.fix_str() << "\"";
    json << ",\"mode\":" << gps.mode;
    json << ",\"lat\":" << fixed << setprecision(7) << gps.lat;
    json << ",\"lon\":" << setprecision(7) << gps.lon;
    json << ",\"alt\":" << setprecision(1) << gps.alt;
    json << ",\"speed\":" << setprecision(2) << gps.speed;
    json << ",\"heading\":" << setprecision(1) << gps.heading();
    json << ",\"heading_source\":\"" << gps.heading_source() << "\"";
    json << ",\"has_compass\":" << (gps.has_compass ? "true" : "false");
    json << ",\"compass_heading\":" << setprecision(1) << gps.compass_heading;
    json << ",\"track\":" << setprecision(1) << gps.track;
    json << ",\"track_valid\":" << (gps.track_valid ? "true" : "false");
    json << ",\"sats_used\":" << gps.sats_used;
    json << ",\"sats_visible\":" << gps.sats_visible;
    json << ",\"timestamp\":" << gps.timestamp_ms;
    json << "}";

    // Station identity + effective location (callsign and the lat/lon/heading
    // actually reported downstream, resolved from the selected location source:
    // mobile (0's), static (manual), or gps (live fix)).
    StationLocation sl = station_info.resolve();
    json << ",\"station\":{";
    json << "\"id\":\"" << json_escape(sl.id) << "\"";
    json << ",\"source\":\"" << sl.source_str() << "\"";
    json << ",\"lat\":" << fixed << setprecision(7) << sl.lat;
    json << ",\"lon\":" << setprecision(7) << sl.lon;
    json << ",\"heading\":" << setprecision(1) << sl.heading;
    json << ",\"heading_source\":\"" << sl.heading_source_str() << "\"";
    json << ",\"heading_valid\":" << (sl.heading_valid ? "true" : "false");
    json << ",\"speed\":" << setprecision(2) << sl.speed;
    json << ",\"timestamp\":" << sl.timestamp_ms;
    json << "}";

    // Local DoA recording status (running / path / file size / entries).
    std::string rec_json;
    doa_logger.appendStatusJson(rec_json);   // -> "recording":{...}
    json << "," << rec_json;

    // Web mapper output status (mode / connection state / record count).
    std::string wm_json;
    web_mapper.appendStatusJson(wm_json);    // -> "web_mapper":{...}
    json << "," << wm_json;

    // Include beamforming status (reported for the first VFO heard - the
    // audible/primary one, else the first VFO; mode/MVDR are shared across all
    // decimators).
    int bf_fm_dec_id = decimator_manager.primaryAudioVfo();
    if (bf_fm_dec_id < 0) {
        const auto all = decimator_manager.getAllDecimators();
        if (!all.empty() && all.front()) bf_fm_dec_id = all.front()->id;
    }
    auto bf_fm_inst = decimator_manager.getDecimator(bf_fm_dec_id);
    json << "},\"beamforming_status\":{";
    json << "\"enabled\":" << (beamforming_enabled.load() ? "true" : "false");
    if (beamforming_enabled.load() && bf_fm_inst && bf_fm_inst->beamformer) {
        auto stats = bf_fm_inst->beamformer->getStats();
        json << ",\"steering_angle\":" << stats.current_steering_angle;
        json << ",\"snr_boost_db\":" << stats.estimated_snr_improvement_db;

        // Mode string
        const char* mode_str = "DAS";
        if (stats.current_mode == BeamformingMode::MVDR) mode_str = "MVDR";
        else if (stats.current_mode == BeamformingMode::SELECTION_DIVERSITY) mode_str = "DIVERSITY";
        else if (stats.current_mode == BeamformingMode::FREQ_DOMAIN_DAS) mode_str = "FREQ_DAS";
        json << ",\"mode\":\"" << mode_str << "\"";

        json << ",\"mvdr_condition\":" << stats.mvdr_condition_number;

        // Selection diversity stats
        json << ",\"selected_channel\":" << stats.selected_channel;
        json << ",\"selected_channel_snr\":" << stats.selected_channel_snr;
        json << ",\"channel_snrs\":[";
        for (int i = 0; i < DOA_NUM_ELEMENTS; i++) {
            if (i > 0) json << ",";
            json << stats.channel_snrs[i];
        }
        json << "]";

        // Get confidence from the FM decimator's MUSIC processor
        float confidence = 0.0f;
        if (bf_fm_inst && bf_fm_inst->music_processor) {
            confidence = bf_fm_inst->music_processor->getPeakAngleWithConfidence().second;
        }
        json << ",\"confidence\":" << confidence;
    }
    json << "}}";

    return json.str();
}

bool MessageBuilders::beamformed_spectrum(int decimator_id, BeamformedSpectrum& out) {
    // Only send if beamforming is enabled
    if (!beamforming_enabled.load()) {
        return false;
    }

    auto inst = decimator_manager.getDecimator(decimator_id);
    if (!inst || !inst->beamformer) {
        return false;
    }
    BeamformedFFTData& bf = inst->beamformed_fft;

    if (!bf.valid.load(std::memory_order_acquire)) {
        return false;
    }

    // Copy this decimator's averaged FFT under its own lock, then release.
    {
        lock_guard<mutex> lock(bf.mutex);
        if (bf.averaged.empty()) {
            return false;
        }
        out.db = bf.averaged;
    }

    out.id = static_cast<uint32_t>(decimator_id);
    out.center_mhz = bf.center_freq_hz.load(std::memory_order_relaxed) / 1e6f;
    out.bandwidth_mhz = bf.bandwidth_hz.load(std::memory_order_relaxed) / 1e6f;

    // Get this decimator's beamformer stats for SNR boost display
    auto stats = inst->beamformer->getStats();
    out.steering_deg = stats.current_steering_angle;
    out.snr_boost_db = stats.estimated_snr_improvement_db;

    // Normalize beamformed FFT to noise floor = 0dB
    // Note: can't use FFTProcessor::calculate_noise_floor() here because it
    // checks against current_fft_size which is the main FFT size, not the beamformed slice size.
    {
        static thread_local vector<float> bf_sorted;
        bf_sorted = out.db;
        size_t p10 = bf_sorted.size() / 10;
        std::nth_element(bf_sorted.begin(), bf_sorted.begin() + p10, bf_sorted.end());
        float noise_floor = bf_sorted[p10];
        for (float& mag : out.db) {
            mag -= noise_floor;
        }
    }
    return true;
}

string MessageBuilders::build_beamformed_fft_message(const BeamformedSpectrum& bf, double point_step_hz) {
    const size_t input_size = bf.db.size();
    if (input_size == 0 || !(bf.bandwidth_mhz > 0)) return string();

    // The main spectrum's point spacing: the page's (its zoom), else the
    // old-format frames' (SPECTRUM_LEGACY_POINTS over a tuner's band)
    if (!(point_step_hz > 0))
        point_step_hz = static_cast<double>(SAMPLE_RATE) * legacy_fft_decimation() /
                        std::max(1, current_fft_size.load());
    // Max-pool bins of the overlay (preserves peaks) to that spacing - a power
    // of two that divides the bins (a VFO narrower than its rate keeps fewer
    // than 1024 - a multiple of 8), so the points stay evenly spaced over the
    // band (the page places point i at centre - bw / 2 + i * bw / n), at
    // least 16 points
    const double bin_hz = static_cast<double>(bf.bandwidth_mhz) * 1e6 / static_cast<double>(input_size);
    size_t pool = 1;
    while (pool * 2 * bin_hz <= point_step_hz && input_size / (pool * 2) >= 16 && input_size % (pool * 2) == 0)
        pool *= 2;
    const size_t output_size = (input_size + pool - 1) / pool;

    BinaryMessage msg;
    msg.add_value(uint32_t(4)); // Beamformed FFT message type
    msg.add_value(bf.id);       // which decimator this overlay is for
    msg.add_value(bf.center_mhz);
    msg.add_value(bf.bandwidth_mhz);
    msg.add_value(static_cast<uint32_t>(output_size));
    msg.add_value(bf.steering_deg);
    msg.add_value(bf.snr_boost_db);

    // Compress magnitudes to uint8 for bandwidth savings
    // Map 0dB to 120dB range to 0-255
    vector<uint8_t> compressed;
    compressed.reserve(output_size);
    constexpr float SCALE = 255.0f / 120.0f;
    for (size_t i = 0; i < output_size; i++) {
        const size_t a = i * pool, b = min(a + pool, input_size);
        float m = bf.db[a];
        for (size_t j = a + 1; j < b; j++) m = max(m, bf.db[j]);
        const int q = static_cast<int>(m * SCALE + 0.5f);
        compressed.push_back(static_cast<uint8_t>(std::clamp(q, 0, 255)));
    }

    // Add compressed FFT data
    msg.add_vector(compressed);

    return msg.to_string();
}

string MessageBuilders::build_video_message(int vfo_id, int width, int height, int format, int encoding,
                                            const string& label, const uint8_t* pixels, size_t pixel_len) {
    if (width <= 0 || height <= 0 || width > 65535 || height > 65535) return string();
    const uint8_t fmt = format == 1 ? 1 : 0;
    const uint8_t enc = encoding == 0 ? 0 : 2;   // 0 raw pixels, 2 JPEG (opaque)
    if (enc == 0) {   // raw pixels: the length must match the geometry
        const size_t bpp = fmt == 1 ? 3 : 1;
        if (pixel_len != static_cast<size_t>(width) * static_cast<size_t>(height) * bpp) return string();
    } else if (pixel_len == 0) {   // JPEG blob: an opaque, non-empty bitstream
        return string();
    }
    const size_t label_len = std::min<size_t>(label.size(), 65535);

    BinaryMessage msg;
    msg.add_value(uint32_t(8));   // Video message type
    msg.add_value(static_cast<uint32_t>(vfo_id));
    msg.add_value(static_cast<uint16_t>(width));
    msg.add_value(static_cast<uint16_t>(height));
    msg.add_value(fmt);
    msg.add_value(enc);           // 0 raw pixels, 2 JPEG bitstream
    msg.add_value(static_cast<uint16_t>(label_len));
    if (label_len) msg.add_array(label.data(), label_len);
    if (pixel_len) msg.add_array(pixels, pixel_len);
    return msg.to_string();
}

string MessageBuilders::build_decimator_info_message() {
    auto info_list = decimator_manager.getDecimatorInfoList();

    // In wideband mode, convert offsets to be relative to wideband center for UI
    bool wideband = wideband_mode_enabled.load();
    float wideband_center_hz = 100e6f;  // Default

    if (wideband) {
        int nc = num_channels.load();
        if (nc > 0) {
            float min_tuner_freq = ChannelManager::get_frequency(0);
            float max_tuner_freq = ChannelManager::get_frequency(nc - 1);
            wideband_center_hz = (min_tuner_freq + max_tuner_freq) / 2.0f;
        }
    }

    stringstream json;
    json << "{\"decimator_info\":[";
    bool first = true;

    for (auto& info : info_list) {
        // Convert offset to wideband-center-relative for UI
        float ui_offset_hz = info.frequency_offset_hz;

        if (wideband) {
            // Get this decimator's tuner channel
            auto decimator_inst = decimator_manager.getDecimator(info.id);
            if (decimator_inst) {
                int tuner_ch = decimator_inst->tuner_channel;
                float tuner_freq_hz = ChannelManager::get_frequency(tuner_ch);

                // Convert: tuner_relative → absolute → wideband_center_relative
                float absolute_freq = tuner_freq_hz + info.frequency_offset_hz;
                ui_offset_hz = absolute_freq - wideband_center_hz;
            }
        }

        if (!first) json << ",";
        first = false;

        // The VFO's tuner (wideband / independent mode); in independent mode
        // freq_offset_hz is relative to that tuner's frequency
        int vfo_tuner = 0;
        if (auto di = decimator_manager.getDecimator(info.id)) vfo_tuner = di->tuner_channel.load();
        json << "{\"id\":" << info.id
             << ",\"freq_offset_hz\":" << ui_offset_hz  // Send UI-friendly offset
             << ",\"tuner\":" << vfo_tuner
             // the bandwidth in Hz (any width); the nearest of the old sizes
             // for pages from before; the decimation it runs at
             << ",\"bandwidth_hz\":" << info.bandwidth_hz
             << ",\"bandwidth_index\":" << info.bandwidth_index
             << ",\"bandwidth_mhz\":" << info.bandwidth_mhz
             << ",\"decimation\":" << info.decimation
             << ",\"enabled\":" << (info.enabled ? "true" : "false")
             << ",\"audio\":" << (info.audio_out ? "true" : "false")
             // the old single "Audio Src" (pages from before the speaker toggles)
             << ",\"is_fm_source\":" << (info.audio_out ? "true" : "false")
             << ",\"demod_mode\":\"" << DecimatorManager::demodModeToString(info.demod_mode) << "\""
             << ",\"squelch_enabled\":" << (info.squelch_enabled ? "true" : "false")
             << ",\"squelch_level\":" << info.squelch_level
             << ",\"squelch_open\":" << (info.squelch_open ? "true" : "false")
             << ",\"squelch_method\":\"" << (info.squelch_method == static_cast<int>(SquelchMethod::DIGITAL) ? "DIGITAL" : "FFT") << "\""
             << ",\"transcribe\":" << (info.transcribe ? "true" : "false")
             << ",\"digital_mode\":\"" << json_escape(dig::mode_string(static_cast<dig::Mode>(info.digital_mode), info.digital_plugin)) << "\""
             << ",\"digital_opts\":{\"verbose\":" << (info.digital_opts.verbose ? "true" : "false")
             // the logging mode 0 Off / 1 Log / 2 Log All (a page that finds it
             // shows the Logging select; an older receiver has none)
             << ",\"log\":" << info.digital_opts.log
             // Positions every (s) of the decoder log (a page that finds it shows the field
             // in the decoder's row; an older receiver has the global one)
             << ",\"pos_s\":" << info.digital_opts.pos_s
             << ",\"map\":" << (info.digital_opts.map ? "true" : "false") << ",\"plugin\":{";
        bool fo = true;
        for (const auto& kv : info.digital_opts.plugin) {
            json << (fo ? "" : ",") << "\"" << json_escape(kv.first) << "\":\"" << json_escape(kv.second) << "\"";
            fo = false;
        }
        json << "}}"
             // trunk following: a voice VFO of the manager / a control VFO (trunk_follow.hpp)
             << trunk::vfo_info_json(info.id)
             << "}";
    }
    json << "]}";

    return json.str();
}

// Digital decoder status of every VFO with a decoder on (or one VFO's full
// history). Each push carries only the events logged since the previous push
// for that VFO; a page that opens the panel asks for the history
// (DIGITAL_HISTORY:id), and pages de-duplicate events by sequence number.
string MessageBuilders::build_digital_message(int only_id, bool history) {
    static std::mutex mu;
    // VFO id -> (decoder, last event seq pushed); the decoder pointer resets
    // the count when a VFO id is reused by a new decoder
    static std::map<int, std::pair<const void*, uint64_t>> sent;
    static std::map<int, int64_t> tables_sent_ms;   // the plugins' tables: at most 1 Hz
    std::lock_guard<std::mutex> lk(mu);
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    stringstream json;
    json << "{\"digital\":[";
    bool first = true;
    for (const auto& inst : decimator_manager.getAllDecimators()) {
        if (!inst) continue;
        if (only_id >= 0 && inst->id != only_id) continue;
        auto dd = inst->getDigital();
        if (!dd) continue;
        if (only_id < 0 && dd->mode() == dig::Mode::OFF) continue;
        auto& st = sent[inst->id];
        if (st.first != dd.get()) st = {dd.get(), 0};
        uint64_t after = history ? 0 : st.second;
        if (!first) json << ",";
        first = false;
        json << "{\"id\":" << inst->id << ",\"history\":" << (history ? "true" : "false") << ","
             << [&] {
                    // the plugins' tables, at most 1 Hz (incidents: build_incidents_message)
                    int64_t& ts = tables_sent_ms[inst->id];
                    const bool tables = history || now - ts >= 1000;
                    if (tables) ts = now;
                    return dd->status_json(after, history ? 400 : 100, tables);
                }().substr(1);
        if (!history) st.second = dd->last_event_seq();
    }
    json << "],\"geo\":" << incidents::status_json() << "}";
    if (first) return "";
    return json.str();
}

// The incident map's table + lookup status for the page's decoder tabs
// ({"incidents":...}, incidents.cpp): on GET / clear, and from the 1 Hz map
// timer when something changed (or every 15 s, for the "Seen" ages)
string MessageBuilders::build_incidents_message(bool force) {
    static std::mutex mu;
    static uint64_t sent_seq = ~0ull;
    static std::string sent_geo;
    static int64_t sent_ms = 0;
    std::lock_guard<std::mutex> lk(mu);
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    const uint64_t seq = incidents::seq();
    const std::string geo = incidents::status_json();
    if (!force && seq == sent_seq && geo == sent_geo && now - sent_ms < 15000) return "";
    sent_seq = seq;
    sent_geo = geo;
    sent_ms = now;
    return incidents::message_json();
}

namespace {
std::atomic<bool> map_full_requested{true};
}

void MessageBuilders::request_map_full() { map_full_requested.store(true); }

string MessageBuilders::build_map_message() {
    // VFO id -> (decoder, last map seq pushed); a new decoder starts over
    static std::map<int, std::pair<const void*, uint64_t>> sent;
    const bool full = map_full_requested.exchange(false);
    StationLocation sl = station_info.resolve();
    const bool have_station = !(sl.lat == 0.0 && sl.lon == 0.0) && is_finite_value(sl.lat) && is_finite_value(sl.lon);
    dig::set_station_location(have_station, sl.lat, sl.lon);
    std::string pts, keys;
    std::map<int, std::pair<const void*, uint64_t>> now;
    // incidents (incidents.cpp) of every plugin a decoder with Plot on map
    // runs - also those received by a VFO that has gone since
    static std::set<std::string> inc_plugins_sent;
    static uint64_t inc_sent = 0;
    std::set<std::string> inc_plugins;
    for (const auto& inst : decimator_manager.getAllDecimators()) {
        if (!inst) continue;
        auto dd = inst->getDigital();
        if (!dd || dd->mode() == dig::Mode::OFF || !dd->options().map) continue;
        auto it = sent.find(inst->id);
        uint64_t after = (!full && it != sent.end() && it->second.first == dd.get()) ? it->second.second : 0;
        now[inst->id] = {dd.get(), dd->report().map_json(inst->id, after, pts, keys)};
        const std::string ap = dd->active_plugin();
        if (!ap.empty()) inc_plugins.insert(ap);
    }
    sent = std::move(now);
    // a plugin newly shown: all its incidents (the seq alone would skip them)
    const bool inc_full = full || inc_plugins != inc_plugins_sent;
    inc_sent = incidents::map_json(inc_plugins, inc_full ? 0 : inc_sent, pts, keys);
    inc_plugins_sent = std::move(inc_plugins);
    stringstream json;
    json << "{\"map\":{\"full\":" << (full ? "true" : "false") << ",\"station\":";
    if (have_station) {
        char b[64];
        snprintf(b, sizeof b, "[%.6f,%.6f]", sl.lat, sl.lon);
        json << b;
    } else {
        json << "null";
    }
    json << ",\"pts\":[" << pts << "],\"keys\":[" << keys << "]}}";
    return json.str();
}
