#pragma once

#include "config.hpp"  // Need this for NUM_DEVICES, BUFFER_SIZE, etc.
#include "atomic_complex.hpp"
#include <array>
#include <cstdint>
#include <vector>
#include <complex>
#include <map>
#include <mutex>
#include <atomic>
#include <chrono>
#include <string>
#include <optional>
#include <memory>
#include <utility>

// Type aliases
using SampleBuffer = std::vector<uint8_t>;
using Complex = std::complex<float>;
using ComplexBuffer = std::vector<Complex>;

// Enums
enum class LagCompensatorState {
    MEASURING = 0,   // entry/reset state; hands straight to the servo
    SERVOING  = 1,   // closed-loop proportional sample-clock servo
    CONVERGED = 2
};

enum class PhaseCompensatorState {
    WAITING_FOR_LAG_COMPLETION = 0, MEASURING_INITIAL_PHASE = 1,
    APPLYING_COMPENSATION = 2, VERIFYING_CONVERGENCE = 3, CONVERGED = 4,
    WAITING_FOR_STABILITY = 5,    // Cooldown period after frequency change
    MEASURING_PER_BIN = 6         // Optional: accumulate cross-spectra to build per-bin equalizer FIRs
};

// POD Structs
struct ParabolicPeak {
    float refined_index, refined_magnitude, refined_phase_deg;
    Complex refined_phase_complex;
};

struct DeviceMapping {
    std::string serial;
    int physical_device_id;
    int channel_index;
    bool found;
    
    DeviceMapping(const std::string& s, int ch) : serial(s), physical_device_id(-1), channel_index(ch), found(false) {}
};

struct FFTProcessingControl {
    std::atomic<bool> fft_enabled{true}, auto_disabled{false}, user_override{false};
    std::mutex control_mutex;
};

struct ChannelCompensation {
    LagCompensatorState state = LagCompensatorState::MEASURING;
    float convergence_threshold = 0.15f;  // locked-channel drift warning fires at 2x this |lag|
    // Closed-loop proportional servo (SERVOING state) - the whole lag
    // acquisition mechanism. The correction register stays live
    // (rtlsdr_set_sample_freq_correction_f, RTL2832 regs 0x3e/0x3f): it
    // moves ONLY the sample clock - the tuner LO is untouched, so the
    // correlation peak stays usable at full authority and the servo can
    // measure WHILE correcting. Counts are proportional to the median of
    // the last 5 lag readings (exponential glide), saturating at
    // servo_max_counts far out and tapering into the delicate endgame
    // (freeze near zero, write-kick learning, software frac_delay trim).
    //
    // Gain is delay-aware: the loop actuates immediately but measures
    // hundreds of ms late (pipeline transit + median window + update
    // period), and a delayed proportional loop rings unless
    // gain x total_delay stays well under 1. The control update period is
    // measured each update and the effective gain capped at ~0.15/period
    // (total delay scales with the update period on a loaded machine).
    float servo_gain = 0.5f;        // 1/s ceiling - lag decays as e^{-gain*t}
    float servo_readings[5] = {0};  // circular buffer for the control median
    int servo_reading_count = 0;    // readings seen since servo engage
    int servo_counts = 0;           // register counts currently applied
    // Mid-flight authority ceiling: 6000 counts ~ 357 ppm ~ 858 samples/s.
    // The register field allows +/-8191 counts (+/-488 ppm, fork-clamped);
    // the peak attenuates as ~2*Si(pi*D/2)/(pi*D) with D = ppm*NUM_SAMPLES
    // drift across the window: 69% at 100 ppm, ~17% at 357 ppm, ~12% at the
    // register ceiling - detection at noise-source SNR is NOT the binding
    // constraint (validated on hardware near the ceiling); 6000 keeps
    // amplitude margin for weaker noise coupling (e.g. wideband variant).
    int servo_max_counts = 6000;
    int servo_update_count = 0;     // control updates (for log throttling)
    // Coarse flight (|med| >= 2) runs a ROLLING median: a control update on
    // every reading, ~5x faster than the endgame's every-5th-reading cadence,
    // which raises the delay-safe adaptive gain cap by the same factor (the
    // dominant convergence cost is the exponential taper, tau = 1/gain).
    // Register writes are hysteresis-gated (>= 12.5% count change) so the
    // rolling updates don't multiply USB traffic. The endgame below 2
    // samples keeps the original non-overlapping 5-reading cadence and
    // freeze/kick logic untouched.
    int servo_last_act_reading = 0; // reading index of the last control update
    std::chrono::steady_clock::time_point servo_last_update;  // for the adaptive gain
    float servo_convergence_threshold = 0.02f;  // |med lag| target to lock
    // Each register write kicks the lag by a systematically negative amount
    // (channel-dependent, ~-0.05..-0.15). The servo predicts the post-write
    // landing and learns the kick from every freeze transition.
    float kick_estimate = -0.07f;
    float med_at_freeze = 0.0f;
    bool kick_pending = false;
    int updates_since_write = 0;
    // Software fractional-delay command (samples), applied by the sample
    // pipeline as a 16-tap windowed-sinc FIR. Deterministic sub-sample
    // alignment: hardware register writes kick the lag by a random
    // +/-0.2-0.3 samples, so the final correction must not touch hardware.
    std::atomic<float> frac_delay{0.0f};
    int zero_lag_count = 0;
    std::atomic<bool> initial_calibration_complete{false};
    std::atomic<bool> lag_compensation_locked{false};  // Lock after initial convergence
    // Throttle for the locked-channel drift warning (per channel: touched only
    // by this channel's lag thread, under compensation_mutex)
    std::chrono::steady_clock::time_point last_drift_warning;
    // No-peak detector (config.h LAG_NO_PEAK_*): active acquisition time and
    // the last readings' correlation peak / mean magnitude and lag, reset when
    // the servo engages. Touched by this channel's lag thread under
    // compensation_mutex; lag_no_peak is read lock-free by the status JSON.
    float acq_active_s = 0.0f;
    std::chrono::steady_clock::time_point acq_last_reading;
    float peak_ratio_ring[LAG_NO_PEAK_READINGS] = {0};
    float lag_ring[LAG_NO_PEAK_READINGS] = {0};
    int peak_ring_count = 0;
    bool no_peak_warned = false;          // once per calibration attempt
    std::atomic<bool> lag_no_peak{false};  // warned and not locked since
    // handed back to the servo by the phase recalibration's lag check (a
    // slip): a no-peak warning then ends in the coherence recovery (its
    // flush re-pairs the streams) instead of waiting for the user. Cleared
    // on lock and on a full lag reset.
    bool reacquire_from_recal = false;
};

