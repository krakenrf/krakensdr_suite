/*
 * Heimdall Minimal Configuration
 * Optimized implementation with int16_t IQ samples and ARM NEON
 * Edit these values to customize system behavior
 */

#ifndef CONFIG_H
#define CONFIG_H

// ========================================================================
// OPTIMIZATION SETTINGS
// ========================================================================

// The implementation uses optimized int16_t IQ samples for:
// - 50% memory bandwidth reduction vs float complex
// - ARM NEON vectorization (8x int16 vs 4x float32 per instruction)
// - Better cache utilization and power efficiency
// - Automatic fallback to scalar code on non-ARM platforms

// ========================================================================
// RTL-SDR CONFIGURATION
// ========================================================================

// Maximum number of RTL-SDR devices (compile-time CEILING - sizes the static
// per-channel state). The number actually opened/used at runtime is
// active_num_elements: the -n flag or the web UI's element-count selector,
// bounded by this ceiling AND by the length of the expected-serials list
// (--serials flag, default "1000".."1007" in main.cpp).
#define NUM_DEVICES 8

// Reference channel (0-based index)
#define REF_CHANNEL 0

// RF Settings
#define CENTER_FREQ     100000000   // 100 MHz center frequency
#define SAMPLE_RATE     2400000     // 2.4 MSPS sample rate
#define GAIN            496         // 49.6 dB gain (value * 10)
// R820T IF VGA, FIXED as stock osmocom librtlsdr does (VGA gain = -12 dB +
// 3.5 dB * index): index 8 = 16.3 dB with manual gain, 11 = 26.5 dB with tuner
// AGC. The krakenrf librtlsdr fork otherwise leaves the VGA under the RTL2832's
// AGC loop even in manual gain mode, so each dongle's gain hunted (up to
// ~2.5 dB between snapshots) and ramped ~10 dB when the noise source came on.
// The SAME step is used for calibration and operation on purpose: changing the
// VGA step shifts each dongle's phase differently (measured 2026-09-30: ~1 deg
// at step 1, up to ~8 deg at step 0 vs step 8), so switching it down while the
// noise source is on (to stop it clipping) was rejected. At this step the noise
// source clips ~13% of samples, costing <= ~0.26 deg of phase (simulated). The
// RF gain does not reduce the noise-source level (it also compresses the tuner
// front end); strong antenna signals may need a lower RF gain (e.g. 42 dB).
// Runtime override: control port {"command":"set_if_vga","index":N}; it holds
// across gain changes until the next restart (status JSON settings.if_vga_index).
#define R820T_IF_VGA_MANUAL_IDX 8
#define R820T_IF_VGA_AUTO_IDX   11
#define RTL_TUNER_MIN_HZ 24000000ULL    // R820T/R860 tuning range; every retune
#define RTL_TUNER_MAX_HZ 1766000000ULL  // path checks it (rf_frequency_range())

