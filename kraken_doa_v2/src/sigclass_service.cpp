// Signal ID: the signal classifier at runtime - see include/sigclass_service.hpp
// and docs/dev/signal-classifier.md

#include "sigclass_service.hpp"
#include "load_guard.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#endif

#include "config.hpp"
#include "doa_logger.hpp"   // doa_is_calibrating()
#include "globals.hpp"
#include "networking/data_receiver.hpp"
#include "networking/websocket_server.hpp"
#include "sigclass/sigclass.hpp"
#include "sigclass_rules.hpp"
#include "sweep.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

// EDGE_CLIP: the part of each tuner's band the spectrum shows (and the
// wideband-scan stitch is built from), 0.1 .. 1 (main.cpp)
extern std::atomic<float> current_edge_clip;

namespace sigsvc {

std::atomic<bool> g_armed{false};

namespace {

// --- tuning knobs -----------------------------------------------------------
// analysis time <= this share of the wall time (one core); the cycle period
// (capture + analysis + rest) follows the measured analysis time
constexpr double CPU_SHARE = 0.04;
constexpr double MIN_PERIOD_S = 1.0, MAX_PERIOD_S = 10.0;
// a track not seen for this long is dropped: long enough that a bursty
// signal (a pager, a DMR repeater between overs) keeps its label between
// bursts, and that independent mode's round over 8 tuners at the longest
// period still revisits each before its tracks go
constexpr double TRACK_EXPIRE_S = 45.0;
// S1: a settled track (>= KNOWN_HITS hits, its label sure) is not classified
// again in every look - the detector still finds it, the tracker keeps it - only
// in one of KNOWN_REFRESH looks of its band (its evidence still moves); a look then
// costs little more than the detector, the period shrinks and new signals are
// looked at sooner. SETTLED_SKIP is the default; KRAKEN_SIGCLASS_SETTLED=0 / 1
// overrides it (read once, at the worker's start: A/B tests). See known_bands
// in worker() and docs/dev/signal-classifier.md (Runtime, S1). OFF since the
// speed merge (2026-11-24): its acceptance failed - a refresh look moves the
// frozen evidence like one ordinary look, so a sure label that the next
// looks would revise stays ~4x as many looks (an MPT1327 control channel
// held as a SURE "DMR" for 25 looks where every-look classification had
// it unsure, then MPT1327), and one strict playback run of three lost a label
// (UAT, 27 of 28). The numbers are in the doc
constexpr bool SETTLED_SKIP = false;
constexpr int KNOWN_HITS = 3, KNOWN_REFRESH = 4;
// ... and only a track that surely survives the look (its tracker's expiry and
// the ceiling, with this much to spare for the capture and the analysis)
constexpr double KNOWN_MARGIN_S = 10.0;
// clean packets after the last one used before a snapshot counts: heimdall's
// noise flag trails the samples by up to 2 packets (bearing-spectrum.md)
constexpr int TRAIL_PACKETS = 3;
// a capture that has not completed by then: no data (heimdall stopped?)
constexpr int CAPTURE_TIMEOUT_MS = 4000;
// after a retune: the tuner's settling packets are not used
constexpr int SETTLE_MS = 500;
// the noise source seen by the tap within this: still calibrating
constexpr int64_t NOISE_HOLD_MS = 1500;
// broadcasts at most this often; an unchanged list is refreshed this often
constexpr int64_t SEND_MIN_MS = 500, SEND_REFRESH_MS = 5000;
// tracks sent at most (the most recently seen first)
constexpr size_t MAX_TRACKS_SENT = 200;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
double now_s() { return static_cast<double>(now_ms()) / 1000.0; }

std::string num(double v, int prec) {
    if (!is_finite_value(v)) return "null";
    char b[48];
    std::snprintf(b, sizeof b, "%.*f", prec, v);
    return b;
}
std::string str_or_null(const std::string& s) { return s.empty() ? "null" : "\"" + json_escape(s) + "\""; }

// --- worker <-> everyone ----------------------------------------------------
std::atomic<bool> g_enabled{false}, g_stop{false};
std::mutex g_mu;                 // g_cv, g_done, g_wake
std::condition_variable g_cv;
bool g_done = false;             // the armed capture ended (any result)
bool g_wake = false;             // enable / disable / stop
std::thread* g_thread = nullptr;
std::atomic<int64_t> g_noise_ms{0};   // the tap's last noise-source packet

// --- the capture (the receiver thread owns it while g_armed) ---------------
enum Result { CAP_NONE, CAP_OK, CAP_NOISE, CAP_RETUNE, CAP_LAYOUT, CAP_CANCEL };
struct Cap {
    std::vector<uint8_t> buf;   // sized once (2 x NOMINAL_SNAPSHOT_SAMPLES)
    size_t need = 0, have = 0;  // bytes
    int ch = 0;
    bool first = true;
    uint32_t channels = 0;
    float freq = 0.0f;          // the channel's header frequency
    int trail = -1;             // -1 filling, else clean packets since full
    Result result = CAP_NONE;
    uint64_t gaps = 0;
};
std::mutex g_cap_mu;   // taken by the tap only while armed; never with g_mu held by the worker
Cap g_cap;

// --- sweep mode (R2): one snapshot per tuner of the held round, all at once ---------------
// LOOK_PACKETS: the packets that hold a snapshot + 2 spare (a flagged packet, a gap)
constexpr int LOOK_PACKET_SAMPLES = 16384;   // heimdall's 8091 packets
constexpr int LOOK_PACKETS = static_cast<int>((sigclass::NOMINAL_SNAPSHOT_SAMPLES + LOOK_PACKET_SAMPLES - 1) / LOOK_PACKET_SAMPLES) + 2;
constexpr int LOOK_HOLD_MS = static_cast<int>((static_cast<int64_t>(LOOK_PACKETS) * LOOK_PACKET_SAMPLES * 1000 + 1200000) / 2400000);   // 519
// R2b: heimdall's ceiling on a request's packets (SWEEP_LOOK_PACKETS_MAX, heimdall_v2/config.h: the packets of its
// 5000 ms longest dwell); a request asks LOOK_PACKETS + one dwell's packets (rules::look_request_packets)
constexpr int LOOK_PACKETS_MAX = 733;
constexpr double HOLD_SHARE = 0.15;          // R6: holds take at most this share of the time
// R6: the analysis share in sweep mode (nothing is demodulated or decoded there; at the other modes' 4 % a
// Pi would take a hold every 12 s) - with no floor per snapshot (rules::ModeBudgets)
constexpr double SWEEP_CPU_SHARE = 0.15;
constexpr double HOP_TOL_HZ = 1500.0;        // the sweep engine's own: a header frequency this close to a hop centre is on it
struct MChan {
    int ch = 0;                 // the tuner (= its channel in the packet)
    int hop = -1;               // the hop it must be on (any: the hop it is on now)
    bool any = false;           // R3 paused: any hop of its block [blo, bhi)
    int blo = 0, bhi = 0;
    size_t have = 0;            // bytes of the current run
    bool done = false;
    int64_t run_ms = 0;         // when the current run began (the hold's start, as the tap sees it)
    // (tests, I5: the run's first / last packet - the data receiver's whole-packet number - its 8091 counter at
    // both ends, its header frequency)
    uint64_t seq0 = 0, seq1 = 0;
    uint32_t fcc0 = 0, fcc1 = 0;
    float f = 0.0f;
    std::vector<uint8_t> buf;   // sized once (NOMINAL_SNAPSHOT_SAMPLES x 2), allocated on first use
};
struct MCap {
    bool on = false;            // the multi-channel capture is the armed one
    std::vector<MChan> c;       // (capacity kept: the buffers stay)
    int n = 0;                  // channels in use
    double f0 = 0, step = 0;
    bool first = true;
    uint32_t channels = 0;
    bool rounds = false;        // the plan has more than one round: a round change breaks every tuner's run
};
MCap g_mcap;   // g_cap_mu; its buffers are the worker's while not armed

// --- sweep mode: what goes to heimdall (R1, R12) --------------------------------------------------
// One command only: set_sweep_look. Sent under g_cmd_mu, and only while the receiver is in sweep mode
// and no mode command away from it has been issued (before_mode_command): nothing reaches heimdall
// in any other mode
std::mutex g_cmd_mu;
std::atomic<bool> g_look_standing{false};   // a request of ours may stand at heimdall
std::atomic<int> g_cmd_mode{-1};            // the mode the latest OPERATING_MODE asked (-1: none yet)
std::atomic<int> g_look_cap{0};             // heimdall has set_sweep_look: 1 yes, -1 no (an older one), 0 not known
std::atomic<int64_t> g_look_asked_ms{0};    // when we last asked (the "Unknown command" window)
std::atomic<uint64_t> g_looks_sent{0}, g_looks_cancelled{0}, g_look_errors{0};
// R12b: what heimdall made of our latest ask, from its control lines (ingest_control_reply). Its replies and its
// status broadcasts go out in the order they were made (both under its clients_mutex), so a status line after
// the reply to our ask shows the state after the ask: one with no look standing means the request is over
enum HmLook { HM_NONE, HM_ASKED, HM_TAKEN, HM_GONE, HM_REFUSED };
std::atomic<int> g_hm_look{HM_NONE};
std::atomic<int> g_ask_round{-1}, g_ask_packets{0};   // our latest ask (its reply: rules::look_reply_taken)

bool sweep_cmd_allowed() {   // (g_cmd_mu held)
    const int m = g_cmd_mode.load();
    return operating_mode_index() == 3 && (m < 0 || m == 3);
}
std::string look_cmd(int round, int packets) {
    if (packets <= 0) return "{\"command\":\"set_sweep_look\",\"packets\":0}";
    return "{\"command\":\"set_sweep_look\",\"round\":" + std::to_string(round) + ",\"packets\":" + std::to_string(packets) + "}";
}
// KRAKEN_SIGCLASS_SWEEP_LOG=1: one stdout line per command, hold and look in sweep mode (tests)
const bool g_swlog = [] {
    const char* e = std::getenv("KRAKEN_SIGCLASS_SWEEP_LOG");
    return e && *e == '1';
}();
#define SWLOG(expr)                                                                          \
    do {                                                                                     \
        if (g_swlog) {                                                                       \
            std::ostringstream swlog_o;                                                      \
            swlog_o << "SWLOG " << now_ms() << ' ' << expr;                                  \
            std::cout << swlog_o.str() << std::endl;                                         \
        }                                                                                    \
    } while (0)
// KRAKEN_SIGCLASS_SNAP_DUMP=<dir> (tests): each analysed snapshot's bytes (cu8) to <dir>/snap_<n>.cu8 and one line
// of what it was and what the analysis found to <dir>/snaps.jsonl - at most KRAKEN_SIGCLASS_SNAP_DUMP_MAX (40)
// snapshots. The worker's thread, after the analysis
const std::string g_snap_dump = [] {
    const char* e = std::getenv("KRAKEN_SIGCLASS_SNAP_DUMP");
    return std::string(e ? e : "");
}();
void snap_dump(const uint8_t* buf, const std::string& meta, const std::vector<sigclass::Scored>& res) {
    static int n = 0;
    static const int max_n = [] {
        const char* e = std::getenv("KRAKEN_SIGCLASS_SNAP_DUMP_MAX");
        return e ? std::max(0, std::atoi(e)) : 40;
    }();
    if (g_snap_dump.empty() || n >= max_n) return;
    const std::string name = "snap_" + std::to_string(n++) + ".cu8";
    if (FILE* f = std::fopen((g_snap_dump + "/" + name).c_str(), "wb")) {
        std::fwrite(buf, 1, 2 * sigclass::NOMINAL_SNAPSHOT_SAMPLES, f);
        std::fclose(f);
    }
    std::ostringstream o;
    o << "{\"file\":\"" << name << "\",\"t_ms\":" << now_ms() << "," << meta << ",\"det\":[";
    for (size_t i = 0; i < res.size(); i++)
        o << (i ? "," : "") << "[" << std::fixed << std::setprecision(1) << res[i].det.offset_hz << "," << res[i].det.bw_hz << ","
          << res[i].det.snr_db << "," << res[i].det.duty << "," << res[i].det.view << "," << res[i].best << "," << std::setprecision(3)
          << res[i].best_p << "]";
    o << "]}\n";
    if (FILE* f = std::fopen((g_snap_dump + "/snaps.jsonl").c_str(), "ab")) {
        std::fputs(o.str().c_str(), f);
        std::fclose(f);
    }
}
// ask heimdall to hold round r for `packets` (false: not in sweep mode any more - nothing sent)
bool send_look(int round, int packets) {
    std::lock_guard<std::mutex> lk(g_cmd_mu);
    if (!sweep_cmd_allowed()) return false;
    sweep::set_look_standing(true);   // (R7: from now on a hop is measured from its plan's packets)
    g_look_standing.store(true);
    g_ask_round.store(round);
    g_ask_packets.store(packets);
    g_hm_look.store(HM_ASKED);
    g_look_asked_ms.store(now_ms());
    g_looks_sent.fetch_add(1);
    SWLOG("cmd look round " << round);   // (its packets: the "pace" line before it)
    DataReceiver::send_control_command_on(look_cmd(round, packets));
    return true;
}
// our request is over: done by heimdall (the snapshot came), or dropped by it (a plan change)
void look_over() {
    std::lock_guard<std::mutex> lk(g_cmd_mu);
    g_look_standing.store(false);
    g_hm_look.store(HM_NONE);
    sweep::set_look_standing(false);
}
// cancel a standing request - only while still in sweep mode (R1)
void cancel_look() {
    std::lock_guard<std::mutex> lk(g_cmd_mu);
    g_hm_look.store(HM_NONE);
    if (!g_look_standing.exchange(false)) return;
    sweep::set_look_standing(false);
    if (!sweep_cmd_allowed()) {
        SWLOG("cancel not sent (out of sweep mode)");
        return;
    }
    g_looks_cancelled.fetch_add(1);
    SWLOG("cmd cancel");
    DataReceiver::send_control_command_on(look_cmd(0, 0));
}

void finish_locked(Result r) {   // g_cap_mu held
    g_cap.result = r;
    g_armed.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_done = true;
    }
    g_cv.notify_all();
}

// --- the class table (the model's metadata) --------------------------------
struct ClassMeta {
    std::string id, name, family, plugin, demod;
    double bw_hz = NAN;
    double min_p = NAN;           // the class's own "sure" threshold (NaN: the model's min_confidence)
    bool burst = false, unknown = false, fills_band = false, hidden = false;
};
struct Table {
    std::vector<ClassMeta> classes;
    const ClassMeta* find(const std::string& id) const {
        for (const auto& c : classes)
            if (c.id == id) return &c;
        return nullptr;
    }
};

// position just past the JSON value starting at p (strings, nesting)
size_t skip_value(const std::string& j, size_t p) {
    if (p >= j.size()) return p;
    if (j[p] == '"') {
        std::string tmp;
        return json_read_string(j, p, tmp);
    }
    if (j[p] == '{' || j[p] == '[') {
        int depth = 0;
        while (p < j.size()) {
            const char c = j[p];
            if (c == '"') {
                std::string tmp;
                p = json_read_string(j, p, tmp);
                continue;
            }
            if (c == '{' || c == '[') depth++;
            else if (c == '}' || c == ']') {
                depth--;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return p;
    }
    while (p < j.size() && j[p] != ',' && j[p] != '}' && j[p] != ']') p++;
    return p;
}

// "classes": [ {...}, ... ] of the metadata's top-level object -> the table
// (only the keys the pages get; anything else is ignored)
std::shared_ptr<const Table> parse_table(const std::string& meta) {
    auto t = std::make_shared<Table>();
    // find the top-level key "classes"
    int depth = 0;
    size_t p = 0, arr = std::string::npos;
    while (p < meta.size() && arr == std::string::npos) {
        const char c = meta[p];
        if (c == '"') {
            std::string tok;
            p = json_read_string(meta, p, tok);
            size_t q = p;
            while (q < meta.size() && std::isspace(static_cast<unsigned char>(meta[q]))) q++;
            if (depth == 1 && q < meta.size() && meta[q] == ':' && tok == "classes") {
                q++;
                while (q < meta.size() && std::isspace(static_cast<unsigned char>(meta[q]))) q++;
                if (q < meta.size() && meta[q] == '[') arr = q;
                else break;
            }
            continue;
        }
        if (c == '{' || c == '[') depth++;
        else if (c == '}' || c == ']') depth--;
        p++;
    }
    if (arr == std::string::npos) return t;
    p = arr + 1;
    while (p < meta.size()) {
        while (p < meta.size() && (std::isspace(static_cast<unsigned char>(meta[p])) || meta[p] == ',')) p++;
        if (p >= meta.size() || meta[p] == ']') break;
        const size_t e = skip_value(meta, p);
        if (meta[p] == '{') {
            const std::string obj = meta.substr(p, e - p);
            ClassMeta m;
            std::string v;
            if (json_find(obj, "id", v)) m.id = v;
            if (json_find(obj, "name", v)) m.name = v;
            if (json_find(obj, "family", v)) m.family = v;
            if (json_find(obj, "plugin", v) && v != "null") m.plugin = v;
            if (json_find(obj, "demod", v) && v != "null") m.demod = v;
            if (json_find(obj, "bw_hz", v) && v != "null") {
                char* end = nullptr;
                const double d = std::strtod(v.c_str(), &end);
                if (end != v.c_str() && is_finite_value(d) && d > 0) m.bw_hz = d;
            }
            if (json_find(obj, "min_p", v) && v != "null") {
                char* end = nullptr;
                const double d = std::strtod(v.c_str(), &end);
                if (end != v.c_str() && is_finite_value(d) && d >= 0.0 && d <= 1.01) m.min_p = d;
            }
            if (json_find(obj, "burst", v)) m.burst = v == "true";
            if (json_find(obj, "unknown", v)) m.unknown = v == "true";
            if (json_find(obj, "fills_band", v)) m.fills_band = v == "true";
            if (json_find(obj, "hidden", v)) m.hidden = v == "true";   // e.g. none: never shown
            if (!m.id.empty()) t->classes.push_back(std::move(m));
        }
        if (e <= p) break;
        p = e;
    }
    return t;
}

// a track's band edges: the core's own when its Track has them, else the
// centre +- half the bandwidth
template <class T>
void track_band(const T& k, double& lo, double& hi) {
    if constexpr (requires { k.lo_hz; k.hi_hz; }) {
        lo = k.lo_hz;
        hi = k.hi_hz;
    } else {
        lo = k.centre_hz - 0.5 * k.bw_hz;
        hi = k.centre_hz + 0.5 * k.bw_hz;
    }
}

// --- the published state (the uWS thread reads it) -------------------------
struct PubTrack {
    int64_t id = 0;               // the run's own (rules::follow_ids, INV-I: never reused, kept over a regroup)
    int tuner = 0;                // its tracker (coherent: 0)
    double hz = 0, bw = 0, lo = 0, hi = 0;
    double seen_real = 0;         // when it was last seen (now_s clock)
    bool fresh = false;           // seen in its tuner's latest snapshot (age 0)
    bool sent = false;            // its id was in the previous list (the overlap rule's sticky view, INV-K)
    float snr = 0, duty = 0, p = 0;
    bool burst = false, wide = false, unknown = false;
    int hits = 0;
    std::string cls, name, family, plugin, demod;
    double vbw = NAN;
    double min_p = NAN;           // its class's own sure threshold (null: min_confidence)
    struct Alt {
        std::string id, name;
        float p = 0;
    } alt[2];
    int n_alt = 0;
    // sweep mode (R8 - R11): its hop, that hop's band, band-filling (R10), the age the merge reads
    int hop = -1;
    double band_lo = 0, band_hi = 0;
    bool fill = false;
    double age = 0;
};
std::mutex g_st_mu;
int g_model_state = 0;            // 0 not tried, 1 loaded, 2 refused / missing
std::string g_reason;             // why unavailable
std::string g_parked;             // why no captures now ("" = running)
double g_analyze_ms = 0, g_period_ms = 0;
double g_min_conf = NAN;          // the model's "min_confidence" (NaN: none)
uint64_t g_snapshots = 0;
std::vector<uint64_t> g_looks;    // snapshots per tuner since the mode / the switch-on (coherent: [0])
std::vector<PubTrack> g_tracks;
std::string g_last_sig;           // the last broadcast's signature (no ages)
int64_t g_last_sent_ms = 0;
bool g_pending = false;           // a change waiting for SEND_MIN_MS

// one track's JSON object (the tracks list and the sweep's)
void track_json(std::ostream& o, const PubTrack& k, double t) {
    // age: 0 while its tuner's latest snapshot had it (with tuners in
    // turn a round can take a minute), else the time since it was seen
    const double age = k.fresh ? 0.0 : std::max(0.0, t - k.seen_real);
    o << "{\"id\":" << k.id << ",\"hz\":" << num(k.hz, 0) << ",\"bw\":" << num(k.bw, 0)
      << ",\"lo\":" << num(k.lo, 0) << ",\"hi\":" << num(k.hi, 0) << ",\"tuner\":" << k.tuner
      << ",\"snr\":" << num(k.snr, 1) << ",\"duty\":" << num(k.duty, 2) << ",\"burst\":" << (k.burst ? "true" : "false")
      << ",\"wide\":" << (k.wide ? "true" : "false") << ",\"cls\":" << str_or_null(k.cls)
      << ",\"name\":" << str_or_null(k.name) << ",\"family\":" << str_or_null(k.family) << ",\"p\":" << num(k.p, 3)
      << ",\"alt\":[";
    for (int a = 0; a < k.n_alt; a++)
        o << (a ? "," : "") << "[\"" << json_escape(k.alt[a].id) << "\"," << num(k.alt[a].p, 3) << ",\""
          << json_escape(k.alt[a].name) << "\"]";
    o << "],\"plugin\":" << str_or_null(k.plugin) << ",\"demod\":" << str_or_null(k.demod)
      << ",\"vbw\":" << num(k.vbw, 0) << ",\"min_p\":" << num(k.min_p, 3) << ",\"age\":" << num(age, 1) << ",\"hits\":" << k.hits
      << ",\"unknown\":" << (k.unknown ? "true" : "false") << "}";
}
void track_sig(std::ostream& s, const PubTrack& k) {
    s << k.id << ':' << k.cls << ':' << std::lround(k.p * 50) << ':' << std::llround(k.hz / 200) << ':'
      << std::llround(std::log(std::max(k.bw, 1.0)) * 10) << ':' << k.fresh << ';';
}

// sweep mode's part of the state (C3; the worker writes it, g_st_mu)
int g_sw_looked = 0, g_sw_busy = 0;
std::vector<PubTrack> g_sw_tracks;
// R11: at most this many tracks, and the message within this many bytes
constexpr size_t SWEEP_MAX_TRACKS_SENT = 400;
constexpr size_t SWEEP_MAX_MESSAGE_BYTES = 100000;
// hold_ms: what one look asks of heimdall - 0 when no hold is needed (R3: one round, or paused) or
// none can be asked (an older heimdall)
int hold_ms_now() {
    if (sweep::plan_rounds() <= 1 || !sweep::running() || g_look_cap.load() < 0) return 0;
    return LOOK_HOLD_MS;
}

std::string build_json_locked(std::string* sig) {
    const double t = now_s();
    const bool on = g_enabled.load();
    // in sweep mode `tracks` is always [] (an older page's row click would tune a VFO - C3) and
    // the labels go in "sweep"; the key only in sweep mode
    const bool sweep_mode = operating_mode_index() == 3;
    std::ostringstream o, s;
    o << "{\"sigclass\":{\"enabled\":" << (on ? "true" : "false")
      << ",\"available\":" << (g_model_state != 2 ? "true" : "false") << ",\"reason\":\"" << json_escape(g_reason)
      << "\",\"parked\":\"" << json_escape(on ? g_parked : "") << "\",\"analyze_ms\":" << num(g_analyze_ms, 1)
      << ",\"period_ms\":" << num(g_period_ms, 0)
      << ",\"duty\":" << num(g_period_ms > 0 ? g_analyze_ms / g_period_ms : 0.0, 4) << ",\"snapshots\":" << g_snapshots
      << ",\"looks\":[";
    for (size_t i = 0; i < g_looks.size(); i++) o << (i ? "," : "") << g_looks[i];
    o << "],\"min_confidence\":" << num(g_min_conf, 3) << ",\"tracks\":[";
    s << on << '|' << g_model_state << '|' << g_reason << '|' << (on ? g_parked : "") << '|';
    bool first = true;
    static const std::vector<PubTrack> none;   // (off: no tracks)
    for (const PubTrack& k : on && !sweep_mode ? g_tracks : none) {
        o << (first ? "" : ",");
        track_json(o, k, t);
        track_sig(s, k);
        first = false;
    }
    o << "]";
    if (sweep_mode) {
        const int hold = hold_ms_now();
        o << ",\"sweep\":{\"hold_ms\":" << hold << ",\"share\":" << num(HOLD_SHARE, 2) << ",\"steps\":" << sweep::plan_hops()
          << ",\"looked\":" << (on ? g_sw_looked : 0) << ",\"busy\":" << (on ? g_sw_busy : 0) << ",\"tracks\":[";
        s << "|sw|" << hold << '|' << sweep::plan_hops() << '|' << (on ? g_sw_looked : 0) << '|' << (on ? g_sw_busy : 0) << '|';
        first = true;
        for (const PubTrack& k : on ? g_sw_tracks : none) {
            o << (first ? "" : ",");
            track_json(o, k, t);
            track_sig(s, k);
            first = false;
        }
        o << "]}";
    }
    o << "}}";
    if (sig) *sig = s.str();
    return o.str();
}

// tell the pages: a change goes out at once unless one went out within
// SEND_MIN_MS (then the worker sends it soon - flush_pending); an unchanged
// state only every SEND_REFRESH_MS (the ages, the analysis numbers)
void publish(bool force) {
    std::string msg;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        std::string sig;
        const std::string j = build_json_locked(&sig);
        const int64_t t = now_ms();
        const bool changed = sig != g_last_sig;
        if (!force && !changed && t - g_last_sent_ms < SEND_REFRESH_MS) return;
        if (!force && t - g_last_sent_ms < SEND_MIN_MS) {
            g_pending = true;
            return;
        }
        g_pending = false;
        g_last_sig = sig;
        g_last_sent_ms = t;
        msg = j;
    }
    WebSocketServer::broadcast_json_message(msg);
}
void flush_pending() {
    bool p;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        p = g_pending && now_ms() - g_last_sent_ms >= SEND_MIN_MS;
    }
    if (p) publish(false);
}
void set_parked(const std::string& why) {
    bool changed;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        changed = g_parked != why;
        g_parked = why;
    }
    if (changed) publish(false);
}
void clear_tracks_pub() {
    std::lock_guard<std::mutex> lk(g_st_mu);
    g_tracks.clear();
    g_looks.clear();
    g_sw_tracks.clear();
}

