#include "control_handler.hpp"
#include "load_guard.hpp"
#include "sweep.hpp"
#include "wb_board.hpp"
#include "playback.hpp"
#include "recorder.hpp"
#include "globals.hpp"
#include "config.hpp"
#include "channel_manager.hpp"
#include "signal_processing/fm_demodulator.hpp"
#include "signal_processing/audio_mixer.hpp"
#include "signal_processing/fft_processor.hpp"
#include "signal_processing/beamformer.hpp"
#include "signal_processing/music_processor.hpp"
#include "signal_processing/bin_doa.hpp"
#include "sigclass_service.hpp"
#include "decimator_manager.hpp"
#include "scanner_manager.hpp"
#include "continuous_scanner.hpp"
#include "station_info.hpp"
#include "settings_store.hpp"
#include "doa_logger.hpp"
#include "message_builders.hpp"
#include "incidents.hpp"
#include "saved_freqs.hpp"
#include "sf_scanner.hpp"
#include "trunk_follow.hpp"
#include "decoder_log.hpp"
#include "decoder_secrets.hpp"
#include "rdf_mapper.hpp"
#include "array_cal.hpp"
#include "voice2text.hpp"
#include "bearing_history.hpp"
#include "bearing_recs.hpp"
#include "bearing_audio.hpp"
#include "timeline_spectrum.hpp"
#include "networking/data_receiver.hpp"
#include "networking/web_mapper.hpp"
#include "networking/websocket_server.hpp"
#include "utils/json_escape.hpp"
#include "utils/fs_compat.hpp"
#include "ai_map.hpp"
#include "ai_manager.hpp"
#include "ai_mcp.hpp"
#include "geo_address.hpp"   // geo::json_parse
#include "digital/dig_plugin.hpp"
#include "utils/parse_num.hpp"
#include "power.hpp"
#include "wifi_country.hpp"
#include "updater.hpp"
#include "antenna_bias.hpp"
#include "edu_cal.hpp"
#include "edu_stats_service.hpp"
#include "submit.hpp"
#include "offline_maps.hpp"
#include "mobile_pos.hpp"
#include "nav_guide.hpp"
#include "roads_store.hpp"
#include "cert_status.hpp"
#include <string>
#include <utility>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <iomanip>
#include <optional>
#include <stdexcept>
#include <map>
#include <mutex>
#include <vector>
#include <atomic>
#include <thread>

using namespace std;

extern std::atomic<int> active_channel;
extern DecimatorManager decimator_manager;
extern std::atomic<float> current_edge_clip;

// --- Parsing helpers ---
static bool parse_bool(string_view sv) {
    return sv == "1" || sv == "true";
}
// Strict: the WHOLE value must be the number (trailing whitespace allowed).
// stof/stod/stoi stop at the first bad character, so "GAIN:40x" applied 40
// while the raw "40x" was saved - and the settings writer, unable to read it
// back as a number, stored 0 (the next start came up at 0 dB). A throw here is
// the existing "ignore the malformed command" path (not applied, saved or echoed).
static void require_whole(const string& s, size_t used) {
    while (used < s.size() && isspace(static_cast<unsigned char>(s[used]))) used++;
    if (used != s.size()) throw std::invalid_argument("not a number: " + s);
}
static float parse_float(string_view msg, size_t offset) {
    const string s(msg.substr(offset));
    size_t used = 0;
    const float v = std::stof(s, &used);
    require_whole(s, used);
    if (!is_finite_value(v)) throw std::invalid_argument("non-finite number: " + s);
    return v;
}
static double parse_double(string_view msg, size_t offset) {
    const string s(msg.substr(offset));
    size_t used = 0;
    const double v = std::stod(s, &used);
    require_whole(s, used);
    if (!is_finite_value(v)) throw std::invalid_argument("non-finite number: " + s);
    return v;
}
static int parse_int(string_view msg, size_t offset) {
    const string s(msg.substr(offset));
    size_t used = 0;
    const int v = std::stoi(s, &used);
    require_whole(s, used);
    return v;
}

// --- Decimator iteration helpers ---
template<typename Fn>
static void forEachMusicProcessor(Fn&& fn) {
    for (const auto& d : decimator_manager.getAllDecimators()) {
        if (d && d->music_processor && !d->being_deleted.load(std::memory_order_relaxed))
            fn(d->music_processor.get());
    }
}

// Current MUSIC frame settings (shared by every VFO; the first one answers)
static int current_music_snapshot_length() {
    int v = 256;
    for (const auto& d : decimator_manager.getAllDecimators()) {
        if (d && d->music_processor && !d->being_deleted.load(std::memory_order_relaxed)) {
            v = static_cast<int>(d->music_processor->getConfig().snapshot_length);
            break;
        }
    }
    return v;
}
static int current_music_num_snapshots() {
    int v = 32;
    for (const auto& d : decimator_manager.getAllDecimators()) {
        if (d && d->music_processor && !d->being_deleted.load(std::memory_order_relaxed)) {
            v = static_cast<int>(d->music_processor->getConfig().num_snapshots);
            break;
        }
    }
    return v;
}

// --- Broadcast helpers ---
static void broadcast(const string& json) {
    WebSocketServer::broadcast_json_message(json);
}

// True while the saved settings are replayed (see the note further down)
static std::atomic<bool> g_replaying_settings{false};
// the startup replay ran (the sweep's saved plan is the client's): until then
// a sweep mode adopted from heimdall's header leaves the plan to the replay
static std::atomic<bool> g_settings_replayed{false};

// --- AI assistant + decoder plugins ---
//   AI_STATE                       -> {"ai_state":{...,"log":[...]}} + plugins, conversations, marks
//   AI_ASK:{"text":..,"view":{..},"new":bool}   a question (view = the page's screen context;
//                                  new = start a new conversation)
//   AI_NEW                         the next question starts a new conversation
//   AI_TEST | AI_CANCEL
//   AI_READONLY:0|1                the assistant may only look (persisted)
//   AI_MODEL:<alias / name | "">   the model for the next questions (persisted; "" = ai_config.json's)
//   AI_EFFORT:<low..max | "">      its effort (persisted; "" = the CLI's default)
//   AI_PAGE:<id>                   a page announces its id (map / viewshed commands go to it)
//   AI_PAGE_REPLY:{"id":..,..}     a page's answer to {"ai_page":{..}} (ai_mcp.cpp)
//   AI_MAP_GET                     -> {"ai_map":{..}} (the assistant's map layers)
//   AI_MAP_DELETE:<layer id>       removes one (-> {"ai_map":{..}})
//   AI_SESSIONS                    -> {"ai_sessions":[...]} (conversations)
//   AI_SESSION_GET:id              -> {"ai_session":{...,chat,activity}}
//   AI_SESSION_SELECT:id | AI_SESSION_DELETE:id
//   AI_MARKS                       -> {"ai_marks":[...]} (identifications: the spectrum badges)
//   AI_MARK_DELETE:id
//   PLUGINS_LIST | PLUGINS_RESCAN  -> {"plugins":[...]}
//   PLUGIN_CODECS                  -> {"codecs":{...}} (installed voice codecs)
//   PLUGIN_AUTO:id:0|1             take part in "Auto detect" (persisted as
//                                  AUTO_DETECT_OFF:, -> {"plugins":[...]})
static void ai_error(const string& cmd, const string& err) {
    broadcast("{\"ai_error\":{\"cmd\":\"" + json_escape(cmd) + "\",\"error\":\"" + json_escape(err) + "\"}}");
}

static void handle_ai_command(string_view message) {
    auto& ai = AiManager::instance();
    auto rest = [&](size_t n) { return string(message.substr(n)); };
    string err;
    string cmd = string(message.substr(0, message.find(':')));
    if (message == "AI_STATE") {
        broadcast(ai.state_json(true));
        broadcast(AiManager::plugins_message());
        broadcast(ai.marks_message());
        broadcast(aimap::message());
        AiManager::sessions_async();
        std::thread([] { broadcast(dig::codec_status_message()); }).detach();
        return;
    } else if (message == "PLUGIN_CODECS") {
        // which voice codecs the decoders find (runs a tool: worker thread)
        std::thread([] { broadcast(dig::codec_status_message()); }).detach();
        return;
    } else if (message == "AI_SESSIONS") {
        AiManager::sessions_async();
        return;
    } else if (message.starts_with("AI_SESSION_GET:")) {
        AiManager::session_async(rest(15));
        return;
    } else if (message.starts_with("AI_SESSION_SELECT:")) {
        err = ai.select_session(rest(18));
    } else if (message.starts_with("AI_SESSION_DELETE:")) {
        err = ai.delete_session(rest(18));
    } else if (message == "AI_TEST") {
        err = ai.test();
    } else if (message == "AI_CANCEL") {
        ai.cancel();
    } else if (message == "AI_NEW") {
        ai.new_conversation();
    } else if (message.starts_with("AI_READONLY:")) {
        const string v = rest(12);
        if (v != "0" && v != "1") {
            err = "format: AI_READONLY:0|1";
        } else {
            ai.set_readonly(v == "1");
            if (!g_replaying_settings.load()) SettingsStore::record(string(message));   // not echoed: saved here
            cout << "AI assistant: " << (v == "1" ? "read only" : "control allowed") << endl;
        }
    } else if (message.starts_with("AI_MODEL:") || message.starts_with("AI_EFFORT:")) {
        const bool model = message.starts_with("AI_MODEL:");
        const string v = rest(model ? 9 : 10);
        if (!(model ? ai.set_model(v) : ai.set_effort(v))) {
            err = model ? "AI_MODEL: a model alias (sonnet, opus, haiku, fable) or a full model name"
                        : "AI_EFFORT: low | medium | high | xhigh | max (or empty)";
        } else if (!g_replaying_settings.load()) {
            SettingsStore::record(string(message));   // not echoed: ai_state carries it
        }
    } else if (message.starts_with("AI_PAGE:")) {
        ai.note_page(rest(8));
        return;
    } else if (message.starts_with("AI_PAGE_REPLY:")) {
        ai_mcp::page_reply(rest(14));
        return;
    } else if (message == "AI_MAP_GET") {
        broadcast(aimap::message());
        return;
    } else if (message.starts_with("AI_MAP_DELETE:")) {
        string sum;
        err = aimap::remove(rest(14), &sum);
        if (err.empty()) {
            broadcast(aimap::message());
            cout << "AI map layer removed by a page: " << rest(14) << endl;
        }
    } else if (message.starts_with("AI_ASK:")) {
        geo::Json j;
        const string body = rest(7);
        if (body.size() > 64 * 1024 || !geo::json_parse(body, &j) || j.type != geo::Json::OBJ) {
            err = "format: AI_ASK:{\"text\":..,\"view\":{..},\"new\":false}";
        } else {
            // the page's view, re-serialised (so it is valid JSON whatever
            // the page sent)
            string view = "{}";
            if (const geo::Json* v = j.get("view"); v && v->type == geo::Json::OBJ) view = ai_mcp::to_json(*v);
            const geo::Json* nw = j.get("new");
            err = ai.ask(j.str("text"), view, nw && nw->type == geo::Json::BOOL && nw->b, j.str("page"));
        }
    } else if (message == "AI_MARKS") {
        broadcast(ai.marks_message());
        return;
    } else if (message.starts_with("AI_MARK_DELETE:")) {
        err = ai.forget(rest(15));
    } else if (message == "PLUGINS_LIST") {
        broadcast(AiManager::plugins_message());
        return;
    } else if (message == "PLUGINS_RESCAN") {
        // runs every plugin's --info: on a worker thread, not this (uWS) one
        dig::PluginRegistry::instance().scan_async([] { broadcast(AiManager::plugins_message()); });
        return;
    } else if (message.starts_with("PLUGIN_AUTO:")) {
        // not gated on the assistant: it only chooses which decoders run
        string p = rest(12);
        size_t c = p.rfind(':');
        string id = c == string::npos ? "" : p.substr(0, c), v = c == string::npos ? "" : p.substr(c + 1);
        if (!dig::PluginRegistry::valid_id(id) || (v != "0" && v != "1")) {
            err = "format: PLUGIN_AUTO:id:0|1";
        } else {
            auto& reg = dig::PluginRegistry::instance();
            if (reg.set_auto(id, v == "1")) {
                cout << "Auto detect: " << id << (v == "1" ? " on" : " off") << endl;
                SettingsStore::record("AUTO_DETECT_OFF:" + reg.auto_off_list());   // never replayed itself
            }
            broadcast(AiManager::plugins_message());
            return;
        }
    } else {
        err = "unknown command";
    }
    if (!err.empty()) {
        cout << "AI assistant: " << cmd << " refused (" << err << ")" << endl;
        ai_error(cmd, err);
    }
}

// --- Multi-browser settings sync ---
// Every state-changing command a browser sends is echoed to ALL connected
// browsers as {"sync_cmd":"<command>"} so their UIs stay in sync. The latest
// value of selected commands is also stored and replayed to newly connecting
// clients (the backend, not the browser, is the source of truth).
static std::map<string, string> sync_replay_store;
static std::mutex sync_store_mutex;

static string make_sync_cmd_json(string_view cmd) {
    return "{\"sync_cmd\":\"" + json_escape(cmd) + "\"}";
}

// --- KrakenSDR Wideband (downconverter) variant ---
// Full variant state for the browser: whether the mode is active (--wideband),
// the selected mixing side / ring, and the hardware constants (IF, LO span,
// ring boundaries and radii) the UI needs to compute per-frequency side
// availability and the ring indicator locally. Sent on connect and
// re-broadcast whenever the side or ring changes. rf_min/max is the union of
// all sides (the side auto-switches with the frequency).
static string build_wb_variant_json() {
    bool en = wb_variant_enabled.load(std::memory_order_relaxed);
    int side = wb_variant_mixer_side.load(std::memory_order_relaxed);
    uint64_t min_hz = 0, max_hz = 0;
    if (en) wb_variant_rf_union_range(min_hz, max_hz);
    stringstream ss;
    ss << "{\"wb_variant\":{\"enabled\":" << (en ? "true" : "false")
       << ",\"if_hz\":" << WB_VARIANT_IF_HZ
       << ",\"lo_min_hz\":" << WB_LO_MIN_HZ
       << ",\"lo_max_hz\":" << WB_LO_MAX_HZ
       << ",\"ring1_hz\":" << WB_RING_CENTER_MIN_HZ
       << ",\"ring2_hz\":" << WB_RING_INNER_MIN_HZ
       << ",\"ring_radii_mm\":[" << WB_RING_RADIUS_MM[0] << ","
       << WB_RING_RADIUS_MM[1] << "," << WB_RING_RADIUS_MM[2] << "]"
       << ",\"side\":\"" << wb_mixer_side_name(side) << "\""
       << ",\"array\":" << wb_variant_array.load(std::memory_order_relaxed)
       << ",\"lo_current\":" << wb_variant_lo_current.load(std::memory_order_relaxed)
       << ",\"rf_min_hz\":" << min_hz
       << ",\"rf_max_hz\":" << max_hz << "}}";
    return ss.str();
}

// Read-only queries change no state - echoing them would just be noise.
static bool is_query_command(string_view msg) {
    return msg.starts_with("GET_") ||
           msg.starts_with("SCANNER_GET_") ||
           msg == "CONTINUOUS_SCANNER_STATUS" ||
           msg.starts_with("LOG_LIST") ||      // recordings listing query
           msg.starts_with("LOG_DELETE:") ||   // delete acks via its own list broadcast
           msg.starts_with("AI_") ||           // AI assistant: results come as ai_event / ai_state
           msg.starts_with("EDU_STATS:") ||    // Educational: {"edu_stats"} broadcasts
           msg.starts_with("EDU_OFFSET:") ||   // Educational: {"edu_offset"} broadcasts (not saved)
           msg.starts_with("PLUGIN") ||        // plugins: own broadcasts
           // bearing history: a deletion / an export answer with {"brg_hist":...};
           // BRG_HIST_SEL: (a command of the first bearing-history pages) is ignored
           msg.starts_with("BRG_HIST_SEL:") || msg.starts_with("BRG_HIST_DELETE:") ||
           msg.starts_with("BRG_HIST_EXPORT") ||
           // recordings: answered by the status' rec member / the asking page's list
           msg.starts_with("BRG_REC_") ||
           // bearing audio: the deletion answers with the status (not persisted, not echoed)
           msg == "BRG_AUD_DELETE" || msg.starts_with("BRG_AUD_Q:") || msg.starts_with("BRG_AUD_ENV:") ||
           msg == "BRG_SPEC_DELETE" ||         // the Timeline's spectrum: the same
           // the archives' list / deletion / export: {"brg_arch":..} and the status' arch.last
           msg == "BRG_ARCH_LIST" || msg.starts_with("BRG_ARCH_DELETE:") || msg.starts_with("BRG_ARCH_EXPORT:") ||
           msg.starts_with("SF_") ||           // 📻 saved frequencies + map markers: {"savedfreq":...} broadcasts
           msg.starts_with("SFSCAN_") ||       // 📻 saved-frequency scan: {"sfscan":...} broadcasts (saves its settings itself)
           msg.starts_with("TRUNK_") ||        // trunk following: {"trunk":...} broadcasts (saves its settings itself)
           msg.starts_with("ARRAY_CAL") ||     // ✈ array calibration: {"array_cal":...} broadcasts
           msg.starts_with("RECORDER_") ||     // 📼 recorder: {"recorder":...} / {"recordings":...} broadcasts
           msg.starts_with("AUDIO_VFO:") ||    // 🔊 VFOs heard: decimator_info broadcasts
           // 🗣 Voice to Text actions: {"voice2text":...} / decimator_info broadcasts
           msg.starts_with("VOICE2TEXT_VFO:") || msg.starts_with("VOICE2TEXT_DOWNLOAD:") ||
           msg.starts_with("VOICE2TEXT_LOBE:") ||
           msg == "VOICE2TEXT_CLEAR" ||
           // operating mode / independent tuners: {"operating_mode":...} broadcasts
           msg.starts_with("OPERATING_MODE:") || msg.starts_with("WIDEBAND_MODE:") ||
           msg.starts_with("TUNER_") || msg.starts_with("TUNERS:") ||
           // sweep mode: {"sweep":...} broadcasts (the handlers save their settings)
           msg.starts_with("SWEEP_") ||
           // road data for directions: {"roads":...} broadcasts (ROADS_DEL: page-only, never saved)
           msg.starts_with("ROADS_") ||
           msg.starts_with("NAV_") ||          // directions: {"nav":...} broadcasts (page-only, never saved)
           msg.starts_with("FFT_DECIMATION:") ||  // removed setting, ignored
           msg.starts_with("RDF_GATE");           // removed (the recording's LOG_GATE / LOG_GATE_M / LOG_INTERVAL), ignored
}

// What a command (taken, not refused) does to the Bearings status ({"brg_hist":..}, bhist::status_message; 2026-12-19,
// bearing-history.md "The status after a command"): 2 - its new state is true when the command returns (the status
// goes out at once), 1 - another thread makes it true a moment later (the store's, the audio writer's, the archives'
// thread: the status goes out when it has changed - WebSocketServer::bh_status_after_command), 0 - nothing it says
static int bh_status_effect(string_view m) {
    // (the recordings' list and a delete's preview: a page's own questions, they change nothing)
    if (m == "BRG_REC_LIST" || m.starts_with("BRG_REC_DELQ:")) return 0;
    // the deletions, the cancels and the archives' jobs: done on their threads
    if (m.starts_with("BRG_HIST_DELETE:") || m == "BRG_AUD_DELETE" || m == "BRG_SPEC_DELETE" || m == "BRG_HIST_EXPORT_CANCEL" || m == "BRG_REC_SAVE_CANCEL" ||
        m.starts_with("BRG_ARCH_DELETE:") || m.starts_with("BRG_ARCH_EXPORT:"))
        return 1;
    // the switches, the limits, the audio's quality, the recordings' marks (new, name, delete, keep, save), an export's
    // start; the gate and its interval; a DoA session (its log member); the station's place and heading (gate.why, hdg)
    if (m.starts_with("BRG_HIST:") || m.starts_with("BRG_HIST_IDS:") || m.starts_with("BRG_HIST_MB:") || m.starts_with("BRG_HIST_EXPORT:") ||
        m.starts_with("BRG_ARCH_MB:") || m.starts_with("BRG_ARCH_DAYS:") || m.starts_with("BRG_KEEP_H:") || m.starts_with("BRG_TOTAL_MB:") || m.starts_with("BRG_AUD:") || m.starts_with("BRG_AUD_MB:") ||
        m.starts_with("BRG_AUD_KBPS:") || m.starts_with("BRG_SPEC") || m.starts_with("BRG_REC_") || m.starts_with("LOG_INTERVAL:") || m.starts_with("LOG_GATE:") ||
        m.starts_with("LOG_GATE_M:") || m.starts_with("LOG_GATE_SQL:") || m.starts_with("LOG_START") || m.starts_with("LOG_STOP") || m.starts_with("LOCATION_SOURCE:") ||
        m.starts_with("PHONE_USE:") || m.starts_with("STATIC_LOCATION:") || m.starts_with("GPS_HEADING:"))
        return 2;
    return 0;
}

// Commands whose latest value is replayed to newly connecting clients.
// FM/DOA are rebuilt from live atomics instead (the scanner mutates them
// without going through a command); gain/frequency/channel/averaging reach
// new clients continuously via the binary FFT header.
static bool is_replayed_command(string_view msg) {
    static const char* prefixes[] = {
        "TOPOLOGY:", "CUSTOM_POSITIONS:", "ARRAY_LAYOUT:", "RADIUS:", "SPACING:", "ELEVATION_RESOLUTION:",
        "MUSIC_NUM_SNAPSHOTS:", "MUSIC_SNAPSHOT_LENGTH:",
        "MUSIC_FB_AVERAGING:", "MUSIC_COVARIANCE_ALPHA:", "EDGE_CLIP:",
        "MUSIC_SIGNAL_SOURCES:", "ULA_MODE:", "CUSTOM_MODE:", "ARRAY_OFFSET:",
        // Beamforming settings (on/off itself rides system_status; the mode
        // only does while beamforming is on)
        "BEAMFORMING_MODE:", "MANUAL_STEERING:", "STEERING_ANGLE:",
        "MVDR_DIAGONAL_LOADING:",
        "BIN_DOA:",   // 🎨 bearing spectrum
        "LOAD_SAVE:",   // load saving
        "EDU_DOA:",   // Educational mode (all DoA estimators)
        "EDU_SMOOTH:",   // Educational: ULA spatial smoothing
        "CW_PITCH:", "CW_WIDTH:",   // the CW demod's BFO pitch and filter
        "SIGCLASS:",  // Signal ID (the pages draw the {"sigclass"} state)
        "STATION_ID:", "STATION_COLOR:", "LOCATION_SOURCE:", "STATIC_LOCATION:", "GPS_HEADING:",
        "LOG_INTERVAL:", "LOG_FORMAT:",
        "WEB_MAPPER:", "WEB_MAPPER_MODE:", "WEB_MAPPER_KEY:",
        "WEB_MAPPER_URL:", "WEB_MAPPER_WS_PORT:",
        "LOG_GATE:", "LOG_GATE_M:", "LOG_GATE_SQL:",   // the DoA recording's gate (with LOG_INTERVAL: its period; the brg_hist status)
    };
    for (const char* p : prefixes) {
        if (msg.starts_with(p)) return true;
    }
    return false;
}

// The KrakenPro API key is a secret: every browser receives the sync_cmd
// echo of each applied command and the replay on connect, and the page is
// served to anyone who can reach it. So the key is never sent to browsers -
// they only learn whether one is saved (WEB_MAPPER_KEY_SET:1/0). The real
// key is still persisted and used by the web mapper.
static string redact_for_sync(string_view msg) {
    constexpr string_view KEY_CMD = "WEB_MAPPER_KEY:";
    if (msg.starts_with(KEY_CMD)) {
        return string("WEB_MAPPER_KEY_SET:") + (msg.size() > KEY_CMD.size() ? "1" : "0");
    }
    return string(msg);
}

// A command a handler refused (out of range, can't apply now). Thrown from
// handle_message_impl so the dispatcher neither persists nor echoes it: a
// rejected command used to be recorded to disk and broadcast anyway,
// replacing the valid saved value (and showing it in every browser).
struct CommandRejected : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Educational mode's offsets (EDU_OFFSET:, part E of docs/dev/educational-doa.md): one state for
// every VFO's MUSIC (uWS thread only), not persisted - an experiment starts from none
static MUSICProcessor::EduOffset g_edu_offset;

static string edu_offset_message() {
    const auto& o = g_edu_offset;
    string s = string("{\"edu_offset\":{\"on\":") + (o.on ? "true" : "false") + ",\"bearing\":";
    char b[32];
    if (std::isfinite(o.bearing_deg)) { snprintf(b, sizeof b, "%.1f", o.bearing_deg); s += b; } else s += "null";
    for (int k = 0; k < 2; k++) {
        const auto& v = k ? o.gain_db : o.phase_deg;
        s += k ? "],\"gain_db\":[" : ",\"phase_deg\":[";
        for (size_t i = 0; i < v.size(); i++) { snprintf(b, sizeof b, "%s%.2f", i ? "," : "", v[i]); s += b; }
    }
    snprintf(b, sizeof b, "%.1f", o.snr_db);
    s += string("],\"errors\":") + (o.errors ? "true" : "false") + ",\"sim\":" + (o.simulated ? "true" : "false") +
         ",\"snr\":" + b + ",\"paths\":[";
    for (size_t i = 0; i < o.paths.size(); i++) {
        const auto& p = o.paths[i];
        char l[128];
        snprintf(l, sizeof l, "%s{\"bearing\":%.1f,\"level\":%.1f,\"phase\":%.1f,\"coh\":%.3f}", i ? "," : "",
                 p.bearing_deg, p.level_db, p.phase_deg, p.coherence);
        s += l;
    }
    return s + "]}}";
}

