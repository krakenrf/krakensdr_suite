#include "settings_store.hpp"
#include "utils/parse_num.hpp"
#include "utils/json_escape.hpp"
#include "utils/fs_compat.hpp"
#include "geo_address.hpp"

#include <filesystem>
#include <map>
#include <mutex>
#include <atomic>
#include <thread>
#include <chrono>
#include <fstream>
#include <sstream>
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cctype>
#include <iostream>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>

using namespace std;

namespace {

// Replace `path` with `data` atomically AND durably: write a temp file
// (checking every write), fsync it, rename it over the old file, then fsync
// the directory so the rename itself survives a power cut. On any failure the
// temp file is removed and the existing file is left untouched - a full disk
// or a power cut can never leave the settings truncated or empty.
bool write_file_atomic(const char* path, const std::string& data) {
    const std::string tmp = std::string(path) + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ::close(fd); ::unlink(tmp.c_str()); return false; }
        off += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) { ::close(fd); ::unlink(tmp.c_str()); return false; }
    if (::close(fd) != 0) { ::unlink(tmp.c_str()); return false; }
    // fs_replace: Windows' rename() refuses an existing target - no setting
    // was saved after the file's first write
    if (fs_replace(tmp.c_str(), path) != 0) { ::unlink(tmp.c_str()); return false; }
    const std::string p(path);
    const size_t slash = p.rfind('/');
    const std::string dir = (slash == std::string::npos) ? "." : p.substr(0, slash ? slash : 1);
    fs_fsync_dir(dir);  // best effort (Windows: fs_replace wrote through)
    return true;
}
    const char* SETTINGS_FILE = "doa_settings.json";

    enum class VType { BOOL, NUMBER, STRING };

    struct Setting {
        const char* key;     // JSON key
        const char* prefix;  // command prefix, including the trailing ':'
        VType type;          // how the value is written/read in JSON
        const char* def;     // hardcoded default, in command-suffix form
    };

    // The canonical list of remembered settings. Values are stored internally in
    // command-suffix form ("1", "49.6", "UCA", ...); the type only governs how
    // each is rendered in / parsed from JSON (bool 1<->true, number, string).
    // Order is the file's order and the startup replay order - CHANNEL precedes
    // FREQ/GAIN, which depend on the active channel.
    const Setting SCHEMA[] = {
        // Tuner / audio
        {"fm",                       "FM:",                       VType::BOOL,   "1"},
        {"doa",                      "DOA:",                      VType::BOOL,   "1"},
        {"channel",                  "CHANNEL:",                  VType::NUMBER, "0"},
        // Wideband (downconverter) variant mixing side (high|low|below);
        // applied only when running with --wideband, remembered either way.
        // MUST precede FREQ: the replayed frequency is range-checked against
        // the selected side.
        {"mixer_side",               "MIXER_SIDE:",               VType::STRING, "high"},
        // (antenna ring is no longer persisted - it is auto-selected from the
        // tuned frequency; a stale antenna_array field in an old settings file
        // is simply ignored)
        // Wideband variant LO output drive current (0-7)
        {"lo_current",               "LO_CURRENT:",               VType::NUMBER, "3"},
        {"frequency_mhz",            "FREQ:",                     VType::NUMBER, "100.000"},
        {"gain_db",                  "GAIN:",                     VType::NUMBER, "49.6"},
        {"averaging_alpha",          "AVG:",                      VType::NUMBER, "0.150"},
        // MUSIC / DoA array
        {"topology",                 "TOPOLOGY:",                 VType::STRING, "UCA"},
        // x,y,z;... in mm. Empty = none saved (the UCA default is used).
        {"custom_positions",         "CUSTOM_POSITIONS:",         VType::STRING, ""},
        // Patch / 3D topology layout "shape,elements,size_mm,height_mm" (UI state)
        {"array_layout",             "ARRAY_LAYOUT:",             VType::STRING, ""},
        {"array_radius_mm",          "RADIUS:",                   VType::NUMBER, "50"},
        {"element_spacing_mm",       "SPACING:",                  VType::NUMBER, "30"},
        {"ula_mode",                 "ULA_MODE:",                 VType::STRING, "BOTH"},
        {"custom_mode",              "CUSTOM_MODE:",              VType::STRING, "BOTH"},
        {"array_offset_deg",         "ARRAY_OFFSET:",             VType::NUMBER, "0"},
        // Forward-backward averaging (applied only while topology is ULA)
        {"fb_averaging",             "MUSIC_FB_AVERAGING:",       VType::BOOL,   "0"},
        // Temporal covariance smoothing: new-frame weight, 1.0 = off
        {"covariance_alpha",         "MUSIC_COVARIANCE_ALPHA:",   VType::NUMBER, "1.00"},
        {"num_snapshots",            "MUSIC_NUM_SNAPSHOTS:",      VType::NUMBER, "32"},
        {"snapshot_length",          "MUSIC_SNAPSHOT_LENGTH:",    VType::NUMBER, "256"},
        // Signal-subspace dimension; 0 = automatic (eigenvalue threshold)
        {"signal_sources",           "MUSIC_SIGNAL_SOURCES:",     VType::NUMBER, "1"},
        // 3D (custom, non-planar) arrays: degrees per elevation step
        {"elevation_resolution",     "ELEVATION_RESOLUTION:",     VType::NUMBER, "1.00"},
        // Beamforming / diversity
        {"beamforming",              "BEAMFORMING:",              VType::BOOL,   "0"},
        {"beamforming_mode",         "BEAMFORMING_MODE:",         VType::STRING, "DAS"},
        {"manual_steering",          "MANUAL_STEERING:",          VType::BOOL,   "0"},
        {"steering_angle_deg",       "STEERING_ANGLE:",           VType::NUMBER, "0"},
        {"mvdr_loading",             "MVDR_DIAGONAL_LOADING:",    VType::NUMBER, "0.500"},
        // Display
        {"edge_clip",                "EDGE_CLIP:",                VType::NUMBER, "0.80"},
        // FFT
        {"fft_size",                 "FFT_SIZE:",                 VType::NUMBER, "16384"},
        // Load saving: extras slowed down while the computer can't keep up (load_guard.hpp)
        {"load_save",                "LOAD_SAVE:",                VType::BOOL,   "0"},
        // 🎨 Bearing spectrum: the spectrum coloured by direction (bin_doa.hpp)
        {"bin_doa",                  "BIN_DOA:",                  VType::BOOL,   "0"},
        // Educational mode: Bartlett / Capon / MEM next to MUSIC on the DoA plots (edu_doa.hpp)
        {"edu_doa",                  "EDU_DOA:",                  VType::BOOL,   "0"},
        // Educational mode: ULA spatial smoothing's subarray size for the estimators (0 = off)
        {"edu_smooth",               "EDU_SMOOTH:",               VType::NUMBER, "0"},
        // CW demod: the BFO pitch and the audio filter's width (Hz, every CW VFO)
        {"cw_pitch",                 "CW_PITCH:",                 VType::NUMBER, "700"},
        {"cw_width",                 "CW_WIDTH:",                 VType::NUMBER, "500"},
        // Signal ID: every signal labelled with its type (sigclass_service.hpp)
        {"sigclass",                 "SIGCLASS:",                 VType::BOOL,   "0"},
        // Decimator (VFO) setup - one composite value because the set is
        // dynamic: "<heard>|<vfo>;<vfo>;..." with each <vfo> =
        // "offset_hz,bw_index,demod,squelch_en,squelch_db,squelch_method (0 FFT /
        // 3 Digital),0 (was the eigenvalue threshold),digital_mode,digital_opts,tuner,
        // transcribe (0|1, Voice to Text),bandwidth_hz (any width; bw_index = the
        // nearest BANDWIDTH_OPTIONS size, for an older kraken_doa)"
        // and heard the LIST POSITIONS of the VFOs heard in the live audio
        // (🔊, "0,2"; "-1" = none; was one position, the single Audio Src) - ids
        // are renumbered 0..N-1 across restarts. Built and parsed in
        // control_handler.cpp; the default is the single startup VFO and must
        // match DecimatorInstance's constructor defaults + DEFAULT_BANDWIDTH_INDEX
        // Incident map: addresses in decoder messages are looked up within
        // this many km of the station
        {"geo_radius_km",            "GEO_RADIUS_KM:",            VType::NUMBER, "300"},
        // Decoder data log (⚙ Setup Settings → Decoder Logging): the folder first, so
        // switching it on doesn't create the default folder. Of the types only
        // "voice" (the transcripts' Logging) still decides; each VFO decoder's
        // Logging is in its options (DECIMATORS). Before DECIMATORS: a "raw"
        // here makes VFOs stored without a logging mode Log All (migration)
        {"decoder_log_dir",          "DECODER_LOG_DIR:",          VType::STRING, "decoder_logs"},
        {"decoder_log_types",        "DECODER_LOG_TYPES:",        VType::STRING, "event,message,position,incident,voice"},
        {"decoder_log_days",         "DECODER_LOG_DAYS:",         VType::NUMBER, "7"},
        {"decoder_log_zip_days",     "DECODER_LOG_ZIP_DAYS:",     VType::NUMBER, "30"},
        {"decoder_log_pos_s",        "DECODER_LOG_POS_S:",        VType::NUMBER, "10"},
        {"decoder_log",              "DECODER_LOG:",              VType::BOOL,   "0"},
        // 🗣 Voice to Text (voice2text.cpp) - before DECIMATORS, whose VFOs may
        // start transcribing as they are restored. Model = ggml-<name>.bin
        {"voice2text_model",         "VOICE2TEXT_MODEL:",         VType::STRING, "base.en"},
        {"voice2text_language",      "VOICE2TEXT_LANGUAGE:",      VType::STRING, "auto"},
        {"voice2text_threads",       "VOICE2TEXT_THREADS:",       VType::NUMBER, "2"},
        {"voice2text_prompt",        "VOICE2TEXT_PROMPT:",        VType::STRING, ""},
        {"voice2text_vad",           "VOICE2TEXT_VAD:",           VType::BOOL,   "1"},
        {"voice2text_translate",     "VOICE2TEXT_TRANSLATE:",     VType::BOOL,   "0"},
        {"voice2text_keep_audio",    "VOICE2TEXT_KEEP_AUDIO:",    VType::BOOL,   "1"},
        // Live text (partial transcripts while someone talks): off - its CPU
        {"voice2text_live",          "VOICE2TEXT_LIVE:",          VType::BOOL,   "0"},
        // Mobile DF heat map on the 🗺 Map: collect bearings while driving,
        // half-width of the grid (km)
        {"rdf_enabled",              "RDF:",                      VType::BOOL,   "1"},
        {"rdf_range_km",             "RDF_RANGE_KM:",             VType::NUMBER, "10"},
        // ... its sliding window: the records of the last N minutes (older ones leave the map)
        {"rdf_window_min",           "RDF_WINDOW_MIN:",           VType::NUMBER, "180"},
        // ... what closes a window of bearings (one record): distance (driving)
        // or time (a fixed station); the distance (0 = automatic), the period (s)
        // Bearing history (bearing_history.sqlite): recording on (W20: always - a saved 0 is refused at its replay;
        // the row stays for an older build reading this file), its size limit (MB)
        {"brg_hist_enabled",         "BRG_HIST:",                 VType::BOOL,   "1"},
        {"brg_hist_mb",              "BRG_HIST_MB:",              VType::NUMBER, "500"},
        // IDs in the history (each talker's bearing over time): on
        {"brg_hist_ids",             "BRG_HIST_IDS:",             VType::BOOL,   "1"},
        // its archives (bearing_archive/): their size limit (MB, 0 = off) and age limit (days recorded, 0 = none)
        {"brg_arch_mb",              "BRG_ARCH_MB:",              VType::NUMBER, "1000"},
        {"brg_arch_days",            "BRG_ARCH_DAYS:",            VType::NUMBER, "0"},
        // what is kept: 0 by size (the limits), else by time - the newest that many hours recorded (W24)
        {"brg_keep_h",               "BRG_KEEP_H:",               VType::NUMBER, "0"},
        // by size: ONE limit for the bearings, their archives, the audio and the spectrum (MB). brg_hist_mb then says only
        // when the store's oldest moves into the archives; brg_arch_mb, brg_aud_mb, brg_spec_mb stay for an older build
        {"brg_total_mb",             "BRG_TOTAL_MB:",             VType::NUMBER, "1000"},
        // its audio (bearing_audio.sqlite): recording on (off by default), its size limit (MB)
        {"brg_aud_enabled",          "BRG_AUD:",                  VType::BOOL,   "0"},
        {"brg_aud_mb",               "BRG_AUD_MB:",               VType::NUMBER, "500"},
        // ... and its Opus bitrate, kbit/s ("Audio quality"; BRG_AUD_KBPS in config.hpp is the default)
        {"brg_aud_kbps",             "BRG_AUD_KBPS:",             VType::NUMBER, "16"},
        // the Timeline's spectrum (timeline_spectrum.sqlite): recording on (on by default), its size limit (MB), lines a
        // second; the last 30 minutes in memory (off by default)
        {"brg_spec_enabled",         "BRG_SPEC:",                 VType::BOOL,   "1"},
        {"brg_spec_mb",              "BRG_SPEC_MB:",              VType::NUMBER, "500"},
        {"brg_spec_rate",            "BRG_SPEC_RATE:",            VType::NUMBER, "5"},
        {"brg_spec_ram",             "BRG_SPEC_RAM:",             VType::BOOL,   "0"},
        // 📻 Saved-frequency scan (sf_scanner.hpp): squelch (dB over the
        // noise floor), dwell per band, delay after a transmission, longest
        // stay on one frequency (0 = no limit) - ms. What it scans is kept
        // with the saved frequencies (saved_frequencies.json)
        {"sfscan_squelch_db",        "SFSCAN_SQUELCH:",           VType::NUMBER, "12.0"},
        {"sfscan_dwell_ms",          "SFSCAN_DWELL:",             VType::NUMBER, "2000"},
        {"sfscan_hang_ms",           "SFSCAN_HANG:",              VType::NUMBER, "2000"},
        {"sfscan_max_ms",            "SFSCAN_MAX:",               VType::NUMBER, "0"},
        {"sfscan_multi",             "SFSCAN_MULTI:",             VType::BOOL,   "0"},
        {"decimators",               "DECIMATORS:",               VType::STRING, "0|0.00,7,WBFM,0,15.00,0,2.00"},
        // Decoder plugins the user excluded from the Digital Decoder's "Auto
        // detect" ("id,id"; empty = every plugin takes part)
        {"auto_detect_off",          "AUTO_DETECT_OFF:",          VType::STRING, ""},
        // AI assistant: "Read only" (it may look, not change the receiver)
        {"ai_readonly",              "AI_READONLY:",              VType::BOOL,   "0"},
        // ... the model and effort picked in its panel ("" = the config's / the CLI's)
        {"ai_model",                 "AI_MODEL:",                 VType::STRING, ""},
        {"ai_effort",                "AI_EFFORT:",                VType::STRING, ""},
        // Independent mode's per-tuner tuning "f/g,f/g,..." (Hz / dB, 0 / -999 =
        // none) and the operating mode (top-bar Mode selector). After FREQ /
        // GAIN and the VFOs (their tuners); TUNERS before the mode, which
        // re-sends it to heimdall when independent mode is entered
        {"independent_tuners",       "TUNERS:",                   VType::STRING, ""},
        // Sweep mode (sweep.hpp): range MHz, tuners, FFT size, dwell - before
        // the mode, which sends heimdall the plan (SWEEP_RUN isn't saved:
        // entering the mode runs)
        {"sweep_range",              "SWEEP_RANGE:",              VType::STRING, "87.500000:108.000000"},
        {"sweep_tuners",             "SWEEP_TUNERS:",             VType::STRING, "all"},
        {"sweep_res",                "SWEEP_RES:",                VType::STRING, "auto"},
        {"sweep_dwell_ms",           "SWEEP_DWELL:",              VType::NUMBER, "5"},   // SWEEP_DWELL_DEFAULT_MS
        // gain by region: "<f1,f2,..>|<g0,g1,..>" (Hz | dB), "|" = no table
        {"sweep_gains",              "SWEEP_GAINS:",              VType::STRING, "|"},
        // how a gain table's regions are drawn: "noise" (every gain's noise at 0 dB) | "signal"
        {"sweep_levels",             "SWEEP_LEVELS:",             VType::STRING, "noise"},
        {"operating_mode",           "OPERATING_MODE:",           VType::STRING, "coherent"},
        // Trunk following (trunk_follow.hpp): on / off, voice VFOs at most,
        // follow encrypted / unit-to-unit calls, hear followed calls, hang
        // time (s), a talkgroup through every site that grants it. What it knows about each system is in trunk_systems.json
        {"trunk_follow",             "TRUNK_FOLLOW:",             VType::BOOL,   "0"},
        {"trunk_max_vfos",           "TRUNK_MAX_VFOS:",           VType::NUMBER, "2"},
        {"trunk_encrypted",          "TRUNK_ENCRYPTED:",          VType::BOOL,   "1"},
        {"trunk_unit",               "TRUNK_UNIT:",               VType::BOOL,   "1"},
        {"trunk_audio",              "TRUNK_AUDIO:",              VType::BOOL,   "1"},
        {"trunk_hang_s",             "TRUNK_HANG:",               VType::NUMBER, "2.0"},
        {"trunk_all_sites",          "TRUNK_ALL_SITES:",          VType::BOOL,   "0"},
        {"trunk_retune",             "TRUNK_RETUNE:",             VType::BOOL,   "0"},
        {"trunk_retune_cal",         "TRUNK_RETUNE_CAL:",         VType::BOOL,   "1"},
        {"trunk_retune_max_s",       "TRUNK_RETUNE_MAX:",         VType::NUMBER, "120"},
        {"trunk_tuners",             "TRUNK_TUNERS:",             VType::STRING, ""},
        // Station
        {"station_id",               "STATION_ID:",               VType::STRING, "KrakenSDR"},
        // the station's colour: a swatch id or "none" (docs/dev/station-identity.md at the repo root)
        {"station_color",            "STATION_COLOR:",            VType::STRING, "none"},
        {"location_source",          "LOCATION_SOURCE:",          VType::STRING, "gps"},
        {"static_location",          "STATIC_LOCATION:",          VType::STRING, "0,0,0"},
        // what the location source Phone takes from the phone: gps, both, compass or gyro
        {"phone_use",                "PHONE_USE:",                VType::STRING, "gps"},
        // a GPS station's typed array heading: auto (from the GPS) or degrees
        {"gps_heading",              "GPS_HEADING:",              VType::STRING, "auto"},
        // Web mapper output (built-in replacement for web_mapper_middleware).
        // Config precedes the enable flag in replay order so a restored
        // "enabled" starts with its key/mode/url already applied.
        {"web_mapper_mode",          "WEB_MAPPER_MODE:",          VType::STRING, "remote"},
        {"web_mapper_key",           "WEB_MAPPER_KEY:",           VType::STRING, ""},
        {"web_mapper_url",           "WEB_MAPPER_URL:",           VType::STRING, "wss://map.krakenrf.com:2096"},
        {"web_mapper_ws_port",       "WEB_MAPPER_WS_PORT:",       VType::NUMBER, "8021"},
        {"web_mapper_enabled",       "WEB_MAPPER:",               VType::BOOL,   "0"},
        // 📼 Recorder (IQ & audio, recorder.cpp): its folder and choices -
        // never started by the replay; the name / notes of the next recording
        // aren't kept
        {"recorder_dir",             "RECORDER_DIR:",             VType::STRING, "recordings"},
        {"recorder_mode",            "RECORDER_MODE:",            VType::STRING, "iq"},
        {"recorder_iq",              "RECORDER_IQ:",              VType::STRING, "full"},
        {"recorder_duration_s",      "RECORDER_DURATION:",        VType::NUMBER, "30"},
        {"recorder_band_vfo",        "RECORDER_BAND_VFO:",        VType::NUMBER, "-1"},
        {"recorder_audio_format",    "RECORDER_AUDIO_FORMAT:",    VType::STRING, "wav"},
        {"recorder_audio_rate",      "RECORDER_AUDIO_RATE:",      VType::NUMBER, "48000"},
        {"recorder_audio_kbps",      "RECORDER_AUDIO_KBPS:",      VType::NUMBER, "32"},
        {"recorder_audio_skip",      "RECORDER_AUDIO_SKIP:",      VType::BOOL,   "0"},
        {"recorder_audio_vfos",      "RECORDER_AUDIO_VFOS:",      VType::STRING, "all"},
        {"recorder_location",        "RECORDER_LOCATION:",        VType::BOOL,   "1"},
        {"recorder_antennas",        "RECORDER_ANTENNAS:",        VType::STRING, "all"},
        // DoA recording (config only — recording is never auto-started;
        // the target filename is transient and not persisted)
        // the recording's gate: a data point by distance (LOG_GATE_M: m, 0 =
        // automatic) or by time (LOG_INTERVAL: the period, 0.1-3600 s)
        {"log_gate",                 "LOG_GATE:",                 VType::STRING, "distance"},
        {"log_gate_m",               "LOG_GATE_M:",               VType::NUMBER, "0"},
        {"log_gate_sql",             "LOG_GATE_SQL:",             VType::BOOL,   "0"},   // + a point on each squelch open
        {"log_interval_sec",         "LOG_INTERVAL:",             VType::NUMBER, "1"},
        {"log_format",               "LOG_FORMAT:",               VType::STRING, "sqlite"},
        // Wideband board / host telemetry logs (wb_board.hpp): on/off, seconds
        // between rows, days plain (a stored value stays; 7 for a new install -
        // 30 before the gzip days), then days gzipped (0 = deleted after Keep)
        {"wb_log_enabled",           "WB_LOG_ENABLE:",            VType::BOOL,   "1"},
        {"wb_log_period_sec",        "WB_LOG_PERIOD:",            VType::NUMBER, "10"},
        {"wb_log_keep_days",         "WB_LOG_KEEP:",              VType::NUMBER, "7"},
        {"wb_log_zip_days",          "WB_LOG_ZIP:",               VType::NUMBER, "30"},
        // Spectrum / waterfall display preferences (UI:* keys)
        {"doa_convention",           "UI:DOA_CONV:",              VType::STRING, "compass"},
        {"waterfall_fft_ymax",       "UI:FFT_Y:",                 VType::NUMBER, "60"},
        {"waterfall_speed",          "UI:WF_SPEED:",              VType::NUMBER, "5"},
        {"waterfall_colormap",       "UI:WF_COLORMAP:",           VType::STRING, "sdryoussef"},
        {"waterfall_min_db",         "UI:WF_MIN:",                VType::NUMBER, "-10"},
        {"waterfall_max_db",         "UI:WF_MAX:",                VType::NUMBER, "50"},
        {"waterfall_autorange",      "UI:WF_AUTO:",               VType::BOOL,   "1"},
    };

    map<string, string> g_store;   // JSON key -> value in command-suffix form
    mutex g_mtx;                    // guards g_store
    mutex g_write_mtx;             // serializes file writes
    atomic<bool> g_dirty{false};
    atomic<bool> g_running{false};
    thread g_saver;
    // Debug playback (playback.cpp): the store as it was when playback
    // began; nothing is written while g_sandbox is set
    atomic<bool> g_sandbox{false};
    map<string, string> g_snapshot;

    const Setting* find_by_prefix(string_view cmd) {
        for (const Setting& s : SCHEMA)
            if (cmd.starts_with(s.prefix)) return &s;
        return nullptr;
    }

    string bool_suffix(string_view token) {
        return (token == "true" || token == "1") ? "1" : "0";
    }

    bool is_number(const string& s) {
        if (s.empty()) return false;
        char* end = nullptr;
        const double v = strtod(s.c_str(), &end);
        // strtod accepts "inf"/"nan", which would be written out as invalid JSON
        return end && *end == '\0' && is_finite_value(v);
    }

    // Serialize the whole store as pretty JSON (schema order) and write it
    // atomically and durably (write_file_atomic).
    void write_now() {
        lock_guard<mutex> wlk(g_write_mtx);
        if (g_sandbox.load()) return;   // debug playback: the file keeps the user's settings
        string out = "{\n";
        {
            lock_guard<mutex> lk(g_mtx);
            const size_t n = sizeof(SCHEMA) / sizeof(SCHEMA[0]);
            for (size_t i = 0; i < n; i++) {
                const Setting& s = SCHEMA[i];
                auto it = g_store.find(s.key);
                const string& v = (it != g_store.end()) ? it->second : string(s.def);
                out += "  \"";
                out += s.key;
                out += "\": ";
                switch (s.type) {
                    case VType::BOOL:
                        out += (v == "1" || v == "true") ? "true" : "false";
                        break;
                    case VType::NUMBER:
                        out += is_number(v) ? v : "0";
                        break;
                    case VType::STRING:
                        out += "\"" + json_escape(v) + "\"";
                        break;
                }
                out += (i + 1 < n) ? ",\n" : "\n";
            }
        }
        out += "}\n";

        if (!write_file_atomic(SETTINGS_FILE, out))
            cerr << "SettingsStore: could not save " << SETTINGS_FILE << " (" << strerror(errno)
                 << ") - previous settings kept" << endl;
    }
}

