#pragma once

// Lightweight persistence for runtime-toggleable settings.
//
// Stores a small key=value text file (heimdall_settings.conf) in the working
// directory so user choices survive restarts. Currently persists:
//   - per_bin_eq_ls12        : the per-bin phase EQ toggle (default ON; the old per_bin_eq key is ignored)
//   - periodic_recal_enabled : periodic calibration check on/off (default ON)
//   - periodic_recal_minutes : periodic calibration check period in minutes (default 5)
//   - calibration_mode       : auto (default) / manual - coherent mode's calibration
//                              (docs/dev/manual-calibration.md)
//   - antenna_bias_tee_mask  : per-port antenna bias tee bitmask, bit N = channel N
//                              (default 0 = all OFF; applied once devices are open)
//   - num_elements           : active element/device count chosen via the web UI
//                              (0/absent = unset; an explicit -n flag overrides it)
//   - center_freq / gain     : the last user tuning (Hz / tenths of dB, -1 = auto),
//                              restored before the dongles open - a crash restart
//                              used to come back at the compiled-in 100 MHz
//   - operating_mode         : coherent / wideband / independent / sweep,
//                              re-entered once the devices are open
//                              (restore_operating_mode)
//   - tuner_freq<N> / tuner_gain<N> : independent mode's per-tuner tuning
//   - generic_tuner_freq<N> / generic_tuner_gain<N> : the same in generic
//                              RTL-SDR mode (kept apart from the KrakenSDR's)
//   - sweep_first_center_hz / sweep_step_hz / sweep_steps / sweep_tuners
//     / sweep_dwell_ms / sweep_settle_ms : sweep mode's plan (set_sweep; the
//                              dwell and settle only when not the default,
//                              so a new default applies; run is not saved -
//                              entering the mode runs)
//   - station_callsign / station_color : the station identity kraken_doa
//                              sends (set_station_identity; the callsign as a
//                              JSON string literal, "" / none = never set;
//                              core/station_identity.hpp)
//
// load() is called once at startup (before calibration begins) and applies the
// saved values to the global state; save() is called whenever a persisted
// setting changes. Both are thread-safe and degrade gracefully (a missing or
// unreadable file just leaves the compiled-in defaults in place).
#include <atomic>
#include <cstdint>

namespace settings {

// Settings file path (relative to the working directory, like index.html).
constexpr const char* FILE_PATH = "heimdall_settings.conf";

// The user's chosen element count: loaded from the settings file (0 = never
// chosen) and updated when the count is changed at runtime (web UI / control
// port). main() resolves the startup count as: -n flag > --kerberos (4) >
// this > devices detected. save() writes THIS, not active_num_elements, so a
// count given by -n / --kerberos only lasts for that run.
extern std::atomic<int> persisted_num_elements;

// The last user tuning (frequency Hz, gain tenths of dB or -1 = auto; 0 /
// -999 = none). note_tuning() records a successful retune; the tuning is
// written once it has been stable for TUNING_SAVE_DELAY_MS (save_tuning_if_due,
// called periodically) - a continuous scan retunes every few seconds and must
// not rewrite the file each time.
extern std::atomic<uint64_t> persisted_frequency;
extern std::atomic<int> persisted_gain;
constexpr long long TUNING_SAVE_DELAY_MS = 10000;
void note_tuning(uint64_t frequency_hz, int gain);
void save_tuning_if_due();

// The operating mode (0 coherent, 1 wideband, 2 independent, 3 sweep) and independent
// mode's per-tuner tuning (Hz / tenths of dB; 0 / -999 = none). note_mode()
// takes them from the live state and saves with the same debounce as
// note_tuning; load() only fills these, main() re-enters the mode.
extern std::atomic<int> persisted_mode;
extern std::atomic<uint32_t> persisted_tuner_freq[8];
extern std::atomic<int> persisted_tuner_gain[8];
// Generic RTL-SDR mode keeps its per-tuner tuning apart (generic_tuner_freq<N>
// / generic_tuner_gain<N>): there note_mode() saves only these and never the
// operating mode or the KrakenSDR's tuner_* keys, so a KrakenSDR plugged back
// in starts as it did before.
extern std::atomic<uint32_t> persisted_generic_tuner_freq[8];
extern std::atomic<int> persisted_generic_tuner_gain[8];
void note_mode();
// Sweep mode's plan changed (set_sweep): saved with the same debounce. The
// plan itself lives in sweep_state (types.hpp), which load() fills.
void note_sweep();

// Read the settings file (if present) and apply known keys to the globals.
void load();

// Write all persisted settings to disk (overwrites the file).
void save();

}  // namespace settings