// --- the worker ---------------------------------------------------------------
// waits until `ms` passed, or enable / disable / stop (true = woken); sends a
// pending broadcast meanwhile
bool rest(int64_t ms) {
    const int64_t end = now_ms() + std::max<int64_t>(0, ms);
    const int mode0 = operating_mode_index();
    while (!g_stop.load()) {
        const int64_t left = end - now_ms();
        if (left <= 0) return false;
        std::unique_lock<std::mutex> lk(g_mu);
        if (g_cv.wait_for(lk, std::chrono::milliseconds(std::min<int64_t>(left, 100)), [] { return g_wake; })) {
            g_wake = false;
            return true;
        }
        lk.unlock();
        // an operating-mode change: the old mode's tracks must leave the
        // pages now, not after this rest (up to a period, 10 s)
        if (operating_mode_index() != mode0) return true;
        flush_pending();
    }
    return true;
}

void cancel_capture() {
    std::lock_guard<std::mutex> lk(g_cap_mu);
    if (g_armed.load()) {
        g_cap.result = CAP_CANCEL;
        g_armed.store(false, std::memory_order_release);
    }
}

// arm the tap on channel ch and wait for the result
Result capture(int ch) {
    {
        std::lock_guard<std::mutex> lk(g_cap_mu);
        g_mcap.on = false;
        Cap& c = g_cap;
        c.need = 2 * sigclass::NOMINAL_SNAPSHOT_SAMPLES;
        if (c.buf.size() < c.need) c.buf.resize(c.need);
        c.have = 0;
        c.ch = ch;
        c.first = true;
        c.channels = 0;
        c.freq = 0.0f;
        c.trail = -1;
        c.result = CAP_NONE;
        {
            std::lock_guard<std::mutex> lk2(g_mu);
            g_done = false;
        }
        g_armed.store(true, std::memory_order_release);
    }
    const int64_t end = now_ms() + CAPTURE_TIMEOUT_MS;
    const int mode0 = operating_mode_index();
    for (;;) {
        std::unique_lock<std::mutex> lk(g_mu);
        const bool got = g_cv.wait_for(lk, std::chrono::milliseconds(100), [] { return g_done || g_wake || g_stop.load(); });
        const bool done = g_done;
        if (!done && got) g_wake = false;   // (consumed: the caller sees g_enabled)
        lk.unlock();
        if (done) break;
        // woken (disable / stop), timed out, or the operating mode changed (the
        // worker clears the old mode's tracks at once)
        if (got || now_ms() > end || !g_enabled.load() || operating_mode_index() != mode0) {
            cancel_capture();
            std::lock_guard<std::mutex> lk2(g_cap_mu);
            return g_cap.result == CAP_CANCEL || g_cap.result == CAP_NONE ? CAP_CANCEL : g_cap.result;
        }
        flush_pending();
    }
    std::lock_guard<std::mutex> lk(g_cap_mu);
    return g_cap.result;
}