struct PhaseCompensationData {
    PhaseCompensatorState state = PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION;

    // Lock-free atomic compensation vector for hot-path reads
    // No mutex needed for reads during sample processing!
    AtomicCompensationVector<NUM_DEVICES> compensation_vector;

    // After the per-bin EQ is published (MEASURING_PER_BIN -> VERIFYING_CONVERGENCE):
    // the next FOLD_READINGS phase readings - of the equalized stream, the first
    // after the L2 flush skipped - are averaged and folded into the compensation
    // vector, so the band-average phase is set by the same estimator, on the
    // same stream, as without the EQ (and as the calibration check reads it).
    // The EQ moves it a little: the band edges the fit leaves out, and a clipped
    // noise source, which shifts the eigenvector away from the pairwise phases.
    static constexpr int FOLD_READINGS = 3;
    bool fold_after_eq = false;
    int fold_readings = 0;
    std::array<Complex, NUM_DEVICES> fold_accum{};

    bool compensation_applied = false;
    int convergence_count = 0, stable_nonzero_count = 0, failed_convergence_attempts = 0, checks_since_compensation = 0;
    // required_stable_readings: post-settle snapshots averaged before the first apply
    // (10->5->3; the settle gate guarantees they are post-noise and the complex-domain
    // averaging keeps a 3-snapshot estimate clean). required_convergence_readings 5->4.
    int required_convergence_readings = 4, required_stable_readings = 3, max_convergence_attempts = 3, max_checks_before_recompensate = 10;
    float convergence_threshold_degrees = 1.0f;

