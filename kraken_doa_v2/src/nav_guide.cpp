// Guidance: docs/dev/navigation.md section 9 (rules G1 - G23); the design as
// built, its states and timers: docs/dev/nav-router.md section 5.

#include "nav_guide.hpp"

#include "config.hpp"
#include "geo_address.hpp"
#include "globals.hpp"
#include "nav_router.hpp"
#include "networking/websocket_server.hpp"
#include "rdf_mapper.hpp"
#include "roads_file.hpp"
#include "station_info.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace nav {

namespace {

using Clock = std::chrono::steady_clock;
double now_s() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

constexpr double ARRIVE_M = 30;          // rule G11
constexpr double ARRIVED_END_S = 20;     // a point destination: arrived, then the end
constexpr double JITTER_M = 30;          // rule G9: a fix this far behind the last is jitter
constexpr double FRESH_S = 3;            // rule G10: a position newer than this
constexpr double NO_POS_S = 5;           // rule G5
constexpr double RETRY_S = 15;           // rule G10: a failed new route is tried again after this
constexpr int OFF_TICKS = 3;             // rule G10
constexpr double THEN_M = 150;           // rule G4
constexpr double START_THEN_M = 400;     // rule G14 (start)
constexpr size_t WIRE_MAX = 1u << 20;    // rule G6: 1 MiB
constexpr double SLOW_MPS = 2;           // rules G9, G23: under this no heading is measured
constexpr int BACK_FIXES = 2;            // rule G23: new fixes running

// angles in closed form: no value makes a loop run (rule G2)
double wrap180(double d) { return std::remainder(d, 360.0); }   // -180 .. 180
double wrap360(double d) {
    const double r = std::fmod(d, 360.0);
    return r < 0 ? (r + 360.0 < 360.0 ? r + 360.0 : 0.0) : r;   // 0 .. <360
}

// ---- the position as nav takes it (rule G2) ---------------------------------------
// The station's values bounded where they enter navigation: a position not finite or
// outside +-90 / +-180 (or 0, 0) is none, a heading not finite is none (any other modulo
// 360), a speed negative or not finite is unknown (0 here).
struct Fix {
    bool have = false;
    double lat = 0, lon = 0;
    bool moves = false;
    bool hdg_ok = false;
    double hdg = 0;
    double speed = 0;
    int64_t ts = 0;
};

bool valid_pos(double lat, double lon) {
    return is_finite_value(lat) && is_finite_value(lon) && std::fabs(lat) <= 90 && std::fabs(lon) <= 180;
}

Fix fix_of(const StationLocation& loc) {
    Fix f;
    f.moves = source_moves(loc.source);
    f.have = valid_pos(loc.lat, loc.lon) && !(loc.lat == 0 && loc.lon == 0);
    if (f.have) f.lat = loc.lat, f.lon = loc.lon;
    f.hdg_ok = f.moves && loc.heading_valid && is_finite_value(loc.heading);
    if (f.hdg_ok) f.hdg = wrap360(loc.heading);
    f.speed = f.moves && is_finite_value(loc.speed) && loc.speed > 0 ? loc.speed : 0;
    f.ts = loc.timestamp_ms;
    return f;
}

// ---- regions and their open files ------------------------------------------------

std::mutex g_src_mu;
std::function<std::vector<Region>()> g_source;

std::vector<Region> list_regions() {
    std::function<std::vector<Region>()> f;
    {
        std::lock_guard<std::mutex> lk(g_src_mu);
        f = g_source;
    }
    if (f) return f();
    // no source: roads/*.kroads
    std::vector<Region> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it("roads", ec), end; !ec && it != end; it.increment(ec)) {
        const auto& p = it->path();
        if (p.extension() != ".kroads") continue;
        std::error_code e2;
        const uint64_t size = std::filesystem::file_size(p, e2);
        const auto mt = std::filesystem::last_write_time(p, e2).time_since_epoch().count();
        Region r;
        r.id = p.stem().string();
        r.path = "roads/" + p.filename().string();
        r.generation = size * 1000003ull + static_cast<uint64_t>(mt);
        out.push_back(r);
    }
    std::sort(out.begin(), out.end(), [](const Region& a, const Region& b) { return a.id < b.id; });
    return out;
}

std::string regions_sig(const std::vector<Region>& v) {
    std::string s;
    for (const Region& r : v) s += r.id + ":" + std::to_string(r.generation) + ";";
    return s;
}

// A mapping is never closed under a search that reads it (rule G18): the search holds
// the file too, so a release that gives up waiting drops only nav's own hold - the
// mapping closes when the search lets go.
struct OpenFile {
    std::shared_ptr<roads::RoadFile> f;
    uint64_t gen = 0;
    int in_use = 0;
};
std::mutex g_map_mu;                 // the open files (never held with g_mu)
std::condition_variable g_map_cv;
std::map<std::string, OpenFile> g_files;
// a released region (rule G18) is not opened again until the store's listing shows a
// new file (another generation) or no longer has it: between the hook and the store's
// delete / replace the listing still names the old file
struct Block {
    uint64_t gen = 0;   // the generation released (0: not known - then a listing made before `t`)
    double t = 0;       // when it was released
};
std::map<std::string, Block> g_blocked;
std::map<std::string, uint64_t> g_seen_gen;   // the generation of each id in the last listing
std::shared_ptr<std::atomic<bool>> g_search_cancel;   // the running search's flag (under g_map_mu)

// ---- the engine's state (g_mu) -------------------------------------------------

struct Dest {
    double lat = 0, lon = 0;
    std::string name;
    bool est = false;
    int vfo = -1;
    bool stale = false;
};

struct Active {
    std::shared_ptr<const Route> r;
    uint64_t id = 0;
    uint64_t gen = 0;          // the region file's generation
    std::string wire;          // the {"nav_route"} message
    double to_lat = 0, to_lon = 0;   // the destination it was made for
};

enum Kind { FIRST, OFF, EST, REGION };

struct Job {
    uint64_t id = 0, nav_gen = 0;
    Kind kind = FIRST;
    Endpoint from;
    double to_lat = 0, to_lon = 0;
    double t = 0;              // when it was asked (rule G10: the new route is taken up where the vehicle is by then)
};

struct Say {
    int64_t n = 0;
    int i = 0;
    std::string kind;
    double dist = 0;
};

std::mutex g_mu;
std::condition_variable g_cv;      // the worker's (a job) and the tick's (stop)
bool g_quit = false;
bool g_started = false;
std::thread g_tick, g_worker;