// ========================================================================
// SWEEP MODE (OperatingMode::SWEEP, docs/dev/operating-modes.md "Sweep mode")
// ========================================================================
// The chosen tuners hop through a plan of hop centres (8092 set_sweep) so a
// client can stitch one wide spectrum out of the hops. A hop: the 8091
// header's retuning flag on -> flush -> retune -> SWEEP_SETTLE_MS -> gate
// (each dongle drops its packets up to the last that can hold a sample from
// before the settle's end) -> flag off -> dwell. SWEEP_SETTLE_MS: on the
// KrakenSDR (x86 PC, 2026-11-20 / 21) settle 0 already held - the first
// valid set after a hop showed nothing of the previous hop, against a
// station 16-24 dB over the floor. What the gate guarantees is "taken at or
// after retune end + settle - L*", L* = that dongle's fastest USB delivery
// (~1 ms on the PC; a Raspberry Pi and a reader that runs behind under load
// are NOT measured), so the settle is the margin over L*. Default 2 ms: the
// stream measured clean at settle 0 already (i.e. from ~1 ms BEFORE the tune
// call returns - the PLL is written one control transfer or more before
// that), so 2 leaves ~3 ms over the measured-clean point; and with the
// receiver attached a settle of 5 pushes the first packet that counts one
// packet period later in nearly every hop (28 ms a round against 21: the
// whole range with 5 tuners 5.1 s against 4.0 s, 2026-11-21). A host where
// t_contrast.py shows the previous hop in the first valid packet needs more
// (set_sweep settle_ms, or this constant). Numbers in the doc.
#define SWEEP_SETTLE_MS          2      // default settle, ms (set_sweep settle_ms 0-1000)
#define SWEEP_SETTLE_MAX_MS      1000
// The dwell is whole USB packets of valid data per tuner and hop: dwell_ms
// asks for at least that much, a hop delivers sweep_hop_packets(dwell_ms) =
// ceil(dwell_ms x SAMPLE_RATE / (1000 x NUM_SAMPLES)) packets (6.83 ms each:
// 5 -> 1, 10 -> 2, 20 -> 3, 50 -> 8, 100 -> 15) and moves on as soon as the
// last has gone out on 8091 (status "hop_packets").
// Default 5 ms = ONE packet a hop (2026-11-21, was 20 = 3): the fastest sweep
// (24-1765 MHz with 5 tuners 4.3 s against 6.6 s at 20), and a packet still
// gives the client its 8 averaged FFT frames at the resolution it picks.
#define SWEEP_DWELL_MS           5      // default dwell, ms (set_sweep dwell_ms; the contract): 1 packet
#define SWEEP_DWELL_MIN_MS       5
#define SWEEP_DWELL_MAX_MS       5000
// A hop waits for its packets at most this much longer than they take (a
// stalled stream must not stop the sweep)
#define SWEEP_DWELL_GRACE_MS     250
// Gain by region (set_sweep_gains): at most this many points (borders) in the table
#define SWEEP_GAIN_POINTS_MAX    64u
// The conversion worker's wait slice in sweep mode (sdr_pipeline.cpp): it
// re-reads the flush epoch this often, so the first set after a hop's flush
// is not dropped as converted across it
#define SWEEP_CONVERT_WAIT_MS    2
#define SWEEP_STEP_HZ            1912500ULL   // the contract's hop spacing (51/64 of 2.4 MHz)
#define SWEEP_STEP_MIN_HZ        100000ULL
#define SWEEP_STEP_MAX_HZ        2400000ULL
#define SWEEP_STEPS_MAX          20000
// The plan before any set_sweep: 88-108 MHz (FM broadcast), every tuner
#define SWEEP_DEFAULT_START_HZ   88000000ULL
#define SWEEP_DEFAULT_STEPS      11     // ceil(20 MHz / SWEEP_STEP_HZ)

// ========================================================================
// KRAKENSDR WIDEBAND (DOWNCONVERTER) VARIANT
// ========================================================================
// The KrakenSDR Wideband hardware variant places a mixer in front of every
// tuner, all driven by ONE shared LO (an on-board synthesizer speaking the
// moRFeus USB HID protocol, VID/PID 10c4:eac9, custom "WB fw" firmware). The
// tuners sit at a fixed IF (the hardware IF filter is centred there) and
// retuning means reprogramming the LO, which the mixer side places around
// the IF: LO = IF + RF (high side, spectrum inverted), LO = IF - RF (low
// side, upright) or LO = RF - IF (below - LO under the RF, upright; the only
// side reaching past the synthesizer ceiling, RF up to IF + LO_MAX =
// 6668 MHz). Activated at runtime with --wideband; these constants only take
// effect in that mode.

#define WB_VARIANT_IF_HZ    1268000000ULL  // fixed IF the tuners are parked at
#define WB_LO_MIN_HZ        85000000ULL    // synthesizer LO limits (moRFeus-class)
#define WB_LO_MAX_HZ        5400000000ULL
// Automatic mixer side: high below this RF, below from it up. Measured on the
// 3v0 board (common CW into all five inputs, same RF on both sides): the high
// side loses conversion gain as its LO climbs - 16 dB behind the below side at
// 2300 MHz (LO 3568), 38 dB at 3600, no usable signal from 3900 (LO > 5.1
// GHz) - while the below side is level with it or better from 1700 MHz up.
// Must match the client's WB_SIDE_CROSSOVER_HZ.
#define WB_SIDE_CROSSOVER_HZ 2200000000ULL
#define WB_LO_CURRENT       3              // default LO output drive current (0-7),
                                           // runtime-adjustable from the client UI
