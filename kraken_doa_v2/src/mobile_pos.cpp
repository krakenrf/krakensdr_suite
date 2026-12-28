// The location source Phone: a page's Geolocation as the station's position
// (docs/dev/navigation.md section 12; docs/dev/nav-phone-position.md).
#include "mobile_pos.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>

#include "config.hpp"
#include "globals.hpp"
#include "station_info.hpp"
#include "networking/websocket_server.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

namespace mobilepos {
namespace {

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int64_t epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

constexpr int64_t MAX_AGE_MS = static_cast<int64_t>(MOBILE_POS_MAX_AGE_S) * 1000;
constexpr int64_t STATE_MIN_MS = 1000;   // a change is told at most once a second (rule M10)

struct State {
    // the feeder: the page's own id (random, per page load), its browser's id
    // (random, kept by the browser), the socket its claim came on
    std::string page, dev;
    uint64_t sock = 0;
    // the last fix that counted as a position, as gpsd's snapshot would hold it
    bool have_good = false;
    int64_t good_ms = 0;          // its arrival (steady clock)
    double good_t = NAN;          // the fix's own time (the phone's clock: only to tell a repeat)
    GpsFix g;                     // lat / lon / alt / speed / track / track_valid, mode, timestamp_ms
    GpsCourseMemo course;
    // the last fix of any accuracy
    bool seen = false;
    int64_t seen_ms = 0;
    double seen_t = NAN;
    double acc = NAN;
    // what the pages were told last
    uint64_t seq = 0;
    std::string told;             // the state without seq / ack
    int64_t told_ms = -1000000;
    bool due = false;             // a change waits for the next tick (the once-a-second limit)
};

std::mutex mu;
State S;
thread_local uint64_t g_cur_sock = 0;
us_timer_t* g_timer = nullptr;

bool id_ok(const std::string& s, size_t lo, size_t hi) {
    if (s.size() < lo || s.size() > hi) return false;
    for (unsigned char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return false;
    return true;
}

// a number of the command: false = absent or null; bad = there but not a finite number
bool num(const std::string& j, const char* key, double& out, bool& bad) {
    std::string v;
    if (!json_find(j, key, v) || v == "null") return false;
    char* end = nullptr;
    const double d = std::strtod(v.c_str(), &end);
    if (v.empty() || end != v.c_str() + v.size() || !is_finite_value(d)) {
        bad = true;
        return false;
    }
    out = d;
    return true;
}

const char* state_word(const State& s, int64_t now) {
    if (s.page.empty()) return "none";
    if (!s.seen) return "waiting";
    if (now - s.seen_ms > MAX_AGE_MS) return "lost";
    return (is_finite_value(s.acc) && s.acc <= MOBILE_POS_MAX_ACC_M) ? "ok" : "poor";
}

// the state without seq / ack (under mu)
std::string body(const State& s, int64_t now) {
    const char* w = state_word(s, now);
    std::string acc = "null";
    if (s.seen && is_finite_value(s.acc) && (w[0] == 'o' || w[0] == 'p'))
        acc = std::to_string(static_cast<long long>(std::llround(std::min(s.acc, 1e6))));
    return std::string("\"feeder\":\"") + s.page + "\",\"dev\":\"" + s.dev + "\",\"state\":\"" + w + "\",\"acc\":" + acc;
}

std::string message(State& s, int64_t now, const std::string& ack) {
    s.told = body(s, now);
    s.told_ms = now;
    s.due = false;
    return "{\"phone_pos\":{\"v\":1,\"seq\":" + std::to_string(++s.seq) + "," + s.told + ack + "}}";
}

std::string ack_json(const std::string& req, const std::string& err) {
    if (req.empty()) return "";
    return ",\"ack\":{\"req\":\"" + req + "\",\"ok\":" + (err.empty() ? "true" : "false") + ",\"error\":\"" + json_escape(err) + "\"}";
}

void clear_feeder(State& s) {
    s.page.clear();
    s.dev.clear();
    s.sock = 0;
    s.have_good = false;
    s.g = GpsFix{};
    s.course = GpsCourseMemo{};
    s.seen = false;
    s.acc = NAN;
    s.good_t = s.seen_t = NAN;
}

// a change since the pages were last told: now, or at the next tick (uWS loop)
void tell_if_changed() {
    std::string out;
    {
        std::lock_guard<std::mutex> lk(mu);
        const int64_t now = steady_ms();
        // the source is no longer Phone: nobody feeds (rule M14)
        if (!S.page.empty() && station_info.getSource() != LocationSource::MOBILE) {
            std::cout << "Phone position: the location source is no longer Phone - the device's feeding ended" << std::endl;
            clear_feeder(S);
        }
        if (body(S, now) == S.told && !S.due) return;
        if (now - S.told_ms < STATE_MIN_MS) {
            S.due = true;
            return;
        }
        out = message(S, now, "");
    }
    WebSocketServer::broadcast_json_message(out);
}

void ensure_timer() {
    if (g_timer || !loop) return;
    g_timer = us_create_timer(reinterpret_cast<struct us_loop_t*>(static_cast<uWS::Loop*>(loop)), 0, 0);
    us_timer_set(g_timer, [](struct us_timer_t*) { tell_if_changed(); }, 500, 500);
}

std::string feed(const std::string& j, bool from_page) {
    std::string req, page, dev, on;
    json_find(j, "req", req);
    if (!id_ok(req, 1, 32)) return "bad request";
    const auto answer = [&](const std::string& err) {
        std::string out;
        {
            std::lock_guard<std::mutex> lk(mu);
            out = message(S, steady_ms(), ack_json(req, err));
        }
        WebSocketServer::broadcast_json_message(out);
        return err;
    };
    if (!from_page || g_cur_sock == 0) return answer("Only a page can give the position");
    if (!json_find(j, "page", page) || !id_ok(page, 8, 32) || !json_find(j, "dev", dev) || !id_ok(dev, 8, 32) ||
        !json_find(j, "on", on) || (on != "1" && on != "0"))
        return answer("bad request");
    ensure_timer();
    if (on == "1") {
        if (station_info.getSource() != LocationSource::MOBILE) return answer("The location is not Phone");
        bool took = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            took = !S.page.empty() && S.page != page;
            if (S.page != page || S.sock != g_cur_sock) {
                clear_feeder(S);
                S.page = page;
                S.dev = dev;
                S.sock = g_cur_sock;
            }
        }
        std::cout << (took ? "Phone position: another device takes over giving the position"
                           : "Phone position: a device gives the position") << std::endl;
    } else {
        bool was = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (S.page == page) {
                clear_feeder(S);
                was = true;
            }
        }
        if (was) std::cout << "Phone position: the device stopped giving the position" << std::endl;
    }
    return answer("");
}

std::string take_fix(const std::string& j, bool from_page) {
    if (!from_page || g_cur_sock == 0) return "Only a page can give the position";
    if (station_info.getSource() != LocationSource::MOBILE) return "The location is not Phone";
    std::string page;
    if (!json_find(j, "page", page) || !id_ok(page, 8, 32)) return "bad fix";
    bool bad = false;
    double lat = NAN, lon = NAN, acc = NAN, spd = NAN, crs = NAN, alt = NAN, t = NAN;
    const bool has_lat = num(j, "lat", lat, bad), has_lon = num(j, "lon", lon, bad), has_acc = num(j, "acc", acc, bad);
    const bool has_spd = num(j, "spd", spd, bad), has_crs = num(j, "crs", crs, bad), has_alt = num(j, "alt", alt, bad);
    const bool has_t = num(j, "t", t, bad);
    if (bad || !has_lat || !has_lon || !has_acc || !has_t) return "bad fix";
    if (lat < -90 || lat > 90 || lon < -180 || lon > 180 || acc < 0) return "bad fix";
    if (has_spd && (spd < 0 || spd > 1000)) return "bad fix";
    if (has_crs && (crs < 0 || crs > 360)) return "bad fix";
    if (has_alt && (alt < -12000 || alt > 100000)) return "bad fix";
    const bool overridden = station_info.overridden();   // a recording plays: fixes are not kept (rule M8)
    {
        std::lock_guard<std::mutex> lk(mu);
        if (S.page != page || S.sock != g_cur_sock) return "Another device gives the position";
        const int64_t now = steady_ms();
        const bool repeat = S.seen && t == S.seen_t;
        S.seen = true;
        S.seen_ms = now;
        S.seen_t = t;
        S.acc = acc;
        if (overridden) {
            S.have_good = false;
            S.g = GpsFix{};
            S.course = GpsCourseMemo{};
        } else if (acc <= MOBILE_POS_MAX_ACC_M) {
            if (repeat && S.have_good && t == S.good_t) {
                S.good_ms = now;   // the same fix again: the device is still there (rule M4)
                S.g.timestamp_ms = epoch_ms();
            } else {
                // a position after none for longer than it counts: the course starts again (gpsd's "no fix")
                if (!S.have_good || now - S.good_ms > MAX_AGE_MS) {
                    S.g = GpsFix{};
                    S.course = GpsCourseMemo{};
                }
                // no speed from the browser: the move since the previous fix, by the fix's own times
                if (!has_spd) {
                    spd = 0;
                    const double dt = (t - S.good_t) / 1000.0;
                    if (S.have_good && S.course.have && dt > 0 && dt <= 10) {
                        constexpr double D2R = M_PI / 180.0;
                        const double x = (lon - S.g.lon) * D2R * std::cos((lat + S.g.lat) * 0.5 * D2R);
                        const double y = (lat - S.g.lat) * D2R;
                        spd = std::sqrt(x * x + y * y) * 6371000.0 / dt;
                    }
                }
                S.g.connected = S.g.device_present = true;
                S.g.mode = has_alt ? 3 : 2;
                S.g.lat = lat;
                S.g.lon = lon;
                S.g.alt = has_alt ? alt : 0.0;
                S.g.speed = spd;
                // a browser gives a course only while it moves (coords.heading: NaN standing, null unknown)
                gps_course_update(S.g, S.course, true, has_crs, has_crs ? std::fmod(crs, 360.0) : 0.0);
                S.g.timestamp_ms = epoch_ms();
                S.have_good = true;
                S.good_ms = now;
                S.good_t = t;
            }
        }
    }
    tell_if_changed();
    return "";
}

}  // namespace

