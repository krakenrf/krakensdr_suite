// Manual calibration mode - see manual_calibration.hpp and
// docs/dev/manual-calibration.md.
#include "manual_calibration.hpp"
#include "compensation.hpp"
#include "lag_shift.hpp"
#include "../core/config.hpp"
#include "../core/types.hpp"
#include "../core/settings.hpp"
#include "../sdr/sdr_device.hpp"
#include "../sdr/sdr_init.hpp"
#include "../sdr/sdr_pipeline.hpp"
#include "../sdr/pipeline_control.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <vector>

extern void clear_l2_buffer();
extern CorrelationResult correlation_result;

namespace {

using Clock = std::chrono::steady_clock;

// A step may take at most this long (s). The sync step's lag servo locks in
// ~5-25 s on hardware and its no-peak detector reports after 60 s of servoing
// (config.h LAG_NO_PEAK_WARN_S); the phase stage takes seconds (its per-bin
// EQ window gives up after 15 s); the full step is both (the watchdog's
// recovery cap is 120 s).
constexpr double LAG_STEP_TIMEOUT_S = 90.0;
constexpr double PHASE_STEP_TIMEOUT_S = 60.0;
constexpr double FULL_STEP_TIMEOUT_S = 150.0;

std::mutex manual_mutex;                 // every change of the state below
std::atomic<int> step_running{0};        // ManualStep, read lock-free by the gates
std::atomic<bool> check_active{false};   // a Check Calibration holds the state (set under manual_mutex)

struct StepRun {
    ManualStep step = ManualStep::NONE;
    Clock::time_point started{};
    // what the user had before the step (restored when it ends)
    bool noise_was_on = false;
    bool fft_was_enabled = false, fft_was_auto = false, fft_was_override = false;
};
StepRun run;                             // under manual_mutex

struct LastResult {
    ManualStep step = ManualStep::NONE;
    std::string result = "none";         // none / done / failed / cancelled
    std::string message;
    Clock::time_point at{};
};
LastResult last;                         // under manual_mutex

struct Event {
    std::string what;
    Clock::time_point at{};
    unsigned count = 0;
};
Event event;                             // under manual_mutex

// The last phase measurement (a phase or full step that converged): the
// phasor per channel and the per-bin EQ taps it was measured with. Apply
// puts it back, Clear switches to identity; neither measures.
struct Measurement {
    bool valid = false;
    int channels = 0;
    std::array<Complex, NUM_DEVICES> phasor{};
    bool eq = false;
    std::array<std::array<Complex, PerBinCalibration::FIR_LEN>, NUM_DEVICES> taps{};
};
Measurement meas;                        // under manual_mutex
bool meas_applied = false;               // under manual_mutex: the applied correction is `meas`
// A measure step: what was applied before it (valid = false: nothing)
Measurement prior;                       // under manual_mutex
bool prior_stale = false, prior_was_meas = false;
std::atomic<bool> settings_changed{false};   // during the running step
std::atomic<bool> meas_stale{false};     // settings / lag changed since it was measured

std::mutex fail_mutex;                   // the failure a lag thread posted
std::string pending_fail;
std::atomic<bool> fail_posted{false};

double secs_since(Clock::time_point t) {
    return std::chrono::duration<double>(Clock::now() - t).count();
}

bool is_phase_measuring(PhaseCompensatorState s) {
    return s == PhaseCompensatorState::MEASURING_INITIAL_PHASE ||
           s == PhaseCompensatorState::APPLYING_COMPENSATION ||
           s == PhaseCompensatorState::VERIFYING_CONVERGENCE ||
           s == PhaseCompensatorState::MEASURING_PER_BIN;
}

int active_channels() {
    return std::min(active_num_elements.load(), static_cast<int>(devices.size()));
}

// Every active non-reference channel's lag machine is CONVERGED (n of them);
// `first_bad` = the first one that isn't, -1 if none.
bool all_lags_converged(int* first_bad = nullptr) {
    const int n = active_channels();
    for (int i = 0; i < n; i++) {
        if (i == REF_CHANNEL || !devices[i]) continue;
        std::lock_guard<std::mutex> lk(devices[i]->compensation_mutex);
        if (devices[i]->compensation.state != LagCompensatorState::CONVERGED) {
            if (first_bad) *first_bad = i;
            return false;
        }
    }
    if (first_bad) *first_bad = -1;
    return true;
}

int first_no_peak_channel() {
    const int n = active_channels();
    for (int i = 0; i < n; i++) {
        if (i == REF_CHANNEL || !devices[i]) continue;
        if (devices[i]->compensation.lag_no_peak.load(std::memory_order_acquire)) return i;
    }
    return -1;
}

// A sync that did not finish: a channel left mid-servo keeps a sample-clock
// skew (up to ~357 ppm) that walks it off until its L1 overflows - zero the
// register and hand it back to MEASURING. Converged channels keep their lock.
void park_unconverged_lag() {
    for (const auto& d : devices) {
        if (!d || d->index == REF_CHANNEL) continue;
        std::lock_guard<std::mutex> lk(d->compensation_mutex);
        auto& c = d->compensation;
        if (c.state == LagCompensatorState::CONVERGED) continue;
        if (c.servo_counts != 0) {
            std::lock_guard<std::recursive_mutex> io(device_io_mutex);
            write_sample_clock_corr(*d, 0.0f);
            c.servo_counts = 0;
        }
        c.state = LagCompensatorState::MEASURING;
        c.zero_lag_count = 0;
        c.lag_compensation_locked = false;
    }
}

void set_initial_complete(bool v) {
    for (const auto& d : devices) {
        if (!d) continue;
        std::lock_guard<std::mutex> lk(d->compensation_mutex);
        d->compensation.initial_calibration_complete = v;
    }
}

// The applied compensation (a converged calibration) as the measurement
// Apply restores. Caller holds manual_mutex and state_mutex.
Measurement applied_now_locked() {
    Measurement m;
    m.valid = true;
    m.channels = active_num_elements.load();
    for (int i = 0; i < NUM_DEVICES; i++) m.phasor[i] = phase_compensation->compensation_vector.load(i);
    m.eq = per_bin_cal.ready.load(std::memory_order_acquire);
    if (m.eq) {
        for (int i = 0; i < NUM_DEVICES && i < static_cast<int>(devices.size()); i++)
            if (devices[i]) m.taps[i] = devices[i]->eq_coeff;
    }
    return m;
}

// Put a measurement on the stream (state_mutex held); returns whether its
// per-bin EQ is used. `stale` grows true when it can't be.
bool put_on_locked(const Measurement& m, bool& stale) {
    bool eq_used = false;
    for (int i = 0; i < NUM_DEVICES; i++) phase_compensation->compensation_vector.store(i, m.phasor[i]);
    if (m.eq && per_bin_cal.enabled.load(std::memory_order_acquire)) {
        // the taps first, then a new generation (every conversion thread
        // restarts its EQ history), then the single publish flag
        for (int i = 0; i < NUM_DEVICES && i < static_cast<int>(devices.size()); i++)
            if (devices[i]) devices[i]->eq_coeff = m.taps[i];
        per_bin_cal.generation.fetch_add(1, std::memory_order_release);
        per_bin_cal.ready.store(true, std::memory_order_release);
        phase_compensation->per_bin_measured = true;
        eq_used = true;
    } else {
        per_bin_cal.ready.store(false, std::memory_order_release);
        phase_compensation->per_bin_measured = false;
        // the phasor holds the band-average phase of the EQUALIZED stream
        // (fold_after_eq): without the EQ it no longer fits
        if (m.eq) stale = true;
    }
    phase_compensation->fold_after_eq = false;
    phase_compensation->cooldown_active = false;
    phase_compensation->compensation_applied = true;
    phase_compensation->state = PhaseCompensatorState::CONVERGED;
    manual_cal_stale.store(stale, std::memory_order_release);
    return eq_used;
}

void snapshot_measurement_locked() {
    meas = applied_now_locked();
    meas_applied = true;
    meas_stale.store(manual_cal_stale.load(std::memory_order_acquire), std::memory_order_release);
}

std::string json_text(const std::string& in) {
    std::string o;
    for (char c : in) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (static_cast<unsigned char>(c) >= 0x20) o += c;
    }
    return o;
}

