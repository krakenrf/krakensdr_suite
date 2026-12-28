#pragma once

// Manual calibration mode (docs/dev/manual-calibration.md): a setting of
// coherent mode (calibration_mode auto | manual, core/config.hpp) in which
// heimdall never calibrates on its own and the user drives every stage -
// the noise source, the sample sync (lag servo), the phase calibration, and
// switching between the raw stream and the last measured compensation.
//
// The steps run the existing lag / phase machines (compensation.cpp); this
// module only decides WHEN they may advance (the gates below), starts and
// supervises a step, and keeps the last measurement for Apply / Clear.
//
// Threads: the commands come from the 8092 thread and the uWS loop; a running
// step is supervised by the coherence watchdog (manual_cal_tick, every
// 100 ms). One mutex (manual_mutex, file-local) serialises every change of
// the manual state; lock order: manual_mutex -> phase state_mutex ->
// fft_control -> device_io_mutex. Nothing takes manual_mutex while holding
// one of the others: the gates and the hooks called under state_mutex read
// atomics only.

#include <string>
#include <vector>

// MEASURE: the phase step without applying - what was applied before (a
// correction or none) comes back when it ends, the result waits for Apply.
enum class ManualStep : int { NONE = 0, LAG = 1, PHASE = 2, FULL = 3, MEASURE = 4 };
const char* manual_step_name(ManualStep s);

// ---- Commands (8092 and 8070 share them). Each returns "" when done /
// started, else the reason it was refused (plain text, no quotes). `msg`
// gets a short success text for the reply.
std::string manual_cal_set_mode(bool manual, std::string& msg);
std::string manual_cal_set_noise(bool on, std::string& msg);
std::string manual_cal_start_step(ManualStep step, std::string& msg);
std::string manual_cal_apply(std::string& msg);
std::string manual_cal_clear(std::string& msg);
// Lag shift / scramble (lag_shift.hpp): allowed with manual calibration
// (manual mode or plain --kerberos), coherent mode, nothing calibrating.
// `fields` gets the reply's extra JSON fields (leading commas).
std::string manual_cal_shift_lags(const std::vector<double>& samples, double ppm, std::string& msg,
                                  std::string& fields);
// Every channel to a random lag within +-max_samples of its last sample sync
// (not on top of an earlier scramble). ppm NaN = invalid, 0 = by the distance.
std::string manual_cal_scramble_lags(double max_samples, double ppm, std::string& msg, std::string& fields);
std::string manual_cal_cancel_lag_shift(std::string& msg);

// ---- Gates (lock-free; read by the lag / phase / correlation threads).
// The running step (NONE outside manual mode).
ManualStep manual_step_running();
// The lag servo may acquire: not manual mode, or a sync / full step runs.
bool manual_lag_acquisition_allowed();
// WAITING_FOR_LAG_COMPLETION may move on to the phase measurement: not
// manual mode, or a phase / full step runs.
bool manual_phase_start_allowed();
// A phase / measure / full step runs: a settings change restarts its phase stage
// (recovery_settings_changed), and the phase calibration's end leaves the
// noise source and the FFT to the step (complete_phase_calibration_locked).
bool manual_step_owns_phase();

// ---- Hooks
// A frequency / gain / mixer-side / ring / per-bin EQ change, a scanner hop:
// the saved measurement no longer matches the hardware (atomic, any thread).
void manual_cal_note_settings_changed();
// A phase step found a channel's lag out of tolerance (lag thread): the step
// fails with this reason at the watchdog's next tick.
void manual_cal_post_failure(const std::string& why);
// Check Calibration in manual mode (periodic monitor thread): taken only when
// no step runs; while it is held the steps, the noise switch and Apply /
// Clear are refused (the check restores the noise source and FFT itself).
bool manual_cal_try_begin_check();
void manual_cal_end_check();

// The coherence watchdog's tick (watchdog thread; not during an element-count
// change): supervises a running step - done, failed, timed out, cancelled.
void manual_cal_tick();

// The calibration state for the status ("uncalibrated", "calibrating",
// "calibrated", "stale"); meaningful with manual_cal_only().
const char* manual_calibration_state();

// Park in the uncalibrated idle state (was kerberos_enter_uncalibrated): lag
// and phase machines reset, identity compensation, every stream flushed (the
// flush re-pairs them), a running step stopped. `park_noise_fft` (plain
// --kerberos always, and the startup): noise source and FFT off; otherwise
// the user's noise source and FFT stay as they are. Used at startup, after a
// coherence loss, an element-count change and the way back to coherent mode.
void manual_enter_uncalibrated(const char* reason, bool park_noise_fft = false);

// The status fields shared by the 8092 status JSON and the web STATE message,
// with a leading comma: "calibration_mode", "manual_calibration" {...},
// "channel_lag", "channel_lag_state", "channel_measured", "lag_shift",
// "channel_sample_corr_ppm".
std::string manual_cal_status_fields();