bool g_on = false;
uint64_t g_nav_gen = 0;
Dest g_dest;
Active g_act;                      // r == null: no route
std::atomic<uint64_t> g_route_seq{0};   // route ids (rule G6: they grow; one dropped leaves a gap)
std::string g_state = "routing", g_why;
int64_t g_seq = 0;
int64_t g_say_n = 0;
std::unique_ptr<Say> g_say;        // the last said (null: none yet)
// the job queue (one pending at most) and the running one
std::unique_ptr<Job> g_pending;
uint64_t g_job_seq = 0, g_latest_job = 0;
bool g_job_running = false;
// progress on the route in use
double g_s = 0, g_off_m = 0;
bool g_have_pos = false;
uint32_t g_seg = 0;
int g_off_ticks = 0;
int64_t g_off_fix_ms = 0;
int64_t g_fix_ms = 0;              // the last fix time seen, and when (steady clock) it was
double g_fix_seen = 0;          // the fix the off counter last counted
double g_last_fix_t = 0;           // when the last fresh position was taken
double g_no_pos_since = 0;
double g_last_reroute = -1e9, g_retry_after = 0, g_last_est_route = -1e9;
double g_arrived_at = 0;
bool g_start_due = false;          // the first route of this navigation: `start` not said yet
std::vector<uint8_t> g_said;       // per step: bit 0 far, 1 near, 2 now, 3 arrive
// the route in use, until the vehicle has been on it (rule G10)
bool g_placed = false;             // the station has been within NAV_OFF_M of the line
double g_route_t0 = 0;             // when its search was asked: the window ahead grows from there
bool g_away = false;               // it began more than NAV_OFF_M from where it was asked
double g_away_ref = 0;             // that distance
double g_reroute_wait = NAV_REROUTE_MIN_S;   // 5, 10, 20 .. NAV_REROUTE_MAX_S while new routes keep beginning away
bool g_fresh_due = false;          // a new route (not the first): its first step ahead not yet chosen (rule G14)
int g_fresh_i = -1;                // that step: no stretch rule for it
// rule G9: the last heading measured above 2 m/s
double g_hdg_kept = -1, g_hdg_kept_t = -1e9;
// rule G23
int g_back_ticks = 0;               // new fixes running that went the wrong way (rule G23)
bool g_back = false;
bool g_back_due = false;           // `back` began and is to be said (one say a tick: it may wait one)
double g_back_said = -1e9;         // across routes and navigations
double g_fail_lat = 0, g_fail_lon = 0;
std::string g_fail_regs;           // the regions (ids, generations) when the route failed
std::map<std::string, bool> g_released;   // ids released since the last tick

std::string num(double v, int prec) {
    if (!is_finite_value(v)) return "null";
    char b[48];
    std::snprintf(b, sizeof b, "%.*f", prec, v);
    return b;
}
std::string inum(double v) { return is_finite_value(v) ? std::to_string(std::llround(std::clamp(v, -1e15, 1e15))) : "0"; }

// ---- the wire ---------------------------------------------------------------------

std::string step_json(const Step& s, int i, double dist, bool with_at) {
    std::ostringstream o;
    o << "{";
    if (i >= 0) o << "\"i\":" << i << ",\"dist_m\":" << inum(dist) << ",";
    o << "\"type\":\"" << s.type << "\",\"mod\":\"" << s.mod << "\"";
    if (with_at) o << ",\"at\":" << s.at << ",\"dist_m\":" << inum(s.dist_m);
    o << ",\"name\":\"" << json_escape(s.name) << "\",\"ref\":\"" << json_escape(s.ref) << "\",\"dest\":\""
      << json_escape(s.dest) << "\",\"exit_ref\":\"" << json_escape(s.exit_ref) << "\",\"exit_n\":" << s.exit_n << "}";
    return o.str();
}

// Douglas-Peucker on the plane: the points to keep (tolerance tol_m; forced ones always,
// and every THIN_CHUNK-th: a split's cost is bounded - a zig-zag line makes plain
// Douglas-Peucker quadratic, seconds for 200 000 points)
constexpr size_t THIN_CHUNK = 256;
void thin(const Route& r, double tol_m, const std::vector<char>& force, std::vector<char>* keep) {
    const size_t n = r.lat.size();
    keep->assign(n, 0);
    if (n == 0) return;
    (*keep)[0] = (*keep)[n - 1] = 1;
    for (size_t i = 0; i < n; i++)
        if (force[i] || i % THIN_CHUNK == 0) (*keep)[i] = 1;
    // between forced points
    std::vector<std::pair<size_t, size_t>> st;
    size_t a = 0;
    for (size_t i = 1; i < n; i++)
        if ((*keep)[i]) st.push_back({a, i}), a = i;
    while (!st.empty()) {
        const size_t i0 = st.back().first, i1 = st.back().second;   // (no structured binding: Apple clang 14 can't capture one)
        st.pop_back();
        if (i1 <= i0 + 1) continue;
        // planar frame at i0
        const double c = std::cos(r.lat[i0] * 3.14159265358979 / 180);
        auto X = [&](size_t k) { return wrap180(r.lon[k] - r.lon[i0]) * c * 111319.5; };
        auto Y = [&](size_t k) { return (r.lat[k] - r.lat[i0]) * 111319.5; };
        const double bx = X(i1), by = Y(i1), l2 = bx * bx + by * by;
        double worst = -1;
        size_t wi = i0;
        for (size_t k = i0 + 1; k < i1; k++) {
            const double px = X(k), py = Y(k);
            double t = l2 > 0 ? (px * bx + py * by) / l2 : 0;
            t = std::clamp(t, 0.0, 1.0);
            const double dx = px - bx * t, dy = py - by * t, d = dx * dx + dy * dy;
            if (d > worst) worst = d, wi = k;
        }
        if (worst > tol_m * tol_m) {
            (*keep)[wi] = 1;
            st.push_back({i0, wi});
            st.push_back({wi, i1});
        }
    }
}

