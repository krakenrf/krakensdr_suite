// The router: docs/dev/navigation.md section 8 (rules R1 - R14), the design
// as built in docs/dev/nav-router.md. Written here from the contract and the
// road file's own description; nothing taken from another router.

#include "nav_router.hpp"

#include "config.hpp"
#include "utils/parse_num.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <queue>
#include <unordered_map>

namespace nav {

using roads::Attr;
using roads::EdgeRef;
using roads::Pos;
using roads::RoadFile;
using roads::Snap;

namespace {

constexpr double PI = 3.14159265358979323846;
constexpr double DEG = PI / 180.0;
constexpr double R_EARTH = 6371008.8;

// -180 < d <= 180; closed form (no loop a large number can make long); NaN
// for a number that is not finite
double wrap180(double d) {
    const double r = std::remainder(d, 360.0);
    return r <= -180 ? r + 360 : r;
}

// a position the router takes: finite, within +-90 / +-180
bool position_ok(double lat, double lon) {
    return is_finite_value(lat) && is_finite_value(lon) && std::fabs(lat) <= 90 && std::fabs(lon) <= 180;
}

double lat_of(const Pos& p) { return p.lat_e7 * 1e-7; }
double lon_of(const Pos& p) { return p.lon_e7 * 1e-7; }

Pos to_pos(double lat, double lon) {
    Pos p;
    p.lat_e7 = static_cast<int32_t>(std::llround(lat * 1e7));
    p.lon_e7 = static_cast<int32_t>(std::llround(wrap180(lon) * 1e7));
    return p;
}

// great-circle metres (a sphere of the mean radius): the search's heuristic
double gc_m(double lat1, double lon1, double lat2, double lon2) {
    const double p1 = lat1 * DEG, p2 = lat2 * DEG;
    const double dp = p2 - p1, dl = wrap180(lon2 - lon1) * DEG;
    const double a = std::sin(dp / 2) * std::sin(dp / 2) + std::cos(p1) * std::cos(p2) * std::sin(dl / 2) * std::sin(dl / 2);
    return 2 * R_EARTH * std::asin(std::min(1.0, std::sqrt(a)));
}

// planar offset of b from a, metres (x east, y north)
void flat_xy(double lat1, double lon1, double lat2, double lon2, double* x, double* y) {
    const double lm = (lat1 + lat2) / 2 * DEG;
    *x = wrap180(lon2 - lon1) * DEG * std::cos(lm) * R_EARTH;
    *y = (lat2 - lat1) * DEG * R_EARTH;
}

// the point dist_m along pts from its start (planar lengths); the far end if shorter
void point_along(const std::vector<Pos>& pts, double dist_m, double* lat, double* lon) {
    double left = dist_m;
    for (size_t i = 1; i < pts.size(); i++) {
        const double a0 = lat_of(pts[i - 1]), o0 = lon_of(pts[i - 1]), a1 = lat_of(pts[i]), o1 = lon_of(pts[i]);
        const double d = flat_m(a0, o0, a1, o1);
        if (d >= left && d > 0) {
            const double t = left / d;
            *lat = a0 + (a1 - a0) * t;
            *lon = o0 + wrap180(o1 - o0) * t;
            return;
        }
        left -= d;
    }
    *lat = lat_of(pts.back());
    *lon = lon_of(pts.back());
}

// the parameter (segment index + t) of the point of pts nearest to (lat, lon)
double nearest_param(const std::vector<Pos>& pts, double lat, double lon, double* dist = nullptr, size_t* seg = nullptr) {
    double best = 1e300, bp = 0;
    size_t bs = 0;
    for (size_t i = 1; i < pts.size(); i++) {
        double ax, ay, bx, by;
        flat_xy(lat, lon, lat_of(pts[i - 1]), lon_of(pts[i - 1]), &ax, &ay);
        flat_xy(lat, lon, lat_of(pts[i]), lon_of(pts[i]), &bx, &by);
        const double dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
        double t = l2 > 0 ? -(ax * dx + ay * dy) / l2 : 0;
        t = std::clamp(t, 0.0, 1.0);
        const double px = ax + dx * t, py = ay + dy * t, d = px * px + py * py;
        if (d < best) best = d, bp = static_cast<double>(i - 1) + t, bs = i - 1;
    }
    if (dist) *dist = std::sqrt(best);
    if (seg) *seg = bs;   // the segment (the first of two that meet at the point)
    return bp;
}

bool is_major(const Attr& a) {
    return a.road_class == roads::CLASS_MOTORWAY || a.road_class == roads::CLASS_TRUNK || a.road_class == roads::CLASS_FERRY ||
           (a.flags & roads::WAY_FERRY);
}
bool restricted(const Attr& a) { return a.flags & roads::WAY_RESTRICTED; }

}  // namespace

// ---- geometry ---------------------------------------------------------------------

double angle_diff(double a, double b) { return wrap180(b - a); }

double flat_m(double lat1, double lon1, double lat2, double lon2) {
    double x, y;
    flat_xy(lat1, lon1, lat2, lon2, &x, &y);
    return std::sqrt(x * x + y * y);
}

double bearing_deg(double lat1, double lon1, double lat2, double lon2) {
    double x, y;
    flat_xy(lat1, lon1, lat2, lon2, &x, &y);
    double b = std::atan2(x, y) / DEG;
    if (b < 0) b += 360;
    return b;
}

bool edge_start_bearing(const RoadFile& f, uint32_t e, std::vector<Pos>* buf, double* deg) {
    if (!f.edge_shape(e, buf) || buf->size() < 2) return false;
    double la, lo;
    point_along(*buf, CostModel::BEARING_M, &la, &lo);
    *deg = bearing_deg(lat_of((*buf)[0]), lon_of((*buf)[0]), la, lo);
    return true;
}

bool edge_end_bearing(const RoadFile& f, uint32_t e, std::vector<Pos>* buf, double* deg) {
    if (!f.edge_shape(e, buf) || buf->size() < 2) return false;
    std::reverse(buf->begin(), buf->end());
    double la, lo;
    point_along(*buf, CostModel::BEARING_M, &la, &lo);
    *deg = bearing_deg(la, lo, lat_of((*buf)[0]), lon_of((*buf)[0]));
    return true;
}

// ---- costs (rule R4) -------------------------------------------------------------

double CostModel::speed_kmh(const Attr& a) {
    double v;
    switch (a.road_class) {
        case roads::CLASS_MOTORWAY: v = 100; break;
        case roads::CLASS_TRUNK: v = 90; break;
        case roads::CLASS_PRIMARY: v = 65; break;
        case roads::CLASS_SECONDARY: v = 55; break;
        case roads::CLASS_TERTIARY: v = 45; break;
        case roads::CLASS_UNCLASSIFIED: v = 40; break;
        case roads::CLASS_RESIDENTIAL: v = 30; break;
        case roads::CLASS_LIVING_STREET: v = 10; break;
        case roads::CLASS_SERVICE: v = 15; break;
        case roads::CLASS_ROAD: v = 30; break;
        case roads::CLASS_TRACK: v = 15; break;
        case roads::CLASS_FERRY: v = 25; break;
        default: v = 30; break;
    }
    // a link: 60 % of its road's speed, at least 30 (motorway_link 60, trunk_link 54, primary_link 39)
    if (a.flags & roads::WAY_LINK) v = std::max(30.0, v * 0.6);
    if (a.maxspeed_kmh > 0 && a.maxspeed_kmh < v) v = a.maxspeed_kmh;
    return std::max(v, 5.0);
}

double CostModel::edge_s(const Attr& a, uint32_t length_cm) {
    double t = length_cm / 100.0 / (speed_kmh(a) / 3.6);
    if (a.flags & roads::WAY_UNPAVED) t *= UNPAVED_FACTOR;
    if ((a.flags & roads::WAY_FERRY) || a.road_class == roads::CLASS_FERRY) t *= FERRY_FACTOR;
    return t;
}

double CostModel::turn_s(double ang, bool left_hand) {
    const double m = std::fabs(ang);
    if (m < 20) return 0;
    if (m < 50) return 2;
    // across the oncoming traffic: a left turn where traffic keeps right
    const bool across = left_hand ? ang > 0 : ang < 0;
    if (m < 135) return across ? 10 : 5;
    if (m <= 175) return across ? 14 : 8;
    return UTURN_S;
}

double CostModel::node_s(int fl) {
    if (fl < 0) return 0;
    double s = 0;
    if (fl & roads::NODE_SIGNALS) s += 8;
    if (fl & roads::NODE_STOP) s += 5;
    if (fl & roads::NODE_GIVE_WAY) s += 3;
    if (fl & roads::NODE_MINI_ROUNDABOUT) s += 4;
    return s;
}

Limits default_limits() {
    Limits l;
    l.max_labels = NAV_SEARCH_MAX_NODES;
    l.max_s = NAV_ROUTE_MAX_S;
    l.snap_start_m = NAV_SNAP_START_M;
    l.snap_dest_m = NAV_SNAP_DEST_M;
    return l;
}

const char* result_sentence(Result r) {
    switch (r) {
        case Result::NO_START: return "No road data here - add a region in Offline maps";
        case Result::NO_DEST: return "The destination is outside the road data";
        case Result::NO_PATH: return "No route by road";
        case Result::TOO_LONG: return "The route is too long to work out";
        case Result::FAILED: return "The road data can't be read";
        default: return "";
    }
}

// ---- the ends (rule R2) ------------------------------------------------------------

namespace {

// the direction of piece p (a -> b) at the snap point
// (a -> b), from the point 10 m before the road position to the point 10 m
// after it along the shape (planar lengths; the piece's ends where shorter)
double piece_dir_at(const RoadFile& f, const Snap& s, std::vector<Pos>* buf) {
    if (!f.edge_shape(s.piece * 2, buf) || buf->size() < 2) return 0;
    double la0, lo0, la1, lo1;
    point_along(*buf, std::max(0.0, s.along_m - 10), &la0, &lo0);
    point_along(*buf, s.along_m + 10, &la1, &lo1);
    return bearing_deg(la0, lo0, la1, lo1);
}

// a piece in a small part of the road net cut off from the rest (a driveway
// behind a bollard, a car park's aisles alone): fewer than ISLAND_NODES nodes
// reach it or are reached from it, roads taken both ways
constexpr size_t ISLAND_NODES = 64;
bool island(const RoadFile& f, uint32_t piece) {
    uint32_t a, b, len, at, dirs;
    if (!f.piece(piece, &a, &b, &len, &at, &dirs)) return true;
    std::vector<uint32_t> seen{a}, todo{a};
    if (b != a) seen.push_back(b), todo.push_back(b);
    auto add = [&](uint32_t n) {
        if (std::find(seen.begin(), seen.end(), n) == seen.end()) seen.push_back(n), todo.push_back(n);
    };
    while (!todo.empty() && seen.size() < ISLAND_NODES) {
        const uint32_t n = todo.back();
        todo.pop_back();
        f.out_edges(n, [&](const EdgeRef& r) { add(r.other); });
        f.in_edges(n, [&](const EdgeRef& r) { add(r.other); });
    }
    return seen.size() < ISLAND_NODES;
}

// islands are passed over only for a road that is not one within ISLAND_SKIP_M
// more than the nearest (a small net of its own far from any other - a village
// on an island - is still the end; the search then says "No route by road")
constexpr double ISLAND_SKIP_M = 300;
bool skip_islands(const RoadFile& f, const std::vector<Snap>& v) {
    for (const Snap& s : v) {
        if (s.distance_m > v[0].distance_m + ISLAND_SKIP_M) break;
        if (!island(f, s.piece)) return true;
    }
    return false;
}

// with a heading (finite) and over 2 m/s; a heading that is not finite is no heading
bool moving(const Endpoint& e) { return e.heading_valid && e.speed_mps > 2.0 && is_finite_value(e.heading_deg); }

// a road in a tunnel is an end only when no road in the open lies within this
// many metres more than it (rule R2: a fix does not come from inside a tunnel)
constexpr double TUNNEL_OPEN_M = 20;
bool in_tunnel(const RoadFile& f, uint32_t piece) {
    uint32_t a, b, len, at, dirs;
    Attr A;
    return f.piece(piece, &a, &b, &len, &at, &dirs) && f.attr(at, &A) && (A.flags & roads::WAY_TUNNEL);
}
// i when v[i] is in the open, else the nearest k of v in the open within
// TUNNEL_OPEN_M more that ok(k) takes; i when there is none
template <class Ok>
size_t open_instead(const RoadFile& f, const std::vector<Snap>& v, size_t i, Ok ok) {
    if (!in_tunnel(f, v[i].piece)) return i;
    for (size_t k = 0; k < v.size(); k++) {
        if (v[k].distance_m > v[i].distance_m + TUNNEL_OPEN_M) break;
        if (k != i && ok(k) && !in_tunnel(f, v[k].piece)) return k;
    }
    return i;
}

// the start's candidates: enough that a tunnel's pieces (two bores, their
// ramps) do not hide the road in the open above them
constexpr int START_CANDIDATES = 32;

}  // namespace

bool snap_start(const RoadFile& f, const Endpoint& from, double radius_m, Snap* out) {
    if (!position_ok(from.lat, from.lon)) return false;
    std::vector<Snap> v;
    if (f.nearest(from.lat, from.lon, radius_m, START_CANDIDATES, &v) <= 0 || v.empty()) return false;
    // the nearest that is not on an island (none near: the nearest)
    const bool skip = skip_islands(f, v);
    size_t first = 0;
    while (skip && first < v.size() && island(f, v[first].piece)) first++;
    if (first == v.size()) first = 0;
    // a tunnel only when no road in the open lies within 20 m more
    first = open_instead(f, v, first, [&](size_t k) { return !(skip && island(f, v[k].piece)); });
    *out = v[first];
    if (!moving(from)) return true;
    // a road within 15 m whose direction fits the heading (a dual carriageway's
    // other side); never a tunnel's when the end is in the open (a heading that
    // fits only the tunnel below: the road above stays the end)
    const bool tunnel_ok = in_tunnel(f, v[first].piece);
    std::vector<Pos> buf;
    for (size_t i = first; i < v.size(); i++) {   // (those before first were passed over: islands, tunnels)
        const Snap& s = v[i];
        if (s.distance_m > v[first].distance_m + 15) break;
        if (skip && island(f, s.piece)) continue;
        if (!tunnel_ok && in_tunnel(f, s.piece)) continue;
        const double d = piece_dir_at(f, s, &buf);
        const bool ab = s.edge_ab != roads::NO_EDGE && std::fabs(angle_diff(from.heading_deg, d)) <= 60;
        const bool ba = s.edge_ba != roads::NO_EDGE && std::fabs(angle_diff(from.heading_deg, d + 180)) <= 60;
        if (ab || ba) {
            *out = s;
            return true;
        }
    }
    return true;
}

bool snap_dest(const RoadFile& f, double lat, double lon, double radius_m, Snap* out) {
    if (!position_ok(lat, lon)) return false;
    std::vector<Snap> v;
    if (f.nearest(lat, lon, radius_m, 64, &v) <= 0 || v.empty()) return false;
    // the nearest not on an island, a minor road before a major one
    const bool skip = skip_islands(f, v);
    std::vector<int> kind(v.size(), -1);   // -1 not taken (an island, unreadable), 0 minor, 1 major
    for (size_t i = 0; i < v.size(); i++) {
        uint32_t a, b, len, at, dirs;
        Attr A;
        if (!f.piece(v[i].piece, &a, &b, &len, &at, &dirs) || !f.attr(at, &A) || (skip && island(f, v[i].piece))) continue;
        kind[i] = is_major(A) ? 1 : 0;
    }
    // only motorways / trunk roads / ferries near (or islands only): the nearest of them
    for (int want = 0; want <= 1; want++)
        for (size_t i = 0; i < v.size(); i++) {
            if (kind[i] != want) continue;
            // a tunnel only when no road of the same kind lies in the open within 20 m more
            *out = v[open_instead(f, v, i, [&](size_t k) { return kind[k] == want; })];
            return true;
        }
    *out = v[0];
    return true;
}

int choose_region(const std::vector<const RoadFile*>& files, const Endpoint& from, double to_lat, double to_lon,
                  const Limits& lim, Snap* s0, Snap* s1, Result* r) {
    int best = -1;
    double bd = 1e300;
    bool any_start = false;
    for (size_t i = 0; i < files.size(); i++) {
        Snap a, b;
        if (!files[i] || !snap_start(*files[i], from, lim.snap_start_m, &a)) continue;
        any_start = true;
        if (!snap_dest(*files[i], to_lat, to_lon, lim.snap_dest_m, &b)) continue;
        const double d = a.distance_m + b.distance_m;
        if (d < bd) bd = d, best = static_cast<int>(i), *s0 = a, *s1 = b;
    }
    *r = best >= 0 ? Result::OK : any_start ? Result::NO_DEST : Result::NO_START;
    return best;
}

// ---- the search (rules R3 - R7) -------------------------------------------------------
//
// States are (edge, phase): the edge driven, and the phase of the restricted-
// road rule in the forward sense (0 = the restricted stretch that leaves the
// start, 1 = open roads, 2 = the restricted stretch that reaches the
// destination). Costs: rule R4 (CostModel); a state's cost includes its edge.
//
// Bidirectional A* with average potentials: the forward search grows states
// from the start (g = the time from the start point to the end of the edge),
// the backward one from the destination (g = the time from the start of the
// edge to the destination point). Potential pf(v) = (pi_t(v) - pi_s(v)) / 2,
// pi_t / pi_s the great-circle distance to the destination / from the start at
// MAX_KMH (lower bounds: no road is faster, every penalty is >= 0); the
// backward search uses -pf. Both are consistent, so it is Dijkstra on reduced
// costs from both ends: the best meeting found is the least cost route once
// the two heaps' smallest keys add up to it (or one side is exhausted).

namespace {

struct Lab {
    double g;
    uint32_t edge;
    uint32_t pp;   // parent label (29 bits) | phase << 29 | done << 31; backward: the parent is the label after it
};
constexpr uint32_t NOPAR = (1u << 29) - 1;

struct HeapItem {
    double f;
    uint32_t lab;
    bool operator>(const HeapItem& o) const { return f != o.f ? f > o.f : lab > o.lab; }
};

struct Table {   // open addressing: key (edge << 2 | phase) -> label; a slot is key << 32 | label
    std::vector<uint64_t> slot;
    uint64_t mask = 0;
    uint32_t used = 0;
    static constexpr uint64_t EMPTY = ~0ull;
    static uint64_t mix(uint64_t k) {
        k ^= k >> 33;   // (murmur3's finaliser: every key bit reaches the low bits)
        k *= 0xff51afd7ed558ccdull;
        k ^= k >> 33;
        k *= 0xc4ceb9fe1a85ec53ull;
        return k ^ (k >> 33);
    }
    void init(size_t cap) {
        slot.assign(cap, EMPTY);
        mask = cap - 1;
        used = 0;
    }
    uint64_t* find(uint32_t key) {
        uint64_t h = mix(key) & mask;
        for (;;) {
            uint64_t& s = slot[h];
            if (s == EMPTY || static_cast<uint32_t>(s >> 32) == key) return &s;
            h = (h + 1) & mask;
        }
    }
    const uint64_t* find(uint32_t key) const { return const_cast<Table*>(this)->find(key); }
};

struct Side {
    std::vector<Lab> labs;
    Table tab;
    std::priority_queue<HeapItem, std::vector<HeapItem>, std::greater<HeapItem>> heap;
    // the label of (edge, phase), NOPAR if none
    uint32_t get(uint32_t e, uint32_t ph) const {
        const uint64_t* s = tab.find((e << 2) | ph);
        return *s == Table::EMPTY ? NOPAR : static_cast<uint32_t>(*s);
    }
    void clean() {   // drop settled labels' stale entries from the top
        while (!heap.empty() && (labs[heap.top().lab].pp >> 31)) heap.pop();
    }
};

// the phase after driving onto a road (restricted or not); -1 = not allowed
int next_phase(int ph, bool restr) {
    if (ph == 0) return restr ? 0 : 1;
    if (ph == 1) return restr ? 2 : 1;
    return restr ? 2 : -1;
}
// backward: the phase of the edge before one of phase p (restr_next: that edge
// is restricted), the edge before being restricted or not; -1 = no such path
int prev_phase(int p, bool restr_prev) {
    if (p == 0) return restr_prev ? 0 : -1;
    if (p == 1) return restr_prev ? 0 : 1;
    return restr_prev ? 2 : 1;   // p == 2
}

struct Search {
    const RoadFile& f;
    const Limits& lim;
    const std::atomic<bool>* cancel;
    // the end of the one time budget (NAV_ROUTE_MAX_S) that the strict search
    // and the relaxed one share
    std::chrono::steady_clock::time_point deadline;
    bool left_hand = false;
    // the second search when the first found none: restricted roads anywhere,
    // at RELAXED_FACTOR times their time (a start or destination in a pocket of
    // open roads that only restricted ones lead out of)
    bool relaxed = false;
    static constexpr double RELAXED_FACTOR = 10;
    double edge_cost(const Attr& A, uint32_t len_cm) const {
        const double t = CostModel::edge_s(A, len_cm);
        return relaxed && restricted(A) ? t * RELAXED_FACTOR : t;
    }
    double tlat = 0, tlon = 0, slat = 0, slon = 0;   // the two road positions
    Side F, B;
    double mu = 1e300;                 // the best route found so far
    uint32_t mf = NOPAR, mb = NOPAR;   // its forward and backward labels (NOPAR, NOPAR: the start's own piece)
    uint32_t direct_edge = roads::NO_EDGE;
    std::vector<Pos> buf;
    std::vector<roads::Restriction> rv;
    // the edges' directions at their two ends, kept as worked out (direct-mapped:
    // an edge is turned onto and off from several states; a constant 768 KiB)
    static constexpr uint32_t BC = 1u << 15;
    std::vector<uint32_t> bkey;   // [0, BC): start, [BC, 2 BC): end; edge + 1, 0 = empty
    std::vector<double> bval;

