#include "compensation.hpp"
#include "fft_plan.hpp"
#include "per_bin_wls.hpp"
#include "manual_calibration.hpp"
#include "lag_shift.hpp"
#include <iomanip>
#include <sstream>
#include "../sdr/sdr_device.hpp"
#include "../sdr/sdr_pipeline.hpp"
#include "../sdr/sdr_init.hpp"
#include "../sdr/pipeline_control.hpp"
#include "../core/config.hpp"
#include <algorithm>
#include <iostream>
#include <thread>
#include <cmath>
#include <vector>
#include <array>
#include <complex>
#include <cstdio>

// Forward declarations for functions defined elsewhere
extern void clear_l2_buffer();
extern void clear_l1_buffer();

// ---- Optional per-bin phase calibration (frequency-dependent equalizer) ----

// Finish phase calibration: mark CONVERGED, flag devices calibration-complete,
// turn off the noise-source bias-tee, and auto-disable FFT. Assumes the caller
// holds phase_compensation->state_mutex.
static void complete_phase_calibration_locked() {
    phase_compensation->state = PhaseCompensatorState::CONVERGED;
    phase_compensation->per_bin_measured = true;
    // Clears any in-flight coherence recovery: reconvergence ends the recal that
    // a coherence event armed (harmless no-op for normal startup/settings recal,
    // where the flag is already false).
    recovery_in_progress.store(false, std::memory_order_release);
    std::cout << "Phase: CONVERGED!" << std::endl;

    for (const auto& device : devices) {
        if (device) device->compensation.initial_calibration_complete = true;
    }

    // C5: calibration done - restore the wide L2-raw cap for the steady-state cushion.
    l2_raw_cap.store(L2_RAW_MAX, std::memory_order_relaxed);

    // A fresh convergence supersedes any stale-calibration flag (manual calibration).
    manual_cal_stale.store(false, std::memory_order_release);

    // A manual step (phase / full) restores the noise source and the FFT
    // graphs to what the user had before it, when it ends (manual_cal_tick)
    if (manual_step_owns_phase()) {
        std::cout << "Phase: manual step - noise source and FFT left to the step" << std::endl;
        return;
    }

    set_bias_tee_all_devices(false, devices);

    std::lock_guard<std::mutex> fft_lock(fft_control.control_mutex);
    fft_control.fft_enabled = false;
    fft_control.auto_disabled = true;
    fft_control.user_override = false;
    std::cout << "Phase: FFT auto-disabled after calibration complete" << std::endl;
}

// Decide what happens once the scalar phase compensation has converged: if
// per-bin mode is on and we have not yet built the equalizer this calibration
// cycle, enter the per-bin measurement window (noise source + FFT stay on);
// otherwise finish. Assumes phase_compensation->state_mutex is held.
static void proceed_after_scalar_convergence_locked() {
    if (per_bin_cal.enabled.load(std::memory_order_relaxed) && !phase_compensation->per_bin_measured) {
        per_bin_cal.ready.store(false, std::memory_order_release);  // don't apply a stale FIR while measuring
        per_bin_cal.begin_measurement(active_num_elements.load(), CORRELATION_SIZE);
        phase_compensation->per_bin_start = std::chrono::steady_clock::now();
        phase_compensation->state = PhaseCompensatorState::MEASURING_PER_BIN;
        std::cout << "Phase: scalar converged; measuring per-bin equalizer ("
                  << PerBinCalibration::REQUIRED_SNAPSHOTS << " snapshots)..." << std::endl;
    } else {
        complete_phase_calibration_locked();
    }
}

// Build the equalizing FIRs from the accumulated per-bin cross-spectra: the
// least-squares design (per_bin_wls.cpp), FIR_LEN taps per channel fitted over
// |f| <= FIT_BAND, CH0 a delta at DELAY (the conversion runs it as a plain
// delay). Runs once, on a lag-compensation thread, after the measurement window
// completes (single reader; the correlation thread has stopped writing). Writes
// `out` only - the caller publishes it (PerBinCalibration::publish, under
// state_mutex after verifying no recalibration intervened) and
// re-measures the band-average phase on the equalized stream (fold_after_eq).
// The logged band-average phase per channel is the fit's own (pairwise)
// prediction of how far the EQ moves it; the eigenvector reading moved by
// more (the clipped noise source), hence the fold. Returns false when the
// design refuses (logged with the reason; e.g. too few frequency groups above
// the gate): the calibration then finishes without the EQ.
static bool design_per_bin_equalizers(PerBinCalibration::Taps& out) {
    constexpr int L = PerBinCalibration::FIR_LEN;
    const int nch = std::min(per_bin_cal.num_channels, static_cast<int>(devices.size()));
    if (nch <= 0 || per_bin_cal.num_bins != CORRELATION_SIZE) return false;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::vector<std::complex<double>>> taps;
    PerBinWlsInfo info;
    const bool ok = design_per_bin_wls(per_bin_cal.cross_acc, per_bin_cal.ref_power, nch, L,
                                       PerBinCalibration::FIT_BAND, taps, &info);
    const long long us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (ok) {
        for (int ch = 0; ch < nch && ch < NUM_DEVICES; ch++) {
            auto& dev = devices[ch];
            if (!dev) continue;
            std::complex<double> dc(0.0, 0.0);
            for (int n = 0; n < L; n++) {
                out[ch][n] = Complex(static_cast<float>(taps[ch][n].real()), static_cast<float>(taps[ch][n].imag()));
                dc += taps[ch][n];
            }
            const double off = ch < static_cast<int>(info.band_phase_deg.size()) ? info.band_phase_deg[ch] : 0.0;
            // own format: std::cout keeps the startup banner's fixed + setprecision(1)
            std::ostringstream line;
            line << std::setprecision(4);
            if (ch == REF_CHANNEL)
                line << "Per-bin EQ ch" << ch << ": reference (delay " << PerBinCalibration::DELAY << ")";
            else
                line << "Per-bin EQ ch" << ch << ": designed (" << L << " taps, DC mag " << std::abs(dc)
                     << ", band-average phase " << off << " deg)";
            std::cout << line.str() << std::endl;
        }
    }
    std::ostringstream line;
    line << std::setprecision(4) << "Per-bin EQ design: " << L << " taps to " << PerBinCalibration::FIT_BAND
         << " fs, groups usable " << info.usable << "/128, in-band " << info.inband_usable << "/" << info.inband
         << ", " << per_bin_cal.snapshots.load(std::memory_order_acquire) << " snapshots, " << us << " us"
         << (ok ? "" : std::string(" - REFUSED: ") + info.why);
    std::cout << line.str() << std::endl;
    return ok;
}

void apply_phase_compensation_once(const std::map<int, float>& measured_phases) {
    if (!phase_compensation) return;

    // Skip phase compensation outside coherent mode (wideband scan / independent)
    if (operating_mode.load() != OperatingMode::COHERENT) return;

    std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
    if (phase_compensation->compensation_applied) return;

    // Noise-source settle gate. Ignore readings (and restart the accumulation streak)
    // until NOISE_SETTLE_MS after the noise source was engaged, so the pre-noise samples
    // in the USB ring and the noise-source turn-on transient cannot bias the calibration.
    // Anchored to NOISE-ON (noise_on_ns): a retune just switched the noise on so the gate
    // waits; startup / post-recovery has the noise already settled so the gate is already
    // open and adds no wait. Stamped once per noise-on, so it opens after at most
    // NOISE_SETTLE_MS and cannot stall the machine.
    const long long since_noise_on_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() -
        phase_compensation->noise_on_ns.load(std::memory_order_relaxed);
    if (since_noise_on_ns < static_cast<long long>(PhaseCompensationData::NOISE_SETTLE_MS) * 1000000LL) {
        phase_compensation->stable_nonzero_count = 0;
        return;
    }

    // PHASE-ONLY calibration: the correction is a unit phasor per channel, no
    // gain. Introduced while the IF VGA was under the RTL2832 AGC, when a
    // dongle's gain hunted by up to ~2.5 dB between snapshots and a gain
    // correction averaged from a few snapshots locked in up to ~1.6 dB of error
    // (measured 2026-09-29). With the VGA now fixed (config.h) the gains are
    // stable to ~0.1 dB, but the noise source clips ~13% of samples at that
    // step and compresses the tuner front end, so it measures saturation levels,
    // not small-signal gain: re-tested 2026-09-30, its gain estimate moved
    // 0.7-1.0 dB between VGA steps 8 and 0 and disagreed with the receiver
    // noise-floor ratio by up to 2.4 dB. Gain correction therefore stays off.
    // Gain is still measured and shown (web "Amp" column).
    //
    // Every reading counts, including one where all phases are already within
    // +-1 deg. A former "some phase > 1 deg" gate (it kept placeholder zeros
    // out, now done by phases_measured in the caller) wedged the machine with
    // the noise source on whenever the array was already nearly in phase.

    // Increment 4: snapshot averaging. The eigen solve is single-shot per set; instead
    // of waiting N readings then applying only the LATEST (noisy) one, average the last
    // N independent post-settle snapshots as unit phasors (circular-mean phase) and
    // apply the average. ~sqrt(N) cleaner first estimate -> VERIFYING passes first try
    // (no apply->verify retry tail), which is what makes the reduced
    // required_stable_readings safe. Tied to stable_nonzero_count: a fresh streak
    // (count == 0, e.g. just reset by the settle gate, a zero reading, or
    // handle_settings_change) restarts the average.
    if (phase_compensation->stable_nonzero_count == 0) {
        phase_compensation->phase_accum.fill(Complex(0.0f, 0.0f));
        phase_compensation->phase_accum_count = 0;
    }
    for (const auto& [channel, phase] : measured_phases) {
        if (channel == REF_CHANNEL || channel < 0 || channel >= NUM_DEVICES) continue;
        const float phase_radians = phase * static_cast<float>(M_PI) / 180.0f;
        phase_compensation->phase_accum[channel] += Complex(std::cos(-phase_radians), std::sin(-phase_radians));
    }
    phase_compensation->phase_accum_count++;
    phase_compensation->stable_nonzero_count++;

    if (phase_compensation->stable_nonzero_count < phase_compensation->required_stable_readings) return;

    const int n = std::max(1, phase_compensation->phase_accum_count);
    std::cout << "Phase: Applying compensation (avg of " << n << " snapshots) [";
    bool first = true;
    for (const auto& kv : measured_phases) {
        const int channel = kv.first;
        if (channel == REF_CHANNEL || channel < 0 || channel >= NUM_DEVICES) continue;

        // Circular-mean direction over the window, renormalized to a unit phasor.
        Complex dir = phase_compensation->phase_accum[channel];
        const float mag = std::abs(dir);
        dir = (mag > 1e-6f) ? dir / mag : Complex(1.0f, 0.0f);

        // Lock-free atomic store (cold path). comp = exp(-j*phase): phase only.
        phase_compensation->compensation_vector.store(channel, dir);

        if (!first) std::cout << ", ";
        const float meas_deg = -std::arg(dir) * 180.0f / static_cast<float>(M_PI);
        std::cout << "Ch" << channel << ":" << meas_deg << "°";
        first = false;
    }
    std::cout << "]" << std::endl;

    clear_l2_buffer();
    phase_compensation->compensation_applied = true;
    // Increment 1: drop the APPLYING_COMPENSATION pass-through. It performed no
    // measurement - it only burned one driver tick flipping itself to VERIFYING.
    // clear_l2_buffer() above (which also flushes L2-raw) plus the data_sequence gate
    // already ensure VERIFYING's first reading is post-compensation data.
    phase_compensation->state = PhaseCompensatorState::VERIFYING_CONVERGENCE;
    phase_compensation->checks_since_compensation = 0;
}

