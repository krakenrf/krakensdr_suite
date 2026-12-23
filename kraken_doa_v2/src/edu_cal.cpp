// Educational mode's Calibration lab - see edu_cal.hpp and
// docs/dev/educational-doa.md "The lab"
#include "edu_cal.hpp"

#include "config.hpp"
#include "globals.hpp"
#include "net_ports.hpp"
#include "playback.hpp"
#include "networking/tcp_client.hpp"
#include "networking/websocket_server.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace educal {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto STALE_AFTER = std::chrono::seconds(5);        // heimdall's status is 2 Hz
constexpr auto MIN_GAP = std::chrono::milliseconds(150);      // pages hear it at most this often
constexpr size_t MAX_PENDING = 256 * 1024;                   // a longer line is garbage
constexpr double MAX_SHIFT = 10000.0;                        // samples, heimdall's own limit

std::mutex mtx;
std::string pending;          // the status line being received
std::string fields;           // heimdall's calibration fields of the last status, as JSON members
bool heard = false;
Clock::time_point heard_at, told_at;
bool owed = false;            // a status was held back by MIN_GAP: one deferred send is scheduled
std::atomic<bool> inflight{false};
std::string busy_action;      // under mtx
unsigned reply_seq = 0;       // under mtx

// The lab's own connection to heimdall while Educational mode is on (link_main): its 2 Hz status as
// soon as it is sent, the commands, their replies and - asked for right behind each command - the
// state after it, all in order. The shared control socket (ingest) is read once a second only: a
// click took up to 1.5 s to show (2026-12-22); it stays the source while this link is down.
std::mutex link_mtx;                      // the socket's send / open / close, link_stop
std::condition_variable link_cv;
TCPClient link_sock;                      // receives on link_main alone
std::thread link_thread;
bool link_stop = false;                   // under link_mtx
std::atomic<bool> link_up{false};         // connected and a status was heard on it
struct Asked {                            // the command sent on the link (under mtx)
    bool active = false, answered = false, ok = false;
    std::string message, raw;
    Clock::time_point at;
} asked;
constexpr auto REPLY_WAIT = std::chrono::seconds(5);

// The JSON value of top-level member `key` as it is in the text (string with
// its quotes, object / array balanced, scalar). false: not there.
bool json_raw(const std::string& json, const std::string& key, std::string& out) {
    int depth = 0;
    size_t p = 0;
    auto skip_string = [&](size_t q) {   // q at the opening quote -> past the closing one
        q++;
        while (q < json.size() && json[q] != '"') q += json[q] == '\\' ? 2 : 1;
        return q + 1;
    };
    while (p < json.size()) {
        const char c = json[p];
        if (c == '"') {
            const size_t e = skip_string(p);
            if (depth == 1 && e - p - 2 == key.size() && json.compare(p + 1, key.size(), key) == 0) {
                size_t q = e;
                while (q < json.size() && std::isspace(static_cast<unsigned char>(json[q]))) q++;
                if (q < json.size() && json[q] == ':') {
                    q++;
                    while (q < json.size() && std::isspace(static_cast<unsigned char>(json[q]))) q++;
                    if (q >= json.size()) return false;
                    size_t v = q;
                    if (json[q] == '"') {
                        v = skip_string(q);
                    } else if (json[q] == '{' || json[q] == '[') {
                        int d = 0;
                        while (v < json.size()) {
                            if (json[v] == '"') { v = skip_string(v); continue; }
                            if (json[v] == '{' || json[v] == '[') d++;
                            else if (json[v] == '}' || json[v] == ']') { if (--d == 0) { v++; break; } }
                            v++;
                        }
                        if (d != 0) return false;
                    } else {
                        while (v < json.size() && json[v] != ',' && json[v] != '}' && json[v] != ']' &&
                               !std::isspace(static_cast<unsigned char>(json[v]))) v++;
                    }
                    if (v > json.size()) return false;
                    out = json.substr(q, v - q);
                    return !out.empty();
                }
            }
            p = e;
            continue;
        }
        if (c == '{' || c == '[') depth++;
        else if (c == '}' || c == ']') depth--;
        p++;
    }
    return false;
}

