#pragma once

// Cross-system and cross-signal spoofing checks (every second, from decoder.cpp; only
// where the band holds more than GPS C/A + SBAS - with those alone the GPS receiver's
// checks stay as they were). What a spoofer of ONE system leaves:
// - TIME: each clock group's offset to the fix's reference group (the inter-system
//   biases) against the offset the systems broadcast - Galileo GGTO (I/NAV word 10),
//   BeiDou BDT - GPST (B-CNAV1 BGTO / D1 A0GPS), NavIC - GPS (MT26 / MT17); QZSS runs
//   on GPS time (its satellites' mean residual in the GPS group) - and its STEADINESS:
//   a step of one system's offset while the others stay is that system's time changed
//   (a spoofer taking it over). GLONASS, B1I and NavIC L5 are alone in their bands:
//   nothing to compare with there (their broadcast offset's size is checked)
// - POSITION: each system with >= 4 satellites solved alone (with 2-3 its own clock at
//   the station's / the others' position); a system far (pos_tol) from the station - or,
//   without it, from two other systems that agree - is faked: a finding, and the system
//   leaves the combined fix (decoder.cpp)
// - known-position TIMING: too few satellites for a fix, the station's location known:
//   each clock group's clock from >= 1 satellite there, the ranges' consistency from >= 2
//   (a spoofed satellite's wrong range shows as its residual), the receiver's time and
//   oscillator from them - and that time's steadiness against the sample clock
// - cross-SIGNAL: a satellite tracked on two signals (GPS / QZSS C/A + L1C, QZSS C/A +
//   L1S) must show one transmitter's: code phase (C/A vs L1C), Doppler, spatial
//   signature; and L1C missing on a satellite that sends it (QZSS; a GPS PRN whose L1C
//   was tracked earlier) while L1C comes from others: a weak hint
// Findings go to Spoof as module hints (SpoofHint: held while they keep coming).

#include "pvt.hpp"
#include "receiver.hpp"
#include "spoof.hpp"

#include <array>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace gnss {