    Search(const RoadFile& file, const Limits& l, const std::atomic<bool>* c, std::chrono::steady_clock::time_point end)
        : f(file), lim(l), cancel(c), deadline(end), bkey(2 * BC, 0), bval(2 * BC, 0) {}

    bool bearing(uint32_t e, bool at_end, double* deg) {
        const uint32_t i = (e & (BC - 1)) + (at_end ? BC : 0);
        if (bkey[i] == e + 1) {
            *deg = bval[i];
            return true;
        }
        if (!(at_end ? edge_end_bearing(f, e, &buf, deg) : edge_start_bearing(f, e, &buf, deg))) return false;
        bkey[i] = e + 1;
        bval[i] = *deg;
        return true;
    }

    double pi_t(const Pos& p) const { return gc_m(lat_of(p), lon_of(p), tlat, tlon) * 0.995 / (CostModel::MAX_KMH / 3.6); }
    double pi_s(const Pos& p) const { return gc_m(lat_of(p), lon_of(p), slat, slon) * 0.995 / (CostModel::MAX_KMH / 3.6); }
    double pf(uint32_t node) const {
        Pos p;
        if (!f.node_pos(node, &p)) return 0;
        return (pi_t(p) - pi_s(p)) / 2;
    }
    size_t labels() const { return F.labs.size() + B.labs.size(); }

