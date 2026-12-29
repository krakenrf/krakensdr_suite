#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

// Network Configuration
constexpr int WEB_PORT = 8080;          // HTTPS WebSocket UI (kraken_doa.html)
constexpr int DOA_HTTP_PORT = 8081;     // Plain HTTP for DOA_value.html (Android app)
// AI assistant: its MCP server (ai_mcp.cpp) - 127.0.0.1 only, a random token
// per run; KRAKEN_AI_MCP_PORT overrides it (a second kraken_doa for tests)
constexpr int AI_MCP_PORT = 8079;
constexpr int TCP_DATA_PORT = 8091;
constexpr int TCP_CONTROL_PORT = 8092;

// Send IQ to KrakenRF (docs/dev/send-iq.md): the submission service (a
// write-only Cloudflare Worker; KRAKEN_SUBMIT_URL overrides it for tests), this
// release's submit key (public by design: it only lets a client submit) and
// the version of the terms the page shows (the Worker's TERMS_VERSIONS must
// list it)
constexpr const char* SUBMIT_URL = "https://submit.krakenrf.com";
constexpr const char* SUBMIT_KEY = "ks-2026-12";
constexpr const char* SUBMIT_TERMS_VERSION = "2026-12-01";
constexpr int SUBMIT_MIN_S = 30;
constexpr int SUBMIT_MAX_S = 60;
// Offline maps (docs/dev/offline-maps.md): saved map areas and MBTiles files
// in offline_maps/ (cwd-relative); the limits are sent to the page in the state
constexpr const char* OFFMAP_DIR = "offline_maps";
constexpr int64_t OFFMAP_MAX_AREA_TILES = 100000;              // tiles per area (of a raster set)
// Vector maps (offline-maps.md section 9): an area of a vector (pbf) set may
// hold this many tiles (measured: section 10), an area may be a list of up to
// OFFMAP_MAX_CELLS quadtree cells, a POST /maptiles_batch body at most this many bytes
constexpr int64_t OFFMAP_MAX_VECTOR_AREA_TILES = 2000000;
constexpr int OFFMAP_MAX_CELLS = 512;
constexpr int64_t OFFMAP_MAX_BATCH_BYTES = 16 * 1024 * 1024;
constexpr int OFFMAP_MAX_BATCH_RECORDS = 4096;
constexpr int64_t OFFMAP_MAX_TILE_BYTES = 2 * 1024 * 1024;     // one tile's bytes
constexpr int64_t OFFMAP_FREE_RESERVE = 512LL * 1024 * 1024;   // kept free on the drive
constexpr int OFFMAP_MAX_SETS = 32;                            // (32 x 64 areas: a state message of 1.9 MB at worst - STATE_MAX_BYTES)
constexpr int OFFMAP_MAX_AREAS = 64;                           // per set
// Navigation road data (docs/dev/navigation.md section 7): regions compiled from
// OpenStreetMap extracts in roads/ (cwd-relative, roads_store.cpp)
constexpr int ROADS_MAX_REGIONS = 16;                          // regions kept (an upload past it: 503)
constexpr int64_t ROADS_FREE_RESERVE = 512LL * 1024 * 1024;    // kept free on the drive
constexpr double ROADS_SPACE_FACTOR = 2.5;                     // an upload needs its length x this + the reserve free
constexpr int ROADS_IMPORT_MEM_MIN_MB = 128;                   // the importer's --mem-mb: an eighth of the RAM within these
constexpr int ROADS_IMPORT_MEM_MAX_MB = 2048;
// Downloading road data (navigation.md section 6a, roads_fetch.cpp): the extract server's region index
// (KRAKEN_ROADS_CATALOG replaces the address - a mirror, the tests; never from a page)
constexpr const char* ROADS_CATALOG_URL = "https://download.geofabrik.de/index-v1.json";
constexpr int64_t ROADS_CATALOG_MAX_BYTES = 16LL * 1024 * 1024;   // a larger index: no catalogue
constexpr int ROADS_CATALOG_MAX = 2000;                           // entries kept
constexpr int64_t ROADS_CATALOG_MAX_AGE_S = 604800;               // a younger copy (7 days) is used without a request
constexpr int ROADS_GET_RETRIES = 8;                              // breaks in a row before a download fails
constexpr int ROADS_GET_TIMEOUT_S = 60;                           // no byte for this long: a break
constexpr int ROADS_CATALOG_TIMEOUT_S = 120;                      // the region list's fetch ends by then (rule S40)
constexpr int ROADS_ASK_TIMEOUT_S = 30;                           // a size request's chain of redirects ends by then (rule S40)
constexpr int64_t ROADS_OUTLINE_IN_MAX = 100000;                  // an entry with more points: its bounding box as outline (rule S40)
constexpr int ROADS_UPLOAD_IDLE_S = 120;                          // an upload's body: no byte for this long ends it (rule S32)
constexpr int ROADS_UPLOAD_STALE_S = 5;                           // a new try of the same id takes the place of an upload this long without a byte (rule S34)

