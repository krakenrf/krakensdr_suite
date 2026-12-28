#include "sweep.hpp"
#include "load_guard.hpp"
#include "networking/rtc_link.hpp"
#include "networking/gz_cache.hpp"
#include "networking/websocket_server.hpp"
#include "networking/net_stats.hpp"
#include "ai_mcp.hpp"
#include "playback.hpp"
#include "recorder.hpp"
#include "submit.hpp"
#include "offline_maps.hpp"
#include "roads_store.hpp"
#include "utils/json_escape.hpp"
#include "utils/host_check.hpp"
#include "utils/parse_num.hpp"
#include "globals.hpp"
#include "config.hpp"
#include "net_ports.hpp"
#include "control_handler.hpp"
#include "message_builders.hpp"
#include "decoder_log.hpp"
#include "wb_board.hpp"
#include "rdf_mapper.hpp"
#include "bearing_history.hpp"
#include "bearing_audio.hpp"
#include "timeline_spectrum.hpp"
#include "bearing_recs.hpp"
#include "array_cal.hpp"
#include "voice2text.hpp"
#include "scanner_manager.hpp"
#include "decimator_manager.hpp"
#include "digital/digital_decoder.hpp"
#include "channel_manager.hpp"
#include "networking/gpsd_client.hpp"
#include "station_info.hpp"
#include "mobile_pos.hpp"
#include "app_icons.hpp"
#include "signal_processing/fft_processor.hpp"
#include "signal_processing/bin_doa.hpp"
#include "doa_logger.hpp"
#include "utils/status_dashboard.hpp"
#include "utils/platform.hpp"
#include "utils/fs_compat.hpp"
#include "utils/tls_compat.hpp"
#include "trunk_follow.hpp"
#include "cert_status.hpp"
#include "settings_store.hpp"
#include <sys/stat.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <cmath>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <type_traits>
#include <iomanip>
#include <cstdlib>
#include <iterator>
#include <algorithm>
#include <thread>
#include <atomic>
#include <cstring>
#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <functional>
#include <atomic>
#include <memory>
#include <vector>

using namespace std;

namespace {

// Per-connection state stored by uWS for each WebSocket.
struct PerSocketData {
    bool authed = false;     // has this connection passed the AUTH gate?
    uint32_t sub_mask = 0;   // subscribed data streams (0 = unset; see SUB_*)
    // Spectrum views (FFT_VIEW:, FFT message type 7): once a page sends one,
    // it gets its own spectra - the window each display shows (its zoom) at
    // its own width - instead of the shared type 0 / 6 broadcast
    bool spec_views = false;
    struct SpecView {
        double lo_hz = 0, hi_hz = 0;   // from the display's centre; lo >= hi = whole band
        uint32_t bins = 0;             // points wanted (0 = the user's points per frame)
        uint32_t seq = 0;              // echoed in the frames
    };
    std::array<SpecView, 1 + MAX_CHANNELS> views{};  // 0 = main, 1 + ch = tuner ch
    double main_step_hz = 0;   // point spacing of its last main frame (beamformed overlays follow it)
    bool bin_doa = false;      // 🎨 BIN_DOA_VIEW:1 - it takes type 9 frames (bin_doa.hpp)
    bool rdf_png = false;      // 🗺 RDF_GRID_VIEW:png - its heat maps' rasters as PNG pictures (TOPIC_RDF_PNG)
    // Sweep mode (SWEEP_VIEW:, type 10 - sweep.hpp): the window this page
    // shows; a frame goes when the sweep's data, its pause or the view changed
    bool sweep_view = false;
    sweep::View sweep{};
    bool sweep_dirty = false;
    uint64_t sweep_version = 0;
    uint32_t sweep_completions = 0;
    int64_t sweep_line_ms = 0;    // when the last completed sweep's frame went out
    uint32_t sweep_overview = 0;   // SWEEP_OVERVIEW:<points> (0 = off): the whole range with each completed sweep
    // SWEEP_FULL:1 - the whole range at the sweep's own bins (type 11) with each
    // completed sweep, in parts paced by this socket's buffer, one set at a time
    bool net_stats = false;       // NET_STATS:1 - this connection's byte counters about once a second
    int64_t net_ms = 0;           // when they last went
    uint32_t sweep_full = 0;      // SWEEP_FULL:<n>: 0 off, 1 every bin, else at most n values (sweep::full_pool)
    bool full_snapshot = false;   // the store as it is, once (on SWEEP_FULL:1)
    uint32_t levels_gen = 0;      // sweep::levels_gen() this socket's set was made at (SWEEP_LEVELS: a snapshot)
    bool full_due = false;        // its flag-2 frame went this tick: a completed sweep's set
    std::shared_ptr<const sweep::FullSet> full;   // the set being sent
    bool full_z = false;          // SWEEP_FULL_Z:1 - this page inflates deflated parts (type 11 flag 8)
    size_t full_off = 0;
    uint32_t full_id = 0;
    uint8_t full_flags = 0;
    // WebRTC (RTC_OFFER:, rtc_link.hpp): the live streams over UDP. rtc_on = the page
    // said its channels are open (RTC_ON:); until then, and once the link is gone,
    // everything goes over this socket
    std::shared_ptr<rtclink::Link> rtc;
    uint32_t rtc_id = 0;          // the page's number of the attempt
    bool rtc_on = false;
    bool rtc_said = false;        // RTC_ON: came; the receiver's side may not have every channel yet
    uint64_t rtc_tx = 0, rtc_rx = 0;   // bytes of its earlier links (NET_STATS)
    uint64_t page_serial = 0;     // this socket's number (WebSocketServer::send_to_page): grows at every open, never reused
};

// Data-stream subscription bits (the heavy/optional streams).
constexpr uint32_t SUB_FFT   = 1u << 0;
constexpr uint32_t SUB_AUDIO = 1u << 1;
constexpr uint32_t SUB_DOA   = 1u << 2;
// Reconstructed decoder pictures (binary type 8). NOT part of SUB_ALL: a page
// opts in only while its decoder panel shows a video-capable plugin, so idle
// browsers never carry the (up to ~1 MB) frames.
constexpr uint32_t SUB_VIDEO = 1u << 3;
constexpr uint32_t SUB_ALL   = SUB_FFT | SUB_AUDIO | SUB_DOA;

// pub/sub topics. "ctl" carries control-plane traffic (sync_cmd echoes,
// scanner/doa state, system_status) and is ALWAYS subscribed so multi-client
// settings-sync stays correct. fft/audio/doa are selectable via SUBSCRIBE.
constexpr string_view TOPIC_CTL   = "ctl";
constexpr string_view TOPIC_FFT   = "fft";     // shared spectrum (types 0 / 6 / 4) - pages without views
constexpr string_view TOPIC_AUDIO = "audio";
constexpr string_view TOPIC_DOA   = "doa";
constexpr string_view TOPIC_VIDEO = "video";   // reconstructed decoder pictures (type 8), opt-in
// 🗺 the heat maps' messages (rdf_grid) in their two forms: every page on the
// control topic gets one of them - the u8 cells as base64 text (a page from
// before), or PNG pictures once it sends RDF_GRID_VIEW:png
constexpr string_view TOPIC_RDF_RAW = "rdf_raw";
constexpr string_view TOPIC_RDF_PNG = "rdf_png";

// Shared API token, loaded once. Empty => auth disabled (fail-open).
const string& auth_token() {
    static const string token = [] {
        if (const char* env = std::getenv("KRAKEN_API_TOKEN"); env && *env)
            return string(env);
        ifstream f(AUTH_TOKEN_FILE);
        if (f.good()) {
            string t((istreambuf_iterator<char>(f)), istreambuf_iterator<char>());
#ifdef _WIN32
            // Notepad's "UTF-8 with BOM" (the default of older builds): the
            // 3 bytes became part of the token, which then never matched
            if (t.compare(0, 3, "\xEF\xBB\xBF") == 0) t.erase(0, 3);
#endif
            while (!t.empty() && (t.back() == '\n' || t.back() == '\r' ||
                                  t.back() == ' '  || t.back() == '\t'))
                t.pop_back();
            return t;
        }
        return string();
    }();
    return token;
}

inline bool auth_required() { return !auth_token().empty(); }

// Same-origin + DNS-rebinding guard for the WebSocket upgrade, /recordings and
// the 8081 page. Browsers send Origin on every cross-site WebSocket handshake:
// without this, any web page the operator opened could drive the client when
// no API token is configured (the default). The Host must be a name this
// device is reached by (utils/host_check.hpp; KRAKEN_ALLOWED_HOSTS adds names),
// which also defeats DNS rebinding. A request with no Origin is not a browser
// cross-site request (native app, curl) and only needs the Host check.
bool request_allowed(uWS::HttpRequest* req) {
    const string_view host = req->getHeader("host");
    if (!host_allowed(host)) return false;
    const string_view origin = req->getHeader("origin");
    if (origin.empty()) return true;
    const size_t scheme_end = origin.find("://");
    if (scheme_end == string_view::npos) return false;
    const string_view origin_host = origin.substr(scheme_end + 3);
    return !host.empty() && origin_host.size() == host.size() &&
           std::equal(origin_host.begin(), origin_host.end(), host.begin(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
           });
}

// at most one line per 10 s: a page of another site can ask in a loop
void log_refused(uWS::HttpRequest* req) {
    static std::atomic<int64_t> next_log_ms{0};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now < next_log_ms.load(std::memory_order_relaxed)) return;
    next_log_ms.store(now + 10000, std::memory_order_relaxed);
    std::cerr << "[WS] Refused cross-origin / unknown-host request (Host: "
              << req->getHeader("host") << ", Origin: " << req->getHeader("origin")
              << ") - set KRAKEN_ALLOWED_HOSTS to allow a name" << std::endl;
}

template <typename Res>
void refuse_request(Res* res, uWS::HttpRequest* req) {
    log_refused(req);
    res->writeStatus("403 Forbidden")->end("request refused");
}

// a text message worth deflating (the test-signal catalogue is 180 KB, the plugin list 70: ~10 s of a 200 kbit/s link)
bool big_text(string_view m) { return m.size() >= 2048; }

constexpr int MAX_WS_CLIENTS = 32;

// --- Unauthenticated-connection limits (only with an API token configured) ---
// A socket that never sends AUTH: used to hold one of the 32 slots for good
// (browsers' automatic pongs satisfy idleTimeout), so 32 of them locked every
// browser out, and token guessing was unthrottled (one guess per connection,
// unlimited reconnects). All of this runs on the uWS loop thread only.
using ClientWS = uWS::WebSocket<true, true, PerSocketData>;
constexpr int MAX_PENDING_AUTH = 8;              // unauthenticated sockets at once
constexpr int64_t AUTH_DEADLINE_MS = 10000;      // ...each closed after this
constexpr int AUTH_MAX_FAILURES = 5;             // wrong tokens per IP...
constexpr int64_t AUTH_FAILURE_WINDOW_MS = 60000;  // ...per window, then refused
std::unordered_map<ClientWS*, int64_t> g_pending_auth;           // socket -> opened (steady ms)
std::unordered_set<ClientWS*> g_spec_sockets;  // sockets with spectrum views (uWS loop only)
std::unordered_set<ClientWS*> g_video_sockets;  // sockets subscribed to decoder video (uWS loop only)
std::unordered_set<ClientWS*> g_bin_doa_sockets;  // 🎨 sockets taking type 9 (uWS loop only)
std::unordered_set<ClientWS*> g_sweep_sockets;    // sockets with a sweep view, type 10 (uWS loop only)
std::unordered_map<uint64_t, ClientWS*> g_page_by_serial;
std::unordered_set<ClientWS*> g_rtc_sockets;      // sockets whose live streams go over WebRTC (uWS loop only)
std::unordered_map<std::string, std::pair<int, int64_t>> g_auth_failures;  // ip -> (count, window start)

// Bearing history's pages (bearing_history.hpp; uWS loop only): those that
// asked for a histogram / a lobe (the answer comes later from the history's
// thread - a serial, as a closed socket's address can come back for the next
// one) or watch a VFO's live waterfall (its frames after seq)
struct BhPage { uint64_t serial = 0; int live_vfo = -1; uint64_t seq = 0; };
std::unordered_map<ClientWS*, BhPage> g_bh_pages;
uint64_t g_bh_serial = 0;
void bh_page_command(ClientWS* ws, string_view message) {
    BhPage& p = g_bh_pages.try_emplace(ws).first->second;
    if (!p.serial) p.serial = ++g_bh_serial;
    if (message.starts_with("BRG_HIST_LIVE:")) {
        int v = -1;
        const string_view a = message.substr(14);
        if (std::from_chars(a.data(), a.data() + a.size(), v).ec != std::errc()) v = -1;
        p.live_vfo = v;
        p.seq = 0;   // the ring's last frames first
        return;
    }
    const uint64_t serial = p.serial;
    bhist::query(string(message), [ws, serial](string msg, bool binary) {
        if (!loop) return;
        loop->defer([ws, serial, msg = std::move(msg), binary]() {
            auto it = g_bh_pages.find(ws);
            if (it == g_bh_pages.end() || it->second.serial != serial) return;   // gone meanwhile
            ws->send(msg, binary ? uWS::BINARY : uWS::TEXT, binary || big_text(msg));
        });
    }, serial);
}

// Bearing audio (bearing_audio.hpp): BRG_AUD_Q, answered to the asking page
// only (one question per page queued - a newer one replaces a waiting one)
void bh_audio_question(ClientWS* ws, string_view message) {
    BhPage& p = g_bh_pages.try_emplace(ws).first->second;
    if (!p.serial) p.serial = ++g_bh_serial;
    const uint64_t serial = p.serial;
    baud::query(string(message), [ws, serial](string msg) {
        if (!loop) return;
        loop->defer([ws, serial, msg = std::move(msg)]() {
            auto it = g_bh_pages.find(ws);
            if (it == g_bh_pages.end() || it->second.serial != serial) return;   // gone meanwhile
            ws->send(msg, uWS::TEXT);
        });
    }, serial);
}

// (the envelope, 2026-12-15) BRG_AUD_ENV:<req>:<track | L<vfo>>:<t0 ms>:<t1 ms>:<cols> - the peak of a subject's stored
// audio per column (or with a segment list S<a ms>_<b ms>_<n>,...:S in place of t0:t1 - a segmented time axis), answered to the asking page only (one question per page waits - a newer one replaces it); a lane's
// pieces come from the bearing history's worker first. A malformed question gets no answer
void bh_audio_env(ClientWS* ws, string_view message) {
    baud::EnvAsk a;
    if (!baud::parse_env(string(message), &a)) return;
    BhPage& p = g_bh_pages.try_emplace(ws).first->second;
    if (!p.serial) p.serial = ++g_bh_serial;
    const uint64_t serial = p.serial;
    auto reply = [ws, serial](string msg) {
        if (!loop) return;
        loop->defer([ws, serial, msg = std::move(msg)]() {
            auto it = g_bh_pages.find(ws);
            if (it == g_bh_pages.end() || it->second.serial != serial) return;   // gone meanwhile
            ws->send(msg, uWS::TEXT);
        });
    };
    if (a.vfo >= 0 || !a.many.empty()) {   // (a lane, or several - M<lane>.<lane>..., 2026-12-17)
        if (!bhist::lane_env(a, reply, serial)) reply(baud::env_refused(a, "the bearing history is not running"));
        return;
    }
    if (!a.segs.empty()) {
        // (a segmented time axis) a track's segments: each one piece, as the uniform question of it
        std::vector<baud::EnvPart> parts(a.segs.size());
        for (size_t k = 0; k < a.segs.size(); k++)
            parts[k].pieces.push_back({a.track, a.segs[k][0] >= 0 ? a.segs[k][0] / 1000 : 0, (a.segs[k][1] - 1) / 1000 + 1});
        if (!baud::envelope_seg(a, std::move(parts), reply, serial)) reply(baud::env_refused(a, "the receiver keeps no audio"));
        return;
    }
    const int64_t lo = a.t0 >= 0 ? a.t0 / 1000 : 0, hi = (a.t1 - 1) / 1000 + 1;
    if (!baud::envelope(a, {baud::LanePiece{a.track, lo, hi}}, {}, true, reply, serial)) reply(baud::env_refused(a, "the receiver keeps no audio"));
}

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The Bearings status after a command (2026-12-19, bearing-history.md "The status after a command"): a command that
// changes what {"brg_hist":..} says (ControlHandler: bh_status_effect) is followed by the status at once - not at
// bh_timer's next 1 Hz turn. At most one every BHN_GAP_MS: a burst sends the first at once and one more with its end
// (built when it goes - what the last command left). For BHN_FAST_MS after any such command bh_timer looks every
// 200 ms instead of every second (a change another thread makes a moment later: a deletion, the audio's armed VFOs);
// it sends only what changed, as at 1 Hz. Nothing more while no command comes. The state below: uWS loop only
std::atomic<int> g_bhn_ask{0};            // (any thread) 1: a command whose new state is true now, 2: a moment later
std::atomic<bool> g_bhn_posted{false};    // (any thread) bhn_run is queued on the loop
int64_t g_bhn_last = INT64_MIN / 2;       // the last status this sent (steady ms)
int64_t g_bhn_fast_until = 0;             // bh_timer looks each 200 ms until then (steady ms)
bool g_bhn_due = false;                   // g_bhn_timer will send one
struct us_timer_t* g_bhn_timer = nullptr;   // (one-shot; made with the loop's other timers)
constexpr int64_t BHN_GAP_MS = 100, BHN_FAST_MS = 3000;
void bhn_publish() {
    g_bhn_last = steady_ms();
    if (global_ssl_app && global_ssl_app->numSubscribers(TOPIC_CTL) > 0)
        global_ssl_app->publish(TOPIC_CTL, bhist::status_message(), uWS::TEXT, false);
}
void bhn_run() {
    g_bhn_posted.store(false);
    const int ask = g_bhn_ask.exchange(0);
    const int64_t now = steady_ms();
    g_bhn_fast_until = std::max(g_bhn_fast_until, now + BHN_FAST_MS);
    if (!(ask & 1) || g_bhn_due || !g_bhn_timer) return;   // (only the tick's look; or one is due already)
    const int64_t wait = g_bhn_last + BHN_GAP_MS - now;
    if (wait <= 0) return bhn_publish();
    g_bhn_due = true;
    us_timer_set(g_bhn_timer, [](struct us_timer_t*) {
        g_bhn_due = false;
        bhn_publish();
    }, static_cast<int>(wait), 0);
}
bool auth_ip_blocked(const std::string& ip) {
    auto it = g_auth_failures.find(ip);
    if (it == g_auth_failures.end()) return false;
    if (steady_ms() - it->second.second > AUTH_FAILURE_WINDOW_MS) { g_auth_failures.erase(it); return false; }
    return it->second.first >= AUTH_MAX_FAILURES;
}
void note_auth_failure(const std::string& ip) {
    const int64_t now = steady_ms();
    if (g_auth_failures.size() > 256) {                      // bound the table
        for (auto it = g_auth_failures.begin(); it != g_auth_failures.end();)
            it = (now - it->second.second > AUTH_FAILURE_WINDOW_MS) ? g_auth_failures.erase(it) : std::next(it);
    }
    auto& e = g_auth_failures[ip];
    if (e.first == 0 || now - e.second > AUTH_FAILURE_WINDOW_MS) e = {0, now};
    e.first++;
    if (e.first == AUTH_MAX_FAILURES)
        std::cerr << "[WS] " << ip << ": " << AUTH_MAX_FAILURES << " wrong API tokens - refusing it for up to "
                  << AUTH_FAILURE_WINDOW_MS / 1000 << " s" << std::endl;
}
// Called from the 500 ms status timer: close sockets past the auth deadline.
void sweep_pending_auth() {
    if (g_pending_auth.empty()) return;
    const int64_t now = steady_ms();
    std::vector<ClientWS*> late;
    for (const auto& [ws, opened] : g_pending_auth)
        if (now - opened > AUTH_DEADLINE_MS) late.push_back(ws);
    for (ClientWS* ws : late) {
        g_pending_auth.erase(ws);       // before end(): .close erases too
        ws->end(1008, "authentication timeout");
    }
}