// EDU_OFFSET:off | EDU_OFFSET:on=1;bearing=<deg|none>;phase=<p0>,<p1>,...;gain=<g0>,<g1>,... (deg, dB)
// bearing (of the simulated signal, sim=1): MUSIC's azimuth with the array offset (counter-clockwise; the page converts its compass)
// also ;err=0|1 (the phases / gains applied; default 1), ;sim=0|1 (a simulated signal from `bearing`
// in place of the received one), ;snr=<dB>, ;paths=<deg>:<dB>:<phase deg>:<coherence 0..1>|... (up to 4)
static void edu_offset_command(string_view v) {
    MUSICProcessor::EduOffset o;
    if (v != "off") {
        auto nums = [](string_view list, std::vector<double>* out) {
            out->clear();
            while (!list.empty()) {
                const size_t c = list.find(',');
                const string one(list.substr(0, c));
                size_t used = 0;
                double x = 0.0;
                try { x = std::stod(one, &used); } catch (...) { used = 0; }
                if (one.empty() || used != one.size() || !std::isfinite(x) || std::fabs(x) > 1e4 || out->size() >= DOA_NUM_ELEMENTS)
                    throw CommandRejected("EDU_OFFSET: bad number '" + one + "'");
                out->push_back(x);
                if (c == string_view::npos) break;
                list.remove_prefix(c + 1);
            }
        };
        while (!v.empty()) {
            const size_t sc = v.find(';');
            const string_view kv = v.substr(0, sc);
            const size_t eq = kv.find('=');
            if (eq == string_view::npos) throw CommandRejected("format: EDU_OFFSET:off|on=1;bearing=<deg|none>;phase=...;gain=...");
            const string_view k = kv.substr(0, eq), val = kv.substr(eq + 1);
            if (k == "on") o.on = val == "1";
            else if (k == "bearing") {
                if (val == "none" || val.empty()) o.bearing_deg = std::numeric_limits<double>::quiet_NaN();
                else {
                    std::vector<double> one;
                    nums(val, &one);
                    if (one.size() != 1) throw CommandRejected("EDU_OFFSET: one bearing");
                    o.bearing_deg = std::fmod(std::fmod(one[0], 360.0) + 360.0, 360.0);
                }
            }
            else if (k == "err") o.errors = val != "0";
            else if (k == "sim") o.simulated = val == "1";
            else if (k == "snr") {
                std::vector<double> one;
                nums(val, &one);
                if (one.size() != 1 || std::fabs(one[0]) > 60.0) throw CommandRejected("EDU_OFFSET: snr within +-60 dB");
                o.snr_db = one[0];
            }
            else if (k == "paths") {
                string_view rest = val;
                while (!rest.empty()) {
                    const size_t bar = rest.find('|');
                    string one(rest.substr(0, bar));
                    std::replace(one.begin(), one.end(), ':', ',');
                    std::vector<double> f;
                    nums(one, &f);
                    if (f.size() != 4 || std::fabs(f[1]) > 60.0 || f[3] < 0.0 || f[3] > 1.0 ||
                        o.paths.size() >= MUSICProcessor::MAX_EDU_PATHS)
                        throw CommandRejected("EDU_OFFSET: up to 4 paths <deg>:<dB, +-60>:<phase>:<coherence 0..1>");
                    o.paths.push_back({std::fmod(std::fmod(f[0], 360.0) + 360.0, 360.0), f[1], f[2], f[3]});
                    if (bar == string_view::npos) break;
                    rest.remove_prefix(bar + 1);
                }
            }
            else if (k == "phase") nums(val, &o.phase_deg);
            else if (k == "gain") {
                nums(val, &o.gain_db);
                for (double g : o.gain_db) if (std::fabs(g) > 40.0) throw CommandRejected("EDU_OFFSET: gains within +-40 dB");
            }
            else throw CommandRejected("EDU_OFFSET: unknown key");
            if (sc == string_view::npos) break;
            v.remove_prefix(sc + 1);
        }
    }
    if (o.on) o.activate();   // (on = something is in effect)
    g_edu_offset = o;
    forEachMusicProcessor([&](auto* mp) { mp->setEduOffset(o); });
}


// When a handler normalizes its value (clamp, wrap), it records the command
// as actually applied; that - not the raw request - is persisted and echoed,
// so e.g. AVG:5 is stored as AVG:1 and a browser's field snaps to the real
// value. Every dispatch runs on the uWS loop thread (browser commands, the
// deferred settings replay and the web mapper's deferred cloud settings).
static std::optional<string> g_applied_cmd;
static void set_applied(string_view prefix, double value, int decimals) {
    ostringstream os;
    os << prefix << fixed << setprecision(decimals) << value;
    g_applied_cmd = os.str();
}

static void store_for_replay(string_view msg, size_t key_len) {
    std::lock_guard<std::mutex> lock(sync_store_mutex);
    sync_replay_store[string(msg.substr(0, key_len))] = string(msg);
}

// --- Backend settings persistence ---
// Which commands are remembered (and how) is defined by the schema in
// settings_store.cpp; SettingsStore::record() simply ignores commands that
// aren't in it. True while we are replaying the saved file ourselves, so the
// record hooks don't re-save commands mid-restore. The replay runs on the uWS
// loop thread (see data_receiver.cpp), so no browser command can interleave
// with it - one arriving meanwhile is dispatched, and saved, after it.
// (g_replaying_settings is defined above handle_ai_command, which uses it)

// --- Decimator (VFO) setup persistence ---
// The VFO set is dynamic (count, per-VFO tuning/bandwidth/demod/squelch, the
// VFOs heard), so it is remembered as ONE composite DECIMATORS: setting rather
// than per-command schema entries. The VFOs heard (🔊) are stored as list
// POSITIONS, not ids: ids can become non-contiguous after removals but are
// renumbered 0..N-1 on the next start. "0,2" = the first and third, "-1" =
// none (was ONE position - the single "Audio Src": an older kraken_doa reads
// the first number, "-1" as the first VFO). The bandwidth: field 2 the nearest
// BANDWIDTH_OPTIONS index (what an older kraken_doa reads), the last field
// (12) the bandwidth in Hz (arbitrary bandwidths; a file without it: the index).
static string build_decimator_snapshot() {
    auto info = decimator_manager.getDecimatorInfoList();
    // the trunk manager's voice VFOs are never part of the user's setup: left
    // out, the positions of the VFOs heard counted without them
    info.erase(std::remove_if(info.begin(), info.end(),
                              [](const DecimatorManager::DecimatorInfo& d) { return trunk::is_trunk_vfo(d.id); }),
               info.end());
    string heard;
    for (size_t i = 0; i < info.size(); i++)
        if (info[i].audio_out) heard += (heard.empty() ? "" : ",") + to_string(i);
    if (heard.empty()) heard = "-1";
    ostringstream ss;
    ss << heard << "|" << fixed << setprecision(2);
    for (size_t i = 0; i < info.size(); i++) {
        const auto& d = info[i];
        if (i) ss << ";";
        float off = d.frequency_offset_hz;
        trunk::home_offset(d.id, &off);   // (a control VFO an excursion moved: where it is at home)
        ss << off << "," << d.bandwidth_index << ","
           << DecimatorManager::demodModeToString(d.demod_mode) << ","
           << (d.squelch_enabled ? 1 : 0) << "," << d.squelch_level << ","
           << d.squelch_method << ",0,"   // (was the eigenvalue threshold: the column stays for older files)
           << dig::mode_string(static_cast<dig::Mode>(d.digital_mode), d.digital_plugin) << ","
           << dig::options_to_string(d.digital_opts) << ",";
        auto inst = decimator_manager.getDecimator(d.id);
        ss << (inst ? inst->tuner_channel.load() : 0) << "," << (d.transcribe ? 1 : 0)
           << "," << d.bandwidth_hz;
    }
    return ss.str();
}

// Call after any command that mutates the VFO set. Skipped while either
// scanner runs: the scanners move VFOs themselves, and any snapshot taken then
// would capture their transient state.
static void record_decimator_snapshot() {
    if (g_replaying_settings.load()) return;
    // the trunk manager setting up its voice VFOs: the snapshot leaves them out anyway
    if (trunk::dispatching()) return;
    // While a scanner runs, the live VFO set is the scan's (offsets, VFOs heard,
    // bandwidths it moved) - saving it made the scan state the user's setup
    // after a restart. Edits made during a scan are therefore not persisted.
    if (scanner_manager.isRunning() || continuous_scanner.isRunning() || sfscan::running()) return;
    SettingsStore::record("DECIMATORS:" + build_decimator_snapshot());
}

// Restore a saved snapshot: grow/shrink to the saved VFO count, apply each
// VFO's settings positionally, then the VFOs heard. Parses the whole
// snapshot before mutating anything so a malformed value leaves the startup
// defaults intact. Returns true if a snapshot was applied.
static bool apply_decimator_snapshot(const string& snap) {
    size_t bar = snap.find('|');
    if (bar == string::npos) return false;

    struct Vfo {
        float offset_hz; int bw_index; DemodulatorMode demod;
        bool sq_en; float sq_db; int sq_method;
        dig::Mode digital = dig::Mode::OFF; dig::Options dopts;
        std::string plugin;
        int tuner = 0;
        bool transcribe = false;   // 🗣 Voice to Text
        int bw_hz = 0;             // the bandwidth in Hz (0 = the index's)
    };
    vector<int> heard_pos;   // list positions of the VFOs heard
    vector<Vfo> vfos;
    try {
        {
            stringstream hs(snap.substr(0, bar));
            string tok;
            while (getline(hs, tok, ',')) {
                const int pos = stoi(tok);
                if (pos >= 0) heard_pos.push_back(pos);
            }
        }
        stringstream list(snap.substr(bar + 1));
        string entry;
        while (getline(list, entry, ';')) {
            stringstream es(entry);
            array<string, 7> f;
            for (auto& tok : f)
                if (!getline(es, tok, ',')) return false;
            Vfo v{stof_finite(f[0]),
                  std::clamp(stoi(f[1]), 0, NUM_BANDWIDTH_OPTIONS - 1),
                  DecimatorManager::stringToDemodMode(f[2]),
                  f[3] == "1", stof_finite(f[4]),
                  // method: 3 = Digital; 1 / 2 (the removed eigenvalue methods) -> FFT.
                  // f[6] was the eigenvalue threshold (ignored)
                  stoi(f[5]) == static_cast<int>(SquelchMethod::DIGITAL) ? static_cast<int>(SquelchMethod::DIGITAL) : 0,
                  dig::Mode::OFF, dig::Options{}, ""};
            // optional (newer files): digital decoder mode ("AUTO", "PLUGIN:dmr",
            // or an old protocol name) and its options ("v=1&i=0&dmr.slot=1",
            // or the old "verbose/slot/nac/invert")
            string tok;
            if (getline(es, tok, ',') && !dig::parse_mode_string(tok, &v.digital, &v.plugin)) v.digital = dig::Mode::OFF;
            if (getline(es, tok, ',')) {
                // options stored before the logging mode (2026-11-19) get Log; Log All where the
                // old log types had raw frames (DECODER_LOG_TYPES is replayed before DECIMATORS).
                // Stored before the per-VFO Positions every: the old global DECODER_LOG_POS_S
                // (also replayed before), so nothing changes for an updated receiver
                bool no_log_key = false, no_pos_key = false;
                v.dopts = dig::options_from_string(tok, &no_log_key, &no_pos_key);
                if (no_log_key && declog::legacy_raw()) v.dopts.log = dig::LOG_ALL;
                if (no_pos_key) v.dopts.pos_s = declog::pos_interval();
            }
            // optional (newer files): the VFO's tuner (wideband / independent mode)
            if (getline(es, tok, ',') && !tok.empty()) v.tuner = std::clamp(stoi(tok), 0, MAX_CHANNELS - 1);
            // optional (newer files): Voice to Text on this VFO
            if (getline(es, tok, ',')) v.transcribe = tok == "1";
            // optional (newer files): the bandwidth in Hz (any width)
            if (getline(es, tok, ',') && !tok.empty()) v.bw_hz = clamp_bandwidth_hz(stof_finite(tok));
            vfos.push_back(v);
        }
    } catch (const exception&) {
        return false;
    }
    if (vfos.empty()) return false;

    // the snapshot works by list position: the trunk manager's voice VFOs go
    // first (a replay after a playback, RESET_SETTINGS)
    trunk::release_all_vfos("settings");
    auto info = decimator_manager.getDecimatorInfoList();
    while (info.size() < vfos.size()) {
        if (decimator_manager.addDecimator() < 0) break;
        info = decimator_manager.getDecimatorInfoList();
    }
    while (info.size() > vfos.size()) {
        if (!decimator_manager.removeDecimator(info.back().id)) break;
        info = decimator_manager.getDecimatorInfoList();
    }

    size_t n = min(info.size(), vfos.size());
    for (size_t i = 0; i < n; i++) {
        const Vfo& v = vfos[i];
        int id = info[i].id;
        decimator_manager.setFrequencyOffset(id, v.offset_hz);
        if (v.bw_hz > 0) decimator_manager.setBandwidthHz(id, v.bw_hz);
        else decimator_manager.setBandwidthIndex(id, v.bw_index);
        decimator_manager.setDemodMode(id, v.demod);
        decimator_manager.setSquelchEnabled(id, v.sq_en);
        decimator_manager.setSquelchLevel(id, v.sq_db);
        decimator_manager.setSquelchMethod(id, v.sq_method);
        // a tuner this receiver doesn't have (a snapshot from a bigger array -
        // a KrakenSDR's VFOs on one generic dongle): tuner 0
        if (auto inst = decimator_manager.getDecimator(id))
            inst->tuner_channel = v.tuner < std::clamp(active_num_elements.load(), 1, MAX_CHANNELS) ? v.tuner : 0;
        if (v.digital != dig::Mode::OFF) decimator_manager.setDigitalOptions(id, v.dopts);
        decimator_manager.setDigitalMode(id, v.digital, v.plugin);
        decimator_manager.setTranscribe(id, v.transcribe);
    }

    vector<int> heard;
    for (int pos : heard_pos)
        if (static_cast<size_t>(pos) < n) heard.push_back(info[pos].id);
    decimator_manager.setAudioVfos(heard);
    audio_mixer.retain(heard);
    audio_mixer.reset();

    string ids;
    for (int id : heard) ids += (ids.empty() ? "D" : ", D") + to_string(id);
    cout << "Restored " << n << " decimator(s), audio: " << (ids.empty() ? "none" : ids) << endl;
    return true;
}

vector<string> ControlHandler::get_connect_sync_messages() {
    vector<string> out;
    // Live toggle state first, then stored settings
    out.push_back(make_sync_cmd_json(fm_enabled.load() ? "FM:1" : "FM:0"));
    out.push_back(make_sync_cmd_json(doa_enabled.load() ? "DOA:1" : "DOA:0"));
    out.push_back(make_sync_cmd_json(doa_debug_enabled() ? "DOA_DEBUG:1" : "DOA_DEBUG:0"));   // (never saved)
    // Wideband (downconverter) variant state - tells the browser whether to
    // show the mixing-side controls and which RF range to allow
    out.push_back(build_wb_variant_json());
    // Operating mode + independent mode's per-tuner tuning
    out.push_back(build_operating_mode_json());
    // sweep mode's settings (a page takes it as "the receiver knows sweep mode")
    out.push_back(sweep::state_json());
    // ⏻ / ↻ the power actions this installation offers (and one in progress)
    out.push_back(power::state_message());
    // a Raspberry Pi's WiFi country ("" on any other computer)
    if (std::string wc = wificc::state_message(); !wc.empty()) out.push_back(std::move(wc));
    // ⬇ the checkout, its upstream and the last check for updates
    out.push_back(updater::state_message());
    // the antenna bias tees as heimdall reports them (also in every system_status)
    out.push_back(antbias::state_message());
    out.push_back(edu_offset_message());
    // Educational mode's Calibration lab: heimdall's calibration state as last heard
    out.push_back(educal::state_message());
    // Send IQ to KrakenRF: a recording / upload in progress, or the last result
    out.push_back(submit::state_message());
    // the decoders' secret entries: their labels and Keep only
    out.push_back(decsecret::state_message());
    // Signal ID: its state and the signals identified so far
    out.push_back(sigsvc::state_json());
    // Offline maps: the saved sets and areas ("" before the store started)
    if (std::string om = offmap::state_message(); !om.empty()) out.push_back(std::move(om));
    // the location source Phone: who gives the position, how fresh (mobile_pos.cpp)
    out.push_back(mobilepos::state_message());
    // Road data for directions: the regions ("" before the store started)
    if (std::string rd = roads::state_message(); !rd.empty()) out.push_back(std::move(rd));
    // Directions: {"nav"}, then {"nav_route"} while there is a route (rule G7)
    for (auto& m : nav::sync_messages()) out.push_back(std::move(m));
    std::lock_guard<std::mutex> lock(sync_store_mutex);
    for (const auto& [key, cmd] : sync_replay_store) {
        out.push_back(make_sync_cmd_json(cmd));
    }
    return out;
}

static void broadcast_doa_state(bool enabled) {
    stringstream ss;
    ss << "{\"doa_state\":{\"enabled\":" << (enabled ? "true" : "false") << "}}";
    broadcast(ss.str());
}

// Enable/disable all MUSIC processors and broadcast state
static void setAllDoaEnabled(bool enable) {
    forEachMusicProcessor([&](auto* mp) {
        if (enable) mp->enable(); else mp->disable();
    });
    broadcast_doa_state(enable);
}

std::string ControlHandler::request_plugin_tune(int vfo, double rf_hz) {
    if (!is_finite_value(rf_hz) || rf_hz <= 0) return "not a frequency";
    if (playback::active()) return "debug playback: the receiver frequency is fixed";
    if (wideband_mode_enabled.load(std::memory_order_relaxed)) return "the receiver is in wideband scan mode";
    if (sweep_mode_enabled.load(std::memory_order_relaxed)) return "the receiver is in sweep mode";
    // the VFO sits at (or near) its tuner's centre: the RF itself must be tunable
    const uint64_t hz = static_cast<uint64_t>(llround(rf_hz));
    if (wb_variant_enabled.load(std::memory_order_relaxed)) {
        uint64_t lo, hi;
        wb_variant_rf_union_range(lo, hi);
        if (hz < lo || hz > hi) return "outside the receiver's range";
    } else if (hz < RTL_TUNER_MIN_HZ || hz > RTL_TUNER_MAX_HZ) {
        return "outside the tuner range (24-1766 MHz)";
    }
    if (!loop) return "the receiver isn't ready";
    // on the loop like a browser's command: the VFO looked up there (never
    // on the decoder's thread, which must not hold the instance), its offset
    // taken off, the command saved / sent to heimdall / shown in every page
    loop->defer([vfo, rf_hz] {
        auto inst = decimator_manager.getDecimator(vfo);
        if (!inst) return;
        const double tuner_hz = rf_hz - inst->frequency_offset_hz.load(std::memory_order_relaxed);
        char cmd[64];
        if (independent_mode_enabled.load(std::memory_order_relaxed))
            snprintf(cmd, sizeof cmd, "TUNER_FREQ:%d:%.6f", inst->tuner_channel.load(std::memory_order_relaxed), tuner_hz / 1e6);
        else
            snprintf(cmd, sizeof cmd, "FREQ:%.6f", tuner_hz / 1e6);
        cout << "Decoder of VFO " << vfo << " retunes: " << cmd << endl;
        handle_websocket_message(cmd);
    });
    return "";
}

bool ControlHandler::set_audio_vfos(const vector<int>& ids) {
    for (int id : ids)
        if (!decimator_manager.getDecimator(id)) return false;
    decimator_manager.setAudioVfos(ids);
    const auto heard = decimator_manager.audioVfoIds();
    audio_mixer.retain(heard);   // a VFO muted is silent at once (its channel goes)
    string s;
    for (int id : heard) s += (s.empty() ? "D" : ", D") + to_string(id);
    cout << "Audio from: " << (s.empty() ? "no VFO" : s) << endl;
    broadcast(MessageBuilders::build_decimator_info_message());
    return true;
}

bool ControlHandler::listen_only(int id) {
    return set_audio_vfos({id});
}

bool ControlHandler::follow_wideband_ring(uint64_t rf_hz, bool from_stream) {
    if (!wb_variant_enabled.load(std::memory_order_relaxed) || rf_hz == 0) return false;
    static std::atomic<uint64_t> commanded_rf{0};
    static std::atomic<int64_t> commanded_ms{0};
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!from_stream) {
        commanded_rf = rf_hz;
        commanded_ms = now_ms;
    } else {
        // Packets still at the pre-retune RF would flip the ring straight back
        const uint64_t cmd = commanded_rf.load();
        const uint64_t diff = rf_hz > cmd ? rf_hz - cmd : cmd - rf_hz;
        if (now_ms - commanded_ms.load() < 3000 && diff > 2000) return false;
        // The header RF is a float (64-256 Hz steps here): next to a ring
        // boundary it can't say which side heimdall (exact uint64) chose
        for (const uint64_t b : {static_cast<uint64_t>(WB_RING_CENTER_MIN_HZ), static_cast<uint64_t>(WB_RING_INNER_MIN_HZ)}) {
            if ((rf_hz > b ? rf_hz - b : b - rf_hz) < 2000) return false;
        }
    }
    const int ring = wb_ring_for_rf(rf_hz);
    int old = wb_variant_array.load(std::memory_order_relaxed);
    // CAS: the FREQ handler (uWS loop) and the data receiver can both see the
    // same crossing - only one applies it
    if (ring == old || !wb_variant_array.compare_exchange_strong(old, ring)) return false;
    cout << "Antenna ring auto-selected: " << WB_RING_NAMES[ring]
         << " for " << rf_hz / 1e6 << " MHz" << endl;
    if (wb_topology_active.load(std::memory_order_relaxed)) {
        const float r = WB_RING_RADIUS_MM[ring];
        forEachMusicProcessor([&](auto* mp) { mp->setArrayRadius(r); });
        cout << "Wideband topology: array radius set to " << r
             << " mm (" << WB_RING_NAMES[ring] << " ring)" << endl;
    }
    broadcast(build_wb_variant_json());
    return true;
}

// Guards the wideband-mode / parked-DoA pair (apply_wideband_mode_state and
// the DOA: handler's wideband branch; the scanner's worker thread calls the former)
static std::mutex wideband_state_mutex;

static const char* mode_name(int m) {
    return m == 1 ? "wideband" : m == 2 ? "independent" : m == 3 ? "sweep" : "coherent";
}

// Why a tuning command can't run in sweep mode (the tuners follow the sweep)
static const char* SWEEP_REFUSAL = "not in sweep mode - the tuners follow the sweep (Mode: Coherent / Wideband / Independent to tune)";

// When the client last changed the mode itself (steady ms): heimdall's packets
// keep reporting the old mode for a moment, which must not be "adopted" back
static std::atomic<long long> g_mode_change_ms{0};
static long long steady_ms_now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

string ControlHandler::build_operating_mode_json(const string& error) {
    ostringstream o;
    o << "{\"operating_mode\":{\"mode\":\"" << mode_name(operating_mode_index()) << "\",\"tuners\":[";
    for (int i = 0; i < MAX_CHANNELS; i++) {
        if (i) o << ",";
        o << "{\"f\":" << static_cast<long long>(llround(indep_tuner_freq_hz[i].load()))
          << ",\"g\":" << indep_tuner_gain_db[i].load() << "}";
    }
    // generic RTL-SDRs (no KrakenSDR): the page disables Coherent (and
    // Wideband with one tuner: system_status active_elements)
    o << "],\"generic_rtlsdr\":" << (server_generic_rtlsdr.load() ? "true" : "false");
    if (!error.empty()) o << ",\"error\":\"" << json_escape(error) << "\"";
    o << "}}";
    return o.str();
}

// Why heimdall can't run mode m now ("" = it can): generic RTL-SDRs have no
// coherent array, and one tuner no wideband scan. A debug playback is a
// coherent array of its own (its packets never set the generic flag)
static string generic_mode_refusal(int m) {
    if (!server_generic_rtlsdr.load() || playback::active()) return "";
    if (m == 0) return "coherent mode needs a KrakenSDR - generic RTL-SDRs run as independent receivers";
    if (m == 1 && min(active_num_elements.load(), num_channels.load()) < 2)
        return "the wideband scan needs two or more tuners";
    return "";
}

void ControlHandler::on_generic_rtlsdr_changed() {
    broadcast(build_operating_mode_json());
}

void ControlHandler::clamp_vfo_tuners() {
    const int n = std::clamp(active_num_elements.load(), 1, MAX_CHANNELS);
    bool moved = false;
    for (const auto& inst : decimator_manager.getAllDecimators()) {
        if (!inst || inst->being_deleted.load()) continue;
        const int t = inst->tuner_channel.load();
        if (t < n) continue;
        inst->tuner_channel = 0;
        moved = true;
        cout << "VFO " << inst->id << ": tuner " << t << " is gone (" << n << " tuner" << (n == 1 ? "" : "s")
             << ") - on tuner 0 now" << endl;
    }
    if (moved) broadcast(MessageBuilders::build_decimator_info_message());
    // the sweep's tuners: indices that are gone drop out (none left = all)
    sweep::on_elements();
    if (sweep_mode_enabled.load() && sweep::take_plan_changed()) send_sweep_plan_now();
    broadcast(sweep::state_json());
}