// Directions: the router and the guidance (docs/dev/navigation.md section 11, nav-router.md)
constexpr int NAV_TICK_MS = 500;                 // the guidance's tick
constexpr double NAV_SNAP_START_M = 5000;        // the start is put on a road within this
constexpr double NAV_SNAP_DEST_M = 25000;        // the destination too
constexpr double NAV_OFF_M = 40;                 // further from the route: off it (3 ticks running)
constexpr double NAV_REROUTE_MIN_S = 5;          // a new route off the route at most this often
constexpr double NAV_EST_MIN_S = 15;             // a new route to a moving estimate at most this often
constexpr double NAV_ROUTE_MAX_S = 20;           // a search's time limit
constexpr uint32_t NAV_SEARCH_MAX_NODES = 3000000;   // a search's labels, both sides: ~70 B each measured, ~210 MB at the cap (nav-router.md)
constexpr double NAV_HDG_KEEP_S = 120;           // under 2 m/s the last heading measured above it is kept this long
constexpr double NAV_APPROACH_M = 100;           // a route that begins away: off it only this much further than at its start
constexpr double NAV_REROUTE_MAX_S = 60;         // routes that keep beginning away: the wait doubles up to this
constexpr double NAV_BACK_DEG = 120;             // going the wrong way: moving this far from the route's direction
constexpr double NAV_BACK_MIN_S = 30;            // the wrong-way `say` at most this often

constexpr uint32_t TCP_MAGIC = 0x4D434851; // 'MCHQ'

// GPS / gpsd Configuration
// kraken_doa reads location/heading from gpsd (the standard Linux GPS daemon)
// over its JSON socket. When gpsd is down or no receiver is attached, the GPS
// fields gracefully report 0's / "No GPS". Set GPS_ENABLED=false to skip gpsd.
constexpr bool GPS_ENABLED = true;
constexpr const char* GPSD_HOST = "127.0.0.1";
constexpr int GPSD_PORT = 2947;
// The location source Phone (docs/dev/navigation.md section 12, src/mobile_pos.cpp):
// a fix from the feeding page counts this long from its arrival (the receiver's
// clock), and only with an accuracy at least this good
constexpr int MOBILE_POS_MAX_AGE_S = 5;
constexpr double MOBILE_POS_MAX_ACC_M = 100.0;
// a gyroscope heading is for a vehicle that turns: older than this it is the GPS course again
constexpr int MOBILE_GYRO_MAX_AGE_MS = 2500;