// Length-aware constant-time compare (avoid leaking the token via timing).
bool token_matches(string_view provided) {
    const string& expected = auth_token();
    if (provided.size() != expected.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < expected.size(); ++i)
        diff |= (unsigned char)provided[i] ^ (unsigned char)expected[i];
    return diff == 0;
}

// Parse a comma list like "FFT,AUDIO,DOA" (or "ALL") into a stream bitmask.
uint32_t parse_sub_mask(string_view list) {
    uint32_t mask = 0;
    size_t start = 0;
    while (true) {
        size_t comma = list.find(',', start);
        string_view tok = list.substr(start, comma == string_view::npos
                                                 ? string_view::npos : comma - start);
        while (!tok.empty() && tok.front() == ' ') tok.remove_prefix(1);
        while (!tok.empty() && tok.back() == ' ')  tok.remove_suffix(1);
        if      (tok == "FFT")   mask |= SUB_FFT;
        else if (tok == "AUDIO") mask |= SUB_AUDIO;
        else if (tok == "DOA")   mask |= SUB_DOA;
        else if (tok == "VIDEO") mask |= SUB_VIDEO;
        else if (tok == "ALL")   mask |= SUB_ALL;
        if (comma == string_view::npos) break;
        start = comma + 1;
    }
    return mask;
}

// the heat maps' form this page takes (RDF_GRID_VIEW:png|raw): one of the two topics
template<typename WS>
void apply_grid_view(WS* ws) {
    const bool png = ws->getUserData()->rdf_png;
    ws->unsubscribe(png ? TOPIC_RDF_RAW : TOPIC_RDF_PNG);
    ws->subscribe(png ? TOPIC_RDF_PNG : TOPIC_RDF_RAW);
}

template<typename WS>
void apply_subscriptions(WS* ws, uint32_t mask) {
    ws->getUserData()->sub_mask = mask;
    ws->subscribe(TOPIC_CTL);  // always on; idempotent
    apply_grid_view(ws);       // ... and one of the heat maps' two forms
    // a page with spectrum views is sent its own spectra (send_spectrum_views)
    if ((mask & SUB_FFT) && !ws->getUserData()->spec_views) ws->subscribe(TOPIC_FFT);
    else ws->unsubscribe(TOPIC_FFT);
    // (over WebRTC the timers send these to each page: rtc_each)
    const bool rtc = ws->getUserData()->rtc_on;
    if ((mask & SUB_AUDIO) && !rtc) ws->subscribe(TOPIC_AUDIO); else ws->unsubscribe(TOPIC_AUDIO);
    if ((mask & SUB_DOA) && !rtc)   ws->subscribe(TOPIC_DOA);   else ws->unsubscribe(TOPIC_DOA);
    // publish_video sends per socket (its own backpressure drop), so track the
    // subscribers in a set rather than relying on the topic alone
    if (mask & SUB_VIDEO) { ws->subscribe(TOPIC_VIDEO); g_video_sockets.insert(ws); }
    else { ws->unsubscribe(TOPIC_VIDEO); g_video_sockets.erase(ws); }
    // the video plugins render / encode / send only while someone watches
    dig::set_video_wanted(!g_video_sockets.empty());
}

// --- WebRTC (docs/dev/webrtc.md): a page's live streams over UDP -------------
constexpr unsigned SPEC_MAX_BUFFERED = 256 * 1024;   // a frame skipped past this (types 7 / 9 / 10)

// a live message: over WebRTC when this page uses it and the message fits, else here
template<typename WS>
void send_live(WS* ws, string_view msg, bool compress, rtclink::Lane lane = rtclink::LIVE) {
    PerSocketData* ud = ws->getUserData();
    if (ud->rtc_on && ud->rtc->send(lane, msg, compress)) return;
    ws->send(msg, uWS::BINARY, compress);
}
// the link is behind: this tick's frame is skipped
template<typename WS>
bool live_behind(WS* ws) {
    PerSocketData* ud = ws->getUserData();
    if (ud->rtc_on) return ud->rtc->behind(rtclink::LIVE);
    if (!ud->rtc) return ws->getBufferedAmount() > SPEC_MAX_BUFFERED;
    // (while the link is being set up a slow connection gets no more: the answer, and the link itself, wait behind it)
    return ws->getBufferedAmount() > 0 || net_stats::unsent(static_cast<int>(us_poll_fd(reinterpret_cast<us_poll_t*>(ws)))) > 16 * 1024;
}
// back to this socket (the link closed, a new offer, RTC_OFF)
template<typename WS>
void rtc_drop(WS* ws) {
    PerSocketData* ud = ws->getUserData();
    if (ud->rtc) {
        ud->rtc_tx += ud->rtc->tx_bytes();
        ud->rtc_rx += ud->rtc->rx_bytes();
        ud->rtc->close();
        ud->rtc.reset();
    }
    g_rtc_sockets.erase(ws);
    ud->rtc_said = false;
    if (ud->rtc_on) {
        ud->rtc_on = false;
        apply_subscriptions(ws, ud->sub_mask);
    }
}
// the page `serial`, if its attempt `id` is still the current one (a library thread's news, on the loop)
template<typename F>
void rtc_page(uint64_t serial, uint32_t id, F&& f) {
    const auto it = g_page_by_serial.find(serial);
    if (it != g_page_by_serial.end() && it->second->getUserData()->rtc && it->second->getUserData()->rtc_id == id) f(it->second);
}
// the live streams go over the link once the page said its channels are open (RTC_ON:) and all are open here too:
// the two come in either order (a channel's opening message can be lost and sent again)
template<typename WS>
void rtc_go(WS* ws) {
    PerSocketData* ud = ws->getUserData();
    if (!ud->rtc_said || ud->rtc_on || !ud->rtc || !ud->rtc->ready()) return;
    ud->rtc_on = true;
    g_rtc_sockets.insert(ws);
    apply_subscriptions(ws, ud->sub_mask);
}
string rtc_json(uint32_t id, const char* key, const string& value) {
    return "{\"rtc\":{\"id\":" + std::to_string(id) + ",\"port\":" + std::to_string(net_ports::web()) + ",\"" + key + "\":\"" +
           json_escape(value) + "\"}}";
}
// RTC_OFFER:<id>:<1 = the page inflates>:<SDP> -> {"rtc":{"id","port","answer"}} or {"rtc":{"id","port","error"}};
// {"rtc":{"id","port","closed"}} when the link ends later. A new offer replaces the old link
template<typename WS>
void handle_rtc_offer(WS* ws, string_view args) {
    PerSocketData* ud = ws->getUserData();
    uint32_t id = 0;
    const auto n = std::from_chars(args.data(), args.data() + args.size(), id);
    const size_t at = static_cast<size_t>(n.ptr - args.data());
    if (n.ec != std::errc() || args.size() < at + 4 || args[at] != ':' || args[at + 2] != ':') return;
    rtc_drop(ws);
    ud->rtc_id = id;
    const uint64_t serial = ud->page_serial;
    rtclink::Events ev;
    ev.answer = [serial, id](string sdp) {
        if (!loop) return;
        loop->defer([serial, id, m = rtc_json(id, "answer", sdp)] { rtc_page(serial, id, [&](ClientWS* w) { w->send(m, uWS::TEXT); }); });
    };
    ev.ready = [serial, id] {
        if (loop) loop->defer([serial, id] { rtc_page(serial, id, [](ClientWS* w) { rtc_go(w); }); });
    };
    ev.closed = [serial, id](string why) {
        if (!loop) return;
        loop->defer([serial, id, m = rtc_json(id, "closed", why)] {
            rtc_page(serial, id, [&](ClientWS* w) { rtc_drop(w); w->send(m, uWS::TEXT); });
        });
    };
    string err;
    ud->rtc = rtclink::Link::open(string(args.substr(at + 3)), net_ports::web(), args[at + 1] == '1', std::move(ev), &err);
    if (!ud->rtc) ws->send(rtc_json(id, "error", err), uWS::TEXT);
}
// RTC_ON:<id> - the page's channels are open
template<typename WS>
void handle_rtc_on(WS* ws, string_view arg) {
    PerSocketData* ud = ws->getUserData();
    if (!ud->rtc || arg != std::to_string(ud->rtc_id)) return;
    ud->rtc_said = true;
    rtc_go(ws);
}
// a shared message (audio, bearings) to the pages that take it over WebRTC
void rtc_each(uint32_t sub, const string& msg) {
    for (ClientWS* ws : g_rtc_sockets) {
        PerSocketData* ud = ws->getUserData();
        if (!(ud->sub_mask & sub)) continue;
        if (sub == SUB_AUDIO) ud->rtc->send_audio(msg);
        else send_live(ws, msg, true);
    }
}

// FFT_VIEW:<display>:<seq>:<lo Hz>:<hi Hz>:<points> (see .message). A bad one
// is ignored; the first good one moves the page from the shared spectrum
// broadcast (types 0 / 6) to its own frames (type 7).
template<typename WS>
void handle_fft_view(WS* ws, string_view args) {
    string_view f[5];
    for (int i = 0; i < 5; i++) {
        const size_t c = args.find(':');
        if (i < 4 && c == string_view::npos) return;
        f[i] = args.substr(0, c);
        args = c == string_view::npos ? string_view() : args.substr(c + 1);
    }
    int disp = -1;
    uint32_t seq = 0, bins = 0;
    double lo = 0, hi = 0;
    auto num = [](string_view t, auto& v) {
#if !defined(__cpp_lib_to_chars)
        // a libc++ without floating-point from_chars (Apple clang < 15):
        // strtod on a copy, the whole field, no leading space / sign games
        if constexpr (std::is_floating_point_v<std::remove_reference_t<decltype(v)>>) {
            if (t.empty() || t.size() > 64 || !(std::isdigit(static_cast<unsigned char>(t[0])) || t[0] == '-' || t[0] == '.'))
                return false;
            const std::string s(t);
            char* end = nullptr;
            v = std::strtod(s.c_str(), &end);
            return end == s.c_str() + s.size();
        } else
#endif
        {
            auto r = std::from_chars(t.data(), t.data() + t.size(), v);
            return r.ec == std::errc() && r.ptr == t.data() + t.size();
        }
    };
    if (!num(f[0], disp) || !num(f[1], seq) || !num(f[2], lo) || !num(f[3], hi) || !num(f[4], bins)) return;
    // is_finite_value, not std::isfinite: -Ofast folds that to true
    if (disp < 0 || disp > MAX_CHANNELS || !is_finite_value(lo) || !is_finite_value(hi) ||
        std::abs(lo) > 1e10 || std::abs(hi) > 1e10 || bins > 65536)
        return;
    PerSocketData* ud = ws->getUserData();
    ud->views[disp] = {lo, hi, bins, seq};
    if (!ud->spec_views) {
        ud->spec_views = true;
        g_spec_sockets.insert(ws);
        apply_subscriptions(ws, ud->sub_mask ? ud->sub_mask : SUB_ALL);  // off the shared broadcast
    }
}

// the windows the sweep pages show, for Signal ID's choice of round (R4: a page's zoomed window first)
// and its list's order (R11) - sweep::set_page_views (uWS loop only)
void publish_sweep_views() {
    std::vector<std::pair<double, double>> v;
    v.reserve(g_sweep_sockets.size());
    for (ClientWS* ws : g_sweep_sockets) {
        const sweep::View& sv = ws->getUserData()->sweep;
        v.push_back({sv.lo_hz, sv.hi_hz});
    }
    sweep::set_page_views(std::move(v));
}

// SWEEP_VIEW:<seq>:<lo Hz>:<hi Hz>:<points> (sweep mode; transport level,
// this connection only, like FFT_VIEW): the window the page shows (absolute
// Hz, lo >= hi = the whole range) at its plot's width. Junk is ignored.
template<typename WS>
void handle_sweep_view(WS* ws, string_view args) {
    string_view f[4];
    for (int i = 0; i < 4; i++) {
        const size_t c = args.find(':');
        if (i < 3 && c == string_view::npos) return;
        f[i] = args.substr(0, c);
        args = c == string_view::npos ? string_view() : args.substr(c + 1);
    }
    uint32_t seq = 0, points = 0;
    double lo = 0, hi = 0;
    auto num = [](string_view t, auto& v) {
#if !defined(__cpp_lib_to_chars)
        if constexpr (std::is_floating_point_v<std::remove_reference_t<decltype(v)>>) {
            if (t.empty() || t.size() > 64 || !(std::isdigit(static_cast<unsigned char>(t[0])) || t[0] == '-' || t[0] == '.'))
                return false;
            const std::string s(t);
            char* end = nullptr;
            v = std::strtod(s.c_str(), &end);
            return end == s.c_str() + s.size();
        } else
#endif
        {
            auto r = std::from_chars(t.data(), t.data() + t.size(), v);
            return r.ec == std::errc() && r.ptr == t.data() + t.size();
        }
    };
    if (!num(f[0], seq) || !num(f[1], lo) || !num(f[2], hi) || !num(f[3], points)) return;
    if (!is_finite_value(lo) || !is_finite_value(hi) || std::abs(lo) > 1e10 || std::abs(hi) > 1e10 || points > 65536) return;
    PerSocketData* ud = ws->getUserData();
    ud->sweep = {seq, lo, hi, points};
    ud->sweep_dirty = true;   // answered on the next tick (also while paused)
    if (!ud->sweep_view) {
        ud->sweep_view = true;
        ud->sweep_completions = sweep::completions();   // its first frame is no waterfall line
        ud->levels_gen = sweep::levels_gen();
        g_sweep_sockets.insert(ws);
    }
    publish_sweep_views();
}

// SWEEP_OVERVIEW:<points> (sweep mode; transport level, this connection only):
// with every completed sweep a zoomed page also gets the whole range at about
// that many points (type 10 flag 16, before the flag-2 frame) - its waterfall
// rows then hold the whole range. 0 = off (every socket's default), else 16 ...
// SPECTRUM_VIEW_MAX_POINTS. Junk is ignored
template<typename WS>
void handle_sweep_overview(WS* ws, string_view arg) {
    uint32_t n = 0;
    auto r = std::from_chars(arg.data(), arg.data() + arg.size(), n);
    if (arg.empty() || r.ec != std::errc() || r.ptr != arg.data() + arg.size()) return;
    ws->getUserData()->sweep_overview = n == 0 ? 0 : std::clamp<uint32_t>(n, 16, SPECTRUM_VIEW_MAX_POINTS);
}

// SWEEP_FULL:<1|0> (sweep mode; transport level, this connection only): the
// full set (type 11) with each completed sweep, and the store as it is right
// away (a snapshot: flag 2). Junk is ignored
template<typename WS>
void handle_sweep_full(WS* ws, string_view arg) {
    PerSocketData* ud = ws->getUserData();
    uint32_t n = 0;
    if (arg == "true") {
        n = 1;
    } else if (arg == "false") {
        n = 0;
    } else {
        auto r = std::from_chars(arg.data(), arg.data() + arg.size(), n);
        if (arg.empty() || r.ec != std::errc() || r.ptr != arg.data() + arg.size()) return;   // junk: ignored
    }
    if (n == ud->sweep_full) return;   // the same again: nothing (no new snapshot)
    ud->full.reset();                  // a set in flight is abandoned (the page drops it as incomplete)
    ud->full_due = false;
    ud->full_snapshot = n != 0;        // a new n: the store as it is, at that n, on the next tick
    ud->sweep_full = n;
}

