#include "rdf_mapper.hpp"

#include "array_cal.hpp"
#include "bearing_history.hpp"
#include "channel_manager.hpp"
#include "decimator_manager.hpp"
#include "doa_logger.hpp"
#include "globals.hpp"
#include "networking/gpsd_client.hpp"
#include "rdf_engine.hpp"
#include "signal_processing/music_processor.hpp"
#include "station_info.hpp"
#include "talker_doa.hpp"
#include "utils/fs_compat.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"
#include "vfo_level.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace rdfmap {

namespace {

const char* const SESSION_FILE = "rdf_session.bin";
constexpr double BASE_SIGMA_DEG = 2.0;     // MUSIC / site multipath spread of one frame
constexpr int LOBE_BINS = 720;             // display lobe: 0.5 deg bins (a MUSIC peak is a few degrees wide)
constexpr size_t MAX_LINES = 150;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

double wrap360(double a) {
    a = std::fmod(a, 360.0);
    return a < 0 ? a + 360 : a;
}

std::string b64(const uint8_t* d, size_t n) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (d[i] << 16) | ((i + 1 < n ? d[i + 1] : 0) << 8) | (i + 2 < n ? d[i + 2] : 0);
        o += T[(v >> 18) & 63];
        o += T[(v >> 12) & 63];
        o += i + 1 < n ? T[(v >> 6) & 63] : '=';
        o += i + 2 < n ? T[v & 63] : '=';
    }
    return o;
}

// A map / solver of its own: a VFO's whole signal (tid "") or one talker on
// it (tid = its ID, talker_doa.hpp)
struct Key {
    int vfo = -1;
    std::string tid;
    bool operator<(const Key& o) const { return vfo != o.vfo ? vfo < o.vfo : tid < o.tid; }
};

std::string num(double v, int prec) {
    if (!is_finite_value(v)) return "null";
    char b[40];
    snprintf(b, sizeof b, "%.*f", prec, v);
    return b;
}

// --- the station's track ----------------------------------------------------
struct Fix {
    int64_t t;          // when it was valid (local clock)
    double lat, lon, hdg, spd;
    bool hvalid, compass, fixed;   // fixed = static location (the POSITION is fixed; its heading typed too)
    bool manual = false;           // a GPS station's typed heading (GPS_HEADING:): position live, heading typed
    // every heading source then (the bearing history keeps them all: the
    // bearing frames), whichever one hdg is: the GPS course, the compass
    bool gps = false, cmp = false;
    double gps_hdg = 0, cmp_hdg = 0;
    double gps_yaw = 0;            // (fix_at: the GPS course's turn rate)
};

// 📏 the received level (the page's range from signal strength, kraken_doa.html
// "📏 RANGE"): a VFO's from vfo_level.cpp (every VFO, every mode); a talker
// takes the VFO's moments that lie inside its own transmission
using Lvl = vlvl::Level;

// --- shared state (mu) --------------------------------------------------------
struct Shared {
    std::mutex mu;
    // station
    bool have_fix = false;
    Fix last{};
    std::string state = "starting";       // why frames are (not) used
    // per VFO / talker display + gate + estimate snapshot
    struct V {
        double mhz = 0;
        std::string lobe;                  // b64 of LOBE_BINS u8, "" = none
        double peak = NAN;                 // compass deg
        float conf = 0;
        int64_t lobe_t = 0;
        bool held = false;                 // the lobe's heading is not current (stopped, GPS course)
        int frames = 0;                    // in the open window
        double gate_m = 0, moved_m = 0;    // distance mode (0 in time mode)
        double gate_s = 0, wait_s = NAN;   // time mode: the period, until the open window's period ends (NAN: none)
        int late = 0;                      // time mode: frames that came after their period was closed
        int records = 0;
        rdf::Estimate est;
        std::string grid;                  // the last {"rdf_grid":..}
        uint64_t grid_ver = 0, sent_ver = 0;
        // talkers (tid != ""): talker_doa.hpp's view; lobe / peak = its latest
        // transmission (held = rotated with an old heading, not current)
        std::string label;
        bool label_private = false;        // tdoa::TalkerInfo::label_private
        bool active = false;
        bool packet = false;               // a packet talker (aircraft, ship): no heat map
        std::string plugin;                // the decoder that names it (adsb, ais...)
        int tx = 0, tframes = 0, tx_frames = 0;
        int64_t last_ms = 0, tx_end_ms = 0;
        float doa = -1;
        struct H { int64_t t; double peak; float doa, conf; int frames; };
        std::vector<H> hist;
        tdoa::PacketStats pk;              // a VFO's (tid ""): its decoder's packets
        // a spatial talker (TalkerInfo::spatial - a TV signal's path, an LTE
        // cell): delay, power vs the strongest, above the floor, reference
        bool sp = false, sp_ref = false;
        double sp_us = 0, sp_db = 0, sp_snr = 0;
        double dur_s = 0, air_s = 0;       // transmissions: the latest one's length, all together
        Lvl lvl;                           // 📏 the received level
    };
    std::map<Key, V> v;
    bool full = true;
    // talkers in the status: all of them every TALKERS_FULL_EVERY-th push (or
    // after request_full), else only those heard recently - an ISM receiver
    // keeps hundreds of devices for 24 h, sending them all twice a second
    // was a few hundred kB/s per page
    bool talkers_full = true;
    unsigned pushes = 0;
};
constexpr unsigned TALKERS_FULL_EVERY = 5;        // 2.5 s at the 2 Hz push
constexpr int64_t TALKERS_RECENT_MS = 10000;      // heard within this: in every push
Shared& SH() {
    static Shared* s = new Shared;   // never destroyed: threads may run while the process exits
    return *s;
}

std::atomic<bool> g_enabled{true};
std::atomic<double> g_range_km{10.0};
// the record gate - the DoA recording's settings (LOG_GATE:, LOG_GATE_M:,
// LOG_INTERVAL: the period): ver counts the changes - the sampler
// reconfigures every map's gate when it moves (none is made under two rules)
std::mutex g_gate_mu;
bool g_gate_time = false;
double g_gate_m = 0, g_gate_s = 1;
unsigned g_gate_ver = 1;
rdf::GateCfg gate_cfg(unsigned* ver = nullptr) {
    std::lock_guard<std::mutex> lk(g_gate_mu);
    rdf::GateCfg c;
    c.mode = g_gate_time ? rdf::GateMode::TIME : rdf::GateMode::DISTANCE;
    c.fixed_gate_m = g_gate_m;
    c.period_s = g_gate_s;
    c.min_frames = g_gate_s < 0.5 ? 1 : 2;   // (a period under 0.5 s: 10 Hz frames give 1-4)
    if (ver) *ver = g_gate_ver;
    return c;
}
// why the gate in use is TIME whatever g_gate_time says (the sampler's, each
// pass): the station's heading is FIXED - a static location's or a GPS
// station's typed one - or the station has NO POSITION (none set, no fix):
// distance is the choice of a station whose heading comes from the GPS course
// or a compass. The status' gate.eff / gate.why
enum : int { WHY_NONE = 0, WHY_FIXED = 1, WHY_NOPOS = 2 };
std::atomic<int> g_gate_why{WHY_NONE};
std::atomic<bool> g_stop{false};

// talker IDs of plugins' spatial talkers (TalkerInfo::spatial) seen in this
// run: their IDs are the plugin's own numbering, not stable across restarts -
// their heat maps aren't saved
std::mutex vol_mu;
std::set<std::string> vol_tids;
void volatile_tid(const std::string& tid) {
    std::lock_guard<std::mutex> lk(vol_mu);
    if (vol_tids.size() < 10000) vol_tids.insert(tid);
}
bool is_volatile_tid(const std::string& tid) {
    std::lock_guard<std::mutex> lk(vol_mu);
    return vol_tids.count(tid) != 0;
}

// --- the engine's work queue ------------------------------------------------
struct Job {
    enum Kind { RECORD, RESET, RANGE, HELLO, REMOVE, SANDBOX_ON, SANDBOX_OFF } kind;
    Key key;
    double freq = 0;
    rdf::Record rec{};
};
std::mutex q_mu;
std::condition_variable q_cv;
std::deque<Job> q;
void push(Job j) {
    {
        std::lock_guard<std::mutex> lk(q_mu);
        if (q.size() > 2000) q.pop_front();
        q.push_back(std::move(j));
    }
    q_cv.notify_one();
}

std::thread sampler_thr, engine_thr;

// RDF_RESET (uWS thread) -> the sampler: the maps it clears (all: vfo -1 / a
// VFO and its talkers: tid "" / one talker) also start their open record
// windows over, and frames from before it (a talker's come up to
// tdoa::FRAME_WAIT_S late) are left out of them. The sampler queues the
// engine's RESET jobs itself, after any record it made before - no record of
// frames from before a Reset reaches a map it cleared
struct ResetReq { int vfo; std::string tid; std::vector<Key> keys; int64_t t_ms; };
std::mutex g_reset_mu;
std::vector<ResetReq> g_resets;

