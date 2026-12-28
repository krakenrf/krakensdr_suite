#pragma once

// Spoofing checks and the jamming verdict.
//
// The strongest test needs the array but neither its geometry nor its
// calibration: each satellite's spatial signature u (the main eigenvector of
// its de-spread covariance) - genuine satellites come from all over the sky,
// a terrestrial spoofer sends every PRN from ONE antenna, so its PRNs share
// one signature: |u_i^H u_j|^2 ~ 1 for all of them. A per-antenna phase or
// gain error multiplies every u alike and cancels in |u_i^H u_j|. With the
// ephemerides the satellites' predicted directions say which pairs should
// differ (two satellites close in the sky look alike too).
// An SBAS GEO is also checked alone: the array's geometry fitted on the
// ranging satellites' signatures at their orbits' directions predicts the
// GEO's from its MT9 / MT17 direction (a spoofer of the GEOs only, which sit
// too close together for the test above in many places).
// Satellites a search found with no slot to track them (the receiver's audit -
// a system short of slots: B1C beside a rich L1 sky) take part with the
// signature of their acquisition: in the one-direction test (alike to 0.97
// while no orbit gives their direction) and, an ephemeris / almanac giving it,
// in the GEOs' direction test.
//
// The rest work with one antenna: a second signal of a tracked PRN, a fix far
// from the station's location, satellites that should be below the horizon,
// Doppler residuals, transmit-time jumps, receiver clock jumps, GPS time
// against the PC's clock, RAIM residuals, unusually strong / uniform C/N0,
// signal levels that rise and fall together (one transmitter's path), an
// ephemeris that changed without a new issue of data, one system's time off
// the others', a GLONASS satellite on an FDMA channel its almanac doesn't give
// it; and what the modules report: navigation-message authentication
// (NavDec::auth - OSNMA ...) and their own findings (NavCtx::hints).

#include "kraken_plugin.hpp"
#include "monitor.hpp"
#include "pvt.hpp"
#include "receiver.hpp"

#include <deque>
#include <set>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace gnss {

struct SatInfo {
    int key = 0;                           // the satellite (gnss.hpp)
    bool have_dir = false, have_pos = false;
    double az = 0, el = 0;                 // predicted from its ephemeris (degrees)
    double sub_lat = 0, sub_lon = 0, alt_m = 0;
    // spatial signature: sum of normalised covariances (decaying, ~30 s)
    std::vector<cd> S;
    int sig_m = 0;
    double sig_n = 0, sig_q = 0;           // captures in it, the main eigenvalue's share
    double sig_t = -1;
    bool last_ok = false;
    std::vector<cd> u;                     // main eigenvector of S
    // the same of its second signal (L1C / L1S beside the ranging one: xsys.cpp compares them)
    std::vector<cd> S2, u2;
    int sig2_m = 0;
    double sig2_n = 0, sig2_q = 0, sig2_t = -1;
    // C/N0 history (1 Hz) and its best level (jamming: drops)
    std::deque<std::pair<double, double>> cn0;
    double best = 0;
    // the same while tracked steadily (5 s after the acquisition, the last 6 s
    // before a loss dropped): levels that move together
    std::deque<std::pair<double, double>> lvl;
    bool was_live = false;
    double lost_t = -1;                    // when it was last lost (tracked the second before, not now)
    // findings
    double second_t = -1;
    Receiver::Second second;
    bool below = false, alike = false, dop_bad = false, raim = false;
    // RAIM's outlier on a BOC side peak (spoof.cpp SIDE_*): the episode's first and last outlier (its
    // channel's ms(); -1 none), the start of its run of fixes that leave it out, when the tracker's guard
    // took it off (s; -1 not), the residual; out of the last fix
    double side_ms0 = -1, side_last_ms = -1, side_run0 = -1, side_t = -1, side_resid0 = 0, side_resid = 0;
    bool side_out = false;
    int time_jumps = 0;
    int geo_dop_n = 0;                     // SBAS: evaluations in a row its Doppler was off its orbit's
    double geo_dop = 0, geo_dop_tol = 0;   // ... by this much (Hz), and what its orbit's grade allows
    std::string alike_with;
    // the direction check (Spoof::direction): its live channel's carrier, whether it ranges,
    // whether its messages decode (SBAS)
    double carrier_hz = 0;
    bool ranging = false, decoded = false;
    // SBAS: its signature against the one the fitted array predicts from its orbit's direction
    bool dir_ok = false;                   // checked this evaluation
    double dir_rho = 0;                    // |a^H u|^2 / m (1 = the orbit's direction)
    double dir_az = 0, dir_el = 0, dir_off = -1;   // where it best fits (when rho < 0.5), degrees off the orbit's
    int dir_n = 0;                         // evaluations in a row it came from elsewhere
    // the audit (Receiver::acq_sigs): when its signature last came from a search with no slot to
    // track it; acq_only = not tracked and that recent - its direction (have_dir) then from an
    // ephemeris / almanac only, judged against the fitted array like a GEO's (direction())
    double acq_t = -1;
    bool acq_only = false;
    // tracked, no ephemeris yet: its direction from an almanac (degrees)
    bool have_alm_el = false;
    // first tracked (or found by the audit) while a jammer was on (Spoof::jam_now_): out of the
    // one-direction group until its data decodes - a jammer's energy acquired as satellites that
    // don't exist, all from its direction (a pulsed jammer, anti_jam off: "G16, S128, S130, J05
    // arrive from ONE direction" - SPOOFING LIKELY on a jammer)
    bool jam_acq = false;
    double alm_az = 0, alm_el = 0;
};