    // Noise-source settle gate. noise_on_ns is the steady_clock nanosecond stamp of when
    // the noise source (bias tee) was last ENGAGED for calibration - set in
    // set_bias_tee_all_devices(true). apply_phase_compensation_once ignores readings
    // until NOISE_SETTLE_MS after it, so the pre-noise samples still in the librtlsdr USB
    // ring (~RTL_USB_BUF_COUNT buffers) and the bias-tee/noise-diode turn-on transient
    // cannot bias the estimate. Anchored to NOISE-ON (not MEASURING entry): a retune just
    // switched the noise on, so the gate waits; but at startup / after a coherence
    // recovery the noise has already been on through the seconds-long lag calibration, so
    // the gate is already open and adds NO wait. Default 0 == "long ago", so the first
    // startup calibration is never gated. Atomic so the bias-tee path can stamp it
    // without taking state_mutex.
    std::atomic<long long> noise_on_ns{0};
    // Covers the pre-noise samples in the USB ring (~30-50 ms) plus the noise diode /
    // front-end settling. 1000 ms was sized for the ~10 dB / ~1 s noise-on ramp of
    // the IF VGA on the RTL2832 AGC (now overridden, see R820T_IF_VGA_* in config.h).
    // Measured 2026-10-02 with the VGA fixed (8091 stream, 4 retunes): the noise
    // reaches the stream in the first packet after the flag flips, at full power
    // (no ramp), and the inter-channel phases sit within 0.1-0.4 deg of their final
    // value from the first 3 packets (~20 ms) - the per-packet scatter, against the
    // 1 deg convergence threshold. 250 ms keeps >5x margin over the USB ring.
    static constexpr int NOISE_SETTLE_MS = 250;

    // Increment 4: snapshot accumulator for the averaged first apply (circular-mean
    // phasor over the post-settle window). Reset whenever a fresh streak begins
    // (stable_nonzero_count == 0), so any external count reset restarts.
    std::array<Complex, NUM_DEVICES> phase_accum{};
    int phase_accum_count = 0;

    // Mutex only for state changes, NOT for compensation vector reads
    std::mutex state_mutex;

    // Optional per-bin equalizer: true once the equalizer has been measured/
    // built for the current calibration cycle (reset on every recalibration).
    bool per_bin_measured = false;
    // When the MEASURING_PER_BIN window started (for a stall/timeout fallback).
    std::chrono::steady_clock::time_point per_bin_start;

    // Frequency stability cooldown for drag-to-scroll feature
    std::chrono::steady_clock::time_point last_frequency_change;
    std::atomic<bool> cooldown_active{false};
    // Retune cooldown = DEBOUNCE: every retune restarts it, so a drag / wheel
    // scroll (the DoA UI sends FREQ at most every 50 ms) calibrates once, at
    // the end, and slow tuning doesn't flash the noise source into the
    // spectrum between steps. Kept at 3 s by choice: nothing physical needs it
    // (measured 2026-10-02 with the noise source on during the cooldown, the
    // tuner phases are within 0.2-0.4 deg of final from the first 50 ms after
    // 1 / 30 / 400 MHz steps); 500 ms recalibrates in ~1.0 s instead of ~3.5 s
    // with the same Check Calibration residual. The continuous scanner sets
    // 500 ms while it runs (set_stability_delay).
    static constexpr int STABILITY_DELAY_MS = 3000;
    std::atomic<int> stability_delay_override_ms{STABILITY_DELAY_MS};  // Runtime-configurable

    PhaseCompensationData() : last_frequency_change(std::chrono::steady_clock::now()) {}
};

// Optional per-bin (frequency-dependent) phase calibration.
//
// The scalar phase compensation aligns every channel at a single (band-center)
// phase; it cannot represent the residual frequency-dependent mismatch (analog
// IF-filter group-delay differences between dongles + any residual sub-sample
// lag), which can reach several degrees at the band edges. When this mode is
// enabled, after the scalar phase calibration converges the system spends an
// extra measurement window (noise source still on) accumulating the per-bin
// cross-spectrum X_i(f)*conj(X_ref(f)), then designs a short complex
// equalizing FIR per channel that flattens the residual phase across the whole
// band. The FIR is applied to the broadband stream so every downstream
// frequency is coherent with no feedback needed.
//
// The design (src/dsp/per_bin_wls.cpp): a 12-tap weighted least-squares fit to
// the phase-only correction over |f| <= 0.42 fs (the band beyond is left as it
// is), on 128 groups of bins, gated against the median group power. Applied in
// the conversion's block loop (convblk::PlanarEq: a planar kernel the
// compilers vectorize; CH0 a plain delay of DELAY samples). ON by default
// since 2026-11-27 (the setting `per_bin_eq_ls12`): measured in
// docs/dev/calibration.md *A faster per-bin EQ* and docs/dev/architecture.md
// *Parallel conversion*.
struct PerBinCalibration {
    static constexpr int FIR_LEN = 12;             // equalizer taps
    static constexpr int DELAY = FIR_LEN / 2;      // their group delay; CH0 is delayed by it
    static constexpr double FIT_BAND = 0.42;       // fit over |f| <= FIT_BAND x fs
    static constexpr int REQUIRED_SNAPSHOTS = 8;   // cross-spectra averaged before design (32 measured within 0.1 deg)