    // a label for (edge, phase) at cost g on one side; false = the cap is reached
    // (node: where the state's key potential is taken - the forward side's
    // edge end, the backward side's edge start; sign +1 forward, -1 backward)
    bool reach(Side& S, uint32_t e, uint32_t ph, double g, uint32_t parent, uint32_t node, double sign) {
        if (static_cast<uint64_t>(S.tab.used) * 2 >= S.tab.slot.size()) grow(S);
        const uint32_t k = (e << 2) | ph;
        uint64_t* s = S.tab.find(k);
        if (*s != Table::EMPTY) {
            const uint32_t li = static_cast<uint32_t>(*s);
            Lab& L = S.labs[li];
            if ((L.pp >> 31) || g >= L.g) return true;
            L.g = g;
            L.pp = (parent & NOPAR) | (ph << 29);
            S.heap.push({g + sign * pf(node), li});
            return true;
        }
        if (labels() >= lim.max_labels) return false;
        const uint32_t li = static_cast<uint32_t>(S.labs.size());
        *s = (static_cast<uint64_t>(k) << 32) | li;
        S.tab.used++;
        S.labs.push_back({g, e, (parent & NOPAR) | (ph << 29)});
        S.heap.push({g + sign * pf(node), li});
        return true;
    }
    static void grow(Side& S) {
        std::vector<uint64_t> old;
        old.swap(S.tab.slot);
        S.tab.init(old.size() * 2);
        for (uint64_t v : old)
            if (v != Table::EMPTY) {
                *S.tab.find(static_cast<uint32_t>(v >> 32)) = v;
                S.tab.used++;
            }
    }
    void meet(double c, uint32_t fl, uint32_t bl) {
        if (c < mu) mu = c, mf = fl, mb = bl;
    }
    // may one arriving on ein leave on eo (the restrictions at the node, in rv)?
    bool allowed(uint32_t ein, uint32_t eo) const {
        bool only = false, listed = false;
        for (const auto& r : rv) {
            if (r.from_edge != ein) continue;
            if (!r.only && r.to_edge == eo) return false;
            if (r.only) {
                only = true;
                if (r.to_edge == eo) listed = true;
            }
        }
        return !only || listed;
    }
    // the turn from ein onto eo at a node with ways_on ways on (the way back not
    // counted); -1 = not allowed (a U-turn where the road just goes on)
    double turn(uint32_t ein, uint32_t eo, size_t ways_on, double* bin, bool* have_bin) {
        if (eo == RoadFile::twin(ein)) return ways_on == 1 ? -1 : CostModel::UTURN_S;
        if (ways_on < 2) return 0;
        if (!*have_bin) *have_bin = bearing(ein, true, bin);
        double bo;
        if (*have_bin && bearing(eo, false, &bo)) return CostModel::turn_s(angle_diff(*bin, bo), left_hand);
        return 0;
    }
};

bool attr_restricted(const RoadFile& f, uint32_t attr, bool* r) {
    Attr A;
    if (!f.attr(attr, &A)) return false;
    *r = restricted(A);
    return true;
}

}  // namespace

static Result run_search(Search& S, const Endpoint& from, const Snap& s0, const Snap& s1, std::vector<uint32_t>* path,
                         double* cost) {
    const RoadFile& f = S.f;
    if (f.edge_id_limit() >= (1u << 30)) return Result::FAILED;
    if (std::chrono::steady_clock::now() > S.deadline) return Result::TOO_LONG;   // (the first search used it all)
    S.F.tab.init(1u << 12);
    S.B.tab.init(1u << 12);
    S.slat = s0.lat;
    S.slon = s0.lon;
    S.tlat = s1.lat;
    S.tlon = s1.lon;

    // the start's piece
    uint32_t a0, b0, len0, at0, d0;
    Attr A0;
    if (!f.piece(s0.piece, &a0, &b0, &len0, &at0, &d0) || !f.attr(at0, &A0)) return Result::FAILED;
    const double T0 = S.edge_cost(A0, len0);
    const double L0 = std::max(len0 / 100.0, 1e-9);
    const double al0 = std::clamp(s0.along_m, 0.0, L0);
    // rule R3: with a heading and speed, the direction within 60 degrees of it
    // is free and the other one is a U-turn
    double pen_ab = 0, pen_ba = 0;
    if (moving(from)) {
        const double d = piece_dir_at(f, s0, &S.buf);
        const bool ab = std::fabs(angle_diff(from.heading_deg, d)) <= 60;
        const bool ba = std::fabs(angle_diff(from.heading_deg, d + 180)) <= 60;
        if (ab && !ba) pen_ba = CostModel::UTURN_S;
        if (ba && !ab) pen_ab = CostModel::UTURN_S;
    }
    const uint32_t ph0 = S.relaxed ? 1 : restricted(A0) ? 0 : 1;
    // the destination's piece
    uint32_t da, db, dlen, dat, ddirs;
    Attr AD;
    if (!f.piece(s1.piece, &da, &db, &dlen, &dat, &ddirs) || !f.attr(dat, &AD)) return Result::FAILED;
    const double TD = S.edge_cost(AD, dlen);
    const double LD = std::max(dlen / 100.0, 1e-9);
    const double ald = std::clamp(s1.along_m, 0.0, LD);
    // straight along one piece
    if (s1.piece == s0.piece) {
        if (s0.edge_ab != roads::NO_EDGE && ald >= al0 && pen_ab + (ald - al0) / L0 * T0 < S.mu) {
            S.meet(pen_ab + (ald - al0) / L0 * T0, NOPAR, NOPAR);
            S.direct_edge = s0.edge_ab;
        }
        if (s0.edge_ba != roads::NO_EDGE && ald <= al0 && pen_ba + (al0 - ald) / L0 * T0 < S.mu) {
            S.meet(pen_ba + (al0 - ald) / L0 * T0, NOPAR, NOPAR);
            S.direct_edge = s0.edge_ba;
        }
    }
    // the forward search's first states: from the start point to either end of its piece
    if (s0.edge_ab != roads::NO_EDGE) S.reach(S.F, s0.edge_ab, ph0, pen_ab + (L0 - al0) / L0 * T0, NOPAR, b0, 1);
    if (s0.edge_ba != roads::NO_EDGE) S.reach(S.F, s0.edge_ba, ph0, pen_ba + al0 / L0 * T0, NOPAR, a0, 1);
    // the backward one's: from either end of the destination's piece to the destination point
    // (phases: an open road is 1; a restricted one 0 - the whole route restricted - or 2)
    for (uint32_t ph : restricted(AD) && !S.relaxed ? std::vector<uint32_t>{0, 2} : std::vector<uint32_t>{1}) {
        if (s1.edge_ab != roads::NO_EDGE) S.reach(S.B, s1.edge_ab, ph, ald / LD * TD, NOPAR, da, -1);
        if (s1.edge_ba != roads::NO_EDGE) S.reach(S.B, s1.edge_ba, ph, (LD - ald) / LD * TD, NOPAR, db, -1);
    }

    struct Way { uint32_t edge, other, len, attr; };
    std::vector<Way> ways, ins;
    uint64_t pops = 0;
    for (;;) {
        if ((++pops & 255) == 0) {
            if (S.cancel && S.cancel->load(std::memory_order_relaxed)) return Result::CANCELLED;
            if (std::chrono::steady_clock::now() > S.deadline) return Result::TOO_LONG;
        }
        S.F.clean();
        S.B.clean();
        if (S.F.heap.empty() || S.B.heap.empty()) break;
        const double kf = S.F.heap.top().f, kb = S.B.heap.top().f;
        if (kf + kb >= S.mu) break;
        const bool fwd = kf <= kb;
        Side& D = fwd ? S.F : S.B;
        Side& O = fwd ? S.B : S.F;
        const uint32_t li = D.heap.top().lab;
        D.heap.pop();
        D.labs[li].pp |= 1u << 31;
        const double g = D.labs[li].g;
        const uint32_t e = D.labs[li].edge;
        const int ph = static_cast<int>((D.labs[li].pp >> 29) & 3u);
        roads::EdgeInfo ei;
        if (!f.edge(e, &ei)) continue;
        const uint32_t n = fwd ? ei.to : ei.from;   // the node it is expanded at
        Pos np;
        if (!f.node_pos(n, &np)) continue;
        // pruned: nothing through here can beat the best found
        if (g + (fwd ? S.pi_t(np) : S.pi_s(np)) >= S.mu) continue;
        const int fl = f.node_flags(n);
        const double pass = CostModel::node_s(fl);
        ways.clear();
        if (!f.out_edges(n, [&](const EdgeRef& r) { ways.push_back({r.edge, r.other, r.length_cm, r.attr}); })) continue;
        S.rv.clear();
        if (fl > 0 && (fl & roads::NODE_RESTRICTIONS) && !f.restrictions(n, &S.rv)) S.rv.clear();
        if (fwd) {
            // forward: arrived at n on e, every way out
            size_t ways_on = 0;
            for (const Way& w : ways)
                if (w.edge != RoadFile::twin(e)) ways_on++;
            double bin = 0;
            bool have_bin = false;
            for (const Way& w : ways) {
                if (!S.allowed(e, w.edge)) continue;
                const double t = S.turn(e, w.edge, ways_on, &bin, &have_bin);
                if (t < 0) continue;
                Attr A;
                if (!f.attr(w.attr, &A)) continue;
                const int np2 = S.relaxed ? 1 : next_phase(ph, restricted(A));
                if (np2 < 0) continue;
                const double gg = g + pass + t;
                // a meeting with the backward search on this edge
                const uint32_t bl = O.get(w.edge, static_cast<uint32_t>(np2));
                if (bl != NOPAR) S.meet(gg + O.labs[bl].g, li, bl);
                if (!S.reach(D, w.edge, static_cast<uint32_t>(np2), gg + S.edge_cost(A, w.len), li, w.other, 1))
                    return Result::TOO_LONG;
            }
        } else {
            // backward: e leaves n; every way into n that may turn onto it
            ins.clear();
            if (!f.in_edges(n, [&](const EdgeRef& r) { ins.push_back({r.edge, r.other, r.length_cm, r.attr}); })) continue;
            bool er;
            if (!attr_restricted(f, ei.attr, &er)) continue;
            double bout = 0;
            int have_bout = -1;   // e's direction at n: worked out once, when a turn needs it
            for (const Way& w : ins) {
                if (!S.allowed(w.edge, e)) continue;
                size_t ways_on = 0;
                for (const Way& o : ways)
                    if (o.edge != RoadFile::twin(w.edge)) ways_on++;
                double t = 0;
                if (e == RoadFile::twin(w.edge)) {
                    if (ways_on == 1) continue;
                    t = CostModel::UTURN_S;
                } else if (ways_on >= 2) {
                    if (have_bout < 0) have_bout = S.bearing(e, false, &bout) ? 1 : 0;
                    double bin;
                    if (have_bout && S.bearing(w.edge, true, &bin)) t = CostModel::turn_s(angle_diff(bin, bout), S.left_hand);
                }
                Attr A;
                if (!f.attr(w.attr, &A)) continue;
                // the edge before must lead to this one's phase
                const int pp = S.relaxed ? 1 : prev_phase(ph, restricted(A));
                if (pp < 0 || (!S.relaxed && next_phase(pp, er) != ph)) continue;
                const double gg = g + pass + t;
                const uint32_t fl2 = O.get(w.edge, static_cast<uint32_t>(pp));
                if (fl2 != NOPAR) S.meet(O.labs[fl2].g + gg, fl2, li);
                if (!S.reach(D, w.edge, static_cast<uint32_t>(pp), gg + S.edge_cost(A, w.len), li, w.other, -1))
                    return Result::TOO_LONG;
            }
        }
    }
    if (S.mu >= 1e299) return Result::NO_PATH;
    // the path: the forward labels back to the start, then the backward ones on to the destination
    path->clear();
    if (S.mf == NOPAR && S.mb == NOPAR) {
        path->push_back(S.direct_edge);
    } else {
        for (uint32_t li = S.mf; li != NOPAR; li = S.F.labs[li].pp & NOPAR) path->push_back(S.F.labs[li].edge);
        std::reverse(path->begin(), path->end());
        for (uint32_t li = S.mb; li != NOPAR; li = S.B.labs[li].pp & NOPAR) path->push_back(S.B.labs[li].edge);
    }
    *cost = S.mu;
    return Result::OK;
}

// ---- the line and its steps (rules R8 - R10) -------------------------------------------

namespace {

struct Builder {
    const RoadFile& f;
    Route& r;
    std::vector<Pos> line;                  // as Pos (the lengths through segment_m)
    std::vector<uint32_t> node_at;          // line index of each node between path edges
    std::vector<uint32_t> edges;            // the route's edges: start piece's, ..., destination piece's
    std::map<uint32_t, uint32_t> road_of_attr;
    std::vector<Pos> buf;