// --- sampler -------------------------------------------------------------------
struct SVfo {
    rdf::Gate gate{rdf::GateCfg{}};
    unsigned gate_ver = 0;   // the gate settings + mode in use its gate was configured at (sampler: ever)
    int64_t last_stamp = 0;
    double freq = 0;
    Lvl lvl;                 // a talker's (a VFO's comes from vfo_level)
    uint64_t lvl_seq = 0;    // a VFO's: the vfo_level moment last taken for its talkers
    std::deque<vlvl::Moment> lvl_wait;   // a VFO's: its moments until the decoder says whose they are
    // a GPS station's typed heading: its frames wait here until a GPS fix at or
    // after their time says whether the station stood then (ManualMotion) -
    // then they go to the gate, or nowhere (a moving stretch). Without the wait
    // a frame taken in the second before the GPS reported the speed could be in
    // a record already (t_manual: 51 of 6500 records in 60 scenes)
    struct Held { int64_t tq; double lat, lon, R; float conf; rdf::Lobe p; };
    std::deque<Held> held;
};

// 📏 a VFO moment goes to the talker whose transmission holds its stream
// position +- LVL_GUARD_S (the spans' edge precision, as TalkerDoa's frames,
// + the FFT frame vs the decimated stream: a few 6.8 ms packets apart, the
// decimator's delay), once an open span has been reported LVL_SETTLE_S past
// it (P25 / DMR / NXDN name their radio every 320-360 ms superframe); not
// decided in FRAME_WAIT_S: dropped
constexpr double LVL_GUARD_S = 0.15;
constexpr double LVL_SETTLE_S = 0.5;
constexpr int64_t LVL_WAIT_MS = static_cast<int64_t>(tdoa::FRAME_WAIT_S * 1000);

// time mode: how late a frame may reach the gate after its own time (stamp -
// FRAME_LAG) - a window is closed only once none of its period can still come.
// A VFO's frame is taken by the next 10 Hz tick after MUSIC publishes it; a
// talker's waits in TalkerDoa until its span is named (tdoa::FRAME_WAIT_S)
static_assert(GATE_LATE_TALKER_S >= tdoa::FRAME_WAIT_S + 0.5, "a talker's frames wait up to FRAME_WAIT_S");
int64_t late_ms(const Key& k) {
    return static_cast<int64_t>((k.tid.empty() ? GATE_LATE_VFO_S : GATE_LATE_TALKER_S) * 1000);
}
constexpr int64_t frame_lag_ms() { return static_cast<int64_t>(FRAME_LAG_S * 1000); }

// position / heading at time t from the track (false: no usable fix then)
bool fix_at(const std::deque<Fix>& tr, int64_t t, Fix* out, double* yaw_dps) {
    if (tr.empty()) return false;
    if (tr.back().fixed) {
        *out = tr.back();
        *yaw_dps = 0;
        return true;
    }
    if (t > tr.back().t + 1500 || t < tr.front().t - 1000) return false;
    size_t i = 0;
    while (i + 1 < tr.size() && tr[i + 1].t <= t) i++;
    const Fix& a = tr[i];
    const Fix& b = i + 1 < tr.size() ? tr[i + 1] : tr[i];
    const double f = b.t > a.t ? std::clamp(static_cast<double>(t - a.t) / (b.t - a.t), 0.0, 1.0) : 0.0;
    *out = a;
    out->t = t;
    out->lat = a.lat + f * (b.lat - a.lat);
    out->lon = a.lon + f * (b.lon - a.lon);
    out->spd = a.spd + f * (b.spd - a.spd);
    out->hdg = wrap360(a.hdg + f * std::remainder(b.hdg - a.hdg, 360.0));
    out->hvalid = a.hvalid && b.hvalid;
    out->gps = a.gps && b.gps;
    out->cmp = a.cmp && b.cmp;
    out->gps_hdg = wrap360(a.gps_hdg + f * std::remainder(b.gps_hdg - a.gps_hdg, 360.0));
    out->cmp_hdg = wrap360(a.cmp_hdg + f * std::remainder(b.cmp_hdg - a.cmp_hdg, 360.0));
    // turn rate over the second around t
    const Fix* p0 = &tr.front();
    const Fix* p1 = &tr.back();
    for (const auto& x : tr) {
        if (x.t <= t - 500) p0 = &x;
        if (x.t >= t + 500) { p1 = &x; break; }
    }
    *yaw_dps = p1->t > p0->t ? std::fabs(std::remainder(p1->hdg - p0->hdg, 360.0)) / ((p1->t - p0->t) / 1000.0) : 0;
    // a typed heading is not interpolated (a change is a step, not a turn: the
    // open windows start over at it - sampler) and does not turn
    if (a.manual || b.manual) out->hdg = a.hdg;
    if (out->manual) *yaw_dps = 0;
    out->gps_yaw = p1->t > p0->t ? std::fabs(std::remainder(p1->gps_hdg - p0->gps_hdg, 360.0)) / ((p1->t - p0->t) / 1000.0) : 0;
    return true;
}

// the live lobe for the map, drawn like the MUSIC DoA plot (PolarPlot): the
// pseudospectrum LINEAR, min..max -> 0..255, in the north frame, 0.5 deg bins
std::string display_lobe(const std::vector<float>& spec, double res, double hdg, double* peak) {
    float mx = 0, mn = spec.empty() ? 0 : spec[0];
    int im = 0;
    for (size_t i = 0; i < spec.size(); i++) {
        if (spec[i] > mx) { mx = spec[i]; im = static_cast<int>(i); }
        mn = std::min(mn, spec[i]);
    }
    if (!(mx > mn)) return "";
    uint8_t u[LOBE_BINS];
    const int n = static_cast<int>(spec.size());
    for (int k = 0; k < LOBE_BINS; k++) {
        const double tau = k * 360.0 / LOBE_BINS;
        const double x = wrap360(hdg - tau) / res;
        int i0 = static_cast<int>(x);
        const double f = x - i0;
        i0 %= n;
        const double v = (spec[i0] * (1 - f) + spec[(i0 + 1) % n] * f - mn) / (mx - mn);
        u[k] = static_cast<uint8_t>(std::lround(255 * std::clamp(v, 0.0, 1.0)));
    }
    // sub-bin peak (parabola) in the array frame -> compass
    const double a = spec[(im + n - 1) % n], b = spec[im], c = spec[(im + 1) % n];
    const double den = a - 2 * b + c;
    const double d = den < 0 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
    *peak = wrap360(hdg - (im + d) * res);
    return b64(u, LOBE_BINS);
}