bool check_phase_convergence(const std::map<int, float>& current_phases) {
    if (!phase_compensation) return false;

    // Skip phase compensation outside coherent mode (wideband scan / independent)
    if (operating_mode.load() != OperatingMode::COHERENT) {
        return false;
    }

    std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
    phase_compensation->checks_since_compensation++;

    // After the per-bin EQ was published: fold the band-average phase of the
    // equalized stream into the compensation vector first (fold_after_eq)
    if (phase_compensation->fold_after_eq) {
        if (phase_compensation->fold_readings++ < 0) return false;   // may predate the EQ
        for (const auto& [channel, phase] : current_phases) {
            if (channel == REF_CHANNEL || channel < 0 || channel >= NUM_DEVICES) continue;
            const float r = phase * static_cast<float>(M_PI) / 180.0f;
            phase_compensation->fold_accum[channel] += Complex(std::cos(-r), std::sin(-r));
        }
        if (phase_compensation->fold_readings < PhaseCompensationData::FOLD_READINGS) return false;
        std::ostringstream line;   // own format: std::cout keeps the banner's setprecision(1)
        line << std::setprecision(3) << "Phase: band-average phase of the equalized stream folded in (avg of "
             << PhaseCompensationData::FOLD_READINGS << ") [";
        bool first = true;
        for (const auto& [channel, phase] : current_phases) {
            if (channel == REF_CHANNEL || channel < 0 || channel >= NUM_DEVICES) continue;
            Complex dir = phase_compensation->fold_accum[channel];
            const float mag = std::abs(dir);
            dir = (mag > 1e-6f) ? dir / mag : Complex(1.0f, 0.0f);
            phase_compensation->compensation_vector.store(channel, phase_compensation->compensation_vector.load(channel) * dir);
            line << (first ? "" : ", ") << "Ch" << channel << ":" << -std::arg(dir) * 180.0f / static_cast<float>(M_PI) << " deg";
            first = false;
        }
        std::cout << line.str() << "]" << std::endl;
        phase_compensation->fold_after_eq = false;
        phase_compensation->checks_since_compensation = 0;
        phase_compensation->convergence_count = 0;
        clear_l2_buffer();
        return false;
    }

    float max_phase_error = 0.0f;
    bool all_converged = std::all_of(current_phases.begin(), current_phases.end(),
        [&max_phase_error](const auto& pair) {
            if (pair.first == REF_CHANNEL) return true;
            float abs_phase = std::abs(pair.second);
            max_phase_error = std::max(max_phase_error, abs_phase);
            return abs_phase <= phase_compensation->convergence_threshold_degrees;
        });

    // Phase only: gain is not corrected (see apply_phase_compensation_once), so
    // there is no gain residual to converge.

    if (all_converged) {
        phase_compensation->convergence_count++;
        if (phase_compensation->convergence_count >= phase_compensation->required_convergence_readings) {
            // Either finish, or (per-bin mode) enter the equalizer measurement window.
            proceed_after_scalar_convergence_locked();
            return true;
        }
    } else {
        phase_compensation->convergence_count = 0;
        
        if (phase_compensation->checks_since_compensation >= phase_compensation->max_checks_before_recompensate) {
            phase_compensation->failed_convergence_attempts++;
            
            if (phase_compensation->failed_convergence_attempts < phase_compensation->max_convergence_attempts) {
                std::cout << "Phase: Applying additional compensation" << std::endl;

                for (const auto& [channel, phase] : current_phases) {
                    if (channel != REF_CHANNEL) {
                        float phase_radians = phase * M_PI / 180.0f;
                        // Unit phasor: phase-only, like the first apply
                        Complex additional_comp(std::cos(-phase_radians), std::sin(-phase_radians));
                        // Read-modify-write for atomic compensation vector
                        auto current = phase_compensation->compensation_vector.load(channel);
                        phase_compensation->compensation_vector.store(channel, current * additional_comp);
                    }
                }
                
                phase_compensation->checks_since_compensation = 0;
                phase_compensation->convergence_count = 0;
                // Reduce buffer clearing to allow continuous refinement
                clear_l2_buffer();
            } else {
                // Max attempts reached: finish (or measure per-bin equalizer first).
                std::cout << "Phase: max convergence attempts reached" << std::endl;
                proceed_after_scalar_convergence_locked();
            }
        }
    }
    
    return false;
}

std::optional<PhaseCompensatorState> get_phase_compensation_state() {
    if (!phase_compensation) return std::nullopt;
    std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
    return phase_compensation->state;
}

std::optional<PhaseCompensatorState> get_phase_compensation_state_nonblocking() {
    static std::atomic<int> last{static_cast<int>(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION)};
    if (!phase_compensation) return std::nullopt;
    std::unique_lock<std::mutex> lock(phase_compensation->state_mutex, std::try_to_lock);
    if (lock.owns_lock()) last.store(static_cast<int>(phase_compensation->state), std::memory_order_relaxed);
    return static_cast<PhaseCompensatorState>(last.load(std::memory_order_relaxed));
}

void reset_phase_state_locked(PhaseCompensatorState state) {
    phase_compensation->state = state;
    // Any reset ends a retune cooldown (begin_retune_cooldown re-arms it after
    // resetting). A coherence recovery that interrupted one used to leave the
    // flag set, so the status reported "cooldown" indefinitely.
    phase_compensation->cooldown_active = false;
    phase_compensation->compensation_applied = false;
    phase_compensation->convergence_count = 0;
    phase_compensation->stable_nonzero_count = 0;
    phase_compensation->failed_convergence_attempts = 0;
    phase_compensation->checks_since_compensation = 0;
    // The per-bin equalizer must be re-measured; stop applying any stale FIR
    // immediately. Clearing ready under state_mutex (the same lock the design
    // uses to publish) makes the recal-vs-design race safe.
    phase_compensation->per_bin_measured = false;
    phase_compensation->fold_after_eq = false;
    per_bin_cal.ready.store(false, std::memory_order_release);
    // Identity for every channel. The reference entry is never written (apply
    // and verify skip REF_CHANNEL), so this is equivalent to resetting only the
    // non-reference entries.
    for (int i = 0; i < NUM_DEVICES; ++i) {
        phase_compensation->compensation_vector.store(i, Complex(1.0f, 0.0f));
    }
}

std::atomic<bool> scanner_cal_deferred{false};

// The calibration hold's end (steady_clock ns, 0 = not held) - see compensation.hpp
static std::atomic<int64_t> calibration_hold_until_ns{0};

static int64_t steady_ns_now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool calibration_held() {
    return steady_ns_now() < calibration_hold_until_ns.load(std::memory_order_acquire);
}

void set_calibration_hold(int hold_ms) {
    const bool was = calibration_held();
    if (hold_ms > 0) {
        hold_ms = std::min(hold_ms, 30000);
        calibration_hold_until_ns.store(steady_ns_now() + static_cast<int64_t>(hold_ms) * 1000000,
                                        std::memory_order_release);
        if (!was) std::cout << "Calibration hold: retunes don't recalibrate (lease " << hold_ms << " ms)" << std::endl;
        return;
    }
    calibration_hold_until_ns.store(0, std::memory_order_release);
    if (!was || !phase_compensation) return;   // no hold in effect: an ordinary cooldown runs its course
    std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
    // a cooldown waiting for the hold: expired now - the lag driver starts the
    // calibration on its next tick
    if (phase_compensation->state == PhaseCompensatorState::WAITING_FOR_STABILITY &&
        phase_compensation->cooldown_active) {
        phase_compensation->last_frequency_change =
            std::chrono::steady_clock::now() -
            std::chrono::milliseconds(phase_compensation->stability_delay_override_ms.load());
        std::cout << "Calibration hold released: calibrating now" << std::endl;
    } else if (was) {
        std::cout << "Calibration hold released" << std::endl;
    }
}

void recovery_settings_changed_locked(const char* what) {
    // (a manual phase / full step is a calibration in progress too)
    if (!recovery_in_progress.load(std::memory_order_acquire) && !manual_step_owns_phase()) return;
    const auto st = phase_compensation->state;
    if (st == PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION ||
        st == PhaseCompensatorState::CONVERGED) {
        std::cout << what << " during a full recalibration - covered by it" << std::endl;
        return;
    }
    reset_phase_state_locked(PhaseCompensatorState::MEASURING_INITIAL_PHASE);
    phase_compensation->noise_on_ns.store(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count(),
        std::memory_order_relaxed);
    clear_l2_buffer();  // state -> l2 flush: same order as check_phase_convergence
    std::cerr << what << " during recalibration - phase measurement restarted at the new settings" << std::endl;
}

void recovery_settings_changed(const char* what) {
    if (!phase_compensation ||
        (!recovery_in_progress.load(std::memory_order_acquire) && !manual_step_owns_phase())) return;
    std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
    recovery_settings_changed_locked(what);
}

std::string cal_check_json() {
    static const char* const results[] = {"none", "ok", "drifted", "no_verdict"};
    const int r = std::clamp(last_cal_check_result.load(std::memory_order_relaxed), 0, 3);
    char nums[96];
    std::snprintf(nums, sizeof(nums), ",\"lag\":%.3f,\"phase\":%.2f",
                  last_cal_check_lag.load(std::memory_order_relaxed),
                  last_cal_check_phase.load(std::memory_order_relaxed));
    return std::string("{\"result\":\"") + results[r] + "\"" + nums + ",\"running\":" +
           ((cal_check_running.load() || calibration_check_requested.load()) ? "true" : "false") + "}";
}

void begin_retune_cooldown(const char* what) {
    // Manual calibration (--kerberos, manual mode): no automatic
    // recalibration after a settings change (--kerberos: the noise couples
    // into the connected antennas). Keep the old compensation applied -
    // approximately valid nearby - and mark it STALE for the UIs. Owned here
    // so EVERY caller (frequency, gain, mixer side, antenna ring) gets it;
    // gain/side/ring used to run the cooldown, wiping the manual calibration
    // and parking the machine in WAITING_FOR_STABILITY for good.
    if (manual_cal_only()) {
        lag_shift_cancel(what);   // a lag shift running: its registers back to 0
        manual_cal_note_settings_changed();
        if (get_phase_compensation_state() == PhaseCompensatorState::CONVERGED) {
            manual_cal_stale.store(true, std::memory_order_release);
            if (kerberos_manual_cal_only())
                std::cerr << "KerberosSDR: " << what << " - calibration is STALE. "
                             "Disconnect antennas and press Recalibrate." << std::endl;
            else
                std::cerr << "Manual calibration: " << what << " - calibration is STALE "
                             "(run the phase step or the full step)" << std::endl;
        }
        recovery_settings_changed(what);  // a manual recal / step running: restart its phase stage
        return;
    }

    // Wideband scan has no lag/phase calibration (the tuners sit on different
    // frequencies), and leaving the scan recalibrates from scratch. A cooldown
    // started here would expire into handle_settings_change() and switch the
    // noise source on for a calibration that can't run until the scan ends.
    if (operating_mode.load() != OperatingMode::COHERENT) return;

    // Discrete scanner hopping: a calibration can't converge across hops, and
    // the cooldown's expiry used to switch the noise source on into the
    // scanned data. Keep the current calibration applied and recalibrate once
    // the scan stops (the lag driver watches scanner_cal_deferred).
    if (discrete_scanner.enabled.load()) {
        scanner_cal_deferred.store(true, std::memory_order_release);
        std::cout << what << " during a discrete scan - recalibration deferred until the scan stops" << std::endl;
        return;
    }

    if (!phase_compensation) return;
    std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
    // Re-checked under the lock: callers test recovery_in_progress first, but
    // a recovery starting in between would otherwise have its noise source
    // switched off and its phase machine parked in WAITING_FOR_STABILITY,
    // where handle_settings_change() then refused every tick until the 120 s
    // abort. The recovery recalibrates at the new settings anyway.
    if (recovery_in_progress.load(std::memory_order_acquire)) {
        recovery_settings_changed_locked(what);
        return;
    }
#ifdef _WIN32
    // Windows: switching the already-off noise source off again (every
    // retune of a drag) cost 10 USB control transfers, ~40 ms
    if (bias_tee_enabled.load())
#endif
    set_bias_tee_all_devices(false, devices);  // state -> device_io: documented lock order
    reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_STABILITY);
    phase_compensation->last_frequency_change = std::chrono::steady_clock::now();
    phase_compensation->cooldown_active = true;
    std::cout << what << ": entering " << phase_compensation->stability_delay_override_ms.load()
              << "ms cooldown (bias tee OFF)" << std::endl;
}