// NET_STATS:<1|0> (every mode; transport level, this connection only): the
// kernel's byte counters of this connection (net_stats.hpp: Linux TCP_INFO) as
// {"net":{"tx_bytes","tx_sent"?,"rx_bytes","t_ms"}} at once and then every
// second - for the page's network rate. No counter (other platforms): no
// message. Junk is ignored
std::unordered_set<ClientWS*> g_net_sockets;   // sockets with NET_STATS on (uWS loop only)
// WebSocketServer::send_to_page: the open sockets by their serial (uWS loop only). A serial is never
// given twice, so an answer for a page that closed never reaches a later socket at the same address
uint64_t g_page_serial_next = 0;
thread_local uint64_t g_page_serial_cur = 0;   // the page whose command is being handled (0 = none)
template<typename WS>
void send_net_stats(WS* ws, int64_t now) {
    PerSocketData* ud = ws->getUserData();
    ud->net_ms = now;
    net_stats::Counters c;
    // (a uWS WebSocket is its us_socket_t; an SSL socket's struct begins with it,
    // and that with the poll: the TCP descriptor under the TLS)
    if (!net_stats::read(static_cast<int>(us_poll_fd(reinterpret_cast<us_poll_t*>(ws))), c)) return;
    // (what went over WebRTC, this link's and the earlier ones': like TCP's count without the IP headers)
    const uint64_t rtc_tx = ud->rtc_tx + (ud->rtc ? ud->rtc->tx_bytes() : 0);
    c.tx_acked += rtc_tx;
    c.tx_sent += rtc_tx;
    c.rx += ud->rtc_rx + (ud->rtc ? ud->rtc->rx_bytes() : 0);
    char b[160];
    if (c.has_sent)
        snprintf(b, sizeof b, "{\"net\":{\"tx_bytes\":%llu,\"tx_sent\":%llu,\"rx_bytes\":%llu,\"t_ms\":%lld}}",
                 static_cast<unsigned long long>(c.tx_acked), static_cast<unsigned long long>(c.tx_sent),
                 static_cast<unsigned long long>(c.rx), static_cast<long long>(now));
    else
        snprintf(b, sizeof b, "{\"net\":{\"tx_bytes\":%llu,\"rx_bytes\":%llu,\"t_ms\":%lld}}",
                 static_cast<unsigned long long>(c.tx_acked), static_cast<unsigned long long>(c.rx), static_cast<long long>(now));
    ws->send(b, uWS::TEXT);
}
template<typename WS>
void handle_net_stats(WS* ws, string_view arg) {
    PerSocketData* ud = ws->getUserData();
    if (arg == "1" || arg == "true") {
        if (ud->net_stats) return;
        ud->net_stats = true;
        g_net_sockets.insert(ws);
        send_net_stats(ws, steady_ms());   // a baseline at once
    } else if (arg == "0" || arg == "false") {
        ud->net_stats = false;
        g_net_sockets.erase(ws);
    }
}
// on the broadcast tick (every mode): each such socket's counters every 1000 ms
void net_stats_tick() {
    if (g_net_sockets.empty()) return;
    const int64_t now = steady_ms();
    for (ClientWS* ws : g_net_sockets)
        if (now - ws->getUserData()->net_ms >= 1000) send_net_stats(ws, now);
}

// SWEEP_FULL_Z:<1|0> (transport level, this connection only): the page can
// inflate - its parts go deflated when the compressor made them in time and
// they are smaller (pump_full). Read per part; junk ignored
template<typename WS>
void handle_sweep_full_z(WS* ws, string_view arg) {
    if (arg == "1" || arg == "true") ws->getUserData()->full_z = true;
    else if (arg == "0" || arg == "false") ws->getUserData()->full_z = false;
}

// The full set's parts go while this socket has less than FULL_QUEUE queued
// (uWS drops past maxBackpressure, 2 MB): every tick, and when it drains. A set
// starts only with a tick (the tick's sets: every pool in use from one state of
// the store, built once, shared by the sockets) and
// only when the socket has no set in flight and at most SPEC_MAX_BUFFERED
// queued - else that sweep's set is skipped whole. A grid change abandons a set
constexpr unsigned FULL_QUEUE = 1024 * 1024;
bool g_full_active = false;   // some socket has a set in flight (released out of the mode)
using FullCache = std::vector<std::shared_ptr<const sweep::FullSet>>;   // this tick's sets, one per pool
template<typename WS>
void pump_full(WS* ws, FullCache* lazy, uint32_t grid) {
    PerSocketData* ud = ws->getUserData();
    if (!ud->sweep_full) return;
    if (ud->full && ud->full->grid != grid) ud->full.reset();
    if (lazy && !ud->full && (ud->full_due || ud->full_snapshot) && (ud->sub_mask & SUB_FFT) &&
        ws->getBufferedAmount() <= SPEC_MAX_BUFFERED) {
        const uint32_t pool = sweep::full_pool(ud->sweep_full);
        std::shared_ptr<const sweep::FullSet> set;
        for (const auto& s : *lazy)
            if (s && s->pool == pool) set = s;
        if (set && set->grid == grid) {
            ud->full = set;
            ud->full_off = 0;
            ud->full_id++;
            ud->full_flags = static_cast<uint8_t>((ud->full_due ? 0 : 2) | (sweep::running() ? 0 : 4));
            g_full_active = true;
        }
    }
    if (lazy) ud->full_due = ud->full_snapshot = false;
    while (ud->full && ws->getBufferedAmount() < FULL_QUEUE) {
        const sweep::FullSet& set = *ud->full;
        const size_t total = set.lv.size();
        const size_t n = std::min(sweep::FULL_PART_VALUES, total - ud->full_off);
        const bool last = ud->full_off + n >= total;
        // SWEEP_FULL_Z: the part deflated when the compressor has it (and it is
        // smaller); not yet - wait, but never past its deadline (then raw:
        // never behind); a set the compressor never saw or left goes raw
        const std::string* z = nullptr;
        if (ud->full_z && set.zstate) {
            const size_t k = ud->full_off / sweep::FULL_PART_VALUES;
            const uint8_t st = set.zstate[k].load(std::memory_order_acquire);
            if (st == sweep::Z_READY) {
                z = &set.zpart[k];
            } else if (st == sweep::Z_PENDING && !set.z_dropped.load(std::memory_order_acquire) &&
                       (k == 0 || set.zstate[k - 1].load(std::memory_order_acquire) != sweep::Z_PENDING) &&
                       sweep::z_now_ms() < sweep::z_deadline_ms(set, k)) {
                // (only for the part the compressor is on: one still pending before it
                // = the compressor is behind, and the rest of the set goes raw at once)
                return;   // (the compressor's wake, or the next tick, comes back)
            }
        }
        ws->send(sweep::full_part(set, static_cast<uint8_t>(ud->full_flags | (last ? 1 : 0)), ud->full_id, ud->full_off, n, z),
                 uWS::BINARY, false);
        ud->full_off += n;
        if (last) ud->full.reset();
    }
}

// Sweep mode, every 50 ms tick: each page with a sweep view gets a frame when
// something changed (at most 20 a second while hops arrive); a completed sweep
// marks its frame (flag 2: the page's waterfall line). A slow link skips
void send_sweep_views() {
    const uint64_t ver = sweep::data_version();
    const uint32_t done = sweep::completions();
    const uint32_t lgen = sweep::levels_gen();
    for (ClientWS* ws : g_sweep_sockets) {
        PerSocketData* ud = ws->getUserData();
        // SWEEP_LEVELS changed: the stored sweep was redrawn - a full-resolution page gets it as a
        // snapshot (its last set showed the other levels; paused, no completed sweep brings one)
        if (ud->levels_gen != lgen) {
            ud->levels_gen = lgen;
            if (ud->sweep_full) ud->full_snapshot = true;
        }
        if (!(ud->sub_mask & SUB_FFT)) continue;
        const bool completes = ud->sweep_completions != done;
        // a completed sweep's frame is a waterfall line: when they are far apart it goes here, it has to arrive;
        // a narrow range completes a sweep with every frame, and one line lost is not seen
        const int64_t now = steady_ms();
        const bool sure = completes && now - ud->sweep_line_ms > 300;
        if (sure ? ws->getBufferedAmount() > SPEC_MAX_BUFFERED : live_behind(ws)) continue;
        if (!ud->sweep_dirty && !completes && ud->sweep_version == ver) continue;
        string ov;
        const string m = sweep::build_frame(ud->sweep, completes, ud->sweep_overview, &ov);
        if (m.empty()) continue;
        if (!ov.empty()) ws->send(ov, uWS::BINARY, true);   // (the overview first: the page pairs them by sweeps)
        if (sure || !ov.empty()) ws->send(m, uWS::BINARY, true);
        else send_live(ws, m, true);
        if (completes) ud->sweep_line_ms = now;
        if (completes && ud->sweep_full) ud->full_due = true;   // (its full set follows, paced)
        ud->sweep_dirty = false;
        ud->sweep_version = ver;
        ud->sweep_completions = done;
    }
    // the full sets (SWEEP_FULL): after the frames, so the live trace goes first
    // the sets that start this tick, every pool from one state of the store
    std::vector<uint32_t> pools, zpools;
    for (ClientWS* ws : g_sweep_sockets) {
        PerSocketData* ud = ws->getUserData();
        if (ud->sweep_full && !ud->full && (ud->full_due || ud->full_snapshot) && (ud->sub_mask & SUB_FFT) &&
            ws->getBufferedAmount() <= SPEC_MAX_BUFFERED) {
            pools.push_back(sweep::full_pool(ud->sweep_full));
            if (ud->full_z) zpools.push_back(pools.back());
        }
    }
    FullCache lazy;
    if (!pools.empty()) lazy = sweep::build_fulls(pools);
    // the sets a deflating page starts go to the compressor (it drops older work)
    if (!zpools.empty()) {
        FullCache z;
        for (const auto& s : lazy)
            if (s && std::find(zpools.begin(), zpools.end(), s->pool) != zpools.end()) z.push_back(s);
        if (!z.empty()) sweep::z_submit(z);
    }
    uint32_t grid = 0;
    bool have_grid = false;
    for (ClientWS* ws : g_sweep_sockets) {
        if (!ws->getUserData()->sweep_full) continue;
        if (!have_grid) {
            grid = sweep::grid_id();
            have_grid = true;
        }
        pump_full(ws, &lazy, grid);
    }
}

// the compressor made a part: the sockets waiting for it go on (posted to the loop)
std::atomic<bool> g_z_wake_posted{false};
void pump_full_waiting() {
    g_z_wake_posted.store(false);
    if (!sweep_mode_enabled.load(std::memory_order_relaxed)) return;
    uint32_t grid = 0;
    bool have = false;
    for (ClientWS* ws : g_sweep_sockets) {
        PerSocketData* ud = ws->getUserData();
        if (!ud->full || !ud->full_z) continue;
        if (!have) {
            grid = sweep::grid_id();
            have = true;
        }
        pump_full(ws, nullptr, grid);
    }
}

// out of sweep mode: no set stays in flight (its memory goes)
void release_full_sets() {
    if (!g_full_active) return;
    sweep::z_submit({});   // (the compressor drops its work too)
    for (ClientWS* ws : g_sweep_sockets) {
        PerSocketData* ud = ws->getUserData();
        ud->full.reset();
        ud->full_due = ud->full_snapshot = false;
    }
    g_full_active = false;
}

// Each page with views gets every display of the current mode (independent:
// one frame per tuner, else the main one), cut to its window and width, and
// the beamformed overlays (coherent mode) at its main frame's point spacing -
// zoomed in, they get finer with the spectrum. A slow link drops frames
// instead of queueing them: uWS closes a socket past maxBackpressure (2 MB)
void send_spectrum_views(const SpectrumSnapshot& snap, const vector<BeamformedSpectrum>& bfs) {
    const int first = snap.independent ? 1 : 0;
    const int last = snap.independent ? std::min<int>(snap.channels, MAX_CHANNELS) : 0;
    for (ClientWS* ws : g_spec_sockets) {
        PerSocketData* ud = ws->getUserData();
        if (!(ud->sub_mask & SUB_FFT) || live_behind(ws)) continue;
        for (int d = first; d <= last; d++) {
            const auto& v = ud->views[d];
            // 🎨 the bearing spectrum (coherent mode): type 9 for the same
            // points, sent first so the page colours the frame it draws
            const bool brg = d == 0 && ud->bin_doa && !snap.independent && snap.marker != 0xFE && bin_doa::enabled();
            SpectrumViewCut cut;
            const string m = MessageBuilders::build_spectrum_view(snap, d, v.lo_hz, v.hi_hz, v.bins, v.seq,
                                                                  d == 0 ? &ud->main_step_hz : nullptr,
                                                                  brg ? &cut : nullptr);
            if (brg && !m.empty()) {
                const string b = bin_doa::build_frame(snap.disp[0], cut, v.seq);
                if (!b.empty()) send_live(ws, b, true);
            }
            if (!m.empty()) send_live(ws, m, true);
        }
        for (const auto& bf : bfs) {
            const string m = MessageBuilders::build_beamformed_fft_message(bf, ud->main_step_hz);
            if (!m.empty()) send_live(ws, m, true);
        }
    }
}

// Subscribe the connection and replay current state so its UI matches the
// shared backend state (multi-client settings sync). Factored out of .open so
// it can also run right after a successful AUTH.
template<typename WS>
void subscribe_and_sync(WS* ws) {
    uint32_t mask = ws->getUserData()->sub_mask;
    if (mask == 0) mask = SUB_ALL;  // default: all streams
    apply_subscriptions(ws, mask);

    // Send current scanner state to the newly subscribed client so the UI
    // stays in sync after a (re)connect.
    bool scanner_running = scanner_manager.isRunning();
    ScannerState state = scanner_manager.getState();
    string state_str;
    switch (state) {
        case ScannerState::IDLE: state_str = "IDLE"; break;
        case ScannerState::SCANNING: state_str = "SCANNING"; break;
        case ScannerState::LOCKED: state_str = "LOCKED"; break;
        case ScannerState::PAUSED: state_str = "PAUSED"; break;
        case ScannerState::SIGNAL_LOST_WAIT: state_str = "SIGNAL_LOST_WAIT"; break;
        default: state_str = "IDLE"; break;
    }

    stringstream json;
    json << "{\"scanner_sync\":{\"running\":" << (scanner_running ? "true" : "false")
         << ",\"state\":\"" << state_str << "\"";
    if (state == ScannerState::LOCKED) {
        size_t locked_idx = scanner_manager.getLockedFreqIndex();
        float signal_db = scanner_manager.getLockedSignalDb();
        auto config = scanner_manager.getConfig();
        if (locked_idx < config.frequencies.size()) {
            const auto& freq = config.frequencies[locked_idx];
            json << ",\"locked_freq_mhz\":" << freq.freq_mhz
                 << ",\"locked_signal_db\":" << signal_db
                 << ",\"locked_label\":\"" << json_escape(freq.label) << "\"";
        }
    }
    json << "}}";
    ws->send(json.str(), uWS::TEXT);

    // Replay current settings so the new client's UI matches shared state.
    for (const auto& sync_msg : ControlHandler::get_connect_sync_messages()) {
        ws->send(sync_msg, uWS::TEXT, big_text(sync_msg));
    }
}

// Percent-decode a URL path segment (e.g. %20 -> space).
std::string url_decode(std::string_view s) {
    auto hex = [](char h) -> int {
        if (h >= '0' && h <= '9') return h - '0';
        if (h >= 'a' && h <= 'f') return h - 'a' + 10;
        if (h >= 'A' && h <= 'F') return h - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) { out += static_cast<char>((hi << 4) | lo); i += 2; continue; }
        }
        out += s[i];
    }
    return out;
}

// Can a URL-decoded name from a request (a recording, "<name>/<file>") go to
// the file APIs? Always on Linux, where the routes' own checks decide.
// Windows: std::filesystem::path throws on bytes that aren't UTF-8 (Linux
// takes any bytes) - an exception out of a route handler ends the process -
// and each '/'-part must be a portable file name: no '\' or ':' (a drive, an
// NTFS stream), no device name (NUL, COM3 ... exist in every folder).
bool request_name_ok(const std::string& s) {
#ifdef _WIN32
    for (size_t i = 0; i < s.size();) {
        if (static_cast<unsigned char>(s[i]) < 0x80) { i++; continue; }
        const size_t n = json_utf8_len(s, i);
        if (n == 0) return false;
        i += n;
    }
    for (size_t b = 0; b <= s.size();) {
        const size_t e = std::min(s.find('/', b), s.size());
        if (e > b && !fs_portable_name(std::string_view(s).substr(b, e - b))) return false;
        b = e + 1;
    }
#else
    (void)s;
#endif
    return true;
}