bool ControlHandler::apply_operating_mode_state(int mode) {
    bool changed;
    {
        std::lock_guard<std::mutex> lock(wideband_state_mutex);
        g_mode_change_ms.store(steady_ms_now(), std::memory_order_relaxed);
        const int cur = operating_mode_index();
        changed = cur != mode;
        // The coherent CH selection: in wideband / independent mode the first
        // VFO heard moves active_channel to its tuner; coming back puts the
        // user's channel back
        static int channel_before = -1;
        if (changed) {
            if (cur == 0) channel_before = active_channel.load();
            if (mode == 0 && channel_before >= 0) {
                if (active_channel.exchange(channel_before) != channel_before) {
                    audio_mixer.reset();
                    cout << "Channel " << channel_before << " restored (coherent mode)" << endl;
                }
                channel_before = -1;
            }
            if (cur == 0) {
                // Saved only on the transition: a repeated WIDEBAND_MODE:1 used to
                // overwrite the saved state with the already-parked "off", so DoA
                // never came back when wideband mode ended
                doa_enabled_before_wideband = doa_enabled.load(std::memory_order_relaxed);
                if (doa_enabled.load(std::memory_order_relaxed)) {
                    doa_enabled = false;
                    setAllDoaEnabled(false);
                    cout << "DoA processing disabled for " << mode_name(mode) << " mode (restored in coherent mode)" << endl;
                }
            }
            // Signal ID: the mode its set_sweep_look may go in (a mode heimdall took on its own: no cancel,
            // heimdall dropped the request; OPERATING_MODE cancelled it before its mode command)
            sigsvc::before_mode_command(mode, false);
            wideband_mode_enabled = (mode == 1);
            independent_mode_enabled = (mode == 2);
            sweep_mode_enabled = (mode == 3);
            // the sweep engine takes the packets only in sweep mode (sweep.hpp);
            // back from it every averaged spectrum restarts (they hold the
            // bands from before the sweep)
            if (cur == 3 || mode == 3) sweep::on_mode(mode == 3);
            if (cur == 3) fft_reset_generation.fetch_add(1, std::memory_order_release);
            if (mode == 0 && doa_enabled_before_wideband.exchange(false)) {
                if (!doa_enabled.load(std::memory_order_relaxed)) {
                    doa_enabled = true;
                    setAllDoaEnabled(true);
                    cout << "DoA processing re-enabled (restored previous state)" << endl;
                }
            }
            cout << "Operating mode: " << mode_name(cur) << " -> " << mode_name(mode) << endl;
        }
    }
    if (changed) broadcast(build_operating_mode_json());
    if (changed) broadcast(sweep::state_json());   // "active"
    return changed;
}

bool ControlHandler::apply_wideband_mode_state(bool enable) {
    if (enable) return apply_operating_mode_state(1);
    if (!wideband_mode_enabled.load()) {   // "wideband off" doesn't end independent mode
        g_mode_change_ms.store(steady_ms_now(), std::memory_order_relaxed);
        return false;
    }
    return apply_operating_mode_state(0);
}

// --- Independent mode: per-tuner tuning (TUNER_FREQ / TUNER_GAIN / TUNERS) ---
// Persisted as ONE composite TUNERS:f/g,f/g,... (Hz / dB, 0 / -999 = none)
static string tuners_string() {
    ostringstream o;
    for (int i = 0; i < MAX_CHANNELS; i++) {
        if (i) o << ",";
        double f = indep_tuner_freq_hz[i].load();
        float g = indep_tuner_gain_db[i].load();
        trunk::tuner_home(i, &f, &g);   // (a voice tuner of the trunk manager: where the user had it)
        o << static_cast<long long>(llround(f)) << "/" << g;
    }
    return o.str();
}

// One tuner to heimdall (only in independent mode; 0 / -999 = leave as is)
static void send_independent_tuner(int ch) {
    const double f = indep_tuner_freq_hz[ch].load();
    const float g = indep_tuner_gain_db[ch].load();
    if (f <= 0 && g == -999.0f) return;
    ostringstream o;
    o << "{\"set_independent_tuner\":{\"channel\":" << ch;
    if (f > 0) o << ",\"frequency\":" << static_cast<long long>(llround(f));
    if (g != -999.0f) o << ",\"gain\":" << g;
    o << "}}";
    ControlHandler::send_control_command(o.str());
}

// 📻 A saved-frequency scan ended: what it left tuned is the user's now (its
// retunes, gains and VFO changes weren't saved while it ran - sfscan::dispatching)
static void persist_after_sf_scan() {
    if (g_replaying_settings.load()) return;
    char c[48];
    if (independent_mode_enabled.load()) {
        SettingsStore::record("TUNERS:" + tuners_string());
    } else {
        // (wideband scan mode: no FREQ, as before - WIDEBAND_FREQ isn't a
        // saved setting; the gain is)
        if (!wideband_mode_enabled.load()) {
            if (const uint64_t hz = requested_freq_hz.load()) {
                snprintf(c, sizeof c, "FREQ:%.6f", hz / 1e6);
                SettingsStore::record(c);
            }
        }
        const float g = ChannelManager::get_gain(active_channel.load());
        snprintf(c, sizeof c, "GAIN:%.1f", g < 0 ? -1.0f : g);
        SettingsStore::record(c);
    }
    record_decimator_snapshot();
}

// Sweep mode asked of heimdall (steady ms; 0 = not waiting), when its header
// last showed the sweep flag, and the reason an older heimdall gave
static std::atomic<long long> g_sweep_asked_ms{0};
static std::atomic<bool> g_sweep_refused{false};
static std::mutex g_sweep_reason_mu;
static string g_sweep_reason;
// heimdall shows the flag within ~1 s of the switch; an older one never does
static constexpr long long SWEEP_FALLBACK_MS = 4000;

void ControlHandler::note_server_mode(int mode) {
    static std::atomic<bool> pending{false};
    if (mode == operating_mode_index()) return;
    // the client in sweep mode that heimdall hasn't shown yet: note_sweep_header decides
    if (sweep_mode_enabled.load(std::memory_order_relaxed) && g_sweep_asked_ms.load(std::memory_order_relaxed) != 0) return;
    // The client in coherent mode against generic RTL-SDRs (the startup
    // default, a coherent request heimdall refused): it can't be - follow at
    // once, and don't save it (a KrakenSDR's saved mode stays the user's)
    auto forced = [] {
        return operating_mode_index() == 0 && !generic_mode_refusal(0).empty();
    };
    // A change the client made itself is still on its way through heimdall
    if (!forced() && steady_ms_now() - g_mode_change_ms.load(std::memory_order_relaxed) < 3000) return;
    if (!loop || pending.exchange(true)) return;
    loop->defer([mode, forced] {
        pending = false;
        const bool force = forced();
        if (mode == operating_mode_index() ||
            (!force && steady_ms_now() - g_mode_change_ms.load(std::memory_order_relaxed) < 3000)) return;
        cout << "heimdall is in " << mode_name(mode) << " mode - following it"
             << (force ? " (generic RTL-SDRs: no coherent mode)" : "") << endl;
        if (mode == 2) {
            // what the tuners actually run (the header's float frequency)
            for (int i = 0; i < min(num_channels.load(), MAX_CHANNELS); i++)
                indep_tuner_freq_hz[i] = static_cast<double>(tuner_frequencies[i].load());
        }
        if (mode != 1 && scanner_manager.isRunning()) scanner_manager.stop();
        if (mode != 0 && continuous_scanner.isRunning()) continuous_scanner.stop();
        if (sfscan::running()) sfscan::stop(string("heimdall switched to ") + mode_name(mode) + " mode");
        // heimdall sweeps: with the client's plan (the same, normally - both
        // persist it); before the startup replay the replay sends it (the
        // settings here are still the defaults)
        if (mode == 3) {
            // a recording (IQ: a fixed band; audio: nothing is demodulated) ends here
            if (rec::writing()) handle_websocket_message("RECORDER_STOP");
            sweep::set_running(true);
            if (g_settings_replayed.load()) send_sweep_plan_now();
        }
        apply_operating_mode_state(mode);
        if (!force) SettingsStore::record(string("OPERATING_MODE:") + mode_name(mode));
    });
}

void ControlHandler::note_sweep_header(int hmode) {
    const long long now = steady_ms_now();
    if (hmode == 3) {
        g_sweep_asked_ms.store(0, std::memory_order_relaxed);   // heimdall sweeps
        return;
    }
    const long long asked = g_sweep_asked_ms.load(std::memory_order_relaxed);
    if (asked == 0 || !sweep_mode_enabled.load(std::memory_order_relaxed)) return;
    if (!g_sweep_refused.load(std::memory_order_relaxed) && now - asked < SWEEP_FALLBACK_MS) return;
    if (!loop || g_sweep_asked_ms.exchange(0) == 0) return;   // once
    loop->defer([hmode] {
        if (!sweep_mode_enabled.load()) return;
        string why;
        {
            std::lock_guard<std::mutex> lk(g_sweep_reason_mu);
            why = g_sweep_reason;
        }
        why = why.empty() ? "heimdall did not switch to sweep mode (an older heimdall? update it)"
                          : "heimdall refused sweep mode: " + why;
        const int back = hmode == 3 ? 0 : hmode;
        cerr << "Sweep mode: " << why << " - back to " << mode_name(back) << " mode" << endl;
        apply_operating_mode_state(back);
        SettingsStore::record(string("OPERATING_MODE:") + mode_name(back));
        broadcast(build_operating_mode_json(why));
    });
}

void ControlHandler::ingest_sweep_reply(const char* data, size_t n) {
    // heimdall answers every command with ONE line, "status" first; the 2 Hz
    // status broadcast has no "status". Whole lines only (a reply can be split
    // over two reads), and only the replies that answer a sweep request:
    // set_operating_mode's ({"status":"success","operating_mode":..} or one of
    // its errors) and an older heimdall's "Unknown command" for set_sweep (a
    // hint for the reason only - other unknown commands exist). Unrelated
    // errors that merely contain "mode" / "sweep" are not a refusal
    static std::mutex mu;
    static string buf;
    std::lock_guard<std::mutex> lk(mu);
    const long long asked = g_sweep_asked_ms.load(std::memory_order_relaxed);
    if (asked == 0 || steady_ms_now() - asked > SWEEP_FALLBACK_MS) {
        buf.clear();
        return;
    }
    buf.append(data, n);
    if (buf.size() > (64u << 10)) buf.erase(0, buf.size() - (64u << 10));
    size_t nl;
    while ((nl = buf.find('\n')) != string::npos) {
        const string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        if (line.find("\"status\":\"error\"") == string::npos) continue;
        const size_t m = line.find("\"message\":\"");
        if (m == string::npos) continue;
        const size_t a = m + 11, b = line.find('"', a);
        const string msg = b == string::npos ? string() : line.substr(a, std::min<size_t>(b - a, 160));
        const bool refusal = msg == "mode must be coherent, wideband or independent" ||   // an older heimdall
                             msg == "sweep mode refused (not available on this hardware)" ||
                             msg == "stop the scanner first";
        if (msg == "Unknown command") {
            std::lock_guard<std::mutex> lk2(g_sweep_reason_mu);
            if (g_sweep_reason.empty()) g_sweep_reason = "it doesn't know set_sweep (an older heimdall - update it)";
            continue;
        }
        if (!refusal) continue;
        {
            std::lock_guard<std::mutex> lk2(g_sweep_reason_mu);
            g_sweep_reason = msg == "mode must be coherent, wideband or independent"
                                 ? "it doesn't know sweep mode (an older heimdall - update it)" : msg;
        }
        g_sweep_refused.store(true, std::memory_order_relaxed);
    }
}

// After a settings replay (startup, Reset settings): still in sweep mode - the
// replayed mode was sweep, or another mode was refused (generic RTL-SDRs:
// coherent), or heimdall's sweep was adopted before the replay - heimdall gets
// the replayed plan: the SWEEP_* setters send nothing during a replay, and
// heimdall may hold another plan (its own persisted one). Sent even when the
// replayed OPERATING_MODE:sweep sent it already (heimdall restarts only on a
// changed plan)
static void sweep_plan_after_replay() {
    if (!sweep_mode_enabled.load()) return;
    sweep::take_plan_changed();
    ControlHandler::send_sweep_plan_now();
}

// the plan, then the gain table (heimdall doesn't keep it: it goes wherever the
// plan goes)
void ControlHandler::send_sweep_plan_now() {
    send_control_command(sweep::plan_command());
    send_sweep_gains_now();
}

// (counted as asked BEFORE what heimdall sent so far is read: an answer to an earlier
// table drained here then leaves this one open and is not taken over it)
void ControlHandler::send_sweep_gains_now() {
    sweep::note_gains_asked();
    DataReceiver::drain_control_socket();
    sweep::note_gains_sent();
    send_control_command(sweep::gains_command());
}

void ControlHandler::send_sweep_plan() {
    if (sweep_mode_enabled.load()) send_sweep_plan_now();
}

// Handle legacy FREQ_OFFSET[_n] for a decimator by POSITION. Decimator IDs
// are smallest-available, not positional, so after a remove/re-add the n-th
// decimator's ID need not equal n - resolve the position to an actual ID.
static void handle_freq_offset(int decimator_idx, float offset_khz) {
    float offset_hz = offset_khz * 1000.0f;

    auto all_decimators = decimator_manager.getAllDecimators();
    if (decimator_idx < 0 || decimator_idx >= static_cast<int>(all_decimators.size())) {
        cout << "FREQ_OFFSET: no decimator at position " << decimator_idx << endl;
        return;
    }
    int id = all_decimators[decimator_idx]->id;
    decimator_manager.setFrequencyOffset(id, offset_hz);
    record_decimator_snapshot();

    float rf_frequency = ChannelManager::get_frequency(active_channel.load(std::memory_order_relaxed));
    float effective_frequency = rf_frequency + offset_hz;

    cout << "Decimator " << id << " frequency offset changed to " << offset_khz << " kHz" << endl;
    cout << "Effective frequency: " << (effective_frequency/1e6) << " MHz" << endl;
}

// --- DoA logger helpers ---

// Broadcast the current recording state to all browsers immediately (the same
// "recording":{...} object also rides the 500ms system_status broadcast).
static void broadcast_recording_status() {
    std::string json = "{";
    doa_logger.appendStatusJson(json);
    json += "}";
    broadcast(json);
}

// List of recordings in the fixed doa_recordings/ folder, for the UI list +
// download/delete. No arbitrary device paths are exposed.
static std::string build_log_list_json() {
    // For the file currently being recorded, report the live logical size (same
    // as the status panel) instead of the lagging on-disk main-file size.
    bool running = doa_logger.isBusy();
    std::string active = running ? doa_logger.activeFilename() : std::string();
    uint64_t active_bytes = running ? doa_logger.fileBytes() : 0;

    std::ostringstream js;
    js << "{\"log_list\":{\"dir\":\"" << json_escape(doa_recordings_dir()) << "\",\"files\":[";
    auto files = doa_list_recordings();
    for (size_t i = 0; i < files.size(); i++) {
        if (i) js << ",";
        // fs_same_name: on Windows the folder may spell the active file
        // differently ("Rec.csv" opened as an existing "rec.csv")
        uint64_t size = (running && fs_same_name(files[i].name, active)) ? active_bytes : files[i].size;
        js << "{\"name\":\"" << json_escape(files[i].name)
           << "\",\"size\":" << size
           << ",\"mtime\":" << files[i].mtime_ms << "}";
    }
    js << "]}}";
    return js.str();
}