// A check holds the state, or one was requested and not yet taken
bool check_busy() {
    return check_active.load(std::memory_order_acquire) ||
           calibration_check_requested.load(std::memory_order_acquire);
}

const char* refusal_common() {
    if (generic_rtlsdr())
        return "no calibration with generic RTL-SDRs - they run as independent receivers (coherent mode needs a KrakenSDR / KerberosSDR)";
    if (kerberos_manual_cal_only())
        return "KerberosSDR (no noise-source switch): calibrate with Full Recalibration, all antennas disconnected";
    if (!manual_calibration_mode())
        return "only in manual calibration mode (set_calibration_mode manual)";
    return nullptr;
}

// End the running step (manual_mutex held). Failed / cancelled: a sync left
// mid-servo is parked, a phase measurement in flight is dropped (identity -
// Apply restores the last measurement). Then the noise source and the FFT
// graphs go back to what the user had before the step (the noise is only
// ever switched OFF here: a step turns it on, never off).
void finish_step_locked(const char* result, const std::string& message) {
    const ManualStep st = run.step;
    if (st == ManualStep::NONE) return;
    const bool ok = std::string(result) == "done";
    if (ok && (st == ManualStep::PHASE || st == ManualStep::FULL || st == ManualStep::MEASURE) && phase_compensation) {
        std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
        snapshot_measurement_locked();
    }
    step_running.store(static_cast<int>(ManualStep::NONE), std::memory_order_release);
    run.step = ManualStep::NONE;
    if (st == ManualStep::MEASURE && phase_compensation) {
        // what was applied before the measurement comes back
        std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
        if (prior.valid && prior.channels == active_num_elements.load()) {
            bool stale = prior_stale || settings_changed.load(std::memory_order_acquire);
            put_on_locked(prior, stale);
            meas_applied = !ok && prior_was_meas;
        } else {
            reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
            manual_cal_stale.store(false, std::memory_order_release);
            meas_applied = false;
        }
    } else if (!ok) {
        park_unconverged_lag();
        if (phase_compensation) {
            std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
            const auto s = phase_compensation->state;
            if (is_phase_measuring(s) || (st == ManualStep::FULL && s != PhaseCompensatorState::CONVERGED))
                reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
        }
    } else if (st == ManualStep::LAG) {
        set_initial_complete(true);
    }
    if (ok && (st == ManualStep::LAG || st == ManualStep::FULL)) lag_shift_note_synced();
    const bool coherent = operating_mode.load() == OperatingMode::COHERENT;
    if (!run.noise_was_on && bias_tee_enabled.load(std::memory_order_acquire))
        set_bias_tee_all_devices(false, devices);
    if (coherent) {
        std::lock_guard<std::mutex> fl(fft_control.control_mutex);
        fft_control.fft_enabled = run.fft_was_enabled;
        fft_control.auto_disabled = run.fft_was_auto;
        fft_control.user_override = run.fft_was_override;
    }
    l2_raw_cap.store(L2_RAW_MAX, std::memory_order_relaxed);
    last.step = st;
    last.result = result;
    last.message = message;
    last.at = Clock::now();
    (ok ? std::cout : std::cerr) << "Manual calibration: " << manual_step_name(st) << " step " << result
                                 << (message.empty() ? "" : " - ") << message << std::endl;
}