// sweep mode (R2): arm the tap for one snapshot per tuner of a round (or, paused: of the hop each
// tuner stands on); the worker waits for it (g_done) with its own timeout and retries
struct LookSpec {
    int ch = 0, hop = -1;
    bool any = false;
    int blo = 0, bhi = 0;
};
void arm_multi(const std::vector<LookSpec>& spec, double f0, double step, int rounds) {
    std::lock_guard<std::mutex> lk(g_cap_mu);
    MCap& m = g_mcap;
    m.on = true;
    m.first = true;
    m.channels = 0;
    m.f0 = f0;
    m.step = step;
    m.rounds = rounds > 1;
    if (m.c.size() < spec.size()) m.c.resize(spec.size());
    m.n = static_cast<int>(spec.size());
    for (size_t k = 0; k < spec.size(); k++) {
        MChan& c = m.c[k];
        c.ch = spec[k].ch;
        c.hop = spec[k].hop;
        c.any = spec[k].any;
        c.blo = spec[k].blo;
        c.bhi = spec[k].bhi;
        c.have = 0;
        c.done = false;
        c.run_ms = 0;
        if (c.buf.size() < 2 * sigclass::NOMINAL_SNAPSHOT_SAMPLES) c.buf.resize(2 * sigclass::NOMINAL_SNAPSHOT_SAMPLES);
    }
    g_cap.result = CAP_NONE;
    {
        std::lock_guard<std::mutex> lk2(g_mu);
        g_done = false;
    }
    g_armed.store(true, std::memory_order_release);
}

std::string model_path() {
    const char* e = std::getenv("KRAKEN_SIGCLASS_MODEL");
    return (e && *e) ? std::string(e) : std::string("sigclass.model");
}

// One tracker per band (coherent mode: [0] only; tuners in turn: one per
// tuner, the tuners on one band sharing their representative's). A track is
// counted against the looks at ITS band: each tracker runs on its own clock,
// which moves only with a snapshot of its band - by the wall time since the
// previous one, but at most TRACK_EXPIRE_S / MIN_MISSED_LOOKS (EXPIRE_STEP_S).
// So a track goes once it was missed for TRACK_EXPIRE_S AND in at least
// MIN_MISSED_LOOKS snapshots of its band. Coherent mode looks at its band
// every 1-10 s (17-45 looks in 45 s on a desktop); with tuners in turn a
// band gets a look every round (5 bands: 5-50 s), and a track that needed
// just 2 missed looks went before an intermittent signal (a P25 / DMR voice
// channel, a telemetry burst) came back - its new track started at one hit
// and stayed unpublished (measured: 11-59 % of the time labelled against
// 82-100 % in coherent mode on the same IQ). 6 looks = a coherent mode's
// at a 7.5 s period (a Raspberry Pi). In coherent mode (one tuner, every
// snapshot is a look) the clock also runs between snapshots (no data,
// retunes): there it is the wall clock.
constexpr int MIN_MISSED_LOOKS = 6;
constexpr double EXPIRE_STEP_S = TRACK_EXPIRE_S / MIN_MISSED_LOOKS + 0.01;
// a band's first look (after the switch-on, a mode change, a retune) may skip
// the budget's rest, so every band gets its first labels within a round of
// captures; the analysis not waited for is paid back by the next periods -
// at most this many looks' worth outstanding
constexpr double FIRST_LOOK_DEBT_LOOKS = 8.0;
struct TunerTracks {
    sigclass::Tracker trk;
    double clock = 0;            // the tracker's clock (s)
    double last_look = -1;       // now_s() of its latest snapshot; < 0 none yet
    int looks = 0;               // its looks since it was (re)made - the settled tracks' refresh turn (S1)
    std::vector<std::pair<int, double>> seen;   // track id -> now_s() last seen
    std::vector<rules::TrackPubId> book;        // track id -> the id the pages get (moves with the tracker)
    explicit TunerTracks(const sigclass::TrackerConfig& c) : trk(c) {}
    double seen_at(int id) const {
        for (const auto& p : seen)
            if (p.first == id) return p.second;
        return -1;
    }
};