    std::atomic<bool> enabled{true};              // UI toggle (default ON)
    // Single publish flag for the designed equalizer set. Set true only by
    // publish(), so the hot path never sees a partially-equalized channel
    // set; cleared on any (re)calibration.
    // Gating the hot path on this one flag (not per-device flags) makes the
    // whole channel set switch in/out atomically.
    std::atomic<bool> ready{false};
    // + 1 with every published design: a conversion thread that sees a new one
    // restarts that channel's EQ history
    std::atomic<uint32_t> generation{0};

    // The last published design (kept while `ready` is off: a calibration put
    // back uses it again). The conversion copies it once per new generation
    // (snapshot_conversion_state) and never reads it while a set is converted,
    // so a new design can't change the taps under it.
    using Taps = std::array<std::array<Complex, FIR_LEN>, NUM_DEVICES>;
    void publish(const Taps& t) {
        std::lock_guard<std::mutex> lk(taps_mutex_);
        taps_ = t;
        generation.fetch_add(1, std::memory_order_release);
        ready.store(true, std::memory_order_release);
    }
    // the last published design again, as a new generation
    void publish_again() {
        std::lock_guard<std::mutex> lk(taps_mutex_);
        generation.fetch_add(1, std::memory_order_release);
        ready.store(true, std::memory_order_release);
    }
    // the taps and the generation they belong to
    Taps taps(uint32_t* gen = nullptr) const {
        std::lock_guard<std::mutex> lk(taps_mutex_);
        if (gen) *gen = generation.load(std::memory_order_acquire);
        return taps_;
    }

    // Measurement accumulators (written by the correlation thread during
    // MEASURING_PER_BIN, read by the designer thread once snapshots complete).
    // Handoff is via the atomic snapshot counter: the writer stops at
    // REQUIRED_SNAPSHOTS, the reader proceeds only after seeing that count.
    std::vector<std::vector<std::complex<float>>> cross_acc;  // [channel][bin]
    std::vector<double> ref_power;                            // [bin]
    std::atomic<int> snapshots{0};
    int num_bins = 0;
    int num_channels = 0;

    // Reset accumulators to begin a fresh measurement window.
    void begin_measurement(int channels, int bins) {
        num_channels = channels;
        num_bins = bins;
        cross_acc.assign(channels, std::vector<std::complex<float>>(bins, std::complex<float>(0.0f, 0.0f)));
        ref_power.assign(bins, 0.0);
        snapshots.store(0, std::memory_order_release);
    }

private:
    mutable std::mutex taps_mutex_;   // a leaf: nothing is locked under it
    Taps taps_{};
};

// Forward (feed-forward) phase/amplitude compensation from VNA S2P files.
//
// The noise-source calibration aligns the channels at the receiver inputs, so
// it cannot see the RF parts in FRONT of the KrakenSDR (antenna cables, filters,
// LNAs) - those sit OUTSIDE the calibration loop. Each such chain is measured
// on a VNA as a 2-port Touchstone (.s2p) file; we take the forward-transmission
// term S21(f) - the magnitude/phase the signal picks up passing through the part
// - interpolate it at the tuned center frequency, and form a per-channel
// correction RELATIVE to the reference channel:
//     vector[k] = S21_ref(fc) / S21_k(fc)
// whose phase is the differential insertion phase (-dPhi_k) and whose magnitude
// matches channel gains. (With correct_amplitude == false the magnitude is
// forced to 1 -> phase-only.) This is multiplied into the SAME per-chunk scalar
// as the closed-loop phase vector in samples_to_complex_with_compensation(), so
// it costs one complex multiply per chunk (zero per-sample cost) and is kept in
// a SEPARATE vector so it survives the identity resets the closed-loop vector
// undergoes on every recalibration / retune. It is skipped while the noise
// source is on (bias_tee_enabled), so the noise calibration measures only the
// internal path and cannot cancel it.
//
// OFF by default. The hot path checks `enabled` (relaxed) then `ready` (acquire)
// exactly like PerBinCalibration; when off nothing here runs. The tables/files
// are cold-path only (web/control/startup threads, guarded by `mutex`); the hot
// path only ever reads the lock-free `vector`.
struct ForwardCompensation {
    static constexpr int N = NUM_DEVICES;