void sampler() {
    std::deque<Fix> track;
    std::map<Key, SVfo> vs;
    // a talker's latest transmission turned to north (heading at its last
    // frame): kept while the track no longer reaches back that far
    struct TLobe { int64_t t = -1; std::string lobe; double peak = NAN; bool held = false; std::map<int64_t, double> hist; };
    std::map<Key, TLobe> tlobes;
    int64_t last_fix_stamp = -1;
    double last_lat = 0, last_lon = 0, last_hdg = -1, last_gps_h = -1, last_cmp_h = -1;
    // the station as the gates last saw it - its kind (static location / GPS
    // with a typed heading / GPS with the course or a compass / no position), a static
    // location's position and heading, a typed heading's value. One rule: any
    // change (typed, dragged on the map, "Set station here", another page, a
    // source switch, a typed heading set / changed / cleared) starts every open
    // window over and leaves the frames from before it out (restart_ms) - no
    // record holds frames of both sides (the records taken stay: a second
    // view). A change of the kind also changes the mode in use (a fixed
    // station's is time): each gate is reconfigured then (follow, ever)
    bool st_fixed = false, st_hv = false, st_nopos = true;
    double st_lat = NAN, st_lon = NAN, st_hdg = NAN;
    double st_typed = NAN;
    int64_t restart_ms = INT64_MIN;
    // the GPS's speed: when a typed heading's station moves (rdf_mapper.hpp
    // ManualMotion; fed every GPS fix, used for typed-heading frames)
    ManualMotion motion;
    // the latest Reset of everything / per VFO (with its talkers) / per talker:
    // a map's frames older than its latest one are left out
    int64_t reset_all_ms = INT64_MIN;
    std::map<int, int64_t> reset_vfo_ms;
    std::map<Key, int64_t> reset_key_ms;
    auto reset_from = [&](const Key& k) {
        int64_t r = std::max(reset_all_ms, restart_ms);
        if (auto it = reset_vfo_ms.find(k.vfo); it != reset_vfo_ms.end()) r = std::max(r, it->second);
        if (auto it = reset_key_ms.find(k); it != reset_key_ms.end()) r = std::max(r, it->second);
        return r;
    };
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const int64_t t = now_ms();
        {
            std::vector<ResetReq> rq;
            {
                std::lock_guard<std::mutex> lk(g_reset_mu);
                rq.swap(g_resets);
            }
            for (const auto& r : rq) {
                if (r.vfo < 0) reset_all_ms = std::max(reset_all_ms, r.t_ms);
                else if (r.tid.empty()) reset_vfo_ms[r.vfo] = std::max(reset_vfo_ms[r.vfo], r.t_ms);
                else if (reset_key_ms.size() < 10000) reset_key_ms[Key{r.vfo, r.tid}] = r.t_ms;
                for (auto& [k, s] : vs)
                    if (r.vfo < 0 || (k.vfo == r.vfo && (r.tid.empty() || k.tid == r.tid))) s.gate.reset();
                for (const auto& k : r.keys) push({Job::RESET, k, 0, {}});
            }
        }
        // the track
        StationLocation sl = station_info.resolve();
        const bool fixed = sl.source == LocationSource::STATIC;
        const bool has = !(sl.lat == 0.0 && sl.lon == 0.0) && is_finite_value(sl.lat) && is_finite_value(sl.lon);
        if (has) {
            // every heading source (a GPS with a compass: both, whichever one the station uses)
            bool gps_v = false, cmp_v = false;
            double gps_h = 0, cmp_h = 0;
            if (sl.source == LocationSource::GPS) {
                const GpsFix gf = gps_client.get();
                gps_v = gf.track_valid;
                gps_h = gf.track;
                cmp_v = gf.has_compass;
                cmp_h = gf.compass_heading;
            }
            const bool new_fix = sl.timestamp_ms != last_fix_stamp || sl.lat != last_lat || sl.lon != last_lon;
            const bool fresh = fixed || new_fix || sl.heading != last_hdg || gps_h != last_gps_h || cmp_h != last_cmp_h;
            last_gps_h = gps_h;
            last_cmp_h = cmp_h;
            if (fresh) {
                last_fix_stamp = sl.timestamp_ms;
                last_lat = sl.lat;
                last_lon = sl.lon;
                last_hdg = sl.heading;
                Fix f{fixed ? t : t - static_cast<int64_t>(FIX_LATENCY_S * 1000), sl.lat, sl.lon, sl.heading, sl.speed,
                      sl.heading_valid, sl.from_compass, fixed};
                f.gps = gps_v;
                f.gps_hdg = gps_h;
                f.cmp = cmp_v;
                f.cmp_hdg = cmp_h;
                f.manual = sl.manual_heading;
                if (fixed) track.clear();
                track.push_back(f);
                // the GPS's speed, each new fix: a typed heading's station that starts
                // to move - every open window starts over (its frames since the fix
                // before are left out: ManualMotion::excluded)
                if (sl.source == LocationSource::GPS && new_fix && motion.fix(f.t, sl.speed) && sl.manual_heading)
                    for (auto& [k, s] : vs) s.gate.reset();
            }
        }
        // (60 s: a packet talker's bearing may come from samples ~30 s old - TalkerInfo::spec_t_ms)
        while (!track.empty() && t - track.front().t > 60000) track.pop_front();
        const bool fix_ok = has && !track.empty() && (fixed || t - track.back().t < 3000);
        // the record gate in use: the stored settings, but TIME (with the stored
        // period) while the station's heading is fixed - a static location or a
        // GPS station's typed heading - or it has no position; min_frames 1 for a
        // period under 0.5 s (a change: each map's gate is reconfigured in follow - ever)
        const bool fixed_station = fixed || sl.manual_heading;
        const bool no_pos = !fix_ok;
        if (g_gate_why.exchange(fixed_station ? WHY_FIXED : no_pos ? WHY_NOPOS : WHY_NONE) != (fixed_station ? WHY_FIXED : no_pos ? WHY_NOPOS : WHY_NONE))
            bhist::gate_changed();   // (the brg_hist status' gate.eff / why)
        unsigned gver = 0;
        rdf::GateCfg gcfg = gate_cfg(&gver);
        if (fixed_station || no_pos) gcfg.mode = rdf::GateMode::TIME;
        const unsigned ever = gver * 2 + (fixed_station || no_pos ? 1 : 0);
        const bool time_gate = gcfg.mode == rdf::GateMode::TIME;
        auto moved = [](double a, double b) { return !(a == b || (std::isnan(a) && std::isnan(b))); };
        const double typed = sl.manual_heading ? sl.heading : NAN;
        if (fixed != st_fixed || no_pos != st_nopos || moved(typed, st_typed) ||
            (fixed && (moved(sl.lat, st_lat) || moved(sl.lon, st_lon) || sl.heading_valid != st_hv ||
                       (sl.heading_valid && moved(sl.heading, st_hdg))))) {
            for (auto& [k, s] : vs) s.gate.reset();
            restart_ms = t;
            st_fixed = fixed;
            st_nopos = no_pos;
            st_lat = sl.lat;
            st_lon = sl.lon;
            st_hdg = sl.heading;
            st_hv = sl.heading_valid;
            st_typed = typed;
        }

        // why frames are (not) used now
        const bool coherent = !multi_tuner_mode();
        // ✈ array calibration from aircraft (array_cal.hpp): needs the array
        // standing still with a known heading (static location, or GPS with a
        // compass) - the station height from a 3D GPS fix, else sea level
        const bool cal_on = array_cal::collecting();
        const char* cal_state = "ok";
        double st_alt = 0;
        if (!coherent) cal_state = "not_coherent";
        else if (!doa_enabled.load()) cal_state = "doa_off";
        else if (!has) cal_state = "no_station";
        else if (!fixed && !sl.from_compass && !sl.manual_heading) cal_state = "no_heading";
        else if (!fixed && sl.speed > 1.0) cal_state = "moving";
        else if (doa_is_calibrating()) cal_state = "calibrating";
        if (cal_on && sl.source == LocationSource::GPS) {
            const GpsFix gf = gps_client.get();
            if (gf.mode >= 3 && is_finite_value(gf.alt)) st_alt = gf.alt;
        }
        bool cal_noted = false;
        std::string state;
        if (!coherent) state = "not_coherent";
        else if (!doa_enabled.load()) state = "doa_off";
        else if (!fix_ok) state = "no_fix";
        else if (doa_is_calibrating()) state = "calibrating";
        else state = "ok";
        // a typed heading's station moving: nothing goes into a map (also said
        // without frames - the station's state)
        std::string frame_state0 = state == "ok" && sl.manual_heading && motion.moving ? "manual_moving" : state;

        // the VFOs and their talkers
        std::set<Key> seen;
        struct Disp {
            Key k;
            double mhz = 0;
            bool frame = false;            // a new frame: lobe / peak / conf / held are fresh
            std::string lobe;
            double peak = NAN;
            float conf = 0;
            bool held = false;
            int frames = 0;
            double gate = 0, moved = 0;
            double gate_s = 0, wait_s = NAN;   // time mode: the period, until the open window's period ends
            int late = 0;
            bool talker = false;
            tdoa::TalkerInfo ti;
            std::vector<Shared::V::H> hist;
            tdoa::PacketStats pk;          // a VFO's: what became of its decoder's packets
            Lvl lvl;
        };
        std::vector<Disp> disp;
        std::map<Key, rdf::Estimate> ests;
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            for (const auto& [k, v] : SH().v) ests[k] = v.est;
        }
        std::string frame_state = frame_state0;
        // the vehicle when a frame's samples were taken (false: no usable heading then)
        // (stamp: a frame's - its samples FRAME_LAG_S before it; samples = true:
        // stamp is the samples' own time already - a late packet talker's spec_t_ms / hist rows)
        auto fix_for = [&](int64_t stamp, Fix* f, double* yaw, bool samples = false) {
            const int64_t tq = samples ? stamp : stamp - static_cast<int64_t>(FRAME_LAG_S * 1000);
            return fix_ok && fix_at(track, tq, f, yaw) && f->hvalid;
        };
        // one MUSIC frame of a VFO or talker: its live lobe + the gate of its heat map
        auto feed = [&](const Key& k, SVfo& s, const std::vector<float>& spec, double res, float conf, int64_t stamp,
                        Disp* d) {
            const int n = static_cast<int>(spec.size());
            Fix f;
            double yaw = 0;
            if (k.tid.empty()) {
                // every VFO frame into the bearing history, with or without a fix (bearing_history.hpp)
                Fix bfix{};
                double byaw = 0;
                const bool pos = fix_ok && fix_at(track, stamp - static_cast<int64_t>(FRAME_LAG_S * 1000), &bfix, &byaw);
                bhist::Frame bf;
                bf.vfo = k.vfo;
                bf.freq_hz = s.freq;
                bf.t_ms = stamp - static_cast<int64_t>(FRAME_LAG_S * 1000);
                bf.spec = spec.data();
                bf.n = n;
                bf.res_deg = res;
                bf.conf = conf;
                bf.pos = pos;
                bf.lat = bfix.lat;
                bf.lon = bfix.lon;
                bf.heading = pos && bfix.hvalid;
                bf.hdg = bfix.hdg;
                bf.spd = bfix.spd;
                bf.yaw_dps = byaw;
                bf.compass = bfix.compass;
                bf.fixed = bfix.fixed;
                bf.manual = bfix.manual;
                bf.manual_ok = bfix.manual && !motion.excluded(bf.t_ms);
                // every source of that moment (the bearing frames)
                bf.gps = pos && bfix.gps;
                bf.gps_hdg = bfix.gps_hdg;
                bf.gps_ok = bf.gps && bfix.spd >= MIN_SPEED_MPS && bfix.gps_yaw <= YAW_LIMIT_GPS_DPS;
                bf.cmp = pos && bfix.cmp;
                bf.cmp_hdg = bfix.cmp_hdg;
                bf.fix = pos && (bfix.fixed || bfix.manual) && bfix.hvalid;
                bf.fix_hdg = bfix.hdg;
                bhist::frame(bf);
            }
            if (!fix_for(stamp, &f, &yaw)) {
                if (state == "ok") frame_state = fix_ok ? "no_heading" : "no_fix";
                return;
            }
            d->frame = true;
            d->conf = conf;
            d->lobe = display_lobe(spec, res, f.hdg, &d->peak);
            const bool gps_course = !f.compass && !f.fixed && !f.manual;
            const int64_t tq = stamp - static_cast<int64_t>(FRAME_LAG_S * 1000);
            // (a typed heading while the station moves: not current - drawn dashed)
            const bool moving = f.manual && motion.excluded(tq);
            d->held = (gps_course && f.spd < MIN_SPEED_MPS) || moving;
            // usable for the heat map?
            std::string why;
            if (state != "ok") why = state;
            else if (!g_enabled.load()) why = "off";
            else if (moving) why = "manual_moving";
            else if (gps_course && f.spd < MIN_SPEED_MPS) why = "slow";
            else if (yaw > (gps_course ? YAW_LIMIT_GPS_DPS : YAW_LIMIT_COMPASS_DPS)) why = "turning";
            if (why.empty()) {
                // (a static location's or a GPS station's typed heading: 4 deg, as the log replay's)
                const double hs = f.compass || f.fixed || f.manual ? 4.0 : 1.5 + 8.0 / std::max(f.spd, MIN_SPEED_MPS);
                rdf::Lobe p;
                if (rdf::north_lobe(spec.data(), n, res, f.hdg, std::hypot(BASE_SIGMA_DEG, hs), &p)) {
                    const rdf::Estimate& e = ests[k];
                    const double R = e.valid && e.mode_mass > 0.5 ? rdf::distance_m(f.lat, f.lon, e.lat, e.lon) : 0;
                    rdf::Record r;
                    if (tq < reset_from(k)) {
                    } else if (f.manual && !motion.known(tq)) {
                        if (s.held.size() < 2000) s.held.push_back({tq, f.lat, f.lon, R, conf, p});
                    } else if (s.gate.add(tq, f.lat, f.lon, p, conf, R, &r)) {
                        push({Job::RECORD, k, s.freq, r});
                    }
                }
            } else if (why != "off") {
                frame_state = why;
            }
        };
        // a map's gate for the status: distance mode the distance (gate / moved), time
        // mode the period and the seconds until its open window's period ends (0 /
        // null the other way - a page from before then shows no "next in N m"). The
        // record comes then with the next frame, or GATE_LATE_* later by the poll
        // when no frame comes
        auto gate_disp = [&](const SVfo& s, Disp* d) {
            d->frames = s.gate.frames();
            if (!time_gate) {
                d->gate = s.gate.gate_m();
                d->moved = s.gate.moved_m();
                return;
            }
            d->gate_s = gcfg.period_s;
            d->late = s.gate.late();
            if (s.gate.open())
                d->wait_s = std::max<double>(0.0, static_cast<double>(s.gate.end_ms() - (t - frame_lag_ms())) / 1000.0);
        };
        // a VFO / talker key on this frequency: a new one says hello, a retuned one starts over
        auto follow = [&](const Key& k, double freq) -> SVfo& {
            seen.insert(k);
            SVfo& s = vs[k];
            if (s.gate_ver != ever) {   // the gate's settings or the mode in use changed: its open window starts over
                s.gate.configure(gcfg);
                s.gate_ver = ever;
                s.held.clear();
            }
            if (s.freq == 0 || std::fabs(freq - s.freq) > RETUNE_RESET_HZ) {
                const bool first = s.freq == 0;
                s.freq = freq;
                s.gate.reset();
                s.held.clear();
                s.lvl = Lvl{};
                s.lvl_wait.clear();
                push({first ? Job::HELLO : Job::RESET, k, freq, {}});
            }
            return s;
        };
        // a typed heading's frames that waited for the fix after them (SVfo::held):
        // now known standing - the gate; in a moving stretch, without a fix, after
        // a Reset / heading change or with Collect off - nowhere
        for (auto& [k, s] : vs) {
            while (!s.held.empty() && (motion.known(s.held.front().tq) || !fix_ok)) {
                const SVfo::Held hf = std::move(s.held.front());
                s.held.pop_front();
                if (!fix_ok || !g_enabled.load() || state != "ok" || hf.tq < reset_from(k) || motion.excluded(hf.tq)) continue;
                rdf::Record r;
                if (s.gate.add(hf.tq, hf.lat, hf.lon, hf.p, hf.conf, hf.R, &r)) push({Job::RECORD, k, s.freq, r});
            }
        }
        if (coherent && doa_enabled.load()) {
            const double centre = ChannelManager::get_frequency(active_channel.load());
            for (const auto& dec : decimator_manager.getAllDecimators()) {
                if (!dec || !dec->music_processor || dec->being_deleted.load()) continue;
                auto& mp = *dec->music_processor;
                if (!mp.isEnabled()) continue;
                const int id = dec->id;
                const double freq = centre + dec->frequency_offset_hz;
                const Key vk{id, ""};
                SVfo& s = follow(vk, freq);
                // the VFO's own (latest published) frame
                Disp d;
                d.k = vk;
                d.mhz = freq / 1e6;
                const int64_t stamp = mp.getResultStampMs();
                // (not a noise-source frame: the Debug switch's, for the page only)
                if (!mp.isResultStale() && !mp.isResultNoise() && stamp != 0 && stamp != s.last_stamp) {
                    s.last_stamp = stamp;
                    auto spec_d = mp.getPseudospectrum();
                    const int n = mp.getNumAngles();
                    const double res = mp.getAngularResolution();
                    if (static_cast<int>(spec_d.size()) == n && n >= 8 && res > 0) {
                        std::vector<float> spec(n);
                        for (int i = 0; i < n; i++) spec[i] = static_cast<float>(std::fabs(spec_d(i)));
                        feed(vk, s, spec, res, mp.getPeakAngleWithConfidence().second, stamp, &d);
                    }
                }
                gate_disp(s, &d);
                // 📏 its level (vfo_level.cpp); a moment counted since the last tick
                // waits for its talker (below)
                vlvl::Level vl;
                if (vlvl::level(id, &vl)) d.lvl = vl;
                vlvl::Moment mo;
                const int64_t lvl_t = vlvl::now_ms();
                if (vlvl::moment(id, &mo) && mo.seq != s.lvl_seq) {
                    s.lvl_seq = mo.seq;
                    s.lvl_wait.push_back(mo);
                }
                while (!s.lvl_wait.empty() && lvl_t - s.lvl_wait.front().t > LVL_WAIT_MS) s.lvl_wait.pop_front();
                disp.push_back(std::move(d));
                const size_t vfo_disp = disp.size() - 1;

                // the array the steering uses (for the calibration: what it fits / matches)
                if (!cal_noted) {
                    cal_noted = true;
                    std::vector<double> px, py, pz;
                    if (mp.nominalPositions(&px, &py, &pz))
                        array_cal::note_array(static_cast<int>(px.size()), px.data(), py.data(), pz.data());
                    else {
                        array_cal::note_array(0, nullptr, nullptr, nullptr);
                        if (std::strcmp(cal_state, "ok") == 0) cal_state = "ula";
                    }
                }

                // a talker (talker_doa.hpp; also a plugin's spatial talker): its
                // own frames feed its own heat map, its latest bearing is its lobe
                auto talker_frames = [&](const std::vector<tdoa::TalkerFrame>& tframes) {
                    for (const auto& f : tframes) {
                        if (static_cast<int>(f.spec.size()) < 8 || !(f.res > 0)) continue;
                        const Key tk{id, f.id};
                        Disp scratch;
                        feed(tk, follow(tk, freq), f.spec, f.res, f.conf, f.stamp_ms, &scratch);
                    }
                };
                auto add_talker = [&](tdoa::TalkerInfo&& ti) {
                    const Key tk{id, ti.id};
                    SVfo& ts = follow(tk, freq);
                    Disp td_;
                    td_.k = tk;
                    td_.mhz = freq / 1e6;
                    td_.talker = true;
                    gate_disp(ts, &td_);
                    td_.lvl = ts.lvl;
                    // the latest transmission's lobe, north frame (heading at its last
                    // frame); a packet talker's (aircraft) = its bearing of the last
                    // packets, recomputed about once a second
                    TLobe& L = tlobes[tk];
                    const int64_t lt = ti.packet ? ti.spec_ms : ti.tx_end_ms;
                    // a packet talker's lobe is kept 60 s / 15 averaging times after its last
                    // packet - as long as the talker itself when its plugin set a keep time
                    // (kp::Talker::keep_s: ISM devices, picked in the DF list hours later)
                    const bool kept = ti.keep_s > 0;
                    const int64_t keep_ms = std::max<int64_t>(60000, static_cast<int64_t>(15000 * ti.avg_s));
                    const bool late = ti.packet && ti.spec_t_ms != 0;   // its times are its samples' (TalkerInfo::spec_t_ms)
                    if (ti.spec.empty() || (ti.packet && !kept && t - ti.last_ms > keep_ms)) {
                        L.t = -1;
                        L.lobe.clear();
                    } else if (lt != L.t || L.lobe.empty()) {
                        Fix f;
                        double yaw;
                        // (turned with the heading when its samples were taken: a late burst's spec_t_ms)
                        if (late ? fix_for(ti.spec_t_ms, &f, &yaw, true) : fix_for(lt, &f, &yaw)) {
                            L.t = lt;
                            L.lobe = display_lobe(ti.spec, ti.res, f.hdg, &L.peak);
                            L.held = (!f.compass && !f.fixed && !f.manual && f.spd < MIN_SPEED_MPS) || lt < t - 20000 ||
                                     (f.manual && motion.excluded(late ? ti.spec_t_ms : lt - frame_lag_ms()));
                            L.hist[lt] = L.peak;
                        }
                    }
                    td_.lobe = L.lobe;
                    td_.peak = L.peak;
                    td_.held = L.held;
                    td_.conf = ti.conf;
                    // earlier transmissions: compass bearings while the heading of then is known
                    for (const auto& h : ti.hist) {
                        double pk = NAN;
                        auto hit = L.hist.find(h.t_ms);
                        if (hit != L.hist.end()) {
                            pk = hit->second;
                        } else {
                            Fix f;
                            double yaw;
                            if (fix_for(h.t_ms, &f, &yaw, late)) pk = L.hist[h.t_ms] = wrap360(f.hdg - h.doa);
                        }
                        td_.hist.push_back({h.t_ms, pk, h.doa, h.conf, h.frames});
                    }
                    while (L.hist.size() > tdoa::MAX_HIST + 2) L.hist.erase(L.hist.begin());
                    td_.ti = std::move(ti);
                    disp.push_back(std::move(td_));
                };

                // its talkers (talker_doa.hpp): each one's own frames feed its own heat map
                auto& td = dec->talker_doa;
                if (!td || !td->active()) continue;
                std::vector<tdoa::TalkerFrame> tframes;
                td->update(mp, &tframes);
                // (with the Digital squelch the VFO's DoA is published by update(): its DoA row, bearing_history.hpp)
                bhist::music_frame(*dec);
                disp[vfo_disp].pk = td->packet_stats();
                // aircraft packets with their positions -> the array calibration
                std::vector<tdoa::CalPacket> cps;
                td->take_cal(&cps);
                if (cal_on && std::strcmp(cal_state, "ok") == 0) {
                    // steering angle = heading - array offset - compass bearing
                    const double off = mp.getArrayOffset(), f_hz = mp.getEffectiveFrequency();
                    for (const auto& c : cps)
                        array_cal::add(c.R, c.id, c.lat, c.lon, c.alt_m, sl.lat, sl.lon, st_alt, sl.heading,
                                       fixed || sl.manual_heading, off, f_hz);   // (heading_fixed: a typed heading)
                }
                talker_frames(tframes);
                auto snap = td->snapshot();
                // 📏 the VFO's moments: a talker's when they lie inside its own
                // transmission, no one else's touching them (spans only: packet /
                // spatial talkers share the band - no level). By stream position,
                // not by who is `active` now - that lags the air by the decoder's
                // latency and stays up to ACTIVE_MS, so a radio keying up right
                // after another one ended was averaged into the other's level
                for (auto it = s.lvl_wait.begin(); it != s.lvl_wait.end();) {
                    const vlvl::Moment& m = *it;
                    const uint64_t g = static_cast<uint64_t>(LVL_GUARD_S * m.rate);
                    std::string tid;
                    const int who = m.pos > g ? td->talker_at(m.pos - g, m.pos + g, static_cast<uint64_t>(LVL_SETTLE_S * m.rate),
                                                              lvl_t - m.t, &tid)
                                              : -1;
                    if (who == 0) {   // not known yet
                        ++it;
                        continue;
                    }
                    if (who == 1) follow(Key{id, tid}, freq).lvl.add(m.t, m.sig, m.noise, m.total, m.gain);
                    it = s.lvl_wait.erase(it);
                }
                for (auto& ti : snap) add_talker(std::move(ti));
            }
        }
        if (cal_on) array_cal::set_state(cal_state);
        // time mode: each map's open window closes on time, frames or not (a
        // transmission that ended, a squelch that closed) - once no frame of its
        // period can still arrive (late_ms); Collect off drops the open windows
        if (time_gate)
            for (auto& [k, s] : vs) {
                if (!seen.count(k)) continue;
                if (!g_enabled.load()) {
                    s.gate.reset();
                    continue;
                }
                rdf::Record r;
                // (a typed heading: no window closes before the fix after its end is known -
                // its last frames wait for it, SVfo::held)
                int64_t until = t - frame_lag_ms() - late_ms(k);
                if (sl.manual_heading && fix_ok) until = motion.bound(until);
                if (s.gate.poll(until, &r)) push({Job::RECORD, k, s.freq, r});
            }
        // VFOs / talkers gone (or DoA off for them)
        for (auto it = vs.begin(); it != vs.end();) {
            if (!seen.count(it->first)) {
                push({Job::REMOVE, it->first, 0, {}});
                tlobes.erase(it->first);
                it = vs.erase(it);
            } else {
                ++it;
            }
        }
        std::lock_guard<std::mutex> lk(SH().mu);
        Shared& S = SH();
        S.have_fix = fix_ok;
        if (!track.empty()) S.last = track.back();
        S.state = frame_state;
        for (auto it = S.v.begin(); it != S.v.end();)
            if (!seen.count(it->first)) it = S.v.erase(it);
            else ++it;
        for (auto& d : disp) {
            auto& v = S.v[d.k];
            v.mhz = d.mhz;
            if (d.frame || d.talker) {
                v.lobe = d.lobe;
                v.peak = d.peak;
                v.conf = d.conf;
                v.held = d.held;
                v.lobe_t = t;
            }
            v.frames = d.frames;
            v.gate_m = d.gate;
            v.moved_m = d.moved;
            v.gate_s = d.gate_s;
            v.wait_s = d.wait_s;
            v.late = d.late;
            v.lvl = d.lvl;
            if (d.k.tid.empty()) v.pk = std::move(d.pk);
            if (d.talker) {
                v.sp = d.ti.spatial;
                v.sp_ref = d.ti.sp_ref;
                v.sp_us = d.ti.sp_delay_us;
                v.sp_db = d.ti.sp_db;
                v.sp_snr = d.ti.sp_snr;
                if (d.ti.spatial) volatile_tid(d.ti.id);
                v.label = d.ti.label;
                v.label_private = d.ti.label_private;
                v.active = d.ti.active;
                v.packet = d.ti.packet;
                v.plugin = d.ti.plugin;
                v.tx = d.ti.tx;
                v.tframes = d.ti.frames;
                v.tx_frames = d.ti.tx_frames;
                v.last_ms = d.ti.last_ms;
                v.tx_end_ms = d.ti.tx_end_ms;
                v.dur_s = d.ti.dur_s;
                v.air_s = d.ti.air_s;
                v.doa = d.ti.doa;
                v.hist = std::move(d.hist);
            }
        }
        for (auto& [k, v] : S.v)
            if (k.tid.empty() && t - v.lobe_t > 5000) v.lobe.clear();   // no frames (squelch closed): no lobe
    }
}