void reset_lag_compensation_all_channels() {
    std::cout << "Resetting lag compensation for all channels..." << std::endl;

    for (const auto& device : devices) {
        if (device && device->index != REF_CHANNEL) {
            std::lock_guard<std::mutex> lock(device->compensation_mutex);

            // Reset the state machine (MEASURING re-engages the servo, which
            // zeroes the correction register and its own counters on entry -
            // but only when a FRESH reading reaches it). Zero a live servo
            // correction here too: a parked machine (FFT off: kerberos idle,
            // 120 s abort) never gets that reading, and the channel kept up to
            // ~357 ppm of sample-clock skew until its L1 overflowed.
            if (device->compensation.servo_counts != 0) {
                std::lock_guard<std::recursive_mutex> io(device_io_mutex);
                write_sample_clock_corr(*device, 0.0f);
                device->compensation.servo_counts = 0;
            }
            device->compensation.state = LagCompensatorState::MEASURING;
            device->compensation.zero_lag_count = 0;
            device->compensation.lag_compensation_locked = false;
            device->compensation.frac_delay = 0.0f;
            device->compensation.lag_no_peak.store(false, std::memory_order_release);
            device->compensation.reacquire_from_recal = false;

            std::cout << "Channel " << device->index << " lag compensation unlocked and reset" << std::endl;
        }
    }

    // Clear buffers to start fresh
    clear_l2_buffer();
    clear_l1_buffer();
}

// Full coherence recovery after a detected desync. This is the heavy, robust
// path: it re-engages the noise source and re-runs lag+phase calibration from
// the startup state - the only recovery guaranteed to fix an arbitrary
// full-packet slip (phase compensation cannot represent it, and a locked lag
// state will not re-measure on its own). Runs only on the watchdog thread.
void recover_coherence(bool manual) {
    lag_shift_cancel("a recalibration started");   // a running lag shift stops (registers 0)
    // Under state_mutex: begin_retune_cooldown / the periodic check's restore
    // test the flag under it and then switch the noise source off - set
    // outside it, one could pass the test just before the recovery started and
    // turn its noise off, stalling it until the 120 s abort
    if (phase_compensation) {
        std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
        recovery_in_progress.store(true, std::memory_order_release);
    } else {
        recovery_in_progress.store(true, std::memory_order_release);
    }
    const uint32_t n = coherence_event_count.load(std::memory_order_relaxed);
    std::cerr << "Coherence recovery #" << n << ": full flush + recalibration starting..." << std::endl;

    // --kerberos: an AUTOMATIC trigger (coherence loss, element-count change)
    // must never energize the noise source - with the antennas connected the
    // "calibration" would be against live signals. Flush and drop to the
    // uncalibrated idle state; the user recalibrates manually. A manual
    // trigger (FORCE_RECAL - the user confirmed the antennas are off) runs
    // the normal full recalibration below.
    // Manual calibration mode likewise for every trigger in coherent mode
    // (outside it: the flush-only path below, as in auto mode): the flush
    // re-pairs the streams (data integrity), nothing recalibrates; the user's
    // noise source and FFT graphs stay (the watchdog turns a FORCE_RECAL there
    // into the manual full step instead of calling this).
    if ((kerberos_manual_cal_only() && !manual) ||
        (manual_calibration_mode() && operating_mode.load() == OperatingMode::COHERENT)) {
        manual_enter_uncalibrated("coherence lost - streams flushed and re-paired, calibration reset");
        recovery_in_progress.store(false, std::memory_order_release);
        return;
    }

    // Flush-only path. Two cases where a full noise-source recalibration must
    // NOT run: (a) wideband scan has no lag/phase calibration; (b) active
    // coherent scanning retunes+flushes every dwell, so a recal that needs a
    // stable frequency could never converge and would leave the noise source
    // stuck on across the scan. In both, flushing restarts positional alignment,
    // which is all that is meaningful.
    // (generic RTL-SDR mode never leaves independent / wideband scan; checked
    // too so nothing there can ever reach the noise-source recalibration)
    auto needs_flush_only = []() {
        return operating_mode.load() != OperatingMode::COHERENT ||
               discrete_scanner.enabled.load() || generic_rtlsdr();
    };
    if (needs_flush_only()) {
        // No calibration will run: the noise source must not stay on through
        // the scan (a device reopen just before switches it on)
        if (bias_tee_enabled.load()) set_bias_tee_all_devices(false, devices);
        clear_l1_buffer();
        clear_l2_buffer();
        std::cerr << "Coherence recovery: wideband/scanner active - buffers flushed, no recalibration" << std::endl;
        recovery_in_progress.store(false, std::memory_order_release);
        return;
    }

    // C5: a full recal is starting - tighten the L2-raw cap so the re-running
    // lag/phase loops see fresher data; complete_phase_calibration_locked restores it.
    l2_raw_cap.store(L2_RAW_CAL_MAX, std::memory_order_relaxed);

    // 1) Noise source on - calibration needs the broadband common signal.
    set_bias_tee_all_devices(true, devices);

    // 2) Reset every channel's lag state to MEASURING and flush L1+L2. The flush
    //    is what re-aligns the device streams to within the correlation window
    //    after a full-packet slip; the lag servo then nulls the residual.
    reset_lag_compensation_all_channels();

    // 3) Clear the per-channel calibration-complete latch so the lag state
    //    machine re-runs (CONVERGED short-circuits on it) and the bias tee is
    //    allowed to switch off again once phase reconverges.
    for (const auto& device : devices) {
        if (device) {
            std::lock_guard<std::mutex> lock(device->compensation_mutex);
            device->compensation.initial_calibration_complete = false;
        }
    }

    // 4) Reset phase compensation to the startup state (identity vector, waiting
    //    for lag to complete) and drop any stale per-bin equalizer.
    if (phase_compensation) {
        std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
        reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
    }

    // Re-check the mode just before committing FFT-on. If wideband or scanning
    // started while we were resetting state (TOCTOU), abandon the recal and undo
    // the noise source so we don't fight their FFT-off / no-cal invariants. Lag
    // is left in MEASURING and phase in WAITING_FOR_LAG_COMPLETION, which matches
    // the state those transitions establish anyway.
    if (needs_flush_only()) {
        set_bias_tee_all_devices(false, devices);
        l2_raw_cap.store(L2_RAW_MAX, std::memory_order_relaxed);  // no calibration running
        std::cerr << "Coherence recovery: wideband/scanner started mid-recovery, abandoning recal" << std::endl;
        recovery_in_progress.store(false, std::memory_order_release);
        return;
    }

    // 5) Re-enable FFT - both the lag servo and phase calibration drive off it.
    {
        std::lock_guard<std::mutex> lock(fft_control.control_mutex);
        fft_control.fft_enabled = true;
        fft_control.auto_disabled = false;
        fft_control.user_override = false;
    }

    // recovery_in_progress stays TRUE here: calibration now runs asynchronously
    // over ~30-60s via the lag/phase state machines. It is cleared in
    // complete_phase_calibration_locked() once phase reconverges, so the flag
    // spans the whole recalibration for the UI alert.
    std::cerr << "Coherence recovery #" << n
              << ": recalibration armed (lag -> phase). DF output is invalid until reconverged." << std::endl;
}

// Every active dongle delivered a packet within the last STREAM_SILENT_MS.
static constexpr int64_t STREAM_SILENT_MS = 100;   // (a packet is 6.8 ms)

static bool streams_delivering() {
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int n = std::min(active_num_elements.load(), static_cast<int>(devices.size()));
    for (int i = 0; i < n; i++)
        if (devices[i] && now - devices[i]->last_arrival_ns.load(std::memory_order_acquire) >
                              STREAM_SILENT_MS * 1'000'000LL) return false;
    return true;
}

// The longest a channel has been acquiring its lag without any correlation peak
// (seconds of servoing; 0 = every acquiring channel sees one): its stream is a
// packet or more off, and no servo pulls that in. The median of the last
// NO_PEAK_RECENT readings, so neither a stale set nor one bad reading counts.
static constexpr int NO_PEAK_RECENT = 12;
static_assert(NO_PEAK_RECENT <= LAG_NO_PEAK_READINGS);

static float longest_without_peak(int* channel) {
    const auto now = std::chrono::steady_clock::now();
    const int n = std::min(active_num_elements.load(), static_cast<int>(devices.size()));
    float longest = 0.0f;
    for (int i = 0; i < n; i++) {
        if (!devices[i] || i == REF_CHANNEL) continue;
        std::lock_guard<std::mutex> lock(devices[i]->compensation_mutex);
        const auto& comp = devices[i]->compensation;
        if (comp.state != LagCompensatorState::SERVOING || comp.peak_ring_count < NO_PEAK_RECENT ||
            now - comp.acq_last_reading > std::chrono::seconds(1)) continue;   // (FFT off, noise off: no reading)
        float r[NO_PEAK_RECENT];
        for (int k = 0; k < NO_PEAK_RECENT; k++)
            r[k] = comp.peak_ratio_ring[(comp.peak_ring_count - 1 - k) % LAG_NO_PEAK_READINGS];
        std::nth_element(r, r + NO_PEAK_RECENT / 2, r + NO_PEAK_RECENT);
        if (r[NO_PEAK_RECENT / 2] < LAG_NO_PEAK_RATIO && comp.acq_active_s > longest) {
            longest = comp.acq_active_s;
            *channel = i;
        }
    }
    return longest;
}