class XCheck {
public:
    void reset();
    static bool steps_selftest(std::string* why);   // the offset-step rule on randomized offset series
    double pos_tol_m = 300;
    // the broadcast offsets of every clock group (system time - GPS time, s; NAN = not
    // broadcast / not decoded), set before times() / timing()
    std::array<double, NUM_CLK> bcast{};
    // POSITION, before the combined fix: every system of meas solved alone (meas: before the
    // other exclusions - one-direction PRNs ...); the systems to leave out of the fix are
    // left_out() afterwards. station: lat / lon (deg) or nullptr; first: no fix yet
    void positions(const std::vector<Meas>& meas, const IonoUtc& iu, double t_guess, const Vec3* pos_guess, const double* station,
                   bool first);
    // (QZSS too while its time is off GPS's: it shares GPS's receiver clock and would pull the fix)
    bool left_out(Sys s) const { return out_[static_cast<size_t>(s)] || (s == Sys::QZSS && qz_out_); }
    std::string left_out_names() const;
    // the findings of positions(), once the decoder knows which systems really left the fix
    // (fix_meas: the fix's measurements - left_out() ones go only with enough of the others)
    void position_hints(const double* station, const std::vector<Meas>& fix_meas, std::vector<SpoofHint>* out);
    // TIME, after the combined fix (meas: its measurements, solved; all: those before the
    // systems were left out)
    void times(const Fix& f, const std::vector<Meas>& meas, const std::vector<Meas>& all, const IonoUtc& iu, const double* station,
               double t, std::vector<SpoofHint>* out);
    // known-position TIMING: no fix (too few satellites), the station known; n_rx = the
    // receive sample (FS units), t_guess = a GPS time near it (<= 0: from the transmit times)
    void timing(std::vector<Meas>& meas, const IonoUtc& iu, const double* station, double n_rx, double t, int need,
                std::vector<SpoofHint>* out);
    // no fix and no timing this second (its fact cleared)
    void no_timing() { tm_.ok = false; }
    // a gap in the input at t (Spoof::input_gap; told or inferred): a system's offset measured
    // while its channels' times settle after it is that gap's (straddles) and left out - the
    // offsets themselves can't move with a gap, so a step across it stays a finding; the time at
    // the station stepping AHEAD within an inferred gap's window is its re-anchor, once
    void input_gap(double t, bool told, unsigned coast_groups);
    // the station's time stepped AHEAD alike on every satellite (each one's step within twice its
    // limit of the median, 3+): samples lost upstream - Spoof::lost_samples; taken once
    bool take_lost(double* t, double* step_s) {
        if (lost_t_ < 0) return false;
        *t = lost_t_;
        *step_s = lost_s_;
        lost_t_ = -1;
        return true;
    }
    // ... one the fix's clock showed (Spoof::take_lost): an inferred gap whose re-anchor it is
    void lost_step(double t, unsigned coast_groups, double step_s) {
        input_gap(t, false, coast_groups);
        reanchored_ = true;
        anchor_ = step_s;
        anchor_t_ = t;
    }
    // cross-SIGNAL, from the receiver's channels and the satellites' signatures
    void signals(const Receiver& rx, const Spoof& sp, double t, std::vector<SpoofHint>* out);
    std::vector<std::pair<std::string, std::string>> facts() const;

private:
    struct SysFix {
        // h_free: its spread taken at any height; h_meas: at the height the other systems' own
        // fixes measured (no station location) - else the station's from the good fixes
        bool ok = false, far = false, flagged = false, h_free = false, h_meas = false;
        int n = 0, far_n = 0, near_n = 0;
        // its own fix (ok) or, with 2-3 satellites, its ranges' spread by its own clock (spread >= 0)
        double lat = 0, lon = 0, h = 0, hdop = 0, dist = -1, t_rx = 0, spread = -1;
        Vec3 pos;
    };
    std::array<SysFix, NUM_SYS> sf_{};
    std::array<bool, NUM_SYS> out_{};
    std::array<bool, NUM_SYS> tried_{};          // left_out() at the last decision ...
    std::array<bool, NUM_SYS> gone_{};           // ... and the systems with no satellite left in the fix
    // the station's height (its location has none): the median of the last good fixes' (near
    // the station, residuals small, no system flagged) - a spoofed compromise fix's 2358 m made
    // genuine QZSS's ranges "disagree by 376 m" at the station
    double h_ = 0;
    bool h_known_ = false;
    std::deque<double> hs_;
    void note_height(double h);
    // TIME: per clock group, the offset to the reference group (s) over the last fixes
    struct GroupTime {
        struct Off { double first, second, sig; };    // (t, offset, its standard error - SIG_RANGE_M x the fix's isb_dop)
        std::deque<Off> hist;
        int ref = -1;                                 // the reference group they are relative to
        int bad_n = 0;                                // fixes in a row off the broadcast
        double last = NAN, diff = NAN;                // the latest offset, its difference to the broadcast
        double step = 0, step_t = -1e9;               // the latest step and when (Host time)
        double pre = NAN, pre_sig = 0, step_sig = 0;  // the level it stepped from, its and the step's fixes' standard errors
        std::string step_txt;
    };
    std::array<GroupTime, NUM_CLK> gt_{};
    int comp_ = -1;                              // the systems in the last fix / timing solution (bits by Sys)
    int qz_bad_ = 0, gq_bad_ = 0;                // QZSS off GPS (GPS trusted) / GPS off QZSS (GPS's own fix far)
    bool qz_out_ = false;
    double qz_off_ = NAN;
    void offset(int g, int ref, double off, double sig, double t, std::vector<SpoofHint>* out);
    void steps(double t);
    void step_hints(double t, std::vector<SpoofHint>* out) const;
    // TIMING
    struct Timing {
        bool ok = false;
        int n = 0, groups = 0, need = 0;
        double t_rx = 0, n_rx = 0, drift = 0, rms = 0;
        bool have_drift = false;
        std::string sys, worst;
        double worst_m = 0;
    };
    Timing tm_;
    // per satellite its own receive-time estimate at the station (trx - its residual / c, at the
    // assumed height): the time's steadiness from the satellites in both solutions - a change of
    // the set (or of the height fitted) moved the solution's time itself by its residuals
    struct SatTime {
        double t_rx = 0, n_rx = 0, t = -1e9, h = 0;
    };
    std::map<int, SatTime> st_t_;
    double tm_drift_ = 0;
    std::map<int, int> kp_bad_;                  // -1 - clock group -> evaluations in a row its ranges disagreed
    double pend_jump_ = 0, pend_t_ = -1e9;       // a time step seen once, confirmed by the next solution
    double jump_ = 0, jump_t_ = -1e9;
    bool pend_common_ = false;                   // the pending step alike on every satellite
    // the latest gap's / lost step's re-anchor: a later step equal to it within ANCHOR_S is it too
    static constexpr double ANCHOR_S = 45;
    double anchor_ = NAN, anchor_t_ = -1e9;
    double lost_t_ = -1, lost_s_ = 0;            // take_lost
    struct XGap {
        double t;
        bool told;
        unsigned groups;   // the clock groups with channels that coasted through it
    };
    std::deque<XGap> gaps_;                      // input_gap, the last 3 minutes
    bool reanchored_ = false;                    // the station's time stepped ahead once in the latest inferred gap's window
    // group g's offset measured at t straddles a gap: told TOLD_FIX_S after it; inferred from 3 s
    // before it until the group's channels decoded their time again (GPS 6 s, GLONASS 2 s,
    // BeiDou 18 s, NavIC 12 s, Galileo 30 s; + 2 s) - g < 0: every group (the station's time)
    bool straddle(int g, double t) const;
    // SIGNALS: per satellite and check, evaluations in a row it failed
    struct Pair {
        int code_n = 0, dop_n = 0, dir_n = 0;
        double code_ns = 0, dop_hz = 0, rho = -1;
        double t = -1;
    };
    std::map<int, Pair> pairs_;
    std::map<int, double> l1c_seen_;             // satellite -> when its L1C was last tracked
    std::map<int, double> l1c_miss_;             // satellite -> since when its L1C is missing (C/A strong, slots free)
    std::string sig_fact_;
};

}  // namespace gnss