// Stream a file to the client as an attachment (download), with backpressure
// handling so large recordings don't have to be buffered in memory. Re-supplies
// data from getWriteOffset() on each writable event, per the uWS tryEnd model.
template<bool SSL>
void stream_download(uWS::HttpResponse<SSL>* res, const std::string& fullpath,
                     const std::string& dlname, std::shared_ptr<void> keep = nullptr,
                     std::shared_ptr<std::function<void()>> cancel = nullptr) {
#ifdef _WIN32
    // Windows: only a regular file - a device name opens the device (a
    // serial GPS on COM3 would be read here, on the uWS loop thread, for
    // ever; tellg() = -1 made its size UINTMAX_MAX)
    struct stat st{};
    if (::stat(fullpath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        res->writeStatus("404 Not Found")->end("Recording not found");
        return;
    }
#endif
    auto file = std::make_shared<std::ifstream>(fullpath, std::ios::binary);
    if (!file->good()) {
        res->writeStatus("404 Not Found")->end("Recording not found");
        return;
    }
    file->seekg(0, std::ios::end);
    const std::streamoff end = file->tellg();
    if (end < 0) {
        // no size (not a seekable file): -1 cast to uintmax_t announced an
        // endless body and the pump never finished
        res->writeStatus("500 Internal Server Error")->end("Cannot read recording");
        return;
    }
    uintmax_t total = static_cast<uintmax_t>(end);
    file->seekg(0, std::ios::beg);

    res->writeHeader("Content-Type", "application/octet-stream");
    res->writeHeader("Content-Disposition", "attachment; filename=\"" + dlname + "\"");
    res->writeHeader("Cache-Control", "no-store");

    if (total == 0) { res->end(); return; }

    auto aborted = std::make_shared<bool>(false);
    res->onAborted([aborted]() { *aborted = true; });
    // (the owner may end it - an archive download's copy taken back for the disk: closed before the body's end, the
    // client sees an error, never a short file taken for whole)
    if (cancel)
        *cancel = [res, file, aborted]() {
            if (*aborted) return;
            *aborted = true;
            file->close();
            res->close();
        };

    auto buf = std::make_shared<std::vector<char>>(256 * 1024);

    // Sends data starting at `offset`; returns true when finished/aborted,
    // false when it must wait for the next writable event.
    auto pump = std::make_shared<std::function<bool(uintmax_t)>>();
    *pump = [res, file, total, buf, aborted, keep](uintmax_t offset) -> bool {   // (keep: a download copy's bytes stay held while it is sent)
        if (*aborted) return true;
        file->clear();
        file->seekg(static_cast<std::streamoff>(offset));
        while (offset < total) {
            if (*aborted) return true;
            size_t want = static_cast<size_t>(std::min<uintmax_t>(buf->size(), total - offset));
            file->read(buf->data(), static_cast<std::streamsize>(want));
            std::streamsize n = file->gcount();
            if (n <= 0) {
                // read error, or the file got shorter: closed before the end
                // (left open, the client waited for the rest for ever)
                *aborted = true;
                res->close();
                return true;
            }
            auto [ok, done] = res->tryEnd(std::string_view(buf->data(), static_cast<size_t>(n)), total);
            if (done) {
                *aborted = true;   // (finished: a cancel later never touches the response - round 7)
                return true;
            }
            if (!ok) return false;    // backpressure: resume on onWritable
            offset += static_cast<uintmax_t>(n);
        }
        return true;
    };

    res->onWritable([pump](uintmax_t offset) -> bool { return (*pump)(offset); });
    (*pump)(0);
}

// 📼 a recording (recorder.hpp): the parts one after the other - an IQ
// recording's folder goes out as one SigMF archive (tar headers made here,
// the files read in place), so a multi-GB download needs no copy on the disk
template<bool SSL>
void stream_parts(uWS::HttpResponse<SSL>* res, std::shared_ptr<rec::Download> d) {
    res->writeHeader("Content-Type", d->content_type);
    res->writeHeader("Content-Disposition", "attachment; filename=\"" + d->filename + "\"");
    res->writeHeader("Cache-Control", "no-store");
    if (d->total == 0) { res->end(); return; }
    auto aborted = std::make_shared<bool>(false);
    res->onAborted([aborted]() { *aborted = true; });
    auto buf = std::make_shared<std::vector<char>>(256 * 1024);
    auto pump = std::make_shared<std::function<bool(uintmax_t)>>();
    *pump = [res, d, buf, aborted](uintmax_t offset) -> bool {
        if (*aborted) return true;
        while (offset < d->total) {
            if (*aborted) return true;
            // the part holding offset
            uint64_t base = 0;
            size_t i = 0;
            while (i < d->parts.size() && base + d->parts[i].len <= offset) base += d->parts[i++].len;
            if (i == d->parts.size()) return true;
            const rec::Part& p = d->parts[i];
            const uint64_t in = offset - base;
            const size_t want = static_cast<size_t>(std::min<uint64_t>(buf->size(), p.len - in));
            size_t n = 0;
            if (p.path.empty()) {
                memcpy(buf->data(), p.mem.data() + in, want);
                n = want;
            } else {
                std::ifstream f(p.path, std::ios::binary);
                f.seekg(static_cast<std::streamoff>(p.off + in));
                f.read(buf->data(), static_cast<std::streamsize>(want));
                if (f.gcount() <= 0) { res->close(); return true; }   // the file shrank: abort rather than send garbage
                n = static_cast<size_t>(f.gcount());
            }
            auto [ok, done] = res->tryEnd(std::string_view(buf->data(), n), d->total);
            if (done) return true;
            if (!ok) return false;    // backpressure: resume on onWritable
            offset += n;
        }
        return true;
    };
    res->onWritable([pump](uintmax_t offset) -> bool { return (*pump)(offset); });
    (*pump)(0);
}

// /bearing_audio's answers other than 200
template<bool SSL>
void baud_error(uWS::HttpResponse<SSL>* res, int code, const std::string& body) {
    const char* st = code == 404 ? "404 Not Found" : code == 413 ? "413 Payload Too Large" : code == 503 ? "503 Service Unavailable" : "500 Internal Server Error";
    res->writeStatus(st)->writeHeader("Content-Type", "text/plain; charset=utf-8")->end(body);
}

// /bearing_audio?fmt=ogg (bearing_audio.hpp): its exact length is known from
// the plan; each piece is built on the bearing audio's reader thread when the
// socket has taken the one before (one piece held, ~256 KB). A piece that
// cannot be built as planned (the store changed): the connection closes - the
// client sees an error, never a file other than the length said
template<bool SSL>
void stream_ogg(uWS::HttpResponse<SSL>* res, std::shared_ptr<bool> aborted, std::shared_ptr<baud::OggStream> s, const std::string& filename,
                uint64_t total) {
    res->writeHeader("Content-Type", "audio/ogg");
    res->writeHeader("Content-Disposition", "attachment; filename=\"" + filename + "\"");
    res->writeHeader("Cache-Control", "no-store");
    struct St {
        std::string piece;
        uint64_t off = 0;        // the body offset of piece[0]
        bool waiting = false;    // the next piece is being built
    };
    auto st = std::make_shared<St>();
    auto pump = std::make_shared<std::function<bool(uintmax_t)>>();
    std::weak_ptr<std::function<bool(uintmax_t)>> wp = pump;
    *pump = [res, aborted, s, st, total, wp](uintmax_t offset) -> bool {
        if (*aborted) return true;
        for (;;) {
            if (offset < st->off) {   // (never: a piece is let go only when it is sent)
                *aborted = true;
                res->close();
                return true;
            }
            if (offset >= st->off + st->piece.size()) {
                if (offset >= total || st->waiting) return true;
                st->waiting = true;
                auto again = wp.lock();
                const bool queued = baud::ogg_next(s, [res, aborted, st, again](std::string p, bool ok) {
                    if (!loop) return;
                    loop->defer([res, aborted, st, again, p = std::move(p), ok]() mutable {
                        st->waiting = false;
                        if (*aborted) return;
                        if (!ok || p.empty()) {
                            *aborted = true;
                            res->close();
                            return;
                        }
                        st->off += st->piece.size();
                        st->piece = std::move(p);
                        (*again)(res->getWriteOffset());
                    });
                });
                if (!queued) {
                    *aborted = true;
                    res->close();
                }
                return true;
            }
            const size_t in = static_cast<size_t>(offset - st->off);
            const size_t n = std::min<size_t>(st->piece.size() - in, 256 * 1024);
            auto [ok, done] = res->tryEnd(std::string_view(st->piece.data() + in, n), total);
            if (done) return true;
            if (!ok) return false;   // backpressure: resume on onWritable
            offset += n;
        }
    };
    res->onWritable([pump](uintmax_t offset) -> bool { return (*pump)(offset); });
    (*pump)(0);
}

// GET /krakensdr-ca.crt (and PR #5's /krakensdr.crt): the receiver's CA
// certificate - what a device installs once to trust every certificate it
// signs (docs/dev/https-certificate.md). Public by nature (every handshake
// sends it in the chain) and needed before the page can be trusted, so no
// token; the Host / Origin check like the other routes. Without a CA (a
// certificate of the user's own) the server certificate itself.
template <typename Res>
void send_ca_certificate(Res* res, uWS::HttpRequest* req) {
    if (!request_allowed(req)) { refuse_request(res, req); return; }
    string pem;
    if (!certstatus::download(&pem)) {
        res->writeStatus("404 Not Found")->end("certificate not found");
        return;
    }
    res->writeHeader("Content-Type", "application/x-x509-ca-cert")
       ->writeHeader("Content-Disposition", "attachment; filename=\"krakensdr-ca.crt\"")
       ->writeHeader("Cache-Control", "no-store")
       ->end(pem);
}


// --- Offline maps (offline_maps.hpp): the HTTP side -------------------------------
// Every answer of these routes carries nosniff and a CSP that runs nothing: a
// stored blob goes out only with an image type taken from its own bytes.
template <typename Res>
void om_send(Res* res, const offmap::Reply& r) {
    res->writeStatus(offmap::status_line(r.code));
    res->writeHeader("X-Content-Type-Options", "nosniff");
    res->writeHeader("Content-Security-Policy", "default-src 'none'; sandbox");
    res->writeHeader("Cross-Origin-Resource-Policy", "same-origin");
    res->writeHeader("Content-Type", r.content_type.empty() ? std::string_view("text/plain; charset=utf-8")
                                                            : std::string_view(r.content_type));
    res->writeHeader("Cache-Control", r.code == 200 && r.cacheable ? "private, max-age=300" : "no-store");
    // a vector tile stored gzip'd goes out as stored (uWS writes the length of
    // these bytes and compresses no HTTP body itself: nothing is compressed twice)
    if (r.code == 200 && !r.content_encoding.empty()) res->writeHeader("Content-Encoding", r.content_encoding);
    if (r.code == 503) res->writeHeader("Retry-After", "1");
    res->end(r.body);
}
// GET /vendor/: the vendored libraries (no CSP here: a worker script runs
// under its own response's CSP, and MapLibre's worker fetches the tiles)
template <typename Res>
void vendor_send(Res* res, const offmap::Reply& r, bool gzip_ok) {
    res->writeStatus(offmap::status_line(r.code));
    res->writeHeader("X-Content-Type-Options", "nosniff");
    res->writeHeader("Cross-Origin-Resource-Policy", "same-origin");
    if (r.code == 200 || r.code == 304) {
        res->writeHeader("Cache-Control", "no-cache");
        res->writeHeader("Vary", "Accept-Encoding");
        res->writeHeader("ETag", "W/" + r.etag);   // (weak: the same file, gzip'd or not)
    } else {
        res->writeHeader("Cache-Control", "no-store");
    }
    if (r.code == 304) { res->endWithoutBody(); return; }
    res->writeHeader("Content-Type", r.content_type.empty() ? std::string_view("text/plain; charset=utf-8")
                                                            : std::string_view(r.content_type));
    if (r.code == 200 && r.body.size() > 4096 && r.content_type.compare(0, 6, "image/") != 0) {
        if (const auto gz = gzcache::find(r.path, r.etag); gz && gzip_ok) {
            res->writeHeader("Content-Encoding", "gzip")->end(*gz);
            return;
        } else if (!gz) {
            gzcache::make(r.path, r.etag, r.body);
        }
    }
    res->end(r.body);
}
// the Host / Origin check, the X-Kraken-Offmap header and the token; false =
// answered. Before anything that could change state or depend on the store: a
// cross-site page (an <img>, a no-cors fetch: no Origin) can send no custom
// header, so without the token set it can still not learn which tiles are
// saved (where the station is) nor take an area's `who` window.
template <typename Res>
bool om_allowed(Res* res, uWS::HttpRequest* req) {
    if (req->getHeader("x-kraken-offmap") != "1") {
        om_send(res, offmap::Reply{403, "X-Kraken-Offmap: 1 required", "", false});
        return false;
    }
    if (!request_allowed(req)) {
        log_refused(req);
        om_send(res, offmap::Reply{403, "request refused", "", false});
        return false;
    }
    if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
        om_send(res, offmap::Reply{401, "Access token required", "", false});
        return false;
    }
    return true;
}
// an answer from a store thread, sent on the uWS loop (unless the client left)
template <typename Res>
offmap::Done om_later(Res* res, std::shared_ptr<bool> aborted) {
    return [res, aborted](offmap::Reply r) {
        if (!loop) return;
        loop->defer([res, aborted, r = std::move(r)]() {
            if (*aborted) return;
            *aborted = true;
            om_send(res, r);
        });
    };
}
// Road data (roads_store.hpp): an answer of POST /roads_upload with the offline-maps
// routes' headers; close = the connection is closed once the answer is out (a body
// whose length is not known)
template <typename Res>
void rd_send(Res* res, const roads::Reply& r, bool close) {
    res->writeStatus(offmap::status_line(r.code));
    res->writeHeader("X-Content-Type-Options", "nosniff");
    res->writeHeader("Content-Security-Policy", "default-src 'none'; sandbox");
    res->writeHeader("Cross-Origin-Resource-Policy", "same-origin");
    res->writeHeader("Content-Type", "text/plain; charset=utf-8");
    res->writeHeader("Cache-Control", "no-store");
    if (r.code == 503) res->writeHeader("Retry-After", "1");
    res->end(r.body, close);
}
// an upload's body (rule S32): only ROADS_UPLOAD_IDLE_S without a byte ends it. uWS's own timer
// (HttpContext.h) ends a body slower than 16 kB/s over 10 s; this is set after it, on every piece
// but the last, once after the handler returns, and after a resume (pause / resume set their own).
// (+ 4: the timer counts in 4 s steps from the last one, so the end comes 120 - 124 s after the last byte)
template <bool SSL>
void up_idle(uWS::HttpResponse<SSL>* res) { us_socket_timeout(SSL ? 1 : 0, (us_socket_t*) res, ROADS_UPLOAD_IDLE_S + 4); }
// the part after prefix, raw: no '%' (nothing encoded is taken), no query
bool om_rest(uWS::HttpRequest* req, std::string_view prefix, std::string_view* rest) {
    const std::string_view url = req->getUrl();
    if (url.size() <= prefix.size() || url.substr(0, prefix.size()) != prefix) return false;
    *rest = url.substr(prefix.size());
    return rest->find('%') == std::string_view::npos;
}
} // namespace

string WebSocketServer::load_html_content() {
    ifstream file(HTML_FILE);
    if (!file.is_open()) {
        return R"HTML(<!DOCTYPE html><html><head><title>KrakenSDR DoA - File Not Found</title></head>
<body><h1>KrakenSDR DoA with FM Audio and MUSIC DoA</h1><p>Error: Could not load kraken_doa.html</p></body></html>)HTML";
    }
    
    stringstream buffer;
    buffer << file.rdbuf();
    // The API token is deliberately NOT injected: the page is served to
    // anyone who can reach the port, so embedding it handed the token to any
    // LAN client. The user enters it in the browser once (see askForToken in
    // kraken_doa.html).
    return buffer.str();
}

void WebSocketServer::verify_ssl_certificates() {
    // The web UI's certificate (docs/dev/https-certificate.md): a CA per
    // receiver signs the server certificate. scripts/make-cert.sh keeps it
    // current before every start on Linux / macOS / Docker (run.sh, the
    // entrypoint); the same logic runs here, in-process, at EVERY start on
    // every platform (fine rule 28) - after the script it says "kept"; started
    // by hand, without the openssl CLI, or on Windows (no openssl.exe, no
    // start script) it renews and applies the scope / a new-CA request itself
    {
        tlscert::State state = tlscert::State::Kept;
        string err;
        if (!tlscert::ensure("", false, false, &state, &err)) {
            cerr << "ERROR: HTTPS certificate: " << err << endl;
        } else if (state == tlscert::State::CaCreated) {
            // every device that trusted the old CA must install this one
            cerr << "WARNING: HTTPS certificate: a new certificate authority was created (" << tlscert::CA_CRT
                 << ") - every device must install it and remove the old one (KrakenSDR DOA page: Setup Settings -> Certificate)"
                 << endl;
        } else {
            cout << "HTTPS certificate: " << tlscert::state_name(state) << endl;
        }
    }
    ifstream cert_file(SSL_CERT_FILE);
    ifstream key_file(SSL_KEY_FILE);

    if (!cert_file.good() || !key_file.good()) {
        // Runs on the web-server thread: no exit() here either (see the
        // listen-failure path below for why).
        StatusDashboard::end();
        cerr << "ERROR: Cannot read SSL certificate files" << endl;
        cerr << "kraken_doa makes " << SSL_CERT_FILE << " + " << SSL_KEY_FILE
             << " when they are missing - check that its folder is writable" << endl;
        platform::fast_exit(1);
    }
    // what the page's certificate section shows (read once: what this run serves)
    certstatus::init();
}

// a Home Screen icon (navigation.md rule M17; include/app_icons.hpp, made by tools/make_app_icon.py)
template <typename Res>
void send_app_icon(Res* res, uWS::HttpRequest* req) {
    if (!request_allowed(req)) { refuse_request(res, req); return; }
    const unsigned char* d = nullptr;
    std::size_t n = 0;
    if (!app_icons::find(req->getUrl(), d, n)) { res->writeStatus("404 Not Found")->end("not found"); return; }
    res->writeHeader("Content-Type", "image/png")
       ->writeHeader("Cache-Control", "max-age=86400")
       ->end(std::string_view(reinterpret_cast<const char*>(d), n));
}

