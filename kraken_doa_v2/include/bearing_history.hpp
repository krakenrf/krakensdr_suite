#pragma once

// ⏱ Bearing history (coherent mode, every VFO with DoA): an always-on,
// bounded store of each VFO's MUSIC bearings over hours to days, for the
// page's live azimuth-versus-time waterfall and long-term bearing histogram
// (kraken_doa.html "⏱ BEARING HISTORY"; docs/dev/bearing-history.md).
//
// Feed: rdf_mapper's sampler hands every NEW frame of a VFO with DoA to
// frame() (not stale after a retune - isResultStale -, with the station's
// position + heading at the frame's time, the same time alignment as the
// heat map); frames while the noise source calibrates are dropped. Each frame
// becomes a 360 x 1 deg lobe (the pseudospectrum linear, min..max -> 0..255,
// turned to the north frame by the heading; the array frame in compass sense
// when there is no heading), kept in a ring for the live waterfall.
//
// Store (bearing_history.sqlite in the working directory, gitignored):
//   secs  one row per VFO and second while the VFO is watched (coherent +
//         DoA on + its MUSIC on, not calibrating) - the level (the
//         spectrum's SNR in its band), the squelch, and when MUSIC ran: the
//         frames' mean lobe (deflated), peak, confidence, position, heading,
//         bearing sigma and whether the heading was usable for the heat map.
//         A watched second without frames = the signal was off (squelch
//         closed); no row = nobody watched.
//   mins  one row per VFO and minute: the confidence-weighted bearing
//         histogram of its frames (log u8, deflated) + watched / on seconds -
//         the long spans read these.
//   tracks  a frequency's history (key: frequency + talker ID, "" = the VFO's
//         whole signal; a VFO moved by more than RETUNE_HZ continues the track
//         within CLAIM_HZ of its new frequency, or starts one).
//   sel   each track's selection (see below).
// Bounded: past the size limit (BRG_HIST_MB, default DEFAULT_MB) the oldest
// hour of seconds goes (the minutes are kept longer), the database's freed
// pages are reused - the file stays at about the limit.
//
// Selection: regions of the histogram (time range x bearing range) per track;
// only the seconds inside them (their peak in the bearing range) feed that
// VFO's heat map (rdf_mapper sends it in place of the live one while a
// selection is set). Seconds at one place (PLACE_M squares) are ONE record -
// their lobes combined like rdf::Gate does (normalised geometric mean) - so a
// fixed station's selection is one view (a bearing), never thousands.
//
// While a debug playback / recording plays (playback::active()) nothing is
// stored; the live waterfall still shows its frames, flagged.
//
// Commands (control_handler.cpp): BRG_HIST:0|1 (persisted, default on),
// BRG_HIST_MB:<MB> (persisted), BRG_HIST_SEL:<vfo>:<t0,t1,b0,b1;...> (empty =
// none; t epoch s, b compass deg, b0 > b1 wraps through north),
// BRG_HIST_DELETE:<vfo|-1>, GET_BRG_HIST. Per page (websocket_server.cpp,
// transport level, the answer goes only to that page): BRG_HIST_Q (a
// histogram, binary type 10 sub 1), BRG_HIST_AT (the lobe at a time,
// {"brg_hist_at":..}), BRG_HIST_LIVE:<vfo|-1> (the waterfall's frames,
// binary type 10 sub 2).

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace bhist {

constexpr int BINS = 360;                  // stored lobe: 1 deg bins
constexpr double RETUNE_HZ = 10000;        // a VFO moved further: another frequency's history
constexpr double CLAIM_HZ = 5000;          // a frequency within this of a track continues it
constexpr size_t LIVE_ROWS = 1200;         // frames kept per VFO for the live waterfall
constexpr double DEFAULT_MB = 500, MIN_MB = 20, MAX_MB = 100000;
constexpr int MAX_REGIONS = 32;
constexpr double PLACE_M = 30;             // selected seconds within one such square = one record

// frame flags (stored per second, sent with the live rows)
constexpr uint32_t F_POS = 1;              // the station's position is known
constexpr uint32_t F_NORTH = 2;            // its heading is known: the lobe is a compass bearing
constexpr uint32_t F_STATIC = 4;           // a static location (Station Information)
constexpr uint32_t F_COMPASS = 8;          // the heading came from a compass
constexpr uint32_t F_HDG_OK = 16;          // the heading is good enough for the heat map (rdf_mapper's gates)
constexpr uint32_t F_SANDBOX = 32;         // a debug playback's frame (live rows only, never stored)

struct Frame {
    int vfo = -1;
    double freq_hz = 0;
    int64_t t_ms = 0;                      // when its samples were taken (stamp - FRAME_LAG)
    const float* spec = nullptr;           // pseudospectrum, linear, array frame (unit circle CCW from ANT0)
    int n = 0;
    double res_deg = 0;
    float conf = 0;
    bool pos = false;                      // position then known (lat, lon)
    double lat = 0, lon = 0;
    bool heading = false;                  // heading then known (hdg, compass deg)
    double hdg = 0, spd = 0, yaw_dps = 0;
    bool compass = false, fixed = false;   // heading from a compass / a static location
};

void start();
void stop();
// rdf_mapper's sampler: every new frame of a VFO with DoA (cheap: a lobe + a queue)
void frame(const Frame& f);

void set_enabled(bool on);
bool enabled();
bool set_max_mb(double mb);
// the VFO's current frequency's selection; "" = none. false + *err: refused
bool set_selection(int vfo, const std::string& regions, std::string* err);
// forget the history of the VFO's current frequency (-1: everything)
void delete_history(int vfo);
// {"brg_hist":{on, mb, bytes, ..., vfos:[...]}} - see the doc
std::string status_message();
bool status_changed();   // since the last status_message() (+ every 5 s)

// Per-page queries: parse cmd (BRG_HIST_Q:... / BRG_HIST_AT:...), run it on
// the history's thread, the answer to reply() from there. false: malformed
using Reply = std::function<void(std::string msg, bool binary)>;
bool query(const std::string& cmd, Reply reply);
// the live waterfall: the VFO's frames after *seq (binary type 10 sub 2), at
// most max (the newest); *seq moves on
std::vector<std::string> live_rows(int vfo, uint64_t* seq, size_t max);
// rdf_mapper: true while the VFO has a selection - its heat map is then *msg
// (an {"rdf_grid":..}; "" = not built yet), *ver changes with it
bool selection_grid(int vfo, std::string* msg, uint64_t* ver);

}  // namespace bhist