void worker() {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "sigclass");   // (top -H, the CPU figures)
#endif
    sigclass::Model model;
    std::shared_ptr<const Table> table;
    sigclass::Analyzer analyzer;
    sigclass::TrackerConfig tc;
    tc.expire_s = TRACK_EXPIRE_S;
    std::vector<TunerTracks> tt(MAX_CHANNELS, TunerTracks(tc));
    std::vector<int64_t> sent_ids;   // the ids of the latest list made (sorted): the overlap rule keeps sending those views (INV-K)
    // --- sweep mode (R4 - R12): per hop its tracker (made on its first look, dropped when empty), its
    // looks; the holds; the snapshots of the latest hold waiting for their looks
    sigclass::TrackerConfig tc_sw = tc;
    tc_sw.expire_s = rules::SWEEP_MISSED_LOOKS + 0.5;   // (the core's own expiry beyond R9's, which runs after each update)
    struct HopTrk {
        TunerTracks x;
        int tuner = -1;        // the tuner that looked last
        int64_t n = 0;         // its looks (the tracker's clock: R9)
        explicit HopTrk(const sigclass::TrackerConfig& c) : x(c) {}
    };
    std::vector<std::unique_ptr<HopTrk>> sw_trk;   // per hop
    std::vector<int64_t> sw_seq;                   // per hop: the hold that last looked at it (-1 never; R4 - kept over restarts)
    std::vector<uint8_t> sw_first;                 // per hop: looked at since the restart (else a look is a first look: the budget)
    std::vector<uint8_t> sw_onehit;                // per hop (R4b): its latest look left a one-hit track the one-hit rule held back
    std::vector<uint8_t> sw_confirmed;             // per hop (R4b): its latest look was a confirming look (kept like sw_seq)
    uint64_t sw_range = 0;                         // the range the hops belong to (0: none yet)
    int64_t sw_holds = 0, sw_hold_seq = 0;         // R4's slot counter; the holds numbered
    int64_t sw_last_hold = std::numeric_limits<int64_t>::min();   // R6: the latest hold's start (ms; rules::hold_span)
    int64_t sw_last_held = LOOK_HOLD_MS;                          // R6 (R2b): that hold's time really held (ms)
    int64_t sw_entered_ms = 0;                     // sweep mode (re)entered / switched on
    int sw_misses = 0;                             // R12: looks in a row that did not come
    std::vector<int64_t> sw_sent_ids;              // INV-K's memory for the sweep's list
    struct Snap {
        int k = 0;              // its buffer (g_mcap.c[k])
        int tuner = 0, hop = 0;
        double centre = 0;
        bool first = false;     // its hop's first look since the restart (the budget may skip its rest)
        bool started = false;   // its look's start is counted (the hold's first: at the capture)
        bool confirm = false;   // R4b: its hold was a confirming look
    };
    std::vector<Snap> sw_q;     // the latest hold's snapshots not analysed yet
    size_t sw_qi = 0;
    uint64_t sw_q_range = 0;
    const auto sw_clear_tracks = [&]() {
        sw_trk.clear();
        sw_sent_ids.clear();
        std::fill(sw_onehit.begin(), sw_onehit.end(), 0);   // (R4b: no track, nothing to confirm)
    };
    const auto clear_all = [&]() {
        for (TunerTracks& x : tt) {
            x.trk.clear();
            x.clock = 0;
            x.last_look = -1;
            x.looks = 0;
            x.seen.clear();
            x.book.clear();
        }
        sent_ids.clear();   // (ids are never reused - INV-I -, so this is tidiness, not correctness)
        sw_clear_tracks();
        sw_q.clear();
        sw_qi = 0;
    };
    const auto any_tracks = [&]() {
        for (const TunerTracks& x : tt)
            if (!x.trk.tracks().empty()) return true;
        return false;
    };
    // a tracker's clock now (coherent: it also runs between snapshots)
    const auto clock_now = [&](const TunerTracks& x, bool coherent) {
        if (x.last_look < 0) return x.clock;
        return coherent ? x.clock + (now_s() - x.last_look) : x.clock;
    };
    int last_mode = -1, rr = 0, rr_next = 0;
    int retried = -1;                                // tuners in turn: the tuner whose aborted capture is tried again (L3)
    double ewma_ms = 0, period_now = MIN_PERIOD_S;   // (the cycle period, s)
    double sure_conf = NAN;                          // the model's min_confidence (the one-hit rule)
    // S1 on or off (SETTLED_SKIP; KRAKEN_SIGCLASS_SETTLED=0 / 1 for A/B tests)
    const bool settled_on = [] {
        const char* e = std::getenv("KRAKEN_SIGCLASS_SETTLED");
        if (e && (*e == '0' || *e == '1') && e[1] == '\0') return *e == '1';
        return SETTLED_SKIP;
    }();
    int64_t settle_until = 0;                        // coherent mode: after a retune
    int64_t last_start_ms = -1;                      // the latest look's start (the budget's clock)
    // the CPU budgets (rules::ModeBudgets): [0] the other modes (CPU_SHARE, MIN_PERIOD_S .. MAX_PERIOD_S),
    // [1] sweep mode (SWEEP_CPU_SHARE, no floor per snapshot - R6's hold / share is the floor per hold);
    // one clock (last_start_ms and the period the latest look planned), two debts
    rules::ModeBudgets budgets;
    budgets.b[0].share = CPU_SHARE;
    budgets.b[0].min_s = MIN_PERIOD_S;
    budgets.b[0].max_s = MAX_PERIOD_S;
    budgets.b[1].share = SWEEP_CPU_SHARE;
    budgets.b[1].min_s = 0.0;
    budgets.b[1].max_s = MAX_PERIOD_S;
    // the period to wait out: longer while the computer can't keep up (load_guard.hpp)
    const auto rest_s = [&budgets] { return budgets.planned_s() * loadguard::pick(1.0, 2.0, 4.0, 4.0); };
    // KRAKEN_SIGCLASS_ANALYSIS_X=<x> (tests only, read once): every analysis counts x times its time for
    // the budget, and the thread really spends it (sleeps the difference) - a slower machine (a Pi: x 3 - 4)
    const double ana_x = [] {
        const char* e = std::getenv("KRAKEN_SIGCLASS_ANALYSIS_X");
        if (!e || !*e) return 1.0;
        char* end = nullptr;
        const double v = std::strtod(e, &end);
        return end != e && is_finite_value(v) && v >= 1.0 && v <= 20.0 ? v : 1.0;
    }();
    if (ana_x != 1.0) std::cout << "Signal ID: analysis time x " << ana_x << " (KRAKEN_SIGCLASS_ANALYSIS_X, a test knob)" << std::endl;
    const auto stretch = [&](double ms) {   // (the knob: sleep the rest of x times the analysis)
        if (ana_x == 1.0) return ms;
        std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>((ana_x - 1.0) * ms * 1000.0)));
        return ms * ana_x;
    };
    bool was_on = false;
    // tuners in turn: each tuner's frequency, settling and looks at its band;
    // reps: the tuner that stands for each one's band (rules::band_reps)
    std::vector<rules::TunerSlot> slots;
    std::vector<int> reps;
    std::vector<uint64_t> band_hz;      // per tracker: the band it serves (0: none) - rules::regroup
    int64_t look_seq = 0;               // the looks numbered (rules::note_look)
    int64_t next_pub = 0;               // the published track ids handed out (rules::follow_ids)
    const auto fresh_tracks = [&](TunerTracks& x) {
        x.trk.clear();
        x.clock = 0;
        x.last_look = -1;
        x.looks = 0;
        x.seen.clear();
        x.book.clear();
    };
    // (switch-on, mode change: every band's next look a first look again; the bands, their
    // turn, the tokens and the cursor go on - INV-H, rules::restart_bands)
    const auto restart_bands = [&]() { rules::restart_bands(slots, now_ms()); };
    const auto update_slots = [&](int M) {
        std::vector<uint64_t> hz(static_cast<size_t>(M));
        for (int i = 0; i < M; i++) hz[size_t(i)] = exact_tuner_hz(i);
        // the bands now, and which tracker / band state each one continues
        // (rules::update_bands / regroup: a band that stays occupied keeps
        // both, whichever tuner now stands for it - no gap in its labels; a
        // tuner on a band nobody was on keeps its own tracker, the old band's
        // tracks out of sight, and its band is new: a first look ahead of its
        // turn while it holds the token)
        bool moved = false;
        const rules::Regroup g = rules::update_bands(slots, band_hz, reps, hz, now_ms(), SETTLE_MS, look_seq, moved);
        if (!moved) return;
        std::vector<TunerTracks> old;
        old.reserve(size_t(M));
        for (int i = 0; i < M; i++) old.push_back(std::move(tt[size_t(i)]));
        for (int i = 0; i < M; i++) {
            const int src = g.src[size_t(i)];
            if (src >= 0) {
                tt[size_t(i)] = std::move(old[size_t(src)]);
            } else {
                tt[size_t(i)] = TunerTracks(tc);
                fresh_tracks(tt[size_t(i)]);
            }
        }
    };
    // a track nobody has seen for TRACK_CEILING_S of wall time goes, whether
    // or not its band was looked at (no looks: starved, no data, a tuner that
    // moved away) - the 45 s / 6 missed looks rule stays below it
    const auto ceiling = [&]() {
        const double t = now_s();
        for (TunerTracks& x : tt) {
            std::vector<int> gone;
            for (const sigclass::Track& k : x.trk.tracks()) {
                const double sa = x.seen_at(k.id);
                if (sa >= 0 && t - sa > rules::TRACK_CEILING_S) gone.push_back(k.id);
            }
            for (int id : gone) x.trk.erase(id);
        }
    };
    // S1 (2026-11-24): the settled tracks of the band about to be looked at -
    // analyze() reports their detections unclassified (KnownBand: overlap /
    // union >= 0.5 with the track's band), so their channelizer, features and
    // model are skipped. Rules:
    // - Per BAND: x is the band's tracker, the one that moves with the band
    //   (rules::regroup; tuners sharing a band share it), so "settled" is that
    //   band's history whichever tuner stands for it now.
    // - Settled: >= KNOWN_HITS hits, a class, p >= its class's sure level (min_p,
    //   else min_confidence, else 0.7 - the page's and the one-hit rule's "sure").
    //   A guess (p below it) is classified in every look as before (S1b, every
    //   track with 3 hits, was rejected: 5 % of the labels moved).
    // - Only a track that surely survives this look: the expiry inside update()
    //   (tuners in turn: the clock moves at most EXPIRE_STEP_S a look; coherent:
    //   by the wall time, so the time since the previous look is counted) and the
    //   ceiling() before it (seen within TRACK_CEILING_S), each with KNOWN_MARGIN_S
    //   to spare. A track that went before its detection reached the tracker would
    //   come back as a new track WITHOUT evidence (no label for a look or two).
    // - The refresh turn: a settled track is still classified when (looks + its id)
    //   % KNOWN_REFRESH == 0 - looks counts this tracker's looks and moves with it
    //   (a regroup, a lead change: the tracker, its tracks and the count move
    //   together), and restarts at 0 with the tracker (a mode change, a disable,
    //   the calibration pause, a fresh tracker for a slot: their tracks go too). So
    //   each track is classified in exactly one of any KNOWN_REFRESH consecutive
    //   looks of its band, whatever the restarts, regroupings and lead changes;
    //   the id spreads a band's refreshes over the looks.
    // What a known detection carries (analyzer.cpp): the detector runs as before
    // (S1 changes nothing before the views), so its offset, bw, SNR, duty, bursty
    // and fills_band are the detector's own; its view is the track's; it has no
    // probabilities. The tracker's rules read only those and the hits - none reads
    // a detection's class: the hump guard (bursty, widths), the core rule (det_bw,
    // the energy from SNR x bw x duty), the pedestal rule (SNR, look_snr), the
    // merges and the absorption (hits, bursty, fills_band, the evidence as it is)
    // see the same detection as without S1. The track is SEEN exactly as without
    // S1: hits, last_s (its expiry: 45 s and 6 missed looks), updated (-> seen, the
    // ceiling's clock; fresh, the age INV-K's sent view carries), SNR (INV-K's 3 dB
    // margin, the duplicate rule's order), band, view; the id book follows track
    // ids (unchanged). Only its class evidence stands still between its refresh
    // looks - its class, p and alternatives are those of its latest classified
    // looks (the duplicate rule's "a view with a class first" reads that class).
    // A detection may still land on another track than the one whose band it
    // matched (the tracker pairs on its own) or start a new one: that track gets a
    // hit without evidence - no label from it until a classified look (a new track
    // has < KNOWN_HITS hits, so its next look is classified).
    const auto known_bands = [&](const TunerTracks& x, bool coherent) {
        std::vector<sigclass::KnownBand> known;
        if (!settled_on) return known;
        const double t = now_s();
        // the tracker's clock at the coming update, at the latest
        const double clk = x.last_look < 0 ? x.clock : (coherent ? x.clock + (t - x.last_look) + KNOWN_MARGIN_S : x.clock + EXPIRE_STEP_S);
        for (const sigclass::Track& k : x.trk.tracks()) {
            if (k.hits < KNOWN_HITS || k.best < 0 || k.best >= static_cast<int>(k.probs.size())) continue;
            if ((x.looks + k.id) % KNOWN_REFRESH == 0) continue;   // its refresh look
            if (!(clk - k.last_s < TRACK_EXPIRE_S)) continue;
            const double sa = x.seen_at(k.id);
            if (!(sa >= 0 && t - sa < rules::TRACK_CEILING_S - KNOWN_MARGIN_S)) continue;
            const ClassMeta* m = table ? table->find(model.class_info(k.view, k.best).id) : nullptr;
            const double sure = m && is_finite_value(m->min_p) ? m->min_p : (is_finite_value(sure_conf) ? sure_conf : 0.7);
            if (k.best_p >= sure) known.push_back({k.lo_hz, k.hi_hz, k.view});
        }
        return known;
    };

    // what the pages get: per tracker the tracks inside its tuner's band now
    // (after a retune the old band's tracks stay in the tracker - back if the
    // receiver returns before they expire - but leave the list); classes
    // marked hidden (none: no signal) never; a signal two overlapping tuners
    // both see (wideband scan) once. live = the latest snapshots are current
    // (false while no data comes: ages then count)
    const auto make_pub = [&](int mode, double coh_centre, bool live) {
        const double t = now_s();
        const int M = mode == 0 ? 1 : std::clamp(active_num_elements.load(), 1, MAX_CHANNELS);
        // only what the pages show: a track whose centre is inside the
        // edge-clipped part of its tuner's band (EDGE_CLIP, 0.80 = +-0.96 MHz;
        // beyond it are filter skirts and artefacts the model labels wrongly);
        // one outside stays in the tracker (it may drift in), unsent
        const float clip = current_edge_clip.load(std::memory_order_relaxed);
        const double half = 0.5 * SAMPLE_RATE_HZ * (clip >= 0.1f && clip <= 1.0f ? static_cast<double>(clip) : 0.8);
        std::vector<PubTrack> pub;
        // tuners in turn: the bands now (tuners on one band: its representative's tracker)
        std::vector<rules::TunerSlot> now_slots(size_t(mode == 0 ? 0 : M));
        for (size_t i = 0; i < now_slots.size(); i++) now_slots[i].hz = exact_tuner_hz(int(i));
        const std::vector<int> now_reps = rules::band_reps(now_slots);
        int bands = 0;
        for (size_t i = 0; i < now_reps.size(); i++) bands += now_reps[i] == int(i) ? 1 : 0;
        bands = std::max(bands, 1);
        for (int ti = 0; ti < M; ti++) {
            if (mode != 0 && now_reps[size_t(ti)] != ti) continue;
            const TunerTracks& x = tt[size_t(ti)];
            const double band_c = mode == 0 ? coh_centre : static_cast<double>(exact_tuner_hz(ti));
            if (!(band_c > 0)) continue;
            for (const sigclass::Track& k : x.trk.tracks()) {
                if (std::abs(k.centre_hz - band_c) > half) continue;
                const int64_t pid = rules::pub_id(x.book, k.id);
                if (pid < 0) continue;   // (not seen by an update yet - none such: the book follows every update)
                PubTrack q;
                q.id = pid;
                q.tuner = ti;
                q.hz = k.centre_hz;
                q.bw = k.bw_hz;
                // the band the bracket shows (centre_hz is the smoothed power
                // centre; a core whose Track has its band edges gives those)
                track_band(k, q.lo, q.hi);
                // (a wide one's bracket stays on the plot)
                q.lo = std::clamp(q.lo, band_c - half, band_c + half);
                q.hi = std::clamp(q.hi, band_c - half, band_c + half);
                const double sa = x.seen_at(k.id);
                q.seen_real = sa >= 0 ? sa : t;
                if (t - q.seen_real > rules::TRACK_CEILING_S) continue;   // (the wall-clock ceiling, between ceiling() runs)
                // fresh: seen in its band's latest snapshot, and that one is
                // not overdue (a round of the bands + 5 s; no snapshots while
                // retunes keep coming or no data: the ages count)
                q.fresh = live && k.updated && t - x.last_look <= bands * period_now + 5.0;
                q.snr = k.snr_db;
                q.duty = k.duty;
                q.burst = k.bursty;
                q.hits = k.hits;
                if (k.best >= 0 && k.best < static_cast<int>(k.probs.size())) {
                    q.p = k.best_p;
                    const sigclass::ClassInfo& ci = model.class_info(k.view, k.best);
                    q.cls = ci.id;
                    const ClassMeta* m = table ? table->find(ci.id) : nullptr;
                    if (m && m->hidden) continue;   // a class the pages never show (none = no signal)
                    q.name = m && !m->name.empty() ? m->name : ci.name;
                    if (m) {
                        q.family = m->family;
                        q.plugin = m->plugin;
                        q.demod = m->demod;
                        q.vbw = m->bw_hz;
                        q.min_p = m->min_p;
                        q.unknown = m->unknown;
                    }
                    // the next two candidates (not hidden ones)
                    std::vector<int> idx(k.probs.size());
                    for (size_t c = 0; c < idx.size(); c++) idx[c] = static_cast<int>(c);
                    std::sort(idx.begin(), idx.end(), [&](int a, int b) { return k.probs[size_t(a)] > k.probs[size_t(b)]; });
                    for (size_t c = 0; c < idx.size() && q.n_alt < 2; c++) {
                        if (idx[c] == k.best) continue;
                        const sigclass::ClassInfo& ai = model.class_info(k.view, idx[c]);
                        const ClassMeta* am = table ? table->find(ai.id) : nullptr;
                        if (am && am->hidden) continue;
                        q.alt[q.n_alt++] = {ai.id, am && !am->name.empty() ? am->name : ai.name, k.probs[size_t(idx[c])]};
                    }
                }
                q.wide = k.fills_band || k.bw_hz >= 0.9 * SAMPLE_RATE_HZ;
                // seen once only: published only when its label is sure already (the
                // class's min_p, else min_confidence - the page's rule) - a one-hit stray
                // piece would flash a "?" label; a sure one-hit label shows at once
                if (k.hits < 2) {
                    const double sure = is_finite_value(q.min_p) ? q.min_p : (is_finite_value(sure_conf) ? sure_conf : 0.7);
                    if (q.cls.empty() || !(q.p >= sure)) continue;
                }
                pub.push_back(std::move(q));
            }
        }
        // overlapping tuners: one signal seen by two of them is sent once - one
        // label per signal: the view sent last stays while it is published at all,
        // unless another has a class it lacks or is 3 dB stronger; whichever is
        // sent carries the signal's freshness (sigclass_rules.hpp, INV-K)
        for (PubTrack& q : pub) q.sent = std::binary_search(sent_ids.begin(), sent_ids.end(), q.id);
        rules::drop_overlap_duplicates(pub);
        if (pub.size() > MAX_TRACKS_SENT) {
            std::partial_sort(pub.begin(), pub.begin() + MAX_TRACKS_SENT, pub.end(),
                              [](const PubTrack& a, const PubTrack& b) { return a.seen_real > b.seen_real; });
            pub.resize(MAX_TRACKS_SENT);
        }
        std::sort(pub.begin(), pub.end(), [](const PubTrack& a, const PubTrack& b) { return a.hz < b.hz; });
        sent_ids.clear();
        for (const PubTrack& q : pub) sent_ids.push_back(q.id);
        std::sort(sent_ids.begin(), sent_ids.end());
        return pub;
    };
    // no snapshot now (no data, a retune's settling, a capture that ended
    // early): the trackers' expiry still runs (coherent: by the wall clock;
    // tuners in turn: only their own snapshots age them) and the list follows
    // the bands received now
    const auto age_out = [&](bool live) {
        const int mode = operating_mode_index();
        for (TunerTracks& x : tt) x.trk.expire(clock_now(x, mode == 0));
        ceiling();
        // the bands follow the tuners before the list is made: a band whose lead
        // changed keeps its tracks in the list (INV-E: a retune seen by an aborted
        // capture or a settle used to publish the band from the old slot - empty)
        if (mode != 0 && mode == last_mode) update_slots(std::clamp(active_num_elements.load(), 1, MAX_CHANNELS));
        std::vector<PubTrack> pub = make_pub(mode, static_cast<double>(coherent_tuner_hz()), live);
        {
            std::lock_guard<std::mutex> lk(g_st_mu);
            g_tracks = std::move(pub);
        }
        publish(false);
    };

    // --- sweep mode (docs/dev/signal-classifier.md, "Sweep mode: looks on a held round") -------------
    // The published list (R8 - R11): per hop the tracks whose centre lies in the hop's band (its centre
    // +- SWEEP_STEP_HZ / 2 within the range; lo / hi limited to it), as the other modes' filters; one
    // label per signal across neighbouring hops (INV-K with "another hop" for "another tuner"); a wide
    // signal's band-filling pieces as one track (R10); at most 400 tracks within 100 KB (R11)
    const auto sweep_publish = [&](const sweep::LookPlan& lp, const std::vector<uint8_t>& busy) {
        const double t = now_s();
        std::vector<PubTrack> pub;
        const std::vector<std::pair<double, double>> views = sweep::page_views();
        const auto zoomed = [&](double lo, double hi) {   // the band meets a window some page shows zoomed in
            for (const auto& v : views) {
                if (!(v.first < v.second)) continue;                                                       // (the whole range)
                if (v.first <= static_cast<double>(lp.start) && v.second >= static_cast<double>(lp.stop)) continue;   // (1x)
                if (v.first < hi && v.second > lo) return true;
            }
            return false;
        };
        int looked = 0, nbusy = 0;
        for (int h = 0; h < lp.H; h++) {
            if (sw_seq.size() > size_t(h) && sw_seq[size_t(h)] >= 0) looked++;
            else if (busy.size() > size_t(h) && busy[size_t(h)]) nbusy++;
            if (size_t(h) >= sw_trk.size() || !sw_trk[size_t(h)]) continue;
            const HopTrk& ht = *sw_trk[size_t(h)];
            const TunerTracks& x = ht.x;
            double blo = 0, bhi = 0;
            rules::sweep_hop_bounds(static_cast<double>(lp.f0), static_cast<double>(lp.step), h, static_cast<double>(lp.start),
                                    static_cast<double>(lp.stop), blo, bhi);
            for (const sigclass::Track& k : x.trk.tracks()) {
                // R8 / R10 (D2): a band-filling track limited to the hop's band, any other to what it saw and the range
                double klo = 0, khi = 0, qlo = 0, qhi = 0;
                track_band(k, klo, khi);
                const bool fill = rules::sweep_hop_band(klo, khi, k.fills_band, static_cast<double>(lp.start), static_cast<double>(lp.stop),
                                                        blo, bhi, qlo, qhi);
                if (!rules::sweep_hop_owns(k.centre_hz, klo, khi, fill, static_cast<double>(lp.start), static_cast<double>(lp.stop), blo,
                                           bhi))
                    continue;
                const int64_t pid = rules::pub_id(x.book, k.id);
                if (pid < 0) continue;
                PubTrack q;
                q.id = pid;
                q.tuner = h;   // (the overlap rule's "another tuner" = another hop; the tuner that looked after it)
                q.hop = h;
                q.band_lo = blo;
                q.band_hi = bhi;
                q.hz = k.centre_hz;
                q.bw = k.bw_hz;
                q.lo = qlo;
                q.hi = qhi;
                q.fill = fill;
                const double sa = x.seen_at(k.id);
                q.seen_real = sa >= 0 ? sa : t;
                q.fresh = k.updated;   // R9: age 0 while its hop's latest look had it
                q.age = q.fresh ? 0.0 : std::max(0.0, t - q.seen_real);
                q.snr = k.snr_db;
                q.duty = k.duty;
                q.burst = k.bursty;
                q.hits = k.hits;
                if (k.best >= 0 && k.best < static_cast<int>(k.probs.size())) {
                    q.p = k.best_p;
                    const sigclass::ClassInfo& ci = model.class_info(k.view, k.best);
                    q.cls = ci.id;
                    const ClassMeta* m = table ? table->find(ci.id) : nullptr;
                    if (m && m->hidden) continue;
                    q.name = m && !m->name.empty() ? m->name : ci.name;
                    if (m) {
                        q.family = m->family;
                        q.plugin = m->plugin;
                        q.demod = m->demod;
                        q.vbw = m->bw_hz;
                        q.min_p = m->min_p;
                        q.unknown = m->unknown;
                    }
                    std::vector<int> idx(k.probs.size());
                    for (size_t cc = 0; cc < idx.size(); cc++) idx[cc] = static_cast<int>(cc);
                    std::sort(idx.begin(), idx.end(), [&](int a, int b) { return k.probs[size_t(a)] > k.probs[size_t(b)]; });
                    for (size_t cc = 0; cc < idx.size() && q.n_alt < 2; cc++) {
                        if (idx[cc] == k.best) continue;
                        const sigclass::ClassInfo& ai = model.class_info(k.view, idx[cc]);
                        const ClassMeta* am = table ? table->find(ai.id) : nullptr;
                        if (am && am->hidden) continue;
                        q.alt[q.n_alt++] = {ai.id, am && !am->name.empty() ? am->name : ai.name, k.probs[size_t(idx[cc])]};
                    }
                }
                q.wide = k.fills_band || k.bw_hz >= 0.9 * SAMPLE_RATE_HZ;
                if (k.hits < 2) {
                    const double sure = is_finite_value(q.min_p) ? q.min_p : (is_finite_value(sure_conf) ? sure_conf : 0.7);
                    if (q.cls.empty() || !(q.p >= sure)) continue;
                }
                pub.push_back(std::move(q));
            }
        }
        // R10 (members, pieces, straddlers) BEFORE INV-K's dedupe: a straddler pair is often
        // same_signal() too (a DAB 0.3 MHz over a hop edge: views 0.64 and 1.24 MHz wide), and the
        // dedupe would drop one view - the union never made. What the dedupe still catches here: a
        // signal under 2 x SWEEP_STRADDLE_HZ wide on a hop edge that both hops own (centre jitter).
        // `sent` is marked after the merge (a joined track's id is its lowest member's); `wide`
        // follows the joined band (fills_band or 90 % of the sample rate, as for a single track).
        rules::merge_wide(pub, 1000.0);
        for (PubTrack& q : pub) {
            q.sent = std::binary_search(sw_sent_ids.begin(), sw_sent_ids.end(), q.id);
            q.wide = q.wide || q.hi - q.lo >= 0.9 * SAMPLE_RATE_HZ;
        }
        rules::drop_overlap_duplicates(pub);
        for (PubTrack& q : pub) q.tuner = q.hop >= 0 && size_t(q.hop) < sw_trk.size() && sw_trk[size_t(q.hop)] ? std::max(0, sw_trk[size_t(q.hop)]->tuner) : 0;
        // R11: those in view first, then the most recently seen; at most 400 and the message within 100 KB
        std::vector<uint8_t> inv(pub.size());
        std::vector<double> seen(pub.size()), hz(pub.size());
        std::vector<size_t> bytes(pub.size());
        for (size_t i = 0; i < pub.size(); i++) {
            inv[i] = zoomed(pub[i].lo, pub[i].hi) ? 1 : 0;
            seen[i] = pub[i].seen_real;
            hz[i] = pub[i].hz;
            std::ostringstream o;
            track_json(o, pub[i], t);
            bytes[i] = o.str().size() + 1 + 2;   // (a comma; an age that grows a digit or two before the next list)
        }
        const size_t head = 1500;   // the rest of the message (the other keys, the empty lists)
        const std::vector<size_t> chosen = rules::cap_tracks(inv, seen, hz, bytes, SWEEP_MAX_TRACKS_SENT, SWEEP_MAX_MESSAGE_BYTES - head);
        std::vector<PubTrack> out;
        out.reserve(chosen.size());
        for (size_t i : chosen) out.push_back(pub[i]);
        std::sort(out.begin(), out.end(), [](const PubTrack& a, const PubTrack& b) { return a.hz < b.hz; });
        sw_sent_ids.clear();
        for (const PubTrack& q : out) sw_sent_ids.push_back(q.id);
        std::sort(sw_sent_ids.begin(), sw_sent_ids.end());
        {
            std::lock_guard<std::mutex> lk(g_st_mu);
            g_sw_tracks = std::move(out);
            g_sw_looked = looked;
            g_sw_busy = nbusy;
        }
        publish(false);
    };

    // one pass of the sweep branch: a look at the next snapshot of the latest hold, or the next hold
    const auto sweep_step = [&]() {
        sweep::LookPlan lp;
        sweep::look_plan(lp);
        std::vector<uint8_t> busy;
        if (g_swlog) {   // (tests: the busy tests' counts since the plan, each hop's latest bits - every second)
            static int64_t last_log = 0;
            std::vector<uint8_t> bits;
            sweep::busy_map(busy, &bits);
            if (now_ms() - last_log >= 1000) {
                last_log = now_ms();
                const sweep::BusyStats b = sweep::busy_stats();
                std::ostringstream o;
                for (size_t h = 0; h < bits.size() && h < 600; h++) o << int(bits[h]);
                SWLOG("busy hops " << b.hops << " busy " << b.busy << " bin " << b.bin << " win " << b.win << " floor " << b.floor
                                   << " ns " << b.ns << " N " << lp.N << " dwell " << lp.dwell << " bits " << o.str());
                static int64_t last_debug = 0;   // (the command counters, every 10 s - sweep_debug)
                if (last_log - last_debug >= 10000) {
                    last_debug = last_log;
                    SWLOG("debug " << sweep_debug());
                }
            }
        } else {
            sweep::busy_map(busy);
        }
        // R12: no plan yet (or no store): waiting for the sweep
        // a range change: other hops - the trackers, the hops' looks and a hold's snapshots go (R8); a
        // change of tuners, dwell or resolution keeps them (the same hops). Checked BEFORE the plan is
        // ready (the review's C5, 2026-12-06: while the new range's store was still empty - a paused
        // sweep keeps it empty - the old range's tracks went on being published)
        if (sw_range != lp.range_key) {
            sw_range = lp.range_key;
            sw_clear_tracks();
            sw_seq.assign(size_t(std::max(lp.H, 0)), -1);
            sw_first.assign(size_t(std::max(lp.H, 0)), 0);
            sw_onehit.assign(size_t(std::max(lp.H, 0)), 0);
            sw_confirmed.assign(size_t(std::max(lp.H, 0)), 0);
            sw_q.clear();
            sw_qi = 0;
            sweep_publish(lp, busy);
        }
        if (!lp.ok) {
            sweep::set_busy_gate(false);   // (R5b: nothing of R5 while parked)
            sw_q.clear();
            set_parked("waiting for the sweep");
            publish(false);
            rest(500);
            return;
        }
        if (sw_seq.size() != size_t(lp.H)) {
            sw_seq.resize(size_t(lp.H), -1);
            sw_first.resize(size_t(lp.H), 0);
        }
        if (sw_onehit.size() != size_t(lp.H)) {
            sw_onehit.resize(size_t(lp.H), 0);
            sw_confirmed.resize(size_t(lp.H), 0);
        }
        // the noise source (as elsewhere: the tracks go)
        if (doa_is_calibrating() || now_ms() - g_noise_ms.load() < NOISE_HOLD_MS) {
            sweep::set_busy_gate(false);
            sw_clear_tracks();
            sw_q.clear();
            sweep_publish(lp, busy);
            set_parked("calibrating (noise source on)");
            rest(250);
            return;
        }
        // the latest hold's snapshots: one look each, the budget's rest between them (INV-G: a hold with n
        // snapshots is n looks, each with its floor). Dropped when their range has gone (no stale snapshot)
        if (sw_qi < sw_q.size()) {
            if (sw_q_range != lp.range_key) {
                sw_q.clear();
                sw_qi = 0;
                return;
            }
            Snap& sn = sw_q[sw_qi];
            if (!sn.started) {
                const double elapsed = last_start_ms >= 0 ? static_cast<double>(now_ms() - last_start_ms) / 1000.0 : 1e9;
                const double cap = FIRST_LOOK_DEBT_LOOKS * ewma_ms / 1000.0;
                const bool skip = sn.first && loadguard::level() == 0 && budgets.may_skip(1, elapsed, ewma_ms / 1000.0, cap);
                if (!skip && elapsed < rest_s()) {
                    rest(static_cast<int64_t>(std::ceil((rest_s() - elapsed) * 1000.0)));
                    return;   // (everything again: the mode, the range, a disable)
                }
                if (last_start_ms >= 0) budgets.started(1, elapsed, ewma_ms / 1000.0);
                last_start_ms = now_ms();
                sn.started = true;
            }
            if (size_t(sn.hop) >= sw_trk.size()) sw_trk.resize(size_t(lp.H));
            if (!sw_trk[size_t(sn.hop)]) sw_trk[size_t(sn.hop)] = std::make_unique<HopTrk>(tc_sw);
            HopTrk& ht = *sw_trk[size_t(sn.hop)];
            TunerTracks& x = ht.x;
            x.looks++;
            ht.n++;
            ht.tuner = sn.tuner;
            const auto t0 = std::chrono::steady_clock::now();
            const std::vector<sigclass::Scored> res =
                analyzer.analyze(g_mcap.c[size_t(sn.k)].buf.data(), sigclass::NOMINAL_SNAPSHOT_SAMPLES, static_cast<double>(SAMPLE_RATE_HZ),
                                 &model, nullptr, sn.centre, nullptr);   // (the buffers are the worker's while not armed)
            if (!g_snap_dump.empty()) {
                const MChan& c = g_mcap.c[size_t(sn.k)];
                std::ostringstream m;
                m << "\"mode\":\"sweep\",\"hop\":" << sn.hop << ",\"tuner\":" << sn.tuner << ",\"centre\":" << std::fixed << std::setprecision(0)
                  << sn.centre << ",\"f\":" << c.f << ",\"seq\":[" << c.seq0 << "," << c.seq1 << "],\"fcc\":[" << c.fcc0 << "," << c.fcc1
                  << "],\"run_ms\":" << c.run_ms;
                snap_dump(c.buf.data(), m.str(), res);
            }
            const double ms = stretch(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            ewma_ms = ewma_ms > 0 ? ewma_ms + 0.3 * (ms - ewma_ms) : ms;
            // (planned from max(EWMA, this look's own): a snapshot's analysis varies 20 - 70 ms with its hop, and a
            // period from the EWMA alone would let a dear look pay less than it used - the share is kept exactly)
            const double period_s = budgets.plan(1, std::max(ewma_ms, ms) / 1000.0);
            period_now = period_s;
            const double t = now_s();
            x.last_look = t;
            const double clk = static_cast<double>(ht.n);
            x.trk.update(res, sn.centre, clk);
            // R9: a track goes when SWEEP_MISSED_LOOKS looks at its hop in a row did not have it - after the update
            std::vector<int> gone;
            for (const sigclass::Track& k : x.trk.tracks())
                if (rules::sweep_track_gone(clk, k.last_s)) gone.push_back(k.id);
            for (int id : gone) x.trk.erase(id);
            std::vector<std::pair<int, double>> seen;
            std::vector<int> ids;
            for (const sigclass::Track& k : x.trk.tracks()) {
                const double sa = x.seen_at(k.id);
                seen.push_back({k.id, k.updated || sa < 0 ? t : sa});
                ids.push_back(k.id);
            }
            x.seen = std::move(seen);
            rules::follow_ids(x.book, ids, next_pub);
            sw_first[size_t(sn.hop)] = 1;
            // R4b: a track of this hop's band seen once that the one-hit rule holds back (a class, not hidden,
            // not sure - sweep_publish's filter) wants a confirming look, unless this look was one
            bool held_back = false;
            {
                double blo = 0, bhi = 0;
                rules::sweep_hop_bounds(static_cast<double>(lp.f0), static_cast<double>(lp.step), sn.hop, static_cast<double>(lp.start),
                                        static_cast<double>(lp.stop), blo, bhi);
                for (const sigclass::Track& k : x.trk.tracks()) {
                    if (k.hits >= 2 || k.best < 0 || k.best >= static_cast<int>(k.probs.size())) continue;
                    double klo = 0, khi = 0, qlo = 0, qhi = 0;
                    track_band(k, klo, khi);
                    const bool fill = rules::sweep_hop_band(klo, khi, k.fills_band, static_cast<double>(lp.start), static_cast<double>(lp.stop),
                                                            blo, bhi, qlo, qhi);
                    if (!rules::sweep_hop_owns(k.centre_hz, klo, khi, fill, static_cast<double>(lp.start), static_cast<double>(lp.stop), blo,
                                               bhi))
                        continue;
                    const ClassMeta* m = table ? table->find(model.class_info(k.view, k.best).id) : nullptr;
                    if (m && m->hidden) continue;
                    const double sure = m && is_finite_value(m->min_p) ? m->min_p : (is_finite_value(sure_conf) ? sure_conf : 0.7);
                    if (!(k.best_p >= sure)) held_back = true;
                }
            }
            sw_onehit[size_t(sn.hop)] = held_back ? 1 : 0;
            sw_confirmed[size_t(sn.hop)] = sn.confirm ? 1 : 0;
            if (g_swlog) {
                std::ostringstream tl;   // each track: kHz lo-hi, f = the core's band-filling, its class and p
                for (const sigclass::Track& k : x.trk.tracks()) {
                    double klo = 0, khi = 0;
                    track_band(k, klo, khi);
                    tl << " | " << std::llround(klo / 1e3) << "-" << std::llround(khi / 1e3) << (k.fills_band ? " f " : " ")
                       << (k.best >= 0 ? model.class_info(k.view, k.best).id : std::string("-")) << " " << std::setprecision(2) << k.best_p;
                }
                SWLOG("look hop " << sn.hop << " tuner " << sn.tuner << " ms " << ms << " tracks " << x.trk.tracks().size() << " gone "
                                  << gone.size() << " n " << ht.n << " onehit " << int(held_back) << " confirm " << int(sn.confirm) << tl.str());
            }
            if (x.trk.tracks().empty()) sw_trk[size_t(sn.hop)].reset();   // (dropped when empty - R8)
            {
                std::lock_guard<std::mutex> lk(g_st_mu);
                g_analyze_ms = ewma_ms;
                g_period_ms = period_s * 1000.0;
                g_snapshots++;
                if (g_looks.size() <= size_t(sn.tuner)) g_looks.resize(size_t(sn.tuner) + 1, 0);
                g_looks[size_t(sn.tuner)]++;
            }
            sw_qi++;
            if (sw_qi >= sw_q.size()) {
                sw_q.clear();
                sw_qi = 0;
            }
            sweep_publish(lp, busy);
            return;
        }

        // the next hold. R3: one round (every tuner stays on its hop) or paused (the tuners stand) - the
        // snapshots of what they stand on, without the command, at the budget's pace
        const bool running = sweep::running();
        const bool r3 = lp.R <= 1 || !running;
        // R5b: the busy map only where R4 chooses (more than one round, running, holds taken) - opened
        // below, after the parks; one round or paused (R3) takes no holds: closed
        if (r3) sweep::set_busy_gate(false);
        if (!lp.any && running) {
            sweep::set_busy_gate(false);
            set_parked("waiting for the sweep");
            sweep_publish(lp, busy);
            rest(300);
            return;
        }
        const int cap_state = g_look_cap.load();
        if (!r3 && cap_state < 0) {
            sweep::set_busy_gate(false);
            set_parked("needs a newer heimdall (sweep mode)");
            sweep_publish(lp, busy);
            rest(1000);
            return;
        }
        if (!r3 && cap_state == 0 && now_ms() - sw_entered_ms < 3000) {   // (heimdall's status says within ~1 s)
            set_parked("waiting for the sweep");
            rest(300);
            return;
        }
        // which round (R4) and its tuners
        std::vector<std::vector<int>> rounds(size_t(std::max(lp.R, 0)));
        for (int t = 0; t < 8; t++)
            if (lp.blo[t] >= 0)
                for (int r = 0; r < lp.R; r++)
                    if (lp.blo[t] + r < lp.bhi[t]) rounds[size_t(r)].push_back(lp.blo[t] + r);
        int round = 0;
        bool rr = false, confirm = false;
        if (!r3) {
            sweep::set_busy_gate(true);   // (R5b; "no data from the receiver" keeps it: then nothing commits anyway)
            std::vector<rules::SweepHop> hs(size_t(lp.H));
            const std::vector<std::pair<double, double>> views = sweep::page_views();
            for (int h = 0; h < lp.H; h++) {
                rules::SweepHop& s = hs[size_t(h)];
                const double c = static_cast<double>(lp.f0) + static_cast<double>(h) * static_cast<double>(lp.step);
                const double blo = c - 0.5 * static_cast<double>(lp.step), bhi = c + 0.5 * static_cast<double>(lp.step);
                bool trk = false;
                if (size_t(h) < sw_trk.size() && sw_trk[size_t(h)])
                    for (const sigclass::Track& k : sw_trk[size_t(h)]->x.trk.tracks()) trk = trk || (k.centre_hz >= blo && k.centre_hz < bhi);
                s.hot = (size_t(h) < busy.size() && busy[size_t(h)]) || trk;
                for (const auto& v : views)
                    if (v.first < v.second && !(v.first <= static_cast<double>(lp.start) && v.second >= static_cast<double>(lp.stop)) &&
                        v.first < bhi && v.second > blo)
                        s.in_view = true;
                s.last_seq = sw_seq[size_t(h)];
                s.one_hit = sw_onehit[size_t(h)] != 0;
                s.confirmed = sw_confirmed[size_t(h)] != 0;
            }
            round = rules::choose_round(hs, rounds, sw_holds, rr, confirm);
            if (round < 0) {
                rest(500);
                return;
            }
        }
        std::vector<LookSpec> spec;
        for (int t = 0; t < 8; t++) {
            if (lp.blo[t] < 0) continue;
            LookSpec ls;
            ls.ch = t;
            ls.blo = lp.blo[t];
            ls.bhi = lp.bhi[t];
            if (!running && lp.R > 1) {
                ls.any = true;   // (paused: the hop it stands on)
            } else {
                ls.hop = lp.blo[t] + round;
                if (ls.hop >= lp.bhi[t]) continue;
            }
            spec.push_back(ls);
        }
        if (spec.empty()) {
            rest(500);
            return;
        }
        // a first look (the budget may skip its rest): a hop of the look not looked at since the restart. Paused (any
        // hop of the block): the hop the tuner stands on now, by its header frequency - not every paused capture (C3
        // of the review: each counted as a first look)
        bool first = false;
        for (const LookSpec& ls : spec) {
            int h = ls.hop;
            if (ls.any) {
                const double f = static_cast<double>(tuner_frequencies[size_t(ls.ch)].load(std::memory_order_relaxed));
                h = lp.step > 0 && f > 0 ? static_cast<int>(std::llround((f - static_cast<double>(lp.f0)) / static_cast<double>(lp.step))) : -1;
                if (h < ls.blo || h >= ls.bhi) h = -1;
            }
            if (h >= 0 && h < lp.H && !sw_first[size_t(h)]) first = true;
        }
        // the pace: the CPU budget (the hold's first look) and R6 (holds at most HOLD_SHARE of the time)
        if (last_start_ms >= 0) {
            const double elapsed = static_cast<double>(now_ms() - last_start_ms) / 1000.0;
            const double cap = FIRST_LOOK_DEBT_LOOKS * ewma_ms / 1000.0;
            const bool skip = first && loadguard::level() == 0 && budgets.may_skip(1, elapsed, ewma_ms / 1000.0, cap);
            if (!skip && elapsed < rest_s()) {
                rest(static_cast<int64_t>(std::ceil((rest_s() - elapsed) * 1000.0)));
                return;
            }
        }
        // R6 (R2b): from the latest hold's start by the time it really held (rules::hold_span - every ask counts, an
        // abandoned one too: no path asks outside R6)
        if (!r3) {
            const int64_t next = rules::next_hold_ms(sw_last_hold, sw_last_held, HOLD_SHARE);
            if (now_ms() < next) {
                rest(next - now_ms());
                return;
            }
        }
        // R2b: the snapshot's packets + one dwell's (a hold that lands on a running dwell of its round)
        const int packets = rules::look_request_packets(LOOK_PACKETS, lp.dwell, LOOK_PACKETS_MAX);
        const int64_t max_hold_ms = rules::packets_ms(packets);
        // (tests: which limit set this ask's time - R6's earliest, the budget's earliest, the latest hold's start)
        if (g_swlog && !r3)
            SWLOG("pace r6 " << (sw_last_hold == std::numeric_limits<int64_t>::min() ? 0 : rules::next_hold_ms(sw_last_hold, sw_last_held, HOLD_SHARE))
                             << " cpu " << (last_start_ms >= 0 ? last_start_ms + static_cast<int64_t>(std::ceil(rest_s() * 1000.0)) : 0)
                             << " first " << int(first) << " confirm " << int(confirm) << " packets " << packets << " last_held " << sw_last_held);
        // capture: arm the tap, then ask heimdall to hold the round (R1: the one command)
        const int64_t cycle0 = now_ms();
        const uint32_t gen0 = lp.gen;
        const uint32_t tuners0 = lp.tuners;
        arm_multi(spec, static_cast<double>(lp.f0), static_cast<double>(lp.step), lp.R);
        if (!r3 && !send_look(round, packets)) {
            cancel_capture();
            return;
        }
        // R3 because the sweep is paused: a resume ends the capture (C2 of the review: it timed out and counted as
        // a miss - a few toggles parked the service "no data from the receiver")
        const bool paused0 = !running && lp.R > 1;
        const double sweep_s = lp.last_s > 0 ? lp.last_s : lp.R * (lp.dwell + 10) / 1000.0;
        // R12: two sweeps + 2 s + the longest hold (R2b: the request's packets)
        const int64_t timeout_ms = r3 ? 2000 + LOOK_HOLD_MS : static_cast<int64_t>(2000.0 * sweep_s) + 2000 + max_hold_ms;
        const int64_t deadline = now_ms() + timeout_ms;
        const int mode0 = operating_mode_index();
        // the wait (R12b): it ends at the first of rules::look_end's reasons - never with a second ask
        rules::LookEnd end = rules::LookEnd::WAIT;
        int64_t gone_ms = -1;   // when heimdall's status said our request stands no more (GONE after the grace)
        for (;;) {
            std::unique_lock<std::mutex> lk(g_mu);
            const bool got = g_cv.wait_for(lk, std::chrono::milliseconds(100), [] { return g_done || g_wake || g_stop.load(); });
            const bool done = g_done;
            if (!done && got) g_wake = false;
            lk.unlock();
            Result res = CAP_NONE;
            if (done) {
                std::lock_guard<std::mutex> lk2(g_cap_mu);
                res = g_cap.result;
            }
            sweep::LookPlan now_lp;
            sweep::look_plan(now_lp);
            const bool plan_moved = now_lp.gen != gen0 || now_lp.range_key != lp.range_key || now_lp.tuners != tuners0 || now_lp.R != lp.R;
            const bool run_now = sweep::running();
            rules::LookWait w;
            // abandoned: woken (disable / stop), the mode changed, the plan changed (heimdall drops the request itself
            // on its own plan's change; a cancel anyway - one line, while still in sweep mode), the sweep paused
            // while a hold was asked (R3 from now on: nothing holding is analysed - also a snapshot that completed
            // while the pause came), or resumed during a paused capture
            w.abandon = (got && !done) || g_stop.load() || !g_enabled.load() || operating_mode_index() != mode0 || plan_moved ||
                        (!r3 && !run_now) || (paused0 && run_now) || res == CAP_CANCEL;
            w.noise = res == CAP_NOISE;
            w.layout = res == CAP_LAYOUT || res == CAP_RETUNE;
            w.full = res == CAP_OK;
            w.old_heimdall = !r3 && g_look_cap.load() < 0;
            if (gone_ms < 0 && !r3 && g_hm_look.load() == HM_GONE) gone_ms = now_ms();
            w.gone = rules::look_gone(gone_ms, now_ms());
            w.refused = !r3 && g_hm_look.load() == HM_REFUSED;
            w.timed_out = now_ms() > deadline;
            end = rules::look_end(w);
            if (end != rules::LookEnd::WAIT) {
                if (end == rules::LookEnd::ABANDON)
                    SWLOG("abandoned: woken " << (got && !done) << " on " << g_enabled.load() << " mode " << operating_mode_index() << " plan "
                                              << plan_moved << " paused " << (!r3 && !run_now) << " resumed " << (paused0 && run_now));
                break;
            }
            flush_pending();
        }
        // the end (rules::look_after): the tap disarmed (what came stays in the buffers - the worker's from here);
        // a request of ours that may still stand is cancelled (R1b; only in sweep mode - R1)
        cancel_capture();
        const rules::LookAfter after = rules::look_after(end);
        if (!r3) {
            if (after.cancel) cancel_look();
            else look_over();
        }
        const int64_t t_end = now_ms();
        // the full snapshots (R12b: analysed whatever the others did) and the hold's start as the tap saw it: when
        // the latest full tuner's run began (the tuners of a round run together)
        int64_t start = -1;
        int n_spec = 0;
        std::vector<Snap> q;
        std::vector<int> round_hops;
        {
            std::lock_guard<std::mutex> lk(g_cap_mu);
            n_spec = g_mcap.n;
            for (int k = 0; k < g_mcap.n; k++) {
                const MChan& c = g_mcap.c[size_t(k)];
                if (!c.any && c.hop >= 0 && c.hop < lp.H) round_hops.push_back(c.hop);
                if (!c.done || c.hop < 0 || c.hop >= lp.H) continue;
                start = std::max(start, c.run_ms);
                if (!after.analyse) continue;
                Snap sn;
                sn.k = k;
                sn.tuner = c.ch;
                sn.hop = c.hop;
                sn.centre = static_cast<double>(lp.f0) + static_cast<double>(c.hop) * static_cast<double>(lp.step);
                sn.first = !sw_first[size_t(c.hop)];
                sn.confirm = confirm;   // (R4b: every hop of a confirming hold counts as confirmed)
                q.push_back(sn);
                if (g_swlog)   // (tests, I5: each snapshot analysed - its packets, its 8091 counter, its frequency, the plan)
                    SWLOG("snap hop " << c.hop << " tuner " << c.ch << " seq " << c.seq0 << "-" << c.seq1 << " fcc " << c.fcc0 << "-" << c.fcc1
                                      << " f " << std::fixed << std::setprecision(0) << c.f << " centre " << sn.centre << " gen " << gen0
                                      << " range " << lp.range_key);
            }
        }
        // R6 after every ask - an abandoned one too
        if (!r3) {
            const rules::HoldSpan hs = rules::hold_span(cycle0, t_end, start, max_hold_ms, LOOK_HOLD_MS);
            sw_last_hold = hs.start;
            sw_last_held = hs.held;
        }
        SWLOG("look end " << rules::look_end_name(end) << " r3 " << int(r3) << " round " << round << " full " << q.size() << "/" << n_spec
                          << " ask " << cycle0 << " start " << start << " end " << t_end << " held " << (r3 ? 0 : sw_last_held) << " pace_start "
                          << (r3 ? 0 : sw_last_hold) << " after_over " << (gone_ms >= 0 ? t_end - gone_ms : -1));
        // (after_over: how long after heimdall's status said the hold is over the look ended - a full look's
        // last packets still in the pipeline then: what LOOK_GONE_GRACE_MS must cover; tests)
        if (!after.counts) return;   // (abandoned, the noise source - parked on the next pass -, a layout change, an older heimdall)
        // R12: a miss only when no tuner's snapshot came; 3 in a row park "no data from the receiver"
        if (rules::look_missed(after, static_cast<int>(q.size()))) {
            ++sw_misses;
            if (end == rules::LookEnd::TIMEOUT) SWLOG("timeout (miss " << sw_misses << ")");
            else SWLOG("miss " << sw_misses << " (" << rules::look_end_name(end) << ")");
            if (sw_misses >= 3) set_parked("no data from the receiver");
        } else {
            sw_misses = 0;
            set_parked("");
        }
        if (!r3) sw_holds++;
        if (g_swlog) {
            std::ostringstream hl;
            for (const Snap& sn : q) hl << sn.hop << '/' << sn.tuner << ' ';
            std::ostringstream bl;
            for (size_t h = 0; h < busy.size(); h++)
                if (busy[h]) bl << h << ',';
            SWLOG((r3 ? "r3" : "held") << " round " << round << " rr " << rr << " confirm " << confirm << " start " << start << " end " << t_end
                                       << " took " << (t_end - cycle0) << " hops/tuners " << hl.str() << "busy " << bl.str() << " H " << lp.H
                                       << " R " << lp.R << " ended " << rules::look_end_name(end) << " full " << q.size() << "/" << n_spec);
        }
        // the round's hops count as looked at (R4's ages) - a tuner that delivered nothing too, with nothing learned
        sw_hold_seq++;
        for (int h : round_hops) sw_seq[size_t(h)] = sw_hold_seq;
        for (const Snap& sn : q) sw_seq[size_t(sn.hop)] = sw_hold_seq;
        if (q.empty()) return;
        // the hold's first look starts at the capture (as a look elsewhere)
        if (last_start_ms >= 0) budgets.started(1, static_cast<double>(cycle0 - last_start_ms) / 1000.0, ewma_ms / 1000.0);
        last_start_ms = cycle0;
        q[0].started = true;
        sw_q = std::move(q);
        sw_qi = 0;
        sw_q_range = lp.range_key;
    };

    while (!g_stop.load()) {
        const bool on = g_enabled.load();
        if (!on) {
            if (was_on) {
                clear_all();
                clear_tracks_pub();
                set_parked("");
                publish(true);
                was_on = false;
            }
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_wake || g_stop.load(); });
            g_wake = false;
            continue;
        }
        if (!was_on) {
            was_on = true;
            // sweep mode: every hop's next look a first look again (the budget), its looks' order kept (R4)
            std::fill(sw_first.begin(), sw_first.end(), 0);
            sw_entered_ms = now_ms();
            // (the budget's debt and its clock stay over a disable: toggling
            // Signal ID buys no analysis beyond the share - every band's
            // first look is ahead of its turn again, within the same debt)
            restart_bands();
            // the model: tried on the first enable, and again on an enable
            // after it was refused (the user may have put the file there)
            int st;
            {
                std::lock_guard<std::mutex> lk(g_st_mu);
                st = g_model_state;
            }
            if (st != 1) {
                const std::string path = model_path();
                std::string err;
                const bool ok = model.load(path, &err);
                double mc = NAN;
                if (ok) {
                    table = parse_table(model.meta_json());
                    std::string v;
                    if (json_find(model.meta_json(), "min_confidence", v)) {
                        char* end = nullptr;
                        const double d = std::strtod(v.c_str(), &end);
                        if (end != v.c_str() && is_finite_value(d) && d > 0.0 && d <= 1.0) mc = d;
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(g_st_mu);
                    g_model_state = ok ? 1 : 2;
                    g_reason = ok ? "" : (err.empty() ? "cannot load " + path : err);
                    g_min_conf = mc;
                }
                sure_conf = mc;
                if (ok) {
                    int views = 0;
                    for (int v = 0; v < sigclass::NUM_VIEWS; v++) views += model.has_view(v) ? 1 : 0;
                    std::cout << "Signal ID: model " << path << " loaded (" << table->classes.size() << " classes, "
                              << views << " views; settled tracks " << (settled_on ? "skipped 3 looks in 4" : "classified in every look")
                              << ")" << std::endl;
                } else {
                    std::cerr << "Signal ID unavailable: " << (err.empty() ? "cannot load " + path : err) << std::endl;
                }
            }
            publish(true);
        }
        if (!model.loaded()) {
            // unavailable: nothing until the next disable (then an enable
            // tries the file again) - no retries in a loop
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_wake || g_stop.load(); });
            g_wake = false;
            continue;
        }

        const int mode = operating_mode_index();
        if (mode != last_mode) {
            if (last_mode >= 0) {
                clear_all();
                clear_tracks_pub();
                publish(true);   // (at once: the pages show the new mode already)
            }
            if (last_mode == 3) {
                set_parked("");   // (out of sweep mode: not "paused" through the first rest)
                look_over();      // (a standing request: cancelled before the mode command, or heimdall dropped it)
            }
            if (mode == 3) {
                std::fill(sw_first.begin(), sw_first.end(), 0);
                sw_entered_ms = now_ms();
            }
            last_mode = mode;
            restart_bands();
        }
        // sweep mode (3, sweep.hpp; docs/dev/signal-classifier.md, "Sweep mode: looks on a held round"):
        // the tuners hop every few ms, so heimdall holds ONE round of the sweep for one snapshot per
        // tuner of it (set_sweep_look - the one command this service sends, only in this mode), chosen
        // from the sweep's own spectrum (R4, R5); the snapshots are classified one look at a time
        // while the sweep runs on. Its own branch: the other modes' paths below are unchanged.
        // heimdall sends sweep's 0x2000 together with 0x800, but the mode index is the receiver's own
        // (3, not independent's 2), so the tuners-in-turn branch below never sees a sweep
        if (mode == 3) {
            sweep_step();
            continue;
        }
        sweep::set_busy_gate(false);   // (R5b: out of sweep mode - one relaxed store)
        // parked: the noise source (calibration) - the tracks go, a burst of
        // the noise source is no signal; a retune's settling packets
        if (doa_is_calibrating() || now_ms() - g_noise_ms.load() < NOISE_HOLD_MS) {
            if (any_tracks()) {
                clear_all();
                clear_tracks_pub();
            }
            set_parked("calibrating (noise source on)");
            rest(250);
            continue;
        }
        if (now_ms() < settle_until) {
            age_out(true);
            set_parked("settling after a retune");
            rest(settle_until - now_ms());
            continue;
        }

        // the tuner and its exact centre: coherent mode the selected antenna;
        // else the bands in turn (rules::pick_band - tuners on one band are
        // looked at once; a band nobody has looked at yet first; a retuned
        // tuner settles SETTLE_MS first, the others go on meanwhile)
        const int M = std::clamp(active_num_elements.load(), 1, MAX_CHANNELS);
        // heimdall lowered the channel count: the trackers of the tuners gone
        // go too (they kept their tracks on a frozen clock and came back aged)
        for (int i = M; i < MAX_CHANNELS; i++)
            if (!tt[size_t(i)].trk.tracks().empty()) fresh_tracks(tt[size_t(i)]);
        int ch = 0;
        bool first_look = false;
        if (mode == 0) {
            ch = std::clamp(active_channel.load(), 0, M - 1);
        } else {
            update_slots(M);
            rr_next = rr;   // (taken only when the look starts)
            ch = rules::pick_band(slots, reps, rr_next, now_ms(), first_look);
            if (ch < 0) {
                int64_t wait = -1;
                for (int i = 0; i < M; i++)
                    if (reps[size_t(i)] == i && slots[size_t(i)].settle_until_ms > now_ms())
                        wait = wait < 0 ? slots[size_t(i)].settle_until_ms - now_ms() : std::min(wait, slots[size_t(i)].settle_until_ms - now_ms());
                if (wait >= 0) {   // every band settling after a retune
                    age_out(true);
                    set_parked("settling after a retune");
                    rest(std::max<int64_t>(wait, 20));
                    continue;
                }
                ch = 0;   // (no tuner has a frequency: "no data" below)
            }
        }
        const uint64_t want_hz = mode == 0 ? coherent_tuner_hz() : exact_tuner_hz(ch);
        if (want_hz == 0) {
            age_out(false);
            set_parked("no data from the receiver");
            rest(1000);
            continue;
        }
        // the CPU budget: wait the period planned after the latest look -
        // unless this is a band's first look and the debt allows it
        if (last_start_ms >= 0) {
            const double elapsed = static_cast<double>(now_ms() - last_start_ms) / 1000.0;
            const double cap = FIRST_LOOK_DEBT_LOOKS * ewma_ms / 1000.0;
            const bool skip = first_look && loadguard::level() == 0 && budgets.may_skip(0, elapsed, ewma_ms / 1000.0, cap);
            if (!skip && elapsed < rest_s()) {
                rest(static_cast<int64_t>(std::ceil((rest_s() - elapsed) * 1000.0)));
                continue;   // (everything again: parked, retunes, the mode, the band)
            }
        }

        const int64_t cycle0 = now_ms();
        if (mode != 0) rr = rr_next;
        const Result r = capture(ch);
        if (g_stop.load()) break;
        if (r == CAP_CANCEL) {
            if (g_enabled.load() && now_ms() - cycle0 >= CAPTURE_TIMEOUT_MS) {
                age_out(false);
                set_parked("no data from the receiver");
                rest(500);
            }
            continue;
        }
        if (r == CAP_NOISE) continue;   // parked on the next round
        if (r == CAP_RETUNE) {
            if (mode == 0) settle_until = now_ms() + SETTLE_MS;
            else slots[size_t(ch)].settle_until_ms = now_ms() + SETTLE_MS;   // (its own; the others go on)
            age_out(true);
            // tuners in turn: wait for it to settle and choose again - its band, still the oldest, is tried
            // at once (once: a second abort in a row goes the usual way). Before, the next band was taken
            // right away and the aborted one came a whole period later - with a tuner retuned every period
            // + capture, again just before the next retune: a swap every 2.8 s gave the swapped bands 2
            // looks in 1200 s against 142 (the rules test's model; docs/dev/signal-classifier.md, L3)
            if (mode != 0 && retried != ch) {
                retried = ch;
                rest(SETTLE_MS);
            } else {
                retried = -1;
            }
            continue;
        }
        if (r != CAP_OK) {              // the channel count changed: choose again
            age_out(true);
            continue;
        }
        if (operating_mode_index() != mode) continue;

        // the capture's centre: the exact request when the header agrees
        // (float32 is ~64 Hz exact near 1 GHz), else the header's
        double centre;
        {
            std::lock_guard<std::mutex> lk(g_cap_mu);
            centre = static_cast<double>(g_cap.freq);
        }
        const double exact = static_cast<double>(mode == 0 ? coherent_tuner_hz() : exact_tuner_hz(ch));
        if (exact > 0 && std::abs(exact - centre) < 2000.0) centre = exact;
        if (!(centre > 0)) continue;

        set_parked("");
        retried = -1;
        // the budget's clock: looks that were analysed (a capture that ended
        // early cost nothing - the next one may follow at once, as before)
        if (last_start_ms >= 0) budgets.started(0, static_cast<double>(cycle0 - last_start_ms) / 1000.0, ewma_ms / 1000.0);
        last_start_ms = cycle0;
        // this band's tracker (coherent: [0]; tuners in turn: its lead's slot -
        // no regroup between the pick and here) and its settled tracks, which
        // this look does not classify (S1, see known_bands)
        TunerTracks& x = tt[size_t(mode == 0 ? 0 : ch)];
        const std::vector<sigclass::KnownBand> known = known_bands(x, mode == 0);
        x.looks++;
        const auto t0 = std::chrono::steady_clock::now();
        // (the buffer is the worker's while not armed)
        const std::vector<sigclass::Scored> res =
            analyzer.analyze(g_cap.buf.data(), sigclass::NOMINAL_SNAPSHOT_SAMPLES, static_cast<double>(SAMPLE_RATE_HZ), &model,
                             nullptr, centre, &known);   // (centre: the RF mask of the model)
        if (!g_snap_dump.empty()) {
            std::ostringstream m;
            m << "\"mode\":\"" << mode << "\",\"tuner\":" << ch << ",\"centre\":" << std::fixed << std::setprecision(0) << centre
              << ",\"known\":" << known.size();
            snap_dump(g_cap.buf.data(), m.str(), res);
        }
        const double ms = stretch(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        ewma_ms = ewma_ms > 0 ? ewma_ms + 0.3 * (ms - ewma_ms) : ms;
        // the next look's period (the budget; a first-look debt lengthens it)
        const double period_s = budgets.plan(0, ewma_ms / 1000.0);
        period_now = period_s;
        const double t = now_s();
        // this band's look: its tracker's clock moves on (see TunerTracks)
        if (x.last_look >= 0) x.clock += mode == 0 ? t - x.last_look : std::min(t - x.last_look, EXPIRE_STEP_S);
        x.last_look = t;
        if (mode != 0) rules::note_look(slots, reps, ch, first_look, look_seq++);
        ceiling();
        const std::vector<sigclass::Track>& tracks = x.trk.update(res, centre, x.clock);
        std::vector<std::pair<int, double>> seen;
        std::vector<int> ids;
        seen.reserve(tracks.size());
        ids.reserve(tracks.size());
        for (const sigclass::Track& k : tracks) {
            const double sa = x.seen_at(k.id);
            seen.push_back({k.id, k.updated || sa < 0 ? t : sa});
            ids.push_back(k.id);
        }
        x.seen = std::move(seen);
        rules::follow_ids(x.book, ids, next_pub);   // (the ids the pages get: INV-I)
        // (a retune during the capture: the band trackers follow the tuners first - INV-E)
        if (mode != 0) update_slots(M);
        std::vector<PubTrack> pub = make_pub(mode, centre, true);
        {
            std::lock_guard<std::mutex> lk(g_st_mu);
            g_tracks = std::move(pub);
            g_analyze_ms = ewma_ms;
            g_period_ms = period_s * 1000.0;
            g_snapshots++;
            const size_t li = size_t(mode == 0 ? 0 : ch);
            if (g_looks.size() <= li) g_looks.resize(li + 1, 0);
            g_looks[li]++;
        }
        publish(false);
        // (the rest before the next look: at the top, once its band is known)
    }
}

}  // namespace