// Watchdog thread: drives coherence recovery off the coherence_lost flag.
// Debounced so it runs only one recovery at a time, but an event that fires
// DURING a recovery is NOT lost - it is peeked (not consumed) and acted on once
// the current recovery finishes. Except in a calibrating recovery whose flush can't
// have paired the streams - a dongle silent during it, or a loss since it began:
// the silent dongle comes back whole packets off, no lag servo can pull that in,
// and the recovery would only end at its cap. It starts over as soon as every
// dongle has delivered for RECOVERY_RESTART_STEADY. So does one that coherent mode
// was left during (a dongle silent at its flush may have come back meanwhile), once
// the mode is back, and - after 1 s, then 2, 4 ... s of servoing, within the same
// 120 s cap - one with a channel that has no correlation peak: a flush on a busy
// computer can cut the streams a packet apart. A recovery that never converges is force-aborted
// after a cap, with the noise source switched back off so a wedged recal can't
// leave it energized on the good channels.
void coherence_watchdog() {
    std::cout << "Coherence watchdog started" << std::endl;
    std::chrono::steady_clock::time_point recovery_started{};
    bool recovery_forced = false;    // the running recovery's trigger (recover_coherence's argument)
    bool recovery_unpaired = false;  // its flush can't have paired the streams
    std::chrono::steady_clock::time_point last_silent{};
    float no_peak_patience = 1.0f;   // s of servoing without a peak before the streams are paired again
    constexpr auto RECOVERY_RESTART_STEADY = std::chrono::milliseconds(200);   // soon: a servo on noise walks its channel off

    while (global_running) {
        // Hold off entirely while an element-count reconfiguration owns the
        // devices: the pipeline is stopped, so a "stalled device" event latched
        // during the teardown is expected noise, and recover_coherence() must
        // not touch handles being closed/reopened. Events stay latched and are
        // consumed once the reconfiguration finishes (it clears the stale ones
        // it caused itself and arms a fresh recalibration).
        if (reconfig_in_progress.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        // A drag is over (no retune for 400 ms): its tuners back in the
        // resting PLL state well before the cooldown's calibration
        finish_fast_retunes(devices, "drag settled", true);

        const auto now = std::chrono::steady_clock::now();
        bool recovering = recovery_in_progress.load(std::memory_order_acquire);

        // Safety: a recalibration that never reaches CONVERGED (e.g. a dongle
        // stays unplugged, or there is no signal) must not wedge the watchdog.
        // Abort after a cap AND turn the noise source off so a stuck recovery
        // does not keep the calibration noise injected into the good channels.
        if (recovering &&
            std::chrono::duration_cast<std::chrono::seconds>(now - recovery_started).count() > 120) {
            std::cerr << "Coherence watchdog: recovery exceeded 120s, aborting (noise source off)" << std::endl;
            if (operating_mode.load() == OperatingMode::COHERENT) {
                set_bias_tee_all_devices(false, devices);
                // Also stop the calibration pipeline. recover_coherence turned the
                // noise source on AND FFT on; turning only the noise source off
                // while the lag/phase machines keep running would let them latch a
                // calibration captured WITHOUT the noise source - nulling the real
                // DOA and reporting CONVERGED. With FFT disabled, correlation feeds
                // zeroed phases so the phase machine cannot converge; it stays in a
                // non-CONVERGED (uncalibrated, identity-compensation) state until a
                // new coherence event re-runs recovery.
                std::lock_guard<std::mutex> fl(fft_control.control_mutex);
                fft_control.fft_enabled = false;
                fft_control.auto_disabled = true;
                fft_control.user_override = false;
            }
            recovery_in_progress.store(false, std::memory_order_release);
            // No calibration is running now: back to the steady-state L2-raw
            // cushion (C5) - the tight calibration cap stayed until the next
            // successful convergence
            l2_raw_cap.store(L2_RAW_MAX, std::memory_order_relaxed);
            recovering = false;  // allow a fresh recovery below
        }

        // Consume the triggers only when we can act (not already recovering);
        // while a recovery is in progress, PEEK so a new desync OR a forced recal
        // fired mid-recovery stays latched and is acted on as soon as this
        // recovery completes. The 120s abort above runs first, so a force-abort in
        // the same tick lets us consume+act immediately rather than waiting another
        // tick. force_recalibration carries the periodic-check / web-UI "force
        // recalibration" requests through the same single-threaded recovery path.
        bool coh, forced;
        if (recovering) {
            coh    = coherence_lost.load(std::memory_order_acquire);
            forced = force_recalibration.load(std::memory_order_acquire);
        } else {
            coh    = coherence_lost.exchange(false, std::memory_order_acq_rel);
            forced = force_recalibration.exchange(false, std::memory_order_acq_rel);
        }

        // (never on a calibration the user runs step by step: a manual step says so itself)
        const bool calibrates = operating_mode.load() == OperatingMode::COHERENT && !discrete_scanner.enabled.load() &&
                                !calibration_held() && !manual_calibration_mode() &&
                                bias_tee_enabled.load(std::memory_order_acquire);   // (off after the abort above)
        int peakless = -1;
        const bool no_peak = calibrates && longest_without_peak(&peakless) >= no_peak_patience;
        if (!recovering) {
            recovery_unpaired = false;
            no_peak_patience = 1.0f;
            if (no_peak && !coh && !forced && !kerberos_manual_cal_only()) {
                // (the acquisition at the start or after an element-count change)
                signal_coherence_lost(("channel " + std::to_string(peakless) + " has no correlation peak: its stream is a packet or more off").c_str());
                coh = coherence_lost.exchange(false, std::memory_order_acq_rel);
            }
        } else if (operating_mode.load() != OperatingMode::COHERENT) {
            recovery_unpaired = true;
            last_silent = now;
        } else if (!discrete_scanner.enabled.load() && !calibration_held()) {
            if (!streams_delivering()) {
                recovery_unpaired = true;
                last_silent = now;
            }
            if ((recovery_unpaired || coh) && now - last_silent >= RECOVERY_RESTART_STEADY) {
                std::cerr << "Coherence watchdog: a dongle was silent or lost samples, or coherent mode was left, during the recovery - "
                             "every stream delivers now, starting over" << std::endl;
                // (consumed first: a loss from here on is a new one)
                coherence_lost.store(false, std::memory_order_release);
                recovery_started = now;
                no_peak_patience = 1.0f;
                recover_coherence(recovery_forced);
                recovery_unpaired = !streams_delivering();
                last_silent = std::chrono::steady_clock::now();
                continue;
            }
            if (no_peak && !recovery_unpaired) {
                std::cerr << "Coherence watchdog: channel " << peakless << " has no correlation peak after "
                          << no_peak_patience << " s - its stream is a packet or more off, pairing the streams again" << std::endl;
                no_peak_patience *= 2.0f;   // (recovery_started stays: the 120 s cap ends a channel that never has one)
                recover_coherence(recovery_forced);
                last_silent = std::chrono::steady_clock::now();
                continue;
            }
        }

        // Manual calibration mode: a coherence loss flushes and resets
        // (recover_coherence -> manual_enter_uncalibrated); a FORCE_RECAL /
        // reset_lag_compensation is the user's full step
        if ((coh || forced) && !recovering && manual_calibration_mode()) {
            if (coh) recover_coherence(false);
            if (forced) {
                std::string msg;
                const std::string why = manual_cal_start_step(ManualStep::FULL, msg);
                if (!why.empty())
                    std::cerr << "Manual calibration: full recalibration requested - refused: " << why << std::endl;
            }
            coh = forced = false;
        }

        if ((coh || forced) && !recovering) {
            if (forced && !coh)
                std::cout << "Coherence watchdog: forced recalibration requested" << std::endl;
            recovery_started = now;
            // forced == user-requested (FORCE_RECAL): in --kerberos mode that
            // is the only trigger allowed to run the noise-source calibration.
            recovery_forced = forced;
            recover_coherence(forced);
            // (a dongle back within a tick of a flush made without it)
            recovery_unpaired = !streams_delivering();
            last_silent = std::chrono::steady_clock::now();
        }

        // A manual step: done / failed / timed out / cancelled
        manual_cal_tick();

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::cout << "Coherence watchdog exiting" << std::endl;
}

// ---- Periodic calibration check ----

// Measure the current residual lag/phase (with the noise source on) and decide
// whether the calibration has drifted out of tolerance. Briefly engages the
// noise source + eigen monitoring if the user did not already have them on, then
// restores EXACTLY what it changed (anything the user already had on is left
// untouched). Sets force_recalibration if drifted. Runs on the periodic monitor
// thread only. Non-destructive: in CONVERGED the lag servo stays locked and no
// phase compensation is re-applied, so this only reads back the residual the
// existing post-calibration monitor already computes.
static void run_calibration_check(CorrelationResult& correlation_result) {
    using namespace std::chrono;

    // Manual calibration mode: the check measures whatever is applied now
    // (uncalibrated, lag only, calibrated, stale) and only reports - it never
    // recalibrates there. The steps, the noise switch and Apply / Clear are
    // refused while it runs, so nothing but a coherence loss, a mode change or
    // leaving coherent mode can move the state under it.
    const bool manual_mode = manual_calibration_mode();
    const auto start_state = get_phase_compensation_state();

    // Snapshot what the user already had on.
    const bool noise_was_on = bias_tee_enabled.load();
    bool fft_was_enabled, fft_was_override;
    {
        std::lock_guard<std::mutex> fl(fft_control.control_mutex);
        fft_was_enabled  = fft_control.fft_enabled;
        fft_was_override = fft_control.user_override;
    }

    // Engage the measurement conditions. The CONVERGED-state monitor only
    // computes residual phases when FFT is enabled AND user_override is set (see
    // process_correlations()), so force both for the measurement window.
    if (!noise_was_on) set_bias_tee_all_devices(true, devices);
    {
        std::lock_guard<std::mutex> fl(fft_control.control_mutex);
        fft_control.fft_enabled   = true;
        fft_control.auto_disabled = false;
        fft_control.user_override = true;
    }

    // Bail if shutdown begins or a real coherence recovery preempts us (once armed
    // the recovery owns the noise/FFT state, so we must not fight it).
    auto preempted = []() {
        return !global_running.load() || recovery_in_progress.load(std::memory_order_acquire) ||
               reconfig_in_progress.load(std::memory_order_acquire) ||
               discrete_scanner.enabled.load() ||  // a scan started mid-check
               calibration_held() ||               // a client's scan searching
               manual_step_running() != ManualStep::NONE;
    };
    auto sleep_slice = [&](milliseconds total) {
        const auto deadline = steady_clock::now() + total;
        while (steady_clock::now() < deadline && !preempted())
            std::this_thread::sleep_for(milliseconds(50));
    };

    // Settle: wait out the pre-noise USB samples + bias-tee/noise-diode turn-on so
    // the residual is measured on genuinely noise-illuminated data.
    sleep_slice(milliseconds(800));

    // Accumulate the residual over several fresh correlation snapshots so a single
    // noisy reading cannot flip the decision.
    constexpr int kWantSnapshots = 8;
    constexpr int kMinSnapshots  = 4;
    std::array<float, NUM_DEVICES> lag_abs_sum{};
    std::array<float, NUM_DEVICES> phase_abs_sum{};
    int snapshots = 0;
    uint64_t last_seq = 0;
    const auto deadline = steady_clock::now() + milliseconds(2500);
    while (snapshots < kWantSnapshots && steady_clock::now() < deadline && !preempted()) {
        auto st = get_phase_compensation_state();
        if (!st || st != start_state) break;  // state changed under us (auto: CONVERGED)
        {
            std::lock_guard<std::mutex> lock(correlation_result.data_mutex);
            // Only sets whose phases came from the eigen solve: placeholder
            // sets (zeros / previous values, published before the FFT
            // override took effect) counted as perfect readings and diluted
            // a real drift below the threshold
            if (correlation_result.data_sequence > last_seq && correlation_result.phases_measured) {
                last_seq = correlation_result.data_sequence;
                for (int ch = 0; ch < NUM_DEVICES; ++ch) {
                    if (ch == REF_CHANNEL) continue;
                    if (correlation_result.lags.count(ch))
                        lag_abs_sum[ch] += std::abs(correlation_result.lags[ch]);
                    if (correlation_result.phases.count(ch))
                        phase_abs_sum[ch] += std::abs(correlation_result.phases[ch]);
                }
                ++snapshots;
            }
        }
        std::this_thread::sleep_for(milliseconds(30));
    }

    // Restore exactly what we changed - but only while the calibration we
    // checked is still the live one. A retune cooldown, gain change, per-bin
    // toggle or coherence recovery started during the window moves the phase
    // machine off CONVERGED and owns the noise source and FFT from then on;
    // restoring over it switched them off under it, stalling it or leaving it
    // calibrating on the live antennas. state_mutex makes the check + restore
    // atomic against a calibration starting in between (same state -> FFT ->
    // device lock order as complete_phase_calibration_locked).
    // Manual mode: no calibration can take the noise / FFT over (the steps
    // wait for the check), so restore unless auto mode's recovery took over
    // or coherent mode was left; a verdict only if the state did not change.
    bool still_converged = false, restore = false;
    if (phase_compensation) {
        std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
        if (manual_mode) {
            restore = manual_calibration_mode() && !recovery_in_progress.load(std::memory_order_acquire) &&
                      operating_mode.load() == OperatingMode::COHERENT;
            still_converged = restore && phase_compensation->state == start_state;
        } else {
            still_converged = phase_compensation->state == PhaseCompensatorState::CONVERGED &&
                              !recovery_in_progress.load(std::memory_order_acquire);
            restore = still_converged;
        }
        if (restore) {
            {
                std::lock_guard<std::mutex> fl(fft_control.control_mutex);
                if (!fft_was_override) fft_control.user_override = false;
                if (!fft_was_enabled) {
                    fft_control.fft_enabled   = false;
                    fft_control.auto_disabled = true;
                }
            }
            if (!noise_was_on) set_bias_tee_all_devices(false, devices);
        } else if (!noise_was_on && operating_mode.load() != OperatingMode::COHERENT) {
            // Superseded by wideband-scan entry, which owns nothing that needs
            // the noise source: undo our own noise-on (scan entry may have run
            // between the monitor's scan-mode check and our switch-on).
            set_bias_tee_all_devices(false, devices);
        }
    }
    if (!still_converged) {
        // The snapshots may straddle the new calibration's start, and it is
        // recalibrating anyway - no verdict.
        std::cout << "Periodic calibration check: superseded by a calibration in progress" << std::endl;
        last_cal_check_result = 3;
        return;
    }

    // Decide only if we gathered enough data.
    bool bad_lag = false, bad_phase = false;
    float worst_lag = 0.0f, worst_phase = 0.0f;
    if (snapshots >= kMinSnapshots) {
        for (int ch = 0; ch < NUM_DEVICES; ++ch) {
            if (ch == REF_CHANNEL) continue;
            const float avg_lag   = lag_abs_sum[ch]   / snapshots;
            const float avg_phase = phase_abs_sum[ch] / snapshots;
            worst_lag   = std::max(worst_lag, avg_lag);
            worst_phase = std::max(worst_phase, avg_phase);
            if (avg_lag   > PERIODIC_RECAL_LAG_THRESHOLD)   bad_lag   = true;
            if (avg_phase > PERIODIC_RECAL_PHASE_THRESHOLD) bad_phase = true;
        }
    }
    const bool bad = bad_lag || bad_phase;

    if (snapshots < kMinSnapshots) {
        std::cout << "Periodic calibration check: skipped (only " << snapshots
                  << " snapshots; system busy)" << std::endl;
        last_cal_check_result = 3;
        return;
    }
    last_cal_check_lag = worst_lag;
    last_cal_check_phase = worst_phase;
    last_cal_check_result = bad ? 2 : 1;

    if (bad && manual_mode) {
        std::cerr << "Calibration check (manual mode): out of tolerance ("
                  << (bad_lag ? "lag " : "") << (bad_phase ? "phase " : "")
                  << "; worst |lag|=" << worst_lag << " samp, |phase|=" << worst_phase
                  << " deg) - reported only, no recalibration in manual mode" << std::endl;
    } else if (bad) {
        if (bad_lag)   periodic_recal_lag_fail_count.fetch_add(1, std::memory_order_relaxed);
        if (bad_phase) periodic_recal_phase_fail_count.fetch_add(1, std::memory_order_relaxed);
        std::cerr << "Periodic calibration check: DRIFTED ("
                  << (bad_lag ? "lag " : "") << (bad_phase ? "phase " : "")
                  << "out of tolerance; worst |lag|=" << worst_lag
                  << " samp, |phase|=" << worst_phase << " deg) - requesting recalibration"
                  << " [lag fails=" << periodic_recal_lag_fail_count.load(std::memory_order_relaxed)
                  << ", phase fails=" << periodic_recal_phase_fail_count.load(std::memory_order_relaxed)
                  << "]" << std::endl;
        force_recalibration.store(true, std::memory_order_release);
    } else {
        std::cout << "Periodic calibration check: OK (worst |lag|=" << worst_lag
                  << " samp, |phase|=" << worst_phase << " deg)" << std::endl;
    }
}

void periodic_calibration_monitor(CorrelationResult& correlation_result) {
    using namespace std::chrono;
    std::cout << "Periodic calibration monitor started" << std::endl;
    auto last_check = steady_clock::now();

    while (global_running) {
        std::this_thread::sleep_for(milliseconds(500));
        if (!global_running) break;

        // An on-demand check (Check Calibration button): runs even with the
        // periodic check disabled, under the same conditions. cal_check_running
        // is set BEFORE the request is taken: the manual steps / noise switch
        // test either flag, so none starts in between (cleared on every path
        // out of this iteration)
        const bool manual = calibration_check_requested.load(std::memory_order_acquire);
        if (manual) {
            cal_check_running = true;
            calibration_check_requested.store(false, std::memory_order_release);
        }
        struct RunningOff { ~RunningOff() { cal_check_running = false; } } running_off;

        // Generic RTL-SDR mode: nothing to check (the commands refuse it)
        if (generic_rtlsdr()) {
            if (manual) last_cal_check_result = 3;
            last_check = steady_clock::now();
            continue;
        }
        // --kerberos: the check would energize the noise source with antennas
        // connected - never run it, regardless of the enable setting.
        if (kerberos_manual_cal_only()) {
            if (manual) {
                std::cerr << "Calibration check: not available in KerberosSDR manual mode "
                             "(use Full Recalibration with the antennas disconnected)" << std::endl;
                last_cal_check_result = 3;
            }
            last_check = steady_clock::now();
            continue;
        }
        // Manual calibration mode: no periodic check (it would recalibrate);
        // Check Calibration measures and reports there
        const bool manual_mode = manual_calibration_mode();
        if (!manual && (manual_mode || !periodic_recal_enabled.load(std::memory_order_relaxed))) {
            last_check = steady_clock::now();  // hold the timer while disabled
            continue;
        }

        // Only check in steady coherent operation: coherent mode, not scanning,
        // not mid-recovery, no forced recal already pending, and phase CONVERGED.
        // Anything else resets the timer so the period counts only steady CONVERGED
        // time and we never check right after (or during) a recalibration.
        auto st = get_phase_compensation_state();
        const bool checkable =
            operating_mode.load() == OperatingMode::COHERENT &&
            !discrete_scanner.enabled.load() &&
            !calibration_held() &&
            !recovery_in_progress.load(std::memory_order_acquire) &&
            !reconfig_in_progress.load(std::memory_order_acquire) &&
            !force_recalibration.load(std::memory_order_acquire) &&
            (manual_mode ? manual_step_running() == ManualStep::NONE
                         : st && *st == PhaseCompensatorState::CONVERGED);

        if (!checkable) {
            if (manual) {
                std::cout << "Calibration check: not now - calibration in progress, scanning or not yet calibrated" << std::endl;
                last_cal_check_result = 3;
            }
            last_check = steady_clock::now();
            continue;
        }

        const int period_min = std::max(1, periodic_recal_minutes.load(std::memory_order_relaxed));
        if (manual || steady_clock::now() - last_check >= minutes(period_min)) {
            if (manual) std::cout << "Calibration check: starting (requested)" << std::endl;
            else std::cout << "Periodic calibration check: starting (every " << period_min << " min)" << std::endl;
            // manual mode: no step may start while the check runs (and none
            // runs now) - taken under the manual calibration's mutex
            if (manual_mode && !manual_cal_try_begin_check()) {
                if (manual) last_cal_check_result = 3;
                last_check = steady_clock::now();
                continue;
            }
            cal_check_running = true;
            run_calibration_check(correlation_result);
            if (manual_mode) manual_cal_end_check();
            last_check = steady_clock::now();
        }
    }
    std::cout << "Periodic calibration monitor exiting" << std::endl;
}

// No-peak detector (config.h LAG_NO_PEAK_*), one call per fresh reading of a
// SERVOING channel - so only in coherent mode with the noise source on (the
// caller returns before that otherwise). The correlator sees lags within
// +-NUM_SAMPLES; streams that started further apart leave no correlation peak
// (peak / mean ~4-5, readings jumping by thousands of samples) and the servo
// chases noise without ever locking. Warns once per calibration attempt (the
// servo engage resets it); lag_no_peak stays set until the channel locks or a
// new attempt starts. Caller holds compensation_mutex.
static void check_lag_no_peak(int channel, ChannelCompensation& comp, float lag, float peak_ratio,
                              std::chrono::steady_clock::time_point now) {
    const int slot = comp.peak_ring_count % LAG_NO_PEAK_READINGS;
    comp.peak_ratio_ring[slot] = peak_ratio;
    comp.lag_ring[slot] = lag;
    comp.peak_ring_count++;

    // Active acquisition time: gaps (FFT off, noise off, another mode) are
    // capped, so only time spent servoing on fresh readings counts
    const float dt = std::chrono::duration<float>(now - comp.acq_last_reading).count();
    comp.acq_last_reading = now;
    // Never while a calibration is held / deferred for the scanner, an
    // element-count change reconfigures, or with plain --kerberos (no
    // automatic calibration there)
    if (calibration_held() || discrete_scanner.enabled.load() ||
        reconfig_in_progress.load(std::memory_order_acquire) || kerberos_manual_cal_only()) return;
    comp.acq_active_s += std::clamp(dt, 0.0f, 0.5f);

    if (comp.no_peak_warned || comp.acq_active_s < static_cast<float>(LAG_NO_PEAK_WARN_S) ||
        comp.peak_ring_count < LAG_NO_PEAK_READINGS) return;

    float r[LAG_NO_PEAK_READINGS];
    std::copy(comp.peak_ratio_ring, comp.peak_ratio_ring + LAG_NO_PEAK_READINGS, r);
    std::nth_element(r, r + LAG_NO_PEAK_READINGS / 2, r + LAG_NO_PEAK_READINGS);
    const float med_ratio = r[LAG_NO_PEAK_READINGS / 2];
    if (!(med_ratio < LAG_NO_PEAK_RATIO)) return;

    const auto [lo, hi] = std::minmax_element(comp.lag_ring, comp.lag_ring + LAG_NO_PEAK_READINGS);
    comp.no_peak_warned = true;
    comp.lag_no_peak.store(true, std::memory_order_release);
    char msg[640];
    std::snprintf(msg, sizeof(msg),
        "Channel %d: lag calibration WARNING - no lock after %d s and no correlation peak against "
        "channel %d (peak/mean %.1f, a lock needs > %.0f; last %d lag readings between %ld and %ld). "
        "Likely the dongles' sample streams started more than +-%d samples apart, so there is no peak "
        "to lock to. Run Full Recalibration (its buffer flush re-pairs the streams); if this warning "
        "comes back, restart heimdall.",
        channel, static_cast<int>(comp.acq_active_s), REF_CHANNEL, med_ratio,
        static_cast<double>(LAG_NO_PEAK_RATIO), LAG_NO_PEAK_READINGS, std::lround(*lo), std::lround(*hi),
        NUM_SAMPLES);
    std::cerr << msg << std::endl;
    // A channel the phase recalibration handed back to its servo (a slip on
    // the way back from sweep / independent mode) that finds no peak: its
    // stream is a packet or more off - the servo can't pull that in, the
    // recovery's flush re-pairs the streams (check_lag_during_phase_recal
    // catches the usual case at once; this is the net behind it)
    if (comp.reacquire_from_recal) {
        comp.reacquire_from_recal = false;
        signal_coherence_lost("a channel without a correlation peak after the phase recalibration's lag check");
    }
}

std::string lag_no_peak_json() {
    std::string s = "[";
    if (operating_mode.load() == OperatingMode::COHERENT) {
        const int n = std::min(active_num_elements.load(), static_cast<int>(devices.size()));
        for (int i = 0; i < n; i++) {
            const auto& d = devices[i];
            // (not d->dev: a reconfiguration rewrites it; channels past the
            // active count are skipped, and a new calibration clears the flag)
            if (!d || i == REF_CHANNEL) continue;
            if (!d->compensation.lag_no_peak.load(std::memory_order_acquire)) continue;
            if (s.size() > 1) s += ",";
            s += std::to_string(i);
        }
    }
    return s + "]";
}

bool process_channel_lag_compensation(int channel, float lag, float peak_ratio) {
    // Skip lag compensation outside coherent mode (wideband scan / independent)
    if (operating_mode.load() != OperatingMode::COHERENT) return false;

    auto device_it = std::find_if(devices.begin(), devices.end(),
        [channel](const auto& dev) { return dev && dev->index == channel; });

    if (device_it == devices.end()) return false;

    auto& device = *device_it;
    std::lock_guard<std::mutex> lock(device->compensation_mutex);
    auto& comp = device->compensation;
    auto now = std::chrono::steady_clock::now();

    // Lag ACQUISITION (MEASURING / SERVOING) only runs on the noise source.
    // Parked states - kerberos uncalibrated idle, the watchdog's 120 s abort, a
    // calibration stood down for a discrete scan - rely on FFT off to idle the
    // machines; turning the FFT on (web UI checkbox) used to let the servo
    // acquire on the live antenna signal and the phase stages then latch a
    // "calibration" against it. A servo caught with the noise off is parked
    // (register zeroed) so it can't hold a clock skew.
    // Manual calibration mode: the servo runs only in a sync / full step -
    // with the noise source and the FFT graphs on it would otherwise acquire
    // the moment the user switched them on to look at the correlation.
    const bool noise_off = !bias_tee_enabled.load(std::memory_order_acquire);
    const bool manual_hold = !manual_lag_acquisition_allowed();
    if (comp.state != LagCompensatorState::CONVERGED && (noise_off || manual_hold)) {
        if (comp.state == LagCompensatorState::SERVOING && comp.servo_counts != 0) {
            {
                std::lock_guard<std::recursive_mutex> io(device_io_mutex);
                write_sample_clock_corr(*device, 0.0f);
            }
            comp.servo_counts = 0;
            comp.state = LagCompensatorState::MEASURING;
            std::cerr << "Channel " << channel << ": "
                      << (noise_off ? "noise source off" : "manual calibration step ended") << " mid-acquisition - "
                         "lag servo parked (register zeroed)" << std::endl;
        } else if (manual_hold && comp.state == LagCompensatorState::SERVOING) {
            comp.state = LagCompensatorState::MEASURING;   // a step ended: the next one re-engages cleanly
        }
        return false;
    }

    switch (comp.state) {
        case LagCompensatorState::SERVOING: {
            // Closed-loop proportional servo (see types.hpp): the correction
            // register stays live while the lag keeps being measured, on the
            // MEDIAN of the last 5 readings so single-set outliers cannot
            // steer the loop.
            //
            // Every register write kicks the lag by a systematically negative
            // amount (~-0.05..-0.15, per channel). All stop/nudge decisions
            // therefore use the PREDICTED post-write lag (med + kick), and
            // the kick is learned from each freeze: without this, negative
            // lags get kicked away from zero by the very write that should
            // finish them, and the servo orbits instead of locking.
            constexpr float kRegStep = 1.0f / 16777216.0f;        // 2^-24
            constexpr float count_rate = kRegStep * SAMPLE_RATE;  // samples/s per count

            if (!device->dev) break;

            check_lag_no_peak(channel, comp, lag, peak_ratio, now);

            comp.servo_readings[comp.servo_reading_count % 5] = lag;
            comp.servo_reading_count++;
            if (comp.servo_reading_count < 5) break;

            float r[5];
            std::copy(comp.servo_readings, comp.servo_readings + 5, r);
            std::nth_element(r, r + 2, r + 5);
            const float med = r[2];

            // Update cadence (see types.hpp): coarse flight acts on every
            // reading (rolling median); the endgame acts every 5th reading
            // so its median windows stay non-overlapping (the freeze/kick
            // logic was tuned on that cadence).
            const bool coarse = std::abs(med) >= 2.0f;
            if (!coarse &&
                comp.servo_reading_count - comp.servo_last_act_reading < 5) break;
            comp.servo_last_act_reading = comp.servo_reading_count;

            comp.servo_update_count++;
            comp.updates_since_write++;
            const bool median_settled = comp.updates_since_write >= 2;  // median fully post-write

            // Delay-aware effective gain (see types.hpp): total feedback
            // delay (pipeline transit + median window + update period)
            // scales with the control update period on a loaded machine, so
            // cap gain x period to keep the delayed loop overdamped.
            const float update_dt = std::clamp(
                std::chrono::duration<float>(now - comp.servo_last_update).count(), 0.05f, 5.0f);
            comp.servo_last_update = now;
            const float g_eff = std::min(comp.servo_gain, 0.15f / update_dt);

            // Learn the write kick: compare where the freeze actually landed
            // with where the lag was when the stop was commanded.
            if (comp.kick_pending && comp.servo_counts == 0 && median_settled) {
                float kick_obs = std::clamp(med - comp.med_at_freeze, -0.5f, 0.5f);
                comp.kick_estimate = std::clamp(0.7f * comp.kick_estimate + 0.3f * kick_obs, -0.4f, 0.1f);
                comp.kick_pending = false;
                std::cout << "Channel " << channel << " servo freeze: landed " << med
                          << " (kick=" << kick_obs << ", est=" << comp.kick_estimate << ")" << std::endl;
            }

            const float thr = comp.servo_convergence_threshold;
            int apply = comp.servo_counts;

            if (comp.servo_counts != 0) {
                // Actuating: stop when the PREDICTED post-write lag crosses
                // zero from this side of approach - aim for the center, not
                // the threshold edge, so freezes land with margin. One-sided
                // so a skipped-over crossing still stops.
                const float predicted = med + comp.kick_estimate;
                const bool stop = (comp.servo_counts > 0) ? (predicted <= 0.0f) : (predicted >= 0.0f);
                if (median_settled && stop) {
                    apply = 0;
                } else {
                    // refresh magnitude tier
                    const float amag = std::abs(med);
                    int counts = (amag < 1.0f) ? 1 : (amag < 2.0f) ? 4 :
                        std::max(1, std::min(comp.servo_max_counts,
                                 static_cast<int>(std::lround(g_eff * amag / count_rate))));
                    // Above the noise floor the drive direction must FOLLOW
                    // the measurement: at coarse authority the loop can
                    // overshoot zero mid-flight (rate x feedback delay), and
                    // keeping the entry direction would then run AWAY from
                    // zero with growing counts. Below 2 samples keep the
                    // original direction (endgame: noise flips med's sign
                    // and the freeze logic owns stopping there).
                    if (amag >= 2.0f) {
                        apply = (med > 0.0f) ? counts : -counts;
                    } else {
                        apply = (comp.servo_counts > 0) ? counts : -counts;
                    }
                }
            } else if (median_settled && std::abs(med) >= thr && !comp.kick_pending) {
                if (std::abs(med) < 0.75f) {
                    // Deterministic digital trim: fold the measured residual
                    // into the software fractional delay. No hardware write,
                    // no random kick - the correlation measures the corrected
                    // stream, so the reading nulls on the next windows.
                    const float cur = comp.frac_delay.load();
                    const float next = std::clamp(cur - med, -0.9f, 0.9f);
                    comp.frac_delay.store(next);
                    comp.updates_since_write = 0;  // let the median refresh
                    comp.zero_lag_count = 0;
                    std::cout << "Channel " << channel << " software frac delay: " << cur
                              << " -> " << next << " (residual " << med << ")" << std::endl;
                } else if (std::abs(med) >= 2.0f) {
                    // Coarse (re-)engage: go straight to the proportional
                    // rate - the careful +/-1 nudge below is endgame-only
                    // and would crawl at 0.14 samples/s from here.
                    const int counts = std::max(1, std::min(comp.servo_max_counts,
                        static_cast<int>(std::lround(g_eff * std::abs(med) / count_rate))));
                    apply = (med > 0.0f) ? counts : -counts;
                } else {
                    // Too large for the digital trim: hardware nudge,
                    // direction planned around both write kicks.
                    const float after_kicks = med + 2.0f * comp.kick_estimate;
                    if (after_kicks > 0.0f)      apply = 1;
                    else if (after_kicks < 0.0f) apply = -1;
                    else                         apply = (med > 0) ? 1 : -1;
                }
            }

            if (apply != comp.servo_counts) {
                // Coarse rolling updates would otherwise rewrite the register
                // on nearly every reading; gate on a meaningful change
                // (>= 12.5% or 2 counts). Sign changes, freezes and engages
                // always write; the endgame writes on any change (as before).
                const bool must_write = !coarse || apply == 0 || comp.servo_counts == 0 ||
                    ((apply > 0) != (comp.servo_counts > 0)) ||
                    std::abs(apply - comp.servo_counts) >=
                        std::max(2, std::abs(comp.servo_counts) / 8);
                if (must_write) {
                    if (apply == 0) {
                        comp.med_at_freeze = med;
                        comp.kick_pending = true;
                    }
                    {
                        // device_io_mutex (innermost): shutdown/reconfiguration
                        // close handles under it
                        std::lock_guard<std::recursive_mutex> io(device_io_mutex);
                        write_sample_clock_corr(*device, apply * kRegStep);
                    }
                    comp.servo_counts = apply;
                    comp.updates_since_write = 0;
                    comp.zero_lag_count = 0;  // the write glitches the lag; restart lock counting
                }
            }

            if ((comp.servo_update_count % 4) == 0) {
                std::cout << "Channel " << channel << " servo: med lag=" << med
                          << ", counts=" << comp.servo_counts
                          << ", kick_est=" << comp.kick_estimate
                          << ", peak/mean=" << peak_ratio << std::endl;
            }

            // Lock after 8 consecutive quiet control updates (~2s) with the
            // register at zero and the median inside the target.
            if (comp.servo_counts == 0 && median_settled && std::abs(med) < thr) {
                if (++comp.zero_lag_count >= 8) {
                    comp.state = LagCompensatorState::CONVERGED;
                    comp.lag_compensation_locked = true;
                    comp.lag_no_peak.store(false, std::memory_order_release);
                    comp.reacquire_from_recal = false;
                    std::cout << "Channel " << channel << " LAG CONVERGED via servo! (med lag="
                              << med << ", after " << comp.acq_active_s << " s) [LOCKED]" << std::endl;
                    return true;
                }
            } else if (comp.servo_counts == 0 && median_settled) {
                comp.zero_lag_count = 0;
            }
            break;
        }

        case LagCompensatorState::MEASURING:
            // Entry/reset state: hand straight to the servo - it measures
            // while correcting, so no settling or pre-qualification of the
            // reading is needed. Zero the register first: after an
            // interrupted run or external reset it may hold a stale
            // correction, which the servo would otherwise see as unfixable
            // clock drift (it assumes counts=0).
            {
                std::lock_guard<std::recursive_mutex> io(device_io_mutex);
                write_sample_clock_corr(*device, 0.0f);
            }
            comp.state = LagCompensatorState::SERVOING;
            comp.servo_update_count = 0;
            comp.servo_counts = 0;
            comp.servo_last_update = now;
            comp.servo_last_act_reading = 0;
            comp.servo_reading_count = 0;
            comp.zero_lag_count = 0;
            // A kick observation pending from the previous run would compare
            // this run's first frozen median with that run's freeze point and
            // skew kick_estimate (the learned value itself - a property of
            // the dongle - is kept)
            comp.kick_pending = false;
            comp.med_at_freeze = 0.0f;
            comp.updates_since_write = 0;
            // A new calibration attempt for the no-peak detector
            comp.acq_active_s = 0.0f;
            comp.acq_last_reading = now;
            comp.peak_ring_count = 0;
            comp.no_peak_warned = false;
            comp.lag_no_peak.store(false, std::memory_order_release);
            std::cout << "Channel " << channel << " servo engaged (lag=" << lag
                      << ", peak/mean=" << peak_ratio << ")" << std::endl;
            break;
            
        case LagCompensatorState::CONVERGED:
            // If initial calibration is complete, always stay converged
            if (device->compensation.initial_calibration_complete) return true;

            // CONVERGED always carries lag_compensation_locked (both are set
            // together at lock and cleared together by
            // reset_lag_compensation_all_channels(), all under
            // compensation_mutex), so never automatically recalibrate here.
            // Only log significant drift (throttled per channel) - in manual
            // mode only on the noise source (the FFT graphs run on the
            // antennas there too, whose lag readings mean nothing)
            if (std::abs(lag) > comp.convergence_threshold * 2.0f &&
                !(manual_calibration_mode() && !bias_tee_enabled.load(std::memory_order_acquire))) {
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now - comp.last_drift_warning).count() > 10) {
                    std::cerr << "Channel " << channel << " lag drift detected (lag=" << lag
                              << "), but locked. Use 'reset_lag_compensation' to recalibrate." << std::endl;
                    comp.last_drift_warning = now;
                }
            }
            return true;
    }
    
    return false;
}