// --- engine --------------------------------------------------------------------
// whether every record a map was given lies within ONE_PLACE_M of its first
// one - kept as they come (records thinned later or resumed count too); once
// false it stays false until the map is reset
struct OnePlace {
    bool any = false, one = true;
    double lat = 0, lon = 0;
    void add(const rdf::Record& r) {
        if (!any) {
            any = true;
            lat = r.lat;
            lon = r.lon;
        } else if (one && rdf::distance_m(lat, lon, r.lat, r.lon) > ONE_PLACE_M) {
            one = false;
        }
    }
    bool yes() const { return any && one; }
};
OnePlace one_place_of(const std::vector<rdf::Record>& recs) {
    OnePlace p;
    for (const auto& r : recs) p.add(r);
    return p;
}

struct EVfo {
    rdf::Solver solver;
    OnePlace place;
    double freq = 0;
    uint64_t built_ver = ~0ull;
    int64_t built_ms = 0;
    int64_t fed_ms = 0;                // last record added
    bool dirty = true;
    explicit EVfo(double range_km) : solver(rdf::Options{}, range_km, 256) {}
};
// talkers with a heat map in memory at once (each ~3 MB of grids); the one
// fed longest ago is parked (its records kept) when another one starts
constexpr size_t MAX_TALKER_MAPS = 32;