// --- the tap (data receiver thread) ------------------------------------------
void on_packet(const uint8_t* iq, uint32_t channels, uint32_t samples, const float* freq_hz, bool noise, bool retuning,
               bool gap, uint64_t pkt_seq, uint32_t fcc) {
    std::lock_guard<std::mutex> lk(g_cap_mu);
    if (!g_armed.load(std::memory_order_relaxed)) return;
    if (g_mcap.on) {
        // sweep mode (R2): every tuner of the round into its own buffer while its header frequency is
        // its hop's centre and the packet is valid; a flagged packet, another frequency or a gap
        // restarts that tuner's run. No trail packets (no noise source in this mode); a noise packet
        // still ends the look (parked as elsewhere)
        MCap& m = g_mcap;
        if (m.first) {
            m.first = false;
            m.channels = channels;
        }
        if (channels != m.channels) {
            finish_locked(CAP_LAYOUT);
            return;
        }
        if (noise) {
            g_noise_ms.store(now_ms(), std::memory_order_relaxed);
            finish_locked(CAP_NOISE);
            return;
        }
        const size_t per = static_cast<size_t>(samples) * 2;
        const size_t need = 2 * sigclass::NOMINAL_SNAPSHOT_SAMPLES;
        bool all = true;
        for (int k = 0; k < m.n; k++) {
            MChan& c = m.c[size_t(k)];
            if (c.done) continue;
            all = false;
            if (gap) c.have = 0;
            // a round change (the 8091 frequency change counter, + 1 per round) inside the run: heimdall's hop
            // flushes its queue and gates every dongle's packets from before the settle's end - EVERY channel's
            // samples, also those of a tuner that stays on its hop (its block shorter than the plan's rounds),
            // with no flagged packet in between when the hop takes less than a packet. Glued over, the gap was a
            // phase / modulation step in the snapshot: a strong narrow signal's spectrum spread into a wide
            // one-look "Carrier" (2026-12-06, the snapshot trace). With one round the counter moves every dwell
            // but nothing is flushed (no tuner moves): the run goes on
            if (m.rounds && c.have > 0 && fcc != c.fcc0) c.have = 0;
            // (a tuner of the plan the stream does not carry delivers nothing: the look ends with what came -
            // R12b - instead of ending at once and being asked again on every packet, C1 of the review)
            if (c.ch < 0 || static_cast<uint32_t>(c.ch) >= channels || c.ch >= MAX_CHANNELS) {
                c.have = 0;
                continue;
            }
            const double f = static_cast<double>(freq_hz[c.ch]);
            bool on = !retuning && is_finite_value(f) && f > 0;
            if (on) {
                const long long h = std::llround((f - m.f0) / m.step);
                if (c.any) {
                    on = h >= c.blo && h < c.bhi;
                    if (on && h != c.hop) {   // (paused: whatever hop it stands on - a new one restarts)
                        c.hop = static_cast<int>(h);
                        c.have = 0;
                    }
                } else {
                    on = h == c.hop;
                }
                on = on && std::fabs(f - (m.f0 + static_cast<double>(h) * m.step)) <= HOP_TOL_HZ;
            }
            if (!on) {
                c.have = 0;
                continue;
            }
            if (c.have == 0) {
                c.run_ms = now_ms();
                c.seq0 = pkt_seq;
                c.fcc0 = fcc;
                c.f = static_cast<float>(f);
            }
            c.seq1 = pkt_seq;
            c.fcc1 = fcc;
            const size_t n = std::min(per, need - c.have);
            std::memcpy(c.buf.data() + c.have, iq + static_cast<size_t>(c.ch) * per, n);
            c.have += n;
            if (c.have >= need) c.done = true;
        }
        if (!all) {
            for (int k = 0; k < m.n; k++)
                if (!m.c[size_t(k)].done) return;
        }
        finish_locked(CAP_OK);
        return;
    }
    Cap& c = g_cap;
    if (gap) {   // bytes lost: start over (the snapshot must be contiguous)
        c.gaps++;
        c.have = 0;
        c.trail = -1;
    }
    if (c.first) {
        c.first = false;
        c.channels = channels;
        c.freq = (c.ch >= 0 && static_cast<uint32_t>(c.ch) < channels && c.ch < MAX_CHANNELS) ? freq_hz[c.ch] : 0.0f;
    }
    if (channels != c.channels || c.ch < 0 || static_cast<uint32_t>(c.ch) >= channels || c.ch >= MAX_CHANNELS) {
        finish_locked(CAP_LAYOUT);
        return;
    }
    if (noise) {
        g_noise_ms.store(now_ms(), std::memory_order_relaxed);
        finish_locked(CAP_NOISE);
        return;
    }
    if (retuning || std::abs(freq_hz[c.ch] - c.freq) > 1.0f) {
        finish_locked(CAP_RETUNE);
        return;
    }
    if (c.trail < 0) {
        const size_t per = static_cast<size_t>(samples) * 2;
        const size_t n = std::min(per, c.need - c.have);
        std::memcpy(c.buf.data() + c.have, iq + static_cast<size_t>(c.ch) * per, n);
        c.have += n;
        if (c.have >= c.need) c.trail = 0;
    } else if (++c.trail >= TRAIL_PACKETS) {
        finish_locked(CAP_OK);
    }
}