static constexpr int SERVO_STALE_MS = 1000;

// A servo left mid-flight with no fresh readings - the FFT switched off by the
// user, the watchdog's 120 s abort, KerberosSDR's uncalibrated state or
// wideband-scan entry - kept its sample-clock correction register set for
// good: a skew of up to ~357 ppm that walks the channel away from the others
// until L1 overflows (coherence loss). Zero the register and hand the channel
// back to MEASURING, which re-engages the servo cleanly when readings return.
// (A converged channel always has counts 0, so only SERVOING can be stale.)
static void park_stale_servo(int channel) {
    auto device_it = std::find_if(devices.begin(), devices.end(),
        [channel](const auto& dev) { return dev && dev->index == channel; });
    if (device_it == devices.end()) return;
    auto& device = *device_it;
    std::lock_guard<std::mutex> lock(device->compensation_mutex);
    auto& comp = device->compensation;
    if (comp.state != LagCompensatorState::SERVOING || comp.servo_counts == 0) return;
    {
        std::lock_guard<std::recursive_mutex> io(device_io_mutex);
        write_sample_clock_corr(*device, 0.0f);
    }
    std::cerr << "Channel " << channel << ": lag servo had no fresh readings for "
              << SERVO_STALE_MS << " ms (FFT off) - correction register zeroed ("
              << comp.servo_counts << " counts), back to MEASURING" << std::endl;
    comp.servo_counts = 0;
    comp.state = LagCompensatorState::MEASURING;
}