void ControlHandler::handle_message_impl(string_view message) {
    if (message.starts_with("FREQ:")) {
        double freq_mhz = parse_double(message, 5);
        // Reject before the integer conversion: a negative value wrapped to
        // ~1.8e19 Hz, which was set into MUSIC and persisted (heimdall refused
        // it, but the saved value came back on every start).
        if (!(freq_mhz > 0.0) || freq_mhz > 100000.0) throw CommandRejected("frequency out of range");
        uint64_t freq_hz = static_cast<uint64_t>(llround(freq_mhz * 1e6));

        // Wideband variant: keep the request inside the union RF span (the
        // mixer side auto-switches, so any side's reach is tunable).
        if (wb_variant_enabled.load(std::memory_order_relaxed)) {
            uint64_t min_hz, max_hz;
            wb_variant_rf_union_range(min_hz, max_hz);
            uint64_t clamped = std::clamp(freq_hz, min_hz, max_hz);
            if (clamped != freq_hz) {
                cout << "FREQ " << freq_hz / 1e6 << " MHz outside wideband range, clamped to "
                     << clamped / 1e6 << " MHz" << endl;
                freq_hz = clamped;
                set_applied("FREQ:", freq_hz / 1e6, 6);
            }
        } else if (freq_hz < RTL_TUNER_MIN_HZ || freq_hz > RTL_TUNER_MAX_HZ) {
            // Standard hardware: heimdall only tunes the R820T range
            throw CommandRejected("outside the tuner range (24-1766 MHz)");
        }
        if (sweep_mode_enabled.load(std::memory_order_relaxed)) {
            if (!g_replaying_settings.load()) throw CommandRejected(SWEEP_REFUSAL);
            // the replay (a start with heimdall sweeping, Reset settings): the
            // frequency is the user's - kept for coherent / wideband scan mode,
            // sent to heimdall when the mode leaves sweep (OPERATING_MODE:)
            requested_freq_hz.store(freq_hz, std::memory_order_relaxed);
            forEachMusicProcessor([&](auto* mp) { mp->setFrequency(static_cast<float>(freq_hz)); });
            return;
        }

        // If wideband mode is active, disable it first to turn off bias-tee/noise source
        // A manual retune ends a discrete scan: heimdall would keep hopping
        // over it (and the client scanner is only fed in wideband mode)
        if (scanner_manager.isRunning() && !g_replaying_settings.load() && !trunk::dispatching()) {
            cout << "Manual retune: stopping the discrete scanner" << endl;
            scanner_manager.stop();
        }
        if (sfscan::running() && !sfscan::dispatching() && !trunk::dispatching() && !g_replaying_settings.load())
            sfscan::stop("the receiver was retuned by hand");
        if (wideband_mode_enabled.load(std::memory_order_relaxed)) {
            cout << "Disabling wideband mode before manual frequency retune (prevents bias-tee staying active)" << endl;

            ControlHandler::apply_wideband_mode_state(false);  // restores DoA if it was on

            send_control_command("{\"set_wideband_mode\":{\"enable\":false}}");
            broadcast("{\"wideband_mode\":{\"enabled\":false}}");
        }
        // Independent mode: a common frequency puts EVERY tuner there (heimdall's
        // set_frequency does the same); the mode stays
        if (independent_mode_enabled.load(std::memory_order_relaxed)) {
            for (int i = 0; i < MAX_CHANNELS; i++) indep_tuner_freq_hz[i] = static_cast<double>(freq_hz);
            if (!g_replaying_settings.load() && !sfscan::dispatching()) SettingsStore::record("TUNERS:" + tuners_string());
            broadcast(build_operating_mode_json());
        }

        const uint64_t prev_freq_hz = requested_freq_hz.load(std::memory_order_relaxed);  // 0 before the first retune
        requested_freq_hz.store(freq_hz, std::memory_order_relaxed);
        ChannelManager::set_frequency(static_cast<float>(freq_hz), active_channel.load(std::memory_order_relaxed));

        forEachMusicProcessor([&](auto* mp) { mp->setFrequency(static_cast<float>(freq_hz)); });

        stringstream json;
        json << "{\"set_frequency\":{\"frequency\":" << freq_hz << ",\"channel\":" << active_channel.load(std::memory_order_relaxed) << "}}";
        send_control_command(json.str());

        // Wideband variant: mixer side and antenna ring follow the frequency.
        // heimdall switches both itself on the retune (wideband_retune_rf);
        // mirror the same rules here for the UI state and persistence, and
        // drive the Wideband topology's auto radius on ring changes.
        if (wb_variant_enabled.load(std::memory_order_relaxed)) {
            bool changed = false;

            int side = wb_variant_mixer_side.load(std::memory_order_relaxed);
            if (const int want = wb_side_for_retune(side, prev_freq_hz, freq_hz); want != side) {
                side = want;
                wb_variant_mixer_side = side;
                string side_cmd = string("MIXER_SIDE:") + wb_mixer_side_name(side);
                if (!trunk::dispatching()) SettingsStore::record(side_cmd);   // (an excursion's: not the user's)
                broadcast(make_sync_cmd_json(side_cmd));
                cout << "Mixer side auto-selected: " << wb_mixer_side_name(side)
                     << " for " << freq_hz / 1e6 << " MHz" << endl;
                changed = true;
            }

            // (broadcasts the variant state itself when the ring moved)
            if (!ControlHandler::follow_wideband_ring(freq_hz) && changed)
                broadcast(build_wb_variant_json());

            // Re-assert the side on every retune: heimdall no-ops when it
            // already matches, and converges back if the two ends drifted
            // (a dropped command, a heimdall restart, a retune made through
            // heimdall's own web UI).
            stringstream side_json;
            side_json << "{\"set_mixer_side\":{\"side\":\"" << wb_mixer_side_name(side) << "\"}}";
            send_control_command(side_json.str());
        }
    }
    else if (message.starts_with("MIXER_SIDE:")) {
        // Wideband variant: choose where the LO sits.
        // high => LO = IF + RF (spectrum inversion corrected by heimdall),
        // low => LO = IF - RF (upright; RF capped at IF - LO_MIN),
        // below => LO = RF - IF (upright; the only side past 4.1 GHz).
        string_view side_sv = message.substr(11);
        int side;
        if (side_sv == "high") side = WB_SIDE_HIGH;
        else if (side_sv == "low") side = WB_SIDE_LOW;
        else if (side_sv == "below") side = WB_SIDE_BELOW;
        else {
            throw CommandRejected("use high|low|below");
        }

        // Outside wideband mode, or replaying the saved settings: keep the
        // preference but touch no hardware. The replay runs MIXER_SIDE before
        // FREQ, while the RF is still the 100 MHz default - validating here
        // rejected e.g. a saved "below" (1353+ MHz) on every start. The FREQ
        // replay that follows keeps the side if it reaches the saved RF and
        // otherwise auto-selects, and sends it to heimdall either way.
        if (!wb_variant_enabled.load(std::memory_order_relaxed) || g_replaying_settings.load()) {
            wb_variant_mixer_side = side;
            return;
        }

        // Manual override: only sides that can reach the CURRENT RF are
        // selectable (the UI greys the rest out); reject others instead of
        // moving the frequency. The side otherwise follows the frequency
        // automatically (see the FREQ handler).
        int ch = active_channel.load(std::memory_order_relaxed);
        uint64_t rf = static_cast<uint64_t>(llround(ChannelManager::get_frequency(ch)));
        if (!wb_side_valid(side, rf)) {
            // Snap any stale browser UI back to the real state
            broadcast(build_wb_variant_json());
            throw CommandRejected(string(wb_mixer_side_name(side)) + " side cannot reach current RF " +
                                  to_string(rf / 1000000) + " MHz");
        }

        wb_variant_mixer_side = side;

        stringstream json;
        json << "{\"set_mixer_side\":{\"side\":\"" << wb_mixer_side_name(side) << "\"}}";
        send_control_command(json.str());

        // Push the full variant state (side + new RF limits) to all browsers
        broadcast(build_wb_variant_json());

        cout << "Mixer side set to " << wb_mixer_side_name(side)
             << (side == WB_SIDE_HIGH ? " (LO = IF + RF)"
               : side == WB_SIDE_LOW  ? " (LO = IF - RF)" : " (LO = RF - IF)") << endl;
    }
    else if (message.starts_with("LO_CURRENT:")) {
        // Wideband variant: LO synthesizer output drive current (0-7). Shared
        // by all mixers (one LO), so no recalibration is needed on change.
        int current = static_cast<int>(parse_float(message, 11));
        if (current < 0 || current > 7) {
            throw CommandRejected("use 0-7");
        }

        if (!wb_variant_enabled.load(std::memory_order_relaxed)) {
            // Remembered/replayed setting outside wideband mode - keep the
            // preference but touch no hardware.
            wb_variant_lo_current = current;
            return;
        }

        wb_variant_lo_current = current;

        stringstream json;
        json << "{\"set_lo_current\":{\"current\":" << current << "}}";
        send_control_command(json.str());

        broadcast(build_wb_variant_json());
        cout << "LO drive current set to " << current << " (0-7)" << endl;
    }
    else if (message.starts_with("WIDEBAND_FREQ:")) {
        // Change frequency while staying in wideband mode (no cooldown needed)
        float freq_mhz = parse_float(message, 14);
        // Wideband (tuner-spread) scan exists only on standard hardware, so
        // the R820T range applies; checked before the integer conversion
        if (!(freq_mhz * 1e6 >= RTL_TUNER_MIN_HZ && freq_mhz * 1e6 <= RTL_TUNER_MAX_HZ)) {
            throw CommandRejected("outside the tuner range (24-1766 MHz)");
        }
        const uint64_t freq_hz = static_cast<uint64_t>(llround(freq_mhz * 1e6));
        if (sweep_mode_enabled.load(std::memory_order_relaxed)) throw CommandRejected(SWEEP_REFUSAL);
        // a retune by hand ends a saved-frequency scan (its own come through dispatching)
        if (sfscan::running() && !sfscan::dispatching() && !g_replaying_settings.load())
            sfscan::stop("the receiver was retuned by hand");

        ChannelManager::set_frequency(freq_hz, active_channel.load(std::memory_order_relaxed));

        // Send frequency change to server - server will handle wideband tuner spread
        stringstream json;
        json << "{\"set_frequency\":{\"frequency\":" << freq_hz << "}}";
        send_control_command(json.str());

        cout << "Wideband frequency changed to " << freq_mhz << " MHz" << endl;
    }
    else if (message.starts_with("FREQ_OFFSET:")) {
        float offset_khz = parse_float(message, 12);
        handle_freq_offset(0, offset_khz);

        stringstream json;
        json << "{\"set_freq_offset\":{\"offset_hz\":" << (offset_khz * 1000.0f) << "}}";
        send_control_command(json.str());
    }
    else if (message.starts_with("FREQ_OFFSET_1:")) {
        handle_freq_offset(0, parse_float(message, 14));
    }
    else if (message.starts_with("FREQ_OFFSET_2:")) {
        handle_freq_offset(1, parse_float(message, 14));
    }
    else if (message.starts_with("GAIN:")) {
        float gain_db = parse_float(message, 5);
        // heimdall refuses > 50 dB (the R820T tops out at 49.6), but the
        // request used to be saved and replayed on every start regardless.
        // Negative = tuner AGC (heimdall's convention), saved as -1.
        if (gain_db > 50.0f) throw CommandRejected("gain must be 0-50 dB (or negative for auto)");
        gain_db = (gain_db < 0.0f) ? -1.0f : std::round(gain_db * 10.0f) / 10.0f;
        set_applied("GAIN:", gain_db, 1);
        int ch = active_channel.load(std::memory_order_relaxed);
        ChannelManager::set_gain(gain_db, ch);

        stringstream json;
        json << "{\"set_gain\":{\"gain\":" << gain_db << ",\"channel\":" << ch << "}}";
        send_control_command(json.str());
        // sweep mode: no type 7 header tells the other pages - the sweep message does
        if (sweep::note_gain(gain_db, false) && sweep_mode_enabled.load()) broadcast(sweep::state_json());
    }
    else if (message.starts_with("CHANNEL:")) {
        int new_channel = parse_int(message, 8);
        // Out of range used to be ignored but still saved and echoed. Checked
        // against the compile-time ceiling, not the live count: the startup
        // replay runs before heimdall's element count is known.
        if (new_channel < 0 || new_channel >= MAX_CHANNELS) {
            throw CommandRejected("no such channel");
        }
        {
            active_channel = new_channel;
            cout << "Active channel changed to: " << new_channel << " (Display & FM)" << endl;

            // Clear audio buffer immediately for instant channel switching
            audio_mixer.reset();

            lock_guard<mutex> lock(fft_mutex);
            if (new_channel < static_cast<int>(fft_magnitudes.size()) && new_channel < static_cast<int>(fft_averaged.size())) {
                fft_averaged[new_channel] = fft_magnitudes[new_channel];
            }
        }
    }
    else if (message.starts_with("AVG:")) {
        // Weight of the newest FFT frame; the UI sends 1 - slider/100. Outside
        // [0, 1] the running average diverges.
        float alpha = std::clamp(parse_float(message, 4), 0.0f, 1.0f);
        averaging_alpha = alpha;
        set_applied("AVG:", alpha, 3);

        // In wideband / independent mode, reset ALL channel FFTs (the wideband
        // scan's stitched spectrum is built from them). Otherwise, only reset
        // the active channel
        bool is_wideband = multi_tuner_mode();

        lock_guard<mutex> lock(fft_mutex);
        int channels = num_channels.load(std::memory_order_relaxed);
        int active_ch = active_channel.load(std::memory_order_relaxed);

        if (is_wideband) {
            // Reset all channel FFTs
            for (int ch = 0; ch < min(channels, MAX_CHANNELS); ch++) {
                if (ch < static_cast<int>(fft_magnitudes.size()) && ch < static_cast<int>(fft_averaged.size())) {
                    fft_averaged[ch] = fft_magnitudes[ch];
                }
            }

            cout << "FFT averaging reset: All " << channels << " channels (wideband / independent mode)" << endl;
        } else {
            // Normal mode: only reset active channel
            if (active_ch < min(channels, MAX_CHANNELS)) {
                fft_averaged[active_ch] = fft_magnitudes[active_ch];
            }
            cout << "FFT averaging reset: Channel " << active_ch << " (normal mode)" << endl;
        }
    }
    else if (message.starts_with("FM:")) {
        bool enable = parse_bool(message.substr(3));

        if (enable != fm_enabled.load(std::memory_order_relaxed)) {
            fm_enabled = enable;

            if (enable) {
                cout << "Enabling the audio on channel " << active_channel.load(std::memory_order_relaxed) << endl;
                audio_mixer.enable_processing();
            } else {
                cout << "Disabling the audio" << endl;
                audio_mixer.disable_processing();
            }
        }
    }
    else if (message.starts_with("DEMOD_MODE:")) {
        string mode_str = string(message.substr(11));
        DemodulatorMode new_mode;
        int suggested_bandwidth_index = -1;  // -1 means don't change

        // Looked up by decimation factor (2.4 MS/s / factor), not by table
        // position: the hard-coded NBFM index 20 was 16 kHz, not the 12 kHz
        // intended.
        if (mode_str == "NBFM" || mode_str == "nbfm") {
            new_mode = DemodulatorMode::NBFM;
            suggested_bandwidth_index = find_bandwidth_index(200);  // 12 kHz
        } else if (mode_str == "AM" || mode_str == "am") {
            new_mode = DemodulatorMode::AM;
            suggested_bandwidth_index = find_bandwidth_index(40);   // 60 kHz
        } else if (mode_str == "USB" || mode_str == "usb" || mode_str == "LSB" || mode_str == "lsb") {
            new_mode = DecimatorManager::stringToDemodMode(mode_str);
            suggested_bandwidth_index = find_bandwidth_index(400);  // 6 kHz
        } else if (mode_str == "CW" || mode_str == "cw") {
            new_mode = DemodulatorMode::CW;
            suggested_bandwidth_index = find_bandwidth_index(1200); // 2 kHz (none in the legacy list: kept)
        } else {
            new_mode = DemodulatorMode::WBFM;  // Default to WBFM
            suggested_bandwidth_index = find_bandwidth_index(10);   // 240 kHz
        }

        // Legacy (pages send the per-VFO SET_DECIMATOR_DEMOD): the first VFO
        // heard gets the mode and its usual bandwidth
        const int fm_dec_id = decimator_manager.primaryAudioVfo();
        if (fm_dec_id >= 0 && decimator_manager.setDemodMode(fm_dec_id, new_mode)) {
            stringstream dj;
            dj << "{\"decimator_demod\":{\"id\":" << fm_dec_id
               << ",\"mode\":\"" << DecimatorManager::demodModeToString(new_mode) << "\"}}";
            broadcast(dj.str());
        }

        // Auto-adjust bandwidth for FM decimator to match demod mode
        if (suggested_bandwidth_index >= 0) {
            if (fm_dec_id >= 0) {
                decimator_manager.setBandwidthIndex(fm_dec_id, suggested_bandwidth_index);
                cout << "Auto-adjusted FM decimator bandwidth to "
                     << get_bandwidth_option(suggested_bandwidth_index).display_name
                     << " for " << mode_str << " mode" << endl;
                auto fm_dec_inst = decimator_manager.getDecimator(fm_dec_id);

                // Invalidate the FM decimator's beamformed FFT to force refresh
                // with the new bandwidth.
                if (fm_dec_inst) {
                    fm_dec_inst->beamformed_fft.valid.store(false, std::memory_order_release);
                }

                record_decimator_snapshot();  // bandwidth auto-adjust changed VFO state
            }
        }

        // Broadcast the mode change to all WebSocket clients
        const char* mode_name;
        switch (new_mode) {
            case DemodulatorMode::WBFM: mode_name = "WBFM"; break;
            case DemodulatorMode::NBFM: mode_name = "NBFM"; break;
            case DemodulatorMode::AM:   mode_name = "AM"; break;
            case DemodulatorMode::USB:  mode_name = "USB"; break;
            case DemodulatorMode::LSB:  mode_name = "LSB"; break;
            case DemodulatorMode::CW:   mode_name = "CW"; break;
            default: mode_name = "WBFM"; break;
        }

        // Include the new bandwidth in the response so UI can update
        stringstream json;
        json << "{\"demod_mode\":{\"mode\":\"" << mode_name << "\"";
        if (suggested_bandwidth_index >= 0) {
            json << ",\"bandwidth_index\":" << suggested_bandwidth_index
                 << ",\"bandwidth_hz\":" << bandwidth_option_hz(suggested_bandwidth_index);
        }
        json << "}}";
        broadcast(json.str());

        cout << "Demodulator mode set to " << mode_name << endl;
    }
    else if (message.starts_with("BANDWIDTH:")) {
        int bandwidth_index = parse_int(message, 10);

        // Set bandwidth on all decimators
        auto all_decimators = decimator_manager.getAllDecimators();
        for (const auto& decimator : all_decimators) {
            if (decimator && !decimator->being_deleted.load(std::memory_order_relaxed)) {
                decimator_manager.setBandwidthIndex(decimator->id, bandwidth_index);
            }
        }

        // (each VFO heard follows its own rate block by block: audio_mixer)
        if (!all_decimators.empty() && all_decimators.front() && all_decimators.front()->decimator)
            cout << "Processing bandwidth changed to: " << all_decimators.front()->decimator->getBandwidthHz() << " Hz" << endl;

        cout << "Bandwidth updated for all decimators" << endl;
        record_decimator_snapshot();
    }
    else if (message.starts_with("DOA:")) {
        bool enable = parse_bool(message.substr(4));

        // Wideband scan mode has DoA parked (MUSIC can't run on spread
        // tuners): the choice applies when the mode ends. An explicit DOA:0
        // here used to be a no-op, and leaving wideband switched DoA back on.
        {
            std::lock_guard<std::mutex> lock(wideband_state_mutex);
            if (multi_tuner_mode()) {
                doa_enabled_before_wideband = enable;
                cout << "DoA " << (enable ? "on" : "off") << " once back in coherent mode" << endl;
                return;
            }
        }

        if (enable != doa_enabled.load(std::memory_order_relaxed)) {
            doa_enabled = enable;
            setAllDoaEnabled(enable);
            cout << (enable ? "Enabling" : "Disabling") << " MUSIC DoA processors for all decimators" << endl;
        }
    }
    else if (message.starts_with("DOA_DEBUG:")) {
        // Debug (doa_logger.hpp doa_display_held): DoA through the noise
        // source, for the pages and DOA_value.html. Not in the settings
        // schema (off at every start), echoed to every page; a page
        // connecting gets it with the live toggles (get_connect_sync_messages)
        const string_view v = message.substr(10);
        if (v != "0" && v != "1") throw CommandRejected("format: DOA_DEBUG:0|1");
        if ((v == "1") != doa_debug_enabled()) {
            set_doa_debug_enabled(v == "1");
            cout << "DoA debug " << (v == "1" ? "on: DoA runs while the noise source is on (pages and DOA_value.html only)"
                                              : "off") << endl;
        }
    }
    else if (message.starts_with("BEAMFORMING:")) {
        bool enable = parse_bool(message.substr(12));

        if (enable != beamforming_enabled.load(std::memory_order_relaxed)) {
            beamforming_enabled = enable;

            if (enable) {
                decimator_manager.setBeamformingEnabledAll(true);
                cout << "Beamforming enabled - coherent combining of all "
                     << active_num_elements.load(std::memory_order_relaxed)
                     << " channels on every decimator" << endl;

                if (multi_tuner_mode()) {
                    // DoA is parked (no coherent array): steering resumes with it
                    std::lock_guard<std::mutex> lock(wideband_state_mutex);
                    doa_enabled_before_wideband = true;
                } else if (!doa_enabled.load(std::memory_order_relaxed)) {
                    doa_enabled = true;
                    setAllDoaEnabled(true);
                    cout << "DoA auto-enabled for beamforming steering" << endl;
                }
            } else {
                decimator_manager.setBeamformingEnabledAll(false);
                cout << "Beamforming disabled - using single channel" << endl;
            }

            stringstream json;
            json << "{\"beamforming\":{\"enabled\":" << (enable ? "true" : "false") << "}}";
            broadcast(json.str());
        }
    }
    else if (message.starts_with("BEAMFORMING_MODE:")) {
        string mode_str = string(message.substr(17));

        BeamformingMode new_mode;
        string mode_name;
        if (mode_str == "MVDR" || mode_str == "mvdr") {
            new_mode = BeamformingMode::MVDR;
            mode_name = "MVDR";
        } else if (mode_str == "DIVERSITY" || mode_str == "diversity") {
            new_mode = BeamformingMode::SELECTION_DIVERSITY;
            mode_name = "DIVERSITY";
        } else if (mode_str == "FREQ_DAS" || mode_str == "freq_das" || mode_str == "FD-DAS") {
            new_mode = BeamformingMode::FREQ_DOMAIN_DAS;
            mode_name = "FREQ_DAS";
        } else {
            new_mode = BeamformingMode::DELAY_AND_SUM;
            mode_name = "DAS";
        }

        decimator_manager.setBeamformingModeAll(new_mode);
        // Save/sync/replay the canonical name ("mvdr", "FD-DAS" or an
        // unknown value that fell back to DAS would otherwise be stored raw,
        // matching no option in the browsers' mode selector)
        g_applied_cmd = "BEAMFORMING_MODE:" + mode_name;

        stringstream json;
        json << "{\"beamforming_mode\":{\"mode\":\"" << mode_name << "\"}}";
        broadcast(json.str());

        cout << "Beamforming mode set to " << mode_name << " (all decimators)" << endl;
    }
    else if (message.starts_with("MVDR_DIAGONAL_LOADING:")) {
        float alpha = std::clamp(parse_float(message, 22), 0.01f, 1.0f);  // the beamformer's own clamp
        decimator_manager.setMVDRDiagonalLoadingAll(alpha);
        set_applied("MVDR_DIAGONAL_LOADING:", alpha, 3);

        stringstream json;
        json << "{\"mvdr_config\":{\"diagonal_loading\":" << alpha << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("MVDR_SNAPSHOTS:")) {
        const int snapshots = std::clamp(parse_int(message, 15), 64, 4096);  // the beamformer's own clamp
        decimator_manager.setMVDRSnapshotLengthAll(static_cast<size_t>(snapshots));
        set_applied("MVDR_SNAPSHOTS:", snapshots, 0);

        stringstream json;
        json << "{\"mvdr_config\":{\"snapshot_length\":" << snapshots << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("MANUAL_STEERING:")) {
        int enable = parse_int(message, 16) != 0 ? 1 : 0;   // saved as a BOOL: 0/1 only
        manual_steering_enabled.store(enable != 0, std::memory_order_relaxed);
        set_applied("MANUAL_STEERING:", enable, 0);

        stringstream json;
        json << "{\"manual_steering\":{\"enabled\":" << (enable ? "true" : "false")
             << ",\"angle\":" << manual_steering_angle.load(std::memory_order_relaxed) << "}}";
        broadcast(json.str());

        cout << "Manual steering " << (enable ? "enabled" : "disabled")
             << " (angle=" << manual_steering_angle.load() << "°)" << endl;
    }
    else if (message.starts_with("STEERING_ANGLE:")) {
        float angle = parse_float(message, 15);
        angle = wrap_degrees(angle);
        manual_steering_angle.store(angle, std::memory_order_relaxed);
        set_applied("STEERING_ANGLE:", angle, 2);

        stringstream json;
        json << "{\"manual_steering\":{\"enabled\":" << (manual_steering_enabled.load() ? "true" : "false")
             << ",\"angle\":" << angle << "}}";
        broadcast(json.str());

        cout << "Manual steering angle set to " << angle << "°" << endl;
    }
    else if (message.starts_with("RADIUS:")) {
        if (wb_topology_active.load(std::memory_order_relaxed)) {
            // The Wideband topology derives the radius from the active ring
            cout << "RADIUS: ignored - Wideband topology sets the radius from the antenna ring" << endl;
            return;
        }
        float radius_mm = parse_float(message, 7);
        // Same range as the UI field: RADIUS:0 made every UCA steering vector
        // identical (flat spectrum, random bearings) and was saved + replayed
        if (!(radius_mm >= 10.0f && radius_mm <= 10000.0f)) throw CommandRejected("radius must be 10-10000 mm");
        forEachMusicProcessor([&](auto* mp) { mp->setArrayRadius(radius_mm); });
        cout << "DoA array radius set to " << radius_mm << " mm for all decimators" << endl;
    }
    else if (message.starts_with("TOPOLOGY:")) {
        string topology_str = string(message.substr(9));
        ArrayTopology new_topology;

        // Whitelist: the value is echoed to every browser, replayed to new
        // ones and persisted - and the page renders the topology name. An
        // arbitrary string here was a stored XSS.
        if (topology_str != "UCA" && topology_str != "ULA" && topology_str != "CUSTOM" &&
            topology_str != "PATCH3D" && topology_str != "WIDEBAND") {
            throw CommandRejected("unknown topology");
        }

        // WIDEBAND: the KrakenSDR Wideband array - UCA math with the radius
        // auto-set from the antenna ring the tuned frequency selects
        // (WB_RING_RADIUS_MM). Only meaningful with --wideband; otherwise
        // fall back to plain UCA.
        bool wb_topo = (topology_str == "WIDEBAND");
        if (wb_topo && !wb_variant_enabled.load(std::memory_order_relaxed)) {
            cout << "TOPOLOGY: WIDEBAND requires --wideband mode - using UCA" << endl;
            wb_topo = false;
            g_applied_cmd = "TOPOLOGY:UCA";  // persist/echo what actually applies
        }
        wb_topology_active = wb_topo;

        // PATCH3D: patch-panel / 3D layouts picked from a list in the UI - the
        // positions arrive as CUSTOM_POSITIONS, the layout as ARRAY_LAYOUT
        if (topology_str == "ULA") new_topology = ArrayTopology::ULA;
        else if (topology_str == "CUSTOM" || topology_str == "PATCH3D") new_topology = ArrayTopology::CUSTOM;
        else new_topology = ArrayTopology::UCA;  // UCA and WIDEBAND

        forEachMusicProcessor([&](auto* mp) { mp->setArrayTopology(new_topology); });

        if (wb_topo) {
            const int ring = wb_variant_array.load(std::memory_order_relaxed);
            const float r = WB_RING_RADIUS_MM[ring];
            forEachMusicProcessor([&](auto* mp) { mp->setArrayRadius(r); });
            cout << "DoA array topology set to WIDEBAND: radius " << r << " mm ("
                 << WB_RING_NAMES[ring] << " ring, follows frequency)" << endl;
        } else {
            cout << "DoA array topology set to " << topology_str << " for all decimators" << endl;
        }
    }
    else if (message.starts_with("SPACING:")) {
        float spacing_mm = parse_float(message, 8);
        if (!(spacing_mm >= 5.0f && spacing_mm <= 10000.0f)) throw CommandRejected("spacing must be 5-10000 mm");
        forEachMusicProcessor([&](auto* mp) { mp->setElementSpacing(spacing_mm); });
        cout << "DoA element spacing set to " << spacing_mm << " mm for all decimators" << endl;
    }
    else if (message.starts_with("CUSTOM_POSITIONS:")) {
        // Format: CUSTOM_POSITIONS:x0,y0,z0;x1,y1,z1;x2,y2,z2;x3,y3,z3;x4,y4,z4
        // Persisted: TOPOLOGY:CUSTOM alone came back after a restart with the
        // default positions (wrong bearings until the table was re-edited).
        string positions_str = string(message.substr(17));
        if (positions_str.empty()) return;  // none saved: keep the defaults
        std::array<ElementPosition, DOA_NUM_ELEMENTS> positions;

        // Parse positions
        stringstream ss(positions_str);
        string element_str;
        int elem_idx = 0;

        while (getline(ss, element_str, ';') && elem_idx < DOA_NUM_ELEMENTS) {
            stringstream elem_ss(element_str);
            string coord;
            int coord_idx = 0;

            while (getline(elem_ss, coord, ',') && coord_idx < 3) {
                try {
                    float val = stof_finite(coord);
                    switch (coord_idx) {
                        case 0: positions[elem_idx].x_mm = val; break;
                        case 1: positions[elem_idx].y_mm = val; break;
                        case 2: positions[elem_idx].z_mm = val; break;
                    }
                } catch (...) {
                    cout << "Warning: Could not parse coordinate " << coord << endl;
                }
                coord_idx++;
            }
            elem_idx++;
        }

        // Applying positions from the UI switches to CUSTOM; the startup
        // replay only restores them - the saved TOPOLOGY decides the mode.
        const bool switch_topology = !g_replaying_settings.load();
        forEachMusicProcessor([&](auto* mp) {
            mp->setCustomPositions(positions, elem_idx);
            if (switch_topology) mp->setArrayTopology(ArrayTopology::CUSTOM);
        });

        // Check if 3D array
        bool is_3d = false;
        for (int i = 0; i < elem_idx; i++) {
            if (std::abs(positions[i].z_mm) > 0.01f) {
                is_3d = true;
                break;
            }
        }

        cout << "Custom element positions set for " << elem_idx << " elements ("
             << (is_3d ? "3D array" : "2D array") << ")" << endl;

        stringstream json;
        json << "{\"custom_positions\":{\"set\":true,\"num_elements\":" << elem_idx
             << ",\"is_3d\":" << (is_3d ? "true" : "false") << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("ARRAY_LAYOUT:")) {
        // The Patch / 3D topology's layout: "<shape>,<elements>,<size_mm>,<height_mm>".
        // UI state only (persisted + replayed so every browser shows the same
        // layout); the positions it generates come as CUSTOM_POSITIONS.
        // Whitelisted: the shape is rendered into the page.
        static const char* shapes[] = { "p-centre", "p-diamond", "p-grid", "p-tri", "p-L", "p-ring",
                                        "mast", "stagger", "stack" };
        const string v(message.substr(13));
        if (v.empty()) return;  // none saved
        stringstream ss(v);
        string shape, f[3];
        getline(ss, shape, ',');
        for (auto& x : f) getline(ss, x, ',');
        if (std::find(std::begin(shapes), std::end(shapes), shape) == std::end(shapes))
            throw CommandRejected("unknown array layout");
        int n = 0; float size = 0, height = 0;
        try { n = std::stoi(f[0]); size = stof_finite(f[1]); height = stof_finite(f[2]); }
        catch (...) { throw CommandRejected("ARRAY_LAYOUT must be shape,elements,size_mm,height_mm"); }
        if (n < 2 || n > DOA_NUM_ELEMENTS || !(size >= 1.0f && size <= 100000.0f) || !(height >= 0.0f && height <= 100000.0f))
            throw CommandRejected("array layout out of range");
        ostringstream os;
        os << "ARRAY_LAYOUT:" << shape << ',' << n << ',' << std::fixed << std::setprecision(1) << size << ',' << height;
        g_applied_cmd = os.str();
        cout << "Array layout: " << *g_applied_cmd << endl;
    }
    else if (message.starts_with("ELEVATION_RESOLUTION:")) {
        float resolution = std::clamp(parse_float(message, 21), 0.5f, 5.0f);
        forEachMusicProcessor([&](auto* mp) { mp->setElevationResolution(resolution); });
        set_applied("ELEVATION_RESOLUTION:", resolution, 2);
        cout << "Elevation resolution set to " << resolution << " degrees for all processors" << endl;
    }
    else if (message.starts_with("MUSIC_SNAPSHOT_LENGTH:")) {
        int snapshot_length = std::clamp(parse_int(message, 22), 64, 2048);
        set_applied("MUSIC_SNAPSHOT_LENGTH:", snapshot_length, 0);
        // A longer snapshot can push the frame past MAX_FRAME_SAMPLES; the
        // processors then lower the snapshot count - tell the browsers
        const int snaps_fit = static_cast<int>(MUSICProcessor::MAX_FRAME_SAMPLES) / snapshot_length;
        const int snaps_before = current_music_num_snapshots();  // setConfig lowers it below

        forEachMusicProcessor([&](auto* mp) {
            MUSICConfig config = mp->getConfig();
            config.snapshot_length = static_cast<size_t>(snapshot_length);
            config.overlap_samples = snapshot_length / 4;
            mp->setConfig(config);
        });

        cout << "MUSIC snapshot length set to " << snapshot_length << " samples for all processors" << endl;
        if (snaps_before > snaps_fit) {
            // Through the full path (echoed + saved), keeping this command's
            // own applied value, which the nested dispatch would overwrite
            const auto outer_applied = g_applied_cmd;
            ControlHandler::handle_websocket_message("MUSIC_NUM_SNAPSHOTS:" + to_string(snaps_fit));
            g_applied_cmd = outer_applied;
        }
    }
    else if (message.starts_with("MUSIC_NUM_SNAPSHOTS:")) {
        // At most MAX_FRAME_SAMPLES per frame with the current snapshot length
        const int max_snaps = std::max(8, std::min(128, static_cast<int>(MUSICProcessor::MAX_FRAME_SAMPLES) /
                                                         std::max(1, current_music_snapshot_length())));
        int num_snapshots = std::clamp(parse_int(message, 20), 8, max_snaps);
        set_applied("MUSIC_NUM_SNAPSHOTS:", num_snapshots, 0);

        forEachMusicProcessor([&](auto* mp) {
            MUSICConfig config = mp->getConfig();
            config.num_snapshots = static_cast<size_t>(num_snapshots);
            config.min_snapshots = max(static_cast<size_t>(8), static_cast<size_t>(num_snapshots / 2));
            mp->setConfig(config);
        });

        cout << "MUSIC number of snapshots set to " << num_snapshots << " for all processors" << endl;
    }
    else if (message.starts_with("MUSIC_FB_AVERAGING:")) {
        // Forward-backward averaging; only takes effect for ULA topology
        bool enable = parse_bool(message.substr(19));
        forEachMusicProcessor([&](auto* mp) { mp->setFBAveragingEnabled(enable); });
        cout << "MUSIC forward-backward averaging " << (enable ? "enabled" : "disabled")
             << " for all processors (ULA only)" << endl;

        stringstream json;
        json << "{\"music_fb_averaging\":{\"enabled\":" << (enable ? "true" : "false") << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("MUSIC_COVARIANCE_ALPHA:")) {
        // Temporal covariance smoothing: alpha = new-frame weight, 1.0 = off
        float alpha = std::clamp(parse_float(message, 23), 0.05f, 1.0f);
        forEachMusicProcessor([&](auto* mp) { mp->setCovarianceAveragingAlpha(alpha); });
        set_applied("MUSIC_COVARIANCE_ALPHA:", alpha, 2);
        cout << "MUSIC covariance averaging alpha set to " << alpha << " for all processors" << endl;

        stringstream json;
        json << "{\"music_covariance_alpha\":{\"alpha\":" << alpha << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("MUSIC_SIGNAL_SOURCES:")) {
        // Expected number of signal sources (signal-subspace dimension).
        // 0 = automatic per-frame estimation (eigenvalue-dominance threshold).
        // Bounded by the compile-time ceiling only: MUSIC limits it to the
        // live count (M-1) per frame. Clamping to the live count here lost
        // the saved value at startup, when the settings replay runs before
        // the real element count has arrived from heimdall (default 5).
        int sources = std::clamp(parse_int(message, 21), 0, DOA_NUM_ELEMENTS - 1);
        set_applied("MUSIC_SIGNAL_SOURCES:", sources, 0);
        bool auto_mode = (sources == 0);
        forEachMusicProcessor([&](auto* mp) {
            mp->setAutoNumSources(auto_mode);
            if (!auto_mode) mp->setNumSignalSources(sources);
        });
        if (auto_mode) {
            cout << "MUSIC expected signal sources set to auto for all processors" << endl;
        } else {
            cout << "MUSIC expected signal sources set to " << sources << " for all processors" << endl;
        }

        stringstream json;
        json << "{\"music_signal_sources\":{\"sources\":" << sources << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("ULA_MODE:")) {
        // ULA forward/backward output truncation: FORWARD | BACKWARD | BOTH
        string mode_str = string(message.substr(9));
        ULAOutputMode mode;
        if (mode_str == "FORWARD") mode = ULAOutputMode::FORWARD;
        else if (mode_str == "BACKWARD") mode = ULAOutputMode::BACKWARD;
        else if (mode_str == "BOTH") mode = ULAOutputMode::BOTH;
        else throw CommandRejected("ULA_MODE must be FORWARD, BACKWARD or BOTH");

        forEachMusicProcessor([&](auto* mp) { mp->setULAOutputMode(mode); });
        cout << "MUSIC ULA output mode set to " << mode_str << " for all processors" << endl;

        stringstream json;
        json << "{\"ula_mode\":{\"mode\":\"" << mode_str << "\"}}";
        broadcast(json.str());
    }
    else if (message.starts_with("CUSTOM_MODE:")) {
        // CUSTOM-array forward/backward output truncation: FORWARD | BACKWARD | BOTH
        // (an upright patch panel is front/back ambiguous like a ULA)
        string mode_str = string(message.substr(12));
        ULAOutputMode mode;
        if (mode_str == "FORWARD") mode = ULAOutputMode::FORWARD;
        else if (mode_str == "BACKWARD") mode = ULAOutputMode::BACKWARD;
        else if (mode_str == "BOTH") mode = ULAOutputMode::BOTH;
        else throw CommandRejected("CUSTOM_MODE must be FORWARD, BACKWARD or BOTH");

        forEachMusicProcessor([&](auto* mp) { mp->setCustomOutputMode(mode); });
        cout << "MUSIC custom-array output mode set to " << mode_str << " for all processors" << endl;
    }
    else if (message.starts_with("ARRAY_OFFSET:")) {
        // How far the array is turned on its mount, degrees clockwise.
        float offset = wrap_degrees(parse_float(message, 13));  // MUSIC wraps it the same way
        forEachMusicProcessor([&](auto* mp) { mp->setArrayOffset(offset); });
        set_applied("ARRAY_OFFSET:", offset, 2);
        cout << "MUSIC array offset angle set to " << offset << " degrees for all processors" << endl;

        stringstream json;
        json << "{\"array_offset\":{\"offset\":" << offset << "}}";
        broadcast(json.str());
    }
    // --- Station Information (callsign + location source) ---
    // The applied command is echoed to all browsers as {"sync_cmd":...} and
    // replayed to new clients (see is_replayed_command), so no explicit state
    // broadcast is needed here.
    else if (message.starts_with("STATION_ID:")) {
        string id = string(message.substr(11));
        station_info.setId(id);
        cout << "Station ID set to '" << id << "'" << endl;
        stnident::push();   // heimdall's copy (nothing before the startup replay is done)
    }
    // The station's colour (docs/dev/station-identity.md at the repo root): an
    // id of the one list (station_color_valid). A saved value not in it (a
    // hand-edited file, a newer receiver's id) loads as none; from anywhere
    // else it is refused
    else if (message.starts_with("STATION_COLOR:")) {
        const string id = string(message.substr(14));
        if (!station_color_valid(id)) {
            if (!g_replaying_settings.load()) throw CommandRejected("unknown station colour");
            cout << "Station colour: saved value '" << id.substr(0, 40) << "' unknown - none" << endl;
            station_info.setColor("none");
            g_applied_cmd = string("STATION_COLOR:none");
        } else {
            station_info.setColor(id);
            cout << "Station colour set to '" << id << "'" << endl;
        }
        stnident::push();
    }
    else if (message.starts_with("LOCATION_SOURCE:")) {
        string src = string(message.substr(16));
        LocationSource ls;
        if (src == "static") ls = LocationSource::STATIC;
        else if (src == "gps") ls = LocationSource::GPS;
        else if (src == "mobile") ls = LocationSource::MOBILE;
        else throw CommandRejected("location source must be static, gps or mobile");
        station_info.setSource(ls);
        cout << "Location source set to '" << src << "'" << endl;
    }
    // What the location source Phone takes from the phone (mobile_pos.hpp): its GPS, both, or the
    // compass at the typed position. The pages draw it from {"phone_pos"}
    else if (message.starts_with("PHONE_USE:")) {
        const string v(message.substr(10));
        if (!mobilepos::set_use(v)) throw CommandRejected("phone use must be gps, both, compass or gyro");
        cout << "Mobile device: uses its " << (v == "gps" ? "GPS" : v == "both" ? "GPS and compass" : v == "gyro" ? "GPS and gyroscope" : "compass at the typed position") << endl;
    }
    else if (message.starts_with("STATIC_LOCATION:")) {
        // Format: <lat>,<lon>,<heading>. A malformed value throws in stod and is
        // caught by handle_websocket_message (state left unchanged).
        string payload = string(message.substr(16));
        size_t c1 = payload.find(',');
        size_t c2 = (c1 == string::npos) ? string::npos : payload.find(',', c1 + 1);
        // A malformed or out-of-range value is rejected (not saved or echoed):
        // it used to overwrite the saved station location.
        if (c1 == string::npos || c2 == string::npos) throw CommandRejected("malformed location");
        double lat = stod_finite(payload.substr(0, c1));
        double lon = stod_finite(payload.substr(c1 + 1, c2 - c1 - 1));
        double heading = stod_finite(payload.substr(c2 + 1));
        if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
            throw CommandRejected("latitude/longitude out of range");
        }
        station_info.setStatic(lat, lon, heading);
        cout << "Static location set to " << lat << ", " << lon
             << ", heading " << heading << endl;
    }
    // A GPS station's typed array heading (station_info.hpp): auto (from the
    // GPS: a compass, else the course) or 0 <= deg < 360 (360 = 0; rounded
    // to 0.1 deg, the applied value echoed). Applies while the source is GPS
    else if (message.starts_with("GPS_HEADING:")) {
        const string v(message.substr(12));
        if (v == "auto") {
            station_info.setGpsHeading(NAN);
            cout << "GPS station heading: auto (from the GPS)" << endl;
        } else {
            double d = NAN;
            size_t used = 0;
            // (plain decimal degrees only: no sign, exponent, space, nan / inf)
            if (v.find_first_not_of("0123456789.") == string::npos)
                try { d = std::stod(v, &used); } catch (const std::exception&) {}
            if (v.empty() || used != v.size() || !is_finite_value(d) || d < 0 || d > 360)
                throw CommandRejected("heading must be auto or 0-360");
            d = std::round(d * 10) / 10 + 0.0;   // (+ 0.0: no -0)
            if (d >= 360) d = 0;
            station_info.setGpsHeading(d);
            ostringstream os;
            os << "GPS_HEADING:" << setprecision(10) << d;
            g_applied_cmd = os.str();
            cout << "GPS station heading: typed " << d << " deg" << endl;
        }
    }
    // --- Web mapper output (built-in replacement for web_mapper_middleware) ---
    // Applied commands are echoed as {"sync_cmd":...}, replayed to new clients
    // and persisted via the settings schema, like the station settings above.
    else if (message.starts_with("WEB_MAPPER:")) {
        bool enable = parse_bool(message.substr(11));
        web_mapper.setEnabled(enable);
        cout << "Web mapper output " << (enable ? "enabled" : "disabled") << endl;
    }
    else if (message.starts_with("WEB_MAPPER_MODE:")) {
        string mode = string(message.substr(16));
        if (mode != "remote" && mode != "local") throw CommandRejected("mode must be remote or local");
        web_mapper.setMode(mode);
        cout << "Web mapper mode set to '" << web_mapper.getMode() << "'" << endl;
    }
    else if (message.starts_with("WEB_MAPPER_KEY:")) {
        web_mapper.setKey(string(message.substr(15)));
        cout << "Web mapper KrakenPro key updated" << endl;
    }
    else if (message.starts_with("WEB_MAPPER_URL:")) {
        string url = string(message.substr(15));
        if (url.rfind("wss://", 0) != 0) {
            throw CommandRejected("must start with wss://");
        }
        web_mapper.setServerUrl(url);
        cout << "Web mapper server URL set to '" << url << "'" << endl;
    }
    else if (message.starts_with("WEB_MAPPER_WS_PORT:")) {
        int port = parse_int(message, 19);
        if (port < 1 || port > 65535) {
            throw CommandRejected("port must be 1-65535");
        }
        web_mapper.setLocalWsPort(port);
        cout << "Web mapper local WS port set to " << port << endl;
    }
    // Dynamic decimator controls
    else if (message.starts_with("ADD_DECIMATOR")) {
        int new_id = decimator_manager.addDecimator();
        if (new_id >= 0) {
            cout << "Added new decimator with ID: " << new_id << endl;

            stringstream json;
            json << "{\"decimator_added\":{\"id\":" << new_id << "}}";
            broadcast(json.str());
            record_decimator_snapshot();
        }
    }
    else if (message.starts_with("REMOVE_DECIMATOR:")) {
        int id = parse_int(message, 17);
        if (decimator_manager.removeDecimator(id)) {
            cout << "Removed decimator with ID: " << id << endl;
            // its audio channel goes (the manager may have moved the audio
            // to the first VFO left - the pages ask for decimator_info)
            audio_mixer.retain(decimator_manager.audioVfoIds());

            stringstream json;
            json << "{\"decimator_removed\":{\"id\":" << id << "}}";
            broadcast(json.str());
            record_decimator_snapshot();
        }
    }
    else if (message.starts_with("SET_DECIMATOR_FREQ:")) {
        // Format: SET_DECIMATOR_FREQ:id:offset_khz[:tuner]. Independent mode:
        // the offset is relative to the VFO's tuner, and `tuner` moves the VFO
        // to another tuner's pane.
        string params = string(message.substr(19));
        size_t colon_pos = params.find(':');
        if (colon_pos != string::npos) {
            int id = stoi(params.substr(0, colon_pos));
            string rest_s = params.substr(colon_pos + 1);
            int tuner = -1;
            if (size_t c2 = rest_s.find(':'); c2 != string::npos) {
                tuner = stoi(rest_s.substr(c2 + 1));
                rest_s = rest_s.substr(0, c2);
                if (tuner < 0 || tuner >= MAX_CHANNELS ||
                    (independent_mode_enabled.load() && tuner >= active_num_elements.load()))
                    throw CommandRejected("no such tuner");
            }
            float offset_khz = stof_finite(rest_s);
            float offset_hz = offset_khz * 1000.0f;
            if (tuner >= 0 && independent_mode_enabled.load()) {
                auto inst = decimator_manager.getDecimator(id);
                if (inst && inst->tuner_channel.exchange(tuner) != tuner) {
                    cout << "Decimator " << id << " -> tuner " << tuner << endl;
                    if (decimator_manager.primaryAudioVfo() == id) active_channel = tuner;
                    // (a digital decoder resets itself: its VFO's RF jumped)
                }
            }

            // The UI works in wideband-center-relative coordinates. In wideband
            // mode offset_hz is rewritten below to be relative to the selected
            // tuner (for internal DSP), so keep the original value to echo back
            // unchanged - otherwise the UI snaps the tuning bar to the per-tuner
            // offset, which is always near the middle of the wideband span.
            float ui_offset_hz = offset_hz;

            // In wideband mode, calculate which tuner contains the selected frequency
            // Store this in the decimator instance so each decimator can use different tuners
            int best_channel = active_channel.load();  // Default to current active
            if (wideband_mode_enabled.load()) {
                int nc = num_channels.load();
                if (nc > 0) {
                    // Calculate wideband spectrum center (average of all tuner frequencies)
                    float min_tuner_freq = ChannelManager::get_frequency(0);
                    float max_tuner_freq = ChannelManager::get_frequency(nc - 1);
                    float wideband_center_hz = (min_tuner_freq + max_tuner_freq) / 2.0f;

                    // Calculate absolute frequency user selected
                    // offset_hz is relative to wideband center
                    float selected_freq_hz = wideband_center_hz + offset_hz;

                    // Find which tuner contains this frequency (closest tuner)
                    best_channel = 0;
                    float min_distance = std::abs(selected_freq_hz - ChannelManager::get_frequency(0));

                    for (int ch = 1; ch < nc; ch++) {
                        float ch_freq_hz = ChannelManager::get_frequency(ch);
                        float distance = std::abs(selected_freq_hz - ch_freq_hz);

                        if (distance < min_distance) {
                            min_distance = distance;
                            best_channel = ch;
                        }
                    }

                    // Recalculate offset relative to selected channel
                    float best_ch_freq_hz = ChannelManager::get_frequency(best_channel);
                    offset_hz = selected_freq_hz - best_ch_freq_hz;

                    // Store which tuner this decimator should use
                    auto decimator_inst = decimator_manager.getDecimator(id);
                    if (decimator_inst) {
                        decimator_inst->tuner_channel = best_channel;
                        cout << "Decimator " << id << " → Tuner " << best_channel
                             << " (freq=" << (ChannelManager::get_frequency(best_channel) / 1e6f) << " MHz)"
                             << ", offset=" << (offset_hz / 1000.0f) << " kHz" << endl;
                    }

                    // Update global active_channel for FM demod if this is the first VFO heard
                    if (decimator_manager.primaryAudioVfo() == id) {
                        active_channel = best_channel;
                        cout << "Updated global active_channel to " << best_channel << " (first VFO heard)" << endl;
                    }
                }
            }

            if (decimator_manager.setFrequencyOffset(id, offset_hz)) {
                cout << "Decimator " << id << " frequency offset set to " << (offset_hz / 1000.0f) << " kHz" << endl;

                stringstream json;
                json << "{\"decimator_freq_offset\":{\"id\":" << id << ",\"offset_hz\":" << ui_offset_hz;
                if (auto inst = decimator_manager.getDecimator(id)) json << ",\"tuner\":" << inst->tuner_channel.load();
                json << "}}";
                broadcast(json.str());
                record_decimator_snapshot();
            } else if (tuner >= 0) {
                // same offset, other tuner: still tell the pages + save
                stringstream json;
                json << "{\"decimator_freq_offset\":{\"id\":" << id << ",\"offset_hz\":" << ui_offset_hz
                     << ",\"tuner\":" << tuner << "}}";
                broadcast(json.str());
                record_decimator_snapshot();
            }
        }
    }
    else if (message.starts_with("SET_DECIMATOR_BW:") || message.starts_with("SET_DECIMATOR_BW_HZ:")) {
        // Format: SET_DECIMATOR_BW_HZ:id:hz (any whole Hz, clamped to
        // VFO_BW_MIN_HZ .. the whole band) or SET_DECIMATOR_BW:id:index (a
        // BANDWIDTH_OPTIONS size - older pages / scripts)
        const bool hz_form = message.starts_with("SET_DECIMATOR_BW_HZ:");
        string params = string(message.substr(hz_form ? 20 : 17));
        size_t colon_pos = params.find(':');
        if (colon_pos != string::npos) {
            int id = stoi(params.substr(0, colon_pos));
            int bw_hz = 0;
            bool ok;
            if (hz_form) {
                ok = decimator_manager.setBandwidthHz(id, clamp_bandwidth_hz(stod_finite(params.substr(colon_pos + 1))), &bw_hz);
            } else {
                const int bw_index = stoi(params.substr(colon_pos + 1));
                ok = decimator_manager.setBandwidthIndex(id, bw_index);
                bw_hz = bandwidth_option_hz(bw_index);
            }

            if (ok) {
                cout << "Decimator " << id << " bandwidth set to " << bw_hz << " Hz (decimation "
                     << decimation_for_bandwidth(bw_hz) << ")" << endl;
                if (hz_form) set_applied("SET_DECIMATOR_BW_HZ:" + to_string(id) + ":", bw_hz, 0);

                stringstream json;
                json << "{\"decimator_bandwidth\":{\"id\":" << id << ",\"bandwidth_index\":" << nearest_bandwidth_index(bw_hz)
                     << ",\"bandwidth_hz\":" << bw_hz << ",\"decimation\":" << decimation_for_bandwidth(bw_hz) << "}}";
                broadcast(json.str());
                record_decimator_snapshot();
            }
        }
    }
    else if (message.starts_with("SET_FM_DECIMATOR:")) {
        // Old single "Audio Src" (older pages / scripts): hear only this VFO
        int id = parse_int(message, 17);
        // Unknown id: reject (it used to select a nonexistent source - dead
        // audio - and save the snapshot with FM source 0)
        if (!ControlHandler::listen_only(id)) throw CommandRejected("no such decimator");
        record_decimator_snapshot();
    }
    else if (message.starts_with("AUDIO_VFO:")) {
        // AUDIO_VFO:<id>:0|1 - the speaker toggle on a VFO card: hear this
        // VFO in the live audio or not; any number at once (audio_mixer.hpp).
        // Not echoed (is_query_command): every page gets decimator_info
        string params = string(message.substr(10));
        size_t colon_pos = params.find(':');
        if (colon_pos == string::npos) throw CommandRejected("format: AUDIO_VFO:id:0|1");
        const int id = stoi(params.substr(0, colon_pos));
        const bool on = parse_bool(params.substr(colon_pos + 1));
        if (!decimator_manager.getDecimator(id)) throw CommandRejected("no such decimator");
        auto heard = decimator_manager.audioVfoIds();
        heard.erase(std::remove(heard.begin(), heard.end(), id), heard.end());
        if (on) heard.push_back(id);
        ControlHandler::set_audio_vfos(heard);
        record_decimator_snapshot();
    }
    else if (message.starts_with("SET_DECIMATOR_DEMOD:")) {
        // Format: SET_DECIMATOR_DEMOD:id:mode
        string params = string(message.substr(20));
        size_t colon_pos = params.find(':');
        if (colon_pos != string::npos) {
            int id = stoi(params.substr(0, colon_pos));
            string mode_str = params.substr(colon_pos + 1);

            DemodulatorMode new_mode = DecimatorManager::stringToDemodMode(mode_str);

            if (decimator_manager.setDemodMode(id, new_mode)) {
                // Digital voice needs the VFO's decoder: switch it on (auto
                // detect) if it is off
                if (new_mode == DemodulatorMode::DIGITAL) {
                    auto inst = decimator_manager.getDecimator(id);
                    if (inst && inst->digital_mode.load() == static_cast<int>(dig::Mode::OFF)) {
                        decimator_manager.setDigitalMode(id, dig::Mode::AUTO);
                        broadcast(MessageBuilders::build_decimator_info_message());
                    }
                }
                // (a VFO heard takes its new demod with its next block: audio_mixer)

                // Broadcast update to UI
                stringstream json;
                json << "{\"decimator_demod\":{\"id\":" << id
                     << ",\"mode\":\"" << DecimatorManager::demodModeToString(new_mode) << "\"}}";
                broadcast(json.str());
                record_decimator_snapshot();
            }
        }
    }
    else if (message.starts_with("DIGITAL_MODE:")) {
        // Format: DIGITAL_MODE:id:OFF|AUTO|P25|DMR|TETRA|DSTAR|NXDN|MPT1327|
        // PLUGIN:<plugin id> - the VFO's digital voice/data decoder
        // (persisted in the VFO snapshot)
        string params = string(message.substr(13));
        size_t colon_pos = params.find(':');
        if (colon_pos == string::npos) throw CommandRejected("format: DIGITAL_MODE:id:mode");
        int id = stoi(params.substr(0, colon_pos));
        string mode_str = params.substr(colon_pos + 1);
        dig::Mode mode;
        string plugin;
        if (!dig::parse_mode_string(mode_str, &mode, &plugin)) throw CommandRejected("unknown digital mode");
        if (mode == dig::Mode::PLUGIN && !g_replaying_settings.load()) {
            dig::PluginInfo pi;
            if (!dig::PluginRegistry::instance().get(plugin, &pi)) throw CommandRejected("no such plugin");
        }
        if (!decimator_manager.setDigitalMode(id, mode, plugin)) throw CommandRejected("no such decimator");
        cout << "Decimator " << id << " digital decoder: " << dig::mode_string(mode, plugin) << endl;
        broadcast(MessageBuilders::build_decimator_info_message());
        record_decimator_snapshot();
    }
    else if (message.starts_with("DIGITAL_OPT:")) {
        // Format: DIGITAL_OPT:id:key:value - verbose 0|1 (Show all messages), log 0|1|2 (Logging:
        // Off / Log / Log All; also the words off, log, all), pos_s 1-3600 (Positions every N s:
        // the decoder log's position rate), map 0|1 (Plot on map), or a plugin's own
        // option "<plugin id>.<key>" (value "" = its default; the plugin checks the
        // value). Old keys: dmr_slot, p25_nac; invert (removed 2026-11-19) is refused
        string params = string(message.substr(12));
        size_t c1 = params.find(':');
        size_t c2 = c1 == string::npos ? string::npos : params.find(':', c1 + 1);
        if (c2 == string::npos) throw CommandRejected("format: DIGITAL_OPT:id:key:value");
        int id = stoi(params.substr(0, c1));
        string key = params.substr(c1 + 1, c2 - c1 - 1), val = params.substr(c2 + 1);
        auto inst = decimator_manager.getDecimator(id);
        if (!inst) throw CommandRejected("no such decimator");
        auto dd = inst->getDigital();
        dig::Options o = dd ? dd->options() : dig::Options();
        if (key == "dmr_slot") key = "dmr.slot";
        if (key == "p25_nac") {
            key = "p25.nac";
            if (val == "any" || val == "-1") val.clear();
        }
        if (key == "verbose") o.verbose = val == "1";
        else if (key == "log") {
            const int m = dig::parse_log_mode(val);
            if (m < 0) throw CommandRejected("log must be 0 (Off), 1 (Log) or 2 (Log All)");
            o.log = m;
            g_applied_cmd = "DIGITAL_OPT:" + to_string(id) + ":log:" + to_string(m);
        }
        else if (key == "pos_s") {
            const int n = dig::parse_pos_s(val);
            if (n < 0) throw CommandRejected("pos_s must be 1-3600 (seconds)");
            o.pos_s = n;
            g_applied_cmd = "DIGITAL_OPT:" + to_string(id) + ":pos_s:" + to_string(n);
        }
        else if (key == "invert") throw CommandRejected("the decoders' Invert option was removed");
        else if (key == "map") {
            o.map = val == "1";
            MessageBuilders::request_map_full();   // pages get the points back at once
        }
        else if (dig::valid_option_key(key)) {
            if (val.size() > 100) throw CommandRejected("option value too long");
            for (unsigned char c : val)
                if (c < 0x20 || c == 0x7F) throw CommandRejected("control character in option value");
            if (val.empty()) o.plugin.erase(key);
            else o.plugin[key] = val;
        } else {
            throw CommandRejected("unknown digital option");
        }
        decimator_manager.setDigitalOptions(id, o);
        broadcast(MessageBuilders::build_decimator_info_message());
        record_decimator_snapshot();
    }
    else if (message.starts_with("AUTO_DETECT_OFF:")) {
        // Persisted-settings replay of the plugins excluded from Auto detect
        // (the sidebar changes them one at a time with PLUGIN_AUTO:)
        dig::PluginRegistry::instance().set_auto_off(string(message.substr(16)));
        g_applied_cmd = "AUTO_DETECT_OFF:" + dig::PluginRegistry::instance().auto_off_list();
        broadcast(AiManager::plugins_message());
    }
    else if (message.starts_with("DIGITAL_HISTORY:")) {
        // A page opening the decoder panel asks for the whole event log
        int id = parse_int(message, 16);
        const string m = MessageBuilders::build_digital_message(id, true);
        if (!m.empty()) broadcast(m);   // (no such VFO / no decoder - a probe gone already: nothing)
    }
    else if (message.starts_with("GEO_RADIUS_KM:")) {
        // Incident map: addresses are looked up within this radius of the
        // station (persisted)
        int km = parse_int(message, 14);
        if (km < 10 || km > 1000) throw CommandRejected("radius must be 10-1000 km");
        incidents::set_radius_km(km);
        cout << "Incident map: addresses within " << km << " km of the station" << endl;
    }
    // 📼 Recorder (recorder.cpp): settings + actions; refusals told to the pages
    else if (message.starts_with("RECORDER_") || message == "GET_RECORDER") {
        string err, applied;
        if (!rec::handle_command(message, &err, &applied)) {
            broadcast("{\"recorder\":{\"notice\":\"" + json_escape(err) + "\"}}");
            throw CommandRejected(err);
        }
        if (!err.empty()) broadcast("{\"recorder\":{\"notice\":\"" + json_escape(err) + "\"}}");
        // remembered (RECORDER_ is in is_query_command: not echoed - the status shows it)
        if (rec::is_setting(message) && !applied.empty() && !g_replaying_settings.load()) SettingsStore::record(applied);
        for (const auto& m : rec::tick_messages()) broadcast(m);
    }
    else if (message.starts_with("DECODER_LOG:")) {
        // Decoder data log (⚙ Setup Settings → Decoder Logging, decoder_log.cpp): "Allow logging
        // to disk" - what is written is each VFO decoder's Logging (DIGITAL_OPT:id:log) and the
        // transcripts' (the voice member of DECODER_LOG_TYPES)
        const bool on = parse_int(message, 12) != 0;
        declog::set_enabled(on);
        g_applied_cmd = string("DECODER_LOG:") + (on ? "1" : "0");
        broadcast(declog::status_message());
    }
    else if (message.starts_with("DECODER_LOG_TYPES:")) {
        // the transcripts' Logging (the Transcription panel): only "voice" counts since
        // 2026-11-19; the other names (an older page's What to log ticks) are accepted and
        // kept as sent, but chosen per VFO now ("raw" only migrates the stored VFOs)
        if (!declog::set_types(string(message.substr(18)))) throw CommandRejected("unknown log type");
        broadcast(declog::status_message());
    }
    else if (message.starts_with("DECODER_LOG_DAYS:")) {
        // Keep: the days a finished day stays plain (0 = keep forever: nothing compressed or deleted)
        const int d = parse_int(message, 17);
        if (d < 0 || d > 3650) throw CommandRejected("days must be 0-3650");
        declog::set_days(d);
        broadcast(declog::status_message());
    }
    else if (message.starts_with("DECODER_LOG_ZIP_DAYS:")) {
        // Then compressed: the days after Keep a day is kept gzipped, then deleted (0 = none)
        const int d = parse_int(message, 21);
        if (d < 0 || d > 3650) throw CommandRejected("compressed days must be 0-3650");
        declog::set_zip_days(d);
        broadcast(declog::status_message());
    }
    else if (message.starts_with("DECODER_LOG_POS_S:")) {
        // the old global Positions every (an older page; the stored value): what a VFO stored
        // without its own pos_s gets - and, from a page, every VFO decoder's pos_s (2026-11-19)
        const int sec = parse_int(message, 18);
        if (sec < 1 || sec > 3600) throw CommandRejected("position interval must be 1-3600 s");
        declog::set_pos_interval(sec);
        if (!g_replaying_settings.load()) {
            bool any = false;
            for (const auto& d : decimator_manager.getDecimatorInfoList()) {
                auto inst = decimator_manager.getDecimator(d.id);
                auto dd = inst ? inst->getDigital() : nullptr;
                if (!dd) continue;
                dig::Options o = dd->options();
                if (o.pos_s == sec) continue;
                o.pos_s = sec;
                decimator_manager.setDigitalOptions(d.id, o);
                any = true;
            }
            if (any) {
                broadcast(MessageBuilders::build_decimator_info_message());
                record_decimator_snapshot();
            }
        }
        broadcast(declog::status_message());
    }
    else if (message.starts_with("DECODER_LOG_DIR:")) {
        string err;
        if (!declog::set_dir(string(message.substr(16)), &err)) {
            broadcast("{\"declog_error\":\"" + json_escape(err) + "\"}");
            throw CommandRejected(err);
        }
        broadcast(declog::status_message());
    }
    // --- 🗣 Voice to Text (voice2text.cpp; settings persisted, VFO ticks in the snapshot) ---
    else if (message.starts_with("VOICE2TEXT_VFO:")) {
        // VOICE2TEXT_VFO:id:0|1 - the VFO card's "Transcribe" tick
        const string params(message.substr(15));
        const size_t c = params.find(':');
        if (c == string::npos) throw CommandRejected("format: VOICE2TEXT_VFO:id:0|1");
        const int id = stoi(params.substr(0, c));
        const bool on = params.substr(c + 1) == "1";
        if (!decimator_manager.setTranscribe(id, on)) throw CommandRejected("no such decimator");
        cout << "Decimator " << id << " transcription " << (on ? "on" : "off") << endl;
        broadcast(MessageBuilders::build_decimator_info_message());
        broadcast(v2t::status_message());
        record_decimator_snapshot();
    }
    else if (message.starts_with("VOICE2TEXT_MODEL:")) {
        string err;
        if (!v2t::set_model(string(message.substr(17)), &err)) throw CommandRejected(err);
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_LANGUAGE:")) {
        if (!v2t::set_language(string(message.substr(20)))) throw CommandRejected("language: auto or a code like en, de");
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_THREADS:")) {
        const int n = parse_int(message, 19);
        if (n < 1 || n > 4) throw CommandRejected("threads must be 1-4");
        v2t::set_threads(n);
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_PROMPT:")) {
        if (!v2t::set_prompt(string(message.substr(18)))) throw CommandRejected("prompt: up to 300 characters");
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_VAD:")) {
        v2t::set_vad(parse_int(message, 15) != 0);
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_TRANSLATE:")) {
        v2t::set_translate(parse_int(message, 21) != 0);
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_KEEP_AUDIO:")) {
        v2t::set_keep_audio(parse_int(message, 22) != 0);
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_LIVE:")) {
        // Live text: partial transcripts while a transmission lasts (CPU: see voice2text.hpp)
        const string v(message.substr(16));
        if (v != "0" && v != "1") throw CommandRejected("format: VOICE2TEXT_LIVE:0|1");
        v2t::set_live(v == "1");
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_DOWNLOAD:")) {
        // a model of the catalogue (fixed Hugging Face URLs) into the models folder
        string err;
        if (!v2t::download_model(string(message.substr(20)), &err)) {
            broadcast("{\"voice2text\":{\"error\":\"" + json_escape(err) + "\"}}");
            throw CommandRejected(err);
        }
        broadcast(v2t::status_message());
    }
    else if (message == "VOICE2TEXT_CLEAR") {
        v2t::clear_history();
        broadcast(v2t::history_message(0));
        broadcast(v2t::status_message());
    }
    else if (message.starts_with("VOICE2TEXT_LOBE:")) {
        // a transcript's DoA lobe for the 🗺 map (the page that asked shows it;
        // the others ignore it)
        const string id(message.substr(16));
        if (id.empty() || id.size() > 20 || id.find_first_not_of("0123456789") != string::npos)
            throw CommandRejected("format: VOICE2TEXT_LOBE:<transcript id>");
        broadcast(v2t::lobe_message(strtoull(id.c_str(), nullptr, 10)));
    }
    else if (message == "GET_VOICE2TEXT") {
        // a page connecting: the settings / state, the latest transcripts and
        // the live rows (Live text)
        broadcast(v2t::status_message());
        broadcast(v2t::history_message(300));
        broadcast(v2t::live_message());
    }
    else if (message.starts_with("RDF:")) {
        // Mobile DF heat map: collect bearings while driving (rdf_mapper.cpp)
        const bool on = parse_int(message, 4) != 0;
        rdfmap::set_enabled(on);
        g_applied_cmd = string("RDF:") + (on ? "1" : "0");
    }
    else if (message.starts_with("RDF_RANGE_KM:")) {
        double km = std::stod(string(message.substr(13)));
        if (!rdfmap::set_range_km(km)) throw CommandRejected("range must be 1-50 km");
    }
    else if (message.starts_with("RDF_WINDOW_MIN:")) {
        // the heat map's sliding window (minutes): live, every map's records of the last N; the page's past the same
        const double mn = std::stod(string(message.substr(15)));
        if (!rdfmap::set_window_min(mn)) throw CommandRejected("window must be 1-1440 min");
    }
    // the DoA recording's gate (rdf_engine.hpp GateCfg, rdf_mapper.hpp): what
    // makes a data point - distance (driving) or time (LOG_INTERVAL: the
    // period) - and the distance (0 = automatic)
    else if (message.starts_with("LOG_GATE:")) {
        const string mode(message.substr(9));
        if (!rdfmap::set_gate_mode(mode)) throw CommandRejected("gate must be distance or time");
        bhist::gate_changed();
    }
    else if (message.starts_with("LOG_GATE_M:")) {
        // whole metres (a fraction is rounded - the applied value is echoed)
        double m = NAN;
        try { m = std::round(parse_double(message, 11)); } catch (const std::exception&) {}
        if (!rdfmap::set_gate_m(m)) throw CommandRejected("distance must be 0 (automatic) or 5-1000 m");
        set_applied("LOG_GATE_M:", m, 0);
        bhist::gate_changed();
    }
    else if (message.starts_with("LOG_GATE_SQL:")) {
        // + a data point when a VFO's squelch opens (rdf_mapper.hpp)
        const string v(message.substr(13));
        if (v != "0" && v != "1") throw CommandRejected("must be 0 or 1");
        rdfmap::set_gate_sql(v == "1");
        bhist::gate_changed();
    }
    else if (message.starts_with("RDF_RESET:")) {
        // RDF_RESET:<vfo|-1>[:<talker id>]
        const string arg(message.substr(10));
        const size_t c = arg.find(':');
        rdfmap::reset(std::stoi(arg.substr(0, c)), c == string::npos ? "" : arg.substr(c + 1, 32));
    }
    else if (message == "GET_RDF") {
        rdfmap::request_full();   // a page opening the map: every VFO's heat map next push
    }
    // Bearing history = the DoA recording (bearing_history.hpp): recording
    // on / off, its size limit (both persisted), deleting a frequency's
    // history, exporting a span to a file (the delete / export answer with
    // the {"brg_hist":..} status push)
    else if (message.starts_with("BRG_HIST:")) {
        // (W20, 2026-12-21) always on: 0 (an older page, the assistant, a saved setting's replay - one line at start)
        // is refused, not saved, not echoed; 1 changes nothing
        if (parse_int(message, 9) == 0) throw CommandRejected("DoA recording is always on");
        g_applied_cmd = string("BRG_HIST:1");
    }
    else if (message.starts_with("BRG_HIST_IDS:")) {
        // IDs in the history (persisted, default on): off = no new ID points, the stored ones stay readable
        const bool on = parse_int(message, 13) != 0;
        bhist::set_ids_enabled(on);
        g_applied_cmd = string("BRG_HIST_IDS:") + (on ? "1" : "0");
    }
    else if (message.starts_with("BRG_HIST_MB:")) {
        const double mb = std::stod(string(message.substr(12)));
        const double cur = bhist::max_mb();
        if (!bhist::set_max_mb(mb)) throw CommandRejected("size limit must be 20-100000 MB");
        // a change from a page / the assistant (not the startup replay): what the
        // new limit deletes (archives off) waits the deletion grace
        if (!g_replaying_settings.load() && mb != cur) bhist::limit_changed_from_page();
        set_applied("BRG_HIST_MB:", mb, 0);
    }
    // the archives (bearing_archive.hpp): their size limit (0 = off), their age
    // limit in days recorded (0 = none) - both persisted; a lowered limit deletes
    // 10 min after the last change (the status' arch.grace)
    else if (message.starts_with("BRG_ARCH_MB:")) {
        const double mb = std::stod(string(message.substr(12)));
        if (!bhist::set_arch_mb(mb, !g_replaying_settings.load())) throw CommandRejected("archive limit must be 0 (off) or 20-1000000 MB");
        set_applied("BRG_ARCH_MB:", mb, 0);
    }
    else if (message.starts_with("BRG_ARCH_DAYS:")) {
        const int d = std::stoi(string(message.substr(14)));
        if (!bhist::set_arch_days(d, !g_replaying_settings.load())) throw CommandRejected("archive days must be 0 (no limit) or 1-36500");
        g_applied_cmd = "BRG_ARCH_DAYS:" + std::to_string(d);
    }
    // (W24) what is kept: 0 By size (the limits), 1 - 876000 By time - the newest that many hours recorded of the
    // bearings and the audio (persisted; a change from a page deletes after the grace, as a limit's)
    else if (message.starts_with("BRG_KEEP_H:")) {
        const string_view sv = message.substr(11);
        long long h = -1;
        const auto r = std::from_chars(sv.data(), sv.data() + sv.size(), h);
        const bool good = !sv.empty() && r.ec == std::errc() && r.ptr == sv.data() + sv.size();
        if (!good || !bhist::set_keep_h(h, !g_replaying_settings.load())) throw CommandRejected("keep must be 0 (by size) or 1-876000 hours");
        g_applied_cmd = "BRG_KEEP_H:" + std::to_string(h);
    }
    // (2026-12-28) by size: one limit for the bearings, their archives, the audio and the spectrum (persisted; a lower
    // one deletes after the grace)
    else if (message.starts_with("BRG_TOTAL_MB:")) {
        const double mb = std::round(std::stod(string(message.substr(13))));
        if (!bhist::set_total_mb(mb, !g_replaying_settings.load())) throw CommandRejected("total limit must be 100-1000000 MB");
        set_applied("BRG_TOTAL_MB:", mb, 0);
    }
    else if (message == "BRG_ARCH_LIST") {
        // rescanned (a file restored or removed by hand is listed as it is now), then sent to
        // every page by the 200 ms timer
        if (!bhist::arch_list_request()) broadcast(bhist::arch_list_message());
    }
    else if (message.starts_with("BRG_ARCH_DELETE:") || message.starts_with("BRG_ARCH_EXPORT:")) {
        bhist::arch_command(string(message));   // (the answer: the status' arch.last)
    }
    else if (message.starts_with("BRG_HIST_SEL:")) {
        // the first bearing-history pages' regions that fed a VFO's heat map are gone (the history
        // graph is the timeline now): a page from before sends it - nothing
        // to do, nothing to say
    }
    else if (message.starts_with("BRG_HIST_EXPORT:")) {
        // BRG_HIST_EXPORT:<t0>:<t1>:<track|-1>:<csv|sqlite>:<name> -> doa_recordings/<name>
        // (a refusal is also the status' export: {"state":"error","err":..})
        string err;
        if (!bhist::export_command(string(message.substr(16)), &err)) throw CommandRejected(err);
    }
    else if (message == "BRG_HIST_EXPORT_CANCEL") {
        bhist::export_cancel();
    }
    else if (message.starts_with("BRG_HIST_DELETE:")) {
        if (playback::active()) throw CommandRejected("not while a playback runs");
        const string a(message.substr(16));
        if (a.starts_with("T")) {
            // T<track>: one frequency's history by its track (an earlier frequency no VFO is on); the T makes an
            // older receiver's stoi fail - it refuses the command rather than delete a VFO's history
            // (digits only, a number that fits: any other form is refused the same way - "Rejected control message")
            size_t n = 0;
            if (a.size() < 2 || a.size() > 20 || a.find_first_not_of("0123456789", 1) != string::npos) throw CommandRejected("BRG_HIST_DELETE:T<track>");
            int64_t tr = 0;
            try { tr = std::stoll(a.substr(1), &n); } catch (const std::exception&) { throw CommandRejected("BRG_HIST_DELETE:T<track>"); }
            if (n + 1 != a.size()) throw CommandRejected("BRG_HIST_DELETE:T<track>");
            string err;
            if (!bhist::delete_track(tr, &err)) throw CommandRejected(err);
            brec::data_changed();
        } else {
            const int v = std::stoi(a);
            bhist::delete_history(v);
            if (v < 0) brec::all_deleted();   // (every recording's data: one present recording from now)
            else brec::data_changed();
        }
    }
    else if (message == "GET_BRG_HIST") {
        broadcast(bhist::status_message());
    }
    // Recordings (bearing_recs.hpp, docs/dev/bearing-history.md "Recordings"): a new one (the present one ends), a
    // name, a delete (not the present one; the store, the audio, the archives' whole blocks), a save as one zip.
    // Not persisted, not echoed: the answer is the status' rec member (and a page's own list, websocket_server.cpp)
    else if (message.starts_with("BRG_REC_NEW:") || message == "BRG_REC_NEW") {
        const string why = brec::cmd_new(message.size() > 12 ? string(message.substr(12)) : string());
        if (!why.empty()) throw CommandRejected(why);
    }
    else if (message.starts_with("BRG_REC_NAME:")) {
        const string why = brec::cmd_name(string(message.substr(13)));
        if (!why.empty()) throw CommandRejected(why);
    }
    else if (message.starts_with("BRG_REC_DELETE:")) {
        const string why = brec::cmd_delete(string(message.substr(15)));
        if (!why.empty()) throw CommandRejected(why);
    }
    else if (message.starts_with("BRG_REC_DELETE_CANCEL:")) {   // (a recording marked to be deleted: kept)
        const string why = brec::cmd_delete_cancel(string(message.substr(22)));
        if (!why.empty()) throw CommandRejected(why);
    }
    else if (message.starts_with("BRG_REC_SAVE:")) {
        const string why = brec::cmd_save(string(message.substr(13)));
        if (!why.empty()) throw CommandRejected(why);
    }
    else if (message == "BRG_REC_SAVE_CANCEL") {
        brec::cmd_save_cancel();
    }
    // (W21) a loaded file written on ("Continue writing") / closed: the asking page's acknowledgement (a refusal's words -
    // websocket_server.cpp's BRG_REC_ path), then the status' append member; not persisted, not echoed
    else if (message.starts_with("BRG_REC_APPEND:")) {
        const string why = brec::cmd_append(string(message.substr(15)), !multi_tuner_mode(), bhist::enabled());
        if (!why.empty()) throw CommandRejected(why);
    }
    else if (message == "BRG_REC_APPEND_STOP") {
        brec::cmd_append_stop();
    }
    else if (message == "BRG_REC_LIST" || message.starts_with("BRG_REC_DELQ:")) {
        // (a page's own question, answered on its socket - websocket_server.cpp; from elsewhere: nothing)
    }
    // Bearing audio (bearing_audio.hpp): recording the VFOs' audio with the
    // bearing history (persisted, off by default), its size limit (persisted),
    // deleting it all (answered by the {"brg_hist":..} status' audio member)
    else if (message.starts_with("BRG_AUD:")) {
        const bool on = parse_int(message, 8) != 0;
        baud::set_enabled(on);
        g_applied_cmd = string("BRG_AUD:") + (on ? "1" : "0");
    }
    else if (message.starts_with("BRG_AUD_MB:")) {
        const double mb = std::stod(string(message.substr(11)));
        if (!is_finite_value(mb)) throw CommandRejected("size limit must be a number of MB");
        const double v = std::round(std::clamp(mb, baud::MIN_MB, baud::MAX_MB));
        baud::set_max_mb(v);
        set_applied("BRG_AUD_MB:", v, 0);
    }
    else if (message.starts_with("BRG_AUD_KBPS:")) {
        // ("Audio quality", 2026-12-18) the Opus bitrate of what is recorded from now on: an integer in kbit/s, never
        // clamped. A bad value in the settings file (the replay): the default and one line - the user's file is not
        // a command anyone can be told about
        const string_view sv = message.substr(13);
        int v = 0;
        const auto r = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        const bool good = !sv.empty() && r.ec == std::errc() && r.ptr == sv.data() + sv.size() && v >= BRG_AUD_KBPS_MIN && v <= BRG_AUD_KBPS_MAX;
        if (!good) {
            const string why = "Audio quality must be a whole number from " + to_string(BRG_AUD_KBPS_MIN) + " to " +
                               to_string(BRG_AUD_KBPS_MAX) + " kbit/s.";
            if (!g_replaying_settings.load()) throw CommandRejected(why);
            string shown;
            for (char c : sv.substr(0, 40)) shown += (c >= 0x20 && c < 0x7f) ? c : '?';
            cerr << "Settings: brg_aud_kbps '" << shown << "' is not valid, using " << BRG_AUD_KBPS << " kbit/s. " << why << endl;
            v = BRG_AUD_KBPS;
        }
        baud::set_kbps(v);
        set_applied("BRG_AUD_KBPS:", v, 0);
    }
    else if (message == "BRG_AUD_DELETE") {
        if (!baud::delete_all()) throw CommandRejected("not while a playback runs");
        brec::data_changed();
    }
    // The Timeline's spectrum (timeline_spectrum.hpp): the store's switch, size
    // limit and rate, the last 30 minutes in memory (all persisted), deleting
    // it all (answered by the {"brg_hist":..} status' spectrum member)
    else if (message.starts_with("BRG_SPEC:")) {
        const bool on = parse_int(message, 9) != 0;
        tspec::set_enabled(on);
        g_applied_cmd = string("BRG_SPEC:") + (on ? "1" : "0");
    }
    else if (message.starts_with("BRG_SPEC_RAM:")) {
        const bool on = parse_int(message, 13) != 0;
        tspec::set_ram(on);
        g_applied_cmd = string("BRG_SPEC_RAM:") + (on ? "1" : "0");
    }
    else if (message.starts_with("BRG_SPEC_MB:")) {
        const double mb = std::stod(string(message.substr(12)));
        if (!is_finite_value(mb)) throw CommandRejected("size limit must be a number of MB");
        const double v = std::round(std::clamp(mb, tspec::MIN_MB, tspec::MAX_MB));
        tspec::set_max_mb(v);
        set_applied("BRG_SPEC_MB:", v, 0);
    }
    else if (message.starts_with("BRG_SPEC_RATE:")) {
        // (a bad value in the settings file - the replay -: the default, as BRG_AUD_KBPS)
        const string_view sv = message.substr(14);
        int v = 0;
        const auto r = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        if (sv.empty() || r.ec != std::errc() || r.ptr != sv.data() + sv.size() || !tspec::rate_ok(v)) {
            const string why = "Spectrum lines a second must be 1, 2, 5, 10 or 20.";
            if (!g_replaying_settings.load()) throw CommandRejected(why);
            cerr << "Settings: brg_spec_rate is not valid, using " << tspec::DEFAULT_RATE << ". " << why << endl;
            v = tspec::DEFAULT_RATE;
        }
        tspec::set_rate(v);
        set_applied("BRG_SPEC_RATE:", v, 0);
    }
    else if (message == "BRG_SPEC_DELETE") {
        if (!tspec::delete_all()) throw CommandRejected("not while a playback runs");
        brec::data_changed();
    }
    else if (message.starts_with("BRG_AUD_Q:") || message.starts_with("BRG_AUD_ENV:")) {
        // (a page's own question, answered on its socket - websocket_server.cpp; from elsewhere: nothing)
    }
    else if (message == "GET_DECODER_LOG") {
        broadcast(declog::status_message());   // a page opening (Setup Settings → Decoder Logging)
    }
    else if (message == "INCIDENTS_CLEAR") {
        incidents::clear();
        MessageBuilders::request_map_full();
        broadcast(MessageBuilders::build_incidents_message(true));
    }
    else if (message == "GET_INCIDENTS") {
        // a page connecting: the incidents for the decoder tabs
        broadcast(MessageBuilders::build_incidents_message(true));
    }
    else if (message.starts_with("GET_MAP")) {
        // A page opened the 🗺 Map: the next map push carries every point
        MessageBuilders::request_map_full();
    }
    // 📻 Saved frequencies + the map markers (their locations; saved_freqs.cpp):
    // every change goes to every browser as the whole list
    else if (message.starts_with("SF_SET:") || message.starts_with("SF_LOC_SET:") ||
             message.starts_with("SF_CAT_SET:")) {
        const size_t colon = message.find(':');
        const string json(message.substr(colon + 1));
        string id, err;
        const bool ok = message.starts_with("SF_SET:")       ? savedfreq::set_freq(json, &id, &err)
                        : message.starts_with("SF_LOC_SET:") ? savedfreq::set_location(json, &id, &err)
                                                             : savedfreq::set_category(json, &id, &err);
        broadcast(savedfreq::message_json(ok ? "" : err, id));
        if (!ok) throw CommandRejected(err);
    }
    else if (message.starts_with("SF_DEL:")) {
        savedfreq::remove_freq(string(message.substr(7)));
        broadcast(savedfreq::message_json());
    }
    else if (message.starts_with("SF_LOC_DEL:")) {
        savedfreq::remove_location(string(message.substr(11)));
        broadcast(savedfreq::message_json());
    }
    else if (message.starts_with("SF_CAT_DEL:")) {
        savedfreq::remove_category(string(message.substr(11)));
        broadcast(savedfreq::message_json());
    }
    else if (message == "GET_SF") {
        broadcast(savedfreq::message_json());   // a page connecting
    }
    else if (message.starts_with("SF_SCAN:")) {
        // what the scan takes: frequencies / categories ticked (saved_freqs.hpp)
        string err;
        const bool ok = savedfreq::set_scan(string(message.substr(8)), &err);
        broadcast(savedfreq::message_json(ok ? "" : err, "sfscan"));
        if (!ok) throw CommandRejected(err);
    }
    // 📻 Saved-frequency scan (sf_scanner.hpp): every change answered to every
    // page with its status; refusals carry "err" (the page that asked shows it)
    else if (message.starts_with("SFSCAN_START")) {
        const int vfo = message.size() > 13 ? parse_int(message, 13) : -1;
        string why = scanner_manager.isRunning()       ? "stop the discrete scanner first"
                     : continuous_scanner.isRunning()  ? "stop the continuous scanner first"
                                                       : "";
        if (why.empty()) {
            sfscan::set_on_stop(persist_after_sf_scan);
            why = sfscan::start(vfo);
        }
        if (!why.empty()) {
            string st = sfscan::status_json();
            st.insert(st.size() - 2, ",\"err\":\"" + json_escape(why) + "\"");
            broadcast(st);
            throw CommandRejected(why);
        }
        broadcast(sfscan::status_json());
    }
    else if (message == "SFSCAN_STOP") {
        if (!sfscan::stop("")) broadcast(sfscan::status_json());   // (a stop tells the pages itself)
    }
    else if (message == "SFSCAN_SKIP") {
        sfscan::skip();
    }
    else if (message.starts_with("SFSCAN_HOLD:")) {
        sfscan::hold(parse_bool(message.substr(12)));
        broadcast(sfscan::status_json());
    }
    // Wideband board / host telemetry logs (wb_board.cpp): on/off, seconds
    // between rows, days plain (Keep), then days gzipped (Then compressed; a
    // change of either runs the retention pass). The values in force ride
    // system_status (wb_telemetry.logging, hw.logging), so every browser shows
    // them; the value as clamped is what is saved and echoed (set_applied)
    else if (message.starts_with("WB_LOG_ENABLE:") || message.starts_with("WB_LOG_PERIOD:") ||
             message.starts_with("WB_LOG_KEEP:") || message.starts_with("WB_LOG_ZIP:")) {
        const size_t colon = message.find(':');
        const double v = parse_double(message, colon + 1);
        if (!std::isfinite(v)) throw CommandRejected("a number is required");
        const string_view prefix = message.substr(0, colon + 1);
        double applied;
        if (message.starts_with("WB_LOG_ENABLE:")) {
            wb_board_set_log_enabled(v != 0);
            applied = v != 0 ? 1 : 0;
        } else if (message.starts_with("WB_LOG_PERIOD:")) {
            applied = wb_board_set_log_period(static_cast<int>(std::clamp(v, 1.0, 3600.0)));
        } else if (message.starts_with("WB_LOG_KEEP:")) {
            applied = wb_board_set_log_keep_days(static_cast<int>(std::clamp(v, 1.0, 365.0)));
        } else {
            applied = wb_board_set_log_zip_days(static_cast<int>(std::clamp(v, 0.0, 3650.0)));
        }
        set_applied(prefix, applied, 0);
        cout << "Wideband board / host log: " << *g_applied_cmd << endl;
    }
    // WB_LOG_RETENTION:<keep>,<then compressed> - the page's two selects as ONE change (one pass on
    // the final pair; a page that has it sends both whenever either changes). Saved as the two
    // settings above (the replay uses those), clamped like them; the clamped pair is echoed.
    // WB_LOG_KEEP / WB_LOG_ZIP stay for older pages, the replay and scripts
    else if (message.starts_with("WB_LOG_RETENTION:")) {
        const string_view v = message.substr(17);
        const size_t comma = v.find(',');
        if (comma == string_view::npos) throw CommandRejected("format: WB_LOG_RETENTION:<keep days>,<then compressed days>");
        const double k = parse_double(v.substr(0, comma), 0), z = parse_double(v, comma + 1);
        int keep = 0, zip = 0;
        wb_board_set_log_retention(static_cast<int>(std::clamp(k, 1.0, 365.0)), static_cast<int>(std::clamp(z, 0.0, 3650.0)), &keep, &zip);
        if (!g_replaying_settings.load() && !sfscan::dispatching()) {
            SettingsStore::record("WB_LOG_KEEP:" + to_string(keep));
            SettingsStore::record("WB_LOG_ZIP:" + to_string(zip));
        }
        g_applied_cmd = "WB_LOG_RETENTION:" + to_string(keep) + "," + to_string(zip);
        cout << "Wideband board / host log: " << *g_applied_cmd << endl;
    }
    else if (message.starts_with("SFSCAN_SQUELCH:") || message.starts_with("SFSCAN_DWELL:") ||
             message.starts_with("SFSCAN_HANG:") || message.starts_with("SFSCAN_MAX:") ||
             message.starts_with("SFSCAN_MULTI:")) {
        const size_t colon = message.find(':');
        string key(message.substr(7, colon - 7));
        for (auto& ch : key) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
        string applied;
        const string why = sfscan::set(key, parse_double(message, colon + 1), &applied);
        if (!why.empty()) throw CommandRejected(why);
        if (!g_replaying_settings.load()) SettingsStore::record(applied);
        broadcast(sfscan::status_json());
    }
    else if (message == "GET_SFSCAN") {
        broadcast(sfscan::status_json());   // a page connecting
    }
    // Trunk following (trunk_follow.hpp, docs/dev/trunk-following.md): every
    // command answered with {"trunk":...} to every page, a refusal also with
    // {"trunk_error":...}; its settings saved here (TRUNK_ is a query command)
    else if (message.starts_with("TRUNK_") || message == "GET_TRUNK" || message == "GET_TRUNK_CC" || message.starts_with("GET_TRUNK_SYS:")) {
        string err, persist;
        if (!trunk::handle_command(string(message), &err, &persist)) throw CommandRejected("unknown trunk command");
        if (!err.empty()) throw CommandRejected(err);
        if (!persist.empty() && !g_replaying_settings.load()) SettingsStore::record(persist);
    }
    // ✈ Array calibration from ADS-B aircraft (array_cal.hpp; array_cal.json, not
    // the settings file). Collecting is not remembered across restarts (the
    // packets aren't either)
    else if (message.starts_with("ARRAY_CAL_COLLECT:")) {
        array_cal::set_collect(message.substr(18) == "1");
        broadcast(array_cal::status_message());
    }
    else if (message == "ARRAY_CAL_RESET") {
        array_cal::reset_samples();
        broadcast(array_cal::status_message());
    }
    else if (message == "ARRAY_CAL_APPLY") {
        string err;
        if (!array_cal::apply(&err)) throw CommandRejected(err);
        broadcast(array_cal::status_message());
    }
    else if (message.starts_with("ARRAY_CAL_USE:")) {
        array_cal::set_use(message.substr(14) == "1");
        broadcast(array_cal::status_message());
    }
    else if (message.starts_with("ARRAY_CAL_ROTATION:")) {
        array_cal::set_rotation(message.substr(19) == "1");
        broadcast(array_cal::status_message());
    }
    else if (message == "ARRAY_CAL_REMOVE") {
        array_cal::remove();
        broadcast(array_cal::status_message());
    }
    else if (message == "GET_ARRAY_CAL") {
        broadcast(array_cal::status_message());   // a page connecting
    }
    else if (message.starts_with("CW_PITCH:") || message.starts_with("CW_WIDTH:")) {
        // CW demod: the BFO pitch (the carrier heard as this tone) and the
        // audio filter's width, Hz - for every CW VFO (persisted, replayed);
        // a CW demodulator rebuilds with its next block
        const bool pitch = message.starts_with("CW_PITCH:");
        const string v = string(message.substr(9));
        char* end = nullptr;
        const double hz = std::strtod(v.c_str(), &end);
        if (v.empty() || end == v.c_str() || *end || !std::isfinite(hz))
            throw CommandRejected(pitch ? "format: CW_PITCH:<Hz 300-1500>" : "format: CW_WIDTH:<Hz 100-2000>");
        const double c = pitch ? std::clamp(hz, 300.0, 1500.0) : std::clamp(hz, 100.0, 2000.0);
        const long r = std::lround(c);
        if (pitch) FMDemodulatorRobust::set_cw(static_cast<float>(r), FMDemodulatorRobust::cw_width());
        else FMDemodulatorRobust::set_cw(FMDemodulatorRobust::cw_pitch(), static_cast<float>(r));
        set_applied(pitch ? "CW_PITCH:" : "CW_WIDTH:", static_cast<double>(r), 0);
    }
    else if (message.starts_with("LOAD_SAVE:")) {
        // Load saving on / off (load_guard.hpp; persisted, replayed); its state is in system_status.load
        const string_view v = message.substr(10);
        if (v != "0" && v != "1") throw CommandRejected("format: LOAD_SAVE:0|1");
        loadguard::set_enabled(v == "1");
    }
    else if (message.starts_with("BIN_DOA:")) {
        // 🎨 Bearing spectrum on / off (bin_doa.hpp; persisted, replayed);
        // its state goes out as {"bin_doa":...}
        const string_view v = message.substr(8);
        if (v != "0" && v != "1") throw CommandRejected("format: BIN_DOA:0|1");
        bin_doa::set_enabled(v == "1");
    }
    else if (message.starts_with("EDU_DOA:")) {
        // Educational mode on / off (edu_doa.hpp; persisted, replayed): every
        // VFO's MUSIC also computes Bartlett / Capon / MEM from the same
        // covariance, sent as the type 3 frame's trailer. Display only - nothing
        // operational reads them. Switching it off returns heimdall to automatic
        // calibration when the Calibration lab left it manual (not in a playback)
        const string_view v = message.substr(8);
        if (v != "0" && v != "1") throw CommandRejected("format: EDU_DOA:0|1");
        const bool was = doa_educational.exchange(v == "1", std::memory_order_relaxed);
        educal::educational_changed();
        if (was && v == "0") educal::leave_educational();
        if (v == "0") {   // the offsets, the simulated source end with the mode
            edu_offset_command("off");
            broadcast(edu_offset_message());
        }
    }
    else if (edustats::is_command(message)) {
        // Educational mode's receiver statistics, for the next 10 s (edu_stats_service.hpp)
        try { edustats::handle_command(message); } catch (const std::invalid_argument& e) { throw CommandRejected(e.what()); }
    }
    else if (message.starts_with("EDU_SMOOTH:")) {
        // Educational mode's ULA spatial smoothing (subarray size L, 0 = off; persisted, replayed):
        // the Bartlett / Capon / MEM / MUSIC curves and ESPRIT / Root-MUSIC from the smoothed R
        const int L = parse_int(message, 11);
        if (L != 0 && (L < 2 || L > DOA_NUM_ELEMENTS)) throw CommandRejected("format: EDU_SMOOTH:0|2..8");
        forEachMusicProcessor([&](auto* mp) { mp->setEduSmoothing(L); });
    }
    else if (message.starts_with("EDU_OFFSET:")) {
        // Educational mode's simulated signal / phase errors / gain correction (not persisted, not
        // replayed: the pages get {"edu_offset"}); display only, the frames are marked synthetic
        if (!doa_educational.load(std::memory_order_relaxed) && message.substr(11) != "off")
            throw CommandRejected("EDU_OFFSET: only in Educational mode");
        edu_offset_command(message.substr(11));
        broadcast(edu_offset_message());
    }
    else if (message.starts_with("SIGCLASS:")) {
        // Signal ID on / off (sigclass_service.hpp; persisted, replayed);
        // its state goes out as {"sigclass":...}. Read-only: nothing reaches
        // heimdall, so it is allowed during a playback (sandboxed setting)
        const string_view v = message.substr(9);
        if (v != "0" && v != "1") throw CommandRejected("format: SIGCLASS:0|1");
        sigsvc::set_enabled(v == "1");
    }
    else if (message.starts_with("DIGITAL_CLEAR:")) {
        int id = parse_int(message, 14);
        auto inst = decimator_manager.getDecimator(id);
        auto dd = inst ? inst->getDigital() : nullptr;
        if (!dd) throw CommandRejected("no decoder on that decimator");
        dd->report().clear_all();
        dd->report().event("", "Log cleared", 0.0);
        broadcast(MessageBuilders::build_digital_message(id, true));
    }
    // --- AI assistant + decoder plugins (ai_manager.hpp). Errors go back
    // as {"ai_error":...} so the panel can show them ---
    else if (message.starts_with("AI_") || message.starts_with("PLUGIN")) {
        handle_ai_command(message);
    }
    else if (message.starts_with("GET_DECIMATOR_INFO")) {
        // Send current decimator configuration to UI
        broadcast(MessageBuilders::build_decimator_info_message());
    }
    else if (message.starts_with("DECIMATORS:")) {
        // Persisted-settings replay: rebuild the whole VFO setup in one shot.
        if (!apply_decimator_snapshot(string(message.substr(11)))) {
            throw CommandRejected("malformed decimator snapshot");  // keep the saved one
        }
        handle_message_impl("GET_DECIMATOR_INFO");  // push restored state to browsers
    }
    else if (message.starts_with("SWEEP_RANGE:") || message.starts_with("SWEEP_TUNERS:") ||
             message.starts_with("SWEEP_RES:") || message.starts_with("SWEEP_DWELL:") || message.starts_with("SWEEP_RUN:")) {
        // Sweep mode's settings (sweep.hpp, docs/dev/sweep-mode.md): each is
        // answered by the sweep message to every page (no echo); all but
        // SWEEP_RUN saved; heimdall gets the plan when it changed in sweep
        // mode (the settings replay leaves that to OPERATING_MODE:sweep)
        const size_t c = message.find(':');
        const string key(message.substr(0, c + 1)), val(message.substr(c + 1));
        string applied;
        try {
            if (key == "SWEEP_RANGE:") {
                const size_t c2 = val.find(':');
                if (c2 == string::npos) throw std::invalid_argument("format: SWEEP_RANGE:<start MHz>:<stop MHz>");
                size_t u1 = 0, u2 = 0;
                const string a = val.substr(0, c2), b = val.substr(c2 + 1);
                const double lo = stod(a, &u1), hi = stod(b, &u2);
                require_whole(a, u1);
                require_whole(b, u2);
                applied = sweep::set_range(lo, hi);
            } else if (key == "SWEEP_TUNERS:") {
                applied = sweep::set_tuners(val);
            } else if (key == "SWEEP_RES:") {
                applied = sweep::set_res(val);
            } else if (key == "SWEEP_DWELL:") {
                applied = sweep::set_dwell(parse_double(message, key.size()));
            } else {
                if (val != "1" && val != "0" && val != "true" && val != "false")
                    throw std::invalid_argument("SWEEP_RUN takes 1 or 0");
                const bool on = parse_bool(val);
                sweep::set_running(on);
                if (sweep_mode_enabled.load()) sigsvc::on_sweep_run(on);   // (a pause: Signal ID's hold request goes first)
                if (sweep_mode_enabled.load())
                    send_control_command(string("{\"command\":\"set_sweep\",\"run\":") + (on ? "true" : "false") + "}");
            }
        } catch (const std::invalid_argument& e) {
            throw CommandRejected(e.what());
        } catch (const std::out_of_range&) {
            throw CommandRejected("number out of range");
        }
        if (!applied.empty()) {
            g_applied_cmd = applied;
            if (!g_replaying_settings.load() && !sfscan::dispatching()) SettingsStore::record(applied);
            if (sweep_mode_enabled.load() && !g_replaying_settings.load() && sweep::take_plan_changed())
                send_sweep_plan_now();
        }
        broadcast(sweep::state_json());
    }
    else if (message.starts_with("WIDEBAND_MODE:")) {
        // Old form of OPERATING_MODE (older pages / scripts): off only leaves
        // the wideband scan
        bool enable = parse_bool(message.substr(14));
        if (!enable && !wideband_mode_enabled.load()) return;
        const char* cmd = enable ? "OPERATING_MODE:wideband" : "OPERATING_MODE:coherent";
        handle_message_impl(cmd);
        if (!g_replaying_settings.load()) SettingsStore::record(cmd);
    }
    else if (message.starts_with("OPERATING_MODE:")) {
        // Top-bar Mode selector: coherent | wideband | independent
        string m(message.substr(15));
        for (auto& c : m) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        const int mode = m == "coherent" ? 0 : m == "wideband" ? 1 : m == "independent" ? 2 : m == "sweep" ? 3 : -1;
        if (mode < 0) throw CommandRejected("mode must be coherent, wideband, independent or sweep");
        // The Wideband (downconverter) variant parks every tuner at the IF:
        // heimdall refuses both non-coherent modes
        if (mode != 0 && wb_variant_enabled.load(std::memory_order_relaxed)) {
            broadcast(build_operating_mode_json());
            throw CommandRejected("only coherent mode exists on the KrakenSDR Wideband variant");
        }
        // Generic RTL-SDRs (no KrakenSDR): heimdall refuses coherent mode (and
        // the wideband scan with one tuner) - nothing changes here either, so
        // the client never disagrees with it. The pages resync; the error is
        // shown unless it is the settings replay (a KrakenSDR session's saved
        // coherent mode, refused quietly on every start)
        if (const string why = generic_mode_refusal(mode); !why.empty()) {
            broadcast(build_operating_mode_json(g_replaying_settings.load() ? string() : why));
            throw CommandRejected(why);
        }
        // The discrete scanner needs wideband mode; the continuous one coherent
        if (mode != 1 && scanner_manager.isRunning()) {
            cout << "Leaving wideband mode: stopping the discrete scanner" << endl;
            scanner_manager.stop();
        }
        if (mode != 0 && continuous_scanner.isRunning()) {
            cout << "Leaving coherent mode: stopping the continuous scanner" << endl;
            continuous_scanner.stop();
        }
        if (mode != operating_mode_index() && sfscan::running()) sfscan::stop(string("the mode changed to ") + mode_name(mode));
        const bool was_coherent = operating_mode_index() == 0;
        const bool was_sweep = operating_mode_index() == 3;
        if (mode == 3) {
            // a recording ends: IQ takes a fixed band, audio has nothing to demodulate
            // (the assistant's capture ends at the first hop by itself)
            if (rec::writing()) handle_websocket_message("RECORDER_STOP");
            // entering runs; the plan goes first (heimdall starts hopping with it)
            sweep::set_running(true);
            send_sweep_plan_now();
            {
                std::lock_guard<std::mutex> lk(g_sweep_reason_mu);
                g_sweep_reason.clear();
            }
            g_sweep_refused.store(false);
            g_sweep_asked_ms.store(playback::active() ? 0 : steady_ms_now(), std::memory_order_relaxed);
        } else {
            g_sweep_asked_ms.store(0, std::memory_order_relaxed);
        }
        // Signal ID in sweep mode: a standing set_sweep_look is cancelled while heimdall still sweeps,
        // and nothing more is asked once the mode command is on its way (R1)
        sigsvc::before_mode_command(mode);
        ControlHandler::apply_operating_mode_state(mode);   // parks / restores DoA, tells browsers
        send_control_command(string("{\"set_operating_mode\":{\"mode\":\"") + mode_name(mode) + "\"}}");
        if (mode == 3) sweep::take_plan_changed();   // (sent just above)
        // Out of sweep mode into coherent / wideband scan: heimdall goes back to
        // ITS frequency - the client's (a FREQ replayed meanwhile) goes after it
        if (was_sweep && (mode == 0 || mode == 1)) {
            if (const uint64_t hz = requested_freq_hz.load()) {
                ChannelManager::set_frequency(static_cast<float>(hz), active_channel.load(std::memory_order_relaxed));
                send_control_command("{\"set_frequency\":{\"frequency\":" + to_string(hz) + ",\"channel\":" +
                                     to_string(active_channel.load()) + "}}");
            }
        }
        // Saved here: OPERATING_MODE is not echoed to browsers (is_query_command,
        // they get the operating_mode message), and that path is also what saves
        // a command - the mode was never remembered, so every cold start put
        // heimdall (which restored it) back to the saved default
        if (!g_replaying_settings.load()) SettingsStore::record(string("OPERATING_MODE:") + mode_name(mode));
        // Entering independent from coherent: tuners without a saved tuning
        // start where the array was (so the saved set is complete)
        if (mode == 2 && (was_coherent || was_sweep)) {
            // (the centre asked for: from coherent the stream's header may
            // still be a control-channel search step / an excursion's centre;
            // from sweep mode it is where the array was before it - the
            // sweep's hops aren't anyone's tuning)
            const uint64_t req = requested_freq_hz.load();
            const double f0 = req ? static_cast<double>(req) : static_cast<double>(tuner_frequencies[0].load());
            for (int ch = 0; ch < MAX_CHANNELS; ch++)
                if (indep_tuner_freq_hz[ch].load() <= 0 && f0 > 0) indep_tuner_freq_hz[ch] = f0;
            if (!g_replaying_settings.load()) SettingsStore::record("TUNERS:" + tuners_string());
        }
        // Independent: the tuners come back where the user left them
        if (mode == 2)
            for (int ch = 0; ch < min(active_num_elements.load(), MAX_CHANNELS); ch++) send_independent_tuner(ch);
        broadcast(build_operating_mode_json());   // also when unchanged (a refused page resyncs)
        cout << "Operating mode " << mode_name(mode) << endl;
    }
    else if (message.starts_with("TUNER_FREQ:") || message.starts_with("TUNER_GAIN:")) {
        // Independent mode, one tuner: TUNER_FREQ:ch:mhz | TUNER_GAIN:ch:db (negative = auto)
        const bool is_freq = message[6] == 'F';
        string p(message.substr(11));
        size_t c = p.find(':');
        if (c == string::npos) throw CommandRejected("format: TUNER_FREQ:ch:mhz / TUNER_GAIN:ch:db");
        const int ch = parse_int(p.substr(0, c), 0);
        const double v = parse_double(p.substr(c + 1), 0);
        if (sweep_mode_enabled.load()) throw CommandRejected(SWEEP_REFUSAL);
        if (!independent_mode_enabled.load()) throw CommandRejected("only in independent mode");
        if (ch < 0 || ch >= min(active_num_elements.load(), MAX_CHANNELS)) throw CommandRejected("no such tuner");
        if (is_freq) {
            if (!(v * 1e6 >= RTL_TUNER_MIN_HZ && v * 1e6 <= RTL_TUNER_MAX_HZ))
                throw CommandRejected("outside the tuner range (24-1766 MHz)");
            if (sfscan::uses_tuner(ch) && !sfscan::dispatching() && !trunk::dispatching())
                sfscan::stop("tuner " + to_string(ch) + " was retuned by hand");
            const double hz = static_cast<double>(llround(v * 1e6));
            indep_tuner_freq_hz[ch] = hz;
            ChannelManager::set_frequency(static_cast<float>(hz), ch);
            send_control_command("{\"set_independent_tuner\":{\"channel\":" + to_string(ch) +
                                 ",\"frequency\":" + to_string(static_cast<long long>(hz)) + "}}");
        } else {
            if (v > 50.0f) throw CommandRejected("gain must be 0-50 dB (or negative for auto)");
            const float g = v < 0.0 ? -1.0f : static_cast<float>(std::round(v * 10.0) / 10.0);
            indep_tuner_gain_db[ch] = g;
            ostringstream o;
            o << "{\"set_independent_tuner\":{\"channel\":" << ch << ",\"gain\":" << g << "}}";
            send_control_command(o.str());
        }
        // (the trunk manager's voice tuners: not the user's tuning - not saved)
        if (!sfscan::dispatching() && !trunk::dispatching()) SettingsStore::record("TUNERS:" + tuners_string());
        broadcast(build_operating_mode_json());
    }
    else if (message.starts_with("TUNERS:")) {
        // Persisted independent-mode tuning (replay): f/g,f/g,... Applied to
        // heimdall when independent mode is (or becomes) active
        stringstream list{string(message.substr(7))};
        string tok;
        for (int i = 0; i < MAX_CHANNELS && getline(list, tok, ','); i++) {
            size_t sl = tok.find('/');
            if (sl == string::npos) continue;
            try {
                const double f = stod(tok.substr(0, sl));
                const float g = stof(tok.substr(sl + 1));
                indep_tuner_freq_hz[i] = (f >= RTL_TUNER_MIN_HZ && f <= RTL_TUNER_MAX_HZ) ? f : 0.0;
                indep_tuner_gain_db[i] = (g == -999.0f || g == -1.0f || (g >= 0.0f && g <= 50.0f)) ? g : -999.0f;
            } catch (const exception&) {}
        }
        if (independent_mode_enabled.load())
            for (int ch = 0; ch < min(active_num_elements.load(), MAX_CHANNELS); ch++) send_independent_tuner(ch);
        broadcast(build_operating_mode_json());
    }
    else if (message.starts_with("WIDEBAND_BASE_FREQ:")) {
        float freq_mhz = parse_float(message, 19);
        if (!(freq_mhz * 1e6 >= RTL_TUNER_MIN_HZ && freq_mhz * 1e6 <= RTL_TUNER_MAX_HZ)) {
            throw CommandRejected("outside the tuner range (24-1766 MHz)");
        }
        const uint64_t base_freq_hz = static_cast<uint64_t>(llround(freq_mhz * 1e6));
        if (sweep_mode_enabled.load(std::memory_order_relaxed)) throw CommandRejected(SWEEP_REFUSAL);

        // Send command to Heimdall server
        stringstream json;
        json << "{\"set_wideband_frequencies\":{\"base_frequency\":" << base_freq_hz << "}}";
        send_control_command(json.str());

        cout << "Wideband base frequency set to " << freq_mhz << " MHz" << endl;
    }
    // Discrete Scanner Commands
    else if (message.starts_with("SCANNER_LOAD_CONFIG:")) {
        // Load scanner configuration from JSON
        string config_json = string(message.substr(20));
        if (scanner_manager.loadConfig(config_json)) {
            cout << "Scanner configuration loaded successfully" << endl;
            broadcast("{\"scanner_config_loaded\":true}");
        } else {
            cerr << "Failed to load scanner configuration" << endl;
            broadcast("{\"scanner_config_loaded\":false}");
        }
    }
    else if (message.starts_with("SCANNER_GET_CONFIG")) {
        string config_json = scanner_manager.getConfigJson();
        stringstream response;
        response << "{\"scanner_config\":" << config_json << "}";
        broadcast(response.str());
    }
    else if (message.starts_with("SCANNER_START")) {
        // Start discrete scanner. Not alongside the continuous scanner: both
        // retune the array and drive the VFOs, and fought over them.
        if (continuous_scanner.isRunning() || sfscan::running()) {
            broadcast("{\"scanner_stopped\":true}");  // resets the browser's Start button
            throw CommandRejected(sfscan::running() ? "stop the saved-frequency scan first" : "stop the continuous scanner first");
        }
        if (sweep_mode_enabled.load()) {
            broadcast("{\"scanner_stopped\":true}");
            throw CommandRejected("not in sweep mode - the discrete scanner runs in wideband scan mode");
        }
        // it locks onto a signal by switching to coherent mode (DoA)
        if (const string why = generic_mode_refusal(0); !why.empty()) {
            broadcast("{\"scanner_stopped\":true}");
            throw CommandRejected("the discrete scanner locks in coherent mode: " + why);
        }
        if (!scanner_manager.start()) {
            // The browser switched its button to "running" already: tell
            // every browser the REAL state (start also fails when a scan is
            // already running - "stopped" then would be wrong)
            broadcast(scanner_manager.isRunning() ? "{\"scanner_started\":true}" : "{\"scanner_stopped\":true}");
            throw CommandRejected("discrete scanner did not start (no config / no enabled frequency / wideband mode off)");
        }
    }
    else if (message.starts_with("SCANNER_STOP")) {
        // Stop discrete scanner
        scanner_manager.stop();
    }
    else if (message.starts_with("SCANNER_NEXT")) {
        scanner_manager.next();
    }
    else if (message.starts_with("SCANNER_SET_SQUELCH:")) {
        scanner_manager.setSquelch(parse_float(message, 20));
    }
    else if (message.starts_with("SCANNER_SET_DWELL:")) {
        int dwell_ms = parse_int(message, 18);
        scanner_manager.setDwellTime(dwell_ms);
    }
    // Continuous Scanner Commands
    else if (message.starts_with("CONTINUOUS_SCANNER_START")) {
        if (sfscan::running()) {
            broadcast("{\"continuous_scanner\":{\"state\":\"stopped\",\"error\":\"stop the saved-frequency scan first\"}}");
            throw CommandRejected("stop the saved-frequency scan first");
        }
        if (scanner_manager.isRunning()) {
            broadcast("{\"continuous_scanner\":{\"state\":\"stopped\",\"error\":\"stop the discrete scanner first\"}}");
            throw CommandRejected("stop the discrete scanner first");
        }
        if (multi_tuner_mode()) {
            broadcast("{\"continuous_scanner\":{\"state\":\"stopped\",\"error\":\"the continuous scanner needs coherent mode\"}}");
            throw CommandRejected("the continuous scanner needs coherent mode");
        }
        continuous_scanner.start();
    }
    else if (message.starts_with("CONTINUOUS_SCANNER_STOP")) {
        continuous_scanner.stop();
    }
    else if (message.starts_with("CONTINUOUS_SCANNER_DWELL:")) {
        int dwell_ms = parse_int(message, 25);
        continuous_scanner.setDwellTime(dwell_ms);

        stringstream json;
        json << "{\"continuous_scanner\":{\"dwell_ms\":" << dwell_ms << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("CONTINUOUS_SCANNER_SQUELCH:")) {
        float squelch_db = parse_float(message, 27);
        continuous_scanner.setSquelchLevel(squelch_db);

        stringstream json;
        json << "{\"continuous_scanner\":{\"squelch_db\":" << squelch_db << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("CONTINUOUS_SCANNER_DECAY:")) {
        int decay_ms = parse_int(message, 25);
        continuous_scanner.setDecayTime(decay_ms);

        stringstream json;
        json << "{\"continuous_scanner\":{\"decay_ms\":" << decay_ms << "}}";
        broadcast(json.str());
    }
    else if (message.starts_with("CONTINUOUS_SCANNER_STATUS")) {
        broadcast(continuous_scanner.getStatusJson());
    }
    else if (message.starts_with("CONTINUOUS_SCANNER_SHOW_SQUELCH:")) {
        continuous_scanner.setShowSquelch(parse_bool(message.substr(32)));
    }
    else if (message.starts_with("CONTINUOUS_SCANNER_WIDEBAND_RANGE:")) {
        // Format: CONTINUOUS_SCANNER_WIDEBAND_RANGE:start_mhz:end_mhz
        string params = string(message.substr(34));
        size_t colon_pos = params.find(':');
        if (colon_pos != string::npos) {
            float start_mhz = stof_finite(params.substr(0, colon_pos));
            float end_mhz = stof_finite(params.substr(colon_pos + 1));
            // Reject (not stored, not echoed) anything that can't be a scan
            // range; buildBandPlan also caps the band count.
            if (!(start_mhz > 0.0f && end_mhz > start_mhz && end_mhz <= MAX_WIDEBAND_SCAN_MHZ)) {
                throw std::invalid_argument("wideband scan range out of bounds");
            }
            float start_hz = start_mhz * 1e6f;
            float end_hz = end_mhz * 1e6f;

            continuous_scanner.setWidebandScanRange(start_hz, end_hz);

            stringstream json;
            json << "{\"continuous_scanner\":{\"wideband_scan\":{"
                 << "\"start_mhz\":" << start_mhz
                 << ",\"end_mhz\":" << end_mhz << "}}}";
            broadcast(json.str());
        }
    }
    else if (message.starts_with("CONTINUOUS_SCANNER_WIDEBAND:")) {
        bool enable = parse_bool(message.substr(28));
        continuous_scanner.setWidebandScanEnabled(enable);

        stringstream json;
        json << "{\"continuous_scanner\":{\"wideband_scan\":{"
             << "\"enabled\":" << (enable ? "true" : "false") << "}}}";
        broadcast(json.str());
    }
    // FFT Settings
    else if (message.starts_with("FFT_SIZE:")) {
        int new_size = parse_int(message, 9);
        // Same rule FFTProcessor::resize enforces - but it only logs and
        // ignores, so the invalid value was still saved and echoed
        if (new_size < 1024 || new_size > 65536 || (new_size & (new_size - 1)) != 0) {
            throw CommandRejected("FFT size must be a power of 2 in 1024-65536");
        }
        int old_size = FFTProcessor::get_current_size();

        // Resize FFT
        FFTProcessor::resize(new_size);

        // Reset audio buffer to prevent corruption
        audio_mixer.reset();

        // Send acknowledgment to UI
        stringstream json;
        json << "{\"fft_settings\":{\"fft_size\":" << FFTProcessor::get_current_size() << "}}";
        broadcast(json.str());

        cout << "FFT size changed: " << old_size << " -> " << FFTProcessor::get_current_size() << endl;
    }
    else if (message.starts_with("SWEEP_GAINS:")) {
        // Sweep mode's gain by region (sweep.hpp, docs/dev/sweep-mode.md): the
        // whole table, validated; saved (heimdall's answer replaces it when it
        // applied other values - sweep::take_gains_save); every page gets the
        // sweep message (no echo); heimdall gets it at once in sweep mode, else
        // with the plan at the mode's entry (the replay leaves it to that too)
        string applied;
        try {
            applied = sweep::set_gains(string(message.substr(12)));
        } catch (const std::invalid_argument& e) {
            throw CommandRejected(e.what());
        } catch (const std::out_of_range&) {
            throw CommandRejected("number out of range");
        }
        g_applied_cmd = applied;
        if (!g_replaying_settings.load() && !sfscan::dispatching()) SettingsStore::record(applied);
        if (sweep_mode_enabled.load() && !g_replaying_settings.load()) send_sweep_gains_now();
        broadcast(sweep::state_json());
    }
    else if (message.starts_with("SWEEP_LEVELS:")) {
        // Sweep mode's levels with a gain table (sweep.hpp, docs/dev/sweep-mode.md):
        // noise | signal, else refused; saved; every page gets the sweep message (no
        // echo); nothing goes to heimdall - the stored sweep is redrawn at once
        string applied;
        try {
            applied = sweep::set_levels(string(message.substr(13)));
        } catch (const std::invalid_argument& e) {
            throw CommandRejected(e.what());
        }
        g_applied_cmd = applied;
        if (!g_replaying_settings.load() && !sfscan::dispatching()) SettingsStore::record(applied);
        broadcast(sweep::state_json());
    }
    else if (message.starts_with("SWEEP_AUTO_GAIN:")) {
        // Sweep mode's Auto gain was removed (2026-11-24; docs/dev/sweep-mode.md):
        // accepted and ignored for an older page in an open tab (SWEEP_ is in
        // is_query_command: not echoed, not saved)
    }
    else if (message.starts_with("FFT_DECIMATION:")) {
        // The "Downsampling" setting is gone: each page gets its plot's width
        // in points (spectrum views, FFT_VIEW). Accepted and ignored for old
        // pages / tools (is_query_command: not echoed either)
    }
    else if (message.starts_with("GET_FFT_SETTINGS")) {
        // Send current FFT settings to UI
        stringstream json;
        json << "{\"fft_settings\":{\"fft_size\":" << FFTProcessor::get_current_size() << "}}";
        broadcast(json.str());
    }
    // Squelch commands
    // Per-decimator squelch commands
    else if (message.starts_with("DEC_SQUELCH_ENABLE:")) {
        // Format: DEC_SQUELCH_ENABLE:id:0|1
        string params = string(message.substr(19));
        size_t colon_pos = params.find(':');
        if (colon_pos != string::npos) {
            int id = stoi(params.substr(0, colon_pos));
            bool enable = (params.substr(colon_pos + 1) == "1");
            if (decimator_manager.setSquelchEnabled(id, enable))
                record_decimator_snapshot();
        }
    }
    else if (message.starts_with("DEC_SQUELCH_LEVEL:")) {
        // Format: DEC_SQUELCH_LEVEL:id:level_db
        string params = string(message.substr(18));
        size_t colon_pos = params.find(':');
        if (colon_pos != string::npos) {
            int id = stoi(params.substr(0, colon_pos));
            float level = stof_finite(params.substr(colon_pos + 1));
            if (decimator_manager.setSquelchLevel(id, level))
                record_decimator_snapshot();
        }
    }
    else if (message.starts_with("DEC_SQUELCH_METHOD:")) {
        // Format: DEC_SQUELCH_METHOD:id:FFT|DIGITAL (the removed eigenvalue
        // methods EIGEN / EIGEN_AUTO from an older page -> FFT). Digital only
        // takes effect while the VFO's digital decoder is on
        string params = string(message.substr(19));
        size_t colon_pos = params.find(':');
        if (colon_pos != string::npos) {
            int id = stoi(params.substr(0, colon_pos));
            string method_str = params.substr(colon_pos + 1);
            int method = method_str == "DIGITAL" || method_str == "3" ? static_cast<int>(SquelchMethod::DIGITAL) : 0;
            if (decimator_manager.setSquelchMethod(id, method))
                record_decimator_snapshot();
            g_applied_cmd = string("DEC_SQUELCH_METHOD:") + to_string(id) + ":" + (method ? "DIGITAL" : "FFT");
        }
    }
    else if (message.starts_with("DEC_SQUELCH_EIGEN:")) {
        // the eigenvalue squelch was removed: an older page's threshold is ignored
    }
    else if (message.starts_with("EDGE_CLIP:")) {
        // Set edge clip percentage for FFT display.
        // Lower bound must stay above 0: edge_clip==0 would give the wideband
        // scanner a zero step (infinite band plan) and stitch_wideband_fft
        // zero usable bins.
        float edge_clip = std::clamp(parse_float(message, 10), 0.1f, 1.0f);
        set_applied("EDGE_CLIP:", edge_clip, 2);

        float old_clip = current_edge_clip.exchange(edge_clip);

        cout << "Edge clip changed: " << (old_clip * 100.0f) << "% -> " << (edge_clip * 100.0f) << "%" << endl;

        // Forward to server so wideband tuner spacing matches FFT stitching
        stringstream server_json;
        server_json << "{\"set_wideband_edge_clip\":{\"edge_clip\":" << edge_clip << "}}";
        send_control_command(server_json.str());
        // Browsers pick up the change from the EDGE_CLIP sync_cmd echo.
    }
    // --- Local DoA recording (the legacy commands; the rows are the bearing
    // history's, doa_logger.hpp) ---
    else if (message.starts_with("LOG_START")) {
        // (the session's rows are the store's: the recording is always on)
        bool ok = doa_logger.start();
        broadcast_recording_status();
        broadcast(build_log_list_json());  // new file appears in the list
        cout << "DoA logging start " << (ok ? "OK" : "FAILED") << endl;
    }
    else if (message.starts_with("LOG_STOP")) {
        doa_logger.stop();
        broadcast_recording_status();
        broadcast(build_log_list_json());  // final size reflected
    }
    else if (message.starts_with("LOG_INTERVAL:")) {
        // the recording gate's period (time mode; a data point every sec): 0.1-3600
        // s, 0.1 s steps (the sampler's 10 Hz). 0 or less: sent live, the fastest
        // (0.1); from the saved settings (the replay, RESET_SETTINGS) the 1 s
        // default - the file writes a damaged value out as 0. A value below 0.1 (an
        // older receiver's 0.001 in the file) is 0.1, above 3600 is 3600.
        double sec = static_cast<double>(parse_float(message, 13));
        if (!(sec > 0)) sec = g_replaying_settings.load() ? 1.0 : 0.1;
        sec = std::clamp(std::round(sec * 10.0) / 10.0, 0.1, 3600.0);
        doa_logger.setIntervalSeconds(sec);
        rdfmap::set_gate_s(sec);
        bhist::gate_changed();
        set_applied("LOG_INTERVAL:", sec, 1);
        cout << "DoA log interval set to " << sec << " s" << endl;
    }
    else if (message.starts_with("LOG_FORMAT:")) {
        string fmt = string(message.substr(11));  // "csv" | "sqlite"
        if (fmt != "csv" && fmt != "sqlite") throw CommandRejected("format must be csv or sqlite");
        doa_logger.setFormatString(fmt);
        cout << "DoA log format set to " << fmt << endl;
    }
    else if (message.starts_with("LOG_FILE:")) {
        doa_logger.setFilename(string(message.substr(9)));  // bare name only
    }
    else if (message.starts_with("LOG_LIST")) {
        brec::files_changed();   // (a saved recording's file deleted by hand: its recording stops naming it)
        broadcast(build_log_list_json());
    }
    else if (message.starts_with("LOG_DELETE:")) {
        string name = string(message.substr(11));
        // a session's or a file export's file, while written (fs_same_name: on
        // Windows "REC.csv" / "rec.csv." are the active rec.csv too)
        if (bhist::name_busy(name) || brec::append_busy(name)) {
            cout << "DoA log delete refused (recording in progress): " << name << endl;
        } else {
            bool ok = doa_delete_recording(name);
            cout << "DoA log delete '" << name << "': " << (ok ? "OK" : "not found") << endl;
            if (ok) brec::files_changed();   // (a saved recording's file: its recording stops naming it)
        }
        broadcast(build_log_list_json());
    }
}