// Start a step (manual_mutex held, checks done): note what to restore, the
// noise source on (it stays on through the step), FFT on (the machines read
// the correlation), the tight L2-raw cap of a calibration.
void begin_step_locked(ManualStep step) {
    run = StepRun{};
    run.step = step;
    run.started = Clock::now();
    run.noise_was_on = bias_tee_enabled.load(std::memory_order_acquire);
    settings_changed.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> fl(fft_control.control_mutex);
        run.fft_was_enabled = fft_control.fft_enabled;
        run.fft_was_auto = fft_control.auto_disabled;
        run.fft_was_override = fft_control.user_override;
    }
    {
        std::lock_guard<std::mutex> fl(fail_mutex);
        pending_fail.clear();
        fail_posted.store(false, std::memory_order_release);
    }
    l2_raw_cap.store(L2_RAW_CAL_MAX, std::memory_order_relaxed);
    if (!run.noise_was_on) set_bias_tee_all_devices(true, devices);
    // the gates open before the machines are reset, so the first fresh
    // reading already counts
    step_running.store(static_cast<int>(step), std::memory_order_release);
}

void fft_on() {
    std::lock_guard<std::mutex> fl(fft_control.control_mutex);
    fft_control.fft_enabled = true;
    fft_control.auto_disabled = false;
}

// auto -> manual (manual_mutex held): a settled calibration (CONVERGED, no
// recovery) is kept and becomes the measurement Apply restores; anything in
// flight (start-up, recovery, cooldown, retune recal) is stopped: noise off,
// FFT off, unconverged lags parked, identity compensation.
void enter_manual_locked() {
    force_recalibration.store(false, std::memory_order_release);   // FORCE_RECAL would be a full step now
    scanner_cal_deferred.store(false, std::memory_order_release);
    manual_cal_stale.store(false, std::memory_order_release);
    if (operating_mode.load() != OperatingMode::COHERENT || !phase_compensation) {
        // (a recalibration cut short by leaving coherent mode: nothing resumes
        // it now, see return_to_coherent_locked)
        recovery_in_progress.store(false, std::memory_order_release);
        return;
    }
    bool settled;
    {
        std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
        settled = phase_compensation->state == PhaseCompensatorState::CONVERGED &&
                  !recovery_in_progress.load(std::memory_order_acquire);
        if (settled) {
            snapshot_measurement_locked();
            meas_stale.store(false, std::memory_order_release);
        } else {
            recovery_in_progress.store(false, std::memory_order_release);
            reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
        }
    }
    if (settled) {
        std::cout << "Manual calibration: on - the applied calibration is kept" << std::endl;
        return;
    }
    // (the periodic check, if one runs, restores its own noise / FFT)
    if (bias_tee_enabled.load(std::memory_order_acquire)) set_bias_tee_all_devices(false, devices);
    park_unconverged_lag();
    {
        std::lock_guard<std::mutex> fl(fft_control.control_mutex);
        fft_control.fft_enabled = false;
        fft_control.auto_disabled = true;
        fft_control.user_override = false;
    }
    l2_raw_cap.store(L2_RAW_MAX, std::memory_order_relaxed);
    std::cout << "Manual calibration: on - the automatic calibration in progress was stopped "
                 "(uncalibrated; lags kept where converged)" << std::endl;
}

}  // namespace

const char* manual_step_name(ManualStep s) {
    switch (s) {
        case ManualStep::LAG: return "lag";
        case ManualStep::PHASE: return "phase";
        case ManualStep::FULL: return "full";
        case ManualStep::MEASURE: return "measure";
        default: return "none";
    }
}

ManualStep manual_step_running() {
    return static_cast<ManualStep>(step_running.load(std::memory_order_acquire));
}

bool manual_lag_acquisition_allowed() {
    if (!manual_calibration_mode()) return true;
    const ManualStep s = manual_step_running();
    return s == ManualStep::LAG || s == ManualStep::FULL;
}

bool manual_phase_start_allowed() {
    if (!manual_calibration_mode()) return true;
    const ManualStep s = manual_step_running();
    return s == ManualStep::PHASE || s == ManualStep::FULL || s == ManualStep::MEASURE;
}

bool manual_step_owns_phase() {
    const ManualStep s = manual_step_running();
    return s == ManualStep::PHASE || s == ManualStep::FULL || s == ManualStep::MEASURE;
}

bool manual_cal_try_begin_check() {
    std::lock_guard<std::mutex> lk(manual_mutex);
    if (run.step != ManualStep::NONE || lag_shift_active()) return false;
    check_active.store(true, std::memory_order_release);
    return true;
}