// saved sessions not (yet) claimed by a VFO / talker: (frequency, talker) ->
// (saved, records, one place - parked in this run: the map's own; from the
// session file: worked out from its records, the file has no field for it)
struct Pending { int64_t saved_ms; std::vector<rdf::Record> recs; OnePlace place; };
using PendKey = std::pair<int64_t, std::string>;
PendKey pend_key(double freq, const std::string& tid) {
    return {static_cast<int64_t>(std::llround(freq / 1000.0)) * 1000, tid};
}

// record on disk: t, lat, lon, conf, frames + the lobe as u8 log probability
// relative to its peak over 20 nats
void write_rec(std::ostream& o, const rdf::Record& r) {
    o.write(reinterpret_cast<const char*>(&r.t_ms), 8);
    o.write(reinterpret_cast<const char*>(&r.lat), 8);
    o.write(reinterpret_cast<const char*>(&r.lon), 8);
    o.write(reinterpret_cast<const char*>(&r.conf), 4);
    o.write(reinterpret_cast<const char*>(&r.frames), 4);
    const float mx = *std::max_element(r.p.begin(), r.p.end());
    uint8_t u[rdf::BINS];
    for (int k = 0; k < rdf::BINS; k++)
        u[k] = static_cast<uint8_t>(std::lround(255 * std::clamp(1 + std::log(std::max(r.p[k] / mx, 1e-12f)) / 20.0, 0.0, 1.0)));
    o.write(reinterpret_cast<const char*>(u), rdf::BINS);
}
bool read_rec(std::istream& in, rdf::Record* r) {
    uint8_t u[rdf::BINS];
    in.read(reinterpret_cast<char*>(&r->t_ms), 8);
    in.read(reinterpret_cast<char*>(&r->lat), 8);
    in.read(reinterpret_cast<char*>(&r->lon), 8);
    in.read(reinterpret_cast<char*>(&r->conf), 4);
    in.read(reinterpret_cast<char*>(&r->frames), 4);
    in.read(reinterpret_cast<char*>(u), rdf::BINS);
    if (!in || !is_finite_value(r->lat) || !is_finite_value(r->lon)) return false;
    double tot = 0;
    for (int k = 0; k < rdf::BINS; k++) tot += r->p[k] = static_cast<float>(std::exp((u[k] / 255.0 - 1) * 20));
    for (auto& x : r->p) x = static_cast<float>(x / tot);
    return true;
}