void ControlHandler::handle_websocket_message(string_view message) {
    apply_command(message);
}

// Set only around a page's own command; apply_command takes it at once, so a
// command dispatched from inside that one (RESET_SETTINGS' defaults, the power
// sequence's RECORDER_STOP) doesn't count as the page's. thread_local: a
// dispatch on another thread (a rule break, but) can't see the loop's flag.
static thread_local bool g_from_page = false;

string ControlHandler::handle_page_message(string_view message) {
    g_from_page = true;
    string why = apply_command(message);
    g_from_page = false;
    return why;
}

string ControlHandler::apply_command(string_view message) {
    const bool from_page = std::exchange(g_from_page, false);
    // A malformed number in any command (stof/stoi throwing) must not
    // propagate into the uWS event loop, which would exit(1) the process.
    try {
        // ⏻ / ↻ (power.cpp): a page's buttons only - not persisted (not in
        // the settings schema), not echoed, never replayed
        if (power::is_command(message))
            return power::handle_command(message, from_page && !g_replaying_settings.load());
        // A Raspberry Pi's WiFi country (wifi_country.cpp): the same - the operating
        // system keeps it, not the settings file
        if (wificc::is_command(message))
            return wificc::handle_command(message, from_page && !g_replaying_settings.load());
        // ⬇ Update (updater.cpp): the same - a page's own socket only, not
        // persisted, not echoed (every page draws the update state)
        if (updater::is_command(message))
            return updater::handle_command(message, from_page && !g_replaying_settings.load());
        // Antenna bias tees (antenna_bias.cpp): the same - a page's own socket
        // only, not persisted, not echoed (the pages draw heimdall's status);
        // refused during a playback there
        if (antbias::is_command(message))
            return antbias::handle_command(message, from_page && !g_replaying_settings.load());
        // Educational mode's Calibration lab (edu_cal.cpp): heimdall's manual
        // calibration steps - a page's own socket only, not persisted, not
        // echoed (the pages draw {"edu_cal":...}); refused during a playback
        if (educal::is_command(message))
            return educal::handle_command(message, from_page && !g_replaying_settings.load());
        // Send IQ to KrakenRF (submit.cpp, docs/dev/send-iq.md): it sends a
        // recording out of the receiver - a page's own socket only, never the
        // replay, the AI assistant or a scanner; not persisted, not echoed (the
        // pages draw {"submit":...}); refused during a playback there
        if (submit::is_command(message))
            return submit::handle_command(message, from_page && !g_replaying_settings.load());
        // A decoder's secret entries (decoder_secrets.cpp, docs/dev/decoder-secrets.md:
        // private-channel keys): a page's own socket only, never the replay, the AI
        // assistant, a scanner or a test transmission; not persisted with the settings,
        // never echoed, never printed past the option and the operation; refused during
        // a playback there
        if (decsecret::is_command(message))
            return decsecret::handle_command(message, from_page && !g_replaying_settings.load());
        // Offline maps (offline_maps.cpp, docs/dev/offline-maps.md): OFFMAP_ADD /
        // _DEL / _RENAME from a page's own socket only - never the replay, the AI
        // assistant, a scanner; not persisted, not echoed (each answers with the
        // {"offline_maps":...} state and its ack); allowed during a playback (map
        // tiles are not signal data). GET_OFFMAP: from anyone
        if (offmap::is_command(message))
            return offmap::handle_command(message, from_page && !g_replaying_settings.load());
        // The location source Phone (mobile_pos.cpp, docs/dev/navigation.md section 12):
        // PHONE_FEED / PHONE_FIX / PHONE_HDG from a page's own socket only - never the replay, the
        // assistant, a scanner; not persisted, not echoed, never printed (a fix is a
        // position); answered by {"phone_pos":...}. GET_PHONE: from anyone
        if (mobilepos::is_command(message))
            return mobilepos::handle_command(message, from_page && !g_replaying_settings.load());
        // Road data for directions (roads_store.cpp, roads_fetch.cpp; docs/dev/navigation.md
        // rules S13, S22): ROADS_DEL, ROADS_CAT, ROADS_ASK, ROADS_GET from a page's own socket
        // only - never the replay, the AI assistant, a scanner; not persisted, not echoed
        // (answered with the {"roads":...} state and its ack; ROADS_CAT / ROADS_ASK to the
        // asking page alone); allowed during a playback. GET_ROADS: from anyone
        if (roads::is_command(message))
            return roads::handle_command(message, from_page && !g_replaying_settings.load());
        // Directions (nav_guide.cpp, docs/dev/navigation.md rule G1): NAV_GO / NAV_STOP
        // from a page's own socket only - never the replay, the AI assistant, a scanner;
        // never persisted, not echoed (answered with {"nav":...} and its ack); allowed
        // during a playback. GET_NAV: from anyone
        if (nav::is_command(message))
            return nav::handle_command(message, from_page && !g_replaying_settings.load());
        // a secret option set as an ordinary one (DIGITAL_OPT:<vfo>:<plugin>.<key>:<value>
        // - a value would be echoed, saved per VFO and copied into recordings):
        // refused, and nothing of the value printed
        if (decsecret::touches_secret(message)) {
            cout << "Rejected control message: '" << decsecret::log_form(message) << "' (a secret option: entered on the page only)" << endl;
            return "a secret option: entered in the decoder's panel only";
        }
        // HTTPS certificate scope (cert_status.cpp, docs/dev/https-certificate.md):
        // a page's own socket only - the scope decides what the CA can vouch
        // for on every device that installed it. Not in the settings
        // (cert_options is its store, read at the next start), refused during
        // a playback; the applied value is echoed (the pages draw the status)
        if (message.starts_with("CERT_SCOPE:")) {
            string applied;
            const string why = certstatus::set_scope(message.substr(11), from_page && !g_replaying_settings.load(), &applied);
            if (why.empty()) broadcast(make_sync_cmd_json(applied));
            return why;
        }
        // a new certificate authority at the next start (fine rule 29): the
        // same rules - every device must then install the new one
        if (message.starts_with("CERT_NEW_CA:")) {
            string applied;
            const string why = certstatus::set_new_ca(message.substr(12), from_page && !g_replaying_settings.load(), &applied);
            if (why.empty()) broadcast(make_sync_cmd_json(applied));
            return why;
        }
        // Debug playback (playback.hpp): its own commands, and what can't run
        // while a test transmission plays (told to every page)
        // (an excursion outside the span ends first; a control-channel search refuses the other scanners / a playback)
        if (const char* why = trunk::before_command(message)) {
            cout << "Rejected control message: '" << decsecret::log_form(message) << "' (" << why << ")" << endl;
            return why;
        }
        if (playback::handle_command(message)) return "";
        if (playback::active() && !playback::internal() && !g_replaying_settings.load()) {
            uint64_t f = 0;
            if (message.starts_with("FREQ:")) {
                const double mhz = parse_double(message, 5);
                if (mhz > 0 && mhz < 100000) f = static_cast<uint64_t>(llround(mhz * 1e6));
            }
            if (const char* why = playback::refuse(message, f)) {
                cout << "Rejected control message: '" << decsecret::log_form(message) << "' (" << why << ")" << endl;
                broadcast("{\"playback\":{\"notice\":\"" + json_escape(why) + "\"}}");
                return why;
            }
        }
        // UI:<KEY>:<value> - browser display settings (waterfall colormap
        // etc.) the backend doesn't interpret. Store the latest value per
        // key and relay to all browsers so their displays stay in sync.
        // Reset every persisted setting to its hardcoded default: write the
        // defaults to disk and apply them live (the browser reloads to pick up
        // the full default UI).
        if (message == "RESET_SETTINGS") {
            auto defaults = SettingsStore::reset_to_defaults();
            g_replaying_settings.store(true);
            for (const auto& cmd : defaults) handle_websocket_message(cmd);
            g_replaying_settings.store(false);
            sweep_plan_after_replay();
            return "";
        }

        if (message.starts_with("UI:")) {
            size_t value_sep = message.find(':', 3);
            if (value_sep == string_view::npos) return "malformed UI setting";
            // Only the display settings the page knows (the UI: entries of
            // the settings schema), with short values: every distinct key was
            // stored for replay, so a client inventing keys grew the store -
            // and every new browser's connect sync - without bound.
            if (!SettingsStore::is_known(message))
                throw CommandRejected("unknown UI setting");
            if (message.size() - value_sep - 1 > 64)
                throw CommandRejected("UI value too long");
            store_for_replay(message, value_sep);
            if (!g_replaying_settings.load()) SettingsStore::record(message);
            broadcast(make_sync_cmd_json(message));
            return "";
        }

        g_applied_cmd.reset();
        handle_message_impl(message);
        // The command as applied (see set_applied); the raw request otherwise
        const string applied = g_applied_cmd ? *g_applied_cmd : string(message);

        // Echo the applied command to all browsers for settings sync
        // (secrets redacted - see redact_for_sync)
        if (!is_query_command(message)) {
            const string sync_msg = redact_for_sync(applied);
            if (is_replayed_command(message)) {
                store_for_replay(sync_msg, sync_msg.find(':'));
            }
            // Persist remembered settings to disk (the schema decides which;
            // skipped while we are replaying the saved file ourselves).
            if (!g_replaying_settings.load() && !sfscan::dispatching() && !trunk::dispatching()) {
                SettingsStore::record(applied);
            }
            broadcast(make_sync_cmd_json(sync_msg));
        }
        // the Bearings status follows a command that changed it (after the echo above: a page knows its command was
        // taken, then what it did - bh_status_effect)
        if (const int fx = g_replaying_settings.load() ? 0 : bh_status_effect(message))
            WebSocketServer::bh_status_after_command(fx == 2);
    } catch (const CommandRejected& e) {
        // (decsecret::log_form: a command with a secret is never printed whole)
        cout << "Rejected control message: '" << decsecret::log_form(message)
             << "' (" << e.what() << ")" << endl;
        return e.what();
    } catch (const exception& e) {
        cerr << "Ignoring malformed control message: '"
             << decsecret::log_form(message) << "' (" << e.what() << ")" << endl;
        return string("malformed: ") + e.what();
    }
    return "";
}