// --- control (uWS loop thread) / main --------------------------------------------
void set_enabled(bool on) {
    const bool was = g_enabled.exchange(on);
    if (was == on) return;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_wake = true;
    }
    g_cv.notify_all();
    if (!on) {
        sweep::set_busy_gate(false);   // (R5b: the engine stops testing at its next commit)
        cancel_capture();
        cancel_look();   // (sweep mode: a standing request goes - only while still in sweep mode)
    }
    std::cout << "Signal ID " << (on ? "on" : "off") << std::endl;
    publish(true);
}

void before_mode_command(int mode, bool cancel) {
    std::lock_guard<std::mutex> lk(g_cmd_mu);
    const bool leaving = operating_mode_index() == 3 && mode != 3;
    if (leaving && g_look_standing.exchange(false)) {
        sweep::set_look_standing(false);
        if (cancel) {   // (the OPERATING_MODE path: still in sweep mode, before set_operating_mode; a mode
                        // heimdall took on its own has dropped the request there already)
            g_looks_cancelled.fetch_add(1);
            SWLOG("cmd cancel (mode " << mode << ")");
            DataReceiver::send_control_command_on(look_cmd(0, 0));
        }
    }
    g_cmd_mode.store(mode);
}

void on_sweep_run(bool run) {
    if (!run) cancel_look();   // (R3 from now on: the tuners stand)
}