class Spoof {
public:
    void reset();
    double pos_tol_m = 300;
    void second_signal(const Receiver::Second& s);
    // clean: the satellite's own power outweighs the interference leaking into it
    void add_signature(int key, const std::vector<cd>& R, int m, double cn0, double t, bool clean);
    // ... of the satellite's second signal (not its ranging one)
    void add_signature_alt(int key, const std::vector<cd>& R, int m, double cn0, double t, bool clean);
    // ... of a satellite the audit found with no slot (carrier_hz: its nominal carrier)
    void add_signature_acq(int key, const std::vector<cd>& R, int m, double cn0, double t, bool clean, double carrier_hz);
    bool signature_ok(int key) const;
    // the band holds more than GPS C/A + SBAS (decoder.cpp): the per-system C/N0 drops in the
    // jamming verdict and their fact (with those two alone the GPS receiver's texts as they were)
    bool multi = false;
    // the receiving antennas form an array (array.hpp: known, 2+): the direction checks run
    // (the one direction, the GEOs' / audit's directions, the weak coherent in-band signal, the
    // Spoofer talker; xsys.cpp's two signals' directions) - else none
    bool array_on = true;
    // the array's antennas changed: every signature and the fitted geometry are another
    // array's - forgotten
    void array_changed();
    // A gap in the input at t (the decoder's clock; Receiver::gap_within): samples the host
    // dropped and told of (told), or a loss the receiver inferred (3+ satellites lost at once:
    // samples of unknown count missing). A gap explains only what it can (spoof_impl::straddles,
    // reanchor_ok; the rule in spoof.cpp): told - nothing but the evidence that straddles the cut
    // (a fix right after it, a bit-stream statistic whose span holds it); inferred - one common
    // step of the signals' time AHEAD, and the fixes until the channels re-anchored. Any step
    // back, unequal steps, the systems' offsets moving and GPS time ahead of this PC stay
    // findings. The C/N0 collapse on every satellite within GAP_HOLD_S after a gap is the gap's
    // (pre: how long before t the cut may have been - INF_PRE_S 3 s, a lost step's LOST_PRE_S)
    void input_gap(double t, bool told, const std::vector<int>& coast_keys = {}, double pre = 3);
    const SatInfo* sat(int key) const;
    // a second signal of the satellite's PRN found lately (the "two signals of one PRN" finding)
    bool second_now(int key) const;
    void fix(const Fix& f, double t_s, const Fix* prev, double prev_t_s);
    // GPS time minus this PC's clock at t; late_s: how far the decoder runs behind its input then
    // (GPS behind the PC by up to that is the pipeline's)
    void pc_clock(double diff_s, double t, double late_s = 0);
    // a forward step of every signal's time alike at t (xsys.cpp's timing solution, or the fix's
    // clock - take_lost): what samples lost upstream look like, and a spoofer stepping every signal
    // ahead at once is the same to a receiver with no clock of its own (GPS ahead of this PC is
    // its bound). An inferred gap anchored on that step, counted (the "Input" fact). true: new
    bool lost_samples(double t, double step_s, const std::vector<int>& coast_keys);
    bool take_lost(double* t, double* step_s);
    // the first sign of it: 2+ channels' times jumped ahead by one step, none otherwise (also run
    // by evaluate; the decoder runs it before a fix's measurements are chosen)
    void first_sign(const Receiver& rx, double t);
    // a channel that coasted through an inferred gap / lost step and hasn't re-anchored: its time
    // is the one kept from before - out of the fix until it decodes its time again
    bool coasting(int key) const;
    // a channel's latest time jump explained by a gap: a lost step's / inferred gap's re-anchor
    // (SBAS's message timing modulo 1 s), or a told gap's coast slip (TOLD_SLIP_S)
    bool reanchor_ch(const Channel* c);
    // one registered (by any of them) since the last call: xsys.cpp's station time re-anchors on it
    bool take_registered(double* t, double* step_s);
    // one system's transmit times off the others' (decoder.cpp's consistency test)
    void system_time(const std::string& what, double t);
    // a module's finding (NavCtx::hints): scored like the checks below while it keeps coming
    void hint(const SpoofHint& h, double t);
    // a decoder learnt who a satellite is (GLONASS: its slot): its entry moves over
    void rekey(int old_key, int new_key);
    // once a second
    void evaluate(const Receiver& rx, const Fix* f, const std::vector<Meas>* meas, const double* station, const Monitor& mon,
                  double t, int m);
    std::string sat_flags(int key) const;
    std::vector<std::pair<std::string, std::string>> sat_detail(int key) const;
    std::vector<std::pair<std::string, std::string>> facts() const;
    std::vector<kp::Talker> talkers();
    std::string verdict() const;
    std::vector<std::string> events;
    int score() const { return score_; }
    // the elevation (degrees) up to which azimuth-only steering on the array fitted on the
    // satellites (kraken_doa's MUSIC on a horizontal array) still finds a satellite's azimuth
    // within 10 deg - the last good fit's, kept 5 min; -1 = none to judge it by. *n_sats: the
    // satellites it was fitted on
    double zenith_fit(int* n_sats = nullptr) const {
        const bool ok = zen_t_ > -1e8 && t_ - zen_t_ < ZEN_KEEP_S && arr_zen_ >= 0;
        if (n_sats) *n_sats = ok ? zen_n_ : 0;
        return ok ? arr_zen_ : -1;
    }
    // how well the satellite's signature fits a source at the HORIZON on that array (max over
    // azimuths of |a^H u|^2 / m |u|^2, 1 = one): a satellite above the zenith limit whose signal
    // comes from low down (a spoofer's copy, a reflection) has a bearing after all. -1 = can't
    // tell: no fit, no fresh signature, or an array whose genuine high satellites fit the
    // horizon too (zenith_of's *hmax >= 0.6)
    double horizon_fit(int key) const;
    // the error (deg) of the azimuth-only bearing kraken_doa's MUSIC would give a satellite at
    // (az, el) on that array (a line array's mirror counts as right); -1 = no fit
    double azimuth_error(double az, double el) const;
    // zenith_of for any array (east / north positions m, phase offsets rad, K = 2 pi f / c):
    // 2-deg steps, <= 80; -1 = it fails at the horizon already (no geometry to judge by).
    // *hmax: the best horizon fit of a source above that limit
    static double zenith_of(const std::vector<double>& x, const std::vector<double>& y, const std::vector<double>& c, double K,
                            double* hmax = nullptr);

private:
    struct Check {
        std::string key, text;
        int weight = 0;
        double since = -1, last = -1, told = -1e9;
        bool counted = false;   // (in the score: a time jump once JUMP_YOUNG_S old)
    };
    std::map<int, SatInfo> sats_;            // by satellite key
    std::deque<double> gap_t_;   // seconds most satellites dropped at once (the last minute)
    std::deque<double> jam_t_;   // seconds the monitor saw interference (the last minute)
    std::deque<std::pair<double, double>> pw_;   // the band's power over the receiver's floor, dB (Monitor), a second each
    std::map<std::string, Check> checks_;   // active findings
    int raim_key_ = 0;                      // the satellite the RAIM finding names
    double raim_ok_t_ = -1;                 // ... consistent again since (s; -1 not)
    int score_ = 0;
    std::string verdict_ = "no data yet", jam_ = "", levels_ = "", drops_ = "";
    double pc_diff_ = 0, pc_t_ = -1, pc_late_ = 0;
    std::deque<std::pair<double, double>> lost_;   // lost_samples: (t, step s), the last hour
    double lost_pend_ = 0, lost_pend_t_ = -1;       // the fix's common clock step (take_lost)
    double lost_reg_t_ = -1;                        // take_registered
    std::string systime_;
    double systime_t_ = -1;
    struct Hint {
        SpoofHint h;
        double t = -1;
    };
    std::map<std::string, Hint> hints_;     // by check + satellite
    std::string auth_;                      // the authentication fact ("" until a decoder authenticates)
    double pos_bad_s_ = 0, dist_m_ = -1;
    double clk_jump_ = 0, clk_jump_t_ = -1, drift_jump_ = 0, drift_jump_t_ = -1;
    double coll_t_ = -1;                    // C/N0 down >= 6 dB on every satellite since (COLL_HOLD_S)
    double in_gap_t_ = -1;                  // input_gap: the latest (-1: none)
    struct InGap {
        double t;
        bool told;
        double anchor;                      // an inferred one's common forward re-anchor (NaN: none yet)
        std::set<int> coast;                // an inferred one's channels that coasted through it, still to re-anchor
        double pre;                         // how long before t its cut may have been
    };
    std::deque<InGap> in_gaps_t_;           // ... the last 3 minutes
    int in_gaps_ = 0, in_gaps_told_ = 0;    // ... how many (the Spoofing facts)
    std::map<int, int> tj_base_;            // per satellite: its transmit-time jumps a gap explains
    bool gap_recent() const;                // the C/N0 collapse's window
    bool straddled(const std::string& key, double t) const;   // key's evidence at t straddles a gap (spoof_impl::straddles)
    bool reanchor(double t, double jump_s);  // a time step an inferred gap explains (the common forward one)
    bool settling() const;                  // a gap's straddle window is open now (said in the facts)
    std::vector<int> group_;                // satellites (keys) sharing one signature
    double group_rho_ = 0, group_sep_ = 0;
    std::vector<cd> group_cov_;
    int group_m_ = 0;
    double t_ = 0;
    bool jam_now_ = false;                  // the monitor reports a jammer (JAM_ACQ_JN_DB+, not an in-band signal's level / DME)
    std::string last_verdict_;
    // the array fitted on the ranging satellites (direction()): per antenna its position in
    // the horizontal plane relative to antenna 0 (east, north, m) and phase offset (rad)
    std::vector<double> arr_x_, arr_y_, arr_c_;
    int arr_m_ = 0, arr_n_ = 0;            // antennas, satellites it was fitted on (0 = no usable fit)
    double arr_coh_ = 0, arr_t_ = -1e9;    // its worst antenna's coherence, when fitted
    double arr_zen_ = -1, zen_hmax_ = 1;  // zenith_of() of the last good fit
    std::vector<double> zen_x_, zen_y_, zen_c_;   // the fit it was worked out on
    mutable std::vector<cd> zen_a_;        // its azimuth-only steering grid (azimuth_error)
    double zen_k_ = 0, zen_t_ = -1e9;      // ... its carrier's wavenumber, when it was last good
    int zen_n_ = 0;
    static constexpr double ZEN_KEEP_S = 300;
    void flag(const std::string& key, int weight, const std::string& text);
    // (a finding whose evidence straddles a gap in the input: none - input_gap)
    void spatial(int m);
    void direction(int m);
};

}  // namespace gnss