#define WB_RF_MIN_HZ        24000000ULL    // lowest RF the front end usefully passes

// Board MCU (EFM8 behind the moRFeus VID/PID, fw-krakendown). Retunes use
// 's' (RAM only); 'w' also saves to the MCU Flash (8-page ring, ~160k saves
// in the board's life) and is sent only at a clean exit, once, so the board
// powers up at the last LO. 0 disables that save.
#define WB_SAVE_LO_ON_EXIT  1
#define WB_HID_REPLY_MS     100            // reply timeout per HID command
// Board telemetry (INA219 input current / voltage, SHT4x or Si7020 temperature
// and humidity), polled only on firmware >= WB_MIN_SENSOR_FW: older
// firmware rewrote its Flash on every read.
#define WB_MIN_SENSOR_FW    20261109
#define WB_MIN_SI70XX_FW    20261110       // Si7020 (Testunit_3v0) driver
#define WB_TELEMETRY_PERIOD_MS 1000
#define WB_R_SHUNT_MOHM     0              // R6: 0 = auto (3v0 100, 3v2 10 mOhm)

// Antenna ring auto-selection: the three concentric rings are frequency-
// scaled copies of the array, picked by the tuned RF (outer below CENTER_MIN,
// center below INNER_MIN, inner above). Must match the client's constants.
#define WB_RING_CENTER_MIN_HZ 1000000000ULL   // outer ring below 1 GHz
#define WB_RING_INNER_MIN_HZ  2500000000ULL   // center ring below 2.5 GHz, inner above

// --wideband_2G4: Array-2400, a cut-down Wideband front end for the 2.4 GHz
// band in front of a standard KrakenSDR (all five channels CH0-CH4 carry RF).
// One fixed mixer side (below: LO = RF - IF, upright), a 1420 MHz SAW IF, an
// embedded moRFeus-class LO on the same HID protocol, one antenna array (no
// ring switching). Its own noise source and RF switches hang off GPIO1-6 of
// the channel-0 RTL2832U (GPIO1 = the CH0 bias tee); the KrakenSDR's internal
// noise source (GPIO0) stays off. LO span measured on the first unit
// (2026-12-04): 930-1120 MHz within +-3 dB -> RF 2350-2540 MHz (RF -3 dB
// passband 2380-2525 MHz). Must match the client's WB2G4_* constants.
#define WB2G4_IF_HZ          1420000000ULL
#define WB2G4_LO_MIN_HZ       930000000ULL
#define WB2G4_LO_MAX_HZ      1120000000ULL
#define WB2G4_DEFAULT_RF_HZ  2450000000ULL   // startup RF when the saved one is out of range
// --wideband_2G4 runs the KrakenSDR at a low RF gain (~8-20 dB). With the IF VGA at
// step 8 the receiver noise in the 8-bit stream is then ~0.5 LSB rms (undithered):
// weak narrowband signals get a 10-25 deg quantisation phase error that changes
// with every R820T tune / restart. Step 11 (+10.5 dB, ~1.1 LSB) removes it
// (Array-2400 restart spread 15-28 deg -> 1-3 deg; docs/dev/if-vga-quantization).
#define WB2G4_IF_VGA_MANUAL_IDX 11
// CH0-chip GPIO1..GPIO6 = the KrakenSDR's CH0..CH4 bias tees (GPIO6 unused).
// Array-2400 as built: the board runs from USB (the KrakenSDR bias tees
// can't supply its current), LNAs and RF switch always powered; only the CH0
// bias tee (GPIO1) is used - noise source VDD + NOISE_CTRL, which also
// throws the noise / antenna switch. The CH1-CH4 bias-tee inputs end in a
// choke and a test point. (The schematic's LNA bypass / LNA enable / switch
// VDD on GPIO2-5 are not fitted.)
#define WB2G4_NOISE_GPIO     {1, 0, 0, 0, 0, 0}
#define WB2G4_ANTENNA_GPIO   {0, 0, 0, 0, 0, 0}