// "KRDF2": blocks of freq (f64), saved (i64), talker ID (u8 length + bytes,
// "" = the VFO's whole signal), n (u32), n records. "KRDF1" (no talker
// field) is still read.
void save_session(const std::map<Key, std::unique_ptr<EVfo>>& ev, const std::map<PendKey, Pending>& pending) {
    const std::string tmp = std::string(SESSION_FILE) + ".tmp";
    std::ofstream o(tmp, std::ios::binary);
    if (!o) return;
    o.write("KRDF2\n", 6);
    const int64_t t = now_ms();
    auto block = [&](double freq, int64_t saved, const std::string& tid, const std::vector<rdf::Record>& recs) {
        if (recs.empty() || is_volatile_tid(tid)) return;   // a plugin's spatial talker IDs are per run
        const uint32_t n = static_cast<uint32_t>(recs.size());
        const uint8_t tl = static_cast<uint8_t>(std::min<size_t>(tid.size(), 255));
        o.write(reinterpret_cast<const char*>(&freq), 8);
        o.write(reinterpret_cast<const char*>(&saved), 8);
        o.write(reinterpret_cast<const char*>(&tl), 1);
        o.write(tid.data(), tl);
        o.write(reinterpret_cast<const char*>(&n), 4);
        for (const auto& r : recs) write_rec(o, r);
    };
    for (const auto& [k, e] : ev)
        if (e) block(e->freq, t, k.tid, e->solver.records());
    for (const auto& [pk, p] : pending) block(static_cast<double>(pk.first), p.saved_ms, pk.second, p.recs);
    o.close();
    if (o) fs_replace(tmp.c_str(), SESSION_FILE);   // Windows' rename() refuses an existing target
}

void load_session(std::map<PendKey, Pending>* pending) {
    std::ifstream in(SESSION_FILE, std::ios::binary);
    char magic[6];
    if (!in.read(magic, 6)) return;
    const bool v2 = memcmp(magic, "KRDF2\n", 6) == 0;
    if (!v2 && memcmp(magic, "KRDF1\n", 6) != 0) return;
    const int64_t t = now_ms();
    for (;;) {
        double freq;
        int64_t saved;
        uint32_t n;
        std::string tid;
        if (!in.read(reinterpret_cast<char*>(&freq), 8) || !in.read(reinterpret_cast<char*>(&saved), 8)) break;
        if (v2) {
            uint8_t tl;
            if (!in.read(reinterpret_cast<char*>(&tl), 1)) break;
            tid.resize(tl);
            if (tl && !in.read(tid.data(), tl)) break;
        }
        if (!in.read(reinterpret_cast<char*>(&n), 4) || n > 100000) break;
        Pending p{saved, {}, {}};
        rdf::Record r;
        for (uint32_t i = 0; i < n && read_rec(in, &r); i++) p.recs.push_back(r);
        p.place = one_place_of(p.recs);
        if (t - saved < SESSION_MAX_AGE_H * 3600e3 && !p.recs.empty()) (*pending)[pend_key(freq, tid)] = std::move(p);
    }
}

// a grid's window: nw / se corners (pages from before draw the raster
// between them), its centre + half-width + rot = the true bearing of its
// "up" (the frame's north there: a window that slid away from its frame's
// origin is turned a little - the page draws it so)
std::string grid_json(const char* name, const rdf::Grid* g) {
    if (!g || !g->records()) return std::string("\"") + name + "\":null";
    double nlat, nlon, slat, slon, clat, clon;
    g->corners(&nlat, &nlon, &slat, &slon);
    g->centre(&clat, &clon);
    const auto r = g->raster(NATS_RANGE);
    return std::string("\"") + name + "\":{\"n\":" + std::to_string(g->n()) + ",\"cell_m\":" + num(g->cell_m(), 1) +
           ",\"nw\":[" + num(nlat, 6) + "," + num(nlon, 6) + "],\"se\":[" + num(slat, 6) + "," + num(slon, 6) +
           "],\"c\":[" + num(clat, 7) + "," + num(clon, 7) + "],\"half\":" + num(g->half_m(), 1) + ",\"rot\":" + num(g->north_deg(), 4) +
           ",\"data\":\"" + b64(r.data(), r.size()) + "\"}";
}

std::string build_grid(const Key& k, const EVfo& e) {
    const rdf::Solver& s = e.solver;
    const rdf::Estimate& est = s.estimate();
    const bool one = e.place.yes();   // a direction only: no estimate (its "position" is the wedge's far end)
    std::ostringstream o;
    o << "{\"rdf_grid\":{\"vfo\":" << k.vfo << ",\"tid\":\"" << json_escape(k.tid) << "\",\"mhz\":" << num(e.freq / 1e6, 4) << ",\"records\":"
      << s.records().size() << ",\"range_km\":" << num(s.range_km(), 1) << ",\"nats\":" << num(NATS_RANGE, 0) << ","
      << grid_json("coarse", s.coarse()) << "," << grid_json("fine", s.fine())
      << ",\"one_place\":" << (one ? "true" : "false") << ",\"est\":";
    if (est.valid && !one)
        o << "{\"lat\":" << num(est.lat, 6) << ",\"lon\":" << num(est.lon, 6) << ",\"r50\":" << num(est.r50_m, 0)
          << ",\"r95\":" << num(est.r95_m, 0) << ",\"a\":" << num(est.ell_a_m, 0) << ",\"b\":" << num(est.ell_b_m, 0)
          << ",\"ang\":" << num(est.ell_ang_deg, 1) << ",\"mass\":" << num(est.mode_mass, 3)
          << ",\"edge\":" << (est.at_edge ? "true" : "false") << ",\"off\":" << num(est.offset_deg, 1)
          << ",\"off_sd\":" << num(est.offset_sd_deg, 1) << "}";
    else
        o << "null";
    // the latest records' bearings (lines on the map)
    o << ",\"lines\":[";
    const auto& rs = s.records();
    for (size_t i = rs.size() > MAX_LINES ? rs.size() - MAX_LINES : 0, first = 1; i < rs.size(); i++, first = 0)
        o << (first ? "" : ",") << "[" << num(rs[i].lat, 6) << "," << num(rs[i].lon, 6) << ","
          << num(rdf::lobe_peak_deg(rs[i].p), 1) << "," << (rs[i].t_ms / 1000) << "]";
    o << "]}}";
    return o.str();
}