void manual_cal_end_check() {
    check_active.store(false, std::memory_order_release);
}

void manual_cal_note_settings_changed() {
    settings_changed.store(true, std::memory_order_release);
    meas_stale.store(true, std::memory_order_release);
}

void manual_cal_post_failure(const std::string& why) {
    std::lock_guard<std::mutex> fl(fail_mutex);
    if (fail_posted.load(std::memory_order_acquire)) return;   // the first reason wins
    pending_fail = why;
    fail_posted.store(true, std::memory_order_release);
}

const char* manual_calibration_state() {
    if (manual_step_running() != ManualStep::NONE || recovery_in_progress.load(std::memory_order_acquire))
        return "calibrating";
    if (get_phase_compensation_state() == PhaseCompensatorState::CONVERGED)
        return manual_cal_stale.load(std::memory_order_acquire) ? "stale" : "calibrated";
    return "uncalibrated";
}

std::string manual_cal_set_mode(bool manual, std::string& msg) {
    if (generic_rtlsdr())
        return "no calibration with generic RTL-SDRs - they run as independent receivers (coherent mode needs a KrakenSDR / KerberosSDR)";
    if (kerberos_manual_cal_only()) {
        if (manual) { msg = "KerberosSDR: calibration is always manual"; return ""; }
        return "KerberosSDR has no noise-source switch, so its calibration is manual "
               "(start heimdall with --kerberos_sw for automatic calibration with antenna switches)";
    }
    std::lock_guard<std::mutex> lk(manual_mutex);
    const bool was = calibration_mode_setting.load(std::memory_order_acquire) == 1;
    if (was == manual) { msg = manual ? "already manual" : "already auto"; return ""; }
    if (manual) {
        calibration_mode_setting.store(1, std::memory_order_release);
        enter_manual_locked();
        msg = "manual calibration: heimdall calibrates only when asked";
    } else {
        if (run.step != ManualStep::NONE) finish_step_locked("cancelled", "calibration mode set to auto");
        lag_shift_cancel("calibration mode set to auto");
        lag_shift_note_synced();   // (the servo syncs every channel)
        calibration_mode_setting.store(0, std::memory_order_release);
        manual_cal_stale.store(false, std::memory_order_release);
        // the normal automatic calibration, from scratch (the watchdog's
        // recovery path: noise source on, every lag, then the phase)
        if (operating_mode.load() == OperatingMode::COHERENT) force_recalibration.store(true, std::memory_order_release);
        std::cout << "Manual calibration: off - automatic calibration starting" << std::endl;
        msg = "auto calibration: full calibration started";
    }
    return "";   // (not a saved setting: no file write, which can take long on an SD card)
}

std::string manual_cal_set_noise(bool on, std::string& msg) {
    if (const char* r = refusal_common()) return r;
    if (operating_mode.load() != OperatingMode::COHERENT) return "only in coherent mode";
    std::lock_guard<std::mutex> lk(manual_mutex);
    if (run.step != ManualStep::NONE)
        return std::string("a ") + manual_step_name(run.step) +
               " step is running - it switches the noise source back when it ends";
    if (check_busy()) return "a calibration check is running";
    if (bias_tee_enabled.load(std::memory_order_acquire) != on) set_bias_tee_all_devices(on, devices);
    msg = on ? "noise source on" : "noise source off";
    std::cout << "Manual calibration: " << msg << std::endl;
    return "";
}

std::string manual_cal_start_step(ManualStep step, std::string& msg) {
    if (const char* r = refusal_common()) return r;
    if (step == ManualStep::NONE) return "unknown step";
    if (operating_mode.load() != OperatingMode::COHERENT) return "only in coherent mode";
    if (reconfig_in_progress.load(std::memory_order_acquire)) return "element-count reconfiguration in progress";
    if (discrete_scanner.enabled.load()) return "stop the scanner first";
    if (!phase_compensation) return "no phase compensation";
    std::lock_guard<std::mutex> lk(manual_mutex);
    if (run.step != ManualStep::NONE)
        return std::string("a ") + manual_step_name(run.step) + " step is already running";
    if (check_busy()) return "a calibration check is running";
    if (recovery_in_progress.load(std::memory_order_acquire)) return "a recalibration is running";
    if (lag_shift_active())
        return "a lag shift is running - wait for it to end (lag_shift.s_left) or cancel it (cancel_lag_shift)";
    if (step == ManualStep::PHASE || step == ManualStep::MEASURE) {
        int bad = -1;
        if (!all_lags_converged(&bad))
            return "channel " + std::to_string(bad) + " is not sample-synchronised - run the lag step first";
    }

    if (step == ManualStep::MEASURE) {
        std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
        prior = Measurement{};
        if (phase_compensation->state == PhaseCompensatorState::CONVERGED) prior = applied_now_locked();
        prior_stale = manual_cal_stale.load(std::memory_order_acquire);
        prior_was_meas = meas_applied;
    }
    begin_step_locked(step);
    if (step == ManualStep::LAG) {
        // A phase correction applied now was measured at the old lags: it
        // stays applied, marked STALE (so is the saved measurement)
        bool applied;
        {
            std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
            applied = phase_compensation->state == PhaseCompensatorState::CONVERGED;
        }
        if (applied) manual_cal_stale.store(true, std::memory_order_release);
        if (meas.valid) meas_stale.store(true, std::memory_order_release);
        reset_lag_compensation_all_channels();   // registers zeroed, MEASURING, L1 + L2 flushed
        set_initial_complete(false);
        fft_on();
        msg = applied ? "sample sync started (the applied phase correction is now stale)" : "sample sync started";
    } else if (step == ManualStep::PHASE || step == ManualStep::MEASURE) {
        {
            std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
            // identity, per-bin EQ dropped (re-measured), measuring from the
            // next settled reading
            reset_phase_state_locked(PhaseCompensatorState::MEASURING_INITIAL_PHASE);
            manual_cal_stale.store(false, std::memory_order_release);
        }
        clear_l2_buffer();   // state -> flush: the first reading is on the new state
        fft_on();
        msg = step == ManualStep::PHASE ? "phase calibration started" : "phase measurement started (nothing is applied)";
    } else {
        reset_lag_compensation_all_channels();
        set_initial_complete(false);
        {
            std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
            reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
            manual_cal_stale.store(false, std::memory_order_release);
        }
        fft_on();
        msg = "full calibration started (lag, then phase)";
    }
    std::cout << "Manual calibration: " << msg << std::endl;
    return "";
}