// Sample Processing
#define NUM_SAMPLES     16384       // Samples per FFT (power of 2)
#define CORRELATION_SIZE (NUM_SAMPLES * 2)  // Zero-padded correlation size

// Buffer Management
#define BUFFER_SIZE     100          // Number of sample sets to buffer (L1 depth cap)

// L2-raw staging depth cap (#4). The conversion worker drains this queue IN
// ORDER (every set must reach the TCP streamers), so a deep queue would add
// real latency to the lag loop. Keep it shallow: it only smooths conversion
// jitter; under sustained overload whole aligned sets drop here (coherence-safe)
// and latency stays bounded (~L2_RAW_MAX * NUM_SAMPLES / SAMPLE_RATE seconds).
// The per-device sample pool is sized to cover L1 + L2-raw in-flight buffers.
#define L2_RAW_MAX      16

// Conversion threads: the conversion worker converts a set's channels in
// parallel on itself plus (N - 1) helper threads (`convert1`, `convert2`, ...),
// joined before the next set, so sets stay in order. 0 = automatic: CPUs - 1,
// at most 3 (convert_thread_config() in sdr_pipeline.cpp); > 0 = that many,
// 1 = the serial loop. The environment variable HEIMDALL_CONVERT_THREADS
// overrides it at startup.
// Measurements: docs/dev/architecture.md *Parallel conversion*.
#define CONVERT_THREADS 0

// Conversion block: a channel's set is converted in blocks of this many
// samples, each through every stage (IQ -> complex, the trim, the per-bin EQ)
// before the next, so a thread's buffers stay small (cache). 0 = the whole set
// at once. The output does not depend on it (every stage reads its history
// from in front of the block). The environment variable HEIMDALL_CONVERT_BLOCK
// overrides it at startup. Measurements: docs/dev/architecture.md *Parallel
// conversion*.
#define CONVERT_BLOCK 2048

// C5: tighter L2-raw staging cap used ONLY while a coherent calibration is active
// (phase not yet CONVERGED). Bounds the conversion-feedback latency the lag servo /
// phase cal see if the conversion worker saturates during cal (16 sets ~109 ms ->
// 4 sets ~27 ms @ 2.4 MSPS = fresher data into the loops). Restored to L2_RAW_MAX
// once CONVERGED for the steady-state overflow cushion. The buffer pools stay sized
// at L2_RAW_MAX (over-provisioned), so a smaller RUNTIME cap only drops the same
// coherence-safe whole aligned sets sooner. Zero effect when conversion keeps up.
#define L2_RAW_CAL_MAX  4

// ========================================================================
// COMMUNICATION CONFIGURATION
// ========================================================================

// Web interface port (HTTP + WebSocket)
#define WEB_PORT        8070

// ========================================================================
// PERFORMANCE TUNING
// ========================================================================

// Realtime (SCHED_RR) priorities for the time-critical ingest threads. These
// resist CFS preemption under load (the cause of USB FIFO overflow). Applied
// best-effort: if the process can't get realtime scheduling it runs at normal
// priority. USB readers > sample drain so reads always win a core. The
// conversion worker deliberately runs at NORMAL priority (it can fall behind
// safely, and at RT its malloc/mutex use would priority-invert against the web/
// correlation threads), so it has no RT priority here.
#define RT_PRIO_USB_READER      20  // per-device librtlsdr async reader threads
#define RT_PRIO_SAMPLE_DRAIN    15  // L1 -> L2-raw aligned-collection thread

// librtlsdr async USB transfer buffers (buf_num passed to rtlsdr_read_async).
// 0 = library default (15 x 32 KB ~= 102 ms cushion @ 2.4 MSPS). A larger ring
// widens the window the reader thread may stall before the RTL2832 FIFO drops
// samples; 32 ~= 218 ms at the cost of harmless latency and ~1 MB/device.
#define RTL_USB_BUF_COUNT       32

