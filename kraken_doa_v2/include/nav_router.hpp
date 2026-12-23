#pragma once

// The router (docs/dev/navigation.md section 8, rules R1 - R14; the design,
// the tables and the measurements: docs/dev/nav-router.md): a route between
// two positions over one road file (roads_file.hpp), with its steps.
//
// Pure: no thread, no globals, no file written. route() runs on the caller's
// thread (nav_guide.cpp's route worker); a search is cancelled through the
// atomic flag it is given (seen within a few milliseconds). Every text in a
// route (names, refs, destinations) is the file's, third-party text, passed
// on as it is (rule R14).

#include "roads_file.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace nav {

// ---- the cost model (rule R4) -------------------------------------------------
// Time in seconds. The tables are in nav-router.md section 2.
struct CostModel {
    // the speed of a road, km/h: the class's speed, the smaller of it and a
    // tagged maxspeed, a link's own speed
    static double speed_kmh(const roads::Attr& a);
    // the time to drive a whole edge of length_cm (unpaved and ferry times a factor)
    static double edge_s(const roads::Attr& a, uint32_t length_cm);
    // a turn at a crossing by its angle (degrees, -180 .. 180, + = to the
    // right); left_hand: the file's driving side
    static double turn_s(double angle_deg, bool left_hand);
    // passing a node with these NodeFlag bits (signals, stop, give way, a mini-roundabout)
    static double node_s(int node_flags);
    static constexpr double UTURN_S = 90;          // a U-turn anywhere (also at the start: rule R3)
    static constexpr double UNPAVED_FACTOR = 2.0;
    static constexpr double FERRY_FACTOR = 1.2;
    static constexpr double MAX_KMH = 100;         // no road is faster (the search's heuristic needs it)
    static constexpr double BEARING_M = 15;        // the turn angle is measured 15 m either side of the node
};

// The direction of an edge at its start (from its `from` node towards the
// point BEARING_M along it) and at its end (from the point BEARING_M before
// its `to` node to that node), degrees from north 0 .. 360. An edge shorter
// than that: its far end. false for a bad edge. buf: a scratch vector.
bool edge_start_bearing(const roads::RoadFile& f, uint32_t e, std::vector<roads::Pos>* buf, double* deg);
bool edge_end_bearing(const roads::RoadFile& f, uint32_t e, std::vector<roads::Pos>* buf, double* deg);
// b - a in -180 .. 180 (+ = clockwise: a turn to the right)
double angle_diff(double a_deg, double b_deg);
// planar metres between two points (equirectangular at their middle; for
// bearings and short distances), and the bearing from a to b
double flat_m(double lat1, double lon1, double lat2, double lon2);
double bearing_deg(double lat1, double lon1, double lat2, double lon2);

// ---- the route ----------------------------------------------------------------
struct Step {
    std::string type, mod;     // rule R9's table
    uint32_t at = 0;           // index of its point on Route::lat / lon (the full line)
    double dist_m = 0;         // from this step to the next (0 for arrive)
    std::string name, ref, dest, exit_ref;
    int exit_n = 0;
    double angle = 0;          // for tests: the turn angle the step was made from
    std::string why;           // for tests: the reason it was made (never sent)
};

struct RoadAt {   // the road a stretch of the line lies on
    std::string name, ref;
    int limit = 0;            // maxspeed km/h, 0 unknown
};

struct Route {
    std::string region;        // the region's id (set by the caller)
    bool left = false;         // left-hand traffic (the file's flag)
    double dist_m = 0, time_s = 0, end_gap_m = 0;
    double start_gap_m = 0;    // from the start position to its road
    std::vector<double> lat, lon;      // the line, degrees: shape points, both ends cut at the road positions
    std::vector<double> cum_m;         // road distance from the start at each point
    std::vector<double> cum_s;         // time from the start at each point (the edges' times; penalties at their nodes)
    std::vector<uint32_t> seg_road;    // per segment (point i to i+1): index into roads
    std::vector<RoadAt> roads;
    std::vector<Step> steps;
    double to_lat = 0, to_lon = 0;     // the destination as asked
    // the search
    uint64_t labels = 0;               // labels made (states reached)
    double search_ms = 0;
    double cost_s = 0;                 // the search's cost (= time_s)
    bool relaxed = false;              // found by the second search (restricted roads allowed anywhere, at 10 x their time)
};

struct Endpoint {
    double lat = 0, lon = 0;
    bool heading_valid = false;
    double heading_deg = 0, speed_mps = 0;
};

enum class Result { OK, NO_START, NO_DEST, NO_PATH, TOO_LONG, CANCELLED, FAILED };
// rule R1 / R6 / R7's sentence for a result ("" for OK / CANCELLED)
const char* result_sentence(Result r);

struct Limits {
    uint32_t max_labels = 0;           // NAV_SEARCH_MAX_NODES
    double max_s = 0;                  // NAV_ROUTE_MAX_S: one budget for the strict and the relaxed search together
    double snap_start_m = 0, snap_dest_m = 0;
};
Limits default_limits();   // from config.hpp

// The ends on the road (rule R2). The start: the nearest road position within
// snap_start_m; with a heading (finite, and speed over 2 m/s) a road within 15 m
// of the nearest whose direction there is within 60 degrees of the heading wins
// (a dual carriageway's other side). The destination: the nearest within
// snap_dest_m that is not a motorway / trunk road, their links or a ferry,
// unless no other is found. Either: a road in a tunnel only when no road in
// the open lies within 20 m more (the heading never picks a tunnel's road over
// one in the open). false for a position that is not finite or outside
// +-90 / +-180.
bool snap_start(const roads::RoadFile& f, const Endpoint& from, double radius_m, roads::Snap* out);
bool snap_dest(const roads::RoadFile& f, double lat, double lon, double radius_m, roads::Snap* out);

// One route over one file. cancel may be null. On OK *out is complete but
// for region (the caller's). A start position that is not usable (not finite,
// outside +-90 / +-180) is NO_START, such a destination NO_DEST.
Result route(const roads::RoadFile& f, const Endpoint& from, double to_lat, double to_lon, const Limits& lim,
             const std::atomic<bool>* cancel, Route* out);
// The same from ends already snapped (route() snaps, then calls this).
Result route_snapped(const roads::RoadFile& f, const Endpoint& from, const roads::Snap& s0, const roads::Snap& s1,
                     double to_lat, double to_lon, const Limits& lim, const std::atomic<bool>* cancel, Route* out);

// Rule R1 over several files: the one where both ends snap with the smallest
// sum of the two distances. -1 with *r = NO_START / NO_DEST. The snaps of the
// chosen file are returned.
int choose_region(const std::vector<const roads::RoadFile*>& files, const Endpoint& from, double to_lat, double to_lon,
                  const Limits& lim, roads::Snap* s0, roads::Snap* s1, Result* r);

}  // namespace nav
