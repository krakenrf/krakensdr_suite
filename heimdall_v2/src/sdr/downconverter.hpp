#pragma once

#include <atomic>
#include <cstdint>
#include <string>

// ---- KrakenSDR Wideband (downconverter) variant ----
// The Wideband hardware puts a mixer in front of every tuner, all fed by ONE
// shared LO: an Othernet moRFeus box running in signal-generator mode,
// controlled over USB HID (Silicon Labs USBXpress, VID 0x10C4 / PID 0xEAC9;
// Linux: /dev/hidraw*, Windows: the built-in HID class driver).
// The tuners are parked at the fixed IF (WB_VARIANT_IF_HZ, the hardware IF
// filter's centre) and a "retune" only reprograms the LO, which the mixer
// side (Mix High/Low/Below in the web UI) places around the IF:
//
//   high:  LO = IF + RF  (difference product LO - RF lands at the IF,
//          spectrum arrives mirrored; corrected in software), RF 24-4132 MHz (picked
//          automatically below WB_SIDE_CROSSOVER_HZ)
//   low:   LO = IF - RF  (sum product LO + RF lands at the IF, upright),
//          RF 24-1183 MHz
//   below: LO = RF - IF  (LO below the RF; difference product RF - LO lands
//          at the IF, upright), RF 1353-6668 MHz - the only side that
//          reaches past the synthesizer ceiling, up to IF + LO_MAX (picked
//          automatically from WB_SIDE_CROSSOVER_HZ up)
//
// For any LO both RF = LO - IF and RF = LO + IF fold into the IF; the side
// choice decides which is the wanted signal and which the image (2*IF away).
//
// This is a distinct feature from OperatingMode::WIDEBAND_SCAN (which spreads
// the tuners across different frequencies for spectrum scanning) - the two
// are mutually exclusive because the variant requires all tuners at the IF.

enum class MixerSide : int {
    HIGH  = 0,  // LO = IF + RF
    LOW   = 1,  // LO = IF - RF
    BELOW = 2,  // LO = RF - IF
};

// Wire/UI name: "high" / "low" / "below" (set_mixer_side command, status JSON)
const char* mixer_side_name(MixerSide side);

struct Downconverter {
    std::atomic<bool> enabled{false};     // set once at startup by --wideband
    std::atomic<MixerSide> side{MixerSide::HIGH};
    std::atomic<uint64_t> lo_hz{0};       // last LO actually programmed
    std::atomic<int> lo_current{3};       // LO output drive current 0-7 (WB_LO_CURRENT
                                          // default, runtime set_lo_current command)

    // The Wideband front end has three concentric antenna rings selected by
    // on-board RF switches (GPIO1-6 of the channel-0 RTL2832U); the same
    // switch bank routes the calibration noise source into the receive path
    // (see wideband_set_noise_path in sdr_init.cpp).
    std::atomic<int> array_select{0};     // 0 = outer, 1 = center, 2 = inner

    // High-side injection (LO above the RF) conjugates the complex baseband
    // (mirrored spectrum, negated inter-channel phases). The conversion hot
    // loop un-mirrors it by negating Q when this is true, so everything
    // downstream - our own correlation/phase cal, the TCP broadcast, the DoA
    // client - sees a normally-oriented signal with the true RF steering
    // phases. Low (sum product) and below (LO under the RF) arrive upright.
    bool spectral_inversion_active() const {
        return enabled.load(std::memory_order_relaxed) &&
               side.load(std::memory_order_relaxed) == MixerSide::HIGH;
    }
};

extern Downconverter downconverter;

// ---- Front-end profile: which downconverter hardware --wideband* selected ----
// KRAKEN_WB (--wideband): the KrakenSDR Wideband board - three mixer sides,
// three antenna rings, IF 1268 MHz. ARRAY_2G4 (--wideband_2G4): Array-2400 -
// below side only, one array, IF 1420 MHz, its own noise source on the CH0
// GPIOs (config.h WB2G4_*). Chosen once at startup, before downconverter_init.
enum class WbVariant : int { KRAKEN_WB = 0, ARRAY_2G4 = 1 };
struct WbProfile {
    WbVariant id;
    const char* name;        // status JSON "variant": "wideband" / "wideband_2G4"
    const char* label;       // human-readable board name
    uint64_t if_hz;          // tuners parked here
    uint64_t lo_min_hz, lo_max_hz;
    uint64_t rf_min_hz, rf_max_hz;   // tunable RF (union over the allowed sides)
    bool below_only;         // single mixer side (LO = RF - IF)
    bool ring_switching;     // three switchable antenna rings
    bool internal_noise;     // the KrakenSDR's own GPIO0 noise source is used
    bool board_sensors;      // INA219 + humidity sensor on the board (telemetry poller)
    int noise_gpio[6];       // CH0 GPIO1-6, noise routed (single-array boards)
    int antenna_gpio[6];     // CH0 GPIO1-6, antennas routed
};
const WbProfile& wb_profile();
void wb_set_profile(WbVariant v);