// heimdall's members the lab shows (copied as they are). lag_shift /
// channel_sample_corr_ppm: heimdall's lag shift (scramble_lags / shift_lags).
const char* const KEYS[] = {
    "calibration_mode", "noise_source", "phase_state", "calibration_state", "manual_calibration",
    "channel_lag", "channel_lag_state", "channel_measured", "channel_comp", "num_channels",
    "generic_rtlsdr", "operating_mode", "lag_shift", "channel_sample_corr_ppm", "coherence_events",
    "recovering", "lag_no_peak", "per_bin_eq_applied", "cal_check"};

// Caller holds mtx
std::string state_json_locked() {
    const bool fresh = heard && Clock::now() - heard_at <= STALE_AFTER;
    std::string s = "{\"state\":\"";
    s += !fresh ? "none" : fields.find("\"manual_calibration\"") == std::string::npos ? "old" : "ok";
    s += "\",\"playback\":";
    s += playback::active() ? "true" : "false";
    s += ",\"busy\":\"" + json_escape(inflight.load() ? busy_action : std::string()) + "\"";
    s += ",\"heimdall\":{" + (fresh ? fields : std::string()) + "}}";
    return s;
}

// One line from heimdall's shared socket: a status (every one has num_channels)
// is kept; replies to other commands are not ours. Caller holds mtx. true = tell the pages
// (quiet: the caller sends it)
bool handle_line(const std::string& line, bool quiet = false) {
    std::string v;
    if (!json_raw(line, "num_channels", v)) return false;
    std::string f;
    for (const char* k : KEYS) {
        std::string raw;
        if (!json_raw(line, k, raw) || raw.size() > 16384) continue;
        if (!f.empty()) f += ',';
        f += '"';
        f += k;
        f += "\":";
        f += raw;
    }
    fields = std::move(f);
    heard = true;
    heard_at = Clock::now();
    if (quiet || !doa_educational.load(std::memory_order_relaxed)) return false;
    if (heard_at - told_at < MIN_GAP) {
        // Held back - but it may be the newest for a while (statuses come in a
        // burst after a stall, then 2 Hz): send the latest once the gap is over,
        // or the page shows the burst's oldest until the next status
        if (!owed) {
            owed = true;
            const auto due = told_at + MIN_GAP;
            std::thread([due] {
                std::this_thread::sleep_until(due);
                std::string msg;
                {
                    std::lock_guard<std::mutex> lock(mtx);
                    if (!owed) return;
                    owed = false;
                    if (!doa_educational.load(std::memory_order_relaxed)) return;
                    told_at = Clock::now();
                    msg = "{\"edu_cal\":" + state_json_locked() + "}";
                }
                WebSocketServer::broadcast_json_message(msg);
            }).detach();
        }
        return false;
    }
    owed = false;
    told_at = heard_at;
    return true;
}

void tell_reply(const std::string& action, bool ok, const std::string& message, const std::string& reply_raw) {
    std::string msg;
    {
        std::lock_guard<std::mutex> lock(mtx);
        msg = "{\"edu_cal_reply\":{\"action\":\"" + json_escape(action) + "\",\"ok\":" + (ok ? "true" : "false") +
              ",\"message\":\"" + json_escape(message) + "\",\"seq\":" + std::to_string(++reply_seq);
        if (!reply_raw.empty()) msg += ",\"reply\":" + reply_raw;
        msg += "},\"edu_cal\":" + state_json_locked() + "}";
    }
    WebSocketServer::broadcast_json_message(msg);   // thread-safe (defers to the loop)
}

// A whole JSON object (balanced braces outside strings), so it can be embedded
bool is_object(const std::string& s) {
    if (s.size() < 2 || s.front() != '{' || s.back() != '}') return false;
    int d = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '"') { i++; while (i < s.size() && s[i] != '"') i += s[i] == '\\' ? 2 : 1; continue; }
        if (s[i] == '{' || s[i] == '[') d++;
        else if (s[i] == '}' || s[i] == ']') { if (--d < 0) return false; }
    }
    return d == 0;
}