// Lag check during a phase recalibration. A retune / gain change recalibrates
// phase only and keeps every lag machine CONVERGED, and a CONVERGED lag machine
// ignores its readings - so a sample slip since the lag was acquired (the
// RTL2832U FIFO drops whole 188-byte TS packets = multiples of 94 samples when
// its bulk reads run dry, invisible on the USB bus) survived the recal, which
// still reached CONVERGED on a misaligned array. The recal runs on the noise
// source, so its lag readings are as good as an acquisition's: a channel off by
// more than PERIODIC_RECAL_LAG_THRESHOLD on RECAL_LAG_BAD_READINGS consecutive
// settled readings goes back to the servo, and the phase stage waits for it
// (WAITING_FOR_LAG_COMPLETION -> MEASURING_INITIAL_PHASE). A channel within
// tolerance is left alone. Returns the updated consecutive-bad count.
//
// Readings without a correlation peak (peak / mean below LAG_NO_PEAK_RATIO:
// ~4-6 against ~150-190 for a real lag on the noise source) mean the stream
// is further off than the correlator sees - a whole packet or more (the
// re-pairing flush on the way back from sweep mode left one dongle a packet
// ahead, or a USB transfer was lost). The servo can't pull that in: it chased
// noise for 60 s until lag_no_peak, and the array stayed uncalibrated until
// the next mode change. Such a channel goes to the coherence recovery instead
// (flush - which re-pairs the streams - and the full lag + phase
// recalibration; uncalibrated with --kerberos).
static constexpr int RECAL_LAG_BAD_READINGS = 2;