std::string manual_cal_apply(std::string& msg) {
    if (const char* r = refusal_common()) return r;
    if (operating_mode.load() != OperatingMode::COHERENT) return "only in coherent mode";
    if (!phase_compensation) return "no phase compensation";
    std::lock_guard<std::mutex> lk(manual_mutex);
    if (run.step != ManualStep::NONE) return "a calibration step is running";
    if (check_busy()) return "a calibration check is running";
    if (!meas.valid) return "nothing measured yet - run the phase step";
    if (meas.channels != active_num_elements.load())
        return "the measurement was made with " + std::to_string(meas.channels) + " channels - run the phase step";
    bool stale = meas_stale.load(std::memory_order_acquire);
    bool eq_used = false;
    {
        std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
        eq_used = put_on_locked(meas, stale);
        meas_applied = true;
    }
    msg = std::string("measured compensation applied") + (eq_used ? " (with the per-bin EQ)" : "") +
          (stale ? " - STALE: the settings or lags changed since it was measured" : "");
    std::cout << "Manual calibration: " << msg << std::endl;
    return "";
}

std::string manual_cal_clear(std::string& msg) {
    if (const char* r = refusal_common()) return r;
    if (operating_mode.load() != OperatingMode::COHERENT) return "only in coherent mode";
    if (!phase_compensation) return "no phase compensation";
    std::lock_guard<std::mutex> lk(manual_mutex);
    if (run.step != ManualStep::NONE) return "a calibration step is running";
    if (check_busy()) return "a calibration check is running";
    {
        std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
        reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
        manual_cal_stale.store(false, std::memory_order_release);
    }
    msg = std::string("compensation cleared: the raw stream (identity phase, no per-bin EQ; the lag sync stays)") +
          (meas.valid ? " - Apply restores the measurement" : "");
    std::cout << "Manual calibration: " << msg << std::endl;
    return "";
}

// ---- Lag shift / scramble (lag_shift.hpp)

namespace {

// What refuses a lag shift now ("" = allowed). manual_mutex held.
std::string shift_refusal_locked() {
    if (generic_rtlsdr())
        return "no calibration with generic RTL-SDRs - they run as independent receivers (coherent mode needs a KrakenSDR / KerberosSDR)";
    if (!manual_cal_only()) return "only with manual calibration (set_calibration_mode manual)";
    if (operating_mode.load() != OperatingMode::COHERENT) return "only in coherent mode";
    if (reconfig_in_progress.load(std::memory_order_acquire)) return "element-count reconfiguration in progress";
    if (discrete_scanner.enabled.load()) return "stop the scanner first";
    if (run.step != ManualStep::NONE)
        return std::string("a ") + manual_step_name(run.step) + " step is running - wait for it to end";
    if (check_busy()) return "a calibration check is running";
    if (recovery_in_progress.load(std::memory_order_acquire) || force_recalibration.load(std::memory_order_acquire))
        return "a recalibration is running";
    return "";
}

std::string shift_locked(const std::vector<double>& samples, double ppm, std::string& fields) {
    const std::string why = lag_shift_begin(samples, ppm, fields);
    if (!why.empty()) return why;
    bool moved = false;
    for (size_t i = 0; i < samples.size(); i++) moved = moved || (static_cast<int>(i) != REF_CHANNEL && samples[i] != 0.0);
    if (moved) {
        // A phase correction applied now was measured at the old lags: it
        // stays applied, marked STALE (so is the saved measurement) - as a
        // sync step does
        if (get_phase_compensation_state() == PhaseCompensatorState::CONVERGED)
            manual_cal_stale.store(true, std::memory_order_release);
        if (meas.valid) meas_stale.store(true, std::memory_order_release);
    }
    return "";
}

}  // namespace