void engine() {
    std::map<Key, std::unique_ptr<EVfo>> ev;
    std::map<PendKey, Pending> pending;
    load_session(&pending);
    if (!pending.empty()) std::cout << "RDF map: " << pending.size() << " saved session(s) to resume" << std::endl;
    int64_t saved_ms = now_ms();
    bool dirty_file = false;
    bool sandbox = false;   // debug playback: the session file isn't written
    auto claim = [&](const Key& k, EVfo& e, double freq) {
        // a saved session on this frequency (+-5 kHz) and talker resumes
        for (auto it = pending.begin(); it != pending.end(); ++it)
            if (it->first.second == k.tid && std::fabs(it->first.first - freq) <= 5000) {
                std::cout << "RDF map: resuming " << it->second.recs.size() << " records at " << num(freq / 1e6, 4)
                          << " MHz" << (k.tid.empty() ? "" : " for talker " + k.tid) << std::endl;
                e.solver.load(std::move(it->second.recs));
                e.place = it->second.place;
                pending.erase(it);
                return;
            }
    };
    auto park = [&](const Key& k, EVfo& e) {
        // keep the records for a VFO / talker that comes back on that frequency
        if (e.solver.records().empty() || e.freq <= 0) return;
        pending[pend_key(e.freq, k.tid)] = {now_ms(), e.solver.records(), e.place};
    };
    // a talker's map was parked (memory cap): forget what the page shows
    auto drop_display = [&](const Key& k) {
        std::lock_guard<std::mutex> lk(SH().mu);
        auto it = SH().v.find(k);
        if (it == SH().v.end()) return;
        it->second.grid.clear();
        it->second.records = 0;
        it->second.est = rdf::Estimate{};
    };
    while (!g_stop.load()) {
        std::deque<Job> jobs;
        {
            std::unique_lock<std::mutex> lk(q_mu);
            q_cv.wait_for(lk, std::chrono::milliseconds(500), [] { return !q.empty() || g_stop.load(); });
            jobs.swap(q);
        }
        const double range = g_range_km.load();
        for (auto& j : jobs) {
            if (j.kind == Job::SANDBOX_ON) {
                // debug playback begins: the user's session saved, then frozen
                if (!sandbox) save_session(ev, pending);
                sandbox = true;
                dirty_file = false;
                continue;
            }
            if (j.kind == Job::SANDBOX_OFF) {
                // it ends: everything it added goes, the saved session comes back
                ev.clear();
                pending.clear();
                load_session(&pending);
                {
                    std::lock_guard<std::mutex> lk(SH().mu);
                    for (auto it = SH().v.begin(); it != SH().v.end();)
                        it = it->first.tid.empty() ? std::next(it) : SH().v.erase(it);
                    for (auto& [k, v] : SH().v) {
                        v.grid.clear();
                        v.records = 0;
                        v.est = rdf::Estimate{};
                    }
                    SH().full = SH().talkers_full = true;
                }
                sandbox = false;
                dirty_file = false;
                continue;
            }
            if (j.kind == Job::REMOVE) {
                auto it = ev.find(j.key);
                if (it != ev.end()) {
                    if (it->second) park(j.key, *it->second);
                    ev.erase(it);
                }
                dirty_file = true;
                continue;
            }
            if (j.kind == Job::RANGE) {
                for (auto& [k, e] : ev)
                    if (e) { e->solver.set_range_km(range); e->dirty = true; }
                continue;
            }
            auto it = ev.find(j.key);
            if (it == ev.end()) {
                // a talker gets its solver with its first record (or a saved session)
                const bool talker = !j.key.tid.empty();
                if (talker && j.kind != Job::RECORD) {
                    bool saved = false;
                    for (const auto& [pk, p] : pending) saved |= pk.second == j.key.tid && std::fabs(pk.first - j.freq) <= 5000;
                    if (!saved) continue;
                }
                if (talker) {
                    size_t n = 0;
                    auto oldest = ev.end();
                    for (auto e2 = ev.begin(); e2 != ev.end(); ++e2) {
                        if (e2->first.tid.empty() || !e2->second) continue;
                        n++;
                        if (oldest == ev.end() || e2->second->fed_ms < oldest->second->fed_ms) oldest = e2;
                    }
                    if (n >= MAX_TALKER_MAPS && oldest != ev.end()) {
                        park(oldest->first, *oldest->second);
                        drop_display(oldest->first);
                        ev.erase(oldest);
                    }
                }
                it = ev.emplace(j.key, std::make_unique<EVfo>(range)).first;
                it->second->freq = j.freq;
                claim(j.key, *it->second, j.freq);
            }
            EVfo& e = *it->second;
            switch (j.kind) {
                case Job::HELLO:
                    e.freq = j.freq;
                    if (e.solver.records().empty()) claim(j.key, e, j.freq);
                    e.dirty = true;
                    break;
                case Job::RESET:
                    if (j.freq > 0 && j.freq != e.freq) park(j.key, e);   // retuned: keep the old signal's session
                    e.solver.reset();
                    e.place = {};
                    if (j.freq > 0) {
                        e.freq = j.freq;
                        claim(j.key, e, j.freq);
                    }
                    e.dirty = true;
                    dirty_file = true;
                    break;
                case Job::RECORD:
                    if (e.freq == 0) e.freq = j.freq;
                    e.solver.add(j.rec);
                    e.place.add(j.rec);
                    e.fed_ms = now_ms();
                    e.dirty = true;
                    dirty_file = true;
                    break;
                default:
                    break;
            }
        }
        // grid messages (at most every 2 s per map) + estimate snapshots
        const int64_t t = now_ms();
        for (auto& [k, e] : ev) {
            if (!e || !e->dirty || t - e->built_ms < 2000) continue;
            e->dirty = false;
            e->built_ms = t;
            std::string msg = build_grid(k, *e);
            std::lock_guard<std::mutex> lk(SH().mu);
            auto vit = SH().v.find(k);
            if (vit == SH().v.end()) continue;   // gone meanwhile (its REMOVE is queued)
            auto& v = vit->second;
            v.grid = std::move(msg);
            v.grid_ver++;
            v.est = e->place.yes() ? rdf::Estimate{} : e->solver.estimate();
            v.records = static_cast<int>(e->solver.records().size());
        }
        if (dirty_file && !sandbox && t - saved_ms > 30000) {
            save_session(ev, pending);
            saved_ms = t;
            dirty_file = false;
        }
    }
    if (!sandbox) save_session(ev, pending);
}

}  // namespace

void start() {
    g_stop = false;
    sampler_thr = std::thread(sampler);
    engine_thr = std::thread(engine);
}

void stop() {
    g_stop = true;
    q_cv.notify_all();
    if (sampler_thr.joinable()) sampler_thr.join();
    if (engine_thr.joinable()) engine_thr.join();
}

void set_enabled(bool on) { g_enabled = on; }

// (a value that is already set changes nothing: the open windows go on)
bool set_gate_mode(const std::string& mode) {
    if (mode != "distance" && mode != "time") return false;
    std::lock_guard<std::mutex> lk(g_gate_mu);
    if (g_gate_time != (mode == "time")) g_gate_ver++;
    g_gate_time = mode == "time";
    return true;
}

bool set_gate_m(double m) {
    if (!(m == 0 || (m >= 5 && m <= 1000))) return false;
    std::lock_guard<std::mutex> lk(g_gate_mu);
    if (g_gate_m != m) g_gate_ver++;
    g_gate_m = m;
    return true;
}

bool set_gate_s(double s) {
    if (!(s >= 0.1 && s <= 3600)) return false;
    std::lock_guard<std::mutex> lk(g_gate_mu);
    if (g_gate_s != s) g_gate_ver++;
    g_gate_s = s;
    return true;
}

void set_sandbox(bool on) { push({on ? Job::SANDBOX_ON : Job::SANDBOX_OFF, {}, 0, {}}); }