PageSocket::PageSocket(uint64_t id) : prev_(g_cur_sock) { g_cur_sock = id; }
PageSocket::~PageSocket() { g_cur_sock = prev_; }

bool is_command(std::string_view m) {
    return m.starts_with("PHONE_FEED:") || m.starts_with("PHONE_FIX:") || m == "GET_PHONE";
}

std::string handle_command(std::string_view m, bool from_page) {
    try {
        if (m == "GET_PHONE") {
            std::string out;
            {
                std::lock_guard<std::mutex> lk(mu);
                out = message(S, steady_ms(), "");
            }
            WebSocketServer::broadcast_json_message(out);
            return "";
        }
        if (m.size() > 512) return "bad request";
        if (m.starts_with("PHONE_FEED:")) return feed(std::string(m.substr(11)), from_page);
        if (m.starts_with("PHONE_FIX:")) return take_fix(std::string(m.substr(10)), from_page);
    } catch (...) {
        // (never the command itself in a log line: it holds a position)
        return "bad request";
    }
    return "unknown command";
}

void socket_closed(uint64_t id) {
    if (id == 0) return;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (S.page.empty() || S.sock != id) return;
        clear_feeder(S);
    }
    std::cout << "Phone position: the page giving the position closed" << std::endl;
    tell_if_changed();
}

std::string state_message() {
    std::lock_guard<std::mutex> lk(mu);
    const int64_t now = steady_ms();
    // (seq unchanged: a connecting page's own copy)
    return "{\"phone_pos\":{\"v\":1,\"seq\":" + std::to_string(S.seq) + "," + body(S, now) + "}}";
}

GpsFix fix() {
    if (station_info.getSource() != LocationSource::MOBILE) return GpsFix{};
    std::lock_guard<std::mutex> lk(mu);
    if (S.page.empty()) return GpsFix{};
    if (S.have_good && steady_ms() - S.good_ms <= MAX_AGE_MS) return S.g;
    // a feeder without a position that counts: gpsd's "no fix" (no position, no course)
    GpsFix f;
    f.connected = f.device_present = true;
    return f;
}

}  // namespace mobilepos