    std::atomic<bool> enabled{false};            // UI master toggle (default OFF)
    std::atomic<bool> ready{false};              // vector computed for current freq
    std::atomic<bool> correct_amplitude{true};   // false => phase-only (unit magnitude)

    // Per-channel correction read in the hot path (identity until computed).
    AtomicCompensationVector<N> vector;

    // Cold-path state: parsed S21(f) tables, selected file names, parse-OK flags.
    // Guarded by `mutex`; never touched from the sample hot path.
    std::mutex mutex;
    std::array<std::vector<std::pair<double, std::complex<double>>>, N> tables;  // [ch] -> sorted (freq_hz, S21)
    std::array<std::string, N> files{};   // selected filename per channel ("" = none)
    std::array<bool, N> loaded{};         // tables[ch] parsed & non-empty
};

struct CorrelationResult {
    std::vector<std::vector<float>> correlation_data;
    std::vector<float> scale_factors;
    std::map<int, float> lags, phases;
    std::map<int, float> amplitudes;  // Amplitude correction factors from eigenvalue decomposition
    // Per channel: correlation peak / mean magnitude of the latest set (~4-5
    // with no common signal in the lag range; see LAG_NO_PEAK_RATIO)
    std::map<int, float> peak_ratios;
    std::map<int, LagCompensatorState> channel_states;
    std::map<int, int> channel_zero_counts;
    mutable std::mutex data_mutex;  // mutable allows locking in const functions
    bool data_ready = false, compensation_active = false, phase_compensation_active = false, phase_compensation_complete = false;
    // phases/amplitudes of the latest set are an eigen measurement (not placeholders)
    bool phases_measured = false;
    uint64_t data_sequence = 0;
    PhaseCompensatorState phase_state = PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION;
    // Manual calibration with the FFT graphs off: the lags alone, measured
    // ~5.5 times a second on the newest set (correlation.cpp) for the
    // status's channel_lag; monitor_ns = steady_clock ns of that reading (0:
    // none). Nothing calibrates on them (the lag machines read `lags`).
    std::map<int, float> monitor_lags;
    int64_t monitor_ns = 0;

    CorrelationResult() = default;  // Use default constructor
    void initialize();  // Domain-specific initialization moved to correlation module
};

// Operating mode. Outside COHERENT no calibration runs (noise source off,
// lag/phase machines parked) and every tuner may sit at its own frequency:
//   WIDEBAND_SCAN - tuners spread side by side around one centre (stitched
//                   spectrum, setup_wideband_frequencies)
//   INDEPENDENT   - every tuner is its own receiver: own frequency and gain
//                   (set_independent_tuner), no compensation applied
//   SWEEP         - the chosen tuners hop through a plan of hop centres
//                   (set_sweep, SweepState below; sdr/sweep.cpp), common gain,
//                   no compensation applied
enum class OperatingMode {
    COHERENT = 0,       // Normal phase-coherent operation
    WIDEBAND_SCAN = 1,  // Wideband scan mode (no phase calibration)
    INDEPENDENT = 2,    // Non-coherent independent tuners
    SWEEP = 3           // Tuners hop through the sweep plan (no calibration)
};

inline const char* operating_mode_name(OperatingMode m) {
    switch (m) {
        case OperatingMode::WIDEBAND_SCAN: return "wideband";
        case OperatingMode::INDEPENDENT: return "independent";
        case OperatingMode::SWEEP: return "sweep";
        default: return "coherent";
    }
}