// Signal Processing Configuration
constexpr int FFT_SIZE = 16384;
// Spectrum points per frame to the browser (no user setting - it was the
// "Downsampling" select): a page's view (type 7) gets its plot's width in
// device pixels, at most SPECTRUM_VIEW_MAX_POINTS; old-format frames (types
// 0 / 6 / 4 for pages without views) and a view without a width get
// SPECTRUM_LEGACY_POINTS per tuner band (= the old default, 16384 / 8)
constexpr int SPECTRUM_VIEW_MAX_POINTS = 4096;
constexpr int SPECTRUM_LEGACY_POINTS = 2048;
// Compile-time CEILING on wire/processing channels (matches heimdall's
// NUM_DEVICES). The count actually in use is the runtime atomic
// active_num_elements, synced from the 8091 packet header.
constexpr int MAX_CHANNELS = 8;
constexpr float SAMPLE_RATE = 2.4e6f; // 2.4 MSPS
// R820T tuning range (standard hardware). Must match heimdall's
// RTL_TUNER_MIN_HZ / RTL_TUNER_MAX_HZ (heimdall_v2/config.h); FREQ outside it
// is rejected. The Wideband variant uses wb_variant_rf_union_range instead.
constexpr uint64_t RTL_TUNER_MIN_HZ = 24000000ULL;
constexpr uint64_t RTL_TUNER_MAX_HZ = 1766000000ULL;
// Sweep mode (src/sweep.cpp, docs/dev/sweep-mode.md "The contract"): FFT
// size N (a power of two) -> bin fs / N; every hop contributes its centre
// N * 51 / 64 bins, so the hops are SWEEP_STEP_HZ apart for every N. The
// range keeps the last hop's centre below the tuners' 1766 MHz.
constexpr int64_t SWEEP_STEP_HZ = 1912500;
constexpr int64_t SWEEP_MIN_HZ = 24000000;
constexpr int64_t SWEEP_MAX_HZ = 1765000000;
constexpr int64_t SWEEP_MIN_SPAN_HZ = 100000;
constexpr int SWEEP_FFT_MIN = 128;
// SWEEP_RES:<N> up to SWEEP_FFT_MAX (37 Hz bins). An N over one 8091 packet
// (16384 samples) spans the packets of a hop, so it needs a hop of at least
// N samples: 32768 from dwell 7 ms (2 packets), 65536 from 21 ms (4).
// Auto never goes past one packet (SWEEP_AUTO_FFT_MAX)
constexpr int SWEEP_FFT_MAX = 65536;
constexpr int SWEEP_AUTO_FFT_MAX = 16384;
// The bins of one sweep: SWEEP_RES:<N> takes a smaller N when its sweep
// would hold more, or when a hop at the dwell holds fewer than N samples (the
// applied size is reported as fft_size); auto picks the largest N whose sweep
// holds at most SWEEP_AUTO_BINS and whose hops still average
// SWEEP_AUTO_FRAMES frames (50 % overlap) at the dwell. The store costs ~4
// bytes a bin (the bins + their max pyramid, int16): 1 << 24 = 64 MB at most;
// the whole range at 16384 (146 Hz bins) is 11.9 M bins, 48 MB
constexpr int64_t SWEEP_MAX_BINS = 1 << 24;
constexpr int64_t SWEEP_AUTO_BINS = 1 << 19;
constexpr int SWEEP_AUTO_FRAMES = 8;
constexpr int SWEEP_DWELL_MIN_MS = 5;
constexpr int SWEEP_DWELL_MAX_MS = 1000;
constexpr int SWEEP_DWELL_DEFAULT_MS = 5;   // one 8091 packet a hop (heimdall's SWEEP_DWELL_MS)
constexpr size_t SWEEP_GAIN_POINTS_MAX = 64;   // gain by region: points (borders) at most (heimdall's limit)
constexpr int DECIMATION_FACTOR = 10;
// IMPORTANT: If browser uses different rate, change this to match!
// Common rates: 44100 (CD quality), 48000 (professional), 96000 (high-end)
// Check browser console: "AudioContext created with native sample rate: XXXXX Hz"
constexpr float AUDIO_SAMPLE_RATE = 48000.0f;
constexpr int AUDIO_SAMPLES_PER_PACKET = 1920;  // 40ms at 48kHz (optimized for fewer packets)

