#pragma once

// Mobile direction finding: DoA bearings taken while driving -> a likelihood
// grid ("heat map") of where the transmitter is. Pure algorithm (no globals,
// no I/O): used by the live mapper (rdf_mapper.cpp) and the offline drive
// simulator (tools/rdf_sim.cpp). Ported to JavaScript for the map's ⏯ log
// replay (lrWorkerMain in kraken_doa.html) - a change here belongs there
// too; tools/replay_validate.mjs --cpp (with tools/rdf_cmp.cpp) compares them.
//
// Pipeline
//   1. A MUSIC frame (pseudospectrum relative to the array, unit circle CCW)
//      + the vehicle's position and heading AT THE FRAME'S TIME is turned
//      into a bearing probability in the north frame (north_lobe): rotated by
//      the heading, blurred by the frame's bearing uncertainty (MUSIC spread
//      + heading error) and normalised.
//   2. Gate: frames are combined (geometric mean of their probabilities = the
//      repeated views of one bearing multiply, tempered to one record) over a
//      window that closes (GateCfg::mode)
//      - DISTANCE (the default; driving): when the vehicle has moved far
//        enough for the bearing to the transmitter to change by about the
//        bearing noise (R * tan(sigma), 15-60 m), or a fixed distance. One
//        Record per window: parking adds nothing, a slow crawl adds little,
//        and the records are close to independent.
//      - TIME (a fixed station, or one parked with a compass): period_s
//        after its first frame - one Record per period with frames; frames
//        farther than the distance gate from the first one are left out.
//   3. Grid: every record adds alpha * log((1 - eps) * p(bearing to cell) *
//      BINS + eps) to every cell (log-likelihood ratio against "no
//      information"; eps = outlier / multipath floor), bearing = exact great
//      circle initial bearing, lobe interpolated between bins. Cells near the
//      record get 0 (the bearing of a cell around the receiver is undefined).
//      Kept for K array/heading offsets delta (a systematic rotation of all
//      bearings - array mounting, compass error) and marginalised with a
//      Gaussian prior over delta, which also measures the offset.
//   4. Estimate: posterior = exp(s * (M - Mmax)), M = the marginal, s =
//      min(1, ess_cap / (alpha * records)) caps the certainty at ess_cap
//      independent bearings (systematic errors don't average out). Location =
//      posterior mean of the main mode (8-connected region around the peak),
//      ellipse from its covariance, 50 % / 95 % HPD radii, edge warning.
//   Solver: a coarse grid + a fine grid around a converging estimate. Each
//   is a WINDOW onto a fixed metric frame that slides by whole cells
//   (Grid::scroll): the coarse one follows the vehicle (a confident estimate
//   kept inside), the fine one the estimate - only the cells that come into
//   view are worked out (from all records), so the heat map moves smoothly
//   instead of jumping (it used to stay put until the vehicle was 0.7 of the
//   range out, then rebuilt around a new centre; the fine grid on every 0.3
//   of its size the estimate moved). The fine grid is rebuilt when its size
//   must change, both when the window gets REANCHOR_M from the frame's
//   origin (a new frame there - the same place on the map).

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rdf {

constexpr int BINS = 720;                  // north-frame lobe: 0.5 deg bins, compass bearing (CW from true north)
constexpr double BIN_DEG = 360.0 / BINS;

using Lobe = std::array<float, BINS>;      // probability per bin, sums to 1

struct Options {
    double eps = 0.05;                     // uniform mixture: one record's veto is capped (multipath, bad frames)
    double alpha = 0.5;                    // tempering per record (residual correlation between records)
    double ess_cap = 40;                   // certainty cap, in independent-record equivalents
    std::vector<double> offsets_deg{-8, -6, -4, -2, 0, 2, 4, 6, 8};
    double offset_prior_sd_deg = 4;
    bool marginalize_offsets = true;       // false: the best offset only (profile likelihood)
    bool interpolate = true;               // false: nearest lobe bin
    double near_m = 30;                    // cells closer than max(near_m, 1.5 cells) get no information
    double near_value = 0;                 // their log-likelihood ratio
};

// MUSIC spectrum (linear, >= 0; index i = i * res_deg unit-circle CCW from
// the array's forward axis) + heading (compass, deg) -> north-frame lobe,
// blurred by sigma_deg. false if the spectrum is empty / flat / not finite.
bool north_lobe(const float* spec, int n, double res_deg, double heading_deg, double sigma_deg, Lobe* out);

// The peak of a lobe (deg, parabolic between bins)
double lobe_peak_deg(const Lobe& p);

// One distance-gated window of frames
struct Record {
    int64_t t_ms = 0;
    double lat = 0, lon = 0;
    float conf = 0;
    int frames = 0;
    Lobe p{};
};

// What closes a window (the user's setting, RDF_GATE: in rdf_mapper):
//  DISTANCE - the vehicle moved the distance gate from the window's first
//    frame (a moving platform; standing still adds nothing).
//  TIME - period_s after the window's first frame (a fixed station). The
//    window gives one record if it holds >= min_frames; frames farther than
//    the distance gate from its first frame are left out of it (one record =
//    one view: a fast platform gets the first stretch of each period, never
//    a bearing smeared along the road). No pause / max-window rule: an
//    intermittent signal still gives a record per period it is heard in.
//    It closes on a frame of the next period (add) or on poll(), which the
//    caller runs whether frames come or not. A frame older than the open
//    window's first frame, or than the end of a window already closed, is
//    dropped (late()): a period is never recorded twice, no frame is in two
//    records.
enum class GateMode { DISTANCE, TIME };

struct GateCfg {
    double gate_sigma_deg = 3;             // gate = R * tan(this)
    double min_gate_m = 15, max_gate_m = 60;
    double default_range_m = 1000;         // R before an estimate exists
    double max_gap_s = 10;                 // a pause longer than this restarts the window (distance mode)
    double max_window_s = 90;              // crawling: a window not closed after this is dropped (distance mode)
    int min_frames = 2;
    GateMode mode = GateMode::DISTANCE;
    double fixed_gate_m = 0;               // > 0: the distance gate (no clamp, no range); 0 = the rule above
    double period_s = 10;                  // time mode: a window lasts this long from its first frame
};

class Gate {
public:
    explicit Gate(GateCfg c = {}) : cfg_(c) {}
    // a frame at (lat, lon, t); est_range_m <= 0 = unknown. True + *out when a window closed
    bool add(int64_t t_ms, double lat, double lon, const Lobe& p, float conf, double est_range_m, Record* out);
    // time mode: the open window closes when t_ms (frame time: the newest
    // frame time that can no longer arrive) has reached its end. True + *out
    // when that gave a record. Distance mode: nothing
    bool poll(int64_t t_ms, Record* out);
    // the open window is dropped (its frames go nowhere); a new configuration
    // starts with the next frame
    void reset();
    void configure(const GateCfg& c);
    const GateCfg& cfg() const { return cfg_; }
    int frames() const { return n_; }
    double gate_m() const { return gate_m_; }
    double moved_m() const { return moved_m_; }
    // time mode: a window is open since t0 - its first frame, which is always
    // in it (frames() >= 1: the distance gate is measured from it) - and ends
    // at end_ms()
    bool open() const { return open_; }
    int64_t end_ms() const { return t0_ + static_cast<int64_t>(cfg_.period_s * 1000); }
    int64_t closed_until_ms() const { return closed_until_; }
    int late() const { return late_; }     // time mode: frames dropped as older than an open / closed window
    int far() const { return far_; }       // time mode: frames left out beyond the distance gate

private:
    bool add_time(int64_t t_ms, double lat, double lon, const Lobe& p, float conf, double est_range_m, Record* out);
    bool close_time(Record* out);
    void emit(Record* out);
    double gate_for(double est_range_m) const;
    GateCfg cfg_;
    int n_ = 0;
    double lat0_ = 0, lon0_ = 0, slat_ = 0, slon_ = 0, sconf_ = 0;
    int64_t t0_ = 0, tlast_ = 0, tsum_ = 0;
    std::array<double, BINS> sum_{};
    double gate_m_ = 0, moved_m_ = 0;
    bool open_ = false;                    // time mode
    int64_t closed_until_ = INT64_MIN;     // time mode: the end of the last window closed
    int late_ = 0, far_ = 0;
};

struct Estimate {
    bool valid = false;
    double lat = 0, lon = 0;               // the estimate: most likely point (MAP, sub-cell)
    double peak_lat = 0, peak_lon = 0;     // = lat / lon
    double mean_lat = 0, mean_lon = 0;     // posterior mean of the main mode
    double r50_m = 0, r95_m = 0;           // radius of a circle of the 50 / 95 % HPD region's area
    double ell_a_m = 0, ell_b_m = 0, ell_ang_deg = 0;   // 1-sigma ellipse (major, minor, major axis bearing)
    double mode_mass = 0;                  // posterior mass in the main mode (0..1)
    bool at_edge = false;                  // the mode touches the grid edge: transmitter may be outside
    double offset_deg = 0, offset_sd_deg = 0;   // systematic bearing offset (measured = true - offset)
    int records = 0;
};

// Local metric frame (azimuthal equidistant around an origin)
void to_enu(double lat0, double lon0, double lat, double lon, double* e, double* n);
void from_enu(double lat0, double lon0, double e, double n, double* lat, double* lon);
double distance_m(double lat1, double lon1, double lat2, double lon2);
double bearing_deg(double lat1, double lon1, double lat2, double lon2);

// n x n cells of a window (half-width half_m) onto a metric frame around
// (lat0, lon0); the window starts centred on the frame's origin
class Grid {
public:
    Grid(const Options& o, double lat0, double lon0, double half_m, int n);
    void add(const Record& r);
    // the window moved by whole cells (di east, dj north): the cells it keeps
    // keep their values, those that come into it get the first `count` of
    // recs (the records already added)
    void scroll(int di, int dj, const std::vector<Record>& recs, size_t count);
    void clear();
    Estimate estimate() const;
    // u8 per cell, row 0 = north: 255 * (1 + s * (M - Mmax) / nats_range), clamped
    std::vector<uint8_t> raster(double nats_range) const;
    double lat0() const { return lat0_; }    // the frame's origin
    double lon0() const { return lon0_; }
    double cx_m() const { return cx_; }      // the window's centre in the frame (m east / north)
    double cy_m() const { return cy_; }
    void centre(double* lat, double* lon) const;
    // the window's corners (row 0 west / east ...) and the true bearing of
    // its "up" (the frame's north at the window's centre: the meridians
    // converge away from the origin - the raster is drawn turned by it)
    void corners(double* nw_lat, double* nw_lon, double* se_lat, double* se_lon) const;
    double north_deg() const;
    double half_m() const { return half_; }
    double cell_m() const { return cell_; }
    int n() const { return n_; }
    int records() const { return records_; }

private:
    void marginal(std::vector<float>* m) const;
    void add_rect(const Record& r, int i0, int i1, int j0, int j1);   // r into cells [i0, i1) x [j0, j1)
    void place();                            // the cells' frame coordinates from the window
    Options o_;
    double lat0_, lon0_, half_, cell_;
    double cx_ = 0, cy_ = 0;
    int n_, k_;
    int records_ = 0;
    std::vector<float> L_;                 // k_ planes of n_ * n_
    std::vector<float> slat_, clat_, slon_, clon_, e_, nn_;
    std::vector<double> lprior_;
};

// Coarse + adaptive fine grid over a growing set of records
class Solver {
public:
    explicit Solver(Options o = {}, double half_km = 10, int n = 256);
    void add(const Record& r);
    void set_range_km(double half_km);
    void recentre(double lat, double lon);
    void reset();
    const Estimate& estimate() const { return est_; }
    const Grid* coarse() const { return coarse_.get(); }
    const Grid* fine() const { return fine_.get(); }
    const std::vector<Record>& records() const { return recs_; }
    double range_km() const { return half_km_; }
    uint64_t version() const { return version_; }
    void load(std::vector<Record> recs);   // replaces the records, rebuilds

private:
    void rebuild_coarse(double lat, double lon);
    // the coarse window toward the vehicle (count = records in it; limit: at most a few cells a record)
    void follow_coarse(const Record& r, size_t count, bool limit = true);
    void update_fine(bool force);
    void refresh_estimate();
    Options o_;
    double half_km_;
    int n_;
    std::vector<Record> recs_;
    std::unique_ptr<Grid> coarse_, fine_;
    Estimate est_;
    bool pull_valid_ = false;                // the last confident estimate (the coarse window keeps it inside)
    double pull_lat_ = 0, pull_lon_ = 0;
    uint64_t version_ = 0;
};

}  // namespace rdf