// Sweep mode's plan (8092 set_sweep; persisted). Hop h's tuner centre is
// first_center_hz + h * step_hz, h = 0 .. steps - 1. tuner_mask: bit N =
// tuner N takes part (bits of tuners that aren't open are ignored; none
// left = every open tuner).
struct SweepPlan {
    uint64_t first_center_hz = SWEEP_DEFAULT_START_HZ + SWEEP_STEP_HZ / 2;
    uint64_t step_hz = SWEEP_STEP_HZ;
    uint32_t steps = SWEEP_DEFAULT_STEPS;
    uint32_t tuner_mask = (1u << NUM_DEVICES) - 1;
    uint32_t dwell_ms = SWEEP_DWELL_MS;
    uint32_t settle_ms = SWEEP_SETTLE_MS;
    bool run = true;
};

// "" if a sweep plan is valid (every hop centre inside the tuner range, step
// SWEEP_STEP_MIN_HZ .. SWEEP_STEP_MAX_HZ, 1 .. SWEEP_STEPS_MAX hops) - the one
// check for 8092 set_sweep and the settings file. Inputs up to 2^63 can't
// wrap: steps and step are bounded before the last centre is computed.
inline std::string validate_sweep_plan(uint64_t first_center_hz, uint64_t step_hz, uint64_t steps) {
    if (steps < 1 || steps > SWEEP_STEPS_MAX) return "steps must be 1-" + std::to_string(SWEEP_STEPS_MAX);
    if (step_hz < SWEEP_STEP_MIN_HZ || step_hz > SWEEP_STEP_MAX_HZ)
        return "step_hz must be " + std::to_string(SWEEP_STEP_MIN_HZ) + "-" + std::to_string(SWEEP_STEP_MAX_HZ);
    if (first_center_hz < RTL_TUNER_MIN_HZ || first_center_hz > RTL_TUNER_MAX_HZ ||
        (steps - 1) * step_hz > RTL_TUNER_MAX_HZ - first_center_hz)
        return "hop centres must lie in the tuner range (" + std::to_string(RTL_TUNER_MIN_HZ) + "-" +
               std::to_string(RTL_TUNER_MAX_HZ) + " Hz; the last is " +
               std::to_string(first_center_hz + (steps - 1) * step_hz) + ")";
    return "";
}

// Sweep mode's live state. The plan is guarded by `mutex`; the rest is read
// lock-free by the 8091 header, the status JSON and the dashboard.
struct SweepState {
    mutable std::mutex mutex;
    SweepPlan plan;
    // Bumped (under `mutex`) by a plan or tuner change: the sweep restarts at
    // round 0. change_seq is bumped by EVERY change (plan, dwell, settle, run,
    // the mode entered / left), which wakes the sweep thread's waits.
    std::atomic<uint32_t> plan_generation{0};
    std::atomic<uint32_t> change_seq{0};
    std::atomic<uint32_t> round{0};          // the round the tuners are on
    std::atomic<uint32_t> sweeps{0};         // completed since the plan changed
    std::atomic<uint32_t> round_ms{0};       // measured time of the last round
    std::atomic<uint32_t> frequency_change_counter{0};  // + 1 per round (8091)
    // 8091 retuning_in_progress in sweep mode: set before the tuners move,
    // cleared after the settle and the flush that follows it
    std::atomic<bool> retuning_in_progress{false};
    std::atomic<int64_t> last_retune_ns{0};  // steady clock of the last retune (or mode entry)
    std::atomic<uint32_t> failed_retunes{0}; // tuner retunes that failed twice (session)
    // bit N: tuner N's last retune failed - its tuner_frequencies entry is 0
    // ("no valid frequency") until its next successful retune
    std::atomic<uint32_t> failed_mask{0};
    // sets broadcast with the flag 0 (conversion worker): a dwell lasts until
    // at least one went out, so no hop goes without data
    std::atomic<uint32_t> valid_sets{0};

    SweepPlan get_plan() const {
        std::lock_guard<std::mutex> lock(mutex);
        return plan;
    }
};