// KrakenSDR Wideband (downconverter) variant - enabled at runtime with
// --wideband (heimdall must be started with --wideband too). The hardware
// parks the tuners at a fixed, filtered IF and reaches the requested RF by
// programming a shared downconverter LO, placed by the mixer side:
//   high:  LO = IF + RF (heimdall un-mirrors the inverted spectrum at the
//          source), RF 24-4132 MHz
//   low:   LO = IF - RF (upright), RF 24-1183 MHz
//   below: LO = RF - IF (LO under the RF, upright), RF 1353-6668 MHz - the
//          only side reaching past 4.1 GHz
// These must match heimdall_v2/config.h (WB_VARIANT_IF_HZ etc., MixerSide);
// the client uses them for UI limits and the LO readout.
constexpr uint64_t WB_VARIANT_IF_HZ = 1268000000ULL;
constexpr uint64_t WB_LO_MIN_HZ = 85000000ULL;      // moRFeus synthesizer span
constexpr uint64_t WB_LO_MAX_HZ = 5400000000ULL;
constexpr uint64_t WB_RF_MIN_HZ = 24000000ULL;      // front-end floor
// Automatic mixer side: high below this RF, below from it up (the high side
// loses conversion gain as its LO climbs - see heimdall_v2/config.h)
constexpr uint64_t WB_SIDE_CROSSOVER_HZ = 2200000000ULL;

enum WbMixerSide : int { WB_SIDE_HIGH = 0, WB_SIDE_LOW = 1, WB_SIDE_BELOW = 2 };

// Wire/UI name, matching heimdall's set_mixer_side values
inline const char* wb_mixer_side_name(int side) {
    return side == WB_SIDE_LOW ? "low" : side == WB_SIDE_BELOW ? "below" : "high";
}

inline void wb_variant_rf_range(int side, uint64_t& min_hz, uint64_t& max_hz) {
    if (side == WB_SIDE_LOW) {
        // LO = IF - RF >= LO_MIN caps the top.
        min_hz = WB_RF_MIN_HZ;
        max_hz = WB_VARIANT_IF_HZ - WB_LO_MIN_HZ;
    } else if (side == WB_SIDE_BELOW) {
        // LO = RF - IF: the whole LO span shifted up by the IF.
        min_hz = WB_VARIANT_IF_HZ + WB_LO_MIN_HZ;
        max_hz = WB_VARIANT_IF_HZ + WB_LO_MAX_HZ;
    } else {
        // LO = IF + RF <= LO_MAX caps the top; the floor is the front end.
        min_hz = WB_RF_MIN_HZ;
        max_hz = WB_LO_MAX_HZ - WB_VARIANT_IF_HZ;
    }
}

// RF span reachable on SOME side (union of the three): the tuning limits now
// that the side auto-switches when the current one can't reach the RF.
inline void wb_variant_rf_union_range(uint64_t& min_hz, uint64_t& max_hz) {
    min_hz = WB_RF_MIN_HZ;
    max_hz = WB_VARIANT_IF_HZ + WB_LO_MAX_HZ;
}

// Sanity ceiling for a continuous-scanner wideband range: the highest RF any
// supported hardware reaches (the Wideband variant's union span).
constexpr float MAX_WIDEBAND_SCAN_MHZ = (WB_VARIANT_IF_HZ + WB_LO_MAX_HZ) / 1e6f;

inline bool wb_side_valid(int side, uint64_t rf_hz) {
    uint64_t min_hz, max_hz;
    wb_variant_rf_range(side, min_hz, max_hz);
    return rf_hz >= min_hz && rf_hz <= max_hz;
}

// Preferred side for an RF: high below WB_SIDE_CROSSOVER_HZ, below from it
// up (low's range is a strict subset of high's and only ever a manual
// choice). Must match heimdall's downconverter_auto_side().
inline int wb_auto_side(uint64_t rf_hz) {
    return rf_hz < WB_SIDE_CROSSOVER_HZ ? WB_SIDE_HIGH : WB_SIDE_BELOW;
}

