#pragma once

// Lag shift (docs/dev/manual-calibration.md, *Lag shift and scramble*): moves
// each channel's sample stream by a chosen number of samples, by running its
// sample-clock correction register (the lag servo's actuator) at a fixed
// rate for a timed span, then writing it back to exactly 0. Used with manual
// calibration to scramble the lags the sample sync removed.
//
// The commands (8092 shift_lags / scramble_lags / cancel_lag_shift, 8070
// CAL_SCRAMBLE) and their preconditions are in manual_calibration.cpp; this
// module runs the shift: its timer thread ends each channel's span, and every
// event that must stop a running shift calls lag_shift_cancel().
//
// Locks: shift_mutex (file-local), taken after manual_mutex and settings_mutex
// and before a channel's compensation_mutex, correlation_result.data_mutex
// and device_io_mutex. Nothing here takes manual_mutex or settings_mutex.

#include <string>
#include <vector>

// The register's steps and range (the fork: 2^-24 per count, +-0x1FFF counts)
constexpr double LAG_SHIFT_REG_STEP = 1.0 / 16777216.0;
constexpr int LAG_SHIFT_REG_MAX_COUNTS = 0x1FFF;
// |shift| per channel (samples) and the default rate (ppm of the sample clock)
// (the lag correlation reaches +-NUM_SAMPLES = 16384 and needs an overlap
// of ~1000 samples for a clear peak)
constexpr double LAG_SHIFT_MAX_SAMPLES = 10000.0;
constexpr double LAG_SHIFT_DEFAULT_PPM = 50.0;
// A scramble without a ppm: at least the default, faster for a long way (done
// in ~8 s), at most the lag servo's own ceiling (6000 counts, 858 samples/s)
constexpr double LAG_SHIFT_AUTO_SECONDS = 8.0;
constexpr double LAG_SHIFT_AUTO_MAX_PPM = 6000 * LAG_SHIFT_REG_STEP * 1e6;
// The longest a shift may run (s): a tiny ppm would block the steps for hours
constexpr double LAG_SHIFT_MAX_SECONDS = 120.0;

// Starts a shift. samples[i] = channel i's shift (index REF_CHANNEL is 0;
// shorter than the channel count: the rest 0), ppm > 0 (clamped to the
// register). The caller has checked the preconditions (manual_calibration.cpp,
// under manual_mutex). Returns "" (started; `reply` = the reply's JSON fields,
// each with a leading comma) or the reason it was refused.
std::string lag_shift_begin(const std::vector<double>& samples, double ppm, std::string& reply);

// A shift runs (some channel's register is still off zero). Lock-free.
bool lag_shift_active();

// Every register of a running shift back to 0 now; the part moved so far
// stays. `reason` goes to the log and the status. False if none ran.
bool lag_shift_cancel(const char* reason);
// The channels were sample-synchronised (a lag step done, automatic mode, a
// reopen): what earlier shifts moved no longer counts against the bound
// (|moved since the sync + the shift| <= LAG_SHIFT_MAX_SAMPLES per channel).
void lag_shift_note_synced();
// What the shifts moved each channel since its last sample sync (samples)
std::vector<double> lag_shift_since_sync(int channels);

// The status fields (leading commas): "lag_shift":{...} and
// "channel_sample_corr_ppm":[...] for the active channels.
std::string lag_shift_status_fields();