std::string route_wire(const Route& r, uint64_t id, const std::string& region) {
    std::vector<char> force(r.lat.size(), 0), keep;
    for (const Step& s : r.steps)
        if (s.at < force.size()) force[s.at] = 1;
    for (double tol = 2;; tol *= 2) {
        thin(r, tol, force, &keep);
        std::vector<uint32_t> idx(r.lat.size(), 0);
        std::ostringstream o;
        o << "{\"nav_route\":{\"route\":" << id << ",\"region\":\"" << json_escape(region) << "\",\"left\":"
          << (r.left ? "true" : "false") << ",\"dist_m\":" << inum(r.dist_m) << ",\"time_s\":" << inum(r.time_s)
          << ",\"end_gap_m\":" << inum(r.end_gap_m) << ",\"line\":[";
        uint32_t cnt = 0;
        int64_t pla = 0, plo = 0;
        bool first = true;
        for (size_t i = 0; i < r.lat.size(); i++) {
            if (!keep[i]) continue;
            idx[i] = cnt++;
            const int64_t la = std::llround(r.lat[i] * 1e6);
            int64_t lo = std::llround(r.lon[i] * 1e6);
            if (first) {
                o << la << "," << lo;
                first = false;
            } else {
                // the longitude kept continuous across 180 degrees
                const int64_t d0 = lo - plo;
                int64_t d = d0 % 360000000;
                if (d > 180000000) d -= 360000000;
                else if (d < -180000000) d += 360000000;
                lo += d - d0;
                o << "," << (la - pla) << "," << d;
            }
            pla = la;
            plo = lo;
        }
        o << "],\"steps\":[";
        for (size_t k = 0; k < r.steps.size(); k++) {
            Step s = r.steps[k];
            s.at = s.at < idx.size() ? idx[s.at] : 0;
            o << (k ? "," : "") << step_json(s, -1, 0, true);
        }
        o << "]}}";
        std::string m = o.str();
        if (m.size() <= WIRE_MAX || tol > 1e6) return m;
    }
}

// ---- the position on the route (rule G9) ---------------------------------------------

struct Proj {
    double s = 0, off = 1e300;
    uint32_t seg = 0;
};

// the nearest point of the line within [s0 - JITTER_M, s0 + ahead]; hdg < 0: none
Proj project(const Route& r, double s0, double ahead, double lat, double lon, double hdg) {
    Proj best;
    const size_t n = r.lat.size();
    if (n < 2) return best;
    const double lo = s0 - JITTER_M, hi = s0 + ahead;
    size_t i = static_cast<size_t>(std::upper_bound(r.cum_m.begin(), r.cum_m.end(), lo) - r.cum_m.begin());
    i = i > 0 ? i - 1 : 0;
    double bscore = 1e300;
    for (; i + 1 < n && r.cum_m[i] <= hi; i++) {
        const double c = std::cos(lat * 3.14159265358979 / 180);
        auto X = [&](double lo2) { return wrap180(lo2 - lon) * c * 111319.5; };
        const double ax = X(r.lon[i]), ay = (r.lat[i] - lat) * 111319.5;
        const double bx = X(r.lon[i + 1]), by = (r.lat[i + 1] - lat) * 111319.5;
        const double dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
        double t = l2 > 0 ? -(ax * dx + ay * dy) / l2 : 0;
        t = std::clamp(t, 0.0, 1.0);
        const double px = ax + dx * t, py = ay + dy * t, d = std::sqrt(px * px + py * py);
        double score = d;
        // a stretch driven the other way (a U-turn, the same road twice): 25 m worse
        if (hdg >= 0 && l2 > 1) {
            const double b = std::atan2(dx, dy) * 180 / 3.14159265358979;
            if (std::fabs(wrap180(b - hdg)) > 90) score += 25;
        }
        const double s = std::clamp(r.cum_m[i] + (r.cum_m[i + 1] - r.cum_m[i]) * t, lo, hi);
        if (score < bscore - 1e-9) {
            bscore = score;
            best.s = s;
            best.off = d;
            best.seg = static_cast<uint32_t>(i);
        }
    }
    return best;
}

double interp(const std::vector<double>& cum, const std::vector<double>& val, double s) {
    if (cum.empty()) return 0;
    size_t i = static_cast<size_t>(std::upper_bound(cum.begin(), cum.end(), s) - cum.begin());
    if (i == 0) return val.front();
    if (i >= cum.size()) return val.back();
    const double d = cum[i] - cum[i - 1], t = d > 0 ? (s - cum[i - 1]) / d : 0;
    return val[i - 1] + (val[i] - val[i - 1]) * t;
}

// the point of the line at s and the line's direction there
void line_at(const Route& r, double s, double* lat, double* lon, double* hdg) {
    const size_t n = r.lat.size();
    size_t i = static_cast<size_t>(std::upper_bound(r.cum_m.begin(), r.cum_m.end(), s) - r.cum_m.begin());
    i = i == 0 ? 0 : std::min(i - 1, n - 2);
    const double d = r.cum_m[i + 1] - r.cum_m[i], t = d > 0 ? std::clamp((s - r.cum_m[i]) / d, 0.0, 1.0) : 0;
    const double dl = wrap180(r.lon[i + 1] - r.lon[i]);
    *lat = r.lat[i] + (r.lat[i + 1] - r.lat[i]) * t;
    *lon = wrap180(r.lon[i] + dl * t);
    // the direction: the first stretch of the line from here that is longer than 1 m
    size_t j = i;
    while (j + 2 < n && r.cum_m[j + 1] - r.cum_m[j] < 1) j++;
    *hdg = bearing_deg(r.lat[j], r.lon[j], r.lat[j + 1], r.lon[j + 1]);
}

// the direction of segment seg (the station's, from project()): the segment itself, not
// the line after its end point - at a U-turn's node that is the way back (rule G23)
double seg_dir(const Route& r, uint32_t seg) {
    const size_t n = r.lat.size();
    size_t j = std::min<size_t>(seg, n - 2);
    while (j + 2 < n && r.cum_m[j + 1] - r.cum_m[j] < 1) j++;
    return bearing_deg(r.lat[j], r.lon[j], r.lat[j + 1], r.lon[j + 1]);
}

// ---- messages (g_mu held) --------------------------------------------------------

int next_step(const Route& r, double s) {
    for (size_t i = 0; i < r.steps.size(); i++)
        if (r.cum_m[r.steps[i].at] > s + 1e-6) return static_cast<int>(i);
    return r.steps.empty() ? -1 : static_cast<int>(r.steps.size() - 1);
}