uWS::SSLApp WebSocketServer::create_ssl_app() {
    uWS::SocketContextOptions ssl_options = {};
    ssl_options.key_file_name = SSL_KEY_FILE;
    ssl_options.cert_file_name = SSL_CERT_FILE;

    return uWS::SSLApp(ssl_options)
        .get("/opus-decoder.min.js", [](auto* res, auto* req) {
            cout << "[WebServer] Request for opus-decoder.min.js from " << req->getUrl() << endl;

            // Serve opus-decoder.min.js from the same directory as the HTML
            ifstream file("opus-decoder.min.js", ios::binary);
            if (!file.is_open()) {
                cerr << "[WebServer] ERROR: Failed to open opus-decoder.min.js" << endl;
                res->writeStatus("404 Not Found")->end("opus-decoder.min.js not found");
                return;
            }

            stringstream buffer;
            buffer << file.rdbuf();
            string js_content = buffer.str();

            cout << "[WebServer] Serving opus-decoder.min.js (" << js_content.size() << " bytes)" << endl;

            res->writeHeader("Content-Type", "application/javascript; charset=utf-8")
               ->writeHeader("Cache-Control", "no-cache")  // Disable cache during debugging
               ->end(js_content);
        })
        .get("/krakensdr-ca.crt", [](auto* res, auto* req) { send_ca_certificate(res, req); })
        // 🗺 the vendored map libraries (web_vendor/, offline-maps.md 9.5 / 9.6): read per request like the page
        .get("/vendor/*", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            vendor_send(res, offmap::vendor_get(req->getUrl(), req->getHeader("if-none-match")),
                        gzcache::accepted(req->getHeader("accept-encoding")));
        })
        .get("/krakensdr.crt", [](auto* res, auto* req) { send_ca_certificate(res, req); })   // PR #5's page
        .get("/array_calculator.html", [](auto* res, auto* /*req*/) {
            // Antenna array calculator (opened from the MUSIC DoA panel):
            // a static page, read from disk on each request like the main UI
            ifstream file("array_calculator.html", ios::binary);
            if (!file.is_open()) {
                res->writeStatus("404 Not Found")->end("array_calculator.html not found");
                return;
            }
            stringstream buffer;
            buffer << file.rdbuf();
            res->writeHeader("Content-Type", "text/html; charset=utf-8")
               ->writeHeader("Cache-Control", "no-cache")
               ->end(buffer.str());
        })
        .get("/recordings/*", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // Download a recording from the fixed doa_recordings/ folder. Only a
            // sanitized base filename is honored, so no other device files are
            // reachable. With a token configured the request must carry it
            // (the page sends X-Kraken-Token): recordings hold bearings and
            // the station location.
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            std::string url(req->getUrl());
            const std::string prefix = "/recordings/";
            std::string raw = (url.size() > prefix.size()) ? url.substr(prefix.size()) : "";
            const std::string decoded = url_decode(raw);
            std::string name = request_name_ok(decoded) ? doa_sanitize_filename(decoded) : "";
            if (name.empty()) {
                res->writeStatus("400 Bad Request")->end("Invalid filename");
                return;
            }
            stream_download(res, doa_recordings_dir() + "/" + name, name);
        })
        .get("/recording/*", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // 📼 a recording of the recorder's folder: /recording/<name> (an IQ
            // recording = one .sigmf archive) or /recording/<name>/<file>.
            // Token as for /recordings: positions, what was said
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            std::string url(req->getUrl());
            const std::string prefix = "/recording/";
            const std::string rel = url_decode(url.size() > prefix.size() ? url.substr(prefix.size()) : "");
            if (!request_name_ok(rel)) {
                res->writeStatus("404 Not Found")->end("no such recording");
                return;
            }
            auto d = std::make_shared<rec::Download>();
            std::string status, err;
            if (!rec::download(rel, d.get(), &status, &err)) {
                res->writeStatus(status)->end(err);
                return;
            }
            stream_parts(res, d);
        })
        .post("/recording_upload/*", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // 📼 a SigMF archive into the recorder's folder (open it there to play
            // it). Streamed to the disk by a thread of its own; the socket is
            // paused while that is behind
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            std::string url(req->getUrl());
            const std::string prefix = "/recording_upload/";
            const std::string name = url_decode(url.size() > prefix.size() ? url.substr(prefix.size()) : "");
            if (!request_name_ok(name)) {
                res->writeStatus("400 Bad Request")->end("not a valid recording name");
                return;
            }
            const std::string cl(req->getHeader("content-length"));
            const uint64_t len = cl.empty() ? 0 : strtoull(cl.c_str(), nullptr, 10);
            std::string status, err;
            rec::Upload* up = rec::upload_begin(name, len, &status, &err);
            if (!up) {
                res->writeStatus(status)->end(err);
                return;
            }
            struct St { rec::Upload* up; bool aborted = false; };
            auto st = std::make_shared<St>(St{up});
            res->onAborted([st]() {
                st->aborted = true;
                if (st->up) rec::upload_abort(st->up);
                st->up = nullptr;
            });
            // (as the map upload below: a slow phone link or a card busy for
            // seconds doesn't end it)
            if (loop) loop->defer([res, st]() { if (!st->aborted && st->up) up_idle(res); });
            res->onData([res, st](std::string_view chunk, bool last) {
                if (!st->up) return;
                if (!last) up_idle(res);
                bool pause = false;
                std::string e;
                if (!rec::upload_data(st->up, chunk, &pause, &e)) {
                    rec::upload_abort(st->up);
                    st->up = nullptr;
                    res->writeStatus("500 Internal Server Error")->end(e);
                    return;
                }
                if (last) {
                    rec::Upload* u = st->up;
                    st->up = nullptr;
                    rec::upload_finish(u, [res, st](bool ok, std::string msg) {
                        if (!loop) return;
                        loop->defer([res, st, ok, msg]() {
                            if (st->aborted) return;
                            res->writeStatus(ok ? "200 OK" : "422 Unprocessable Entity")->end(msg);
                        });
                    });
                    return;
                }
                if (pause) {
                    res->pause();
                    rec::upload_on_drain(st->up, [res, st]() {
                        if (!loop) return;
                        loop->defer([res, st]() { if (!st->aborted) { res->resume(); up_idle(res); } });
                    });
                }
            });
        })
        // 🗺 Offline maps (offline_maps.hpp, docs/dev/offline-maps.md section 5):
        // saved tiles; the store's work runs on its own threads
        .get("/maptiles/*", [](auto* res, auto* req) {
            if (!om_allowed(res, req)) return;
            std::string_view rest;
            std::string set;
            int z = 0;
            uint32_t x = 0, y = 0;
            if (!om_rest(req, "/maptiles/", &rest) || !offmap::parse_tile_path(rest, &set, &z, &x, &y)) {
                om_send(res, offmap::Reply{400, "bad tile path", "", false});
                return;
            }
            auto aborted = std::make_shared<bool>(false);
            res->onAborted([aborted]() { *aborted = true; });
            offmap::get_tile(set, z, x, y, om_later(res, aborted));
        })
        .post("/maptiles/*", [](auto* res, auto* req) {
            if (!om_allowed(res, req)) return;
            std::string_view rest;
            std::string set;
            int z = 0;
            uint32_t x = 0, y = 0;
            uint64_t area = 0, len = 0;
            const std::string_view none_q = req->getQuery("none");
            const bool none = none_q == "1";
            if (!om_rest(req, "/maptiles/", &rest) || !offmap::parse_tile_path(rest, &set, &z, &x, &y) ||
                !offmap::parse_uint(req->getQuery("area"), (uint64_t(1) << 53), &area) ||
                !(none_q.empty() || none_q == "0" || none)) {
                om_send(res, offmap::Reply{400, "bad tile path", "", false});
                return;
            }
            const std::string_view cl = req->getHeader("content-length");
            if (cl.empty()) { om_send(res, offmap::Reply{411, "a length is needed", "", false}); return; }
            if (!offmap::parse_uint(cl, uint64_t(1) << 40, &len)) { om_send(res, offmap::Reply{400, "bad length", "", false}); return; }
            if (len > static_cast<uint64_t>(OFFMAP_MAX_TILE_BYTES)) {
                om_send(res, offmap::Reply{413, "the tile is larger than " + std::to_string(OFFMAP_MAX_TILE_BYTES) + " bytes", "", false});
                return;
            }
            if (none != (len == 0)) {
                om_send(res, offmap::Reply{400, none ? "a no-tile mark has no body" : "no tile in the body", "", false});
                return;
            }
            struct St { std::string body; uint64_t len; };
            auto st = std::make_shared<St>(St{std::string(), len});
            st->body.reserve(static_cast<size_t>(len));
            auto aborted = std::make_shared<bool>(false);
            res->onAborted([aborted]() { *aborted = true; });
            res->onData([res, st, aborted, set, z, x, y, area, none](std::string_view chunk, bool last) {
                if (*aborted) return;
                if (st->body.size() + chunk.size() > st->len) return;   // (uWS stops at the length)
                st->body.append(chunk);
                if (!last) return;
                offmap::post_tile(set, z, x, y, static_cast<int64_t>(area), none, std::move(st->body), om_later(res, aborted));
            });
        })
        .get("/maptiles_missing/*", [](auto* res, auto* req) {
            if (!om_allowed(res, req)) return;
            std::string_view set;
            uint64_t area = 0, max = 0;
            const std::string_view who = req->getQuery("who");
            const std::string_view zq = req->getQuery("z"), bxq = req->getQuery("bx"), byq = req->getQuery("by");
            if (!zq.empty() || !bxq.empty() || !byq.empty()) {
                // one 256 x 256 block of a level as bits (section 9.5): the three together
                uint64_t z = 0, bx = 0, by = 0;
                if (!om_rest(req, "/maptiles_missing/", &set) || !offmap::valid_set_id(set) ||
                    !offmap::parse_uint(req->getQuery("area"), (uint64_t(1) << 53), &area) || !offmap::valid_who(who) ||
                    !offmap::parse_uint(zq, 22, &z) || !offmap::parse_uint(bxq, 1u << 14, &bx) || !offmap::parse_uint(byq, 1u << 14, &by)) {
                    om_send(res, offmap::Reply{400, "bad request", "", false});
                    return;
                }
                auto aborted = std::make_shared<bool>(false);
                res->onAborted([aborted]() { *aborted = true; });
                offmap::get_missing_block(std::string(set), static_cast<int64_t>(area), std::string(who), static_cast<int>(z),
                                          static_cast<uint32_t>(bx), static_cast<uint32_t>(by), om_later(res, aborted));
                return;
            }
            if (!om_rest(req, "/maptiles_missing/", &set) || !offmap::valid_set_id(set) ||
                !offmap::parse_uint(req->getQuery("area"), (uint64_t(1) << 53), &area) ||
                !offmap::parse_uint(req->getQuery("max"), 2000, &max) || max == 0 || !offmap::valid_who(who)) {
                om_send(res, offmap::Reply{400, "bad request", "", false});
                return;
            }
            auto aborted = std::make_shared<bool>(false);
            res->onAborted([aborted]() { *aborted = true; });
            offmap::get_missing(std::string(set), static_cast<int64_t>(area), static_cast<int>(max), std::string(who),
                                om_later(res, aborted));
        })
        .get("/maptiles_area/*", [](auto* res, auto* req) {
            if (!om_allowed(res, req)) return;
            std::string_view set;
            uint64_t area = 0;
            if (!om_rest(req, "/maptiles_area/", &set) || !offmap::valid_set_id(set) ||
                !offmap::parse_uint(req->getQuery("area"), (uint64_t(1) << 53), &area)) {
                om_send(res, offmap::Reply{400, "bad request", "", false});
                return;
            }
            auto aborted = std::make_shared<bool>(false);
            res->onAborted([aborted]() { *aborted = true; });
            offmap::get_area(std::string(set), static_cast<int64_t>(area), om_later(res, aborted));
        })
        .post("/maptiles_batch/*", [](auto* res, auto* req) {
            // many tiles in one request (section 9.5): the body (at most 16 MiB) is
            // collected here, then parsed, checked and stored by the store's thread
            if (!om_allowed(res, req)) return;
            std::string_view set;
            uint64_t area = 0, len = 0;
            const std::string_view who = req->getQuery("who");
            if (!om_rest(req, "/maptiles_batch/", &set) || !offmap::valid_set_id(set) ||
                !offmap::parse_uint(req->getQuery("area"), (uint64_t(1) << 53), &area) || !offmap::valid_who(who)) {
                om_send(res, offmap::Reply{400, "bad request", "", false});
                return;
            }
            const std::string_view cl = req->getHeader("content-length");
            if (cl.empty()) { om_send(res, offmap::Reply{411, "a length is needed", "", false}); return; }
            if (!offmap::parse_uint(cl, uint64_t(1) << 40, &len)) { om_send(res, offmap::Reply{400, "bad length", "", false}); return; }
            if (len > static_cast<uint64_t>(OFFMAP_MAX_BATCH_BYTES)) {
                om_send(res, offmap::Reply{413, "a batch is at most " + std::to_string(OFFMAP_MAX_BATCH_BYTES) + " bytes", "", false});
                return;
            }
            if (len == 0) { om_send(res, offmap::Reply{400, "an empty batch", "", false}); return; }
            if (!offmap::batch_begin()) { om_send(res, offmap::Reply{503, "busy: try again", "", false}); return; }
            struct St { std::string body; uint64_t len; bool handed = false; };
            auto st = std::make_shared<St>(St{std::string(), len});
            st->body.reserve(static_cast<size_t>(len));
            auto aborted = std::make_shared<bool>(false);
            res->onAborted([aborted, st]() {
                *aborted = true;
                if (!st->handed) { st->handed = true; offmap::batch_abort(); }   // (the slot back: the body never came)
            });
            res->onData([res, st, aborted, set = std::string(set), area, who = std::string(who)](std::string_view chunk, bool last) {
                if (*aborted || st->handed) return;
                if (st->body.size() + chunk.size() > st->len) return;   // (uWS stops at the length)
                st->body.append(chunk);
                if (!last) return;
                st->handed = true;
                offmap::post_batch(set, static_cast<int64_t>(area), who, std::move(st->body), om_later(res, aborted));
            });
        })
        .post("/maptiles_upload/*", [](auto* res, auto* req) {
            if (!om_allowed(res, req)) return;
            const std::string_view url = req->getUrl();
            const std::string_view prefix = "/maptiles_upload/";
            const std::string name = url.size() > prefix.size() ? url_decode(url.substr(prefix.size())) : std::string();
            const std::string_view cl = req->getHeader("content-length");
            uint64_t len = 0;
            const bool has_len = !cl.empty() && offmap::parse_uint(cl, uint64_t(1) << 50, &len);
            if (!cl.empty() && !has_len) { om_send(res, offmap::Reply{400, "bad length", "", false}); return; }
            offmap::Reply refusal;
            offmap::Upload* up = request_name_ok(name) ? offmap::upload_begin(name, has_len, len, &refusal) : nullptr;
            if (!up) {
                if (!request_name_ok(name)) refusal = offmap::Reply{400, "not a valid file name", "", false};
                om_send(res, refusal);
                return;
            }
            struct St { offmap::Upload* up; std::shared_ptr<bool> aborted; };
            auto st = std::make_shared<St>(St{up, std::make_shared<bool>(false)});
            res->onAborted([st]() {
                *st->aborted = true;
                if (st->up) offmap::upload_abort(st->up);
                st->up = nullptr;
            });
            if (loop) loop->defer([res, st]() { if (!*st->aborted && st->up) up_idle(res); });
            res->onData([res, st](std::string_view chunk, bool last) {
                if (!st->up) return;
                if (!last) up_idle(res);
                bool pause = false;
                if (!offmap::upload_data(st->up, chunk, &pause)) {
                    offmap::upload_abort(st->up);
                    st->up = nullptr;
                    *st->aborted = true;
                    om_send(res, offmap::Reply{400, "more data than announced", "", false});
                    return;
                }
                if (last) {
                    offmap::Upload* u = st->up;
                    st->up = nullptr;
                    offmap::upload_finish(u, om_later(res, st->aborted));
                    return;
                }
                if (pause) {
                    res->pause();
                    offmap::upload_on_drain(st->up, [res, st]() {
                        if (!loop) return;
                        loop->defer([res, st]() { if (!*st->aborted) { res->resume(); up_idle(res); } });
                    });
                }
            });
        })
        .post("/roads_upload/*", [](auto* res, auto* req) {
            // Road data (docs/dev/navigation.md rule S4): an OpenStreetMap extract, the raw
            // file as the body - behind the offline maps' gate (header, Host / Origin, token);
            // the store writes it on a thread of its own, this loop only hands chunks over
            if (!om_allowed(res, req)) return;
            const std::string_view url = req->getUrl();
            const std::string_view prefix = "/roads_upload/";
            const std::string name = url.size() > prefix.size() ? url_decode(url.substr(prefix.size())) : std::string();
            const std::string_view cl = req->getHeader("content-length");
            uint64_t len = 0;
            const bool has_len = !cl.empty() && offmap::parse_uint(cl, uint64_t(1) << 50, &len);
            if (!cl.empty() && !has_len) { rd_send(res, roads::Reply{400, "Bad length"}, true); return; }
            // a refusal before the body: answered at once, the body read and dropped to its end
            // (a browser reads no answer before it has sent the whole body: a connection
            // closed under it is "network error", not the sentence); the connection stays open.
            // The handler only feeds uWS's idle timer while a large body is dropped: no close
            // in it - in the read that brought the headers the answer is still in the cork buffer
            auto refuse_early = [res, has_len, len](const roads::Reply& r) {
                rd_send(res, r, !has_len);
                if (has_len && len > 0) res->onData([res](std::string_view, bool last) { if (!last) up_idle(res); });
            };
            if (!request_name_ok(name)) { refuse_early(roads::Reply{400, "Not a valid file name"}); return; }
            struct St {
                roads::UploadP up;
                bool answered = false, paused = false, last = false;
            };
            auto st = std::make_shared<St>();
            roads::Reply refusal;
            // the store's one answer (any thread): on this loop, unless the client left
            roads::Done done = [res, st](roads::Reply r) {
                if (!loop) return;
                loop->defer([res, st, r = std::move(r)]() {
                    if (st->answered) return;
                    st->answered = true;
                    st->up.reset();
                    if (st->paused) { st->paused = false; res->resume(); }
                    // (in the middle of the body: the rest is read and dropped, as above; an upload a new try
                    // replaced: closed - rule S34)
                    rd_send(res, r, r.close);
                });
            };
            st->up = roads::upload_begin(name, has_len, len, std::move(done), &refusal);
            if (!st->up) { refuse_early(refusal); return; }
            res->onAborted([st]() {
                st->answered = true;
                if (st->up) roads::upload_abort(st->up);
                st->up.reset();
            });
            // (rule S32: the timer, once the handler has returned - uWS arms its own 10 s then)
            if (loop) loop->defer([res, st]() { if (!st->answered && !st->last && !st->paused) up_idle(res); });
            res->onData([res, st](std::string_view chunk, bool last) {
                if (last) st->last = true;
                else up_idle(res);
                if (!st->up) return;   // answered: the rest of the body dropped, the connection kept (rule S4)
                bool pause = false;
                if (!roads::upload_data(st->up, chunk, &pause)) { st->up.reset(); return; }   // (its answer is on the way)
                if (last) { roads::upload_finish(st->up); return; }
                if (pause && !st->paused) {
                    st->paused = true;
                    res->pause();
                    roads::upload_on_drain(st->up, [res, st]() {
                        if (!loop) return;
                        loop->defer([res, st]() {
                            if (st->answered || !st->paused) return;
                            st->paused = false;
                            res->resume();
                            up_idle(res);
                        });
                    });
                }
            });
        })
        .get("/wb_telemetry/history", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // Wideband board telemetry sheet: the logged history of the last
            // ?range= seconds as JSON (wb_board_history_json; ?src=host: the
            // computer's own log instead of the board's). The log files
            // are read on a worker thread - a month of rows takes a while on a
            // Pi and must not stall the spectrum stream on the uWS loop.
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            const long range = strtol(std::string(req->getQuery("range")).c_str(), nullptr, 10);
            const bool host = req->getQuery("src") == "host";   // the computer, not the Wideband board
            auto aborted = std::make_shared<bool>(false);
            res->onAborted([aborted]() { *aborted = true; });
            std::thread([res, aborted, range, host]() {
                std::string body = wb_board_history_json(range > 0 ? range : 3600, host);
                if (!loop) return;
                loop->defer([res, aborted, body = std::move(body)]() {
                    if (*aborted) return;
                    res->writeHeader("Content-Type", "application/json")->writeHeader("Cache-Control", "no-store")->end(body);
                });
            }).detach();
        })
        .get("/wb_telemetry/export.csv", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // ... and the logged rows of that range as a CSV download (plain and
            // gzipped days alike; &gz=1: the download itself gzipped, .csv.gz)
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            const long range = strtol(std::string(req->getQuery("range")).c_str(), nullptr, 10);
            const bool host = req->getQuery("src") == "host";   // the computer, not the Wideband board
            const bool gz = req->getQuery("gz") == "1";
            auto aborted = std::make_shared<bool>(false);
            res->onAborted([aborted]() { *aborted = true; });
            std::thread([res, aborted, range, host, gz]() {
                std::string name;
                std::string path = wb_board_export_csv(range > 0 ? range : 3600, &name, host, gz);
                if (!loop) return;
                loop->defer([res, aborted, path = std::move(path), name = std::move(name)]() {
                    if (*aborted) return;
                    if (path.empty()) { res->writeStatus("500 Internal Server Error")->end("Cannot write the export file"); return; }
                    stream_download(res, path, name);
                });
            }).detach();
        })
        .get("/bearing_history/export", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // A span of the DoA recording (the bearing history's legacy rows) as
            // a legacy CSV / SQLite file - what a page's map replay loads
            // (bearing_history.hpp). ?t0=<epoch s>&t1=<epoch s>&track=<id|-1>&fmt=csv|sqlite.
            // Token as for /recordings: bearings and the station location.
            // Written to a temporary file on the history's export thread, then
            // streamed from it like a recording.
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            // A custom header: a request from another site (an <img>, a form, a
            // fetch without it) has none, and a cross-site fetch with it needs a
            // CORS preflight this server never grants - so only a page of this
            // receiver can start the (heavy) export. The Origin check above lets
            // a request without Origin through, and there is no token by default.
            if (req->getHeader("x-kraken-export") != "1") {
                res->writeStatus("403 Forbidden")->end("X-Kraken-Export: 1 required");
                return;
            }
            const std::string t0(req->getQuery("t0")), t1(req->getQuery("t1")), fmt(req->getQuery("fmt"));
            std::string track(req->getQuery("track"));
            if (track.empty()) track = "-1";
            bhist::Span sp;
            std::string err;
            if (!bhist::parse_span(t0 + ":" + t1 + ":" + track + ":" + (fmt.empty() ? "csv" : fmt), &sp, &err)) {
                res->writeStatus("400 Bad Request")->end(err);
                return;
            }
            // &arch=<name>: only that archive file's rows (File mode: an archive opened as a log);
            // &arch=<YYYY-MM-DD>@<store>: a day of one store, every part (rows once, in recording order);
            // &spans=<a>-<b>,...: only the rows inside these timeframes (a selection's rows, one request)
            const std::string ar(req->getQuery("arch")), sps(req->getQuery("spans"));
            if (!ar.empty()) {
                sp.arch = url_decode(ar);
                if (bhist::arch_names(sp.arch).empty()) {
                    res->writeStatus("404 Not Found")->end("no such archive");
                    return;
                }
            }
            if (!sps.empty() && !bhist::parse_spans(url_decode(sps), &sp, &err)) {
                res->writeStatus("400 Bad Request")->end(err);
                return;
            }
            // &id=<I<track>.<hex> | X<plugin>.<hex>> (an ID's heat map, 2026-12-20): only that ID's seconds, each a data
            // point of its own lobe (or its point) at its heading - the answer names it in X-Kraken-Id (a receiver
            // before ignores &id=: a page checks the header, and the status' brg_hist.ids.heat)
            const std::string idq(req->getQuery("id"));
            if (!idq.empty()) {
                sp.idh = url_decode(idq);
                if (!bhist::id_handle_ok(sp.idh) || !sp.arch.empty()) {
                    res->writeStatus("400 Bad Request")->end(sp.arch.empty() ? "id: I<track>.<hex> or X<plugin>.<hex>" : "id and arch: not together");
                    return;
                }
            }
            // &max=<rows>: at most ~that many (the replay's limit) - of each k rows of a VFO's (per track) the one
            // with the highest confidence, in time order; k in X-Kraken-Every. With track=-1 every track is thinned alike
            const std::string mx(req->getQuery("max"));
            if (!mx.empty()) {
                const long long m = strtoll(mx.c_str(), nullptr, 10);
                if (m < 1000 || m > bhist::STREAM_MAX_ROWS) {
                    res->writeStatus("400 Bad Request")->end("max must be 1000 - " + std::to_string(bhist::STREAM_MAX_ROWS));
                    return;
                }
                sp.max_rows = m;
            }
            const std::string dl = "bearings_" + std::to_string(sp.t0_ms / 1000) + "-" + std::to_string(sp.t1_ms / 1000) +
                                   (sp.track >= 0 ? "_track" + std::to_string(sp.track) : std::string()) +
                                   (sp.fmt == DoaFormat::CSV ? ".csv" : ".sqlite");
            // (atomic: the export thread reads it to stop an export nobody waits for)
            auto aborted = std::make_shared<std::atomic<bool>>(false);
            res->onAborted([aborted]() { *aborted = true; });
            const std::string idh = sp.idh;
            const bool ok = bhist::export_stream(sp, bhist::StreamDoneNote([res, aborted, dl, idh](int code, const std::string& path, int64_t rows, int64_t first, int64_t every, const std::string& note) {
                auto drop = [](const std::string& f) { std::error_code ec; std::filesystem::remove(f, ec); };
                if (!loop) { if (code == 200) drop(path); return; }
                loop->defer([res, aborted, dl, code, path, rows, first, every, drop, note, idh]() {
                    if (*aborted) { if (code == 200) drop(path); return; }
                    if (code != 200) {
                        const char* st = code == 404 ? "404 Not Found" : code == 410 ? "410 Gone" : code == 413 ? "413 Payload Too Large"
                                       : code == 503 ? "503 Service Unavailable" : code == 507 ? "507 Insufficient Storage"
                                                     : "500 Internal Server Error";
                        res->writeStatus(st)->writeHeader("Content-Type", "text/plain; charset=utf-8")->end(path);
                        return;
                    }
                    res->writeHeader("X-Kraken-Rows", std::to_string(rows));
                    res->writeHeader("X-Kraken-First", std::to_string(first));
                    res->writeHeader("X-Kraken-Every", std::to_string(every));
                    if (!idh.empty()) res->writeHeader("X-Kraken-Id", idh);
                    // (round 9, D2: blocks of an archive that did not decode were skipped - the rows are not all there)
                    if (!note.empty()) res->writeHeader("X-Kraken-Partial", note);
                    stream_download(res, path, dl);
                    // POSIX: the open file is read to its end; Windows can't
                    // remove an open file - the export thread sweeps it later
                    drop(path);
                });
            }), &err, aborted);
            if (!ok) res->writeStatus("503 Service Unavailable")->end(err);
        })
        .get("/bearing_audio", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // The audio recorded with the bearing history (bearing_audio.hpp):
            // ?track=<id>&t0=<epoch ms>&t1=<epoch ms> -> the KBA1 chunks (at most
            // 60 s; X: next_ms), &fmt=ogg -> one Ogg Opus file (<= 6 h). The
            // export route's protections: the token, the X-Kraken-Export header
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            if (req->getHeader("x-kraken-export") != "1") {
                res->writeStatus("403 Forbidden")->end("X-Kraken-Export: 1 required");
                return;
            }
            baud::Fetch f;
            std::string err;
            if (!baud::parse_fetch(std::string(req->getQuery("track")), std::string(req->getQuery("t0")), std::string(req->getQuery("t1")),
                                   std::string(req->getQuery("fmt")), &f, &err)) {
                res->writeStatus("400 Bad Request")->end(err);
                return;
            }
            auto aborted = std::make_shared<bool>(false);
            if (!f.ogg) {
                res->onAborted([aborted]() { *aborted = true; });
                const bool ok = baud::fetch(f, [res, aborted](int code, std::string body, std::string) {
                    if (!loop) return;
                    loop->defer([res, aborted, code, body = std::move(body)]() mutable {
                        if (*aborted) return;
                        if (code != 200) {
                            baud_error(res, code, body);
                            return;
                        }
                        res->writeHeader("Content-Type", "application/octet-stream");
                        res->writeHeader("Cache-Control", "no-store");
                        res->end(body);
                    });
                });
                if (!ok) res->writeStatus("503 Service Unavailable")->end("busy: too many audio requests waiting");
                return;
            }
            // fmt=ogg: planned on the reader thread, then sent a piece at a time
            auto stream = std::make_shared<std::shared_ptr<baud::OggStream>>();
            res->onAborted([aborted, stream]() {
                *aborted = true;
                baud::ogg_cancel(*stream);
            });
            const bool ok = baud::ogg_open(f, [res, aborted, stream](int code, std::string msg, std::string filename, uint64_t total,
                                                                      std::shared_ptr<baud::OggStream> s) {
                if (!loop) return;
                loop->defer([res, aborted, stream, code, msg = std::move(msg), filename = std::move(filename), total, s]() mutable {
                    if (*aborted) {
                        baud::ogg_cancel(s);
                        return;
                    }
                    if (code != 200) {
                        baud_error(res, code, msg);
                        return;
                    }
                    *stream = s;
                    stream_ogg(res, aborted, s, filename, total);
                });
            });
            if (!ok) res->writeStatus("503 Service Unavailable")->end("busy: too many audio requests waiting");
        })
        .get("/bearing_spectrum", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // The spectrum recorded for the Timeline (timeline_spectrum.hpp):
            // ?t0=<epoch ms>&t1=<epoch ms>[&src=auto|disk|ram] -> a KSP1 of the
            // chunks in that span (about 4 MB at most: next_ms). /bearing_audio's
            // protections
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            if (req->getHeader("x-kraken-export") != "1") {
                res->writeStatus("403 Forbidden")->end("X-Kraken-Export: 1 required");
                return;
            }
            tspec::Fetch f;
            std::string err;
            if (!tspec::parse_fetch(std::string(req->getQuery("t0")), std::string(req->getQuery("t1")), std::string(req->getQuery("src")), &f, &err)) {
                res->writeStatus("400 Bad Request")->end(err);
                return;
            }
            auto aborted = std::make_shared<bool>(false);
            res->onAborted([aborted]() { *aborted = true; });
            const bool ok = tspec::fetch(f, [res, aborted](int code, std::string body) {
                if (!loop) return;
                loop->defer([res, aborted, code, body = std::move(body)]() {
                    if (*aborted) return;
                    if (code != 200) {
                        baud_error(res, code, body);
                        return;
                    }
                    res->writeHeader("Content-Type", "application/octet-stream");
                    res->writeHeader("Cache-Control", "no-store");
                    res->end(body);
                });
            });
            if (!ok) res->writeStatus("503 Service Unavailable")->end("busy: too many spectrum requests waiting");
        })
        .get("/bearing_archive/*", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // An archive of the DoA recording (bearing_archive/<name>.bha: the store's
            // oldest data, compressed - bearing_archive.hpp), the file itself.
            // Token as for /recordings: bearings and the station location
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            std::string url(req->getUrl());
            const std::string prefix = "/bearing_archive/";
            const std::string name = url.size() > prefix.size() ? url_decode(url.substr(prefix.size())) : "";
            const std::string path = request_name_ok(name) ? bhist::arch_path(name) : "";
            if (path.empty()) {
                res->writeStatus("404 Not Found")->end("No such archive");
                return;
            }
            // a copy made on the copy thread (SQLite's backup: never of a file in the
            // middle of a write - bhist::arch_snapshot), sent and removed
            auto aborted = std::make_shared<std::atomic<bool>>(false);
            res->onAborted([aborted]() { *aborted = true; });
            const bool ok = bhist::arch_snapshot(name, [res, aborted, name](int code, const std::string& p) {
                auto drop = [](const std::string& f) { std::error_code ec; std::filesystem::remove(f, ec); };
                if (!loop) { if (code == 200) { drop(p); bhist::copy_release(p); } return; }
                loop->defer([res, aborted, name, code, p, drop]() {
                    if (*aborted) { if (code == 200) { drop(p); bhist::copy_release(p); } return; }
                    if (code != 200) {
                        res->writeStatus(code == 404 ? "404 Not Found" : code == 507 ? "507 Insufficient Storage" : code == 503 ? "503 Service Unavailable" : "500 Internal Server Error")
                            ->writeHeader("Content-Type", "text/plain; charset=utf-8")->end(p);
                        return;
                    }
                    // (the copy's bytes stay held while it is sent: the lease goes with the stream; the disk rule may end
                    // it - the connection closed before the body's end, the file closed and removed, the bytes given back)
                    auto cancel = std::make_shared<std::function<void()>>();
                    stream_download(res, p, name, bhist::copy_lease(p), cancel);
                    drop(p);   // (POSIX: the open file is read to its end; Windows: the next start's sweep)
                    bhist::copy_on_cancel(p, [cancel, p, drop]() {
                        if (!loop) return;
                        loop->defer([cancel, p, drop]() {
                            if (*cancel) (*cancel)();
                            drop(p);
                            bhist::copy_release(p);
                        });
                    });
                });
            });
            if (!ok) res->writeStatus("503 Service Unavailable")->end("busy: other archive downloads are being prepared");
        })
        .get("/voice_clip/*", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            // 🗣 Voice to Text: the audio clip of a transcript (<id>.opus in the
            // decoder log's voice_clips/ - only ids in the clip index). Token as
            // for /recordings: what was said.
            if (auth_required() && !token_matches(req->getHeader("x-kraken-token"))) {
                res->writeStatus("401 Unauthorized")->end("Access token required");
                return;
            }
            std::string url(req->getUrl());
            const std::string prefix = "/voice_clip/";
            const std::string name = url.size() > prefix.size() ? url.substr(prefix.size()) : "";
            const uint64_t id = strtoull(name.c_str(), nullptr, 10);
            const std::string path = id ? v2t::clip_path(id) : "";
            std::ifstream f(path, std::ios::binary);
            if (path.empty() || !f) {
                res->writeStatus("404 Not Found")->end("No such clip");
                return;
            }
            std::stringstream buf;
            buf << f.rdbuf();   // <= 25 s at 16 kbps: ~50 kB
            res->writeHeader("Content-Type", "audio/ogg")
               ->writeHeader("Cache-Control", "private, max-age=3600")
               ->end(buf.str());
        })
        // the Home Screen (navigation.md rule M17): the manifest and its icons, from memory
        .get("/manifest.webmanifest", [](auto* res, auto* req) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            res->writeHeader("Content-Type", "application/manifest+json")
               ->writeHeader("Cache-Control", "no-cache")
               ->end(web_app_manifest(auth_required()));
        })
        .get("/app-icons/*", [](auto* res, auto* req) { send_app_icon(res, req); })
        .get("/apple-touch-icon.png", [](auto* res, auto* req) { send_app_icon(res, req); })
        .get("/apple-touch-icon-precomposed.png", [](auto* res, auto* req) { send_app_icon(res, req); })
        .get("/*", [](auto* res, auto* req) {
            res->writeHeader("Content-Type", "text/html; charset=utf-8")
               ->writeHeader("Cache-Control", "no-cache, no-store, must-revalidate")
               ->writeHeader("Pragma", "no-cache")
               ->writeHeader("Expires", "0")
               ->writeHeader("Vary", "Accept-Encoding");
            // gzip'd when this version of the file has been (gz_cache.hpp): 1.1 MB instead of 3.5
            const string version = gzcache::version_of(HTML_FILE);
            if (gzcache::accepted(req->getHeader("accept-encoding"))) {
                if (const auto gz = gzcache::find(HTML_FILE, version)) {
                    res->writeHeader("Content-Encoding", "gzip")->end(*gz);
                    return;
                }
            }
            string html_content = load_html_content();
            res->end(html_content);
            gzcache::make(HTML_FILE, version, std::move(html_content));
        }).ws<PerSocketData>("/*", {
        // permessage-deflate, used for the spectrum frames (send(.., true): ~2x
        // smaller, ~0.1 ms each) and the heat maps' rasters (rdf_grid: 10x - 160x
        // smaller); audio (Opus) and the small JSON messages go uncompressed (big_text).
        // Shared compressor = no context per socket
        .compression = uWS::CompressOptions(uWS::SHARED_COMPRESSOR | uWS::SHARED_DECOMPRESSOR),
        // The largest real message is a scanner config (SCANNER_LOAD_CONFIG,
        // ~100 bytes per channel). uWS buffers a whole message before the
        // AUTH gate sees it, so this also bounds what an unauthenticated
        // client can make us hold (it was 16 MB per connection).
        .maxPayloadLength = 1024 * 1024,
        // A client that vanishes without closing (a phone leaving Wi-Fi) is
        // otherwise kept until the kernel gives up on TCP (~15 min), with
        // broadcasts piling up as backpressure. After 30 s with nothing from
        // the client uWS pings it (sendPingsAutomatically, the default) and
        // closes it if no pong follows; browsers answer pings on their own,
        // so live tabs - even idle, backgrounded ones - are never dropped.
        .idleTimeout = 30,
        .maxBackpressure = 2 * 1024 * 1024,  // 2MB - close slow clients to prevent OOM

        .upgrade = [](auto* res, auto* req, auto* context) {
            if (!request_allowed(req)) { refuse_request(res, req); return; }
            res->template upgrade<PerSocketData>(PerSocketData{},
                req->getHeader("sec-websocket-key"),
                req->getHeader("sec-websocket-protocol"),
                req->getHeader("sec-websocket-extensions"),
                context);
        },
        
        .open = [](auto* ws) {
            int count = ++ws_client_count;  // live count consumed by the status dashboard
            // Each browser gets every FFT/DoA/audio broadcast (up to 2 MB of
            // backpressure) - cap the count so a LAN host can't open hundreds.
            if (count > MAX_WS_CLIENTS) {
                std::cerr << "[WS] Refusing client: " << MAX_WS_CLIENTS << " already connected" << std::endl;
                ws->end(1013, "too many clients");  // "try again later"; .close decrements
                return;
            }
            std::cout << "[WS] Client CONNECTED! Total clients: " << count << std::endl;
            ws->getUserData()->page_serial = ++g_page_serial_next;   // (send_to_page)
            g_page_by_serial[ws->getUserData()->page_serial] = ws;

            if (auth_required()) {
                const std::string ip(ws->getRemoteAddressAsText());
                if (auth_ip_blocked(ip)) {
                    ws->end(1008, "too many failed attempts");
                    return;
                }
                if (static_cast<int>(g_pending_auth.size()) >= MAX_PENDING_AUTH) {
                    ws->end(1013, "too many unauthenticated connections");
                    return;
                }
                g_pending_auth[ws] = steady_ms();
                // Hold off subscribing/syncing until AUTH:<token> arrives.
                ws->getUserData()->authed = false;
                ws->send("{\"auth_required\":true}", uWS::TEXT);
            } else {
                // Fail-open: behave exactly as before (subscribe + sync now).
                ws->getUserData()->authed = true;
                subscribe_and_sync(ws);
            }
        },

        .message = [](auto* ws, string_view message, uWS::OpCode) {
            auto* ud = ws->getUserData();

            // --- Authentication gate (no-op when no token is configured) ---
            if (message.starts_with("AUTH:")) {
                if (!auth_required() || ud->authed) return;  // harmless no-op
                g_pending_auth.erase(ws);
                const std::string ip(ws->getRemoteAddressAsText());
                if (auth_ip_blocked(ip)) {
                    ws->end(1008, "too many failed attempts");
                    return;
                }
                if (token_matches(message.substr(5))) {
                    ud->authed = true;
                    std::cout << "[WS] Client authenticated" << std::endl;
                    subscribe_and_sync(ws);
                } else {
                    note_auth_failure(ip);
                    ws->send("{\"auth_error\":\"invalid token\"}", uWS::TEXT);
                    ws->end(1008, "unauthorized");  // policy-violation close
                }
                return;
            }
            if (auth_required() && !ud->authed) return;  // drop until authed

            // --- Per-connection stream subscription (transport-level) ---
            if (message.starts_with("SUBSCRIBE:")) {
                uint32_t mask = parse_sub_mask(message.substr(10));
                apply_subscriptions(ws, mask);
                string ack = string("{\"subscribed\":{\"fft\":")
                    + ((mask & SUB_FFT)   ? "true" : "false")
                    + ",\"audio\":" + ((mask & SUB_AUDIO) ? "true" : "false")
                    + ",\"doa\":"   + ((mask & SUB_DOA)   ? "true" : "false")
                    + ",\"video\":" + ((mask & SUB_VIDEO) ? "true" : "false") + "}}";
                ws->send(ack, uWS::TEXT);
                return;
            }

            // --- Spectrum view (transport-level, this connection only) ---
            // FFT_VIEW:<display>:<seq>:<lo Hz>:<hi Hz>:<points> - display 0 =
            // the main spectrum, 1 + ch = independent-mode tuner ch; lo / hi
            // from that display's centre (lo >= hi = the whole band). The
            // first one switches the page to type 7 frames
            if (message.starts_with("FFT_VIEW:")) {
                handle_fft_view(ws, message.substr(9));
                return;
            }
            // SWEEP_VIEW:<seq>:<lo Hz>:<hi Hz>:<points> - sweep mode's window
            // (type 10 frames; an older page never sends it)
            if (message.starts_with("SWEEP_VIEW:")) {
                handle_sweep_view(ws, message.substr(11));
                return;
            }
            // SWEEP_OVERVIEW:<points> - the whole range with each completed sweep
            // for a zoomed page's waterfall (0 = off; an older receiver ignores it)
            if (message.starts_with("SWEEP_OVERVIEW:")) {
                handle_sweep_overview(ws, message.substr(15));
                return;
            }
            // SWEEP_FULL:<1|0> - the whole range at the sweep's own bins (type 11)
            // with each completed sweep (an older receiver ignores it)
            if (message.starts_with("SWEEP_FULL:")) {
                handle_sweep_full(ws, message.substr(11));
                return;
            }
            // SWEEP_FULL_Z:<1|0> - this page inflates deflated parts of type 11
            if (message.starts_with("SWEEP_FULL_Z:")) {
                handle_sweep_full_z(ws, message.substr(13));
                return;
            }
            // WebRTC (docs/dev/webrtc.md; an older receiver ignores these)
            if (message.starts_with("RTC_OFFER:")) { handle_rtc_offer(ws, message.substr(10)); return; }
            if (message.starts_with("RTC_ON:")) { handle_rtc_on(ws, message.substr(7)); return; }
            if (message.starts_with("RTC_OFF")) { rtc_drop(ws); return; }
            // NET_STATS:<1|0> - this connection's byte counters about once a
            // second (every mode; Linux; an older receiver ignores it)
            if (message.starts_with("NET_STATS:")) {
                handle_net_stats(ws, message.substr(10));
                return;
            }
            // 🎨 BIN_DOA_VIEW:1|0 (transport-level, this connection only):
            // the page takes type 9 frames with its main view's frames
            // (bin_doa.hpp); answered with the mode's state
            if (message.starts_with("BIN_DOA_VIEW:")) {
                const bool on = message.substr(13) == "1";
                ws->getUserData()->bin_doa = on;
                if (on) g_bin_doa_sockets.insert(ws); else g_bin_doa_sockets.erase(ws);
                bin_doa::set_viewers(static_cast<int>(g_bin_doa_sockets.size()));
                ws->send(bin_doa::state_json(on), uWS::TEXT);
                return;
            }
            // 🗺 RDF_GRID_VIEW:png|raw (transport-level, this connection only: not
            // persisted, echoed or replayed): the heat maps' rasters as PNG pictures
            // or as the u8 cells (the default); anything else is ignored
            if (message.starts_with("RDF_GRID_VIEW:")) {
                const string_view v = message.substr(14);
                if (v == "png" || v == "raw") {
                    ud->rdf_png = v == "png";
                    apply_grid_view(ws);
                }
                return;
            }

            // --- Bearing history (transport-level, this connection only):
            // a histogram, the lobe at a time, a VFO's live waterfall
            if (message.starts_with("BRG_HIST_Q:") || message.starts_with("BRG_HIST_AT:") ||
                message.starts_with("BRG_HIST_LIVE:") || message.starts_with("BRG_HIST_TRACKS:") ||
                message.starts_with("BRG_HIST_IDQ:") || message.starts_with("BRG_HIST_IDT:") ||
                message.starts_with("BRG_HIST_IDW:") || message.starts_with("BRG_HIST_NEXT:") ||
                message.starts_with("BRG_HIST_ACT:") || message.starts_with("BRG_HIST_LANES:") ||
                message.starts_with("BRG_HIST_ATS:") || message.starts_with("BRG_HIST_RUNS:")) {
                bh_page_command(ws, message);
                return;
            }
            // ... and where its audio is (BRG_AUD_Q:<req>:<track>:<t0 ms>:<t1 ms>)
            if (message.starts_with("BRG_AUD_Q:")) {
                bh_audio_question(ws, message);
                return;
            }
            // ... and how loud it was (BRG_AUD_ENV:<req>:<track | L<vfo>>:<t0 ms>:<t1 ms>:<cols>)
            if (message.starts_with("BRG_AUD_ENV:")) {
                bh_audio_env(ws, message);
                return;
            }

            // Recordings (bearing_recs.hpp): the list and a delete's preview answered to the asking page; its own
            // command answered with the list and what became of the command (the status tells every page)
            if (message == "BRG_REC_LIST") {
                ws->send(brec::list_json(), uWS::TEXT);
                return;
            }
            if (message.starts_with("BRG_REC_DELQ:")) {
                // (round 4: off the loop - it opens the archive files across the span; answered to this page if it stays)
                BhPage& p = g_bh_pages.try_emplace(ws).first->second;
                if (!p.serial) p.serial = ++g_bh_serial;
                const uint64_t serial = p.serial;
                brec::delq_async(string(message.substr(13)), [ws, serial](string msg) {
                    if (!loop) return;
                    loop->defer([ws, serial, msg = std::move(msg)]() {
                        auto it = g_bh_pages.find(ws);
                        if (it == g_bh_pages.end() || it->second.serial != serial) return;   // gone meanwhile
                        ws->send(msg, uWS::TEXT);
                    });
                });
                return;
            }
            if (message.starts_with("BRG_REC_")) {
                const string why = ControlHandler::handle_page_message(message);
                const size_t c = message.find(':');
                ws->send(brec::list_json(string(message.substr(0, c)), why, true), uWS::TEXT);
                return;
            }

            // a page's own command (power commands are taken only from here)
            mobilepos::PageSocket page_sock(reinterpret_cast<uintptr_t>(ws));   // (Phone: which page sends a fix)
            g_page_serial_cur = ws->getUserData()->page_serial;   // (send_to_page: who asked)
            ControlHandler::handle_page_message(message);
            g_page_serial_cur = 0;
        },
        
        // a socket's queue drained: the next parts of its full set (SWEEP_FULL)
        .drain = [](auto* ws) {
            if (ws->getUserData()->full && sweep_mode_enabled.load(std::memory_order_relaxed))
                pump_full(ws, nullptr, sweep::grid_id());
        },

        .close = [](auto* ws, int code, string_view reason) {
            mobilepos::socket_closed(reinterpret_cast<uintptr_t>(ws));   // the page giving the phone position: at once (rule M13)
            g_page_by_serial.erase(ws->getUserData()->page_serial);
            g_pending_auth.erase(ws);
            g_spec_sockets.erase(ws);
            if (g_sweep_sockets.erase(ws)) publish_sweep_views();
            g_net_sockets.erase(ws);
            g_rtc_sockets.erase(ws);   // (its link closes with the socket's data)
            g_video_sockets.erase(ws);
            g_bh_pages.erase(ws);
            dig::set_video_wanted(!g_video_sockets.empty());
            if (g_bin_doa_sockets.erase(ws)) bin_doa::set_viewers(static_cast<int>(g_bin_doa_sockets.size()));
            int remaining = --ws_client_count;  // keep the live dashboard count in sync
            if (remaining < 0) { ws_client_count.store(0); remaining = 0; }
            std::cout << "[WS] Client DISCONNECTED! Code=" << code
                      << ", reason='" << reason << "', clients remaining: " << remaining << std::endl;
        }
    });
}