// Stream start (docs/dev/calibration.md, *Stream start*). With the fork's
// FIFO hold (Linux) the streams start together once every USB reader has
// queued its transfers, without it the readers start together once all wait
// at the start gate - at most this long after the readers were created (a
// reader later than that starts late). STARTUP_FLUSH_WAIT_MS bounds how long
// the sample drain waits for every stream's first two packets before its
// startup flush, which pairs the streams' buffers by arrival time.
#define STREAM_START_WAIT_MS    1000
#define STARTUP_FLUSH_WAIT_MS   1000

// Bound on consecutive per-device L1 read timeouts in the sample drain before
// declaring coherence lost. At 100 ms/timeout this is ~3 s of one device being
// starved while the others overflow - a stuck/unplugged dongle, not a hiccup.
#define STUCK_DEVICE_MAX_TIMEOUTS 30

// Low-rate streaming coherence monitor (#5). Post-calibration the server
// auto-disables FFT and measures no lag, so a silent USB-level drop (RTL2832
// FIFO overflow - invisible to callback counting) would go unnoticed until the
// DoA output quietly went wrong. When enabled, a ~2 Hz differential cross-
// correlation check on the already-compensated stream flags such a slip and
// triggers coherence recovery. DEFAULT OFF: it is a heuristic whose false
// positives would trigger a disruptive (~30-60 s, noise-source) recalibration,
// so it must be validated and its thresholds tuned on real hardware before being
// trusted in production. The application-level drop path (L1 overflow / pool
// exhaustion -> coherence_lost) is always on and covers the high-CPU-load case.
#define ENABLE_COHERENCE_MONITOR 0

// Periodic calibration check. Once calibration has converged, the system
// re-verifies lag/phase coherence every PERIODIC_RECAL_DEFAULT_MINUTES: it
// briefly engages the noise source (if the user did not already have it on),
// measures the residual lag/phase the eigen monitor reports, then restores
// whatever the user had on. If the averaged residual on any channel exceeds the
// thresholds below the calibration has drifted, so a full lag+phase
// recalibration is triggered (same path as a coherence-loss recovery). The user
// can also force an immediate recalibration from the web UI at any time. These
// are only DEFAULTS - the enable flag and period are runtime-configurable from
// the web UI and persisted in heimdall_settings.conf.
#define PERIODIC_RECAL_DEFAULT_ENABLED  1      // default ON
#define PERIODIC_RECAL_DEFAULT_MINUTES  5      // default 5 minute check period
// Thresholds for declaring the calibration "bad". Set well above the converged
// noise floor (lag locks to +-0.15 samples, phase to +-1 deg) so normal jitter
// never triggers a disruptive (~30-60 s, noise-source) recalibration.
#define PERIODIC_RECAL_LAG_THRESHOLD    1.0f   // avg |residual lag| in samples above this == bad
#define PERIODIC_RECAL_PHASE_THRESHOLD  10.0f  // avg |residual phase| in degrees above this == bad

// Lag acquisition that cannot converge (warning only - nothing is restarted).
// The correlator sees lags within +-NUM_SAMPLES; dongle streams that started
// further apart give no correlation peak at all, and the servo chases noise
// for good. A channel still acquiring after LAG_NO_PEAK_WARN_S of servoing on
// the noise source (time with the noise off, outside coherent mode or under a
// calibration hold is not counted) whose correlation peak / mean magnitude
// over the last LAG_NO_PEAK_READINGS readings has a median below
// LAG_NO_PEAK_RATIO gets one stderr warning per calibration attempt and is
// listed in the status JSON's "lag_no_peak". Measured on x86_64 with a
// 5-channel KrakenSDR (2026-11-13, 221 channel acquisitions that locked,
// first lags up to 14173, one run on one core): the slowest lock took 38.5 s
// of servoing (60 s = 1.56x); a channel with a peak never read below 22.8
// after its first reading (8 = 2.9x under that; the first one can be a stale
// set, 4.7-13.9); channels with no peak read 4.2-6.8, window medians 4.9-5.1.
// No Raspberry Pi measurement.
#define LAG_NO_PEAK_WARN_S      60     // s of active acquisition without a lock
#define LAG_NO_PEAK_RATIO       8.0f   // median peak / mean |correlation| below this == no peak
#define LAG_NO_PEAK_READINGS    32     // readings in the median window