std::string manual_cal_shift_lags(const std::vector<double>& samples, double ppm, std::string& msg,
                                  std::string& fields) {
    for (size_t i = 0; i < samples.size(); i++) {
        if (!std::isfinite(samples[i])) return "samples must be numbers";
        if (static_cast<int>(i) == REF_CHANNEL && samples[i] != 0.0)
            return "samples[" + std::to_string(REF_CHANNEL) + "] must be 0 (the reference channel)";
        if (std::abs(samples[i]) > LAG_SHIFT_MAX_SAMPLES)
            return "each shift must be within +-" + std::to_string(static_cast<int>(LAG_SHIFT_MAX_SAMPLES)) + " samples";
    }
    if (!std::isfinite(ppm) || ppm <= 0) return "ppm must be a positive number";
    std::lock_guard<std::mutex> lk(manual_mutex);
    if (const std::string r = shift_refusal_locked(); !r.empty()) return r;
    const std::string why = shift_locked(samples, ppm, fields);
    if (why.empty()) msg = "lag shift started";
    return why;
}

std::string manual_cal_scramble_lags(double max_samples, double ppm, std::string& msg, std::string& fields) {
    if (!std::isfinite(max_samples) || max_samples <= 0 || max_samples > LAG_SHIFT_MAX_SAMPLES)
        return "max_samples must be above 0 and at most " + std::to_string(static_cast<int>(LAG_SHIFT_MAX_SAMPLES));
    if (!std::isfinite(ppm) || ppm < 0) return "ppm must be a positive number";
    std::lock_guard<std::mutex> lk(manual_mutex);
    if (const std::string r = shift_refusal_locked(); !r.empty()) return r;
    // Every non-reference channel to a lag uniform in +-max_samples around
    // its last sample sync (what earlier shifts moved is taken off: pressing
    // it again never piles up), at least a quarter of it either way and at
    // least a quarter of it from where it is now, in 0.1 samples
    static std::mt19937 rng{std::random_device{}()};
    std::uniform_real_distribution<double> mag(max_samples / 4, max_samples);
    std::bernoulli_distribution neg(0.5);
    const int n = active_channels();
    std::vector<double> s(static_cast<size_t>(std::max(n, 0)), 0.0), to = s;
    const std::vector<double> at = lag_shift_since_sync(n);
    double longest = 0;
    for (int i = 0; i < n; i++) {
        if (i == REF_CHANNEL) continue;
        const size_t k = static_cast<size_t>(i);
        for (int tries = 0; tries < 50; tries++) {
            double m = std::round(mag(rng) * 10.0) / 10.0;
            if (m < max_samples / 4) m = std::ceil(max_samples / 4 * 10.0) / 10.0;
            if (m > max_samples) m = std::floor(max_samples * 10.0) / 10.0;
            if (m <= 0) m = max_samples;
            to[k] = neg(rng) ? -m : m;
            s[k] = to[k] - at[k];
            if (std::abs(s[k]) >= max_samples / 4) break;
        }
        longest = std::max(longest, std::abs(s[k]));
    }
    if (ppm == 0)
        ppm = std::clamp(longest / LAG_SHIFT_AUTO_SECONDS / (SAMPLE_RATE * 1e-6), LAG_SHIFT_DEFAULT_PPM, LAG_SHIFT_AUTO_MAX_PPM);
    const std::string why = shift_locked(s, ppm, fields);
    if (!why.empty()) return why;
    // "lags": where each channel ends, samples from its last sync
    fields += ",\"lags\":[";
    for (int i = 0; i < n; i++) {
        char b[32];
        std::snprintf(b, sizeof(b), "%s%.1f", i ? "," : "", to[static_cast<size_t>(i)]);
        fields += b;
    }
    fields += "]";
    msg = "lags scrambled";
    return "";
}

std::string manual_cal_cancel_lag_shift(std::string& msg) {
    if (generic_rtlsdr())
        return "no calibration with generic RTL-SDRs - they run as independent receivers (coherent mode needs a KrakenSDR / KerberosSDR)";
    msg = lag_shift_cancel("cancel_lag_shift") ? "lag shift cancelled (the part moved so far stays)"
                                               : "no lag shift running";
    return "";
}