void ingest_control_reply(const char* data, size_t n) {
    // heimdall's lines: its status (twice a second; "sweep":{...} always, with "look":{...} when it has
    // set_sweep_look) and its answers ({"status":...}). Whole lines only
    static std::mutex mu;
    static std::string buf;
    std::lock_guard<std::mutex> lk(mu);
    buf.append(data, n);
    if (buf.size() > (64u << 10)) buf.erase(0, buf.size() - (64u << 10));
    size_t nl;
    while ((nl = buf.find('\n')) != std::string::npos) {
        const std::string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        const bool reply = line.compare(0, 10, "{\"status\":") == 0;
        if (!reply) {
            const size_t sw = line.find("\"sweep\":{");
            if (sw != std::string::npos) {
                const size_t lk = line.find("\"look\":{", sw);
                const int cap = lk != std::string::npos ? 1 : -1;
                if (g_look_cap.exchange(cap) != cap)
                    std::cout << "Signal ID: heimdall " << (cap > 0 ? "has" : "does not have") << " set_sweep_look (sweep mode)" << std::endl;
                // R12b: our request, which heimdall took, stands no more (done, short, dropped)
                static const std::string none = "\"round\":-1,\"packets\":0,";
                if (cap > 0 && line.compare(lk + 8, none.size(), none) == 0) {
                    int taken = HM_TAKEN;
                    if (g_hm_look.compare_exchange_strong(taken, HM_GONE)) SWLOG("heimdall: the look stands no more");
                }
            }
            continue;
        }
        // the reply to our ask: taken - only set_sweep_look's own reply for it (rules::look_reply_taken: a
        // set_sweep's reply carries a "look" too)
        if (line.find("\"status\":\"success\"") != std::string::npos) {
            if (rules::look_reply_taken(line, g_ask_round.load(), g_ask_packets.load())) {
                int asked = HM_ASKED;
                g_hm_look.compare_exchange_strong(asked, HM_TAKEN);
            }
            continue;
        }
        // heimdall's refusal of set_sweep_look: every one starts "set_sweep_look: " (C4 of the review: the
        // "round must be ..." texts had no "look" and went unseen) - counted, logged, and the look ends (R12b)
        if (line.find("\"set_sweep_look: ") != std::string::npos) {
            static int64_t told = 0;
            g_look_errors.fetch_add(1);
            int asked = HM_ASKED;
            g_hm_look.compare_exchange_strong(asked, HM_REFUSED);
            SWLOG("heimdall refused: " << line.substr(0, 160));
            if (now_ms() - told > 10000) {
                told = now_ms();
                std::cerr << "Signal ID: heimdall refused set_sweep_look: " << line.substr(0, 200) << std::endl;
            }
            continue;
        }
        const int64_t asked = g_look_asked_ms.load();
        if (asked == 0 || now_ms() - asked > 2000) continue;
        // "Unknown command" soon after an ask: an older heimdall - but only while its status has not said (any
        // command of the receiver's can draw that answer; a status that shows "look" wins, and the next status
        // corrects a wrong guess). heimdall took nothing then, so nothing is left standing (R1b)
        if (line.find("\"Unknown command\"") != std::string::npos && g_look_cap.load() == 0) {
            int zero = 0;
            if (g_look_cap.compare_exchange_strong(zero, -1))
                std::cout << "Signal ID: heimdall does not know set_sweep_look (an older heimdall)" << std::endl;
        }
    }
}

std::string sweep_debug() {
    std::ostringstream o;
    const sweep::BusyStats b = sweep::busy_stats();
    o << "{\"looks_sent\":" << g_looks_sent.load() << ",\"looks_cancelled\":" << g_looks_cancelled.load() << ",\"look_errors\":" << g_look_errors.load()
      << ",\"look_cap\":" << g_look_cap.load() << ",\"standing\":" << (g_look_standing.load() ? "true" : "false") << ",\"busy_hops\":" << b.hops
      << ",\"busy_flagged\":" << b.busy << ",\"busy_bin\":" << b.bin << ",\"busy_win\":" << b.win << ",\"busy_floor\":" << b.floor << "}";
    return o.str();
}

bool enabled() { return g_enabled.load(); }

std::string state_json() {
    std::lock_guard<std::mutex> lk(g_st_mu);
    return build_json_locked(nullptr);
}

void start() {
    if (g_thread) return;
    g_thread = new std::thread(worker);
}

void stop() {
    g_stop.store(true);
    cancel_capture();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_wake = true;
    }
    g_cv.notify_all();
    if (g_thread && g_thread->joinable()) g_thread->join();
}

}  // namespace sigsvc