// Processing delays (microseconds)
#define PROCESS_LOOP_DELAY      10000   // Delay in main processing loop

// ========================================================================
// HARDWARE OPTIMIZATION
// ========================================================================

// RTL-SDR device configuration
#define ENABLE_BIAS_TEE         1       // Enable bias tee on all devices
#define AUTO_GAIN_MODE          0       // 0=manual gain, 1=auto gain

// USB configuration hints
#define USB_RESET_ON_INIT       1       // Reset USB endpoint on init

// --kerberos_sw: Raspberry Pi header GPIOs driving the third-party CKOVAL
// antenna switches (BCM numbering; same pins the V1 DAQ firmware used).
// Idle: ANT1=1, ANT2=0 (antenna input 1). Both LOW while the calibration
// noise source is on (antennas disconnected).
#define KERBEROS_SW_GPIO_ANT1   23
#define KERBEROS_SW_GPIO_ANT2   24

// (FFT: pffft, external/pffft - no planner settings; CORRELATION_SIZE above
// is its only size)

// ========================================================================
// DEVICE MAPPING
// ========================================================================

// Channel N is the device whose USB serial matches entry N of the expected-
// serials list. Default list (KrakenSDR "1000".."1007") is defined in
// main.cpp (declared in src/core/config.hpp); override at runtime with
// --serials s0,s1,...

// ========================================================================
// VALIDATION MACROS
// ========================================================================

// Compile-time checks
#if NUM_DEVICES < 2
    #error "NUM_DEVICES must be at least 2"
#endif

#if NUM_DEVICES > 32
    #error "NUM_DEVICES cannot exceed 32"
#endif

#if REF_CHANNEL >= NUM_DEVICES
    #error "REF_CHANNEL must be less than NUM_DEVICES"
#endif

#if (NUM_SAMPLES & (NUM_SAMPLES - 1)) != 0
    #error "NUM_SAMPLES must be a power of 2"
#endif

#if SAMPLE_RATE < 225000 || SAMPLE_RATE > 3200000
    #warning "SAMPLE_RATE outside typical RTL-SDR range (225 kHz - 3.2 MHz)"
#endif

#if CENTER_FREQ < RTL_TUNER_MIN_HZ || CENTER_FREQ > RTL_TUNER_MAX_HZ
    #warning "CENTER_FREQ outside RTL-SDR range (24 MHz - 1766 MHz)"
#endif

// ========================================================================
// HELPER MACROS
// ========================================================================

// Frequency conversion helpers
#define MHZ(x)  ((x) * 1000000)
#define KHZ(x)  ((x) * 1000)

// Gain conversion (RTL-SDR uses tenths of dB)
#define DB(x)   ((int)((x) * 10))

// Time conversion
#define MS(x)   ((x) * 1000)
#define US(x)   (x)

// ========================================================================
// EXAMPLE CONFIGURATIONS
// ========================================================================

/*
// VHF Air Band Configuration
#define CENTER_FREQ     MHZ(118)
#define SAMPLE_RATE     MHZ(2.4)
#define GAIN            DB(40)

// UHF Ham Band Configuration  
#define CENTER_FREQ     MHZ(432)
#define SAMPLE_RATE     MHZ(2.4)
#define GAIN            DB(45)

// L-Band GPS Configuration
#define CENTER_FREQ     MHZ(1575.42)
#define SAMPLE_RATE     MHZ(2.4)
#define GAIN            DB(40)

// High Performance Configuration (more samples, higher precision)
#define NUM_SAMPLES     32768

// Low Resource Configuration (fewer samples, faster processing)
#define NUM_SAMPLES     8192
*/

#endif // CONFIG_H