// Side for a retune from prev_rf_hz to rf_hz: the current side (it may be a
// manual choice) while it reaches the RF and the retune stays on one side of
// the crossover, the preferred side otherwise. Must match heimdall's
// downconverter_side_for_retune().
inline int wb_side_for_retune(int current, uint64_t prev_rf_hz, uint64_t rf_hz) {
    const bool crossed = (prev_rf_hz < WB_SIDE_CROSSOVER_HZ) != (rf_hz < WB_SIDE_CROSSOVER_HZ);
    return (crossed || !wb_side_valid(current, rf_hz)) ? wb_auto_side(rf_hz) : current;
}

// Antenna ring auto-selection: the Wideband hardware's three concentric
// rings are picked by the tuned RF (heimdall throws the RF switches on its
// own retunes with the same rule - wb_ring_for_rf must match its
// WB_RING_*_MIN_HZ constants). The fixed radii feed the "Wideband" DoA
// topology (UCA math, radius follows the active ring).
constexpr uint64_t WB_RING_CENTER_MIN_HZ = 1000000000ULL;  // outer ring below 1 GHz
constexpr uint64_t WB_RING_INNER_MIN_HZ = 2500000000ULL;   // center below 2.5 GHz, inner above
constexpr float WB_RING_RADIUS_MM[3] = {127.5f, 51.0f, 20.4f};  // outer, center, inner
constexpr const char* WB_RING_NAMES[3] = {"Outer", "Center", "Inner"};

inline int wb_ring_for_rf(uint64_t rf_hz) {
    return rf_hz < WB_RING_CENTER_MIN_HZ ? 0 : rf_hz < WB_RING_INNER_MIN_HZ ? 1 : 2;
}

// MUSIC DoA Configuration
// DOA_NUM_ELEMENTS is the compile-time CEILING on antenna elements (sizes
// fixed arrays like custom positions and per-channel pointer tables). The
// element count actually processed is the runtime atomic active_num_elements
// (synced from the server's packet header; KrakenSDR = 5, KerberosSDR = 4).
constexpr int DOA_NUM_ELEMENTS = 8;
// Pre-connect default for active_num_elements before the first packet header
// arrives (stock KrakenSDR).
constexpr int DOA_DEFAULT_ELEMENTS = 5;
constexpr int DOA_BLOCK_SIZE = 256;          // Samples per processing block
constexpr int DOA_NUM_SNAPSHOTS = 64;        // Number of snapshots for covariance
constexpr int DOA_ANGULAR_RESOLUTION = 1;    // Degrees
constexpr int DOA_NUM_ANGLES = 360;          // Full circle scan

// VFO bandwidth: ANY whole Hz from VFO_BW_MIN_HZ to the whole band. The
// decimation stays an integer one: by the largest divisor D of the input rate
// (2.4 MHz = 2^8 * 3 * 5^5 - 59 divisors up to 2400, every one a cascade of
// stages <= 8) whose output rate SAMPLE_RATE / D still holds the bandwidth;
// the last stage's low-pass is cut at the bandwidth itself
// (shared_decimator.cpp). A bandwidth EQUAL to its rate wastes nothing
// (bandwidth_is_efficient - the BANDWIDTH_OPTIONS below are such sizes);
// between two of them the rate is at most 1.25x the bandwidth from D = 8 on
// (300 kHz and narrower), 1.33-2x between 300 kHz and 2.4 MHz.
constexpr int SAMPLE_RATE_HZ = 2400000;
constexpr int VFO_BW_MIN_HZ = 1000;
constexpr int VFO_BW_MAX_HZ = SAMPLE_RATE_HZ;
constexpr int VFO_MAX_DECIMATION = SAMPLE_RATE_HZ / VFO_BW_MIN_HZ;   // 2400

// Bandwidth Configuration Structure
struct BandwidthOption {
    int decimation_factor;
    float bandwidth_mhz;
    const char* display_name;
    
    constexpr BandwidthOption(int dec, float bw, const char* name) 
        : decimation_factor(dec), bandwidth_mhz(bw), display_name(name) {}
};