static int check_lag_during_phase_recal(int channel, float lag, float peak_ratio, int bad_count,
                                        int& no_peak_count, CorrelationResult& correlation_result) {
    if (!phase_compensation || operating_mode.load() != OperatingMode::COHERENT ||
        !bias_tee_enabled.load(std::memory_order_acquire)) return 0;

    PhaseCompensatorState st;
    {
        std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
        st = phase_compensation->state;
    }
    if (st != PhaseCompensatorState::MEASURING_INITIAL_PHASE &&
        st != PhaseCompensatorState::APPLYING_COMPENSATION &&
        st != PhaseCompensatorState::VERIFYING_CONVERGENCE &&
        st != PhaseCompensatorState::MEASURING_PER_BIN) return 0;

    // Same settle gate as the phase measurement: readings from before the noise
    // source reached the stream correlate the antenna signals, not the array
    const long long since_noise_on_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() -
        phase_compensation->noise_on_ns.load(std::memory_order_relaxed);
    if (since_noise_on_ns < static_cast<long long>(PhaseCompensationData::NOISE_SETTLE_MS) * 1000000LL)
        return 0;

    // (the caller zeroes no_peak_count whenever this returns 0)
    if (!(std::abs(lag) > PERIODIC_RECAL_LAG_THRESHOLD)) return 0;
    if (!(peak_ratio >= LAG_NO_PEAK_RATIO)) no_peak_count++;
    if (++bad_count < RECAL_LAG_BAD_READINGS) return bad_count;
    const bool no_peak = no_peak_count >= RECAL_LAG_BAD_READINGS;

    // A manual PHASE step does not re-acquire lags (that is the sync step):
    // it fails with the reason. No peak at all is still a coherence loss
    // (the flush re-pairs the streams; manual mode then goes uncalibrated).
    if (manual_step_running() == ManualStep::PHASE || manual_step_running() == ManualStep::MEASURE) {
        char why[200];
        std::snprintf(why, sizeof(why), no_peak
            ? "channel %d has no correlation peak (a packet or more off) - streams re-paired, run the full step"
            : "channel %d's lag is %.2f samples - run the lag step first", channel, static_cast<double>(lag));
        manual_cal_post_failure(why);
        std::cerr << "Manual calibration: " << why << std::endl;
        if (no_peak) signal_coherence_lost("a channel without a correlation peak during the manual phase step");
        return 0;
    }

    auto device_it = std::find_if(devices.begin(), devices.end(),
        [channel](const auto& dev) { return dev && dev->index == channel; });
    if (device_it == devices.end()) return 0;
    auto& device = *device_it;
    {
        std::lock_guard<std::mutex> lock(device->compensation_mutex);
        auto& comp = device->compensation;
        if (comp.state != LagCompensatorState::CONVERGED) return 0;  // already acquiring
        comp.reacquire_from_recal = !no_peak;
        // MEASURING re-engages the servo (zeroes the register, which a
        // CONVERGED channel holds at 0 anyway) on the next fresh reading
        comp.state = LagCompensatorState::MEASURING;
        comp.zero_lag_count = 0;
        comp.lag_compensation_locked = false;
        comp.frac_delay = 0.0f;
        comp.initial_calibration_complete = false;
    }
    {
        // The phase driver reads channel_states, which the correlation thread
        // refreshes only with its next set: without this, a stale CONVERGED
        // entry let WAITING_FOR_LAG_COMPLETION pass straight back to measuring
        std::lock_guard<std::mutex> lock(correlation_result.data_mutex);
        correlation_result.channel_states[channel] = LagCompensatorState::MEASURING;
    }
    {
        std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
        const auto now_st = phase_compensation->state;
        if (now_st == PhaseCompensatorState::MEASURING_INITIAL_PHASE ||
            now_st == PhaseCompensatorState::APPLYING_COMPENSATION ||
            now_st == PhaseCompensatorState::VERIFYING_CONVERGENCE ||
            now_st == PhaseCompensatorState::MEASURING_PER_BIN) {
            reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
        }
    }
    if (no_peak) {
        // (the phase stage waits above, so no calibration latches before the
        // watchdog's next tick runs the recovery)
        // What kind of offset (diagnostics for the log): packets each dongle
        // delivered against channel 0 since the streams started (a dongle a
        // packet short for good lost a USB transfer; all equal: the pairing
        // was cut wrong) and the deepest L1 over 8 ms (a pairing offset is a
        // depth imbalance that persists: one side always a packet deeper)
        std::string put, depth;
        {
            const int n = std::min<int>(active_num_elements.load(), static_cast<int>(devices.size()));
            std::vector<size_t> deepest(static_cast<size_t>(std::max(n, 0)), 0);
            for (int k = 0; k < 8; k++) {
                for (int i = 0; i < n; i++)
                    if (devices[i]) deepest[i] = std::max(deepest[i], devices[i]->l1_buffer_size.load());
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const uint64_t p0 = n > 0 && devices[0] ? devices[0]->l1_put.load() : 0;
            for (int i = 0; i < n; i++) {
                const long long d = devices[i] ? static_cast<long long>(devices[i]->l1_put.load() - p0) : 0;
                put += (i ? " " : "") + std::to_string(d);
                depth += (i ? " " : "") + std::to_string(deepest[i]);
            }
        }
        std::cerr << "Channel " << channel << ": no correlation peak during the phase recalibration (peak/mean "
                  << peak_ratio << ") - its stream is a packet or more off: re-pairing the streams (packets "
                  << "delivered vs channel 0: " << put << "; deepest L1 over 8 ms: " << depth << ")" << std::endl;
        signal_coherence_lost("a channel without a correlation peak during the phase recalibration");
        return 0;
    }
    std::cerr << "Channel " << channel << ": lag " << lag
              << " samples during the phase recalibration (sample slip) - re-acquiring its lag"
              << std::endl;
    return 0;
}

void channel_lag_compensation_processor(int channel, CorrelationResult& correlation_result) {
    std::cout << "Starting lag compensation for channel " << channel << std::endl;
    int recal_lag_bad = 0;  // consecutive out-of-tolerance readings (check_lag_during_phase_recal)
    int recal_no_peak = 0;  // ... of them without a correlation peak

    uint64_t last_processed_sequence = 0;
    auto last_fresh = std::chrono::steady_clock::now();

    while (global_running && pipeline_running.load(std::memory_order_acquire)) {
        std::optional<float> current_lag;
        float current_peak_ratio = 0.0f;
        std::map<int, float> current_phases;
        uint64_t current_sequence = 0;
        // With FFT off the correlation thread still advances data_sequence
        // (it drives the time-based states below, e.g. the retune cooldown)
        // but produces no measurement: data_ready is false, lags keep their
        // last values and phases are zeroed. Only a fresh reading may drive
        // the lag servo or a measuring phase state - a stale lag held the
        // servo's correction register on for good (e.g. FFT_DISABLE
        // mid-calibration, the watchdog's 120 s abort), and zeroed phases
        // read as a perfectly converged calibration.
        bool fresh = false;
        // Phases are only a calibration measurement once every channel's lag
        // is converged: before that the correlation thread publishes zeros
        // (with data_ready set), which read as a perfectly converged
        // calibration if a lag reset lands mid-VERIFYING.
        bool lag_all_converged = true;
        // ...and only if the correlation thread actually measured them: a set
        // computed while the phase machine was still in WAITING_FOR_LAG (or
        // any other non-measuring state) carries placeholder phases.
        bool phases_measured = false;

        {
            std::lock_guard<std::mutex> lock(correlation_result.data_mutex);
            current_sequence = correlation_result.data_sequence;
            if (current_sequence > last_processed_sequence) {
                fresh = correlation_result.data_ready;
                current_lag = correlation_result.lags[channel];
                if (auto it = correlation_result.peak_ratios.find(channel);
                    it != correlation_result.peak_ratios.end())
                    current_peak_ratio = it->second;
                current_phases = correlation_result.phases;
                phases_measured = correlation_result.phases_measured;
                for (const auto& [ch, st] : correlation_result.channel_states) {
                    if (ch != REF_CHANNEL && st != LagCompensatorState::CONVERGED) lag_all_converged = false;
                }
                last_processed_sequence = current_sequence;
            }
        }
        // ...and only while the noise source is on: the phase stages must never
        // calibrate on antenna signals (see the lag gate in
        // process_channel_lag_compensation for the parked states this covers).
        const bool phase_reading = fresh && lag_all_converged && phases_measured &&
                                   bias_tee_enabled.load(std::memory_order_acquire);

        if (current_lag) {
            const auto now = std::chrono::steady_clock::now();
            if (fresh) {
                last_fresh = now;
            } else if (now - last_fresh > std::chrono::milliseconds(SERVO_STALE_MS)) {
                park_stale_servo(channel);
                last_fresh = now;  // don't re-check every tick
            }
        }
        
        // A recalibration deferred because the discrete scanner was hopping
        // (begin_retune_cooldown / handle_settings_change / start_scanner):
        // run it once the scan stops, at the frequency it stopped on. Checked
        // here, before the CONVERGED + FFT-off skip below - that is the normal
        // idle state, and the deferred recal never ran from inside it. A
        // coherence recovery stood down by start_scanner is still in progress:
        // give it its noise source back so it resumes (begin_retune_cooldown
        // would defer to it, and it would sit until the 120 s abort).
        if (channel == (REF_CHANNEL == 0 ? 1 : 0) && !discrete_scanner.enabled.load() &&
            scanner_cal_deferred.exchange(false, std::memory_order_acq_rel)) {
            if (recovery_in_progress.load(std::memory_order_acquire)) {
                if (!bias_tee_enabled.load()) set_bias_tee_all_devices(true, devices);
                std::cout << "Discrete scan stopped: resuming the stood-down coherence recovery" << std::endl;
            } else {
                begin_retune_cooldown("Discrete scan stopped");
            }
        }

        if (current_lag) {
            // Skip ALL compensation processing if calibration is complete AND FFT is disabled
            if (auto current_state = get_phase_compensation_state();
                current_state && *current_state == PhaseCompensatorState::CONVERGED) {
                
                // Check if FFT is enabled (user wants continued processing)
                bool fft_enabled = false;
                {
                    std::lock_guard<std::mutex> fft_lock(fft_control.control_mutex);
                    fft_enabled = fft_control.fft_enabled;
                }
                
                if (!fft_enabled) {
                    // Calibration complete and FFT disabled - stop all compensation processing
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    continue;
                }
                // If FFT is enabled, continue with compensation processing for monitoring
            }
            
            if (fresh) {
                recal_lag_bad = check_lag_during_phase_recal(channel, *current_lag, current_peak_ratio,
                                                             recal_lag_bad, recal_no_peak, correlation_result);
                if (recal_lag_bad == 0) recal_no_peak = 0;
                process_channel_lag_compensation(channel, *current_lag, current_peak_ratio);
            }

            if (channel == (REF_CHANNEL == 0 ? 1 : 0)) {
                if (auto current_state = get_phase_compensation_state()) {
                    switch (*current_state) {
                        case PhaseCompensatorState::WAITING_FOR_STABILITY: {
                            // Frequency stability cooldown (debounce) - wait STABILITY_DELAY_MS
                            // (or the runtime override) before starting calibration
                            if (phase_compensation) {
                                bool should_start_calibration = false;
                                {
                                    std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
                                    // Re-check state after acquiring mutex (TOCTOU protection)
                                    // Another thread may have updated frequency, resetting the timer
                                    if (phase_compensation->state != PhaseCompensatorState::WAITING_FOR_STABILITY) {
                                        break;  // State changed, don't proceed
                                    }

                                    auto now = std::chrono::steady_clock::now();
                                    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        now - phase_compensation->last_frequency_change).count();

                                    int delay_ms = phase_compensation->stability_delay_override_ms.load();
                                    // Never start a calibration while the discrete
                                    // scanner hops - wait for it to stop - nor while
                                    // a client holds the calibration (its scan
                                    // searching; a release expires the wait)
                                    if (elapsed >= delay_ms && !discrete_scanner.enabled.load() && !calibration_held()) {
                                        std::cout << "Frequency stable for " << delay_ms << "ms, starting calibration..." << std::endl;
                                        phase_compensation->cooldown_active = false;
                                        should_start_calibration = true;
                                    }
                                }  // Release mutex before calling handle_settings_change()

                                if (should_start_calibration) {
                                    handle_settings_change();  // This resets to MEASURING_INITIAL_PHASE
                                }
                            }
                            break;
                        }
                        case PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION: {
                            // Manual calibration mode: the phase measurement
                            // starts only in a phase / full step (the idle,
                            // uncalibrated and lag-only states all wait here)
                            if (!manual_phase_start_allowed()) break;
                            // Under data_mutex: the correlation thread writes these
                            // entries and a reconfiguration clears the map
                            bool all_lag_converged;
                            {
                                std::lock_guard<std::mutex> rl(correlation_result.data_mutex);
                                all_lag_converged = std::all_of(correlation_result.channel_states.begin(),
                                    correlation_result.channel_states.end(),
                                    [](const auto& pair) { return pair.second == LagCompensatorState::CONVERGED; });
                            }

                            if (all_lag_converged && phase_compensation) {
                                std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
                                // Re-check state after acquiring mutex (TOCTOU protection)
                                // Another thread may have set WAITING_FOR_STABILITY
                                if (phase_compensation->state != PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION) {
                                    break;  // State changed, don't overwrite
                                }
                                phase_compensation->state = PhaseCompensatorState::MEASURING_INITIAL_PHASE;
                                phase_compensation->stable_nonzero_count = 0;
                                std::cout << "Phase: All channels lag converged" << std::endl;
                                clear_l2_buffer();
                            }
                            break;
                        }
                        case PhaseCompensatorState::MEASURING_INITIAL_PHASE:
                            if (phase_reading) apply_phase_compensation_once(current_phases);
                            break;
                        case PhaseCompensatorState::APPLYING_COMPENSATION:
                            // Increment 1: legacy pass-through. apply_phase_compensation_once
                            // now goes straight to VERIFYING_CONVERGENCE, so this state is no
                            // longer set. Funnel into the verify handler (not an empty flip)
                            // so a stray APPLYING value can never strand the state machine.
                            if (phase_reading) check_phase_convergence(current_phases);
                            break;
                        case PhaseCompensatorState::VERIFYING_CONVERGENCE:
                            if (phase_reading) check_phase_convergence(current_phases);
                            break;
                        case PhaseCompensatorState::MEASURING_PER_BIN: {
                            // Accumulate snapshots (correlation thread), then design the
                            // equalizer FIRs and finish. Bail out and finish WITHOUT the
                            // equalizer (scalar-only, ready stays false) if the user
                            // disabled per-bin, if FFT got turned off (no snapshots will
                            // arrive), or if we time out - so the machine can never hang.
                            const bool enabled = per_bin_cal.enabled.load(std::memory_order_relaxed);
                            const int snaps = per_bin_cal.snapshots.load(std::memory_order_acquire);
                            bool fft_on;
                            {
                                std::lock_guard<std::mutex> fl(fft_control.control_mutex);
                                fft_on = fft_control.fft_enabled;
                            }

                            const bool can_design = enabled && fft_on &&
                                snaps >= PerBinCalibration::REQUIRED_SNAPSHOTS;
                            PerBinCalibration::Taps taps{};
                            const bool design_ok = can_design && design_per_bin_equalizers(taps);

                            std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
                            if (phase_compensation->state != PhaseCompensatorState::MEASURING_PER_BIN)
                                break;  // a recalibration intervened; do not publish

                            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now() - phase_compensation->per_bin_start).count();
                            const bool timed_out = elapsed > 15;

                            // a refused design is final: the same snapshots would be refused again
                            const bool refused = can_design && !design_ok;
                            if (design_ok) {
                                per_bin_cal.publish(taps);
                                // the band-average phase again, on the equalized stream: fold the
                                // next readings in, then verify as after the scalar calibration
                                // (converged -> complete_phase_calibration_locked: per_bin_measured)
                                phase_compensation->per_bin_measured = true;
                                phase_compensation->fold_after_eq = true;
                                phase_compensation->fold_readings = -1;   // skip the first: it may predate the EQ
                                phase_compensation->fold_accum.fill(Complex(0.0f, 0.0f));
                                phase_compensation->state = PhaseCompensatorState::VERIFYING_CONVERGENCE;
                                phase_compensation->checks_since_compensation = 0;
                                phase_compensation->convergence_count = 0;
                                clear_l2_buffer();
                                std::cout << "Phase: per-bin EQ applied - measuring the band-average phase of the "
                                             "equalized stream" << std::endl;
                            } else if (!enabled || !fft_on || timed_out || refused) {
                                std::cout << "Per-bin: finishing without equalizer (enabled=" << enabled
                                          << ", fft_on=" << fft_on << ", timed_out=" << timed_out
                                          << (refused ? ", design refused" : "") << ")" << std::endl;
                                complete_phase_calibration_locked();
                            }
                            // else: keep waiting for more snapshots
                            break;
                        }
                        case PhaseCompensatorState::CONVERGED:
                            // No further phase compensation needed unless user re-enables FFT
                            break;
                    }
                }
            }
        }
        
        // Increment 2: faster cal-tick. 50 ms IS the lag-servo cadence (its 5-reading
        // median, 2-update post-write settle, and 8-update lock counters are tuned for
        // it), so keep it for every channel by default. EXCEPTION: the single channel
        // that drives the phase state machine polls faster (20 ms) WHILE a phase
        // calibration is actively stepping, so the MEASURING/VERIFYING reading gates
        // (which advance once per new correlation set, ~20-40 ms) are not throttled by
        // the tick. Strictly scoped to the driver channel AND the active-cal states, so
        // every other channel / state keeps its load-bearing 50 ms lag-servo cadence.
        int tick_ms = 50;
        if (channel == (REF_CHANNEL == 0 ? 1 : 0)) {
            if (auto st = get_phase_compensation_state(); st &&
                (*st == PhaseCompensatorState::MEASURING_INITIAL_PHASE ||
                 *st == PhaseCompensatorState::APPLYING_COMPENSATION ||
                 *st == PhaseCompensatorState::VERIFYING_CONVERGENCE)) {
                tick_ms = 20;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(tick_ms));
    }
}