// --- http:// typed on the HTTPS port ----------------------------------------
// The web UI is HTTPS only (the browser needs a secure page for audio and the
// microphone), and a TLS listener answers plain HTTP by dropping the
// connection: http://receiver:8080 showed an empty page. Every accepted
// connection is therefore held back (uSockets' pre-open hook) until its first
// byte arrives: a TLS handshake (0x16) is handed to the HTTPS app unchanged,
// anything else gets a redirect to the same address over https.
namespace {

#ifdef _WIN32
using sniff_fd = SOCKET;
inline void sniff_close(sniff_fd fd) { closesocket(fd); }
inline int sniff_wait(sniff_fd fd, int ms) { WSAPOLLFD p{fd, POLLRDNORM, 0}; return WSAPoll(&p, 1, ms); }
#else
using sniff_fd = int;
inline void sniff_close(sniff_fd fd) { ::close(fd); }
inline int sniff_wait(sniff_fd fd, int ms) { struct pollfd p{fd, POLLIN, 0}; return ::poll(&p, 1, ms); }
#endif

std::atomic<int> sniffers{0};

void redirect_to_https(sniff_fd fd) {
    // the request head: a few hundred bytes, normally in the first segment
    std::string req;
    char buf[2048];
    for (int tries = 0; tries < 10 && req.find("\r\n\r\n") == std::string::npos && req.size() < 8192; tries++) {
        if (sniff_wait(fd, 300) <= 0) break;
        const int n = static_cast<int>(recv(fd, buf, sizeof(buf), 0));
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
    }
    // "GET /path HTTP/1.1" and "Host: name:port" - only harmless characters go into the Location header
    auto clean = [](const std::string& s, const char* extra) {
        if (s.empty() || s.size() > 1024) return false;
        for (unsigned char c : s) if (!(std::isalnum(c) || std::strchr(extra, c))) return false;
        return true;
    };
    std::string path = "/", host;
    const size_t sp1 = req.find(' '), sp2 = sp1 == std::string::npos ? sp1 : req.find(' ', sp1 + 1);
    if (sp2 != std::string::npos && sp2 < req.find('\r')) path = req.substr(sp1 + 1, sp2 - sp1 - 1);
    if (!clean(path, "/-._~%?&=+#,;:@!*'()") || path[0] != '/') path = "/";
    for (size_t at = req.find("\r\n"); at != std::string::npos; at = req.find("\r\n", at + 2)) {
        if (req.size() >= at + 8 && (req[at + 2] | 0x20) == 'h' && (req[at + 3] | 0x20) == 'o' && (req[at + 4] | 0x20) == 's' &&
            (req[at + 5] | 0x20) == 't' && req[at + 6] == ':') {
            const size_t b = req.find_first_not_of(" \t", at + 7), e = req.find('\r', at + 2);
            if (b != std::string::npos && e != std::string::npos && b < e) host = req.substr(b, e - b);
            break;
        }
    }
    std::string resp;
    if (clean(host, ".-:[]")) {
        resp = "HTTP/1.1 301 Moved Permanently\r\nLocation: https://" + host + path +
               "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    } else {
        const std::string body = "This page is served over HTTPS: open https://<this address>:" + std::to_string(net_ports::web()) + "/\n";
        resp = "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) +
               "\r\nConnection: close\r\n\r\n" + body;
    }
    // a client that reset mid-request: EPIPE, never SIGPIPE (which would end
    // kraken_doa unless something happened to ignore it). macOS has no
    // MSG_NOSIGNAL - uSockets set SO_NOSIGPIPE on the accepted socket there;
    // Windows has no SIGPIPE
#ifdef MSG_NOSIGNAL
    send(fd, resp.data(), static_cast<int>(resp.size()), MSG_NOSIGNAL);
#else
    send(fd, resp.data(), static_cast<int>(resp.size()), 0);
#endif
    sniff_close(fd);
}

// Runs on its own short-lived thread: the first byte can take a moment.
void sniff_first_byte(sniff_fd fd, std::string ip) {
    unsigned char first = 0;
    const bool got = sniff_wait(fd, 10000) > 0 && recv(fd, reinterpret_cast<char*>(&first), 1, MSG_PEEK) == 1;
    if (got && first != 0x16 && first != 0x80) {          // not a TLS record (0x80: an SSLv2-style hello)
        redirect_to_https(fd);
    } else if (got && loop) {
        loop->defer([fd, ip = std::move(ip)]() {
            if (global_ssl_app) global_ssl_app->adoptSocket(fd, ip);
            else sniff_close(fd);
        });
    } else {
        sniff_close(fd);                                   // nothing came (a port scan, a preconnect)
    }
    sniffers.fetch_sub(1, std::memory_order_acq_rel);
}

}  // namespace