bool set_range_km(double km) {
    if (!(km >= 1 && km <= 50)) return false;
    g_range_km = km;
    push({Job::RANGE, {}, 0, {}});
    return true;
}

void reset(int vfo, const std::string& tid) {
    std::vector<Key> keys;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        for (const auto& [k, v] : SH().v)
            if (vfo < 0 || (k.vfo == vfo && (tid.empty() || k.tid == tid))) keys.push_back(k);
    }
    if (vfo >= 0 && tid.empty()) keys.push_back({vfo, ""});
    // (the sampler queues the RESET jobs: after the records it made before)
    std::lock_guard<std::mutex> lk(g_reset_mu);
    if (g_resets.size() < 1000) g_resets.push_back({vfo, tid, std::move(keys), now_ms()});
}

void request_full() {
    std::lock_guard<std::mutex> lk(SH().mu);
    SH().full = true;
    SH().talkers_full = true;
}

std::string gate_json() {
    const int why = g_gate_why.load();
    std::lock_guard<std::mutex> lk(g_gate_mu);
    return std::string("{\"mode\":\"") + (g_gate_time ? "time" : "distance") + "\",\"m\":" + num(g_gate_m, 0) +
           ",\"s\":" + num(g_gate_s, 1) + ",\"eff\":\"" + (g_gate_time || why != WHY_NONE ? "time" : "distance") +
           "\",\"why\":" + (why == WHY_FIXED ? "\"fixed\"" : why == WHY_NOPOS ? "\"no_position\"" : "null") + "}";
}

std::string status_message(bool peek, bool withhold_private) {
    Shared& S = SH();
    std::lock_guard<std::mutex> lk(S.mu);
    std::ostringstream o;
    // Every talker only every TALKERS_FULL_EVERY-th push (and after
    // request_full) - {"rdf": ...}; the pushes in between carry only the
    // talkers heard in the last TALKERS_RECENT_MS and are {"rdf_part": ...}
    // (same fields, tfull false): the page merges them into the list it has.
    // A separate key, not just the flag: a page loaded before this existed
    // (an open tab reconnects after a restart) took every partial push for the
    // whole list - the DF list flashed between one device and all of them.
    // It ignores rdf_part and shows the full list every 2.5 s instead
    const bool tfull = peek || S.talkers_full || S.pushes % TALKERS_FULL_EVERY == 0;
    if (!peek) {
        S.talkers_full = false;
        S.pushes++;
    }
    o << "{\"" << (tfull ? "rdf" : "rdf_part") << "\":{\"on\":" << (g_enabled.load() ? "true" : "false")
      << ",\"range_km\":" << num(g_range_km.load(), 1)
      << ",\"state\":\"" << S.state << "\",\"station\":";
    if (S.have_fix)
        o << "{\"lat\":" << num(S.last.lat, 6) << ",\"lon\":" << num(S.last.lon, 6) << ",\"hdg\":"
          << (S.last.hvalid ? num(S.last.hdg, 1) : "null") << ",\"spd\":" << num(S.last.spd, 1) << ",\"src\":\""
          << (S.last.fixed ? "static" : S.last.manual ? "manual" : S.last.compass ? "compass" : "gps") << "\"}";
    else
        o << "null";
    auto common = [&](const Shared::V& v) {
        o << ",\"mhz\":" << num(v.mhz, 4) << ",\"lobe\":" << (v.lobe.empty() ? "null" : "\"" + v.lobe + "\"")
          << ",\"peak\":" << (v.lobe.empty() ? "null" : num(v.peak, 1)) << ",\"conf\":" << num(v.conf, 2)
          << ",\"held\":" << (v.held ? "true" : "false") << ",\"frames\":" << v.frames << ",\"gate_m\":"
          << num(v.gate_m, 0) << ",\"moved_m\":" << num(v.moved_m, 0) << ",\"records\":" << v.records
          << ",\"gate_s\":" << num(v.gate_s, 0) << ",\"wait_s\":" << num(v.wait_s, 1);
        if (v.late) o << ",\"late\":" << v.late;
        // 📏 the received level (vfo_level.hpp): dBFS of the signal, the band's
        // noise, the whole band (clipping), the tuner gain then, its age, moments
        vlvl::write_json(o, v.lvl);
    };
    o << ",\"vfos\":[";
    bool first = true;
    for (const auto& [k, v] : S.v) {
        if (!k.tid.empty()) continue;
        o << (first ? "" : ",") << "{\"id\":" << k.vfo;
        common(v);
        if (v.pk.in) {
            // what became of its decoder's packets (talker_doa.hpp PacketStats)
            const auto& p = v.pk;
            const int64_t now = now_ms();
            o << ",\"pk\":{\"in\":" << p.in << ",\"ok\":" << p.ok << ",\"late\":" << p.late << ",\"gap\":" << p.gap
              << ",\"early\":" << p.early << ",\"overlap\":" << p.overlap << ",\"other\":" << p.other
              << ",\"coded\":" << p.coded
              << ",\"lag\":" << num(p.lag_last_s, 3) << ",\"lag_med\":" << num(p.lag_med_s, 3)
              << ",\"lag_max\":" << num(p.lag_max_s, 3) << ",\"ring_s\":" << num(p.ring_s, 2) << ",\"drops\":[";
            for (size_t i = 0; i < p.drops.size(); i++) {
                const auto& dr = p.drops[i];
                o << (i ? "," : "") << "[\"" << json_escape(dr.id) << "\",\"" << dr.why << "\"," << num(dr.lag_s, 3) << ","
                  << num(static_cast<double>(now - dr.t_ms) / 1000.0, 1) << "]";
            }
            o << "]}";
        }
        o << "}";
        first = false;
    }
    // talkers (talker_doa.hpp): ages in s; doa = the latest transmission's
    // bearing as the MUSIC DoA plot shows it, peak = the same as a compass
    // bearing; hist = earlier transmissions [age_s, compass|null, doa, conf, frames].
    // tfull false (rdf_part): only the talkers heard in the last
    // TALKERS_RECENT_MS - the page keeps the others from the previous pushes
    // (ages moved on)
    o << "],\"tfull\":" << (tfull ? "true" : "false") << ",\"talkers\":[";
    first = true;
    const int64_t t = now_ms();
    auto age = [t](int64_t ms) { return ms > 0 ? num((t - ms) / 1000.0, 0) : "null"; };
    for (const auto& [k, v] : S.v) {
        if (k.tid.empty()) continue;
        if (!tfull && !v.active && !(v.last_ms > 0 && t - v.last_ms <= TALKERS_RECENT_MS)) continue;
        o << (first ? "" : ",") << "{\"vfo\":" << k.vfo << ",\"tid\":\"" << json_escape(k.tid) << "\",\"label\":\""
          << json_escape(withhold_private && v.label_private ? std::string() : v.label) << "\",\"active\":" << (v.active ? "true" : "false") << ",\"tx\":" << v.tx
          << ",\"tframes\":" << v.tframes << ",\"tx_frames\":" << v.tx_frames << ",\"age\":" << age(v.last_ms)
          << ",\"tx_age\":" << age(v.tx_end_ms) << ",\"doa\":" << (v.doa >= 0 ? num(v.doa, 1) : "null")
          << (v.packet ? ",\"pk\":true" : "") << ",\"pl\":\"" << json_escape(v.plugin) << "\"";
        // transmissions: the latest one's length and the air time (s)
        if (!v.packet && !v.sp && v.dur_s > 0) o << ",\"dur\":" << num(v.dur_s, 1) << ",\"air\":" << num(v.air_s, 1);
        // a spatial talker (an SFN transmitter): [delay after the earliest
        // (us), power vs the strongest (dB), above the floor (dB), reference]
        if (v.sp)
            o << ",\"sp\":[" << num(v.sp_us, 2) << "," << num(v.sp_db, 1) << "," << num(v.sp_snr, 1) << ","
              << (v.sp_ref ? 1 : 0) << "]";
        common(v);
        o << ",\"hist\":[";
        for (size_t i = 0; i < v.hist.size(); i++) {
            const auto& h = v.hist[i];
            o << (i ? "," : "") << "[" << age(h.t) << "," << num(h.peak, 1) << "," << num(h.doa, 1) << ","
              << num(h.conf, 2) << "," << h.frames << "]";
        }
        o << "]}";
        first = false;
    }
    o << "]}}";
    return o.str();
}

std::vector<std::string> grid_messages() {
    Shared& S = SH();
    std::lock_guard<std::mutex> lk(S.mu);
    std::vector<std::string> out;
    for (auto& [k, v] : S.v) {
        if (v.grid.empty()) continue;
        if (S.full || v.sent_ver != v.grid_ver) {
            out.push_back(v.grid);
            v.sent_ver = v.grid_ver;
        }
    }
    S.full = false;
    return out;
}

}  // namespace rdfmap