    Builder(const RoadFile& file, Route& route) : f(file), r(route) {}

    uint32_t road_index(uint32_t attr) {
        auto it = road_of_attr.find(attr);
        if (it != road_of_attr.end()) return it->second;
        Attr A;
        RoadAt ra;
        if (f.attr(attr, &A)) {
            ra.name = std::string(f.str(A.name));
            ra.ref = std::string(f.str(A.ref));
            ra.limit = A.maxspeed_kmh > 0 ? A.maxspeed_kmh : 0;
        }
        const uint32_t i = static_cast<uint32_t>(r.roads.size());
        r.roads.push_back(ra);
        road_of_attr[attr] = i;
        return i;
    }
};

// rule R9's 8 directions of a depart step
const char* compass8(double b) {
    static const char* n[] = {"n", "ne", "e", "se", "s", "sw", "w", "nw"};
    if (!is_finite_value(b)) b = 0;   // (never from the file's positions; no cast of a NaN)
    int i = static_cast<int>(std::floor(std::fmod(b + 22.5 + 360.0, 360.0) / 45.0)) % 8;
    return n[i];
}

const char* turn_mod(double ang) {
    const double m = std::fabs(ang);
    const bool right = ang > 0;
    if (m > 175) return "uturn";
    if (m >= 135) return right ? "sharp_right" : "sharp_left";
    if (m >= 50) return right ? "right" : "left";
    return right ? "slight_right" : "slight_left";
}

}  // namespace

static void build_line(Builder& B, const Snap& s0, const Snap& s1, double to_lat, double to_lon) {
    Route& r = B.r;
    const RoadFile& f = B.f;
    std::vector<Pos>& L = B.line;
    std::vector<double> times;   // per segment: seconds
    std::vector<uint32_t> roads_seg;
    const size_t ne = B.edges.size();
    for (size_t k = 0; k < ne; k++) {
        const uint32_t e = B.edges[k];
        std::vector<Pos> pts;
        roads::EdgeInfo ei;
        if (!f.edge_shape(e, &pts) || pts.size() < 2 || !f.edge(e, &ei)) continue;
        Attr A;
        f.attr(ei.attr, &A);
        double from_t = 0, to_t = static_cast<double>(pts.size() - 1);
        if (k == 0) from_t = nearest_param(pts, s0.lat, s0.lon);
        if (k + 1 == ne) to_t = nearest_param(pts, s1.lat, s1.lon);
        if (k == 0 && k + 1 == ne && to_t < from_t) to_t = from_t;   // (a turn-round on one piece cannot be: the search goes via a node)
        std::vector<Pos> part;
        auto at = [&](double t) {
            const size_t i = std::min(static_cast<size_t>(t), pts.size() - 2);
            const double u = t - static_cast<double>(i);
            const double la = lat_of(pts[i]) + (lat_of(pts[i + 1]) - lat_of(pts[i])) * u;
            const double lo = lon_of(pts[i]) + wrap180(lon_of(pts[i + 1]) - lon_of(pts[i])) * u;
            return to_pos(la, lo);
        };
        part.push_back(k == 0 ? to_pos(s0.lat, s0.lon) : at(from_t));
        for (size_t i = static_cast<size_t>(std::floor(from_t)) + 1; static_cast<double>(i) < to_t; i++) part.push_back(pts[i]);
        part.push_back(k + 1 == ne ? to_pos(s1.lat, s1.lon) : at(to_t));
        // the edge's time over its part, by length
        double plen = 0, elen = 0;
        for (size_t i = 1; i < part.size(); i++) plen += RoadFile::segment_m(part[i - 1], part[i]);
        for (size_t i = 1; i < pts.size(); i++) elen += RoadFile::segment_m(pts[i - 1], pts[i]);
        const double T = CostModel::edge_s(A, ei.length_cm) * (elen > 0 ? std::min(1.0, plen / elen) : 0);
        const uint32_t ri = B.road_index(ei.attr);
        if (L.empty()) L.push_back(part[0]);
        else B.node_at.push_back(static_cast<uint32_t>(L.size() - 1));
        for (size_t i = 1; i < part.size(); i++) {
            const double d = RoadFile::segment_m(part[i - 1], part[i]);
            L.push_back(part[i]);
            times.push_back(plen > 0 ? T * d / plen : 0);
            roads_seg.push_back(ri);
        }
    }
    // the line in degrees with its distances and times
    r.lat.resize(L.size());
    r.lon.resize(L.size());
    r.cum_m.assign(L.size(), 0);
    r.cum_s.assign(L.size(), 0);
    for (size_t i = 0; i < L.size(); i++) {
        r.lat[i] = lat_of(L[i]);
        r.lon[i] = lon_of(L[i]);
        if (i) {
            r.cum_m[i] = r.cum_m[i - 1] + RoadFile::segment_m(L[i - 1], L[i]);
            r.cum_s[i] = r.cum_s[i - 1] + times[i - 1];
        }
    }
    r.seg_road = roads_seg;
    r.dist_m = L.empty() ? 0 : r.cum_m.back();
    r.end_gap_m = flat_m(s1.lat, s1.lon, to_lat, to_lon);
    if (r.end_gap_m > 1000) r.end_gap_m = gc_m(s1.lat, s1.lon, to_lat, to_lon);
}

// the point of the line dist metres before / after index i (its ends if shorter)
static void line_point(const Route& r, uint32_t i, double dist, double* la, double* lo) {
    const double target = r.cum_m[i] + dist;
    size_t j = i;
    if (dist < 0) {
        while (j > 0 && r.cum_m[j - 1] > target) j--;
        if (j == 0) { *la = r.lat[0]; *lo = r.lon[0]; return; }
        const double d = r.cum_m[j] - r.cum_m[j - 1], t = d > 0 ? (target - r.cum_m[j - 1]) / d : 0;
        *la = r.lat[j - 1] + (r.lat[j] - r.lat[j - 1]) * t;
        *lo = r.lon[j - 1] + wrap180(r.lon[j] - r.lon[j - 1]) * t;
        return;
    }
    while (j + 1 < r.lat.size() && r.cum_m[j + 1] < target) j++;
    if (j + 1 >= r.lat.size()) { *la = r.lat.back(); *lo = r.lon.back(); return; }
    const double d = r.cum_m[j + 1] - r.cum_m[j], t = d > 0 ? (target - r.cum_m[j]) / d : 0;
    *la = r.lat[j] + (r.lat[j + 1] - r.lat[j]) * t;
    *lo = r.lon[j] + wrap180(r.lon[j + 1] - r.lon[j]) * t;
}

static double in_bearing(const Route& r, uint32_t i) {
    double la, lo;
    line_point(r, i, -CostModel::BEARING_M, &la, &lo);
    if (flat_m(la, lo, r.lat[i], r.lon[i]) < 0.05) return i + 1 < r.lat.size() ? bearing_deg(r.lat[i], r.lon[i], r.lat[i + 1], r.lon[i + 1]) : 0;
    return bearing_deg(la, lo, r.lat[i], r.lon[i]);
}
static double out_bearing(const Route& r, uint32_t i) {
    double la, lo;
    line_point(r, i, CostModel::BEARING_M, &la, &lo);
    if (flat_m(la, lo, r.lat[i], r.lon[i]) < 0.05) return i > 0 ? bearing_deg(r.lat[i - 1], r.lon[i - 1], r.lat[i], r.lon[i]) : 0;
    return bearing_deg(r.lat[i], r.lon[i], la, lo);
}

static bool same_road(const Attr& a, const Attr& b) {
    if (a.name && a.name == b.name) return true;
    if (a.ref && a.ref == b.ref) return true;
    return !a.name && !b.name && !a.ref && !b.ref && a.road_class == b.road_class &&
           (a.flags & roads::WAY_LINK) == (b.flags & roads::WAY_LINK);
}

// two turns of one side this close are one (a dual carriageway's two crossings)
constexpr double DUAL_M = 25;
// two turns of one side within MEDIAN_M of road that together turn the route
// round by MEDIAN_DEG or more are one (across a median: rule R9)
constexpr double MEDIAN_M = 30;
constexpr double MEDIAN_DEG = 150;
// a change of direction of TURN_DEG or more at a node where another road piece
// meets is a turn; an exit, a merge and a continue only under it (rule R9)
constexpr double TURN_DEG = 50;
// a new name the route keeps for less than this is not said (rule R9)
constexpr double NAME_MIN_M = 300;
// a bridge / tunnel of its own name shorter than this: its name is not said
constexpr double BRIDGE_NAME_MIN_M = 1000;

// The change of direction from 15 m before line point a to 15 m after line
// point b (b at or after a): what turns at a and b do together. Not the sum of
// their angles - each is measured over 15 m either side, so for turns a few
// metres apart the sum counts the stretch between twice. Counted round to the
// side of the turn at a (angle a_ang) when it passes 90 degrees the other way:
// two turns of one side that turn the route round by more than 180 degrees.
static double span_angle(const Route& r, uint32_t a, uint32_t b, double a_ang) {
    double t = angle_diff(in_bearing(r, a), out_bearing(r, b));
    if (a_ang > 0 && t < -90) t += 360;
    if (a_ang < 0 && t > 90) t -= 360;
    return t;
}

// two turns of one side (the first at line point a with angle a_ang, the second
// at b with b_ang) that are one: within DUAL_M of road, or within MEDIAN_M when
// together they turn the route round by MEDIAN_DEG or more (*total: that change)
static bool one_turn(const Route& r, uint32_t a, double a_ang, uint32_t b, double b_ang, double* total) {
    if ((a_ang > 0) != (b_ang > 0)) return false;
    const double gap = r.cum_m[b] - r.cum_m[a];
    if (gap >= MEDIAN_M) return false;
    *total = span_angle(r, a, b, a_ang);
    return gap < DUAL_M || std::fabs(*total) >= MEDIAN_DEG;
}

// The exits of a ring passed from the route's edge k0 (on the ring) on: at the
// end of each ring edge every road that leaves the ring there counts (a
// restricted one too; one that only enters has no edge out of the ring and
// does not); the node where the route leaves counts 1. *k_exit: the route's
// first edge off the ring. false: the route does not leave the ring (it ends
// on it) or the file cannot be read there.
static bool ring_exits(const Builder& B, size_t k0, int* exits, size_t* k_exit) {
    const RoadFile& f = B.f;
    int n = 0;
    for (size_t k = k0; k + 1 < B.edges.size(); k++) {
        roads::EdgeInfo ki, kn;
        Attr An;
        if (!f.edge(B.edges[k + 1], &kn) || !f.attr(kn.attr, &An)) return false;
        if (!(An.flags & roads::WAY_ROUNDABOUT)) {
            *exits = n + 1;
            *k_exit = k + 1;
            return true;
        }
        if (!f.edge(B.edges[k], &ki)) return false;
        f.out_edges(ki.to, [&](const EdgeRef& e) {
            Attr Ae;
            if (!f.attr(e.attr, &Ae) || (Ae.flags & roads::WAY_ROUNDABOUT)) return;
            if ((e.edge >> 1) == (B.edges[k] >> 1)) return;
            n++;
        });
    }
    return false;
}

static void make_steps(Builder& B, const Snap& s1, double to_lat, double to_lon) {
    Route& r = B.r;
    const RoadFile& f = B.f;
    std::vector<Step>& out = r.steps;
    out.clear();
    if (r.lat.size() < 2) return;
    auto attr_of = [&](uint32_t e, Attr* A) {
        roads::EdgeInfo ei;
        return f.edge(e, &ei) && f.attr(ei.attr, A);
    };
    auto fill = [&](Step& s, const Attr& A) {
        s.name = std::string(f.str(A.name));
        s.ref = std::string(f.str(A.ref));
        if (A.flags & roads::WAY_LINK) {
            s.dest = std::string(f.str(A.destination));
            if (s.dest.empty()) s.dest = std::string(f.str(A.destination_ref));
        }
    };
    // the name the driver was last told (by the last step): a continue says a
    // name new to the driver, not one the route only left for a stretch that
    // was not said (a short bridge, a name kept under 300 m)
    std::string told;
    auto push = [&](const Step& s) {
        told = s.name;
        out.push_back(s);
    };
    // the road distance from line point li to where the route leaves the name
    // of its edge k (or ends)
    auto kept_m = [&](size_t k, uint32_t li) {
        Attr A0;
        if (!attr_of(B.edges[k], &A0)) return 0.0;
        size_t K = k;
        while (K + 1 < B.edges.size()) {
            Attr Ak;
            if (!attr_of(B.edges[K + 1], &Ak) || Ak.name != A0.name) break;
            K++;
        }
        const uint32_t end = K + 1 < B.edges.size() && K < B.node_at.size() ? B.node_at[K] : static_cast<uint32_t>(r.lat.size() - 1);
        return r.cum_m[end] - r.cum_m[li];
    };
    const size_t nn = B.node_at.size();
    size_t j0 = 0;   // the first node to look at
    // depart
    {
        Step s;
        s.type = "depart";
        s.mod = compass8(out_bearing(r, 0));
        s.at = 0;
        Attr A;
        if (!B.edges.empty() && attr_of(B.edges[0], &A)) fill(s, A);
        s.dest.clear();
        s.why = "the start";
        push(s);
        // a start on a roundabout: its step at the start, exits counted from there;
        // a route that ends on the ring has none
        if (B.edges.size() > 1 && !B.edges.empty() && attr_of(B.edges[0], &A) && (A.flags & roads::WAY_ROUNDABOUT)) {
            int exits = 0;
            size_t kx = 0;
            if (ring_exits(B, 0, &exits, &kx)) {
                Step q;
                q.type = "roundabout";
                q.at = 0;
                q.exit_n = exits;
                Attr Ax;
                if (attr_of(B.edges[kx], &Ax)) fill(q, Ax);
                q.why = "the start on a roundabout, exit " + std::to_string(exits);
                push(q);
                j0 = kx;   // the ring's nodes and its exit node say nothing more
            } else {
                j0 = nn;
            }
        }
    }
    std::vector<uint32_t> pieces;
    for (size_t j = j0; j < nn && j + 1 < B.edges.size(); j++) {
        const uint32_t ein = B.edges[j], eo = B.edges[j + 1];
        const uint32_t li = B.node_at[j];
        roads::EdgeInfo ii;
        Attr Ai, Ao;
        if (!f.edge(ein, &ii) || !attr_of(ein, &Ai) || !attr_of(eo, &Ao)) continue;
        const uint32_t n = ii.to;
        const double bin = in_bearing(r, li), bout = out_bearing(r, li);
        const double ang = angle_diff(bin, bout);
        const double m = std::fabs(ang);
        const bool rin = Ai.flags & roads::WAY_ROUNDABOUT, rout = Ao.flags & roads::WAY_ROUNDABOUT;
        Step s;
        s.at = li;
        s.angle = ang;
        // a roundabout: entered here, its exits counted up to the one taken; a
        // route that ends on the ring has no step for it
        if (rout && !rin) {
            int exits = 0;
            size_t kx = 0;
            if (!ring_exits(B, j + 1, &exits, &kx)) break;
            s.type = "roundabout";
            s.mod = "";
            s.exit_n = exits;
            Attr Ax;
            if (attr_of(B.edges[kx], &Ax)) fill(s, Ax);
            s.why = "a roundabout entered, exit " + std::to_string(exits);
            push(s);
            j = kx - 1;   // the ring's nodes and its exit node say nothing more (the loop's j++: the node after the exit)
            continue;
        }
        if (rin) continue;   // inside a ring (not entered by the route: a damaged ring)
        // the road pieces at n besides the route's two: any (a one-way against, a
        // restricted road, a turn a restriction forbids) - a change of direction
        // of TURN_DEG or more where one meets is a turn
        pieces.clear();
        auto add_piece = [&](const EdgeRef& e) {
            const uint32_t p = e.edge >> 1;
            if (p == (ein >> 1) || p == (eo >> 1) || std::find(pieces.begin(), pieces.end(), p) != pieces.end()) return;
            pieces.push_back(p);
        };
        f.out_edges(n, add_piece);
        f.in_edges(n, add_piece);
        const bool others = !pieces.empty();
        // the other ways on at n (not back, not the route's, not private)
        struct Alt { double ang; Attr A; uint32_t e; };
        std::vector<Alt> alts;
        f.out_edges(n, [&](const EdgeRef& e) {
            if (e.edge == eo || e.edge == RoadFile::twin(ein)) return;
            Attr Ae;
            if (!f.attr(e.attr, &Ae) || restricted(Ae)) return;
            double bo;
            if (!edge_start_bearing(f, e.edge, &B.buf, &bo)) return;
            alts.push_back({angle_diff(bin, bo), Ae, e.edge});
        });
        const bool in_link = Ai.flags & roads::WAY_LINK, out_link = Ao.flags & roads::WAY_LINK;
        const bool in_main = !in_link && (Ai.road_class == roads::CLASS_MOTORWAY || Ai.road_class == roads::CLASS_TRUNK);
        const bool out_main = !out_link && (Ao.road_class == roads::CLASS_MOTORWAY || Ao.road_class == roads::CLASS_TRUNK);
        const bool ferry_out = (Ao.flags & roads::WAY_FERRY) || Ao.road_class == roads::CLASS_FERRY;
        const bool ferry_in = (Ai.flags & roads::WAY_FERRY) || Ai.road_class == roads::CLASS_FERRY;
        const bool sharp = m >= TURN_DEG;
        // the straightest other way
        const Alt* straight = nullptr;
        for (const Alt& a : alts)
            if (!straight || std::fabs(a.ang) < std::fabs(straight->ang)) straight = &a;
        fill(s, Ao);
        if (ferry_out && !ferry_in) {
            s.type = "ferry";
            s.why = "onto a ferry";
        } else if (eo == RoadFile::twin(ein)) {
            s.type = "turn";
            s.mod = "uturn";
            s.angle = 180;
            s.why = "back the way it came";
        } else if (in_main && out_link && !sharp) {
            s.type = "exit";
            const double main_ang = straight ? straight->ang : 0;
            s.mod = ang > main_ang ? "right" : ang < main_ang ? "left" : (r.left ? "left" : "right");
            uint32_t xr = 0, xn = 0;
            if (f.node_exit(n, &xr, &xn)) s.exit_ref = std::string(f.str(xr));
            s.why = "a motorway / trunk road left for a link";
        } else if (in_link && out_main && !sharp) {
            s.type = "merge";
            s.mod = ang < -2 ? "left" : ang > 2 ? "right" : (r.left ? "right" : "left");
            s.dest.clear();
            s.why = "a link onto a motorway / trunk road";
        } else if (sharp && others) {
            // a change of direction of 50 degrees or more where another road piece
            // meets: a turn, whether or not the route could have taken that piece
            s.type = "turn";
            s.mod = turn_mod(ang);
            if (in_link && out_main) s.dest.clear();
            s.why = in_main && out_link ? "a sharp exit: a turn"
                  : in_link && out_main ? "a sharp merge: a turn"
                  : alts.empty()        ? "a turn where no other way on is open"
                                        : "a turn at a crossing";
        } else if (alts.empty()) {
            // no other road at n: the road goes on (a bend) - only a new name is said; but
            // a bend of a turn's angle just after a turn of the same side is that turn's
            // second half (a dual carriageway's gap: rule R10 makes the two one)
            s.type = "";
            double total = 0;
            if (sharp && !out.empty() && out.back().type == "turn" && one_turn(r, out.back().at, out.back().angle, li, ang, &total)) {
                s.type = "turn";
                s.mod = turn_mod(ang);
                s.why = "the second half of a turn";
            }
        } else {
            // other ways on, a change of direction under TURN_DEG
            const bool same = same_road(Ai, Ao);
            const bool straightest = !straight || m <= std::fabs(straight->ang);
            // a fork - unless one way is the road going on nearly straight and the other is
            // another road (that one is the road going on, or a slight turn off it)
            const bool main_on = straight && std::fabs(straight->ang) < 20 && same_road(Ai, straight->A) && !same && m >= 20;
            if (straight && m < 35 && std::fabs(straight->ang) < 35 && !(same && straightest && m < 20 && !same_road(Ai, straight->A)) && !main_on) {
                s.type = "keep";
                s.mod = ang > straight->ang ? "right" : "left";
                s.why = "a fork: two ways on within 35 degrees";
            } else if (m < 20 && straightest) {
                s.type = same ? "" : "continue";
                s.mod = "straight";
                s.why = "straight on at a crossing onto another road";
            } else if (same && straightest && m < TURN_DEG && (!straight || std::fabs(straight->ang) >= m + 40)) {
                s.type = "";   // the road bends at a side road
            } else {
                s.type = "turn";
                s.mod = turn_mod(ang);
                s.why = "a turn at a crossing";
                if (m < 20) s.mod = ang >= 0 ? "slight_right" : "slight_left";
            }
        }
        if (s.type.empty() || s.type == "continue") {
            // a new name where the name changes, under TURN_DEG (not a name that merely ends,
            // not the same ref going on, not a name new only against a stretch that was not
            // said (a name the driver was last told comes back), not a short bridge
            // / tunnel with a name of its own, not a name kept for less than NAME_MIN_M)
            const std::string_view no = f.str(Ao.name);
            bool say = !sharp && !no.empty() && Ao.name != Ai.name && no != told && !(Ai.ref && Ai.ref == Ao.ref);
            if (say && (Ao.flags & (roads::WAY_BRIDGE | roads::WAY_TUNNEL)) && kept_m(j + 1, li) < BRIDGE_NAME_MIN_M) say = false;
            if (say && kept_m(j + 1, li) < NAME_MIN_M) say = false;
            if (s.type == "continue" && !say) s.type = "";
            if (s.type.empty() && say) {
                s.type = "continue";
                s.mod = "straight";
                s.why = "a new name";
            }
        }
        if (!s.type.empty()) push(s);
    }
    // arrive: the side the destination lies on
    {
        Step s;
        s.type = "arrive";
        s.at = static_cast<uint32_t>(r.lat.size() - 1);
        s.mod = "";
        if (r.end_gap_m > 10) {
            const double b = in_bearing(r, s.at), bd = bearing_deg(s1.lat, s1.lon, to_lat, to_lon);
            const double d = angle_diff(b, bd);
            if (std::fabs(d) > 1 && std::fabs(d) < 179) s.mod = d > 0 ? "right" : "left";
        }
        s.why = "the end";
        out.push_back(s);
    }
    // rule R10: two turns that are one (one_turn: a dual carriageway's two crossings,
    // a turn round across a median) - also an exit or a merge with a turn or each
    // other across a median - say the change of direction over both; two steps
    // closer than 5 m are one (the second, at the first's place) unless both are turns
    std::vector<Step> v;
    for (size_t i = 0; i < out.size(); i++) {
        Step s = out[i];
        if (!v.empty()) {
            Step& p = v.back();
            const double gap = r.cum_m[s.at] - r.cum_m[p.at];
            const bool ends = p.type == "depart" || s.type == "arrive";
            const bool both_turns = p.type == "turn" && s.type == "turn";
            auto turnish = [](const Step& q) { return q.type == "turn" || q.type == "exit" || q.type == "merge"; };
            double total = 0;
            bool join = false;
            if (!ends && both_turns && gap < 1) {
                join = true;
                total = angle_diff(in_bearing(r, p.at), out_bearing(r, s.at));
            } else if (!ends && turnish(p) && turnish(s) && one_turn(r, p.at, p.angle, s.at, s.angle, &total)) {
                // (an exit or a merge only across a median)
                join = both_turns || (gap < MEDIAN_M && std::fabs(total) >= MEDIAN_DEG);
            }
            if (join) {
                Step mg = s;
                mg.type = "turn";
                mg.exit_ref.clear();
                mg.at = p.at;
                mg.angle = total;
                mg.mod = std::fabs(total) > 175 ? "uturn" : turn_mod(total);
                if (std::fabs(total) < 20) mg.mod = total >= 0 ? "slight_right" : "slight_left";
                mg.why = "two turns " + std::to_string(static_cast<int>(gap)) + " m apart: one";
                p = mg;
                continue;
            }
            if (!ends && gap < 5 && !both_turns) {
                // (a turn then a new name 0-5 m on: the turn onto that name - the
                // turn is not lost to a "continue")
                if (p.type == "turn" && s.type == "continue") {
                    s.type = p.type;
                    s.mod = p.mod;
                    s.angle = p.angle;
                    s.why = p.why + ", onto a new name 0-5 m on";
                }
                s.at = p.at;
                s.why += " (and the step 0-5 m before it)";
                p = s;
                continue;
            }
        }
        v.push_back(s);
    }
    out.swap(v);
    for (size_t i = 0; i < out.size(); i++)
        out[i].dist_m = i + 1 < out.size() ? r.cum_m[out[i + 1].at] - r.cum_m[out[i].at] : 0;
}

Result route_snapped(const RoadFile& f, const Endpoint& from, const Snap& s0, const Snap& s1, double to_lat, double to_lon,
                     const Limits& lim, const std::atomic<bool>* cancel, Route* out) {
    const auto t0 = std::chrono::steady_clock::now();
    if (!position_ok(to_lat, to_lon)) return Result::NO_DEST;
    // one time budget for both searches (a non-finite or absurd limit: a day)
    const double max_s = is_finite_value(lim.max_s) ? std::clamp(lim.max_s, 0.0, 86400.0) : 86400.0;
    const auto deadline = t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(max_s));
    std::vector<uint32_t> path;
    double cost = 0;
    uint64_t labels = 0;
    bool relaxed = false;
    Result res;
    {
        Search S(f, lim, cancel, deadline);
        S.left_hand = f.preamble().left_hand;
        res = run_search(S, from, s0, s1, &path, &cost);
        labels = S.labels();
    }
    if (res == Result::NO_PATH) {
        // rule R5 leaves no way: the ends in pockets closed off by restricted roads
        Search S(f, lim, cancel, deadline);
        S.left_hand = f.preamble().left_hand;
        S.relaxed = relaxed = true;
        res = run_search(S, from, s0, s1, &path, &cost);
        labels += S.labels();
    }
    if (res != Result::OK) return res;
    *out = Route{};
    Route& r = *out;
    r.left = f.preamble().left_hand;
    r.labels = labels;
    r.relaxed = relaxed;
    r.cost_s = cost;
    r.time_s = cost;
    r.to_lat = to_lat;
    r.to_lon = to_lon;
    r.start_gap_m = s0.distance_m;
    Builder B(f, r);
    B.edges = path;
    build_line(B, s0, s1, to_lat, to_lon);
    // cum_s holds the edges' times: spread the penalties over it in proportion
    if (!r.cum_s.empty() && r.cum_s.back() > 0) {
        const double k = cost / r.cum_s.back();
        if (k >= 1) for (double& t : r.cum_s) t *= k;
    }
    make_steps(B, s1, to_lat, to_lon);
    r.search_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return Result::OK;
}

Result route(const RoadFile& f, const Endpoint& from, double to_lat, double to_lon, const Limits& lim,
             const std::atomic<bool>* cancel, Route* out) {
    Snap s0, s1;
    if (!snap_start(f, from, lim.snap_start_m, &s0)) return Result::NO_START;
    if (!snap_dest(f, to_lat, to_lon, lim.snap_dest_m, &s1)) return Result::NO_DEST;
    return route_snapped(f, from, s0, s1, to_lat, to_lon, lim, cancel, out);
}

}  // namespace nav