// The bandwidth sizes older pages / saved settings / scripts know by INDEX
// (SET_DECIMATOR_BW:id:index, DECIMATORS snapshot field 2): each one an
// efficient size (bandwidth = output rate). A VFO keeps its bandwidth in Hz
// (DecimatorInstance::bandwidth_hz); its index is the nearest of these.
constexpr BandwidthOption BANDWIDTH_OPTIONS[] = {
    {1, 2.400f, "2.4 MHz (No decimation)"},
    {2, 1.200f, "1.2 MHz"},
    {3, 0.800f, "800 kHz"},
    {4, 0.600f, "600 kHz"},
    {5, 0.480f, "480 kHz"},
    {6, 0.400f, "400 kHz"},
    {8, 0.300f, "300 kHz"},
    {10, 0.240f, "240 kHz"},
    {12, 0.200f, "200 kHz"},
    {15, 0.160f, "160 kHz"},
    {16, 0.150f, "150 kHz"},
    {20, 0.120f, "120 kHz"},
    {24, 0.100f, "100 kHz"},
    {30, 0.080f, "80 kHz"},
    {40, 0.060f, "60 kHz"},
    {48, 0.050f, "50 kHz"},
    {60, 0.040f, "40 kHz"},
    {80, 0.030f, "30 kHz"},
    {100, 0.024f, "24 kHz"},
    {120, 0.020f, "20 kHz"},
    {150, 0.016f, "16 kHz"},
    {200, 0.012f, "12 kHz"},
    {240, 0.010f, "10 kHz"},
    {300, 0.008f, "8 kHz"},
    {400, 0.006f, "6 kHz"},
    {480, 0.005f, "5 kHz"},
    {600, 0.004f, "4 kHz"},
    {800, 0.003f, "3 kHz"},
    {1200, 0.002f, "2 kHz"},
    {2400, 0.001f, "1 kHz"}
};

constexpr int NUM_BANDWIDTH_OPTIONS = sizeof(BANDWIDTH_OPTIONS) / sizeof(BANDWIDTH_OPTIONS[0]);

// Default index - single bandwidth setting for both FM and MUSIC
constexpr int DEFAULT_BANDWIDTH_INDEX = 7;  // 240 kHz (decimation 10)

// Computed constants
constexpr float AUDIO_PACKET_TIME_MS = (AUDIO_SAMPLES_PER_PACKET * 1000.0f) / AUDIO_SAMPLE_RATE;
constexpr int AUDIO_RING_BUFFER_SIZE = AUDIO_SAMPLE_RATE * 1; // 1 second
constexpr int INITIAL_FILL_TARGET = AUDIO_SAMPLE_RATE / 10;   // 0.1 seconds (also after an underrun)
// Live audio latency (FMDemodulatorRobust::get_audio_buffer): a VFO's ring
// that held more than AUDIO_TRIM_ABOVE before EVERY read of a window of
// AUDIO_TRIM_WINDOW_READS packets (2 s) holds audio that is only late - a
// busy moment's backlog, or the receiver's clock a little faster than the
// audio timer's - and drops it down to INITIAL_FILL_TARGET (crossfaded over
// AUDIO_FADE_SAMPLES). Left alone it stayed late for good
constexpr int AUDIO_TRIM_ABOVE = INITIAL_FILL_TARGET * 2;       // 0.2 s
constexpr int AUDIO_TRIM_WINDOW_READS = 50;                     // x 40 ms
constexpr int AUDIO_FADE_SAMPLES = AUDIO_SAMPLE_RATE / 200;     // 5 ms

// Bearing audio (bearing_audio.hpp): the Opus bitrate of the audio recorded
// with the bearing history - its DEFAULT; the setting "Audio quality"
// (BRG_AUD_KBPS:<n>, persisted as brg_aud_kbps) takes an integer in
// [BRG_AUD_KBPS_MIN, BRG_AUD_KBPS_MAX] and applies at once, also to a running
// encoder (docs/dev/bearing-audio.md, "Audio quality": the measured store
// growth per setting)
constexpr int BRG_AUD_KBPS = 16;
constexpr int BRG_AUD_KBPS_MIN = 6;
constexpr int BRG_AUD_KBPS_MAX = 64;

