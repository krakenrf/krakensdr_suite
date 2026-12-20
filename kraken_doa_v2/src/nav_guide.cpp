// Guidance: docs/dev/navigation.md section 9 (rules G1 - G22); the design as
// built, its states and timers: docs/dev/nav-router.md section 4.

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

struct OpenFile {
    std::unique_ptr<roads::RoadFile> f;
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
double g_fail_lat = 0, g_fail_lon = 0;
std::string g_fail_regs;           // the regions (ids, generations) when the route failed
std::map<std::string, bool> g_released;   // ids released since the last tick

std::string num(double v, int prec) {
    if (!is_finite_value(v)) return "null";
    char b[48];
    std::snprintf(b, sizeof b, "%.*f", prec, v);
    return b;
}
std::string inum(double v) { return is_finite_value(v) ? std::to_string(std::llround(v)) : "0"; }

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
        auto X = [&](size_t k) { double d = r.lon[k] - r.lon[i0]; while (d > 180) d -= 360; while (d < -180) d += 360; return d * c * 111319.5; };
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
                int64_t d = lo - plo;
                while (d > 180000000) d -= 360000000, lo -= 360000000;
                while (d < -180000000) d += 360000000, lo += 360000000;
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
        auto X = [&](double lo2) { double d = lo2 - lon; while (d > 180) d -= 360; while (d < -180) d += 360; return d * c * 111319.5; };
        const double ax = X(r.lon[i]), ay = (r.lat[i] - lat) * 111319.5;
        const double bx = X(r.lon[i + 1]), by = (r.lat[i + 1] - lat) * 111319.5;
        const double dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
        double t = l2 > 0 ? -(ax * dx + ay * dy) / l2 : 0;
        t = std::clamp(t, 0.0, 1.0);
        const double px = ax + dx * t, py = ay + dy * t, d = std::sqrt(px * px + py * py);
        double score = d;
        // a stretch driven the other way (a U-turn, the same road twice): 25 m worse
        if (hdg >= 0 && l2 > 1) {
            double b = std::atan2(dx, dy) * 180 / 3.14159265358979;
            double diff = std::fabs(std::fmod(b - hdg + 540.0, 360.0) - 180.0);
            if (diff > 90) score += 25;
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
    double dl = r.lon[i + 1] - r.lon[i];
    while (dl > 180) dl -= 360;
    while (dl < -180) dl += 360;
    *lat = r.lat[i] + (r.lat[i + 1] - r.lat[i]) * t;
    *lon = r.lon[i] + dl * t;
    if (*lon > 180) *lon -= 360;
    if (*lon < -180) *lon += 360;
    // the direction: the first stretch of the line from here that is longer than 1 m
    size_t j = i;
    while (j + 2 < n && r.cum_m[j + 1] - r.cum_m[j] < 1) j++;
    *hdg = bearing_deg(r.lat[j], r.lon[j], r.lat[j + 1], r.lon[j + 1]);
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
}

Endpoint endpoint_of(const StationLocation& loc) {
    Endpoint e;
    e.lat = loc.lat;
    e.lon = loc.lon;
    e.heading_valid = loc.heading_valid && source_moves(loc.source);
    e.heading_deg = loc.heading;
    e.speed_mps = loc.speed;
    return e;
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
        // the files: opened (or kept open), counted as in use
        std::vector<std::pair<Region, roads::RoadFile*>> files;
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
                    auto f = std::make_unique<roads::RoadFile>();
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
                files.push_back({rg, of.f.get()});
            }
        }
        const auto t0 = Clock::now();
        Result res = Result::NO_START;
        Route route;
        int chosen = -1;
        if (!files.empty()) {
            std::vector<const roads::RoadFile*> fs;
            for (auto& p : files) fs.push_back(p.second);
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
                if (it != g_files.end() && it->second.in_use > 0) it->second.in_use--;
            }
            g_search_cancel.reset();
        }
        g_map_cv.notify_all();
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
                drop_route_locked();
                g_act.id = rid;
                g_act.gen = used.generation;
                g_act.to_lat = job.to_lat;
                g_act.to_lon = job.to_lon;
                g_act.wire = std::move(wire);
                g_said.assign(route.steps.size(), 0);
                g_act.r = std::make_shared<const Route>(std::move(route));
                const Route& r = *g_act.r;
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