std::string nav_message_locked(const char* ack_req, bool ack_ok, const std::string& ack_err, bool start_tick) {
    std::ostringstream o;
    o << "{\"nav\":{\"seq\":" << ++g_seq << ",\"on\":" << (g_on ? "true" : "false");
    if (g_on) {
        o << ",\"route\":" << (g_act.r ? g_act.id : 0) << ",\"state\":\"" << g_state << "\",\"why\":\"" << json_escape(g_why)
          << "\",\"to\":{\"lat\":" << num(g_dest.lat, 6) << ",\"lon\":" << num(g_dest.lon, 6) << ",\"name\":\""
          << json_escape(g_dest.name) << "\",\"est\":" << (g_dest.est ? "true" : "false") << ",\"vfo\":" << (g_dest.est ? g_dest.vfo : -1)
          << ",\"stale\":" << (g_dest.stale ? "true" : "false") << "}";
        const Route* r = g_act.r.get();
        const bool pos = r && g_have_pos && g_state != "no_position";
        if (pos) {
            double la, lo, hdg;
            line_at(*r, g_s, &la, &lo, &hdg);
            o << ",\"pos\":{\"lat\":" << num(la, 7) << ",\"lon\":" << num(lo, 7) << ",\"hdg\":" << inum(hdg) << ",\"off_m\":" << inum(g_off_m) << "}";
        } else {
            o << ",\"pos\":null";
        }
        if (r) {
            const double left_m = std::max(0.0, r->dist_m - g_s);
            const double left_s = std::max(0.0, r->time_s - interp(r->cum_m, r->cum_s, g_s));
            o << ",\"left_m\":" << inum(left_m) << ",\"left_s\":" << inum(left_s);
            // the `start` tick: next = the depart step itself, then = the first turn
            // within 400 m (the page says "Head east, then turn left")
            const int ni = start_tick ? 0 : next_step(*r, g_s);
            if (ni >= 0) {
                const Step& ns = r->steps[ni];
                const double nd = std::max(0.0, r->cum_m[ns.at] - g_s);
                o << ",\"next\":" << step_json(ns, ni, nd, false);
                const double lim = start_tick ? START_THEN_M : THEN_M;
                if (ni + 1 < static_cast<int>(r->steps.size()) && r->cum_m[r->steps[ni + 1].at] - r->cum_m[ns.at] <= lim)
                    o << ",\"then\":" << step_json(r->steps[ni + 1], ni + 1, std::max(0.0, r->cum_m[r->steps[ni + 1].at] - g_s), false);
                else
                    o << ",\"then\":null";
            } else {
                o << ",\"next\":null,\"then\":null";
            }
            const uint32_t seg = std::min<uint32_t>(g_seg, r->seg_road.empty() ? 0 : static_cast<uint32_t>(r->seg_road.size() - 1));
            if (!r->seg_road.empty()) {
                const RoadAt& ra = r->roads[r->seg_road[seg]];
                o << ",\"road\":{\"name\":\"" << json_escape(ra.name) << "\",\"ref\":\"" << json_escape(ra.ref) << "\",\"limit\":" << ra.limit << "}";
            } else {
                o << ",\"road\":{\"name\":\"\",\"ref\":\"\",\"limit\":0}";
            }
        } else {
            o << ",\"left_m\":0,\"left_s\":0,\"next\":null,\"then\":null,\"road\":{\"name\":\"\",\"ref\":\"\",\"limit\":0}";
        }
        if (g_say)
            o << ",\"say\":{\"n\":" << g_say->n << ",\"i\":" << g_say->i << ",\"kind\":\"" << g_say->kind << "\",\"dist_m\":" << inum(g_say->dist) << "}";
        else
            o << ",\"say\":null";
        if (g_back && r && g_state == "guiding") o << ",\"back\":true";   // rule G23: absent otherwise
    }
    if (ack_req) o << ",\"ack\":{\"req\":\"" << json_escape(ack_req) << "\",\"ok\":" << (ack_ok ? "true" : "false") << ",\"error\":\"" << json_escape(ack_err) << "\"}";
    o << "}}";
    return o.str();
}

void send(const std::string& m) {
    if (!m.empty()) WebSocketServer::broadcast_json_message(m);
}

// a job for the worker (g_mu held): the running search is cancelled
void request_locked(Kind k, const Endpoint& from) {
    auto j = std::make_unique<Job>();
    j->id = ++g_job_seq;
    j->nav_gen = g_nav_gen;
    j->kind = k;
    j->from = from;
    j->to_lat = g_dest.lat;
    j->to_lon = g_dest.lon;
    j->t = now_s();
    g_latest_job = j->id;
    g_pending = std::move(j);
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        if (g_search_cancel) g_search_cancel->store(true);
    }
    if (k == OFF || k == REGION) g_last_reroute = now_s();
    if (k == EST) g_last_est_route = now_s();
    g_cv.notify_all();
}

void drop_route_locked() {
    g_act = Active{};
    g_s = 0;
    g_off_m = 0;
    g_seg = 0;
    g_off_ticks = 0;
    g_said.clear();
    g_placed = false;
    g_away = false;
    g_away_ref = 0;
    g_fresh_due = false;
    g_fresh_i = -1;
    g_back_ticks = 0;
    g_back = false;
    g_back_due = false;
}

void end_locked() {
    g_on = false;
    g_nav_gen++;
    g_pending.reset();
    g_latest_job = ++g_job_seq;   // a running search's result is dropped
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        if (g_search_cancel) g_search_cancel->store(true);
    }
    drop_route_locked();
    g_say.reset();   // null until this navigation's first (n keeps growing: a page's mark stays right)
    g_dest = Dest{};
    g_state = "routing";
    g_why.clear();
    g_released.clear();
    g_reroute_wait = NAV_REROUTE_MIN_S;
}

// the router's start: the bounded values only (rule G2)
Endpoint endpoint_of(const Fix& f) {
    Endpoint e;
    e.lat = f.lat;
    e.lon = f.lon;
    e.heading_valid = f.hdg_ok;
    e.heading_deg = f.hdg;
    e.speed_mps = f.speed;
    return e;
}

// rule G9: the heading the position on the route is looked for with - the measured one
// above 2 m/s, else the last measured for NAV_HDG_KEEP_S; -1 none. *measured: this fix's own.
double heading_locked(const Fix& f, double t, bool keep, double* measured) {
    const double m = f.hdg_ok && f.speed > SLOW_MPS ? f.hdg : -1;
    if (measured) *measured = m;
    if (m >= 0) {
        if (keep) g_hdg_kept = m, g_hdg_kept_t = t;
        return m;
    }
    return g_hdg_kept >= 0 && t - g_hdg_kept_t <= NAV_HDG_KEEP_S ? g_hdg_kept : -1;
}