// Discrete scanner configuration and state
struct DiscreteScannerConfig {
    std::vector<uint64_t> frequency_groups;  // List of frequencies to scan in Hz
    std::atomic<uint32_t> dwell_time_ms{1000};  // Time to spend on each frequency
    std::atomic<bool> enabled{false};  // Scanner active flag
    std::atomic<uint32_t> current_group_index{0};  // Current frequency index (0-N)
    std::atomic<uint32_t> frequency_change_counter{0};  // Increments each frequency change
    std::atomic<bool> retuning_in_progress{false};  // True during tuner settling time
    std::atomic<uint32_t> settling_time_ms{150};  // Tuner settling time in ms (default 150ms)
    // Bumped by configure / start / stop: the scan thread's settle and dwell
    // waits end early when it changes, and a dwell cut short doesn't advance
    // the group index (a stop + start used to wait out the old dwell - up to
    // an hour - and then resume one group past where the new run began).
    std::atomic<uint32_t> run_generation{0};
    mutable std::mutex config_mutex;  // Protects frequency_groups vector (mutable for const functions)

    DiscreteScannerConfig() = default;

    // Thread-safe getters
    size_t get_num_groups() const {
        std::lock_guard<std::mutex> lock(config_mutex);
        return frequency_groups.size();
    }

    // Frequency of group `index`, wrapped into the CURRENT list: configuring a
    // shorter list can replace it while the scan thread (or a status query)
    // still holds an index into the old one - the old CENTER_FREQ fallback
    // then tuned the array to 100 MHz for a whole dwell. `wrapped` receives
    // the index actually used. Returns 0 for an empty list.
    uint64_t get_frequency(uint32_t index, uint32_t* wrapped = nullptr) const {
        std::lock_guard<std::mutex> lock(config_mutex);
        if (frequency_groups.empty()) return 0;
        index %= static_cast<uint32_t>(frequency_groups.size());
        if (wrapped) *wrapped = index;
        return frequency_groups[index];
    }

    // Thread-safe setters
    void set_frequency_groups(const std::vector<uint64_t>& groups) {
        std::lock_guard<std::mutex> lock(config_mutex);
        frequency_groups = groups;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(config_mutex);
        frequency_groups.clear();
        current_group_index = 0;
        frequency_change_counter = 0;
        enabled = false;
    }
};

// Per-tuner frequency configuration for wideband mode (and the per-tuner
// frequency + gain of independent mode). `enabled` = WIDEBAND_SCAN only.
struct WidebandConfig {
    std::array<std::atomic<uint32_t>, NUM_DEVICES> tuner_frequencies;
    // Independent mode: each tuner's gain (tenths of dB, -1 = AGC). Outside
    // it every tuner runs current_gain.
    std::array<std::atomic<int>, NUM_DEVICES> tuner_gains;
    std::atomic<bool> enabled{false};
    std::atomic<float> edge_clip{0.8f};  // Edge clip for tuner spacing (0.0-1.0)

    WidebandConfig() {
        // Initialize all tuner frequencies to CENTER_FREQ
        for (size_t i = 0; i < NUM_DEVICES; i++) {
            tuner_frequencies[i] = CENTER_FREQ;
            tuner_gains[i] = GAIN;
        }
    }

    int get_tuner_gain(int tuner) const {
        if (tuner >= 0 && tuner < NUM_DEVICES) return tuner_gains[tuner].load();
        return GAIN;
    }

    void set_tuner_frequency(int tuner, uint32_t freq) {
        if (tuner >= 0 && tuner < NUM_DEVICES) {
            tuner_frequencies[tuner] = freq;
        }
    }

    uint32_t get_tuner_frequency(int tuner) const {
        if (tuner >= 0 && tuner < NUM_DEVICES) {
            return tuner_frequencies[tuner].load();
        }
        return CENTER_FREQ;
    }
};