void manual_cal_tick() {
    // A lag shift outside what allows one (belt and braces: the mode change,
    // the scanner start and the calibration mode change cancel it themselves)
    if (lag_shift_active()) {
        if (!manual_cal_only()) lag_shift_cancel("calibration mode changed");
        else if (operating_mode.load() != OperatingMode::COHERENT) lag_shift_cancel("coherent mode was left");
        else if (discrete_scanner.enabled.load()) lag_shift_cancel("a discrete scan started");
    }
    if (manual_step_running() == ManualStep::NONE) return;
    std::lock_guard<std::mutex> lk(manual_mutex);
    if (run.step == ManualStep::NONE) return;
    const double t = secs_since(run.started);
    if (!manual_calibration_mode()) { finish_step_locked("cancelled", "calibration mode changed"); return; }
    if (operating_mode.load() != OperatingMode::COHERENT) { finish_step_locked("cancelled", "coherent mode was left"); return; }
    if (discrete_scanner.enabled.load()) { finish_step_locked("cancelled", "a discrete scan started"); return; }
    if (fail_posted.load(std::memory_order_acquire)) {
        std::string why;
        {
            std::lock_guard<std::mutex> fl(fail_mutex);
            why = pending_fail;
        }
        finish_step_locked("failed", why);
        return;
    }
    const bool lag_stage = run.step == ManualStep::LAG ||
        (run.step == ManualStep::FULL && get_phase_compensation_state() == PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
    if (lag_stage) {
        if (const int ch = first_no_peak_channel(); ch >= 0) {
            l1_keep_pairing.store(false, std::memory_order_release);   // the next flush re-pairs
            finish_step_locked("failed", "no correlation peak on channel " + std::to_string(ch) +
                               " (the streams are more than a packet apart: run the full step - its flush re-pairs them - or restart heimdall)");
            return;
        }
    }
    char tbuf[64];
    if (run.step == ManualStep::LAG) {
        if (all_lags_converged()) {
            std::snprintf(tbuf, sizeof(tbuf), "every channel's lag converged in %.1f s", t);
            const bool stale = manual_cal_stale.load(std::memory_order_acquire);
            finish_step_locked("done", std::string(tbuf) + (stale ? "; the applied phase correction is stale - run the phase step" : ""));
        } else if (t > LAG_STEP_TIMEOUT_S) {
            int bad = -1;
            all_lags_converged(&bad);
            finish_step_locked("failed", "timeout: channel " + std::to_string(bad) + "'s lag did not converge");
        }
        return;
    }
    const auto st = get_phase_compensation_state();
    if (st == PhaseCompensatorState::CONVERGED && all_lags_converged()) {
        std::snprintf(tbuf, sizeof(tbuf), "converged in %.1f s", t);
        if (run.step == ManualStep::MEASURE)
            std::snprintf(tbuf, sizeof(tbuf), "phases measured in %.1f s, not applied", t);
        finish_step_locked("done", std::string(tbuf) + (per_bin_cal.ready.load() ? " (with the per-bin EQ)" : ""));
        return;
    }
    if (t > (run.step == ManualStep::PHASE || run.step == ManualStep::MEASURE ? PHASE_STEP_TIMEOUT_S : FULL_STEP_TIMEOUT_S))
        finish_step_locked("failed", "timeout");
}

void manual_enter_uncalibrated(const char* reason, bool park_noise_fft) {
    std::lock_guard<std::mutex> lk(manual_mutex);
    lag_shift_cancel(reason);
    l1_keep_pairing.store(false, std::memory_order_release);   // the flush below re-pairs the streams
    const bool kerb = kerberos_manual_cal_only();
    const bool park = kerb || park_noise_fft;
    if (run.step != ManualStep::NONE) finish_step_locked("failed", std::string(reason) + " - the step was stopped");
    if (park) set_bias_tee_all_devices(false, devices);
    // Parked, not calibrating: the steady-state L2-raw cushion (C5). The boot
    // value is the tight calibration cap, which otherwise stayed for the whole
    // uncalibrated run.
    l2_raw_cap.store(L2_RAW_MAX, std::memory_order_relaxed);

    reset_lag_compensation_all_channels();  // lag -> MEASURING, registers zeroed, L1/L2 flush
    set_initial_complete(false);
    if (phase_compensation) {
        std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
        reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
    }
    if (park) {
        // With plain --kerberos the FFT off is what idles the machines (no
        // gates there); manual mode's gates idle them with the FFT on too
        std::lock_guard<std::mutex> fl(fft_control.control_mutex);
        fft_control.fft_enabled = false;
        fft_control.auto_disabled = true;
        fft_control.user_override = false;
    }
    manual_cal_stale.store(false, std::memory_order_release);
    if (meas.valid) meas_stale.store(true, std::memory_order_release);
    if (std::string(reason) != "startup") {
        event.what = reason;
        event.at = Clock::now();
        event.count++;
    }
    if (kerb)
        std::cerr << "KerberosSDR: UNCALIBRATED (" << reason
                  << "). Disconnect all antennas, then press Recalibrate in the web UI." << std::endl;
    else
        std::cerr << "Manual calibration: UNCALIBRATED (" << reason
                  << "). Run the lag and phase steps (or the full step) when wanted." << std::endl;
}

std::string manual_cal_status_fields() {
    std::string s;
    s.reserve(1024);
    const bool manual = manual_cal_only();
    s += ",\"calibration_mode\":\"";
    s += manual ? "manual" : "auto";
    s += "\"";
    // the noise source as switched now, and the phase machine's state (the
    // 8091 header's low byte)
    s += ",\"noise_source\":";
    s += bias_tee_enabled.load(std::memory_order_acquire) ? "true" : "false";
    {
        const auto ps = get_phase_compensation_state();
        s += ",\"phase_state\":" + std::to_string(ps ? static_cast<int>(*ps) : 0);
    }

    // what the commands may do here: the steps, the noise switch, apply / clear
    const bool steps = manual_calibration_mode();
    // copied under the mutex, built after
    ManualStep st;
    double step_s = 0;
    LastResult l;
    Event ev;
    bool m_valid, m_eq, m_applied;
    int m_ch;
    std::array<Complex, NUM_DEVICES> m_ph{};
    {
        std::lock_guard<std::mutex> lk(manual_mutex);
        st = run.step;
        if (st != ManualStep::NONE) step_s = secs_since(run.started);
        l = last;
        ev = event;
        m_valid = meas.valid;
        m_eq = meas.eq;
        m_applied = meas_applied;
        m_ch = meas.channels;
        m_ph = meas.phasor;
    }
    const auto ph = get_phase_compensation_state();
    const bool lag_ok = all_lags_converged();
    const bool phase_ok = ph == PhaseCompensatorState::CONVERGED;
    const bool eq_ok = per_bin_cal.enabled.load(std::memory_order_relaxed) && per_bin_cal.ready.load(std::memory_order_acquire);
    const char* stage = "";
    if (st == ManualStep::LAG || (st == ManualStep::FULL && ph == PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION))
        stage = "lag";
    else if (st != ManualStep::NONE)
        stage = ph == PhaseCompensatorState::MEASURING_PER_BIN ? "per_bin"
              : ph == PhaseCompensatorState::VERIFYING_CONVERGENCE ? "verify" : "phase";

    char buf[160];
    s += ",\"manual_calibration\":{\"steps_available\":";
    s += steps ? "true" : "false";
    s += ",\"state\":\"";
    s += manual ? manual_calibration_state() : (phase_ok ? "calibrated" : "calibrating");
    s += "\",\"stages\":{\"lag\":";
    s += lag_ok ? "true" : "false";
    s += ",\"phase\":";
    s += phase_ok ? "true" : "false";
    s += ",\"eq\":";
    s += eq_ok ? "true" : "false";
    s += "},\"stale\":";
    s += (manual && manual_cal_stale.load(std::memory_order_acquire)) ? "true" : "false";
    s += ",\"step\":\"";
    s += manual_step_name(st);
    s += "\",\"stage\":\"";
    s += stage;
    std::snprintf(buf, sizeof(buf), "\",\"step_s\":%.1f", step_s);
    s += buf;
    s += ",\"last\":{\"step\":\"";
    s += manual_step_name(l.step);
    s += "\",\"result\":\"" + json_text(l.result) + "\",\"message\":\"" + json_text(l.message) + "\"";
    std::snprintf(buf, sizeof(buf), ",\"s_ago\":%.1f}", l.result == "none" ? 0.0 : secs_since(l.at));
    s += buf;
    s += ",\"measurement\":{\"available\":";
    s += m_valid ? "true" : "false";
    s += ",\"stale\":";
    s += (m_valid && meas_stale.load(std::memory_order_acquire)) ? "true" : "false";
    s += ",\"applied\":";   // the correction on the stream is this measurement
    s += (m_valid && m_applied && phase_ok) ? "true" : "false";
    s += ",\"eq\":";
    s += (m_valid && m_eq) ? "true" : "false";
    s += ",\"channels\":[";
    if (m_valid) {
        for (int i = 0; i < m_ch && i < NUM_DEVICES; i++) {
            const Complex c = m_ph[i];
            std::snprintf(buf, sizeof(buf), "%s{\"amp_db\":%.2f,\"phase_deg\":%.2f}", i ? "," : "",
                          20.0f * std::log10(std::max(std::abs(c), 1e-6f)),
                          std::arg(c) * 180.0f / static_cast<float>(M_PI));
            s += buf;
        }
    }
    s += "]}";
    s += ",\"event\":{\"what\":\"" + json_text(ev.what) + "\"";
    std::snprintf(buf, sizeof(buf), ",\"count\":%u,\"s_ago\":%.1f}}", ev.count, ev.count ? secs_since(ev.at) : 0.0);
    s += buf;

    // Per channel: the live lag (samples; with the FFT graphs off the lag
    // monitor's reading - manual calibration, coherent mode, the noise source
    // on, 5 a second - else null), the lag machine's state, the live measured phase / gain vs
    // the reference (null unless this set's phases are a measurement)
    const int n = active_channels();
    std::string lags = ",\"channel_lag\":[", states = ",\"channel_lag_state\":[", live = ",\"channel_measured\":[";
    {
        std::lock_guard<std::mutex> dl(correlation_result.data_mutex);
        const bool fresh = correlation_result.data_ready;
        const bool measured = correlation_result.phases_measured;
        const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count();
        const bool monitored = !fresh && manual && bias_tee_enabled.load(std::memory_order_acquire) &&
                               correlation_result.monitor_ns > 0 &&
                               now_ns - correlation_result.monitor_ns < 1000000000LL;
        const auto& lag_map = monitored ? correlation_result.monitor_lags : correlation_result.lags;
        for (int i = 0; i < n; i++) {
            if (i) { lags += ","; live += ","; }
            auto it = lag_map.find(i);
            if ((fresh || monitored) && it != lag_map.end() && std::isfinite(it->second)) {
                std::snprintf(buf, sizeof(buf), "%.3f", it->second);
                lags += buf;
            } else {
                lags += "null";
            }
            auto pi = correlation_result.phases.find(i);
            auto ai = correlation_result.amplitudes.find(i);
            if (fresh && measured && pi != correlation_result.phases.end() && ai != correlation_result.amplitudes.end() &&
                std::isfinite(pi->second) && std::isfinite(ai->second) && ai->second > 0.0f) {
                std::snprintf(buf, sizeof(buf), "{\"amp_db\":%.2f,\"phase_deg\":%.2f}",
                              -20.0f * std::log10(ai->second), pi->second);
                live += buf;
            } else {
                live += "null";
            }
        }
    }
    for (int i = 0; i < n; i++) {
        if (i) states += ",";
        if (i == REF_CHANNEL || !devices[i]) { states += "\"ref\""; continue; }
        LagCompensatorState ls;
        {
            std::lock_guard<std::mutex> cl(devices[i]->compensation_mutex);
            ls = devices[i]->compensation.state;
        }
        states += ls == LagCompensatorState::CONVERGED ? "\"converged\"" : ls == LagCompensatorState::SERVOING ? "\"servoing\"" : "\"measuring\"";
    }
    s += lags + "]" + states + "]" + live + "]";
    s += lag_shift_status_fields();
    return s;
}