// A reply line (it has "status"): its verdict and text, and the whole object when it can be embedded
void read_reply(const std::string& line, const std::string& status, bool& ok, std::string& message, std::string& raw) {
    json_find(line, "message", message);
    ok = status == "success";
    if (!ok && message == "Unknown command") message = "this heimdall is too old for it - update it";
    if (message.empty()) message = ok ? "done" : "heimdall refused it";
    if (is_object(line) && line.size() < 8192) raw = line;
}

// The command on the lab's link is over: free the lab, tell the pages (with the state heard since)
void finish_asked(bool ok, const std::string& message, const std::string& raw) {
    std::string action;
    {
        std::lock_guard<std::mutex> lock(mtx);
        if (!asked.active) return;
        asked = Asked();
        action = busy_action;
    }
    std::cout << "Calibration lab: " << action << (ok ? " - " : " failed - ") << message.substr(0, 200) << std::endl;
    inflight.store(false);
    tell_reply(action, ok, message, raw);
}

// One line of the lab's link: a status broadcast, a command's reply, or the get_status reply behind it
void link_line(const std::string& line) {
    std::string st, v, msg;
    const bool reply = json_find(line, "status", st), state = json_raw(line, "num_channels", v);
    if (reply && !state) {
        std::lock_guard<std::mutex> lock(mtx);
        if (!asked.active || asked.answered) return;
        asked.answered = true;
        read_reply(line, st, asked.ok, asked.message, asked.raw);
        return;
    }
    if (!state) return;
    Asked done;
    bool tell = false;
    {
        std::lock_guard<std::mutex> lock(mtx);
        link_up.store(true);
        if (reply && asked.active && asked.answered) done = asked;
        // (a broadcast between a command and its reply is from before it: the page keeps the click)
        if (handle_line(line, done.active)) {
            tell = true;
            msg = "{\"edu_cal\":" + state_json_locked() + "}";
        }
    }
    if (done.active) finish_asked(done.ok, done.message, done.raw);
    else if (tell) WebSocketServer::broadcast_json_message(msg);
}

void link_main() {
    std::string rx;
    char buf[8192];
    auto drop = [&] {
        link_up.store(false);
        {
            std::lock_guard<std::mutex> lk(link_mtx);
            link_sock.disconnect();
        }
        rx.clear();
        finish_asked(false, "heimdall closed the connection", "");
    };
    for (;;) {
        const bool want = doa_educational.load(std::memory_order_relaxed) && !playback::active();
        {
            std::unique_lock<std::mutex> lk(link_mtx);
            if (link_stop) break;
            if (!want || !link_sock.is_connected()) {
                if (want && !link_sock.connect_to_port(net_ports::heimdall_control())) link_cv.wait_for(lk, std::chrono::seconds(1));
                else if (!want && !link_sock.is_connected()) link_cv.wait_for(lk, std::chrono::milliseconds(250));
            }
        }
        if (!want) {
            if (link_sock.is_connected()) drop();
            continue;
        }
        if (!link_sock.is_connected()) continue;
        const ssize_t n = link_sock.receive_data(buf, sizeof buf);   // 500 ms timeout
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { drop(); continue; }
        if (n > 0) rx.append(buf, static_cast<size_t>(n));
        size_t nl;
        while ((nl = rx.find('\n')) != std::string::npos) {
            link_line(rx.substr(0, nl));
            rx.erase(0, nl + 1);
        }
        if (rx.size() > MAX_PENDING) rx.clear();
        bool late;
        Asked a;
        {
            std::lock_guard<std::mutex> lock(mtx);
            late = asked.active && Clock::now() - asked.at > REPLY_WAIT;
            a = asked;
        }
        if (late) finish_asked(a.answered && a.ok, a.answered ? a.message : "heimdall did not answer", a.raw);
    }
    std::lock_guard<std::mutex> lk(link_mtx);
    link_up.store(false);
    link_sock.disconnect();
}

// The command on the lab's link. false: the link is down (use run())
bool ask_on_link(const std::string& cmd) {
    if (!link_up.load()) return false;
    {
        std::lock_guard<std::mutex> lock(mtx);
        asked = Asked();
        asked.active = true;
        asked.at = Clock::now();
    }
    const std::string out = cmd + "\n{\"command\":\"get_status\"}\n";
    std::lock_guard<std::mutex> lk(link_mtx);
    if (link_sock.send_data(out.data(), out.size())) return true;
    std::lock_guard<std::mutex> lock(mtx);
    asked = Asked();
    return false;
}