// the nearest point of the route in use (g_mu held, a route there): once the station has
// been on it, from the last position forward by what can have been driven since the last
// fix (gap); before, from the route's start forward by what can have been driven since its
// search was asked (rule G10: a long search, a route that begins away)
Proj locate_locked(const Route& r, const Fix& f, double hdg, double t, double gap) {
    if (!g_placed) {
        const double ahead = 100 + std::max(f.speed, 15.0) * std::max(t - g_route_t0, 1.0) * 1.5;
        return project(r, 0, ahead, f.lat, f.lon, hdg);
    }
    const double ahead = 100 + std::max(f.speed, 15.0) * std::max(gap, 1.0) * 1.5;
    return project(r, g_s, ahead, f.lat, f.lon, hdg);
}

// the position moves to p when it is on the line (forward only once placed)
void advance_locked(const Proj& p) {
    g_off_m = p.off;
    if (p.off > NAV_OFF_M) return;
    if (!g_placed) {
        g_placed = true;
        g_s = std::max(0.0, p.s);
        g_seg = p.seg;
        g_reroute_wait = NAV_REROUTE_MIN_S;   // on a route: 5 s again (rule G10)
        return;
    }
    if (p.s > g_s) g_s = p.s, g_seg = p.seg;   // forward only (behind within 30 m: jitter)
    else if (p.s >= g_s - 1e-9) g_seg = p.seg;
}

// ---- the route worker -----------------------------------------------------------

void worker() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_quit || g_pending; });
            if (g_quit) return;
            job = *g_pending;
            g_pending.reset();
            g_job_running = true;
        }
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        const double t_list = now_s();
        const std::vector<Region> regs = list_regions();
        // the files: opened (or kept open), counted as in use and held (rule G18)
        std::vector<std::pair<Region, std::shared_ptr<roads::RoadFile>>> files;
        {
            std::lock_guard<std::mutex> lk(g_map_mu);
            g_search_cancel = cancel;
            // a released id the listing no longer has: gone, no longer blocked
            for (auto b = g_blocked.begin(); b != g_blocked.end();) {
                const bool listed = std::any_of(regs.begin(), regs.end(), [&](const Region& r) { return r.id == b->first; });
                b = !listed && t_list > b->second.t ? g_blocked.erase(b) : std::next(b);
            }
            for (const Region& rg : regs) {
                g_seen_gen[rg.id] = rg.generation;
                auto b = g_blocked.find(rg.id);
                if (b != g_blocked.end()) {
                    if (b->second.gen ? rg.generation == b->second.gen : t_list <= b->second.t) continue;
                    g_blocked.erase(b);   // a new file under the id
                }
                OpenFile& of = g_files[rg.id];
                if (!of.f || of.gen != rg.generation) {
                    if (of.in_use > 0) continue;
                    auto f = std::make_shared<roads::RoadFile>();
                    std::string why;
                    if (!f->open(rg.path, &why)) {
                        std::cerr << "navigation: road data " << rg.id << " can't be read: " << why << std::endl;
                        g_files.erase(rg.id);
                        continue;
                    }
                    of.f = std::move(f);
                    of.gen = rg.generation;
                }
                of.in_use++;
                files.push_back({rg, of.f});
            }
        }
        const auto t0 = Clock::now();
        Result res = Result::NO_START;
        Route route;
        int chosen = -1;
        if (!files.empty()) {
            std::vector<const roads::RoadFile*> fs;
            for (auto& p : files) fs.push_back(p.second.get());
            Limits lim = default_limits();
            roads::Snap s0, s1;
            chosen = choose_region(fs, job.from, job.to_lat, job.to_lon, lim, &s0, &s1, &res);
            if (chosen >= 0) {
                if (cancel->load()) res = Result::CANCELLED;
                else res = route_snapped(*fs[chosen], job.from, s0, s1, job.to_lat, job.to_lon, lim, cancel.get(), &route);
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        Region used;
        if (chosen >= 0) used = files[chosen].first;
        {
            std::lock_guard<std::mutex> lk(g_map_mu);
            for (auto& p : files) {
                auto it = g_files.find(p.first.id);
                const bool same = it != g_files.end() && it->second.f == p.second;
                // the search's hold goes first: a release woken by the count closes the mapping
                // itself before it returns; a release that gave up waiting is closed here
                p.second.reset();
                if (same && it->second.in_use > 0) it->second.in_use--;
            }
            files.clear();
            g_search_cancel.reset();
        }
        g_map_cv.notify_all();
        // the position the new route is taken up at (read with no lock of nav held)
        const Fix fix_now = res == Result::OK ? fix_of(station_info.resolve()) : Fix{};
        // the message is made here, with no lock held (a long route's thinning takes a while)
        uint64_t rid = 0;
        std::string wire;
        if (res == Result::OK) {
            route.region = used.id;
            rid = ++g_route_seq;
            wire = route_wire(route, rid, used.id);
        }
        std::string m_route, m_nav;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_job_running = false;
            if (g_quit) return;
            const bool current = g_on && job.id == g_latest_job && job.nav_gen == g_nav_gen;
            if (!current) continue;
            if (res == Result::CANCELLED) {
                // cancelled but not replaced (a region released under it): again
                if (!g_pending) {
                    g_pending = std::make_unique<Job>(job);
                    g_cv.notify_all();
                }
                continue;
            }
            if (res == Result::OK) {
                const bool first = job.kind == FIRST || !g_act.r;
                // rule G10: while each new route again begins away, the next search waits
                // twice as long as the last; 5 s once the vehicle is on a route
                const bool away = route.start_gap_m > NAV_OFF_M;
                const bool again_away = away && g_act.r && g_away && !g_placed;
                g_reroute_wait = again_away ? std::min(g_reroute_wait * 2, NAV_REROUTE_MAX_S) : NAV_REROUTE_MIN_S;
                drop_route_locked();
                g_act.id = rid;
                g_act.gen = used.generation;
                g_act.to_lat = job.to_lat;
                g_act.to_lon = job.to_lon;
                g_act.wire = std::move(wire);
                g_said.assign(route.steps.size(), 0);
                g_act.r = std::make_shared<const Route>(std::move(route));
                const Route& r = *g_act.r;
                g_away = away;
                g_away_ref = r.start_gap_m;
                g_route_t0 = job.t;
                g_fresh_due = !first;
                // taken up where the vehicle is on it by now, however long the search took
                if (fix_now.have) {
                    const double t = now_s();
                    advance_locked(locate_locked(r, fix_now, heading_locked(fix_now, t, false, nullptr), t, 1));
                }
                g_state = "guiding";
                g_why.clear();
                g_retry_after = 0;
                char line[160];
                std::snprintf(line, sizeof line, "navigation: %s %.1f km, %zu steps, %.0f ms%s",
                              first ? "route" : "new route", r.dist_m / 1000.0, r.steps.size(), ms,
                              job.kind == OFF ? " (off the route)" : job.kind == EST ? " (the estimate moved)" :
                              job.kind == REGION ? " (road data replaced)" : "");
                std::cout << line << std::endl;
                m_route = g_act.wire;
                m_nav = nav_message_locked(nullptr, false, "", false);
            } else {
                const char* why = result_sentence(res);
                std::cout << "navigation: no route (" << why << ")" << std::endl;
                g_retry_after = now_s() + RETRY_S;
                g_fail_lat = job.from.lat;
                g_fail_lon = job.from.lon;
                g_fail_regs = regions_sig(regs);
                if (!g_act.r) {
                    g_state = "failed";
                    g_why = why;
                    m_nav = nav_message_locked(nullptr, false, "", false);
                }
                // with a route in use (off the route, a moved estimate): it stays
            }
        }
        send(m_route);
        send(m_nav);
    }
}