// rule G14: what is said this tick (g_mu held); speed m/s
void decide_say(double speed, bool* start_tick) {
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
    const int i = next_step(*r, g_s);
    if (i <= 0) return;
    const Step& st = r->steps[i];
    const double d = std::max(0.0, r->cum_m[st.at] - g_s);
    const double stretch = r->cum_m[st.at] - r->cum_m[r->steps[i - 1].at];
    const double far = clampd(speed * 35, 300, 2000), near = clampd(speed * 12, 80, 400), now = clampd(speed * 4, 15, 80);
    uint8_t& m = g_said[i];
    const bool arrive = i == last;
    if (!arrive && !(m & 4) && d <= now && stretch >= now) {
        m |= 7;
        say(i, "now", d);
    } else if (!(m & 2) && !(m & 4) && d <= near && stretch >= near) {
        m |= 3;
        say(i, "near", d);
    } else if (!(m & 1) && !(m & 6) && d <= far && stretch >= far) {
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
    if (want.est) est_ok = rdfmap::estimate(want.vfo, &est_lat, &est_lon);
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
        // the position (rule G2)
        const bool have = !(loc.lat == 0 && loc.lon == 0) && is_finite_value(loc.lat) && is_finite_value(loc.lon);
        const bool moves = source_moves(loc.source);
        // a fix's age: since its time last changed here (not against the clock: a Pi
        // without network time can be hours off the GPS time)
        if (loc.timestamp_ms != g_fix_ms) g_fix_ms = loc.timestamp_ms, g_fix_seen = t;
        const double age = loc.timestamp_ms > 0 ? t - g_fix_seen : 0;
        const bool fresh = have && (!moves || loc.timestamp_ms == 0 || age < FRESH_S);
        const bool usable = have && (!moves || loc.timestamp_ms == 0 || age < NO_POS_S);
        const double speed = moves && is_finite_value(loc.speed) ? std::max(0.0, loc.speed) : 0;
        const double hdg = moves && loc.heading_valid && speed > 2 ? loc.heading : -1;
        Endpoint from = endpoint_of(loc);
        if (usable) {
            g_no_pos_since = 0;
            if (g_state == "no_position") g_state = g_act.r ? "guiding" : "routing";
        } else {
            // since the last fix (a fix too old: its time), else since the position went
            if (g_no_pos_since == 0) g_no_pos_since = have && loc.timestamp_ms > 0 ? t - age : t;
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
                g_released[g_act.r->region] = true;   // not replaced yet: look again next tick
            }
        }
        const bool searching = g_job_running || g_pending;
        // no route yet: one is worked out when a position comes
        if (!g_act.r && usable && !searching && g_state != "failed") request_locked(FIRST, from);
        // failed: tried again after 15 s once the station has moved 100 m, for a followed
        // estimate, or when the road data changed (a region added, replaced, back)
        if (!g_act.r && usable && !searching && g_state == "failed" && t >= g_retry_after) {
            const bool other_data = look && regions_sig(regs) != g_fail_regs;
            if (other_data || (g_why != "The road data was removed" && (flat_m(g_fail_lat, g_fail_lon, loc.lat, loc.lon) > 100 || g_dest.est)))
                request_locked(FIRST, from);
            g_retry_after = t + RETRY_S;
        }
        bool start_tick = false;
        if (g_act.r && usable) {
            const Route& r = *g_act.r;
            // how far ahead a fix may land: the speed over the time since the last one
            const double gap = g_last_fix_t > 0 ? t - g_last_fix_t : 1;
            const double ahead = 100 + std::max(speed, 15.0) * std::max(gap, 1.0) * 1.5;
            const Proj p = project(r, g_s, ahead, loc.lat, loc.lon, hdg);
            g_off_m = p.off;
            if (p.off <= NAV_OFF_M) {
                if (p.s > g_s) g_s = p.s, g_seg = p.seg;   // forward only (behind within 30 m: jitter)
                else if (p.s >= g_s - 1e-9) g_seg = p.seg;
            }
            if (fresh) g_last_fix_t = t;
            // off the route (rule G10): ticks that each bring a new fix (a 1 Hz
            // receiver gives two ticks one fix: one noisy fix is not two)
            const bool new_fix = fresh && (loc.timestamp_ms == 0 || loc.timestamp_ms != g_off_fix_ms);
            if (new_fix) {
                g_off_fix_ms = loc.timestamp_ms;
                if (p.off > NAV_OFF_M && speed > 1) g_off_ticks++;
                else g_off_ticks = 0;
            }
            const bool job = g_job_running || g_pending;
            if (g_state == "guiding" && g_off_ticks >= OFF_TICKS) g_state = "off_route";
            if (g_state == "off_route") {
                if (!job && t - g_last_reroute >= NAV_REROUTE_MIN_S && t >= g_retry_after && g_off_ticks >= OFF_TICKS)
                    request_locked(OFF, from);
                else if (!job && g_off_ticks == 0)
                    g_state = "guiding";   // back on the line before a new route was needed
            }
            // arrived (rule G11)
            const double left = r.dist_m - g_s;
            if ((g_state == "guiding" || g_state == "arrived") && left <= ARRIVE_M) {
                if (g_state != "arrived") g_arrived_at = t;
                g_state = "arrived";
            } else if (g_state == "arrived" && left > ARRIVE_M) {
                g_state = "guiding";
            }
            // a followed estimate that moved (rule G12)
            if (g_dest.est && !g_dest.stale && !job && g_state != "off_route") {
                const double moved = flat_m(g_act.to_lat, g_act.to_lon, g_dest.lat, g_dest.lon);
                const double far = flat_m(loc.lat, loc.lon, g_dest.lat, g_dest.lon);
                if (moved > std::max(100.0, far / 10) && t - g_last_est_route >= NAV_EST_MIN_S) request_locked(EST, from);
            }
        }
        if (g_state != "off_route" && g_state != "no_position" && g_state != "failed") decide_say(speed, &start_tick);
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
    bool had = false;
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
            had = true;
            if (it->second.in_use > 0 && g_search_cancel) g_search_cancel->store(true);
            // a cancelled search lets go within ~50 ms; never wait for ever (the store waits for us)
            if (!g_map_cv.wait_for(lk, std::chrono::seconds(3), [&] {
                    auto j = g_files.find(id);
                    return j == g_files.end() || j->second.in_use == 0;
                }))
                std::cerr << "navigation: road data " << id << " still in use after 3 s" << std::endl;
            g_files.erase(id);   // the mapping closed
        }
    }
    (void)had;
    std::lock_guard<std::mutex> lk(g_mu);
    g_released[id] = true;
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
        if (!rdfmap::estimate(d.vfo, &d.lat, &d.lon)) return refuse("No transmitter estimate yet");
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
    const StationLocation loc = station_info.resolve();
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
        const bool have = !(loc.lat == 0 && loc.lon == 0);
        if (have) request_locked(FIRST, endpoint_of(loc));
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
