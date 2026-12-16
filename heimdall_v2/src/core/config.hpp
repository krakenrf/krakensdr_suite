#pragma once

#include <cstdint>
#include <vector>
#include <string>

extern "C" {
#include "config.h"
}

// Constants from config.h
constexpr float SCALE = 1.0f / 127.5f;
constexpr uint32_t TCP_MAGIC = 0x4D434851;  // 'MCHQ'
constexpr int TCP_DATA_PORT = 8091;
constexpr int TCP_CONTROL_PORT = 8092;
constexpr int RTL_TCP_PORT = 1234;  // Standard rtl_tcp port

// Serial number configuration - channel N is the device with serial
// expected_serials[N]. Defaults to "1000".."1007" (the KrakenSDR factory
// serial convention, extended to the NUM_DEVICES ceiling so the element count
// can be raised to 8 without --serials); overridden at startup by
// --serials s0,s1,... (defined in main.cpp, written only during argument
// parsing - treated as immutable once threads start). Its length is the
// runtime device ceiling: 2 <= active_num_elements <= expected_serials.size()
// <= NUM_DEVICES. Generic RTL-SDR mode (below) replaces it, before any thread
// starts, with the serials of the dongles actually opened (any values,
// duplicates or "" possible - display only; they are never looked up), so
// there 1 <= active_num_elements == expected_serials.size().
extern std::vector<std::string> expected_serials;

// KerberosSDR support modes (set by --kerberos / --kerberos_sw during
// argument parsing; defined in main.cpp - see the comment there).
#include <atomic>
extern std::atomic<bool> kerberos_mode;
extern std::atomic<bool> kerberos_sw_mode;
// Manual calibration (plain --kerberos or calibration mode "manual"): the
// applied calibration is kept across a settings change but no longer matches
// it (8091 header bit 9, 0x200). Cleared when a calibration converges or the
// compensation is cleared.
extern std::atomic<bool> manual_cal_stale;

// --ext_noise: a standard KrakenSDR with an add-on antenna array that has its
// own noise source, powered from the CH0 antenna bias tee (GPIO1 of the
// channel-0 chip). Every noise-source switch (set_bias_tee_all_devices and the
// startup open) drives that bias tee instead of the KrakenSDR's internal noise
// source, which stays OFF; CH0's bias tee is then reserved (not a per-port
// antenna bias tee). Calibration is otherwise unchanged. Defined in main.cpp.
extern std::atomic<bool> external_noise_mode;

// Generic RTL-SDR mode: no KrakenSDR / KerberosSDR attached (fewer than 2 of
// the expected serials), no hardware-variant flag and no --serials given, and
// at least one RTL-SDR on USB. Chosen once in main() before the dongles open,
// never changed afterwards. heimdall then runs the attached dongles (any
// serials, opened by USB index, possibly just one) as INDEPENDENT receivers:
// coherent mode, every calibration and every GPIO write (noise source,
// antenna bias tees - GPIO0 is the antenna bias tee on an RTL-SDR Blog
// dongle) are refused. docs/dev/operating-modes.md. Defined in main.cpp.
extern std::atomic<bool> generic_rtlsdr_mode;
inline bool generic_rtlsdr() { return generic_rtlsdr_mode.load(std::memory_order_relaxed); }

// True when calibration may ONLY be triggered manually: plain --kerberos has
// no way to isolate the noise source from the antennas, so every automatic
// noise-on path must be suppressed. --kerberos_sw restores automatic
// calibration (the CKOVAL switches isolate the antennas).
inline bool kerberos_manual_cal_only() {
    return kerberos_mode.load(std::memory_order_relaxed) &&
           !kerberos_sw_mode.load(std::memory_order_relaxed);
}

// Calibration mode, a setting of coherent mode (docs/dev/manual-calibration.md):
// 0 = auto (default: heimdall calibrates by itself), 1 = manual (the user runs
// each step: noise source, sample sync, phase calibration, apply / clear).
// Persisted (calibration_mode); written only by manual_cal_set_mode() and
// settings::load(). Defined in main.cpp.
extern std::atomic<int> calibration_mode_setting;

// The manual mode with its steps: the setting is manual, on hardware that can
// calibrate (not generic RTL-SDRs) and not plain --kerberos (which keeps its
// own manual workflow: Full Recalibration only, no noise switch).
inline bool manual_calibration_mode() {
    return calibration_mode_setting.load(std::memory_order_relaxed) == 1 &&
           !generic_rtlsdr() && !kerberos_manual_cal_only();
}

// True when calibration may ONLY be started by the user - plain --kerberos or
// manual mode: every AUTOMATIC noise-on / recalibration path checks this
// (startup, retune / gain cooldown, coherence recovery, element-count change,
// the way back to coherent, the periodic check, the scanner). What is
// KerberosSDR-only (header bit 0x100, the "disconnect all antennas" wording,
// the refused noise switch) keeps kerberos_manual_cal_only().
inline bool manual_cal_only() {
    return kerberos_manual_cal_only() || manual_calibration_mode();
}