void WebSocketServer::web_server_main() {
    verify_ssl_certificates();
    
    try {
        gzcache::make(HTML_FILE, gzcache::version_of(HTML_FILE), load_html_content());   // (ready for the first browser)
        auto ssl_app = create_ssl_app();
        
        // Exclusive port: uWS defaults to SO_REUSEPORT, which lets a second
        // process (another kraken_doa, or kraken_pr) bind the same port
        // silently - the kernel then splits incoming connections randomly
        // between the processes. Fail loudly instead.
        // http:// on this port is redirected to https:// (sniff_first_byte);
        // with too many connections undecided, new ones go straight to TLS.
        ssl_app.preOpen([](struct us_socket_context_t*, LIBUS_SOCKET_DESCRIPTOR fd, char* ip, int ip_len) -> LIBUS_SOCKET_DESCRIPTOR {
            if (sniffers.load(std::memory_order_acquire) >= 64) return fd;
            sniffers.fetch_add(1, std::memory_order_acq_rel);
            // uSockets' C code calls this: nothing may throw out of it (no
            // thread to be had, no memory) - that connection goes straight to TLS
            try {
                std::thread(sniff_first_byte, static_cast<sniff_fd>(fd), std::string(ip, ip + ip_len)).detach();
            } catch (...) {
                sniffers.fetch_sub(1, std::memory_order_acq_rel);
                return fd;
            }
            return fd + 1;   // "not adopted here": adoptSocket() follows once it is known to be TLS
        });
        ssl_app.listen(net_ports::web(), LIBUS_LISTEN_EXCLUSIVE_PORT, [](auto* listen_socket) {
            if (listen_socket) {
                cout << "HTTPS server listening on port " << net_ports::web() << endl;
                
                loop = uWS::Loop::get();
                // SWEEP_FULL_Z: the compressor's "a part is ready" -> the waiting sockets, on this loop
                sweep::z_set_wake([] {
                    if (loop && !g_z_wake_posted.exchange(true)) loop->defer([] { pump_full_waiting(); });
                });
                struct us_loop_t* native_loop = (struct us_loop_t*)uWS::Loop::get();
                broadcast_timer = us_create_timer(native_loop, 0, 0);
                audio_timer = us_create_timer(native_loop, 0, 0);
                doa_timer = us_create_timer(native_loop, 0, 0);
                
                us_timer_set(broadcast_timer, [](struct us_timer_t* /*timer*/) {
                    net_stats_tick();   // NET_STATS (every mode)
                    static unsigned beats = 0;
                    if (++beats % 10 == 0) for (ClientWS* ws : g_rtc_sockets) ws->getUserData()->rtc->beat();
                    // the sweep state again when heimdall's answer changed it (every
                    // page: the state is shared); the gain table heimdall applied is
                    // the one saved
                    if (const std::string g = sweep::take_gains_save(); !g.empty()) SettingsStore::record(g);
                    if (global_ssl_app && sweep::take_state_dirty()) WebSocketServer::broadcast_json_message(sweep::state_json());
                    // Sweep mode: the sweep frames only - no regular spectrum
                    // (nothing is FFT'd but the sweep's hops)
                    // load saving: 20 frames a second to the pages, or 10, 5, 3
                    static unsigned frame = 0;
                    const bool draw = frame++ % loadguard::pick(1u, 2u, 4u, 7u) == 0;
                    if (sweep_mode_enabled.load(std::memory_order_relaxed)) {
                        tspec::tap(nullptr);
                        if (draw && global_ssl_app && !g_sweep_sockets.empty()) send_sweep_views();
                        return;
                    }
                    release_full_sets();
                    if (global_ssl_app && data_ready) {
                        // built every tick (it feeds the scanners); encoded
                        // only for pages without spectrum views
                        // the snapshot every tick: the views and the AI
                        // assistant's tools read it
                        SpectrumSnapshot& snap = MessageBuilders::spectrum_snapshot();
                        const bool legacy = draw && global_ssl_app->numSubscribers(TOPIC_FFT) > 0;
                        auto message = MessageBuilders::build_fft_message(&snap, legacy);
                        MessageBuilders::note_spectrum();
                        tspec::tap(&snap);   // the Timeline's spectrum (timeline_spectrum.hpp)
                        if (!draw) return;
                        if (legacy && !message.empty())
                            global_ssl_app->publish(TOPIC_FFT, message, uWS::BINARY, true);

                        // A beamformed FFT overlay per decimator (each
                        // steered to its own DoA) if beamforming is enabled:
                        // pages without views at the old frames' spacing,
                        // the others at their own (send_spectrum_views)
                        static vector<BeamformedSpectrum> bfs;
                        size_t nbf = 0;
                        if (beamforming_enabled.load(std::memory_order_relaxed)) {
                            for (const auto& inst : decimator_manager.getAllDecimators()) {
                                if (!inst || !inst->enabled ||
                                    inst->being_deleted.load(std::memory_order_relaxed)) continue;
                                if (bfs.size() <= nbf) bfs.emplace_back();
                                if (!MessageBuilders::beamformed_spectrum(inst->id, bfs[nbf])) continue;
                                if (legacy) {
                                    const string m = MessageBuilders::build_beamformed_fft_message(bfs[nbf], 0);
                                    if (!m.empty()) global_ssl_app->publish(TOPIC_FFT, m, uWS::BINARY, true);
                                }
                                nbf++;
                            }
                        }
                        bfs.resize(nbf);
                        if (!g_spec_sockets.empty()) send_spectrum_views(snap, bfs);
                    }
                }, 50, 50);
                
                // The timer ticks at half the packet period and each tick
                // sends the packets due by the steady clock. One packet per
                // 40 ms tick ran slower than the mixer filled on BOTH
                // platforms: Windows' libuv re-arms a repeating timer from the
                // moment it ran, so late wake-ups add up (~1 %, 17 % without
                // 1 ms timers - the buffer overran, the audio dropped out);
                // Linux's timerfd doesn't drift, but uSockets reads its
                // expiration count and runs the callback ONCE - every tick a
                // busy loop missed (high CPU) was a packet never sent, so the
                // mixer's buffers fell that much further behind for good
                const int audio_timer_ms = std::max(1, static_cast<int>(round(AUDIO_PACKET_TIME_MS)) / 2);
                us_timer_set(audio_timer, [](struct us_timer_t* /*timer*/) {
                    if (!global_ssl_app) return;

                    if (!fm_enabled.load() || sweep_mode_enabled.load(std::memory_order_relaxed)) {
                        return;   // (sweep mode: nothing is demodulated)
                    }

                    static int64_t due_us = 0;
                    const int64_t now_us = chrono::duration_cast<chrono::microseconds>(
                        chrono::steady_clock::now().time_since_epoch()).count();
                    const int64_t period_us = static_cast<int64_t>(AUDIO_PACKET_TIME_MS * 1000.0f);
                    // first tick, back from a stall or from FM off: no burst of
                    // old packets (what the mixer holds meanwhile is trimmed -
                    // get_audio_buffer's latency control)
                    if (due_us == 0 || now_us - due_us > 200000) due_us = now_us;
                    int packets;
                    for (packets = 0; packets < 3 && due_us <= now_us; packets++) due_us += period_us;
                    for (int i = 0; i < packets; i++) {
                        auto audio_message = MessageBuilders::build_audio_message();
                        if (!audio_message.empty()) {
                            global_ssl_app->publish(TOPIC_AUDIO, audio_message, uWS::BINARY, false);
                            rtc_each(SUB_AUDIO, audio_message);
                        }
                    }
                }, audio_timer_ms, audio_timer_ms);
                
                us_timer_set(doa_timer, [](struct us_timer_t* /*timer*/) {
                    if (global_ssl_app && doa_enabled.load()) {
                        auto doa_message = MessageBuilders::build_multi_doa_message();
                        if (!doa_message.empty()) {
                            global_ssl_app->publish(TOPIC_DOA, doa_message, uWS::BINARY, false);
                            rtc_each(SUB_DOA, doa_message);
                        }
                    }
                }, 200, 200);

                // Digital decoder status (VFOs with a decoder on) - 4 Hz
                struct us_timer_t* digital_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(digital_timer, [](struct us_timer_t* /*timer*/) {
                    if (!global_ssl_app || !decimator_manager.anyDigitalActive()) return;
                    auto msg = MessageBuilders::build_digital_message();
                    if (!msg.empty()) global_ssl_app->publish(TOPIC_CTL, msg, uWS::TEXT, big_text(msg));
                }, 250, 250);

                // 🗺 Map: decoder map points + station location - 1 Hz
                struct us_timer_t* map_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(map_timer, [](struct us_timer_t* /*timer*/) {
                    if (!global_ssl_app) return;
                    { const string m = MessageBuilders::build_map_message(); global_ssl_app->publish(TOPIC_CTL, m, uWS::TEXT, big_text(m)); }
                    // incidents for the decoder tabs, when they changed
                    const std::string inc = MessageBuilders::build_incidents_message();
                    if (!inc.empty()) global_ssl_app->publish(TOPIC_CTL, inc, uWS::TEXT, big_text(inc));
                }, 1000, 1000);

                // 🗺 Map, mobile DF: live lobes 2 Hz + changed heat maps
                struct us_timer_t* rdf_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(rdf_timer, [](struct us_timer_t* /*timer*/) {
                    if (!global_ssl_app || global_ssl_app->numSubscribers(TOPIC_CTL) == 0) return;
                    global_ssl_app->publish(TOPIC_CTL, rdfmap::status_message(), uWS::TEXT, false);
                    // (a heat map's message is two rasters as text, 87 - 109 KB: compressed it is 0.7 - 8.5 KB -
                    // docs/dev/mobile-df.md "The rasters on the wire"; the 2 Hz status stays as it is). The
                    // pages that asked for pictures (RDF_GRID_VIEW:png) get them: 0.4 - 1.7 KB, compressed too
                    // (base64 text deflates back to about the picture's size). Each form only to its own pages
                    const bool raw = global_ssl_app->numSubscribers(TOPIC_RDF_RAW) > 0;
                    const bool png = global_ssl_app->numSubscribers(TOPIC_RDF_PNG) > 0;
                    for (const auto& m : rdfmap::grid_messages()) {
                        if (raw) global_ssl_app->publish(TOPIC_RDF_RAW, m.raw, uWS::TEXT, true);
                        if (png) global_ssl_app->publish(TOPIC_RDF_PNG, m.png, uWS::TEXT, true);
                    }
                }, 500, 500);

                // Bearing history: the live waterfall's frames to the pages
                // watching a VFO (5 Hz) + the status when it changed (1 Hz; 5 Hz
                // for a while after a command - bhn_run)
                g_bhn_timer = us_create_timer(native_loop, 0, 0);
                struct us_timer_t* bh_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(bh_timer, [](struct us_timer_t* /*timer*/) {
                    static unsigned tick = 0;
                    if (!global_ssl_app) return;
                    for (auto& [ws, p] : g_bh_pages) {
                        if (p.live_vfo < 0 || ws->getBufferedAmount() > 256 * 1024) continue;
                        for (const auto& m : bhist::live_rows(p.live_vfo, &p.seq, p.seq ? 200 : 600)) ws->send(m, uWS::BINARY, false);
                    }
                    // (one that a command's g_bhn_timer will send in a moment is left to it)
                    const bool turn = (++tick % 5 == 0 || steady_ms() < g_bhn_fast_until) && !g_bhn_due;
                    if (turn && global_ssl_app->numSubscribers(TOPIC_CTL) > 0 && bhist::status_changed())
                        global_ssl_app->publish(TOPIC_CTL, bhist::status_message(), uWS::TEXT, false);
                    // a DoA recording's file written / finished (an export, a
                    // session's last rows): every page's recordings list again
                    if (bhist::take_files_changed()) ControlHandler::handle_websocket_message("LOG_LIST");
                    // the archives' list changed (a rotation, a deletion): every page gets it again
                    if (bhist::take_arch_changed() && global_ssl_app->numSubscribers(TOPIC_CTL) > 0)
                        { const string m = bhist::arch_list_message(); global_ssl_app->publish(TOPIC_CTL, m, uWS::TEXT, big_text(m)); }
                }, 200, 200);

                // ✈ Array calibration (packets collected, the latest fit) - every 2 s
                struct us_timer_t* arraycal_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(arraycal_timer, [](struct us_timer_t* /*timer*/) {
                    if (!global_ssl_app || global_ssl_app->numSubscribers(TOPIC_CTL) == 0) return;
                    global_ssl_app->publish(TOPIC_CTL, array_cal::status_message(), uWS::TEXT, false);
                }, 2000, 2000);

                // 🗣 Voice to Text: new transcripts as they come and the live
                // rows (Live text) when they changed - every 250 ms, the new
                // transcripts first, so a final replaces its live row in the
                // same tick -; the status when it changed, once a second (a
                // connecting page asks with GET_VOICE2TEXT)
                struct us_timer_t* v2t_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(v2t_timer, [](struct us_timer_t* /*timer*/) {
                    static std::string last_status;
                    static unsigned tick = 0;
                    if (!global_ssl_app) return;
                    std::string fresh, live;
                    v2t::take_pushes(&fresh, &live);   // (one lock: a final with its row's removal)
                    if (global_ssl_app->numSubscribers(TOPIC_CTL) == 0) return;
                    if (!fresh.empty()) global_ssl_app->publish(TOPIC_CTL, fresh, uWS::TEXT, big_text(fresh));
                    if (!live.empty()) global_ssl_app->publish(TOPIC_CTL, live, uWS::TEXT, big_text(live));
                    if (tick++ % 4) return;
                    std::string st = v2t::status_message();
                    if (st != last_status) {
                        global_ssl_app->publish(TOPIC_CTL, st, uWS::TEXT, big_text(st));
                        last_status = std::move(st);
                    }
                }, 250, 250);

                // 🧪 Debug playback: status when it changed, every 2 s while
                // playing / generating
                struct us_timer_t* pb_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(pb_timer, [](struct us_timer_t* /*timer*/) {
                    if (!global_ssl_app) return;
                    const std::string m = playback::tick_message();
                    if (!m.empty()) global_ssl_app->publish(TOPIC_CTL, m, uWS::TEXT, big_text(m));
                }, 1000, 1000);

                // 📼 Recorder: status when it changed / every second while
                // recording, the recordings list when it changed
                struct us_timer_t* rec_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(rec_timer, [](struct us_timer_t* /*timer*/) {
                    if (!global_ssl_app) return;
                    for (const auto& m : rec::tick_messages()) global_ssl_app->publish(TOPIC_CTL, m, uWS::TEXT, big_text(m));
                    // Send IQ to KrakenRF: a finished recording on to its upload, the progress
                    for (const auto& m : submit::tick_messages()) global_ssl_app->publish(TOPIC_CTL, m, uWS::TEXT, big_text(m));
                }, 1000, 1000);

                // Trunk following: the state machine (grants -> voice VFOs), its
                // status on change / every second while active - trunk_follow.hpp
                struct us_timer_t* trunk_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(trunk_timer, [](struct us_timer_t* /*timer*/) { trunk::tick(); }, trunk::TICK_MS, trunk::TICK_MS);

                // 🗂 Decoder Logging status (disk space, sizes) - every 2 s
                struct us_timer_t* declog_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(declog_timer, [](struct us_timer_t* /*timer*/) {
                    if (!global_ssl_app || global_ssl_app->numSubscribers(TOPIC_CTL) == 0) return;
                    global_ssl_app->publish(TOPIC_CTL, declog::status_message(), uWS::TEXT, false);
                }, 2000, 2000);

                // System status timer - broadcasts every 500ms
                struct us_timer_t* status_timer = us_create_timer(native_loop, 0, 0);
                us_timer_set(status_timer, [](struct us_timer_t* /*timer*/) {
                    sweep_pending_auth();
                    if (global_ssl_app) {
                        auto status_message = MessageBuilders::build_system_status_message();
                        global_ssl_app->publish(TOPIC_CTL, status_message, uWS::TEXT, big_text(status_message));
                    }
                }, 500, 500);

            } else {
                // exit() is NOT safe on this thread: static destructors would
                // run while the worker threads are live and trip std::terminate
                // on their joinable std::thread objects. Restore the terminal
                // first (the TUI otherwise swallows the message), then leave
                // without destructors - same rule as main()'s shutdown path.
                StatusDashboard::end();
                cerr << "FATAL ERROR: Failed to listen on HTTPS port " << net_ports::web()
                     << " - is another kraken_doa (or kraken_pr) already using it?"
#ifdef _WIN32
                     // or a port range Hyper-V / WSL / Docker reserved (bind is refused then)
                     << " (check: netstat -ano -p tcp | findstr :" << net_ports::web()
                     << " and: netsh interface ipv4 show excludedportrange protocol=tcp)" << endl;
#else
                     << " (check: ss -tlnp | grep " << net_ports::web() << ")" << endl;
#endif
                platform::fast_exit(1);
            }
        });

        global_ssl_app = &ssl_app;
        // the AI assistant's MCP server: a second app on this loop, so its
        // control tools run on the thread every command runs on
        ai_mcp::attach();
        ssl_app.run();

    } catch (const exception& e) {
        // Same as the listen-failure path: no exit() from this thread.
        StatusDashboard::end();
        cerr << "FATAL SSL ERROR: " << e.what() << endl;
        platform::fast_exit(1);
    }
}