// The command on a connection of its own; its first reply line is the answer
// (heimdall's 2 Hz status lines have no "status" member). Worker thread.
void run(std::string action, std::string cmd) {
    std::string err, message, raw;
    bool ok = false;
    TCPClient c;
    if (!c.connect_to_port(net_ports::heimdall_control())) {
        err = "heimdall is not running (no answer on its control port " + std::to_string(net_ports::heimdall_control()) + ")";
    } else {
        cmd += '\n';
        if (!c.send_data(cmd.data(), cmd.size())) err = "heimdall's control port closed";
        std::string rx;
        char buf[4096];
        const auto t0 = Clock::now();
        while (err.empty() && !ok && message.empty() && Clock::now() - t0 < std::chrono::seconds(5)) {
            const ssize_t n = c.receive_data(buf, sizeof buf);   // 500 ms timeout
            if (n == 0) { err = "heimdall closed the connection"; break; }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;   // (the 500 ms timeout)
                err = "heimdall's control port: receive failed";
                break;
            }
            rx.append(buf, static_cast<size_t>(n));
            size_t nl;
            while ((nl = rx.find('\n')) != std::string::npos) {
                std::string line = rx.substr(0, nl);
                rx.erase(0, nl + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                std::string st;
                if (!json_find(line, "status", st)) continue;   // a status broadcast
                read_reply(line, st, ok, message, raw);
                break;
            }
            if (rx.size() > 65536) rx.clear();
        }
        if (err.empty() && !ok && message.empty()) err = "heimdall did not answer";
    }
    if (!err.empty()) message = err;
    std::cout << "Calibration lab: " << action << (ok ? " - " : " failed - ") << message.substr(0, 200) << std::endl;
    inflight.store(false);
    tell_reply(action, ok, message, raw);
}

// "EDU_CAL:..." -> heimdall's command, "" with why set when it isn't one
std::string command_for(const std::string& a, const std::string& arg, std::string& why) {
    auto num_ok = [](const std::string& s, double& v) {
        if (s.empty() || s.size() > 16) return false;
        char* end = nullptr;
        v = std::strtod(s.c_str(), &end);
        return end && *end == 0 && is_finite_value(v);
    };
    if (a == "mode" && (arg == "manual" || arg == "auto"))
        return "{\"command\":\"set_calibration_mode\",\"mode\":\"" + arg + "\"}";
    if (a == "noise" && (arg == "1" || arg == "0"))
        return std::string("{\"command\":\"set_noise_source\",\"enable\":") + (arg == "1" ? "true" : "false") + "}";
    if (arg.empty()) {
        if (a == "check") return "{\"command\":\"check_calibration\"}";
        if (a == "lag" || a == "measure" || a == "phase" || a == "full") return "{\"command\":\"calibration_step\",\"step\":\"" + a + "\"}";
        if (a == "apply") return "{\"command\":\"apply_calibration\"}";
        if (a == "clear") return "{\"command\":\"clear_calibration\"}";
        if (a == "scramble") return "{\"command\":\"scramble_lags\"}";
        if (a == "cancel") return "{\"command\":\"cancel_lag_shift\"}";
    }
    if (a == "scramble") {
        double v = 0;
        if (!num_ok(arg, v) || v < 1 || v > MAX_SHIFT) { why = "scramble: 1 - 10000 samples"; return ""; }
        return "{\"command\":\"scramble_lags\",\"max_samples\":" + std::to_string(static_cast<int>(std::lround(v))) + "}";
    }
    if (a == "shift") {
        std::ostringstream o;
        o << "{\"command\":\"shift_lags\",\"samples\":[0";
        std::stringstream ss(arg);
        std::string t;
        int n = 0;
        while (std::getline(ss, t, ',')) {
            double v = 0;
            if (!num_ok(t, v) || std::fabs(v) > MAX_SHIFT || ++n > 7) { why = "shift: up to 7 values, each within +-10000 samples"; return ""; }
            o << ',' << v;
        }
        if (n == 0) { why = "shift: no values"; return ""; }
        o << "]}";
        return o.str();
    }
    why = "unknown calibration lab action";
    return "";
}

}  // namespace