namespace SettingsStore {

void load() {
    string json;
    bool existed = false;
    {
        ifstream f(SETTINGS_FILE);
        if (f) {
            existed = true;
            stringstream ss; ss << f.rdbuf();
            json = ss.str();
        }
    }

    // Cut short or damaged (a card error, a hand edit): what can still be read
    // is used, and the file is kept - the save below replaces it, and with it
    // the keys and the station's position
    geo::Json whole;
    if (existed && (!geo::json_parse(json, &whole) || whole.type != geo::Json::OBJ)) {
        const string bad = string(SETTINGS_FILE) + ".bad";
        error_code ec;
        filesystem::copy_file(SETTINGS_FILE, bad, filesystem::copy_options::overwrite_existing, ec);
        cerr << "SettingsStore: " << SETTINGS_FILE << " is damaged (" << (ec ? "could not be copied" : "kept as " + bad)
             << ") - settings that can't be read are back at their defaults" << endl;
    }

    bool added_missing = false;
    {
        lock_guard<mutex> lk(g_mtx);
        for (const Setting& s : SCHEMA) {
            string token;
            if (existed && json_find(json, s.key, token) && (s.type != VType::NUMBER || is_number(token))) {
                g_store[s.key] = (s.type == VType::BOOL) ? bool_suffix(token) : token;
            } else {
                g_store[s.key] = s.def;
                added_missing = true;
            }
        }
    }

    // A file from before the one size limit of the Timeline's recording: limits raised above their defaults - or all of
    // them together under the new default - stay what they allowed, their sum
    if (string token; existed && !json_find(json, "brg_total_mb", token)) {
        lock_guard<mutex> lk(g_mtx);
        double sum = 0;
        bool raised = false;
        for (const char* key : {"brg_hist_mb", "brg_arch_mb", "brg_aud_mb", "brg_spec_mb"})
            for (const Setting& s : SCHEMA)
                if (!strcmp(s.key, key)) {
                    const double def = strtod(s.def, nullptr), v = is_number(g_store[key]) ? strtod(g_store[key].c_str(), nullptr) : def;
                    sum += v;
                    raised = raised || v > def;
                }
        if (raised || sum < 1000) g_store["brg_total_mb"] = to_string(llround(clamp(sum, 100.0, 1000000.0)));
    }

    // Keep the file complete: create it on first run, or backfill new keys.
    if (!existed || added_missing) write_now();

    cout << "SettingsStore: " << (existed ? "loaded" : "created")
         << " settings from " << SETTINGS_FILE << endl;
}

vector<string> apply_commands() {
    vector<string> out;
    lock_guard<mutex> lk(g_mtx);
    for (const Setting& s : SCHEMA) {
        auto it = g_store.find(s.key);
        out.push_back(string(s.prefix) + (it != g_store.end() ? it->second : string(s.def)));
    }
    return out;
}

void record(string_view command) {
    const Setting* s = find_by_prefix(command);
    if (!s) return;  // not a remembered setting
    string suffix(command.substr(strlen(s->prefix)));
    // A NUMBER setting with a non-numeric value would be written out as 0
    // (write_now) - keep the previous value instead.
    if (s->type == VType::NUMBER && !is_number(suffix)) {
        cerr << "SettingsStore: not saving non-numeric " << s->key << " '" << suffix << "'" << endl;
        return;
    }
    {
        lock_guard<mutex> lk(g_mtx);
        auto it = g_store.find(s->key);
        if (it != g_store.end() && it->second == suffix) return;  // unchanged
        g_store[s->key] = suffix;
    }
    g_dirty.store(true, memory_order_relaxed);
}

bool is_known(string_view command) {
    return find_by_prefix(command) != nullptr;
}

vector<string> reset_to_defaults() {
    {
        lock_guard<mutex> lk(g_mtx);
        for (const Setting& s : SCHEMA) g_store[s.key] = s.def;
    }
    g_dirty.store(false, memory_order_relaxed);
    write_now();  // persist the hardcoded defaults immediately
    return apply_commands();
}

void flush() {
    if (g_dirty.exchange(false, memory_order_acq_rel)) write_now();
}

void start() {
    if (g_running.exchange(true)) return;
    g_saver = thread([]() {
        while (g_running.load(memory_order_relaxed)) {
            // ~1s debounce, polled in 100 ms steps so shutdown is prompt.
            for (int i = 0; i < 10 && g_running.load(memory_order_relaxed); i++)
                this_thread::sleep_for(chrono::milliseconds(100));
            if (g_dirty.exchange(false, memory_order_acq_rel)) write_now();
        }
    });
}

void begin_sandbox() {
    if (g_sandbox.load()) return;
    flush();   // the user's last change before playback is theirs: written now
    {
        lock_guard<mutex> wlk(g_write_mtx);   // no write in flight
        lock_guard<mutex> lk(g_mtx);
        g_snapshot = g_store;
        g_sandbox.store(true);
    }
}

void end_sandbox() {
    if (!g_sandbox.load()) return;
    {
        lock_guard<mutex> wlk(g_write_mtx);
        lock_guard<mutex> lk(g_mtx);
        g_store = g_snapshot;
        g_snapshot.clear();
        g_dirty.store(false);
        g_sandbox.store(false);
    }
}

bool sandboxed() { return g_sandbox.load(); }

void stop() {
    if (!g_running.exchange(false)) return;
    if (g_saver.joinable()) g_saver.join();
    if (g_dirty.exchange(false, memory_order_acq_rel)) write_now();  // final flush
}

} // namespace SettingsStore