bool WebSocketServer::auth_enabled() { return auth_required(); }

void WebSocketServer::broadcast_json_message(const string& json) {
    if (!global_ssl_app || !loop || json.empty()) return;   // (never an empty frame: a builder with nothing to say returns "")

    // CRITICAL: uWebSockets publish() is NOT thread-safe.
    // The scanner thread (and potentially others) call this from outside the
    // event loop thread. Using loop->defer() queues the publish on the event
    // loop thread where it's safe. defer() is the ONLY thread-safe uWS method.
    string json_copy = json;
    loop->defer([json_copy = std::move(json_copy)]() {
        if (global_ssl_app) {
            global_ssl_app->publish(TOPIC_CTL, json_copy, uWS::TEXT, big_text(json_copy));
        }
    });
}

void WebSocketServer::bh_status_after_command(bool now) {
    // (any thread: the work is the loop's - bhn_run; a burst in one loop turn is queued once)
    g_bhn_ask.fetch_or(now ? 1 : 2);
    if (loop && !g_bhn_posted.exchange(true)) loop->defer([] { bhn_run(); });
}

uint64_t WebSocketServer::current_page() { return g_page_serial_cur; }

void WebSocketServer::send_to_page(uint64_t page, std::string json) {
    if (!global_ssl_app || !loop || !page || json.empty()) return;
    // (the set and the send on the uWS loop only; a page that closed meanwhile: dropped)
    loop->defer([page, json = std::move(json)]() {
        auto it = g_page_by_serial.find(page);
        if (it == g_page_by_serial.end() || it->second->getUserData()->page_serial != page) return;
        it->second->send(json, uWS::TEXT, big_text(json));
    });
}

void WebSocketServer::publish_video(string msg) {
    if (!global_ssl_app || !loop || msg.empty()) return;
    // publish() is not thread safe and the frame comes from the decoder's
    // worker thread, so defer onto the uWS loop (the only thread-safe entry).
    // A dedicated video frame can be ~1 MB - drop it for a socket whose send
    // buffer is already deep rather than queueing or closing the connection.
    constexpr unsigned VIDEO_MAX_BUFFERED = 512 * 1024;
    // permessage-deflate only for raw pixels (type-8 byte 13 = encoding 0):
    // a JPEG is already compressed, and deflating it again on the loop thread
    // costs CPU for nothing
    const bool compress = msg.size() > 13 && static_cast<uint8_t>(msg[13]) == 0;
    loop->defer([msg = std::move(msg), compress]() {
        if (!global_ssl_app) return;
        for (ClientWS* ws : g_video_sockets) {
            PerSocketData* ud = ws->getUserData();
            if (!(ud->sub_mask & SUB_VIDEO) || ws->getBufferedAmount() > VIDEO_MAX_BUFFERED) continue;
            send_live(ws, msg, compress, rtclink::VIDEO);
        }
    });
}

void WebSocketServer::doa_http_server_thread() {
    // Plain HTTP server for DOA_value.html (KrakenSDR Android app compatibility)
    // Runs on a separate thread with its own event loop
    try {
        uWS::App()
            .get("/DOA_value.html", [](auto* res, auto* req) {
                // Open to native clients (the Android app can't send the API
                // token), but only under a name this device is reached by (DNS
                // rebinding) and with no CORS header: Access-Control-Allow-
                // Origin: * let any web page in a LAN browser read the bearings
                // and the station location.
                if (!host_allowed(req->getHeader("host"))) {
                    res->writeStatus("403 Forbidden")->end("request refused");
                    return;
                }
                // Android Doppler compatibility adjustment (2026):
                // Retain a complete message per source-frame set, not per HTTP poll.
                // This handler owns its cache on the same event-loop thread.
                static std::string last_good_message;
                static std::string last_source_key;
                // Debug: the bearings go on through the noise source; a hold
                // then serves the last message without a noise-source frame
                static std::string last_clean_message;

                // "Retune calibration in progress": while the server retunes it
                // pulses the noise source, and bearings computed on that injected
                // noise/settling data are garbage, so we hold the previous values
                // until it settles. doa_is_calibrating() gates ONLY on the noise
                // source (+ a short hold for bursts), NOT phase_state — in steady
                // fixed-frequency DoA the server reports phase_state 4 (CONVERGED),
                // so a phase_state test would freeze ALL output. (Shared with the
                // DoA logger, see doa_logger.cpp.) Not with Debug on
                // (doa_display_held): then the noise-source frames are served.
                if (doa_display_held()) {
                    // Freeze: serve the last good bearings unchanged.
                    res->writeHeader("Content-Type", "text/html; charset=utf-8")
                       ->writeHeader("Cache-Control", "no-cache, no-store, must-revalidate")
                           ->end(last_clean_message);
                    return;
                }

                // Rebuild the whole legacy CSV only if a MUSIC source frame
                // changes; different HTTP polls must not invent measurements.
                auto records = capture_doa_records(doa_debug_enabled());
                std::string source_key;
                bool noise = false;
                for (const DoaRecord& rec : records) {
                    const int64_t stamp = rec.source_stamp_ms > 0
                        ? rec.source_stamp_ms : rec.timestamp_ms;
                    source_key += std::to_string(rec.decimator_id) + ":" +
                                  std::to_string(stamp) + ";";
                    noise |= rec.noise;
                }
                if (last_good_message.empty() || source_key != last_source_key) {
                    std::string message;
                    for (const DoaRecord& rec : records) {
                        message += format_doa_csv_line(rec);
                    }
                    last_good_message = std::move(message);
                    last_source_key = std::move(source_key);
                    if (!noise) last_clean_message = last_good_message;
                }

                res->writeHeader("Content-Type", "text/html; charset=utf-8")
                   ->writeHeader("Cache-Control", "no-cache, no-store, must-revalidate")
                   ->end(last_good_message);
            })
            .get("/*", [](auto* res, auto* /*req*/) {
                res->writeStatus("404 Not Found")->end("Not found");
            })
            .listen(net_ports::doa_http(), LIBUS_LISTEN_EXCLUSIVE_PORT, [](auto* listen_socket) {
                if (listen_socket) {
                    cout << "DOA HTTP server listening on http://localhost:" << net_ports::doa_http() << "/DOA_value.html" << endl;
                } else {
                    cerr << "WARNING: Failed to listen on HTTP port " << net_ports::doa_http() << " for DOA_value.html" << endl;
                }
            }).run();
    } catch (const exception& e) {
        cerr << "DOA HTTP server error: " << e.what() << endl;
    }
}