// Timeline spectrum (timeline_spectrum.hpp): the points of a recorded line over
// the whole band, max-pooled as a spectrum view of that many (docs/dev/
// timeline-spectrum.md: the contract with the page)
constexpr int TSPEC_POINTS = 2048;

// File Configuration
constexpr const char* HTML_FILE = "kraken_doa.html";
constexpr const char* SSL_CERT_FILE = "server.crt";
constexpr const char* SSL_KEY_FILE = "server.key";

// API authentication: optional shared token for the WebSocket API (browser +
// native apps). Loaded at startup from the KRAKEN_API_TOKEN env var, falling
// back to this file. Empty/absent => fail-open (no auth required, as before).
constexpr const char* AUTH_TOKEN_FILE = "api_token";

// Utility functions
// A requested bandwidth as a VFO bandwidth (whole Hz, within the limits;
// NaN / <= 0 = the narrowest)
inline int clamp_bandwidth_hz(double hz) {
    if (!(hz > 0)) return VFO_BW_MIN_HZ;
    if (hz >= VFO_BW_MAX_HZ) return VFO_BW_MAX_HZ;
    return std::max(VFO_BW_MIN_HZ, static_cast<int>(std::llround(hz)));
}

// The decimation factors that divide the input rate, ascending (1 .. 2400)
inline const std::vector<int>& efficient_decimations() {
    static const std::vector<int> d = [] {
        std::vector<int> v;
        for (int k = 1; k <= VFO_MAX_DECIMATION; k++)
            if (SAMPLE_RATE_HZ % k == 0) v.push_back(k);
        return v;
    }();
    return d;
}

// The decimation a bandwidth runs at: the largest divisor D of the input
// rate with SAMPLE_RATE / D >= the bandwidth
inline int decimation_for_bandwidth(int hz) {
    const int lim = SAMPLE_RATE_HZ / clamp_bandwidth_hz(hz);   // >= 1
    const auto& d = efficient_decimations();
    return *(std::upper_bound(d.begin(), d.end(), lim) - 1);
}

// The bandwidth fills its output rate: nothing decimated is wasted
inline bool bandwidth_is_efficient(int hz) {
    return hz >= VFO_BW_MIN_HZ && hz <= VFO_BW_MAX_HZ && SAMPLE_RATE_HZ % hz == 0;
}

// The narrowest efficient size that holds hz (a decoder's minimum: its VFO
// gets a whole rate, no filter narrower than it)
inline int efficient_bandwidth_at_least(int hz) {
    return SAMPLE_RATE_HZ / decimation_for_bandwidth(hz);
}

inline int find_bandwidth_index(int decimation_factor) {
    for (int i = 0; i < NUM_BANDWIDTH_OPTIONS; i++) {
        if (BANDWIDTH_OPTIONS[i].decimation_factor == decimation_factor) {
            return i;
        }
    }
    return DEFAULT_BANDWIDTH_INDEX; // fallback
}

inline const BandwidthOption& get_bandwidth_option(int index) {
    if (index >= 0 && index < NUM_BANDWIDTH_OPTIONS) {
        return BANDWIDTH_OPTIONS[index];
    }
    return BANDWIDTH_OPTIONS[DEFAULT_BANDWIDTH_INDEX];
}

// The bandwidth (Hz) of a BANDWIDTH_OPTIONS index (out of range: the default)
inline int bandwidth_option_hz(int index) {
    return SAMPLE_RATE_HZ / get_bandwidth_option(index).decimation_factor;
}

// The BANDWIDTH_OPTIONS index nearest a bandwidth (on a log scale) - what a
// page / file / script from before arbitrary bandwidths knows it as
inline int nearest_bandwidth_index(double hz) {
    const double h = clamp_bandwidth_hz(hz);
    int best = DEFAULT_BANDWIDTH_INDEX;
    double bd = 1e18;
    for (int i = 0; i < NUM_BANDWIDTH_OPTIONS; i++) {
        const double d = std::fabs(std::log(bandwidth_option_hz(i) / h));
        if (d < bd) bd = d, best = i;
    }
    return best;
}