// ---- the tick ---------------------------------------------------------------------

double clampd(double v, double lo, double hi) { return std::max(lo, std::min(hi, v)); }

// rule G14: what is said this tick (g_mu held); speed m/s. quiet: the station moves the
// wrong way (rule G23: nothing ahead is said)
void decide_say(double speed, bool* start_tick, bool quiet) {
    const Route* r = g_act.r.get();
    if (!r || r->steps.empty()) return;
    auto say = [&](int i, const char* kind, double d) {
        g_say = std::make_unique<Say>();
        g_say->n = ++g_say_n;
        g_say->i = i;
        g_say->kind = kind;
        g_say->dist = d;
    };
    const int last = static_cast<int>(r->steps.size()) - 1;
    if (g_state == "arrived") {
        if (!(g_said[last] & 8)) {
            g_said[last] |= 8 | 7;
            say(last, "arrive", std::max(0.0, r->dist_m - g_s));
        }
        return;
    }
    if (g_state != "guiding") return;
    if (g_start_due) {
        g_start_due = false;
        g_said[0] |= 7;
        say(0, "start", 0);
        *start_tick = true;
        return;
    }
    // rule G23 (before every other kind; G15)
    if (g_back_due) {
        g_back_due = false;
        g_back_said = now_s();
        say(std::max(0, next_step(*r, g_s)), "back", 0);
        return;
    }
    // nothing ahead is said before the vehicle is on the route, or while it moves away
    if (!g_placed || quiet) return;
    const int i = next_step(*r, g_s);
    if (i <= 0) return;
    // a new route: its first step ahead gets the kind its distance calls for, whatever
    // the stretch behind it (rule G14)
    if (g_fresh_due) {
        g_fresh_due = false;
        g_fresh_i = i;
    }
    const Step& st = r->steps[i];
    const double d = std::max(0.0, r->cum_m[st.at] - g_s);
    const double stretch = i == g_fresh_i ? 1e300 : r->cum_m[st.at] - r->cum_m[r->steps[i - 1].at];
    const double far_m = clampd(speed * 35, 300, 2000), near_m = clampd(speed * 12, 80, 400), now_m = clampd(speed * 4, 15, 80);
    uint8_t& m = g_said[i];
    const bool arrive = i == last;
    if (!arrive && !(m & 4) && d <= now_m && stretch >= now_m) {
        m |= 7;
        say(i, "now", d);
    } else if (!(m & 2) && !(m & 4) && d <= near_m && stretch >= near_m) {
        m |= 3;
        say(i, "near", d);
    } else if (!(m & 1) && !(m & 6) && d <= far_m && stretch >= far_m) {
        m |= 1;
        say(i, "far", d);
    }
}