void ControlHandler::send_control_command(const string& cmd) {
    DataReceiver::send_control_command(cmd);
}

void ControlHandler::apply_persisted_settings() {
    baud::settings_replay_begins();   // (a test hook of the bearing audio's sandbox: nothing without its variable)
    auto commands = SettingsStore::apply_commands();
    if (commands.empty()) {
        g_settings_replayed = true;
        stnident::settings_ready();
        declog::settings_restored();
        bhist::settings_restored();
        baud::settings_restored();
        tspec::settings_restored();
        wb_board_settings_restored();
        return;
    }
    cout << "Restoring " << commands.size() << " persisted setting(s)" << endl;
    g_replaying_settings.store(true);
    for (const auto& cmd : commands) {
        // Reuse the full command path: applies the setting, forwards tuner
        // changes to the server, and primes the browser-sync replay store.
        handle_websocket_message(cmd);
    }
    g_replaying_settings.store(false);
    g_settings_replayed = true;
    sweep_plan_after_replay();
    // the station identity to heimdall: from now on (and on every reconnect)
    stnident::settings_ready();
    // the decoder log's retention pass waited for the stored Keep / Then compressed days
    declog::settings_restored();
    wb_board_settings_restored();   // ... and the telemetry logs' (WB_LOG_KEEP / WB_LOG_ZIP)
    bhist::settings_restored();   // the tuning is known: the bearing history may store
    baud::settings_restored();    // ... and the bearing audio record (its gate)
    tspec::settings_restored();   // ... and the Timeline's spectrum
}