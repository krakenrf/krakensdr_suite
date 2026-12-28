#pragma once

// Mobile direction finding on the 🗺 Map (coherent mode): each VFO's DoA lobe
// drawn at the station, and - while driving, or at a fixed station with the
// time gate - a heat map of where the transmitter is (rdf_engine.hpp has the
// algorithm).
//
// Sampler thread (10 Hz): records the station's GPS track (position,
// heading, speed - stamped with the local receive time minus FIX_LATENCY),
// takes every NEW MUSIC frame of every VFO (MusicProcessor result stamp),
// pairs it with the position + heading interpolated to the frame's time
// (stamp - FRAME_LAG) and feeds the VFO's gate - the DoA RECORDING's gate
// (GateCfg::keep): every frame, with its lobe turned to true north
// (rdf::north_lobe, blurred by the bearing uncertainty of that heading
// source) when its heading is usable, without one when it is not (no fix /
// GPS course below MIN_SPEED / turning faster than the yaw limit; a typed
// heading while the station moves); frames computed while the noise source
// calibrates go nowhere. The gate's LOBE windows - opened, timed and closed
// by the usable frames alone, by distance (driving: LOG_GATE_M, 0 =
// automatic) or by time (LOG_INTERVAL: the period) - are exactly the heat
// map's gate's windows on the usable frames; the frames without a usable
// heading only count in them, or make windows of their own between them.
// Every window that holds its min_frames is a DATA POINT: one row of the
// recording (bearing_history.hpp point(), when Record is on). It is also a
// BEARING OF THE MAP (Record::map, the row's PT_MAP) when it is a lobe window
// that closed by its distance / period, or by a signal pause (no frame at all
// for the gate's max_gap: a burst ended): read back from its row as the store
// keeps it (make_point), it is a record of the VFO's heat map (when Collect is
// on and it has a position). A heading pause (a stop, a long turn), its age, a
// Reset, a change of the station's kind / position / fixed heading or of the
// gate's settings, a retune, the VFO gone end a window as a row only. The gate
// runs while Record or Collect is on.
// A station whose heading is FIXED - a static location, or a GPS station's
// typed heading (GPS_HEADING:, ManualMotion below) - is always gated by time
// with the stored period, whatever LOG_GATE: says, and so is one with no
// position (status brg_hist.gate.eff / why) - no position for the gate's max_gap
// (10 s) without a break, or never one: a shorter GPS dropout changes nothing
// for the gates (its frames count without a heading or a position).
// The sampler polls every VFO's gate (and in time mode every talker's) so a
// window closes on time without further frames: GATE_LATE_* after its period
// ends (frame time) / a signal pause in distance mode.
// Engine thread: adds the records to the VFO's rdf::Solver and prepares the
// grid messages. A map holds its records of the last RDF_WINDOW_MIN minutes
// (the sliding window: older ones are subtracted out; at most the newest
// rdf::MAX_RECORDS). A VFO's map goes on over a retune (the whole lane, every
// frequency in the window - W19); a talker's starts over when its VFO's
// frequency changes by more than RETUNE_RESET_HZ (another signal).
// Records are saved (rdf_session.bin, cwd) every 30 s and at shutdown and
// picked up again by a VFO on the same frequency within SESSION_MAX_AGE_H.
//
// Talkers (talker_doa.hpp: a P25 unit ID...) are maps of their own, not
// recorded: each one's usable frames feed its own gate (the heat map's, with
// the recording's settings) / solver (key VFO + talker ID; sessions saved per
// frequency + talker), and the status lists every talker with the lobe of its
// latest transmission. A talker's solver is created with its first record;
// at most MAX_TALKER_MAPS are kept in memory (the stalest one is parked).
//
// 📏 Each VFO's (and a talker's: the VFO's moments inside its own
// transmission, TalkerDoa::talker_at) received level for the page's range
// from signal strength: the VFO band in the FFT channel's latest frame
// (FFTProcessor::band_power, dBFS, vfo_level.cpp), sampled while the signal
// is above the band's noise, averaged in power, with the
// tuner gain of the moment - "lvl" in the status.
//
// Settings (persisted): RDF:0|1 (collect, default on), RDF_RANGE_KM:1-50
// (half-width of the coarse grid, default 10), RDF_WINDOW_MIN:1-1440 (the
// sliding window, default 180; a wider one brings no dropped record back). The gate's settings are the
// DoA recording's: LOG_GATE:distance|time (default distance), LOG_GATE_M:
// 0|5-1000 (the distance; 0 = automatic 15-60 m, the default), LOG_INTERVAL:
// 0.1-3600 (the period, default 1 s; min_frames 1 below 0.5 s), LOG_GATE_SQL:0|1
// (default 0: with 1 a VFO whose squelch is on also makes a point as soon as a
// burst's first frames are in, then by its gate - SVfo::sql). A change of
// the gate starts every open window over (the records taken stay). RDF_RESET:<vfo|-1>[:<talker>] (clears those
// maps; their open windows start over without the frames from before it),
// GET_RDF (the next grid push carries every VFO / talker).

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace rdfmap {

constexpr double FRAME_LAG_S = 0.3;        // a MUSIC frame describes the samples this long before its stamp
constexpr double FIX_LATENCY_S = 0.15;     // gpsd reports a fix this long after it was valid
constexpr double MIN_SPEED_MPS = 2.0;      // GPS course below this: no heading
constexpr double YAW_LIMIT_GPS_DPS = 8;    // turning faster: the course lags the vehicle
constexpr double YAW_LIMIT_COMPASS_DPS = 30;
constexpr double RETUNE_RESET_HZ = 10000;
constexpr double SESSION_MAX_AGE_H = 24;
// the heat map's sliding window, minutes (RDF_WINDOW_MIN:, persisted): records older than it leave every map
constexpr double WINDOW_MIN_DEFAULT = 180, WINDOW_MIN_MIN = 1, WINDOW_MIN_MAX = 1440;
constexpr double NATS_RANGE = 12;          // heat map colour scale: 0 .. -12 nats below the peak
// time-gated records: a window is closed this long after its period ended
// (frame time) - how late a frame may reach the gate (rdf_mapper.cpp late_ms)
constexpr double GATE_LATE_VFO_S = 1.0;
constexpr double GATE_LATE_TALKER_S = 7.0;   // tdoa::FRAME_WAIT_S (6 s) + 1
// a map whose every record (since its start / last reset) lies this close to
// its first one is from one place: a direction, no position - its rdf_grid
// says one_place:true and carries no estimate (less than one automatic
// driven step; a parked GPS / compass station's jitter stays inside it)
constexpr double ONE_PLACE_M = 15;

// A typed heading on a GPS station (GPS_HEADING:<deg>, station_info.hpp) is
// only true while the array stands. The GPS's reported speed says when it
// moves: a fix at MANUAL_MOVING_MPS or more starts a moving stretch (from the
// fix before it), MANUAL_STILL_S of fixes below MANUAL_STILL_MPS end it. A
// frame whose time lies in a stretch enters no map (state manual_moving); the
// start of one starts every open window over. The numbers: a parked
// receiver's reported (Doppler) speed is noise - typically < 0.5 m/s, spikes
// above 1 m/s (envelope: Rayleigh with sigma 0.05-0.25 m/s per axis, 1 % of
// fixes 1.0-1.8 m/s) - below 2 m/s: no pause; a vehicle pulling away at
// 0.5-3 m/s^2 passes 2 m/s 0.7-4 s after it starts and is caught by the next
// fix (docs/dev/mobile-df.md *Typed heading*). 2 m/s = MIN_SPEED_MPS: where
// the GPS course takes over as the heading. A typed heading's frame waits
// until a fix at or after its time is known (known(); time mode: bound()), so
// none taken in the second before the GPS reported the speed reaches a record
constexpr double MANUAL_MOVING_MPS = 2.0;
constexpr double MANUAL_STILL_MPS = 1.0;
constexpr double MANUAL_STILL_S = 5.0;
struct ManualMotion {
    bool moving = false;
    int64_t from = 0;                   // the open stretch: frames from this time on (the fix before the first fast one)
    int64_t still_since = -1;           // moving: the first of the slow fixes in a row (-1: none)
    int64_t last_t = INT64_MIN;         // the latest fix's time
    std::vector<std::pair<int64_t, int64_t>> past;   // ended stretches [from, to), the latest few
    // one GPS fix (its time, ms; its speed, m/s): true when a stretch starts
    bool fix(int64_t t, double spd) {
        bool started = false;
        if (!moving) {
            if (spd >= MANUAL_MOVING_MPS) {
                moving = true;
                started = true;
                still_since = -1;
                // (a fix more than 3 s before: frames had no fix then anyway)
                from = last_t != INT64_MIN && t - last_t <= 3000 ? last_t : t - 3000;
            }
        } else if (spd < MANUAL_STILL_MPS) {
            if (still_since < 0) still_since = t;
            if (t - still_since >= static_cast<int64_t>(MANUAL_STILL_S * 1000)) {
                moving = false;
                past.push_back({from, t});
                if (past.size() > 16) past.erase(past.begin());
            }
        } else {
            still_since = -1;
        }
        last_t = t;
        return started;
    }
    // a frame taken at t can be judged: a fix at or after it is known (until
    // then it waits - else one taken in the second before the GPS reported the
    // speed could close a window standing)
    bool known(int64_t t) const { return t <= last_t; }
    // time mode: no window closes before the fix after its end is known
    int64_t bound(int64_t until) const { return std::min(until, last_t); }
    // a frame taken at t: in a moving stretch?
    bool excluded(int64_t t) const {
        if (moving && t >= from) return true;
        for (const auto& p : past)
            if (t >= p.first && t < p.second) return true;
        return false;
    }
};

void start();
void stop();   // shutdown: saves the session

void set_enabled(bool on);
// the record gate - the DoA recording's settings (LOG_GATE:, LOG_GATE_M:,
// LOG_INTERVAL:): "distance" | "time"; the distance (0 = automatic, else
// 5-1000 m); the period (0.1-3600 s). false = refused (nothing changed)
bool set_gate_mode(const std::string& mode);
bool set_gate_m(double m);
bool set_gate_s(double s);
// LOG_GATE_SQL:0|1 - also a point when a VFO's squelch opens (rdf_mapper.cpp SVfo::sql)
void set_gate_sql(bool on);
// {"mode":"distance"|"time","m":<0 = automatic|m>,"s":<period>,"eff":<the mode
// in use>,"why":"fixed"|"no_position"|null,"sql":<LOG_GATE_SQL>} - mode / m / s / sql the stored settings;
// eff is time whatever mode says while the station's heading is fixed (a static
// location, a typed GPS heading) or it has no position (why). The brg_hist status
std::string gate_json();
// Debug playback: on = the session saved and rdf_session.bin left alone;
// off = what the playback added is dropped and the saved session reloaded
void set_sandbox(bool on);
bool set_range_km(double km);
// the sliding window, minutes (WINDOW_MIN_MIN .. WINDOW_MIN_MAX, rounded); false = refused
bool set_window_min(double min);
// -1 = every VFO and talker; a VFO = it and its talkers; vfo + tid = that talker
void reset(int vfo, const std::string& tid = "");
void request_full();
// a VFO's own estimate (key vfo + "", the rdf_grid's est): false when none is valid
bool estimate(int vfo, double* lat, double* lon);

// {"rdf":{...}}: station + every VFO's live lobe (north frame, 720 x 0.5 deg,
// linear min..max like the MUSIC DoA plot), gate state and received level
// (lvl: {dbfs, noise, total, gain, age, n}), + every talker's
// (talkers:[{vfo, tid, label, active, tx, ...}]) - 2 Hz.
// peek: every talker, without touching the pushes' full / partial cadence
// (the AI assistant's tools read it - ai_mcp.cpp)
// withhold_private: talker labels from a plugin's private scope left out
// (tdoa::TalkerInfo::label_private) - the AI assistant's view
std::string status_message(bool peek = false, bool withhold_private = false);
// {"rdf_grid":{...}} per VFO whose map changed since the last call (at most
// every 2 s each; every VFO after request_full()); one_place: every record
// within ONE_PLACE_M of the first (est then null). Each in two forms, every
// other key the same: raw - coarse / fine "data" (base64 of the u8 cells) -
// and png - "png" in its place (base64 of a greyscale PNG of the cells,
// PNG_LEVELS levels, rdf_mapper.cpp; the pages that ask, RDF_GRID_VIEW:png)
struct GridMsg {
    std::string raw, png;
};
std::vector<GridMsg> grid_messages();

}  // namespace rdfmap