void tick_once() {
    // what nav reads from elsewhere, read with no lock of nav held
    const StationLocation loc = station_info.resolve();
    Dest want;
    bool est_ok = false;
    double est_lat = 0, est_lon = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_on) return;
        want = g_dest;
    }
    if (want.est) est_ok = rdfmap::estimate(want.vfo, &est_lat, &est_lon) && valid_pos(est_lat, est_lon);
    std::map<std::string, bool> released;
    std::vector<Region> regs;
    bool look = false;   // failed with no route: is there other road data now (every 15 s)?
    {
        std::lock_guard<std::mutex> lk(g_mu);
        released.swap(g_released);
        look = g_state == "failed" && !g_act.r && now_s() >= g_retry_after;
    }
    if (!released.empty() || look) regs = list_regions();

    std::string msg;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_on) return;
        const double t = now_s();
        // the destination: a followed estimate (rule G12)
        if (g_dest.est) {
            if (est_ok) {
                g_dest.stale = false;
                g_dest.lat = est_lat;
                g_dest.lon = est_lon;
            } else {
                g_dest.stale = true;
            }
        }
        // the position (rule G2), bounded
        const Fix f = fix_of(loc);
        const bool have = f.have;
        const bool moves = f.moves;
        // a fix's age: since its time last changed here (not against the clock: a Pi
        // without network time can be hours off the GPS time)
        if (f.ts != g_fix_ms) g_fix_ms = f.ts, g_fix_seen = t;
        const double age = f.ts > 0 ? t - g_fix_seen : 0;
        const bool fresh = have && (!moves || f.ts == 0 || age < FRESH_S);
        const bool usable = have && (!moves || f.ts == 0 || age < NO_POS_S);
        const double speed = f.speed;
        double hdg_meas = -1;   // this fix's own heading (rule G23 needs a measured one)
        const double hdg = fresh ? heading_locked(f, t, true, &hdg_meas) : -1;
        const Endpoint from = endpoint_of(f);
        if (usable) {
            g_no_pos_since = 0;
            if (g_state == "no_position") g_state = g_act.r ? "guiding" : "routing";
        } else {
            // since the last fix (a fix too old: its time), else since the position went
            if (g_no_pos_since == 0) g_no_pos_since = have && f.ts > 0 ? t - age : t;
            if (t - g_no_pos_since >= NO_POS_S && g_state != "failed" && g_state != "arrived") g_state = "no_position";
        }
        g_have_pos = usable;
        // the region of the route released (rule G18): gone, or replaced
        if (g_act.r && released.count(g_act.r->region)) {
            const Region* now_r = nullptr;
            for (const Region& rg : regs)
                if (rg.id == g_act.r->region) now_r = &rg;
            if (!now_r) {
                drop_route_locked();
                g_state = "failed";
                g_why = "The road data was removed";
                g_fail_regs = regions_sig(regs);
                g_retry_after = t + RETRY_S;
                std::cout << "navigation: no route (the road data was removed)" << std::endl;
            } else if (now_r->generation != g_act.gen) {
                if (usable) request_locked(REGION, from);
            } else {
                // not replaced yet: look again next tick - unless the store's replace failed
                // (restore_region: no longer blocked, the old file stays in use)
                bool blocked;
                {
                    std::lock_guard<std::mutex> lk2(g_map_mu);
                    blocked = g_blocked.count(g_act.r->region) > 0;
                }
                if (blocked) g_released[g_act.r->region] = true;
            }
        }
        const bool searching = g_job_running || g_pending;
        // no route yet: one is worked out when a position comes
        if (!g_act.r && usable && !searching && g_state != "failed") request_locked(FIRST, from);
        // failed: tried again after 15 s once the station has moved 100 m, for a followed
        // estimate, or when the road data changed (a region added, replaced, back)
        if (!g_act.r && usable && !searching && g_state == "failed" && t >= g_retry_after) {
            const bool other_data = look && regions_sig(regs) != g_fail_regs;
            if (other_data || (g_why != "The road data was removed" && (flat_m(g_fail_lat, g_fail_lon, f.lat, f.lon) > 100 || g_dest.est)))
                request_locked(FIRST, from);
            g_retry_after = t + RETRY_S;
        }
        bool start_tick = false, back_cond = false, back_new = false;
        if (g_act.r && usable) {
            const Route& r = *g_act.r;
            // how far ahead a fix may land: the speed over the time since the last one
            const double gap = g_last_fix_t > 0 ? t - g_last_fix_t : 1;
            const Proj p = locate_locked(r, f, hdg, t, gap);
            advance_locked(p);
            if (fresh) g_last_fix_t = t;
            // off the route (rule G10): ticks that each bring a new fix (a 1 Hz
            // receiver gives two ticks one fix: one noisy fix is not two). A route that
            // began away: until the vehicle has been on it, off only NAV_APPROACH_M further
            // from the line than at its start.
            const double off_lim = g_away && !g_placed ? g_away_ref + NAV_APPROACH_M : NAV_OFF_M;
            const bool new_fix = fresh && (f.ts == 0 || f.ts != g_off_fix_ms);
            back_new = new_fix;
            if (new_fix) {
                g_off_fix_ms = f.ts;
                if (p.off > off_lim && speed > 1) g_off_ticks++;
                else g_off_ticks = 0;
            }
            const bool job = g_job_running || g_pending;
            if (g_state == "guiding" && g_off_ticks >= OFF_TICKS) g_state = "off_route";
            if (g_state == "off_route") {
                if (!job && t - g_last_reroute >= g_reroute_wait && t >= g_retry_after && g_off_ticks >= OFF_TICKS)
                    request_locked(OFF, from);
                else if (!job && g_off_ticks == 0)
                    g_state = "guiding";   // back on the line before a new route was needed
            }
            // arrived (rule G11)
            const double left = r.dist_m - g_s;
            if (g_placed && (g_state == "guiding" || g_state == "arrived") && left <= ARRIVE_M) {
                if (g_state != "arrived") g_arrived_at = t;
                g_state = "arrived";
            } else if (g_state == "arrived" && left > ARRIVE_M) {
                g_state = "guiding";
            }
            // going the wrong way (rule G23): a measured heading over 2 m/s, on the line,
            // more than NAV_BACK_DEG from the direction of the stretch the station is on
            back_cond = g_state == "guiding" && g_placed && fresh && hdg_meas >= 0 && p.off <= NAV_OFF_M &&
                        std::fabs(wrap180(hdg_meas - seg_dir(r, p.seg))) > NAV_BACK_DEG;
            // a followed estimate that moved (rule G12)
            if (g_dest.est && !g_dest.stale && !job && g_state != "off_route") {
                const double moved = flat_m(g_act.to_lat, g_act.to_lon, g_dest.lat, g_dest.lon);
                const double dest_m = flat_m(f.lat, f.lon, g_dest.lat, g_dest.lon);
                if (moved > std::max(100.0, dest_m / 10) && t - g_last_est_route >= NAV_EST_MIN_S) request_locked(EST, from);
            }
        }
        // rule G23: at 2 new fixes running (a 1 Hz receiver gives two ticks one fix: one
        // bad course reading is not two); ends at the first new fix without it, or at
        // once out of `guiding`. `back` said when it begins, at most every NAV_BACK_MIN_S
        if (!g_act.r || g_state != "guiding" || !g_placed) g_back_ticks = 0;
        else if (back_new) g_back_ticks = back_cond ? g_back_ticks + 1 : 0;
        const bool was_back = g_back;
        g_back = g_back_ticks >= BACK_FIXES;
        if (g_back && !was_back && t - g_back_said >= NAV_BACK_MIN_S) g_back_due = true;
        if (!g_back) g_back_due = false;
        if (g_state != "off_route" && g_state != "no_position" && g_state != "failed")
            decide_say(speed, &start_tick, g_back_ticks > 0 || back_cond);   // quiet while the fix goes the wrong way
        // a point destination: arrived for 20 s, then the end
        if (g_state == "arrived" && !g_dest.est && t - g_arrived_at >= ARRIVED_END_S) {
            end_locked();
            std::cout << "navigation: ended (arrived)" << std::endl;
        }
        msg = nav_message_locked(nullptr, false, "", start_tick);
    }
    send(msg);
}

void tick_loop() {
    std::unique_lock<std::mutex> lk(g_mu);
    while (!g_quit) {
        g_cv.wait_for(lk, std::chrono::milliseconds(NAV_TICK_MS));
        if (g_quit) break;
        lk.unlock();
        tick_once();
        lk.lock();
    }
}

bool valid_req(const std::string& s) {
    if (s.empty() || s.size() > 32) return false;
    for (char c : s)
        if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    return true;
}