// Open the LO synthesizer and program it for initial_rf_hz on the current
// side, after the drive current and generator mode (function 130 = 1:
// without it the board only gets the mixer's LO leakage; status fw.lo_mode
// says what the board answered). A device reopened later (USB replug) gets
// all three again. Call once at startup (after --wideband set
// downconverter.enabled). Returns false if the device is missing/unopenable -
// wideband mode cannot run without its LO.
bool downconverter_init(uint64_t initial_rf_hz);
// Clean exit: saves LO, drive current and generator mode as the board's
// power-on default (fw >= WB_MIN_SENSOR_FW), then releases the device.
void downconverter_close();

// Achievable RF range for a given injection side, derived from the moRFeus LO
// limits and the fixed IF.
void downconverter_rf_range(MixerSide side, uint64_t& min_hz, uint64_t& max_hz);
bool downconverter_rf_valid(uint64_t rf_hz, MixerSide side);

// RF span reachable on SOME side (union of the three) - the valid range for
// retunes now that the side auto-switches when the current one can't reach
// the requested RF.
void downconverter_rf_union_range(uint64_t& min_hz, uint64_t& max_hz);

// Preferred side for an RF: high below WB_SIDE_CROSSOVER_HZ, below from it
// up (the high side's conversion gain falls off as its LO climbs; low is a
// strict subset of high's range and only ever a manual choice).
MixerSide downconverter_auto_side(uint64_t rf_hz);

// Side for a retune from prev_rf_hz to rf_hz: the current side (it may be a
// manual choice) as long as it reaches the RF and the retune stays on one
// side of WB_SIDE_CROSSOVER_HZ; the preferred side when it cannot reach the
// RF or the retune crosses the crossover.
MixerSide downconverter_side_for_retune(MixerSide current, uint64_t prev_rf_hz, uint64_t rf_hz);

// Antenna ring dictated by the RF: 0 = outer (< WB_RING_CENTER_MIN_HZ),
// 1 = center (< WB_RING_INNER_MIN_HZ), 2 = inner.
int wb_ring_for_rf(uint64_t rf_hz);

// Program the LO so rf_hz lands on the IF using the current side. Returns
// false (and leaves the LO untouched) if rf_hz is outside the side's range or
// the HID write fails.
bool downconverter_apply_rf(uint64_t rf_hz);

// Switch injection side and reprogram the LO for rf_hz on the new side. The
// side only changes if the LO write succeeds (false = nothing changed). May flip the spectral-inversion correction; the caller is responsible for
// triggering a phase recalibration (the LO distribution phases move).
bool downconverter_set_side(MixerSide side, uint64_t rf_hz);

// Set the LO output drive current (0-7). Shared by all mixers (one LO), so a
// change is common-mode across channels and needs no phase recalibration.
bool downconverter_set_current(int current);

// ---- Board MCU firmware and telemetry (fw-krakendown, Testunit_3v0 / 3v2) ----
// The MCU answers every 17-byte command with a 16-byte input report
// [cmd][addr][8 data bytes]... or "Invalid param." for an address it does
// not know. heimdall reads every reply (a stale reply can never be taken for
// a later one), tunes with 's' (RAM only, no Flash wear) and probes the
// firmware version ('r' 136) at start. On fw >= WB_MIN_SENSOR_FW a 1 Hz
// poller reads the INA219 (input current / voltage) and the humidity sensor
// (SHT4x on 3v2, Si7020 on 3v0); every query goes through the same mutex as
// the retunes, and a retune never waits for more than one query.

// fw date code (0 = older than fw20261109, which has no version readout;
// -1 = no answer) and build number (0 before fw20261110.3)
int64_t downconverter_fw_date();
uint32_t downconverter_fw_build();

// The fields appended to the status JSON "downconverter" object: ,"fw":{..}
// and ,"telemetry":{..} (revision, vin_v, iin_a, temp_c, rh_pct, alarms ...).
// Empty when the downconverter is not enabled.
std::string downconverter_status_json_fields();

// One status line for the terminal dashboard, e.g.
// "3v0  4.76 V  2.83 A  36.2 C  16 %RH  fw20261110.3"; empty if no telemetry.
std::string downconverter_telemetry_line();