void ingest(const char* data, size_t n) {
    if (link_up.load()) return;   // (the lab's own link is ahead of this socket)
    bool tell = false;
    std::string msg;
    {
        std::lock_guard<std::mutex> lock(mtx);
        for (size_t i = 0; i < n; i++) {
            if (data[i] == '\n') {
                if (handle_line(pending)) tell = true;
                pending.clear();
            } else if (pending.size() < MAX_PENDING) {
                pending.push_back(data[i]);
            }
        }
        if (pending.size() >= MAX_PENDING) pending.clear();
        if (tell) msg = "{\"edu_cal\":" + state_json_locked() + "}";
    }
    if (tell) WebSocketServer::broadcast_json_message(msg);
}

bool is_command(std::string_view m) { return m.starts_with("EDU_CAL:"); }

std::string handle_command(std::string_view m, bool from_page) {
    std::string body(m.substr(8, 200));
    const size_t c = body.find(':');
    const std::string action = body.substr(0, c);
    const std::string arg = c == std::string::npos ? "" : body.substr(c + 1);
    auto refuse = [&](const std::string& why) {
        std::cout << "Calibration lab: " << action.substr(0, 20) << " refused (" << why << ")" << std::endl;
        tell_reply(action.substr(0, 20), false, why, "");
        return why;
    };
    if (!from_page) return "the calibration lab is run from the page only";
    if (!doa_educational.load(std::memory_order_relaxed)) return refuse("only in Educational mode");
    if (playback::active()) return refuse("Playback: stop it to calibrate the real receiver");
    std::string why;
    std::string cmd = command_for(action, arg, why);
    if (cmd.empty()) return refuse(why);
    bool expect = false;
    if (!inflight.compare_exchange_strong(expect, true)) return refuse("wait - the last step is still being sent");
    {
        std::lock_guard<std::mutex> lock(mtx);
        busy_action = action;
    }
    std::cout << "Calibration lab: " << action << (arg.empty() ? "" : " " + arg.substr(0, 60)) << " (asking heimdall)" << std::endl;
    if (!ask_on_link(cmd)) std::thread(run, action, std::move(cmd)).detach();
    return "";
}

void educational_changed() {
    std::lock_guard<std::mutex> lk(link_mtx);
    if (link_stop) return;
    if (!link_thread.joinable() && doa_educational.load(std::memory_order_relaxed)) link_thread = std::thread(link_main);
    link_cv.notify_all();
}

void stop() {
    {
        std::lock_guard<std::mutex> lk(link_mtx);
        link_stop = true;
    }
    link_cv.notify_all();
    if (link_thread.joinable()) link_thread.join();   // (at most a receive timeout, 500 ms)
}

void leave_educational() {
    if (playback::active()) return;   // (nothing reaches heimdall during a playback)
    {
        std::lock_guard<std::mutex> lock(mtx);
        const bool fresh = heard && Clock::now() - heard_at <= STALE_AFTER;
        // heimdall in the lab's manual mode (not plain --kerberos: no steps there)
        if (!fresh || fields.find("\"calibration_mode\":\"manual\"") == std::string::npos ||
            fields.find("\"steps_available\":true") == std::string::npos)
            return;
    }
    std::thread([] {
        // after a step already being sent (one at a time), at most 6 s later
        const auto t0 = Clock::now();
        bool expect = false;
        while (!inflight.compare_exchange_strong(expect, true)) {
            expect = false;
            if (Clock::now() - t0 > std::chrono::seconds(6)) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        {
            std::lock_guard<std::mutex> lock(mtx);
            busy_action = "mode";
        }
        std::cout << "Calibration lab: Educational mode left - heimdall back to automatic calibration" << std::endl;
        run("mode", "{\"command\":\"set_calibration_mode\",\"mode\":\"auto\"}");
    }).detach();
}

std::string state_message() {
    std::lock_guard<std::mutex> lock(mtx);
    return "{\"edu_cal\":" + state_json_locked() + "}";
}

}  // namespace educal