// Global state variables that need to be shared across modules
// current_frequency is the user-facing RF frequency in Hz. In normal mode the
// tuners are set to it directly; in the KrakenSDR Wideband (downconverter)
// variant the tuners sit at the IF and this is the RF the LO mixes down
// (uint64_t: low-side injection reaches ~6.7 GHz, past uint32's ~4.3 GHz cap).
extern std::atomic<uint64_t> current_frequency;
extern std::atomic<int> current_gain;
extern std::atomic<bool> bias_tee_enabled;
// set_bias_tee_all_devices() is switching the noise source ON (set before the
// GPIO writes, cleared once bias_tee_enabled says so): the sample drain stamps
// every set it collects meanwhile as a noise set (the 8091 header's noise flag
// must never be 0 on a set holding noise-source samples). Nothing else reads it.
extern std::atomic<bool> noise_switching_on;
// Per-port antenna bias tee state, bit N = channel N (GPIO N+1 on the
// channel-0 chip; GPIO0 is the noise source). Persisted across restarts.
extern std::atomic<uint32_t> antenna_bias_tee_mask;
extern std::atomic<int> rtl_tcp_channel;
extern std::atomic<bool> global_running;
// Set with global_running = false by a fatal error after startup (e.g. the web
// port is taken): the shutdown path then exits 1, so supervisors see a failure.
extern std::atomic<bool> fatal_exit;
// {"command":"restart"} on the control port (kraken_doa's ↻ Restart): set with
// global_running = false to KRAKEN_RESTART_EXIT, the exit status the
// supervisor that started heimdall restarts it on (run.sh, Docker,
// krakensdr.exe); 0 = a normal stop
extern std::atomic<int> restart_exit_status;
extern std::atomic<OperatingMode> operating_mode;
extern std::atomic<int> active_num_elements;  // Set via -n flag at startup (2 to NUM_DEVICES)

// ---- Coherence-loss detection / recovery ----
// Coherence rests on one invariant: the N-th sample set from every device must
// be the same instant. A single dropped USB packet shifts one channel by a full
// NUM_SAMPLES - outside what lag compensation can represent - and silently
// destroys coherence. Any code that detects a desync condition (per-device L1
// overflow, sample-pool exhaustion, or a post-lock lag discontinuity) sets
// coherence_lost via signal_coherence_lost(); the coherence watchdog consumes
// the flag and runs a full flush + recalibration. coherence_event_count is a
// monotonically increasing tally surfaced to the UI; recovery_in_progress is
// true while the watchdog is recalibrating.
extern std::atomic<bool> coherence_lost;
extern std::atomic<bool> recovery_in_progress;
extern std::atomic<uint32_t> coherence_event_count;
extern WidebandConfig wideband_config;
extern DiscreteScannerConfig discrete_scanner;
extern SweepState sweep_state;

// ---- Periodic calibration check ----
// The periodic calibration monitor re-verifies lag/phase coherence every
// periodic_recal_minutes (when enabled) and, if the calibration has drifted,
// sets force_recalibration so the coherence watchdog runs a full recalibration.
// The web UI "force recalibration" button also sets force_recalibration. The
// flag is consumed by coherence_watchdog() exactly like coherence_lost, so all
// recalibration stays serialized on the single watchdog thread.
extern std::atomic<bool> force_recalibration;
extern std::atomic<bool> periodic_recal_enabled;
extern std::atomic<int> periodic_recal_minutes;
// Tally of how many periodic checks found the lag / phase coherence out of
// tolerance and triggered a recalibration (counted independently - a check that
// finds both bad bumps both). Session counters, surfaced to the web UI.
extern std::atomic<uint32_t> periodic_recal_lag_fail_count;
extern std::atomic<uint32_t> periodic_recal_phase_fail_count;
// On-demand calibration check ("Check Calibration" button / CHECK_CAL /
// check_calibration): the periodic monitor runs the same non-destructive check
// at its next tick - recalibrating only if lag/phase drifted - even with the
// periodic check disabled. Never in plain --kerberos (it pulses the noise).
extern std::atomic<bool> calibration_check_requested;
// Last check result (periodic or on demand), for the UI: 0 = none yet,
// 1 = OK, 2 = drifted (recalibration requested), 3 = no verdict (busy,
// superseded, or not possible right now); running = a check in progress.
extern std::atomic<int> last_cal_check_result;
extern std::atomic<bool> cal_check_running;
extern std::atomic<float> last_cal_check_lag;    // worst |lag| (samples)
extern std::atomic<float> last_cal_check_phase;  // worst |phase| (degrees)

// Forward declarations for commonly shared globals (defined in main.cpp)
struct SDRDevice;
extern std::vector<std::unique_ptr<SDRDevice>> devices;
extern std::optional<PhaseCompensationData> phase_compensation;
extern std::mutex settings_mutex;
extern FFTProcessingControl fft_control;
extern PerBinCalibration per_bin_cal;
extern ForwardCompensation forward_comp;