// trimmed, control characters out, at most 60 characters (UTF-8)
std::string clean_name(const std::string& in) {
    std::string s;
    for (unsigned char c : in)
        if (c >= 0x20 && c != 0x7f) s.push_back(static_cast<char>(c));
    size_t a = 0, b = s.size();
    while (a < b && s[a] == ' ') a++;
    while (b > a && s[b - 1] == ' ') b--;
    s = s.substr(a, b - a);
    size_t chars = 0, i = 0;
    for (; i < s.size(); i++) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
            if (chars == 60) break;
            chars++;
        }
    }
    s.resize(i);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

}  // namespace

// ---- the API ----------------------------------------------------------------------

void set_region_source(std::function<std::vector<Region>()> f) {
    std::lock_guard<std::mutex> lk(g_src_mu);
    g_source = std::move(f);
}

void release_region(const std::string& id) {
    std::shared_ptr<roads::RoadFile> mine;   // nav's own hold, dropped here with no lock held
    {
        std::unique_lock<std::mutex> lk(g_map_mu);
        Block bl;
        bl.t = now_s();
        auto f = g_files.find(id);
        if (f != g_files.end() && f->second.f) bl.gen = f->second.gen;
        else if (auto sg = g_seen_gen.find(id); sg != g_seen_gen.end()) bl.gen = sg->second;
        g_blocked[id] = bl;
        auto it = g_files.find(id);
        if (it != g_files.end()) {
            if (it->second.in_use > 0 && g_search_cancel) g_search_cancel->store(true);
            // a cancelled search lets go within ~50 ms; never wait for ever (the store waits for us).
            // A search that has not let go by then keeps its own hold: the mapping closes when it ends.
            if (!g_map_cv.wait_for(lk, std::chrono::seconds(3), [&] {
                    auto j = g_files.find(id);
                    return j == g_files.end() || j->second.in_use == 0;
                }))
                std::cerr << "navigation: road data " << id << " still in use after 3 s" << std::endl;
            auto j = g_files.find(id);
            if (j != g_files.end()) {
                mine = std::move(j->second.f);
                g_files.erase(j);
            }
        }
    }
    mine.reset();   // the mapping closed (unless a search still holds it)
    std::lock_guard<std::mutex> lk(g_mu);
    g_released[id] = true;
}

void restore_region(const std::string& id) {
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        g_blocked.erase(id);
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_released[id] = true;   // the tick looks once more: the same file - the route in use stays
    g_fail_regs.clear();     // a navigation that failed meanwhile looks again at its next 15 s
}

void start() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_started) return;
    g_started = true;
    g_quit = false;
    g_worker = std::thread(worker);
    g_tick = std::thread(tick_loop);
}

void stop() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_started) return;
        g_quit = true;
        {
            std::lock_guard<std::mutex> lk2(g_map_mu);
            if (g_search_cancel) g_search_cancel->store(true);
        }
        g_cv.notify_all();
    }
    if (g_tick.joinable()) g_tick.join();
    if (g_worker.joinable()) g_worker.join();
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        g_files.clear();
    }
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_on) std::cout << "navigation: ended (the receiver stops)" << std::endl;
    end_locked();
    g_started = false;
}

bool is_command(std::string_view m) { return m.starts_with("NAV_GO:") || m.starts_with("NAV_STOP:") || m == "GET_NAV"; }

std::string handle_command(std::string_view m, bool from_page) {
    if (m == "GET_NAV") {
        std::string a, b;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            a = nav_message_locked(nullptr, false, "", false);
            if (g_on && g_act.r) b = g_act.wire;
        }
        send(a);
        send(b);
        return "";
    }
    const size_t colon = m.find(':');
    const std::string verb(m.substr(0, colon));
    geo::Json j;
    const bool parsed = geo::json_parse(std::string(m.substr(colon + 1)), &j) && j.type == geo::Json::OBJ;
    std::string req;
    if (parsed && valid_req(j.str("req"))) req = j.str("req");
    auto answer = [&](bool ok, const std::string& err) {
        std::string msg;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            msg = nav_message_locked(req.empty() ? nullptr : req.c_str(), ok, err, false);
        }
        send(msg);
        return ok ? std::string() : err;
    };
    auto refuse = [&](const std::string& why) {
        std::cout << "navigation: refused " << verb << " - " << why << std::endl;
        return answer(false, why);
    };
    if (!from_page) return refuse("only a page can start or stop directions");
    if (!parsed || req.empty()) return refuse("bad request");
    if (verb == "NAV_STOP") {
        bool was;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            was = g_on;
            end_locked();
        }
        if (was) std::cout << "navigation: ended" << std::endl;
        return answer(true, "");
    }
    // NAV_GO
    const geo::Json* to = j.get("to");
    if (!to || to->type != geo::Json::OBJ) return refuse("bad request");
    Dest d;
    if (const geo::Json* e = to->get("est")) {
        if (e->type != geo::Json::NUM || !is_finite_value(e->n) || e->n < 0 || e->n > 1e6 || e->n != std::floor(e->n))
            return refuse("bad VFO");
        d.est = true;
        d.vfo = static_cast<int>(e->n);
        if (!rdfmap::estimate(d.vfo, &d.lat, &d.lon) || !valid_pos(d.lat, d.lon)) return refuse("No transmitter estimate yet");
    } else {
        const geo::Json* la = to->get("lat");
        const geo::Json* lo = to->get("lon");
        if (!la || !lo || la->type != geo::Json::NUM || lo->type != geo::Json::NUM || !is_finite_value(la->n) ||
            !is_finite_value(lo->n) || std::fabs(la->n) > 90 || std::fabs(lo->n) > 180)
            return refuse("bad position");
        d.lat = la->n;
        d.lon = lo->n;
        if (const geo::Json* nm = to->get("name")) {
            if (nm->type != geo::Json::STR) return refuse("bad name");
            d.name = clean_name(nm->s);
        }
    }
    const Fix f = fix_of(station_info.resolve());
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const bool was = g_on;
        end_locked();
        g_on = true;
        g_dest = d;
        g_state = "routing";
        g_start_due = true;
        g_retry_after = 0;
        g_last_est_route = now_s();
        g_last_fix_t = 0;
        g_no_pos_since = 0;
        if (f.have) request_locked(FIRST, endpoint_of(f));
        std::cout << (was ? "navigation: new destination" : "navigation: started") << (d.est ? " (a transmitter estimate)" : "") << std::endl;
    }
    return answer(true, "");
}

std::vector<std::string> sync_messages() {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lk(g_mu);
    out.push_back(nav_message_locked(nullptr, false, "", false));
    if (g_on && g_act.r) out.push_back(g_act.wire);
    return out;
}

}  // namespace nav
