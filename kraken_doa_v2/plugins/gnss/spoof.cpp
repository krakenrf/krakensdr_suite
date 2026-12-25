// Spoofing checks and the jamming verdict (spoof.hpp)

#include "spoof.hpp"
#include "linalg.hpp"
#include "signals.hpp"

#include <algorithm>
#include <random>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace gnss {

// a namespace of the file's own inside the anonymous one: tools/gnss_gen.cpp
// #includes plugin .cpp files into one translation unit, where every file's
// anonymous namespace is the same one (fmt / median: gnss.hpp)
namespace {
namespace spoof_impl {

constexpr double SIG_TAU_S = 30;       // a signature's memory
constexpr double ALIKE_RHO = 0.9;      // |u_i^H u_j|^2 at least this = the same direction
constexpr double SEP_DEG = 25;         // ... while their predicted directions are this far apart
constexpr double CHECK_HOLD_S = 15;    // a finding stays this long after it was last seen
// ... but the RAIM finding alone ends when its satellite is gone, or in the fix again with a residual
// under RAIM_OK_M for RAIM_CLEAR_S (the hold lets findings seen seconds apart add up; with no other
// finding it has nothing to add to: E28 on the roof was out of one fix and "suspicious" stood 15 s.
// Not merely "not left out": a satellite 146 m off read 41-42 m in a fix of 3 Galileo satellites -
// left out, kept, left out again - and the row went and came every few seconds)
constexpr double RAIM_OK_M = 30, RAIM_CLEAR_S = 3;
// RAIM and a BOC side peak (E1, B1C, L1C): a channel locked on a side peak of its own signal ranges
// its side peak's distance off (BOC(1,1): 0.5 chip, 146.5 m; the fix absorbs part of it - its
// residual is what's left). The tracker's guard (receiver.cpp SIDE_*) takes it off, at ~30 dB-Hz
// seconds later: the roof's E28 (acquired 12 s before, 31.8 dB-Hz) out of the fix at +126 m, off a side
// peak 0.9 s after; E32 (fading, 104 s tracked) +74 m, off 0.2 s after; E06 (28 s tracked, ~34 dB-Hz)
// +60 / +91 / +69 m over 4 s, taken off a side peak three times in 8 s (with PLL slips), its secondary
// code lost 16 s later - a channel that keeps landing on side peaks. So a BOC satellite out of the fix
// by up to its side peak + SIDE_FIT_M, young (tracked < SIDE_YOUNG_S) or weak (< SIDE_CN0), is no
// spoofing sign while its guard is at work: SIDE_WAIT_S from the outlier's start or from the guard's
// last jump off a side peak, whichever is later (a jump from SIDE_PRE_S before the outlier on names it
// a tracking fault in the satellite's details); still out once the guard proves its main peak after
// that and after this run of fixes that leave it out began (E06 was back in the fix between its
// jumps: a main peak proven there says nothing of its next slip), or SIDE_WAIT_S with no jump -> the
// RAIM sign as before. Gone before: nothing (no longer there).
// An established strong satellite pulled off is signed at once as before. (A code lift-off over a
// young or weak BOC satellite that makes its guard jump would be held so too: a spoofer's copies come
// stronger than the sky's, and the other signs stand)
constexpr double SIDE_FIT_M = 30, SIDE_YOUNG_S = 60, SIDE_CN0 = 35;
constexpr double SIDE_PRE_S = 2, SIDE_WAIT_S = 5;
constexpr double SIDE_SHOW_S = 120;    // the details name it this long
// a RAIM outlier that may be a side peak of its own BOC signal: side_m its side peak's distance (0: not
// BOC), the residual, young / its C/N0
bool side_fits(double side_m, double resid, bool young, double cn0) {
    return side_m > 0 && std::fabs(resid) <= side_m + SIDE_FIT_M && (young || cn0 < SIDE_CN0);
}
// ... held (no sign) now? Its channel's ms() now, at the episode's first outlier, at this run of
// outliers' first, at the guard's last jump off a side peak, at its main peak last proven
bool side_held(double ms, double ms0, double run0, double jump_ms, double main_ms) {
    const double ref = std::max(ms0, jump_ms);   // (the outlier's start or the guard's last jump)
    return main_ms < std::max(ref, run0) && ms - ref < SIDE_WAIT_S * 1000;
}
// a time jump counts (the score, an event, the facts) once this old: the jumps decoded right after an
// untold cut come before the gap is inferred (three satellites lost - LOSS_MS after the cut):
// SBAS's message timing re-synced 0.4 s after a 0.8 s cut and the third loss came 1.3 s later
// (the governor shedding, the L1 tap capture) - the finding counted for a second
constexpr double JUMP_YOUNG_S = 2;
bool jump_key(const std::string& k) { return k == "tjump" || k == "tjump1" || k == "replay" || k == "clock" || k.rfind("m|sbas_cycle|", 0) == 0; }
constexpr double SECOND_HOLD_S = 90;
// the C/N0 drop on every satellite an interference without a line explains, plus this (dB): more
// is something else - lost samples, the antenna (the Jamming verdict)
constexpr double DROP_MARGIN = 6;
// a system is named from its satellites' C/N0 ("C/N0 down most on ...") only with this many tracked:
// on the 20-minute clean tap capture BeiDou B1C's 2 satellites' median drop reached 5.5 dB (one low
// satellite fading) and would have been named 7 s; with 3+ (Galileo, GPS, SBAS) it stayed <= 4.0 dB
constexpr int SYS_MIN_N = 3;
// "C/N0 down on every satellite" needs this many tracked: the median drop of 3 reached 6.7 dB on a
// clean GLONASS G1 sky (3 satellites at 33-52 dB-Hz, >= 6 dB for 2.0 s; >= 4 dB for 12.8 s) and
// 5.4 dB on L1 (3 of 16, 20 minutes); of 4 or more it stayed <= 5.0 dB (L1), 3.2 (B1I) ...
constexpr int COLL_MIN_N = 4;
// ... and, with no interference to explain it, held this long (twice the G1 fade's 2 s)
constexpr double COLL_HOLD_S = 4;
// ... and makes "⚠ JAMMED" only with an interference the monitor measures at J/N >= this (or a
// line): the clean captures' windows read J/N <= +2.9 dB, but none for the START_N evaluations an
// interference without a line needs (monitor.cpp)
constexpr double SYS_JAM_JN = 0;
// ... and only while another system's median drop stays under this (the system least down: a
// collapse on every system - the roof Pi starved, "C/N0 down most on GPS 35.0 dB (the others' up
// to 30.4 dB)" - names none; clean skies' medians of 3+ signals stay <= 5.4 dB)
constexpr double SYS_OTHER_MAX_DB = 6;
// a forward step of the fix's clock between fixes whose residuals stayed (rms within 3x the last
// one's, or this) is common to every satellite: samples lost upstream (lost_samples)
constexpr double LOST_RMS_M = 50;
// ... up to this (a common step of a second or more with every satellite still tracked is no
// block of samples lost: a gap told or seen explains it, or it stays a finding)
constexpr double LOST_MAX_S = 1;
// a gap in the input (input_gap): no C/N0-collapse verdict for GAP_HOLD_S after it
constexpr double GAP_HOLD_S = 15;
// What a gap can explain, and nothing more (Spoof::input_gap). TOLD (the samples missing are
// known): the receiver's sample clock counts them (Receiver::gap), so no comparison across time
// needs a pause; void is only evidence that STRADDLES the cut - a fix within TOLD_FIX_S after it
// (the coasting loops settle), and a module's bit-stream statistic whose span holds the cut
// (stream_span: CRC / Hamming rates over the last 20 messages, preamble cycles, frame orders, the
// OSNMA pages). INFERRED (three or more satellites lost at once; n unknown, >= 0): missing samples
// only make the sample clock LAG the signals, so their time may step AHEAD against it - by one
// amount common to every satellite and system, as each channel decodes its time again (GPS / QZSS
// 6 s, GLONASS 2 s, BeiDou B1C 18 s, Galileo 30 s): allowed is that one common forward step
// (reanchor_ok, REANCHOR_TOL), and a fix's evidence is void from INF_PRE_S before the gap (the
// loss is seen up to that late) while a channel that coasted through it hasn't re-anchored (its
// time jumped, or it was lost; INF_FIX_S at most; the inter-system offsets per system -
// xsys.cpp). A takeover that loses every satellite leaves no channel to settle: its fixes count
// at once. A forward step common to every satellite and system with no gap told or seen
// (one 16384-sample block lost upstream: +6827.6 us) is itself such a gap, anchored on that step
// (lost_samples). Never the gap's: any step BACK, a forward step that differs
// between satellites, the systems' offsets moving, GPS time AHEAD of this PC, and what is measured
// at one instant (one direction, below the horizon, levels, the GEOs' and the audit's directions)
constexpr double TOLD_FIX_S = 2;
constexpr double INF_PRE_S = 3;
// a lost step seen first in the channels' own times (lost_samples): its cut was up to a frame
// before (GPS 6 s; GLONASS's string sync took 8.4 s to come back after a 20 ms cut of the G1 tap
// capture)
constexpr double LOST_PRE_S = 10;
constexpr double INF_FIX_S = 32;
constexpr double REANCHOR_TOL_S = 2e-3;

// the class of a finding's key: 0 live, 1 a fix's (straddled while the loops / times settle),
// 2 a bit stream's statistic over *span seconds
int gap_class(const std::string& key, double* span) {
    struct S { const char* k; double span; };
    static const S stream[] = {{"m|sbas_crc|", 22}, {"m|sbas_cycle|", 62}, {"m|glo_ham|", 42}, {"m|irn_sf_order|", 50},
                               {"m|cnav2_lnav|", 20}, {"m|osnma_absent|", 62}, {"auth", 62}, {"together", 42},
                               {"rise", 16}};
    static const char* const fix[] = {"drift", "systime", "raim", "resid", "doppler", "position", "second", "geodop", "pcclock", "m|x"};
    *span = 0;
    if (key.rfind("m|xkp_back|", 0) == 0) return 0;   // (time back: no gap's)
    for (const S& s : stream)
        if (key.rfind(s.k, 0) == 0) {
            *span = s.span;
            return 2;
        }
    for (const char* k : fix) {
        const std::string ks(k);
        if (key == ks || key.rfind(ks + (ks.back() == 'x' ? "" : "|"), 0) == 0) return 1;
    }
    return 0;
}
// evidence of `key` found at t, against a gap at g (told or inferred; coasting: a channel that
// coasted through an inferred one still to re-anchor)
bool straddles(const std::string& key, double t, double g, bool told, bool coasting, double pre = INF_PRE_S) {
    double span = 0;
    const int c = gap_class(key, &span);
    if (c == 1)
        return told ? t >= g && t <= g + TOLD_FIX_S : t >= g - pre && t <= g + INF_FIX_S && (t <= g || coasting);
    if (c == 2) return told ? g >= t - span - 1 && g <= t : g >= t - span - INF_PRE_S && g <= t + pre;
    return false;
}
// a time step of jump_s at t: the inferred gap at g's common forward re-anchor (*anchor: its step,
// NaN until the first)?
bool reanchor_ok(double t, double jump_s, double g, bool told, double* anchor, double pre = INF_PRE_S) {
    if (told || jump_s <= 0 || t < g - pre || t > g + INF_FIX_S) return false;
    if (!std::isfinite(*anchor)) {
        *anchor = jump_s;
        return true;
    }
    return std::fabs(jump_s - *anchor) <= REANCHOR_TOL_S + 0.02 * *anchor;
}
// the audit's satellites (found, no slot): a signature this fresh counts (each is found again every
// ~2 s - the passes' other searches come first) ...
constexpr double ACQ_FRESH_S = 20;
// ... and one without an orbit for its direction is alike to this: it stays so for good (a tracked
// satellite gets its ephemeris within a minute); four satellites within ~12 deg of each other -
// 0.9 on the 0.08 m test array - happen in a rich sky now and then, within ~6 deg (0.97) hardly,
// and one transmitter's PRNs read 0.99 - 1.00
constexpr double ALIKE_RHO_ACQ = 0.97;
constexpr double ALM_MAX_S = 3 * 86400.0;   // an almanac this old at most gives a direction (receiver.cpp's)
// a jammer this strong (J/N, dB) on when a satellite is first tracked / found: it waits for its
// data before it counts in the one-direction test (a spoofer's PRNs carry data; a jammer's
// false acquisitions don't). A spoofer's own sum of PRNs reads ~-3 dB
constexpr double JAM_ACQ_JN_DB = 6;
// an inclined geosynchronous orbit's north-south speed at 15 deg: OMEGA_E x 42164 km x sin 15 deg
constexpr double GSO_NS_MS = 7.2921151467e-5 * 42164e3 * 0.25881904510252074;

// angle (deg) between two directions given as az / el
double sep_deg(double az1, double el1, double az2, double el2) {
    const double d = M_PI / 180;
    const double c = std::sin(el1 * d) * std::sin(el2 * d) + std::cos(el1 * d) * std::cos(el2 * d) * std::cos((az1 - az2) * d);
    return std::acos(std::clamp(c, -1.0, 1.0)) / d;
}

}  // namespace spoof_impl
}  // namespace

namespace {
namespace spoof_impl {

// BOC(1,1)'s power spectrum at x = f / fc: sinc^2(x) tan^2(pi x / 2) (its main lobes at ~+-0.8 fc)
double boc11_psd(double x) {
    const double sc = std::fabs(x) < 1e-9 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
    if (std::fabs(std::cos(M_PI * x / 2)) < 1e-9) return 4 / (M_PI * M_PI * x * x);   // (tan x sin 2x = 2 sin^2 x at pi / 2)
    const double t = std::tan(M_PI * x / 2);
    return sc * sc * t * t;
}
// a signal's power spectrum at f (Hz from its carrier) over its own peak (BPSK: sinc^2(f / fc));
// >= 0.5 = its main lobe
double psd_rel(Mod mod, double chip_hz, double f) {
    const double x = f / chip_hz;
    if (mod == Mod::BPSK) {
        const double sc = std::fabs(x) < 1e-9 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
        return sc * sc;
    }
    static const double peak = [] {
        double mx = 0;
        for (int i = 1; i < 2000; i++) mx = std::max(mx, boc11_psd(i * 0.001));
        return mx;
    }();
    return boc11_psd(x) / peak;
}

}  // namespace spoof_impl
}  // namespace

void Spoof::reset() {
    sats_.clear();
    gap_t_.clear();
    jam_t_.clear();
    jam_now_ = false;
    checks_.clear();
    score_ = 0;
    verdict_ = "no data yet";
    jam_.clear();
    levels_.clear();
    drops_.clear();
    pc_t_ = -1;
    systime_t_ = -1;
    hints_.clear();
    auth_.clear();
    pos_bad_s_ = 0;
    dist_m_ = -1;
    clk_jump_t_ = drift_jump_t_ = -1;
    coll_t_ = -1;
    in_gap_t_ = -1;
    in_gaps_t_.clear();
    in_gaps_ = in_gaps_told_ = 0;
    tj_base_.clear();
    group_.clear();
    group_cov_.clear();
    last_verdict_.clear();
    events.clear();
    arr_n_ = arr_m_ = 0;
    arr_t_ = -1e9;
    arr_zen_ = -1;
    zen_hmax_ = 1;
    zen_t_ = -1e9;
    zen_n_ = 0;
    zen_x_.clear();
    zen_a_.clear();
}

void Spoof::flag(const std::string& key, int weight, const std::string& text) {
    using namespace spoof_impl;
    if (key.rfind("m|", 0) != 0 && straddled(key, t_)) return;
    Check& c = checks_[key];
    if (c.since < 0) c.since = t_;
    c.key = key;
    c.last = t_;
    c.weight = weight;
    c.text = text;
}

void Spoof::second_signal(const Receiver::Second& s) {
    SatInfo& v = sats_[s.key];
    v.key = s.key;
    if (s.found) {
        v.second = s;
        v.second_t = s.t;
    }
}

void Spoof::add_signature(int key, const std::vector<cd>& R, int m, double cn0, double t, bool clean) {
    using namespace spoof_impl;
    SatInfo& v = sats_[key];
    v.key = key;
    std::vector<cd> u;
    const double q = main_vec(R, m, &u);
    double lam = 0;   // u^H R u
    for (int a = 0; a < m; a++)
        for (int b = 0; b < m; b++)
            lam += (std::conj(u[static_cast<size_t>(a)]) * R[static_cast<size_t>(a * m + b)] * u[static_cast<size_t>(b)]).real();
    v.last_ok = clean && lam > 0 && q >= 0.4 && cn0 >= 30;
    if (!v.last_ok) return;
    if (v.sig_m != m) {
        v.S.assign(static_cast<size_t>(m * m), 0.0);
        v.sig_m = m;
        v.sig_n = 0;
    }
    const double k = v.sig_t >= 0 ? std::exp(-(t - v.sig_t) / SIG_TAU_S) : 0.0;
    for (size_t i = 0; i < v.S.size(); i++) v.S[i] = k * v.S[i] + R[i] / lam;
    v.sig_n = k * v.sig_n + 1;
    v.sig_t = t;
    v.sig_q = main_vec(v.S, m, &v.u);
}

void Spoof::add_signature_alt(int key, const std::vector<cd>& R, int m, double cn0, double t, bool clean) {
    using namespace spoof_impl;
    SatInfo& v = sats_[key];
    v.key = key;
    std::vector<cd> u;
    const double q = main_vec(R, m, &u);
    double lam = 0;
    for (int a = 0; a < m; a++)
        for (int b = 0; b < m; b++)
            lam += (std::conj(u[static_cast<size_t>(a)]) * R[static_cast<size_t>(a * m + b)] * u[static_cast<size_t>(b)]).real();
    if (!(clean && lam > 0 && q >= 0.4 && cn0 >= 30)) return;
    if (v.sig2_m != m) {
        v.S2.assign(static_cast<size_t>(m * m), 0.0);
        v.sig2_m = m;
        v.sig2_n = 0;
    }
    const double k = v.sig2_t >= 0 ? std::exp(-(t - v.sig2_t) / SIG_TAU_S) : 0.0;
    for (size_t i = 0; i < v.S2.size(); i++) v.S2[i] = k * v.S2[i] + R[i] / lam;
    v.sig2_n = k * v.sig2_n + 1;
    v.sig2_t = t;
    v.sig2_q = main_vec(v.S2, m, &v.u2);
}

void Spoof::add_signature_acq(int key, const std::vector<cd>& R, int m, double cn0, double t, bool clean, double carrier_hz) {
    add_signature(key, R, m, cn0, t, clean);
    SatInfo& v = sats_[key];
    if (!v.last_ok) return;
    v.acq_t = t;
    v.jam_acq = jam_now_;   // (the audit's satellites decode nothing: found under a jammer, left out while it lasts)
    v.carrier_hz = carrier_hz;
    v.ranging = true;
}

void Spoof::array_changed() {
    for (auto& [k, v] : sats_) {
        v.S.clear();
        v.u.clear();
        v.sig_m = 0;
        v.sig_n = v.sig_q = 0;
        v.sig_t = -1;
        v.last_ok = false;
        v.S2.clear();
        v.u2.clear();
        v.sig2_m = 0;
        v.sig2_n = v.sig2_q = 0;
        v.sig2_t = -1;
        v.alike = false;
        v.alike_with.clear();
        v.dir_ok = false;
        v.dir_n = 0;
    }
    group_.clear();
    group_cov_.clear();
    group_m_ = 0;
    arr_n_ = arr_m_ = 0;
    arr_t_ = -1e9;
    arr_zen_ = -1;
    zen_hmax_ = 1;
    zen_t_ = -1e9;
    zen_n_ = 0;
    zen_x_.clear();
    zen_a_.clear();
}

bool Spoof::signature_ok(int key) const {
    auto it = sats_.find(key);
    return it != sats_.end() && it->second.last_ok;
}

const SatInfo* Spoof::sat(int key) const {
    auto it = sats_.find(key);
    return it == sats_.end() ? nullptr : &it->second;
}

bool Spoof::second_now(int key) const {
    const SatInfo* v = sat(key);
    return v && v->second_t >= 0 && t_ - v->second_t < spoof_impl::SECOND_HOLD_S;
}

void Spoof::fix(const Fix& f, double t_s, const Fix* prev, double prev_t_s) {
    if (!prev || !prev->ok) return;
    const double ds = t_s - prev_t_s;
    if (ds <= 0 || ds > 30) return;
    // GPS time must advance with the sample clock (the oscillator's few ppm aside)
    const double dg = wrap_week(f.t_rx - prev->t_rx);
    const double pred = ds * (1 - prev->drift_hz / L1_HZ);
    const double jump = dg - pred;
    if (std::fabs(jump) > 50e-6 + 20e-6 * ds) {
        clk_jump_ = jump;
        clk_jump_t_ = t_;
        // (ahead, and every range still agrees: the step is common - samples lost upstream)
        if (jump > 0 && jump < spoof_impl::LOST_MAX_S && f.rms <= std::max(3 * prev->rms, spoof_impl::LOST_RMS_M)) {
            lost_pend_ = jump;
            lost_pend_t_ = t_;
        }
    }
    // and the oscillator drifts slowly (a TCXO: ~0.01 ppm / s)
    if (f.have_vel && prev->have_vel) {
        const double dd = (f.drift_hz - prev->drift_hz) / L1_HZ * 1e6;
        if (std::fabs(dd) > 0.05 * std::max(1.0, ds)) {
            drift_jump_ = dd;
            drift_jump_t_ = t_;
        }
    }
}

void Spoof::input_gap(double t, bool told, const std::vector<int>& coast_keys, double pre) {
    in_gap_t_ = t;
    const std::set<int> coast(coast_keys.begin(), coast_keys.end());
    in_gaps_t_.push_back({t, told, NAN, told ? std::set<int>{} : coast, pre});
    while (!in_gaps_t_.empty() && t - in_gaps_t_.front().t > 180) in_gaps_t_.pop_front();
    in_gaps_++;
    if (told) in_gaps_told_++;
    gap_t_.push_back(t);   // (the levels-together test's whole-signal gaps)
    // what was found since that straddles it (a time jump: judged again at the next evaluation)
    for (auto it = checks_.begin(); it != checks_.end();)
        if (spoof_impl::straddles(it->first, it->second.last, t, told, !coast.empty(), pre) ||
            ((it->first == "clock" || it->first == "replay" || it->first == "tjump" || it->first == "tjump1") && it->second.last >= t - pre))
            it = checks_.erase(it);
        else ++it;
    for (auto it = hints_.begin(); it != hints_.end();)
        if (spoof_impl::straddles("m|" + it->first, it->second.t, t, told, !coast.empty(), pre)) it = hints_.erase(it);
        else ++it;
    if (systime_t_ >= 0 && spoof_impl::straddles("systime", systime_t_, t, told, !coast.empty(), pre)) systime_t_ = -1;
    if (pc_t_ >= 0 && pc_diff_ < 0 && spoof_impl::straddles("pcclock", pc_t_, t, told, !coast.empty(), pre)) pc_t_ = -1;
}

bool Spoof::gap_recent() const { return in_gap_t_ >= 0 && t_ - in_gap_t_ < spoof_impl::GAP_HOLD_S; }

bool Spoof::straddled(const std::string& key, double t) const {
    for (const InGap& g : in_gaps_t_)
        if (spoof_impl::straddles(key, t, g.t, g.told, !g.coast.empty(), g.pre)) return true;
    return false;
}

bool Spoof::reanchor(double t, double jump_s) {
    for (InGap& g : in_gaps_t_)
        if (spoof_impl::reanchor_ok(t, jump_s, g.t, g.told, &g.anchor, g.pre)) return true;
    return false;
}

bool Spoof::settling() const {
    for (const InGap& g : in_gaps_t_)
        if (t_ >= g.t && t_ <= g.t + (g.told ? spoof_impl::TOLD_FIX_S : spoof_impl::INF_FIX_S) && (g.told || !g.coast.empty())) return true;
    return false;
}

void Spoof::pc_clock(double diff_s, double t, double late_s) {
    pc_diff_ = diff_s;
    pc_t_ = t;
    pc_late_ = std::max(0.0, late_s);
}

bool Spoof::lost_samples(double t, double step_s, const std::vector<int>& coast_keys) {
    if (!(step_s > 0) || step_s >= spoof_impl::LOST_MAX_S || reanchor(t, step_s)) return false;   // (a gap's re-anchor: that gap's)
    input_gap(t, false, coast_keys, spoof_impl::LOST_PRE_S);
    in_gaps_t_.back().anchor = step_s;
    lost_reg_t_ = t;
    lost_.push_back({t, step_s});
    while (!lost_.empty() && t - lost_.front().first > 3600) lost_.pop_front();
    return true;
}

bool Spoof::take_registered(double* t, double* step_s) {
    if (lost_reg_t_ < 0 || lost_.empty()) return false;
    *t = lost_reg_t_;
    *step_s = lost_.back().second;
    lost_reg_t_ = -1;
    return true;
}

// a channel's latest time jump as a step of its transmit time (SBAS's "message timing" is the
// messages' place on the receiver's clock: the other sign)
static double tx_jump(const Channel* c) {
    const double j = c->nav ? c->nav->last_jump_s : 0;
    return c->sys() == Sys::SBAS && std::fabs(j) < 1 ? -j : j;
}
// ... which tells the step only modulo 1 s (messages every second: a 0.8 s cut reads -0.2 s, a
// 2.5 s one +-0.5 s; its time against GPS time jumps by whole seconds)
static bool tx_jump_mod1(const Channel* c) { return c->sys() == Sys::SBAS && c->nav && std::fabs(c->nav->last_jump_s) < 1; }
// two satellites' whole-second jumps the same step (a replay moves every satellite of a system alike;
// B-CNAV1 / NavIC L1 / CNAV-2 frames are 18 s, LNAV subframes 6 s: whole steps, ms apart at most)
constexpr double REPLAY_SAME_S = 0.002;
// one system's satellites' whole-second jumps (key, step): a replay's step = the most of them within
// REPLAY_SAME_S of one another, two at least
static bool replay_step(const std::vector<std::pair<int, double>>& v, double* step) {
    size_t best = 0, at = 0;
    for (size_t i = 0; i < v.size(); i++) {
        size_t k = 0;
        for (const auto& o : v) k += std::fabs(o.second - v[i].second) <= REPLAY_SAME_S;
        if (k > best) best = k, at = i;
    }
    if (best < 2) return false;
    *step = v[at].second;
    return true;
}
// randomized: a replay (2..12 satellites by one step of 1..7200 s, +-0.5 ms each, among others'
// own jumps) is found with its step; lone jumps (1..6 satellites, each its own step - a misread
// SOH / TOI moves a satellite by 18 s x a wrong count: steps 18 s apart at least) never
static bool replay_selftest(std::string* why) {
    uint64_t z = 0x853C49E6748FEA9Bull;
    auto u = [&z]() {
        z ^= z << 13;
        z ^= z >> 7;
        z ^= z << 17;
        return static_cast<double>(z >> 11) / 9007199254740992.0;
    };
    int bad = 0;
    for (int i = 0; i < 20000; i++) {
        std::vector<std::pair<int, double>> v;
        const bool rep = i % 2 == 0;
        const double st = (u() < 0.5 ? -1 : 1) * (1 + u() * 7199);
        const int nl = static_cast<int>(u() * (rep ? 3 : 6)) + (rep ? 0 : 1);
        std::vector<double> used;
        for (int k = 0; k < nl; k++) {
            double j;
            do j = (u() < 0.5 ? -1 : 1) * 18.0 * (1 + static_cast<int>(u() * 400));
            while (std::any_of(used.begin(), used.end(), [j](double o) { return std::fabs(o - j) < 18; }) || (rep && std::fabs(j - st) < 18));
            used.push_back(j);
            v.push_back({k, j});
        }
        if (rep)
            for (int k = 0, n = 2 + static_cast<int>(u() * 11); k < n; k++) v.push_back({100 + k, st + (u() - 0.5) * 1e-3});
        std::shuffle(v.begin(), v.end(), std::mt19937(static_cast<unsigned>(i)));
        double got = NAN;
        const bool f = replay_step(v, &got);
        bad += rep ? !(f && std::fabs(got - st) <= 1e-3) : f;
    }
    if (bad) {
        *why = "the replay step rule: " + std::to_string(bad) + " of 20000 wrong";
        return false;
    }
    *why = "the replay step rule: 20000 randomized sets (replays among lone jumps, lone jumps alone)";
    return true;
}
// the coast through a TOLD gap may slip a channel by whole code periods (its symbol clock runs on
// by epochs): a jump of at most this, decoded within its frame's period after the gap, is that
constexpr double TOLD_SLIP_S = 0.0105;
static double frame_period_s(Sys s) {
    switch (s) {
        case Sys::SBAS: return 1;
        case Sys::GLO: return 2;
        case Sys::BDS: return 18;
        case Sys::IRN: return 12;
        case Sys::GAL: return 30;
        default: return 6;
    }
}

bool Spoof::reanchor_ch(const Channel* c) {
    const double j = tx_jump(c);
    if (tx_jump_mod1(c)) {
        // (ambiguous by whole seconds: never an anchor; it fits one modulo 1 s, or any gap's window
        // before an anchor is known)
        for (const InGap& g : in_gaps_t_) {
            if (t_ < g.t - g.pre || t_ > g.t + spoof_impl::INF_FIX_S) continue;
            if (g.told) {
                if (std::fabs(j) <= TOLD_SLIP_S && t_ - g.t <= frame_period_s(c->sys()) + 2) return true;
                continue;
            }
            if (!std::isfinite(g.anchor)) return true;
            const double r = j - g.anchor - std::round(j - g.anchor);
            if (std::fabs(r) <= spoof_impl::REANCHOR_TOL_S) return true;
        }
        return false;
    }
    for (const InGap& g : in_gaps_t_)
        if (g.told && std::fabs(j) <= TOLD_SLIP_S && t_ >= g.t && t_ - g.t <= frame_period_s(c->sys()) + 2) return true;
    return reanchor(t_, j);
}

void Spoof::first_sign(const Receiver& rx, double t) {
    // the first sign of samples lost upstream with no satellite lost: 2+ channels' time jumped
    // ahead now, all by one step (SBAS's message timing within ~1 s, GPS's subframes within 6 s)
    // and none otherwise - lost_samples; the later ones must match it (reanchor)
    std::map<int, const Channel*> live;
    for (const auto& c : rx.ch)
        if (c.st != ChState::IDLE) {
            auto it = live.find(c.key);
            if (it == live.end() || (!it->second->def->in_pvt && c.def->in_pvt)) live[c.key] = &c;
        }
    std::vector<double> js;
    std::set<int> jumped;
    for (const auto& [p, ch] : live) {
        const auto it = tj_base_.find(p);
        if (ch->nav && it != tj_base_.end() && ch->nav->time_jumps > it->second) {
            // (SBAS's says the step modulo 1 s: only a small one can be taken as it)
            if (tx_jump_mod1(ch) && std::fabs(tx_jump(ch)) > 0.1) return;
            js.push_back(tx_jump(ch));
            jumped.insert(p);
        }
    }
    if (js.size() < 2) return;
    const double j0 = median(js);
    bool same = j0 > 0;
    for (double j : js) same = same && std::fabs(j - j0) <= spoof_impl::REANCHOR_TOL_S + 0.02 * j0;
    if (!same) return;
    std::vector<int> coast;
    for (const auto& [p, ch] : live)
        if (ch->st == ChState::TRACK && !jumped.count(p)) coast.push_back(p);
    lost_samples(t, j0, coast);
}

bool Spoof::coasting(int key) const {
    for (const InGap& g : in_gaps_t_)
        if (!g.told && g.coast.count(key) && t_ - g.t <= spoof_impl::INF_FIX_S) return true;
    return false;
}

bool Spoof::take_lost(double* t, double* step_s) {
    if (lost_pend_t_ < 0) return false;
    *t = lost_pend_t_;
    *step_s = lost_pend_;
    lost_pend_t_ = -1;
    return true;
}

void Spoof::system_time(const std::string& what, double t) {
    if (straddled("systime", t)) return;
    systime_ = what;
    systime_t_ = t;
}

void Spoof::hint(const SpoofHint& h, double t) {
    if (h.check.empty() || h.weight <= 0) return;
    // (a module's finding over a bit stream that a cut straddles, or a fix's while the times settle)
    if (straddled("m|" + h.check + "|" + std::to_string(h.key), t)) return;
    Hint& e = hints_[h.check + "|" + std::to_string(h.key)];
    e.h = h;
    e.h.weight = std::min(h.weight, 3);
    e.t = t;
}

void Spoof::rekey(int old_key, int new_key) {
    auto it = sats_.find(old_key);
    if (it == sats_.end()) return;
    if (!sats_.count(new_key)) {
        SatInfo v = it->second;
        v.key = new_key;
        sats_[new_key] = v;
    }
    sats_.erase(old_key);
    for (int& k : group_)
        if (k == old_key) k = new_key;
}

void Spoof::spatial(int m) {
    using namespace spoof_impl;
    group_.clear();
    group_cov_.clear();
    for (auto& [p, v] : sats_) {
        v.alike = false;
        v.alike_with.clear();
    }
    if (m < 2 || !array_on) return;
    std::vector<SatInfo*> c;
    for (auto& [p, v] : sats_) {
        v.alike = false;
        v.alike_with.clear();
        if (v.sig_m == m && v.sig_n >= 3 && v.sig_q >= 0.5 && t_ - v.sig_t < (v.acq_only ? ACQ_FRESH_S : 10) && !v.jam_acq) c.push_back(&v);
    }
    const size_t n = c.size();
    if (n < 2) return;
    std::vector<double> rho(n * n, 0);
    for (size_t i = 0; i < n; i++)
        for (size_t j = i + 1; j < n; j++) {
            cd d = 0;
            for (int k = 0; k < m; k++) d += std::conj(c[i]->u[static_cast<size_t>(k)]) * c[j]->u[static_cast<size_t>(k)];
            rho[i * n + j] = rho[j * n + i] = std::norm(d);
        }
    // alike: ALIKE_RHO, ALIKE_RHO_ACQ beside a satellite the audit found whose orbit isn't known
    auto need = [&](size_t i, size_t j) {
        return (c[i]->acq_only && !c[i]->have_dir) || (c[j]->acq_only && !c[j]->have_dir) ? ALIKE_RHO_ACQ : ALIKE_RHO;
    };
    // pairs that look alike although the sky says they should differ (or the
    // sky isn't known yet)
    auto suspicious = [&](size_t i, size_t j) {
        if (rho[i * n + j] < need(i, j)) return false;
        if (c[i]->have_dir && c[j]->have_dir) return sep_deg(c[i]->az, c[i]->el, c[j]->az, c[j]->el) >= SEP_DEG;
        return true;
    };
    // the largest group of mutually alike satellites (greedy from each seed)
    std::vector<size_t> best;
    for (size_t s = 0; s < n; s++) {
        std::vector<size_t> g{s};
        for (size_t j = 0; j < n; j++) {
            if (j == s) continue;
            bool ok = true;
            for (size_t q : g) ok = ok && rho[q * n + j] >= need(q, j) - 0.05;
            if (ok && suspicious(s, j)) g.push_back(j);
        }
        if (g.size() > best.size()) best = g;
    }
    bool known = true;
    for (size_t i : best) known = known && c[i]->have_dir;
    // 3 directions that should be apart, or 4 when the sky isn't known: members whose
    // orbits put them within SEP_DEG of each other count as one direction (each without
    // one as its own) - the pairs above are only the seed's, and a seed without a direction
    // made every member "apart": Tokyo's J07 + S129 (127 E) and S137 + I10 (129.7 E), 3 deg
    // apart in the sky, read as one transmitter while I10's orbit wasn't decoded yet
    size_t dirs = 0;
    std::vector<size_t> seen;
    for (size_t i : best) {
        bool near = false;
        if (c[i]->have_dir)
            for (size_t q : seen) near = near || sep_deg(c[i]->az, c[i]->el, c[q]->az, c[q]->el) < SEP_DEG;
        if (near) continue;
        if (c[i]->have_dir) seen.push_back(i);
        dirs++;
    }
    if (dirs < (known ? 3u : 4u)) return;
    double rmin = 1, smin = 360;
    for (size_t a = 0; a < best.size(); a++)
        for (size_t b = a + 1; b < best.size(); b++) {
            rmin = std::min(rmin, rho[best[a] * n + best[b]]);
            if (c[best[a]]->have_dir && c[best[b]]->have_dir)
                smin = std::min(smin, sep_deg(c[best[a]]->az, c[best[a]]->el, c[best[b]]->az, c[best[b]]->el));
        }
    group_rho_ = rmin;
    group_sep_ = known ? smin : -1;
    group_m_ = m;
    group_cov_.assign(static_cast<size_t>(m * m), 0.0);
    std::string names;
    for (size_t i : best) {
        group_.push_back(c[i]->key);
        names += (names.empty() ? "" : " ") + sat_name(c[i]->key);
        for (size_t k = 0; k < group_cov_.size(); k++) group_cov_[k] += c[i]->S[k] / std::max(1.0, c[i]->sig_n);
    }
    for (size_t i : best) {
        c[i]->alike = true;
        c[i]->alike_with = names;
    }
}

// An SBAS GEO alone against its orbit's direction. The one-direction test needs
// satellites 25 deg apart in the sky; a spoofer of the GEOs only, where they sit
// closer (New Zealand's 8-20 deg apart: never), went unseen. The array's geometry
// isn't known here, but the ranging satellites give it: each antenna's position in
// the horizontal plane relative to antenna 0 and its phase offset, fitted to their
// signatures' phases at their orbits' directions (u_k u_0* = e^{j (c_k + 2 pi / lambda
// (x_k E + y_k N))}, E / N the direction's east / north share): a grid of +-0.4 m
// (UCAs to r = 0.2 m), then 1 mm around its best. Usable with >= 6 such satellites
// above 10 deg whose fit holds on every antenna (coherence >= 0.9: a spoofer of
// every PRN - left out as alike -, multipath, a tilted or 3D array fail it; then no
// check). The GEO's signature against the one the fit predicts from its MT9 / MT17
// direction: |a^H u|^2 / m under 0.5 (the 0.08 m UCA: ~25 deg off) and its best fit
// over the sky 20 deg+ away, 10 evaluations in a row
namespace {
namespace spoof_impl {

// kraken_doa's azimuth-only (el = 0) steering on a horizontal array, 1-deg grid: A[g * M + k] =
// conj of antenna k's phase for azimuth g (east / north positions, K = 2 pi f / c)
std::vector<cd> az_only_steering(const std::vector<double>& x, const std::vector<double>& y, double K) {
    const size_t M = x.size();
    const double d = M_PI / 180;
    std::vector<cd> A(360 * M);
    for (int g = 0; g < 360; g++)
        for (size_t k = 0; k < M; k++) A[static_cast<size_t>(g) * M + k] = std::polar(1.0, -K * (x[k] * std::sin(g * d) + y[k] * std::cos(g * d)));
    return A;
}
// a source at (az0, el) - the array's phase offsets c in its signal, as kraken_doa's data carries
// them: how far (deg) the azimuth-only spectrum's peak lies from az0 (a tie within 0.1 % - a line
// array's mirror - counts as right) and, *fit, its peak over m^2 (1 = a horizon source)
double az_only_error(const std::vector<cd>& A, const std::vector<double>& x, const std::vector<double>& y, const std::vector<double>& c,
                     double K, double az0, double el, double* fit = nullptr) {
    const size_t M = x.size();
    const double d = M_PI / 180, ce = std::cos(el * d);
    std::vector<cd> u(M);
    for (size_t k = 0; k < M; k++) u[k] = std::polar(1.0, c[k] + K * ce * (x[k] * std::sin(az0 * d) + y[k] * std::cos(az0 * d)));
    double p[360], pm = 0;
    for (int g = 0; g < 360; g++) {
        cd s = 0;
        for (size_t k = 0; k < M; k++) s += A[static_cast<size_t>(g) * M + k] * u[k];
        p[g] = std::norm(s);
        pm = std::max(pm, p[g]);
    }
    if (fit) *fit = pm / static_cast<double>(M * M);
    double err = 180;
    for (int g = 0; g < 360; g++) {
        const double v = p[g];
        if (v < 0.999 * pm || v < p[(g + 1) % 360] || v < p[(g + 359) % 360]) continue;
        err = std::min(err, std::fabs(std::remainder(g - az0, 360.0)));
    }
    return err;
}

}  // namespace spoof_impl
}  // namespace

double Spoof::zenith_of(const std::vector<double>& x, const std::vector<double>& y, const std::vector<double>& c, double K, double* hmax) {
    // A horizontal array's azimuth-only (el = 0) steering vector of azimuth az is a satellite's
    // at elevation el with the array shrunk by cos(el): at some elevation the shrunk pattern
    // fits another azimuth better (a 5-element UCA of 0.08 m at L1: the opposite one from
    // ~68 deg; 0.12 m: from ~42 deg; 4 elements of 0.08 m: from ~14 deg) - kraken_doa's MUSIC
    // then shows a wrong bearing; on a line array the error near its axis grows with el.
    // The worst error over azimuths every degree (every 3 deg missed the worst ones: 12 instead of
    // 10 deg for 4 x 0.08 m - an independent model on a 0.25 deg grid agrees with these to the step)
    using namespace spoof_impl;
    const size_t M = x.size();
    if (hmax) *hmax = 1;
    if (M < 2 || y.size() != M || c.size() != M) return -1;
    const std::vector<cd> A = az_only_steering(x, y, K);
    // the limit: up to 80 deg (a satellite higher has no usable azimuth on any such array); the
    // horizon fit (*hmax) of every elevation above it up to 88
    double last = -1, hm = 0;
    bool over = false;
    for (int el = 0; el <= 88; el += 2) {
        if (!over && el > 80) over = true;
        if (over && !hmax) break;
        double worst = 0;
        for (int az0 = 0; az0 < 360 && (over || worst <= 10); az0 += over ? 3 : 1) {
            double f;
            const double e = az_only_error(A, x, y, c, K, az0, el, &f);
            if (over) hm = std::max(hm, f);
            else worst = std::max(worst, e);
        }
        if (over) continue;
        if (worst > 10) {
            if (last < 0) break;   // (not even at the horizon)
            over = true;
            el -= 2;               // this elevation again, for the horizon fit
            continue;
        }
        last = el;
    }
    if (hmax) *hmax = last < 0 ? 1 : hm;
    return last;
}

double Spoof::azimuth_error(double az, double el) const {
    if (zenith_fit() < 0 || zen_x_.size() < 2) return -1;
    if (zen_a_.size() != 360 * zen_x_.size()) zen_a_ = spoof_impl::az_only_steering(zen_x_, zen_y_, zen_k_);
    return spoof_impl::az_only_error(zen_a_, zen_x_, zen_y_, zen_c_, zen_k_, az, el);
}

double Spoof::horizon_fit(int key) const {
    const size_t M = zen_x_.size();
    if (zenith_fit() < 0 || zen_hmax_ >= 0.6 || M < 2) return -1;
    auto it = sats_.find(key);
    if (it == sats_.end()) return -1;
    const SatInfo& v = it->second;
    if (v.u.size() != M || v.sig_n < 3 || v.sig_q < 0.8 || t_ - v.sig_t > 20) return -1;
    double nu = 0;
    for (const cd& q : v.u) nu += std::norm(q);
    double best = 0;
    for (int g = 0; g < 360; g++) {
        const double e = std::sin(g * M_PI / 180), n = std::cos(g * M_PI / 180);
        cd s = 0;
        for (size_t k = 0; k < M; k++) s += std::conj(std::polar(1.0, zen_c_[k] + zen_k_ * (zen_x_[k] * e + zen_y_[k] * n))) * v.u[k];
        best = std::max(best, std::norm(s) / (static_cast<double>(M) * std::max(nu, 1e-30)));
    }
    return best;
}

void Spoof::direction(int m) {
    using namespace spoof_impl;
    for (auto& [p, v] : sats_) v.dir_ok = false;
    if (m < 2 || !array_on) {
        for (auto& [p, v] : sats_) v.dir_n = 0;
        return;
    }
    const size_t M = static_cast<size_t>(m);
    auto good = [&](const SatInfo& v) {
        return v.sig_m == m && v.u.size() == M && v.sig_n >= 5 && v.sig_q >= 0.8 && t_ - v.sig_t < 10 && v.have_dir && v.carrier_hz > 0;
    };
    auto horiz = [](const SatInfo& v, double* e, double* n) {
        const double d = M_PI / 180;
        *e = std::cos(v.el * d) * std::sin(v.az * d);
        *n = std::cos(v.el * d) * std::cos(v.az * d);
    };
    // the fit: every 5 s
    if (t_ - arr_t_ >= 5 || arr_m_ != m) {
        arr_t_ = t_;
        arr_m_ = m;
        arr_n_ = 0;
        std::vector<const SatInfo*> ref;
        for (const auto& [p, v] : sats_)
            if (good(v) && v.ranging && !v.alike && !v.acq_only && v.el >= 10) ref.push_back(&v);
        if (ref.size() >= 6) {
            const size_t N = ref.size();
            constexpr int G = 81;               // -0.4 .. 0.4 m in 1 cm
            std::vector<double> E(N), Nn(N), K(N);
            for (size_t i = 0; i < N; i++) {
                horiz(*ref[i], &E[i], &Nn[i]);
                K[i] = 2 * M_PI * ref[i]->carrier_hz / C;
            }
            arr_x_.assign(M, 0.0);
            arr_y_.assign(M, 0.0);
            arr_c_.assign(M, 0.0);
            double worst = 1;
            for (size_t k = 1; k < M; k++) {
                std::vector<cd> z(N);
                for (size_t i = 0; i < N; i++) {
                    const cd q = ref[i]->u[k] * std::conj(ref[i]->u[0]);
                    z[i] = std::abs(q) > 0 ? q / std::abs(q) : cd(0, 0);
                }
                // F(x, y) = sum_i z_i e^{-j K (x E + y N)}, separable in x and y
                std::vector<cd> A(N * G), B(N * G);
                for (size_t i = 0; i < N; i++)
                    for (int g = 0; g < G; g++) {
                        const double x = -0.4 + 0.01 * g;
                        A[i * G + static_cast<size_t>(g)] = z[i] * std::polar(1.0, -K[i] * x * E[i]);
                        B[i * G + static_cast<size_t>(g)] = std::polar(1.0, -K[i] * x * Nn[i]);
                    }
                double bx = 0, by = 0, best = -1;
                for (int gx = 0; gx < G; gx++)
                    for (int gy = 0; gy < G; gy++) {
                        cd s = 0;
                        for (size_t i = 0; i < N; i++) s += A[i * G + static_cast<size_t>(gx)] * B[i * G + static_cast<size_t>(gy)];
                        if (std::norm(s) > best) {
                            best = std::norm(s);
                            bx = -0.4 + 0.01 * gx;
                            by = -0.4 + 0.01 * gy;
                        }
                    }
                cd fb = 0;
                const double cx = bx, cy = by;
                for (int dx = -10; dx <= 10; dx++)
                    for (int dy = -10; dy <= 10; dy++) {
                        const double x = cx + 0.001 * dx, y = cy + 0.001 * dy;
                        cd s = 0;
                        for (size_t i = 0; i < N; i++) s += z[i] * std::polar(1.0, -K[i] * (x * E[i] + y * Nn[i]));
                        if (std::norm(s) >= std::norm(fb)) {
                            fb = s;
                            bx = x;
                            by = y;
                        }
                    }
                arr_x_[k] = bx;
                arr_y_[k] = by;
                arr_c_[k] = std::arg(fb);
                worst = std::min(worst, std::abs(fb) / static_cast<double>(N));
            }
            arr_coh_ = worst;
            if (worst >= 0.9) {
                arr_n_ = static_cast<int>(N);
                std::vector<double> ks(K);
                std::nth_element(ks.begin(), ks.begin() + static_cast<long>(N / 2), ks.end());
                // (worked out again only when the fit moved: ~10 ms)
                bool same = zen_x_.size() == M && std::fabs(zen_k_ - ks[N / 2]) < 1e-6 * zen_k_;
                for (size_t k = 0; same && k < M; k++)
                    same = std::fabs(zen_x_[k] - arr_x_[k]) < 0.003 && std::fabs(zen_y_[k] - arr_y_[k]) < 0.003 &&
                           std::fabs(std::remainder(zen_c_[k] - arr_c_[k], 2 * M_PI)) < 0.05;
                if (!same) {
                    zen_a_.clear();
                    zen_x_ = arr_x_;
                    zen_y_ = arr_y_;
                    zen_c_ = arr_c_;
                    zen_k_ = ks[N / 2];
                    arr_zen_ = zenith_of(arr_x_, arr_y_, arr_c_, zen_k_, &zen_hmax_);
                }
                zen_t_ = t_;
                zen_n_ = arr_n_;
            }
        }
    }
    // the GEOs (whose messages decode: a cross-correlation false lock is the other satellite's signal),
    // and the audit's satellites whose orbit gives their direction (signatures from their searches)
    auto good_acq = [&](const SatInfo& v) {
        return v.acq_only && v.sig_m == m && v.u.size() == M && v.sig_n >= 3 && v.sig_q >= 0.8 && t_ - v.sig_t < ACQ_FRESH_S && v.have_dir &&
               v.carrier_hz > 0 && !v.jam_acq;
    };
    for (auto& [p, v] : sats_) {
        if ((sat_sys(p) != Sys::SBAS || !v.decoded || !good(v)) && !good_acq(v)) {
            if (sat_sys(p) == Sys::SBAS ? t_ - v.sig_t > 10 : !v.acq_only) v.dir_n = 0;
            continue;
        }
        if (!arr_n_) {
            v.dir_n = 0;
            continue;
        }
        const double K = 2 * M_PI * v.carrier_hz / C;
        double nu = 0;
        for (const cd& q : v.u) nu += std::norm(q);
        auto match = [&, &v = v](double e, double n) {   // (named: Apple clang 14 captures no structured binding)
            cd s = 0;
            for (size_t k = 0; k < M; k++) s += std::conj(std::polar(1.0, arr_c_[k] + K * (arr_x_[k] * e + arr_y_[k] * n))) * v.u[k];
            return std::norm(s) / (static_cast<double>(m) * std::max(nu, 1e-30));
        };
        double e, n;
        horiz(v, &e, &n);
        v.dir_ok = true;
        v.dir_rho = match(e, n);
        v.dir_off = -1;
        if (v.dir_rho < 0.5) {
            // where it fits best: 3 deg steps over the sky
            double best = -1;
            const double d = M_PI / 180;
            for (int ia = 0; ia < 120; ia++)
                for (int ie = 0; ie < 30; ie++) {
                    const double az = 3.0 * ia, el = 3.0 * ie;
                    const double r = match(std::cos(el * d) * std::sin(az * d), std::cos(el * d) * std::cos(az * d));
                    if (r > best) {
                        best = r;
                        v.dir_az = az;
                        v.dir_el = el;
                    }
                }
            v.dir_off = sep_deg(v.az, v.el, v.dir_az, v.dir_el);
        }
        v.dir_n = v.dir_rho < 0.5 && v.dir_off > 20 ? v.dir_n + 1 : 0;
    }
}

// levels together (evaluate's 9): C/N0 is signal over noise, so every satellite's C/N0 moves together
// for two causes - the signals move together (one path: a spoofer, an obstruction, the antenna) or the
// noise moves (interference, a calibration burst): a rise of the noise by D dB lowers each C/N0 by
// about D. The band's power over the receiver's floor (Monitor power_db) is that noise: each level's
// series is fitted on it and what it explains taken out - only the rest is evidence of one path. A
// weak emitter coming and going under the monitor's own threshold (J/N -5..0 dB, the roof Pi's
// live sky twice: r 0.70-0.72 for minutes) explains every level; a gain step moves the power and no
// level (its slope ~0: nothing taken out). The slope's range [NOISE_SLOPE_MIN, 0]: a noise never
// raises a C/N0; the band's power measures less than a signal's lobe sees from a narrower noise
// (measured: see docs/dev/plugin-gnss.md, levels together)
namespace {
namespace spoof_impl {
constexpr double TOGETHER_R = 0.7;          // the mean pairwise correlation that says "together"
constexpr double TOGETHER_MOVE = 0.25;      // a series counts if it moves > 0.5 dB rms (its mean square)
constexpr double NOISE_SLOPE_MIN = -4;      // dB of C/N0 per dB of band power, the steepest taken out
constexpr double POWER_MOVE = 0.2;          // dB rms (detrended): the band's power moves - else nothing taken out
constexpr double TOGETHER_BOTH = 0.8;       // (selftest) a path's "together" under a weak noise still seen

// check 3, the fix against the station's location: what the fix can know. A position error is the
// ranges' errors times HDOP, so the tolerance is the Position check option (pos_tol_m) or POS_SIGMA x
// HDOP x the used systems' range budget, whichever is more: POS_RANGE_M for the CDMA systems (the
// sharp check on L1 / B1I: 30 m x HDOP), POS_RANGE_GLO_M where a GLONASS satellite is in the fix.
// GLONASS's FDMA channels pass this front end with a code bias of their own: the roof Pi's G1 window
// (k -2..+1, 1601.7 MHz) read, at the position the L1 fix gives, one clock: k +1 +38..+72 m against
// k 0's -29..+4 (R01 and R11 at the same azimuth / elevation: no geometry, no atmosphere between
// them), k -1 -39..-10, k -2 -30..-7 (5 deg); the 12-15 G1 tap (R05 k +1, R15 k 0, R13 k -2, the
// position held): +44 / -1 / -44 m. A GLONASS-only fix of 4 satellites (no redundancy: its residuals
// 0.0 m, no RAIM) at HDOP 18-45 put that 34-56 m per HDOP from the station - 650 m to 2.4 km - and read
// "SPOOFING LIKELY: the fix is 1704 m from the station's location" for 225 s. And beyond
// POS_HDOP_MAX a fix judges nothing about where it is: no position sign at all
constexpr double POS_SIGMA = 6;
constexpr double POS_RANGE_M = 5;
constexpr double POS_RANGE_GLO_M = 50;
constexpr double POS_HDOP_MAX = 10;
double pos_tolerance(const Fix& f, double pos_tol_m) {
    if (!(f.hdop > 0) || f.hdop > POS_HDOP_MAX) return -1;
    const double range = f.used_sys[static_cast<int>(Sys::GLO)] > 0 ? POS_RANGE_GLO_M : POS_RANGE_M;
    return std::max(pos_tol_m, POS_SIGMA * f.hdop * range);
}
// one second of the check: the seconds in a row beyond the tolerance (a fix that judges nothing ends
// the run); the sign from the 3rd
bool pos_second(double tol, double dist_m, double* bad_s) {
    if (tol >= 0 && dist_m > tol) *bad_s += 1;
    else *bad_s = 0;
    return *bad_s >= 3;
}

// check 11's sign: a weak coherent signal in the band - only from an evaluation of these m antennas
// (in.m == m: its coherent J/N is measured at 2+ only; back from independent mode the last one was a
// single tuner's, its unset -99 read "a weak signal from one direction (J/N -99.0 dB)")
bool inband_sign(const Interference& in, int m, bool array_on, size_t tracked) {
    return m >= 2 && array_on && in.valid && in.m == m && in.kind == "in-band signal" && in.coh_jn_db <= 3 && tracked >= 4;
}

void detrend(std::vector<double>& s) {
    const size_t n = s.size();
    if (n == 0) return;
    double mx = 0, my = 0, sxx = 0, sxy = 0;
    for (size_t i = 0; i < n; i++) {
        mx += static_cast<double>(i);
        my += s[i];
    }
    mx /= static_cast<double>(n);
    my /= static_cast<double>(n);
    for (size_t i = 0; i < n; i++) {
        sxx += (static_cast<double>(i) - mx) * (static_cast<double>(i) - mx);
        sxy += (static_cast<double>(i) - mx) * (s[i] - my);
    }
    const double b = sxx > 0 ? sxy / sxx : 0;
    for (size_t i = 0; i < n; i++) s[i] -= my + b * (static_cast<double>(i) - mx);
}

// the mean pairwise correlation of the series that move (clipped to +-3 dB); -2 = fewer than 4
double mean_corr(std::vector<std::vector<double>> ser) {
    std::vector<std::vector<double>> mv;
    for (auto& s : ser) {
        double e = 0;
        for (double& v : s) {
            v = std::clamp(v, -3.0, 3.0);
            e += v * v;
        }
        if (!s.empty() && e / static_cast<double>(s.size()) > TOGETHER_MOVE) mv.push_back(std::move(s));
    }
    if (mv.size() < 4) return -2;
    double sum = 0;
    int k = 0;
    for (size_t a = 0; a < mv.size(); a++)
        for (size_t b = a + 1; b < mv.size(); b++) {
            double sab = 0, saa = 0, sbb = 0;
            for (size_t i = 0; i < mv[a].size(); i++) {
                sab += mv[a][i] * mv[b][i];
                saa += mv[a][i] * mv[a][i];
                sbb += mv[b][i] * mv[b][i];
            }
            sum += sab / std::sqrt(std::max(1e-12, saa * sbb));
            k++;
        }
    return sum / k;
}

// lv: the satellites' C/N0 over the same seconds; pw: the band's power over the floor at those
// seconds (dB; empty = unknown, or moving < POWER_MOVE: nothing taken out). The mean correlation of what the noise doesn't
// explain (never more than the levels' own); r_raw (if given): of the levels as they are
double together_r(const std::vector<std::vector<double>>& lv, const std::vector<double>& pw, double* r_raw) {
    std::vector<double> p = pw;
    const bool have_p = !lv.empty() && !p.empty() && p.size() == lv.front().size();
    double pp = 0;
    if (have_p) {
        detrend(p);
        for (double& v : p) {
            v = std::clamp(v, -3.0, 3.0);
            pp += v * v;
        }
        if (pp / static_cast<double>(p.size()) < POWER_MOVE * POWER_MOVE) pp = 0;   // (a flat band: nothing to take out)
    }
    std::vector<std::vector<double>> raw, rest;
    for (const auto& s0 : lv) {
        std::vector<double> s = s0;
        detrend(s);
        raw.push_back(s);
        if (have_p && pp > 1e-12 && s.size() == p.size()) {
            double sp = 0;
            for (size_t i = 0; i < s.size(); i++) sp += s[i] * p[i];
            const double k = std::clamp(sp / pp, NOISE_SLOPE_MIN, 0.0);
            for (size_t i = 0; i < s.size(); i++) s[i] -= k * p[i];
        }
        rest.push_back(std::move(s));
    }
    const double r0 = mean_corr(std::move(raw)), r1 = mean_corr(std::move(rest));
    if (r_raw) *r_raw = r0;
    // (taking the noise out removes evidence, never makes it: a fit on a power the levels don't
    // follow adds its shape to every series)
    return r1 > -2 && r0 > -2 ? std::min(r0, r1) : r1;
}
}  // namespace spoof_impl
}  // namespace

void Spoof::evaluate(const Receiver& rx, const Fix* f, const std::vector<Meas>* meas, const double* station, const Monitor& mon,
                     double t, int m) {
    using namespace spoof_impl;
    t_ = t;
    // the reference position: the station's (its height from the fix), else the fix
    bool have_ref = false;
    Vec3 ref;
    if (station) {
        ref = lla_to_ecef(station[0], station[1], f ? f->h : 0.0);
        have_ref = true;
    } else if (f) {
        ref = f->pos;
        have_ref = true;
    }
    // GPS time now: the fix's, else the newest transmit time + a typical transit
    double tg = -1;
    if (f) tg = f->t_rx;
    else
        for (const auto& c : rx.ch) {
            double tt;
            if (c.st == ChState::TRACK && rx.tx_time(c, c.t_epoch, &tt)) {
                const double g = sys_to_gpst(c.sys(), tt, rx.ctx.tr);
                if (std::isfinite(g)) tg = std::max(tg, g + 0.075);
            }
        }
    std::map<int, const Channel*> live;
    for (const auto& c : rx.ch)
        if (c.st != ChState::IDLE) {
            // a satellite tracked on two signals (L1C + C/A): its ranging one
            auto it = live.find(c.key);
            if (it == live.end() || (!it->second->def->in_pvt && c.def->in_pvt)) live[c.key] = &c;
        }
    {
        const Interference& in = mon.state();
        jam_now_ = in.valid && !in.kind.empty() && in.kind != DME_KIND && in.jn_db >= JAM_ACQ_JN_DB;
    }
    // (a channel that coasted through a gap and is lost now has nothing to settle)
    for (InGap& g : in_gaps_t_)
        for (auto it = g.coast.begin(); it != g.coast.end();) it = live.count(*it) ? std::next(it) : g.coast.erase(it);
    first_sign(rx, t);
    // per satellite: its predicted direction and sub-satellite point, C/N0 history
    for (auto& [p, ch] : live) {
        SatInfo& v = sats_[p];
        v.key = p;
        v.below = v.dop_bad = v.raim = false;
        {
            // (a jump that an inferred gap explains - the common forward re-anchor - is the
            // gap's: the count starts there)
            const int tj = ch->nav ? ch->nav->time_jumps : 0;
            int& b = tj_base_[p];
            // (it re-anchored: its time jumped, or it decoded its time again since - no step)
            for (InGap& g : in_gaps_t_)
                if (tj > b || (ch->nav && ch->nav->time_seen_t() > g.t)) g.coast.erase(p);
            if (tj < b || (tj > b && reanchor_ch(ch))) b = tj;
            v.time_jumps = tj - b;
        }
        v.carrier_hz = ch->carrier_hz;
        v.ranging = ch->def->in_pvt;
        v.decoded = ch->nav && ch->nav->frames > 0;
        if (!v.was_live) v.jam_acq = jam_now_;
        if (v.decoded) v.jam_acq = false;
        const Eph* eph = rx.eph_of(*ch);
        // (an ephemeris past its fit interval puts the satellite anywhere: real B1I's C58 sent one
        // 21.7 h old - and unhealthy - and came out "below the horizon (-43 deg)" -> SPOOFING LIKELY)
        if (eph && tg >= 0 && eph_stale(*eph, gpst_to_sys(ch->sys(), tg - 0.075, rx.ctx.tr))) eph = nullptr;
        if (!eph) v.have_pos = v.have_dir = false;
        // its elevation from an almanac while no ephemeris gives it (the zenith rule only:
        // decoder.cpp holds back the DoA of a satellite near the zenith)
        v.have_alm_el = false;
        if (!eph && tg >= 0 && have_ref)
            if (auto ia = rx.ctx.alm.find(p); ia != rx.ctx.alm.end() && (ia->second.t_complete < 0 || rx.ctx.host_t - ia->second.t_complete <= ALM_MAX_S) &&
                                              !(ia->second.sys == Sys::GLO && ia->second.kind == Eph::Kind::KEPLER)) {
                const double ts = gpst_to_sys(ia->second.sys, tg - 0.075, rx.ctx.tr);
                Vec3 s;
                double dt;
                if (std::isfinite(ts)) {
                    sat_pos(ia->second, ts, &s, &dt);
                    az_el(ref, s, &v.alm_az, &v.alm_el);
                    v.have_alm_el = std::isfinite(v.alm_az) && std::isfinite(v.alm_el);
                }
            }
        if (eph && tg >= 0) {
            Vec3 s;
            double dt;
            sat_pos(*eph, gpst_to_sys(ch->sys(), tg - 0.075, rx.ctx.tr), &s, &dt);
            double la, lo, h;
            ecef_to_lla(s, &la, &lo, &h);
            v.sub_lat = la;
            v.sub_lon = lo;
            v.alt_m = h;
            v.have_pos = true;
            if (have_ref) {
                az_el(ref, s, &v.az, &v.el);
                v.have_dir = true;
                // (an unhealthy satellite's orbit may be off: under a manoeuvre, in test)
                v.below = eph->health == 0 && v.el < -5 && ch->st == ChState::TRACK && ch->cn0 > 30;
            }
            // an SBAS GEO's Doppler against its orbit's (MT9 / MT17) for this place and the
            // receiver clock: far off, the signal isn't that satellite's (misidentified or
            // counterfeit). How far it may be: a ranging-grade MT9 (URA < 15) has the GEO's
            // real rates - 150 Hz; one not for ranging (SouthPAN's: no rates at all) or an
            // MT17 almanac (rates in 10 / 41 m/s steps, Z within -328..+287 m/s) leaves out an
            // inclined GEO's north-south motion - up to GSO_NS_MS along the Earth's axis
            // (15 deg, an uncontrolled geosynchronous orbit's most), seen through the line of
            // sight's Z share (~0.1 from 37 S: ~28 Hz per degree - Inmarsat-4 F2 at 5.3 deg
            // ~150 Hz, Luch-5A at 9.1 deg ~250 Hz; 150 Hz flagged SouthPAN's own) - + 100 Hz
            // for its east-west / eccentric motion
            const double clk = f && f->have_vel ? f->drift_hz : rx.clock_hz;
            if (ch->sys() == Sys::SBAS && have_ref && std::isfinite(clk) && ch->st == ChState::TRACK && ch->ms() > 3000 && ch->cn0 > 30) {
                Vec3 sv;
                sat_pos(*eph, gpst_to_sys(ch->sys(), tg - 0.075, rx.ctx.tr), &s, &dt, &sv);
                const Vec3 u = (1.0 / norm(s - ref)) * (s - ref);
                const Vec3 vr = f && f->have_vel ? f->vel : Vec3{};
                const double lam = C / ch->carrier_hz;
                const double pred = -dot(sv - vr, u) / lam - clk * LAMBDA / lam;
                const bool fine = eph->kind == Eph::Kind::STATE && eph->ura < 15 && eph->iode >= 0;
                v.geo_dop = ch->doppler_avg() - pred;
                v.geo_dop_tol = fine ? 150 : 250 + std::fabs(u.z) * GSO_NS_MS / lam;
                v.geo_dop_n = std::fabs(v.geo_dop) > v.geo_dop_tol ? v.geo_dop_n + 1 : 0;
                if (v.geo_dop_n >= 5)
                    flag("geodop|" + std::to_string(p), 1, sat_name(p) + fmt(": Doppler %+.0f Hz off what its orbit (MT9 / MT17) predicts here", v.geo_dop) +
                                                                fmt(" (%.0f allowed)", v.geo_dop_tol) + " - not that geostationary satellite's signal?");
            }
        }
        if (ch->st == ChState::TRACK && ch->cn0 > 0) {
            v.cn0.push_back({t, ch->cn0});
            while (!v.cn0.empty() && t - v.cn0.front().first > 120) v.cn0.pop_front();
            // the best level of the last minutes (decays 0.5 dB / min)
            v.best = std::max(v.best - 0.5 / 60, ch->cn0);
            if (ch->ms() >= 5000 && ch->low_ms == 0) {
                v.lvl.push_back({t, ch->cn0});
                while (t - v.lvl.front().first > 60) v.lvl.pop_front();
            }
        }
    }
    // the audit's satellites (found, no slot): their orbits' directions - an ephemeris in its fit,
    // else an almanac (a GLONASS one in Kepler form counts GPS seconds: not used); none = unknown
    for (auto& [p, v] : sats_) {
        v.acq_only = !live.count(p) && v.acq_t >= 0 && t - v.acq_t < ACQ_FRESH_S;
        if (!v.acq_only) continue;
        v.have_dir = v.have_pos = false;
        if (tg < 0 || !have_ref) continue;
        const Eph* e = nullptr;
        if (auto ie = rx.ctx.eph.find(p); ie != rx.ctx.eph.end() && !eph_stale(ie->second, gpst_to_sys(ie->second.sys, tg - 0.075, rx.ctx.tr)))
            e = &ie->second;
        else if (auto ia = rx.ctx.alm.find(p);
                 ia != rx.ctx.alm.end() && (ia->second.t_complete < 0 || rx.ctx.host_t - ia->second.t_complete <= ALM_MAX_S))
            e = &ia->second;
        if (!e || (e->sys == Sys::GLO && e->kind == Eph::Kind::KEPLER)) continue;
        const double ts = gpst_to_sys(e->sys, tg - 0.075, rx.ctx.tr);
        if (!std::isfinite(ts)) continue;
        Vec3 s;
        double dt;
        sat_pos(*e, ts, &s, &dt);
        az_el(ref, s, &v.az, &v.el);
        v.have_dir = std::isfinite(v.az) && std::isfinite(v.el);
    }
    // a gap of the whole signal (a looping recording, a blockage): most of
    // the satellites tracked a second ago lost or 3 dB down at once - those
    // seconds stay out of the levels-together test (at a debug playback's
    // loop seam every level dipped 5-20 dB for a second before the losses)
    {
        int seen = 0, fell = 0;
        for (const auto& [p, v] : sats_) {
            if (!v.was_live) continue;
            seen++;
            const size_t n = v.cn0.size();
            if (!live.count(p) || n < 2 || v.cn0[n - 1].first != t) fell++;
            else if (v.cn0[n - 1].second < v.cn0[n - 2].second - 3) fell++;
        }
        if (seen >= 3 && fell >= 0.6 * seen) gap_t_.push_back(t);
        while (!gap_t_.empty() && t - gap_t_.front() > 60) gap_t_.pop_front();
        // interference moves every satellite's C/N0 together too (its noise, not one signal path:
        // "levels together" fired after every jammer, and on real B1I after an 8 s in-band signal)
        if (mon.state().valid && !mon.state().kind.empty() && mon.state().kind != DME_KIND) jam_t_.push_back(t);
        while (!jam_t_.empty() && t - jam_t_.front() > 60) jam_t_.pop_front();
        // ... and a noise too weak to be named one (the levels test takes out what it explains)
        if (mon.state().valid && !mon.state().cal) pw_.push_back({t, mon.state().power_db});
        while (!pw_.empty() && t - pw_.front().first > 60) pw_.pop_front();
    }
    for (auto& [p, v] : sats_) {
        const bool l = live.count(p) > 0;
        if (v.was_live && !l) {
            while (!v.lvl.empty() && v.lvl.back().first > t - 6) v.lvl.pop_back();
            v.lost_t = t;
        }
        v.was_live = l;
    }
    // a second signal found just before its own satellite was lost, or around a gap of
    // the whole signal (a recording's loop seam, a blockage), is what replaced the
    // tracked one - not a second one (receiver.cpp's second_real drops it when its block
    // holds the tracked one no more; this catches a block that straddled the change)
    {
        bool voided = false;
        for (auto& [p, v] : sats_) {
            if (v.second_t < 0) continue;
            bool gone = v.lost_t >= v.second_t && v.lost_t <= v.second_t + 4;
            for (double g : gap_t_) gone = gone || (g >= v.second_t - 2 && g <= v.second_t + 4);
            if (gone) {
                v.second_t = -1;
                voided = true;
            }
        }
        if (voided) checks_.erase("second");
    }
    for (auto it = sats_.begin(); it != sats_.end();) {
        if (!live.count(it->first) && t - it->second.sig_t > 120 && t - it->second.second_t > SECOND_HOLD_S) it = sats_.erase(it);
        else ++it;
    }
    // 1. one direction for several satellites (the array)
    spatial(m);
    if (!group_.empty()) {
        std::string names, acq;
        for (int p : group_) {
            names += (names.empty() ? "" : ", ") + sat_name(p);
            auto it = sats_.find(p);
            if (it != sats_.end() && it->second.acq_only) acq += (acq.empty() ? "" : ", ") + sat_name(p);
        }
        std::string txt = names + " arrive from ONE direction (spatial signatures " + fmt("%.2f alike", group_rho_) + ")";
        if (group_sep_ > 0) txt += fmt(" though from the sky they would be %.0f°+ apart", group_sep_);
        if (!acq.empty()) txt += " (" + acq + ": found by the search, no slot to track)";
        txt += " - a transmitter on the ground, not satellites";
        flag("spatial", group_.size() >= 4 ? 4 : 3, txt);
    }
    // 1b. an SBAS GEO from elsewhere than its orbit's direction (the array fitted on the others)
    direction(m);
    // (and a satellite the audit found, with no slot, from elsewhere than its orbit's direction)
    {
        std::string names, anames;
        int n = 0, na = 0;
        double off = 0, aoff = 0;
        for (const auto& [p, v] : sats_)
            if (v.dir_ok && v.dir_n >= 10) {
                const std::string s = sat_name(p) + fmt(" (from az %.0f°", v.dir_az) + fmt(" el %.0f°", v.dir_el) +
                                      fmt(", its orbit's az %.0f°", v.az) + fmt(" el %.0f°)", v.el);
                if (v.acq_only) {
                    anames += (anames.empty() ? "" : ", ") + s;
                    aoff = na ? std::min(aoff, v.dir_off) : v.dir_off;
                    na++;
                } else {
                    names += (names.empty() ? "" : ", ") + s;
                    off = n ? std::min(off, v.dir_off) : v.dir_off;
                    n++;
                }
            }
        if (n)
            flag("geodir", n >= 2 ? 3 : 2, names + fmt(" - %.0f°+ from where its orbit (MT9 / MT17) puts it", off) +
                                               fmt(" (the array's geometry fitted on %.0f satellites): not that satellite's signal", arr_n_));
        if (na)
            flag("acqdir", na >= 2 ? 3 : 2, anames + fmt(" - %.0f°+ from where its orbit puts it", aoff) +
                                                fmt(" (found by the search, no slot to track; the array's geometry fitted on %.0f satellites):", arr_n_) +
                                                " not that satellite's signal");
    }
    // 2. a second signal of a tracked PRN (not of one tracked since a jammer was on and decoding
    // nothing yet: both "signals" can be the jammer's - G16 beside G16 under the pulsed one)
    {
        std::string names;
        int n = 0;
        for (const auto& [p, v] : sats_)
            if (live.count(p) && v.second_t >= 0 && t - v.second_t < SECOND_HOLD_S && !v.jam_acq) {
                names += (names.empty() ? "" : ", ") + sat_name(p) +
                         fmt(" (%+.1f chips", v.second.dcode_chips) + fmt(", %+.0f Hz", v.second.dfreq) +
                         fmt(", %.0f dB-Hz", v.second.cn0) + ")";
                n++;
            }
        if (n) flag("second", n >= 2 ? 3 : 2, "two signals of one PRN: " + names);
    }
    // 3. the fix against the station's location
    if (f && station) {
        dist_m_ = ground_dist_m(station[0], station[1], f->lat, f->lon);
        if (spoof_impl::pos_second(spoof_impl::pos_tolerance(*f, pos_tol_m), dist_m_, &pos_bad_s_))
            flag("position", 3, (dist_m_ >= 2000 ? fmt("the fix is %.1f km", dist_m_ / 1000) : fmt("the fix is %.0f m", dist_m_)) +
                                    " from the station's location (Station Information)");
    }
    // 4. satellites that should be below the horizon
    {
        std::string names;
        int n = 0;
        for (const auto& [p, v] : sats_)
            if (live.count(p) && v.below) {
                names += (names.empty() ? "" : ", ") + sat_name(p) + fmt(" (%.0f°)", v.el);
                n++;
            }
        if (n) flag("horizon", 3, "received though below the horizon: " + names);
    }
    // 5. Doppler and pseudorange residuals of the fix
    if (f && f->used >= 5) {
        std::string names;
        int n = 0;
        // Dopplers that don't fit one velocity + clock drift (a signal made for
        // another place, or moving differently)
        if (meas && f->have_vel) {
            std::string dn;
            int nd = 0;
            for (const auto& q : *meas)
                if (q.used && std::fabs(q.dop_resid) > 25) {
                    dn += (dn.empty() ? "" : ", ") + sat_name(q.key) + fmt(" (%+.0f Hz)", q.dop_resid);
                    nd++;
                    auto it = sats_.find(q.key);
                    if (it != sats_.end()) it->second.dop_bad = true;
                }
            if (nd) flag("doppler", nd >= 2 ? 2 : 1, "Doppler that doesn't fit the others: " + dn);
        }
        // (not one whose loops are re-converging after a coast - a gap / calibration: the fix leaves
        // it out all the same, but a range off for that reason says nothing of a spoofer)
        auto rl = live.find(f->excluded);
        const bool reconv = rl != live.end() && rl->second->reconverging();
        // (a side peak of its own BOC signal? SIDE_*: the episode's start and last outlier, its
        // channel's ms())
        for (auto& [p, v] : sats_) {
            if (v.side_ms0 < 0) continue;
            auto l = live.find(p);
            if (l == live.end()) {
                v.side_ms0 = -1;   // (gone)
                continue;
            }
            const Channel& ch = *l->second;
            const double ms = static_cast<double>(ch.ms());
            if (ms < v.side_ms0) {
                v.side_ms0 = -1;   // (a new channel)
                continue;
            }
            if (ch.side_jump_ms >= v.side_ms0 - SIDE_PRE_S * 1000 && v.side_t < 0) {
                v.side_t = t;   // (the guard took it off: the details say so)
                v.side_resid = v.side_resid0;
            }
            if (p != f->excluded) v.side_out = false;
            if (ms - v.side_last_ms > SIDE_WAIT_S * 1000 && p != f->excluded) v.side_ms0 = -1;   // (consistent since)
        }
        bool side = false;
        if (f->excluded && !reconv && rl != live.end()) {
            const Channel& ch = *rl->second;
            SatInfo& v = sats_[f->excluded];
            const double ms = static_cast<double>(ch.ms());
            const double side_m = ch.def->mod == Mod::BOC11 && ch.rep_loop && ch.rep_loop->side_peak() > 0
                                       ? ch.rep_loop->side_peak() * C / ch.def->chip_hz
                                       : 0;
            if (side_fits(side_m, f->excluded_resid, ms - ch.t_start < SIDE_YOUNG_S * 1000, ch.cn0)) {
                if (v.side_ms0 < 0) {
                    v.side_ms0 = ms;
                    v.side_t = -1;
                    v.side_resid0 = f->excluded_resid;
                    v.side_out = false;
                }
                if (!v.side_out) v.side_run0 = ms;
                v.side_out = true;
                v.side_last_ms = ms;
                side = side_held(ms, v.side_ms0, v.side_run0, ch.side_jump_ms, ch.main_ok_ms);
            }
        }
        if (f->excluded && !reconv && !side) {
            auto it = sats_.find(f->excluded);
            if (it != sats_.end()) it->second.raim = true;
            names = sat_name(f->excluded) + fmt(" (%+.0f m)", f->excluded_resid);
            n = 1;
            raim_key_ = f->excluded;
            raim_ok_t_ = -1;
        }
        if (n) flag("raim", 1, "a satellite inconsistent with the others (RAIM): " + names);
        // (the RAIM finding alone: ends once its satellite is gone or consistent again)
        else if (checks_.count("raim") && checks_.size() == 1 && !f->excluded) {
            const bool gone = !live.count(raim_key_);
            bool ok = false;
            if (meas)
                for (const auto& q : *meas) ok = ok || (q.key == raim_key_ && q.used && std::fabs(q.resid) <= RAIM_OK_M);
            if (!ok) raim_ok_t_ = -1;
            else if (raim_ok_t_ < 0) raim_ok_t_ = t;
            if (gone || (ok && t - raim_ok_t_ >= RAIM_CLEAR_S - 1e-6)) {
                checks_.erase("raim");
                raim_ok_t_ = -1;
            }
        }
        // (the residuals without the re-converging satellites' - only when one is in the fix)
        double rms = f->rms, s2 = 0;
        int nr = 0;
        bool rc = false;
        if (meas)
            for (const auto& q : *meas) {
                if (!q.used) continue;
                auto l = live.find(q.key);
                if (l != live.end() && l->second->reconverging()) rc = true;
                else s2 += q.resid * q.resid, nr++;
            }
        if (rc) rms = nr ? std::sqrt(s2 / nr) : 0;
        if (rms > 60) flag("resid", 2, fmt("pseudorange residuals %.0f m rms - the signals don't fit one position", rms));
    }
    // 6. transmit-time jumps, receiver clock jumps. A jump of whole seconds is
    // the whole signal starting over in time - a replayed (meaconing) signal,
    // or a recording looping: one finding, however many satellites show it. It
    // moves every satellite of the system alike, so it is that only when two or
    // more of them jumped by the same step (REPLAY_SAME_S): one satellite alone,
    // or two by different steps, read their own frames wrong (the key-window
    // capture: C29 -810 s and C30 -1782 s after a noise burst over their
    // subframe 1) - a weight-1 sign each, the time its decoder holds out of the fix
    {
        std::string names, big, scale = "GPS", lone;
        int n = 0;
        // (its own system's time: BeiDou's satellites say BDT; QZSS / SBAS GPS time)
        std::map<std::string, std::vector<std::pair<int, double>>> bigj;
        for (const auto& [p, c] : live)
            if (c->nav && sats_[p].time_jumps > 0 && t - c->nav->last_frame_t < 60) {
                if (std::fabs(c->nav->last_jump_s) >= 1) {
                    const Sys s = sat_sys(p);
                    bigj[s == Sys::QZSS || s == Sys::SBAS ? "GPS" : sys_name(s)].push_back({p, c->nav->last_jump_s});
                    continue;
                }
                names += (names.empty() ? "" : ", ") + sat_name(p) + fmt(" (%+.3f s)", c->nav->last_jump_s);
                n++;
            }
        for (const auto& [sc, v] : bigj) {
            double step;
            if (replay_step(v, &step)) {
                big = fmt("%+.1f s", step);
                scale = sc;
            } else {
                for (const auto& [p, j] : v) lone += (lone.empty() ? "" : ", ") + sat_name(p) + fmt(" %+.1f s", j);
            }
        }
        const bool clk = clk_jump_t_ >= 0 && t - clk_jump_t_ < 30 && !reanchor(clk_jump_t_, clk_jump_);
        if (clk && std::fabs(clk_jump_) >= 1) {
            big = fmt("%+.1f s", clk_jump_);
            scale = "GPS";   // (the fix's time)
        }
        if (!big.empty())
            flag("replay", 2, scale + " time jumped " + big +
                                  " - the signal starts over in time: replayed (meaconing), or a recording looping");
        if (n) flag("tjump", 2, "transmit time jumped while tracked: " + names);
        if (!lone.empty() && big.empty())
            flag("tjump1", 1, "transmit time jumped " + lone + ", no other satellite of its system by that step - its frame misread, or one signal faked");
        if (clk && std::fabs(clk_jump_) < 1)
            flag("clock", 2, fmt("the receiver's GPS time jumped %+.1f us between fixes", clk_jump_ * 1e6));
        if (drift_jump_t_ >= 0 && t - drift_jump_t_ < 30 && !straddled("drift", drift_jump_t_))
            flag("drift", 1, fmt("the receiver clock's drift jumped %+.3f ppm", drift_jump_));
    }
    // 6b. one system's time against the others' (the inter-system biases are ns .. us)
    if (systime_t_ >= 0 && t - systime_t_ < 30) flag("systime", 2, systime_ + " - one system's time is faked or misread");
    // 6c. navigation-message authentication (the decoders': OSNMA ...): a failed
    // check is a strong sign; how many are authenticated, a fact
    {
        std::string bad;
        std::map<std::string, std::pair<int, int>> per;   // scheme -> (authenticated, failed)
        for (const auto& [p, c] : live) {
            if (!c->nav || !c->nav->auth) continue;
            auto& n = per[*c->nav->auth_by ? c->nav->auth_by : "authentication"];
            if (c->nav->auth > 0) n.first++;
            else {
                n.second++;
                bad += (bad.empty() ? "" : ", ") + sat_name(p);
            }
        }
        if (!bad.empty()) flag("auth", 3, "navigation data failed its authentication: " + bad);
        std::string a;
        for (const auto& [k, n] : per)
            a += (a.empty() ? "" : "; ") + k + ": " + std::to_string(n.first) + " authenticated" +
                 (n.second ? ", " + std::to_string(n.second) + " FAILED" : "");
        if (!a.empty() || !auth_.empty()) auth_ = a.empty() ? "none at the moment" : a;
    }
    // 6d. a GLONASS satellite on an FDMA channel its almanac gives another (an
    // almanac without its k says nothing)
    for (const auto& [p, c] : live) {
        if (c->def->fdma_step_hz == 0 || glo_is_fcn(p)) continue;
        auto it = rx.ctx.alm.find(p);
        if (it != rx.ctx.alm.end() && it->second.k != GLO_K_NONE && it->second.k != c->prn)
            flag("fdma|" + std::to_string(p), 2,
                 sat_name(p) + " on channel k " + fmt("%+.0f", c->prn) + fmt(", its almanac gives it k %+.0f", it->second.k));
    }
    // 6e. the modules' own findings, while they keep coming
    for (auto it = hints_.begin(); it != hints_.end();) {
        if (t - it->second.t > CHECK_HOLD_S || straddled("m|" + it->first, it->second.t)) {
            it = hints_.erase(it);
            continue;
        }
        flag("m|" + it->first, it->second.h.weight, it->second.h.text);
        ++it;
    }
    // 7. GPS time against this PC's clock
    // (behind this PC while a gap's times settle: the gap's; behind by up to the decoder's own
    // lateness - its input waits in the pipe and kraken_doa's queues while the machine is busy -
    // that lateness: decoder.cpp's. Ahead never is)
    const double pc_judged = pc_diff_ < 0 ? std::min(0.0, pc_diff_ + pc_late_) : pc_diff_;
    if (pc_t_ >= 0 && t - pc_t_ < 5 && std::fabs(pc_judged) > 2 && !(pc_diff_ < 0 && straddled("pcclock", pc_t_))) {
        const double a = std::fabs(pc_diff_);
        flag("pcclock", 2, "GPS time differs from this computer's clock by " +
                               (a >= 86400 ? fmt("%.1f days", a / 86400) : a >= 3600 ? fmt("%.1f h", a / 3600) : fmt("%.1f s", pc_diff_)) +
                               " (a recording? turn the option off for those)");
    }
    // 8. C/N0: unusually strong, or all alike
    std::vector<double> cn;
    for (const auto& [p, c] : live)
        if (c->st == ChState::TRACK && c->def->in_pvt && c->cn0 > 25) cn.push_back(c->cn0);
    if (cn.size() >= 4) {
        int strong = 0;
        double mean = 0, var = 0;
        for (double v : cn) {
            strong += v > 53;
            mean += v;
        }
        mean /= cn.size();
        for (double v : cn) var += (v - mean) * (v - mean);
        const double sd = std::sqrt(var / cn.size());
        if (strong >= 3) flag("strong", 1, fmt("%.0f satellites above 53 dB-Hz - stronger than signals from orbit", strong));
        if (cn.size() >= 6 && sd < 0.8) flag("uniform", 1, fmt("every satellite at the same level (C/N0 spread %.1f dB)", sd));
        levels_ = fmt("C/N0 %.0f", *std::min_element(cn.begin(), cn.end())) + fmt("-%.0f dB-Hz", *std::max_element(cn.begin(), cn.end())) +
                  fmt(" (median %.1f)", median(cn));
    } else if (!cn.empty()) {
        levels_ = fmt("C/N0 median %.1f dB-Hz", median(cn));
    } else {
        levels_.clear();
    }
    // 8b. the band's power stepped up with every signal's C/N0 up together, by more than the band -
    // more signal, neither the gain nor interference (Monitor::rise, CN0_RISE_DB): a stronger copy of every signal, one
    // transmitter's. Held while the band stays up; a gap (told or inferred) within its span - the 15 s
    // of levels before its finding - proves nothing, also one found later (gap_class)
    if (mon.rise().on && !straddled("rise", mon.rise().t)) {
        char b[220];
        snprintf(b, sizeof b, "every satellite's level rose %.1f dB, more than the band's power (+%.1f dB; %d signals): a stronger copy of every signal - one transmitter?",
                 mon.rise().db, mon.rise().band_db, mon.rise().n);
        flag("rise", 1, b);
    }
    // 9. levels that rise and fall together (one transmitter's path): the
    // mean correlation of the last 40 s of C/N0, detrended and clipped to +-3
    // dB, over the seconds every satellite compared was tracked steadily (a gap
    // of the whole signal - a looping recording, a blockage - drops every level
    // at once: that is the C/N0-drop check's, not one path's), less what the
    // band's noise explains (spoof_impl::together_r)
    {
        std::map<double, int> at;
        std::vector<const SatInfo*> cand;
        for (const auto& [p, v] : sats_) {
            if (!live.count(p)) continue;
            int n = 0;
            for (const auto& q : v.lvl)
                if (t - q.first <= 40.5) n++;
            if (n < 30) continue;
            cand.push_back(&v);
            for (const auto& q : v.lvl)
                if (t - q.first <= 40.5) at[q.first]++;
        }
        std::vector<double> common;
        for (const auto& [tt, n] : at) {
            bool gap = false;
            for (double g : gap_t_) gap = gap || (tt >= g - 4 && tt <= g + 8);
            for (double g : jam_t_) gap = gap || (tt >= g - 4 && tt <= g + 8);
            if (n == static_cast<int>(cand.size()) && !gap) common.push_back(tt);
        }
        std::vector<std::vector<double>> lv;
        for (const SatInfo* v : (common.size() >= 25 ? cand : std::vector<const SatInfo*>{})) {
            std::vector<double> s;
            size_t j = 0;
            for (const auto& q : v->lvl) {
                while (j < common.size() && common[j] < q.first) j++;
                if (j < common.size() && common[j] == q.first) s.push_back(q.second);
            }
            lv.push_back(s);
        }
        // the band's power at those seconds (its last reading at or before each); none = unknown
        std::vector<double> pw;
        if (!lv.empty() && !pw_.empty() && pw_.front().first <= common.front()) {
            size_t j = 0;
            for (double tt : common) {
                while (j + 1 < pw_.size() && pw_[j + 1].first <= tt) j++;
                pw.push_back(pw_[j].second);
            }
        }
        double r_raw = -2;
        const double r = spoof_impl::together_r(lv, pw, &r_raw);
        static const bool trace = getenv("GNSS_TOGETHER_TRACE") != nullptr;
        if (trace && r > -2) fprintf(stderr, "TOGETHER t %.1f n %zu pw %d r %.3f raw %.3f\n", t, lv.size(), pw.empty() ? 0 : 1, r, r_raw);
        if (r > spoof_impl::TOGETHER_R) flag("together", 1, fmt("the satellites' levels rise and fall together (r = %.2f): one path?", r));
    }
    // 10. an ephemeris that changed without a new issue of data
    {
        std::string names;
        for (const auto& [p, c] : live)
            if (c->nav && c->nav->eph_mismatch > 0) names += (names.empty() ? "" : ", ") + sat_name(p);
        if (!names.empty()) flag("ephemeris", 2, "ephemeris changed without a new issue of data: " + names);
    }
    // 11. a weak coherent signal in the band while satellites are tracked
    // (weak: a strong jammer is "in-band signal" too for the evaluations
    // before its kind is settled - a +20 dB chirp was called a spoofer's PRNs)
    const Interference& in = mon.state();
    if (spoof_impl::inband_sign(in, m, array_on, cn.size()))
        flag("inband", 1, fmt("a weak signal from one direction in the band (J/N %+.1f dB) - a spoofer's sum of PRNs looks so", in.coh_jn_db));
    // expire, score, verdict
    score_ = 0;
    for (auto it = checks_.begin(); it != checks_.end();) {
        Check& c = it->second;
        if (t - c.last > CHECK_HOLD_S) {
            it = checks_.erase(it);
            continue;
        }
        if (!c.counted && !(jump_key(c.key) && t - c.since < JUMP_YOUNG_S - 1e-6)) {
            c.counted = true;
            if (t - c.told > 300) {
                events.push_back(std::string(c.weight >= 3 ? "⚠ SPOOFING SIGN: " : "Spoofing check: ") + c.text);
                c.told = t;
            }
        }
        if (c.counted) score_ += c.weight;
        ++it;
    }
    if (live.empty()) verdict_ = "no satellites";
    else if (score_ >= 3) verdict_ = "⚠ SPOOFING LIKELY";
    else if (score_ >= 1) verdict_ = "suspicious";
    else verdict_ = "no signs of spoofing";
    if (verdict_ != last_verdict_) {
        // (GPS when only GPS / SBAS are tracked - the evidence may be another system's)
        bool other = false;
        for (const auto& [p, c] : live) other = other || (c->sys() != Sys::GPS && c->sys() != Sys::SBAS);
        if (verdict_ == "⚠ SPOOFING LIKELY")
            events.push_back(std::string(other ? "⚠ GNSS" : "⚠ GPS") + " SPOOFING LIKELY (score " + std::to_string(score_) + ")");
        else if (last_verdict_ == "⚠ SPOOFING LIKELY" || last_verdict_ == "suspicious")
            events.push_back("Spoofing check: " + verdict_);
        last_verdict_ = verdict_;
    }
    // jamming: the monitor's interference + C/N0 falling on every satellite
    {
        std::vector<double> drops;
        for (const auto& [p, v] : sats_)
            if (live.count(p) && live[p]->st == ChState::TRACK && !v.cn0.empty()) drops.push_back(v.best - v.cn0.back().second);
        const double drop = static_cast<int>(drops.size()) >= COLL_MIN_N ? median(drops) : 0;
        if (drop < 6) coll_t_ = -1;
        else if (coll_t_ < 0) coll_t_ = t;
        const bool coll_held = coll_t_ >= 0 && t - coll_t_ >= COLL_HOLD_S;
        // per system (several in the band): a jammer can sit on one system's spectrum - a
        // narrowband one on the B1C pilot's BOC lobe, on one GLONASS channel - and leave the
        // others: which systems lost C/N0 (their median drop from the best of the last minutes)
        std::string only;   // the systems down >= 3 dB while another one isn't
        double only_db = 0;
        drops_.clear();
        if (multi) {
            std::map<std::string, std::vector<double>> per;
            // a narrowband jammer's line inside the system's main lobe (its PSD there >= half its
            // peak - a CW 1 MHz off L1 sits on the BOC(1,1) lobes of Galileo / B1C, in a C/A null):
            // spectral evidence that names a system with ONE satellite down too
            std::map<std::string, bool> lobe;
            for (const auto& [p, v] : sats_) {
                if (!live.count(p) || live[p]->st != ChState::TRACK || v.cn0.empty()) continue;
                const Channel* c = live[p];
                std::string nm = sys_name(sat_sys(p));
                if (c->sys() == Sys::BDS) nm += c->sig == Sig::BDS_B1I ? " B1I" : " B1C";
                per[nm].push_back(v.best - v.cn0.back().second);
                if (in.valid && in.kind != DME_KIND)
                    for (const Line& l : in.lines) {
                        if (in.dme_pairs > 0 && std::fabs(l.f_hz - in.dme_f_hz) < 30e3) continue;   // (a DME carrier's line)
                        if (psd_rel(c->def->mod, c->def->chip_hz, l.f_hz - (c->carrier_hz - rx.rf_hz())) >= 0.5) lobe[nm] = true;
                    }
            }
            // a system is named only with SYS_MIN_N+ of its satellites tracked and 2+ of them down (one
            // satellite's fade - the one SBAS GEO, a lone or a pair of B1C - is no jammer) or a lone one with a jammer's
            // line in its main lobe (`lobe`), and not for a WIDEBAND noise
            // jammer: it covers every system, the BOC signals just lose more of it ("C/N0 down most
            // on BeiDou B1C" under one)
            const bool wide = in.valid && in.kind == "wideband noise";
            double lo = 1e9, rest = 0;
            int named = 0;
            for (const auto& [nm, d] : per)
                if (d.size() >= SYS_MIN_N) {
                    lo = std::min(lo, median(d));
                    named++;
                }
            for (const auto& [nm, d] : per) {
                const double md = median(d);
                drops_ += (drops_.empty() ? "" : ", ") + nm + fmt(" %.1f dB", md) + " (" + std::to_string(d.size()) + ")";
                const auto down = std::count_if(d.begin(), d.end(), [](double x) { return x >= 3; });
                // (a lone satellite: with the jammer's line in its lobe, beside a system of 2+ to compare)
                if (!wide && !gap_recent() &&
                    ((named >= 2 && d.size() >= SYS_MIN_N && down >= 2) || (d.size() == 1 && lobe.count(nm) && named >= 1 && down == 1)) &&
                    md >= lo + 3 && lo < SYS_OTHER_MAX_DB) {
                    only += (only.empty() ? "" : ", ") + nm + fmt(" %.1f dB", md);
                    only_db = std::max(only_db, md);
                } else if (d.size() >= SYS_MIN_N) {
                    rest = std::max(rest, md);
                }
            }
            if (!only.empty()) only += rest < 1.5 ? std::string(" only") : fmt(" (the others' up to %.1f dB)", rest);
            if (!drops_.empty()) drops_ = "down from their best of the last minutes: " + drops_;
        }
        // Every satellite's C/N0 down at once is jamming only with the monitor's evidence that
        // explains it: an interference without a line (noise, a sweep, pulses, an in-band signal)
        // of J/N x takes 10 log10(1 + 10^(x/10)) dB off every C/N0 - a drop more than DROP_MARGIN
        // dB beyond that is something else. On the roof Pi, samples lost while the computer fell
        // behind (the host drops what the plugin can't take and doesn't tell it: every channel
        // loses its code phase at a cut) read "⚠ JAMMED: wideband noise, J/N +1.7 dB, C/N0 down
        // 38.4 dB on every satellite". A line (CW / narrowband) keeps the old rule: its effect on a
        // code depends on where it sits, not on its power over the band alone
        const bool line_kind = in.valid && (in.kind == "CW" || in.kind == "narrowband");
        const double explained = in.valid && !in.kind.empty() ? 10 * std::log10(1 + std::pow(10.0, in.jn_db / 10)) : 0.0;
        const bool drop_jam = drop >= 6 && !gap_recent() && (line_kind || drop <= explained + DROP_MARGIN);
        std::string j;
        if (in.valid && !in.kind.empty()) {
            const bool sys_jam = only_db >= 6 && (line_kind || in.jn_db >= SYS_JAM_JN);
            j = (in.jn_db >= 10 || drop_jam || sys_jam ? "⚠ JAMMED: " : "interference: ") + in.kind + fmt(", J/N %+.1f dB", in.jn_db);
            if (!only.empty()) j += ", C/N0 down most on " + only;
            else if (drop >= 3 && gap_recent()) j += fmt("; C/N0 down %.1f dB on every satellite after samples were lost", drop);
            else if (drop >= 3 && (line_kind || drop <= explained + DROP_MARGIN)) j += fmt(", C/N0 down %.1f dB on every satellite", drop);
            else if (drop >= 3) j += fmt("; C/N0 down %.1f dB on every satellite - more than this interference explains", drop);
            if (live.empty() && in.jn_db >= 10) j += " - no satellite received";
        } else if (drop >= 6 && gap_recent()) {
            j = fmt("no; C/N0 down %.1f dB on every satellite after samples were lost (the computer falling behind)", drop);
        } else if (drop >= 6 && coll_held) {
            j = fmt("no; C/N0 down %.1f dB on every satellite with no interference in the band (the antenna or its cable, or samples "
                    "lost: the computer falling behind)",
                    drop);
        } else {
            j = "no";
        }
        jam_ = j;
    }
}

std::string Spoof::sat_flags(int key) const {
    using namespace spoof_impl;
    auto it = sats_.find(key);
    if (it == sats_.end()) return "";
    const SatInfo& v = it->second;
    std::string f;
    auto add = [&](const char* s) { f += (f.empty() ? "" : ", ") + std::string(s); };
    if (v.alike) add("⚠ one direction");
    if (v.dir_ok && v.dir_n >= 10) add("⚠ direction");
    if (v.second_t >= 0 && t_ - v.second_t < SECOND_HOLD_S) add("⚠ 2nd signal");
    if (v.below) add("⚠ below horizon");
    if (v.raim) add("RAIM");
    if (v.dop_bad) add("Doppler");
    if (v.time_jumps) add("time jump");
    return f.empty() ? "ok" : f;
}

std::vector<std::pair<std::string, std::string>> Spoof::sat_detail(int key) const {
    using namespace spoof_impl;
    std::vector<std::pair<std::string, std::string>> d;
    auto it = sats_.find(key);
    if (it == sats_.end()) return d;
    const SatInfo& v = it->second;
    if (v.alike) d.push_back({"⚠ Same direction as", v.alike_with});
    if (v.dir_ok)
        d.push_back({v.dir_n >= 10 ? "⚠ Direction" : "Direction",
                     fmt("signature %.2f of its orbit's", v.dir_rho) +
                         (v.dir_off >= 0 ? fmt(", best from az %.0f°", v.dir_az) + fmt(" el %.0f°", v.dir_el) + fmt(" (%.0f° off)", v.dir_off) : std::string()) +
                         fmt(" - the array fitted on %.0f satellites", arr_n_)});
    if (v.geo_dop_tol > 0)
        d.push_back({v.geo_dop_n >= 5 ? "⚠ Doppler vs its orbit" : "Doppler vs its orbit", fmt("%+.0f Hz", v.geo_dop) + fmt(" (%.0f allowed)", v.geo_dop_tol)});
    if (v.second_t >= 0 && t_ - v.second_t < SECOND_HOLD_S)
        d.push_back({"⚠ Second signal", fmt("%+.2f chips", v.second.dcode_chips) + fmt(" (%+.0f m)", v.second.dcode_chips * C / CHIP_HZ) +
                                            fmt(", %+.0f Hz", v.second.dfreq) + fmt(", %.1f dB-Hz", v.second.cn0) +
                                            fmt(" (the tracked one %.1f)", v.second.cn0_main)});
    if (v.below) d.push_back({"⚠ Below the horizon", fmt("elevation %.1f° from the station", v.el)});
    if (v.side_t >= 0 && t_ - v.side_t < SIDE_SHOW_S)
        d.push_back({"Side peak", fmt("left out of the fix at %+.0f m ", v.side_resid) + fmt("%.0f s ago: tracking on a side peak", t_ - v.side_t) +
                                      " of its own BOC signal, taken off by the tracker - a tracking fault, no spoofing sign"});
    return d;
}

std::vector<std::pair<std::string, std::string>> Spoof::facts() const {
    std::vector<std::pair<std::string, std::string>> f;
    std::string s = verdict_;
    std::vector<const Check*> v;
    for (const auto& [k, c] : checks_)
        if (c.counted) v.push_back(&c);
    std::sort(v.begin(), v.end(), [](const Check* a, const Check* b) { return a->weight > b->weight; });
    for (size_t i = 0; i < v.size() && i < 3; i++) s += (i ? "; " : ": ") + v[i]->text;
    // (the checks leave what a gap straddles out: said while they do)
    if (settling())
        s += (v.empty() ? " - " : "; ") + std::string("checks across the cut paused: samples lost ") + fmt("%.0f s ago", t_ - in_gap_t_) +
             (in_gaps_told_ ? fmt(" (%.0f gaps", in_gaps_) + fmt(", %.0f told by the host)", in_gaps_told_) : fmt(" (%.0f gaps)", in_gaps_));
    f.push_back({"Spoofing check", s});
    {
        // (common forward steps of every signal's time: samples lost before the plugin - USB, the
        // CPU - worth knowing)
        int n = 0;
        double sum = 0, last = 0, last_t = 0;
        for (const auto& [lt, st] : lost_)
            if (t_ - lt <= 3600) {
                n++;
                sum += st;
                last = st;
                last_t = lt;
            }
        if (n)
            f.push_back({"Input", fmt("%.0f step", n) + (n > 1 ? "s" : "") + " of lost samples upstream in the last hour" +
                                      fmt(" (%.2f ms in all", sum * 1e3) + fmt("; the last %+.2f ms", last * 1e3) +
                                      fmt(" = %.0f samples", last * FS) + fmt(", %.0f s ago)", t_ - last_t)});
    }
    f.push_back({"Jamming", jam_});
    if (multi) f.push_back({"C/N0 per system", drops_});
    f.push_back({"Signal levels", levels_});
    if (!auth_.empty()) f.push_back({"Authentication", auth_});   // (only once a decoder authenticates)
    return f;
}

std::vector<kp::Talker> Spoof::talkers() {
    std::vector<kp::Talker> out;
    if (group_.empty() || group_m_ < 2 || !array_on) return out;
    kp::Talker t;
    t.id = "Spoofer";
    t.label = std::to_string(group_.size()) + " PRNs from one direction";
    t.start_s = t_ - 0.2;
    t.end_s = t_;
    t.packet = true;
    t.avg_s = 10;
    t.keep_s = 1800;
    t.m = group_m_;
    t.cov.resize(group_cov_.size());
    for (size_t i = 0; i < group_cov_.size(); i++)
        t.cov[i] = kp::cf(static_cast<float>(group_cov_[i].real()), static_cast<float>(group_cov_[i].imag()));
    out.push_back(t);
    return out;
}

std::string Spoof::verdict() const { return verdict_; }

namespace {
namespace spoof_impl {

// zenith_of on arrays worked out independently (a Python model of the same azimuth-only
// steering, .tmp of the job): a 5-element UCA of 0.08 m at L1 holds to 66-68 deg, 0.12 m to
// 40-44, 0.06 m everywhere (80), 4 elements of 0.08 m only to 10; a 2-antenna line (its
// mirror a tie) and phase offsets of a few degrees still give a limit
bool zenith_selftest(std::string* why) {
    const double K = 2 * M_PI * L1_HZ / C;
    auto uca = [&](int m, double r, double perr, double* hmax = nullptr) {
        std::vector<double> x(static_cast<size_t>(m)), y(static_cast<size_t>(m)), c(static_cast<size_t>(m));
        for (int k = 0; k < m; k++) {
            x[static_cast<size_t>(k)] = r * std::cos(2 * M_PI * k / m) - r;   // relative to antenna 0
            y[static_cast<size_t>(k)] = -r * std::sin(2 * M_PI * k / m);
            c[static_cast<size_t>(k)] = k ? perr * M_PI / 180 * ((k % 2) ? 1 : -1) : 0;
        }
        return Spoof::zenith_of(x, y, c, K, hmax);
    };
    struct Case {
        int m;
        double r, perr, lo, hi;
    } cases[] = {{5, 0.08, 0, 64, 68}, {5, 0.12, 0, 38, 44}, {5, 0.06, 0, 80, 80}, {4, 0.08, 0, 10, 14}, {5, 0.08, 3, 60, 68}};
    for (const Case& q : cases) {
        const double z = uca(q.m, q.r, q.perr);
        if (z < q.lo || z > q.hi) {
            char b[160];
            snprintf(b, sizeof b, "zenith_of: %d elements r %.2f m (phase %.0f deg): %.0f, not %.0f-%.0f", q.m, q.r, q.perr, z, q.lo, q.hi);
            *why = b;
            return false;
        }
    }
    const double line = Spoof::zenith_of({0, 0.095}, {0, 0}, {0, 0}, K);
    if (line < 0) {
        *why = "zenith_of: a 2-antenna line judged unusable at the horizon";
        return false;
    }
    // the horizon fit of a satellite above the limit: low on the 0.08 m UCA (a spoofer's copy
    // there fits ~1: told apart), high on the 4-element one (not told apart)
    double h5 = 1, h4 = 0;
    uca(5, 0.08, 0, &h5);
    uca(4, 0.08, 0, &h4);
    if (h5 >= 0.6 || h4 < 0.6) {
        char b[160];
        snprintf(b, sizeof b, "zenith_of: horizon fit above the limit %.2f (5 x 0.08 m, want < 0.6) / %.2f (4 x 0.08 m, want >= 0.6)", h5, h4);
        *why = b;
        return false;
    }
    char b[240];
    snprintf(b, sizeof b,
             "zenith_of: UCA 5 x 0.08 m at L1 %.0f deg (horizon fit above it %.2f), 0.12 m %.0f, 0.06 m %.0f, 4 x 0.08 m %.0f (%.2f), "
             "5 x 0.08 m with 3-deg phases %.0f; a line %.0f",
             uca(5, 0.08, 0), h5, uca(5, 0.12, 0), uca(5, 0.06, 0), uca(4, 0.08, 0), h4, uca(5, 0.08, 3), line);
    *why = b;
    return true;
}
const SelftestReg st_spoof_zenith("spoof_zenith", zenith_selftest);

// psd_rel: a CW 1 MHz off L1 in BOC(1,1)'s main lobe and C/A's null, 150 kHz off in C/A's main
// lobe and near BOC(1,1)'s centre null
bool psd_selftest(std::string* why) {
    const double fc = 1.023e6;
    const double b1 = psd_rel(Mod::BOC11, fc, 1e6), c1 = psd_rel(Mod::BPSK, fc, 1e6), b0 = psd_rel(Mod::BOC11, fc, 150e3),
                 c0 = psd_rel(Mod::BPSK, fc, 150e3), bp = psd_rel(Mod::BOC11, fc, 0.8 * fc);
    char b[200];
    snprintf(b, sizeof b, "psd_rel at 1 MHz: BOC(1,1) %.2f, BPSK %.4f; at 150 kHz: %.2f, %.2f; BOC(1,1) at 0.8 fc %.2f", b1, c1, b0, c0, bp);
    *why = b;
    return b1 >= 0.5 && c1 < 0.01 && b0 < 0.2 && c0 > 0.9 && bp > 0.95 && bp <= 1.0001;
}
const SelftestReg st_spoof_psd("spoof_psd", psd_selftest);

// the gap rule (Spoof::input_gap) against the rule as stated: random gaps, findings and time steps
bool gaps_selftest(std::string* why) {
    uint64_t z = 0x9E3779B97F4A7C15ull;
    auto rnd = [&z](double a, double b) {
        z ^= z << 13;
        z ^= z >> 7;
        z ^= z << 17;
        return a + (b - a) * static_cast<double>(z >> 11) / 9007199254740992.0;
    };
    int bad = 0, n = 0;
    const char* fixk[] = {"drift", "systime", "raim", "resid", "doppler", "position|GPS", "second|12", "geodop|131", "pcclock", "m|xtime|0", "m|xkp_jump|0", "m|xstep|0"};
    const char* streamk[] = {"m|sbas_crc|130", "m|glo_ham|70", "m|irn_sf_order|200", "auth", "together"};
    const char* live[] = {"spatial", "geodir", "acqdir", "horizon", "fdma|3", "inband", "strong", "uniform", "replay", "tjump",
                          "clock", "ephemeris", "m|xkp_back|0", "m|b1c_quad|40", "m|glo_tb|70"};
    for (int i = 0; i < 20000; i++) {
        const double g = rnd(0, 300), t = g + rnd(-80, 80);
        const bool told = rnd(0, 1) < 0.5, coast = rnd(0, 1) < 0.5;
        // a fix: straddled only right after a told cut, or around an inferred one while a
        // channel that coasted through it hasn't re-anchored (its loss window always)
        const bool fw = told ? (t >= g && t <= g + 2) : (t >= g - 3 && t <= g + 32 && (t <= g || coast));
        bad += straddles(fixk[i % 12], t, g, told, coast) != fw;
        // a stream statistic over its span: straddled when the cut lies in it
        double span = 0;
        gap_class(streamk[i % 5], &span);
        const bool sw = span > 0 && (told ? (g >= t - span - 1 && g <= t) : (g >= t - span - 3 && g <= t + 3));
        bad += straddles(streamk[i % 5], t, g, told, coast) != sw;
        bad += straddles(live[i % 15], t, g, told, coast);
        // time steps: one common step AHEAD after an inferred gap, nothing else
        double anchor = NAN;
        const double a = std::pow(10, rnd(-5, 1)), j1 = (rnd(0, 1) < 0.2 ? -1 : 1) * a;
        const bool w = !told && t >= g - 3 && t <= g + 32;
        bad += reanchor_ok(t, j1, g, told, &anchor) != (w && j1 > 0);
        const double j2 = rnd(0, 1) < 0.5 ? j1 * (1 + rnd(-0.005, 0.005)) : j1 + (rnd(0, 1) < 0.5 ? -1 : 1) * rnd(0.003 + 0.03 * a, 2);
        const bool same = std::fabs(j2 - j1) <= 2e-3 + 0.02 * j1;
        bad += reanchor_ok(t, j2, g, told, &anchor) != (w && j2 > 0 && (j1 > 0 ? same : true));
        n += 5;
    }
    *why = "gap rule (straddled fixes / streams, live checks, the one forward re-anchor): " + std::to_string(bad) + " wrong of " + std::to_string(n);
    return bad == 0;
}
const SelftestReg st_spoof_gaps("spoof_gaps", gaps_selftest);
const SelftestReg st_spoof_replay("spoof_replay", replay_selftest);

// levels together against noise (together_r): random 40 s skies of 4-10 satellites, each with its
// own estimator noise (0.3-0.7 dB rms), trend and multipath wobble (0-1.5 dB, 10-60 s). NOISE: a weak
// emitter (J/N swinging -8..-3 to -2..+2 dB, period 20-90 s; and a stronger swing, -12..-6 to 0..+3
// dB in 20-50 s) lowers every level by its share of the band's power (0.8-1.3 x it; the power read
// +-0.03 dB, the floor creeping) - never "together" once the noise is taken out (<= 1 %); PATH: one
// transmitter's levels (1-3 dB, 8-40 s) with a flat power or a gain step in it (+3..+15 dB for 1-3
// s, the C/N0 unmoved) - every "together" of the levels as they are still one (>= 99 %); LOUD: a
// spoofer whose own power (-12..-3 dB under the noise) raises the band with its levels - the same;
// BOTH: path + weak emitter, the path still seen (>= TOGETHER_BOTH); GAIN: a gain step and
// independent levels, and OUTSIDE: a band power moving that the levels don't follow - no more
// "together" than as they are; in no sky may taking the noise out raise r
bool together_selftest(std::string* why) {
    std::mt19937_64 rng(4711);
    std::uniform_real_distribution<double> U(0, 1);
    std::normal_distribution<double> G(0, 1);
    const int TR = 3000, n = 40;
    int noise_hit = 0, noise_raw = 0, path_raw = 0, path_kept = 0, both_raw = 0, both_kept = 0, gain_raw = 0, gain_hit = 0, raised = 0;
    for (int kind = 0; kind < 7; kind++)
        for (int tr = 0; tr < TR; tr++) {
            const int N = 4 + static_cast<int>(U(rng) * 7);
            std::vector<double> p(n, 0.0), ptrue(n, 0.0), c(n, 0.0);
            const double creep = (U(rng) - 0.5) * 0.4;
            if (kind == 0 || kind == 2 || kind == 4 || kind == 6) {   // a weak emitter
                const bool st = kind == 4;
                const double lo = st ? -12 + 6 * U(rng) : -8 + 5 * U(rng), hi = st ? 3 * U(rng) : -2 + 4 * U(rng),
                             per = st ? 20 + 30 * U(rng) : 20 + 70 * U(rng), ph = 2 * M_PI * U(rng);
                for (int i = 0; i < n; i++) {
                    const double jn = lo + (hi - lo) * (0.5 - 0.5 * std::cos(2 * M_PI * i / per + ph));
                    ptrue[static_cast<size_t>(i)] = 10 * std::log10(1 + std::pow(10.0, jn / 10));
                }
            }
            if ((kind == 1 && U(rng) < 0.5) || kind == 3) {   // a gain step: the power alone
                const int at = static_cast<int>(U(rng) * (n - 4)), len = 1 + static_cast<int>(U(rng) * 3);
                const double g = 3 + 12 * U(rng);
                for (int i = at; i < at + len && i < n; i++) p[static_cast<size_t>(i)] += g;
            }
            if (kind == 1 || kind == 2 || kind == 5) {   // one path
                const double a1 = 1 + 2 * U(rng), p1 = 8 + 32 * U(rng), f1 = 2 * M_PI * U(rng), a2 = 0.5 * U(rng), p2 = 5 + 20 * U(rng);
                for (int i = 0; i < n; i++) c[static_cast<size_t>(i)] = a1 * std::sin(2 * M_PI * i / p1 + f1) + a2 * std::sin(2 * M_PI * i / p2);
            }
            const double loud = -12 + 9 * U(rng);   // (LOUD: the spoofer's power under the noise, dB)
            for (int i = 0; i < n; i++)
                p[static_cast<size_t>(i)] += ptrue[static_cast<size_t>(i)] + creep * i / n + 0.03 * G(rng) +
                                             (kind == 5 ? 10 * std::log10(1 + std::pow(10.0, (loud + c[static_cast<size_t>(i)]) / 10)) : 0.0);
            std::vector<std::vector<double>> lv;
            for (int k = 0; k < N; k++) {
                double share = 0.8 + 0.5 * U(rng);
                const double sd = 0.3 + 0.4 * U(rng), tr2 = (U(rng) - 0.5) * 4, wa = 1.5 * U(rng), wp = 10 + 50 * U(rng), wf = 2 * M_PI * U(rng),
                             gk = 0.8 + 0.4 * U(rng), base = 35 + 15 * U(rng);
                if (kind == 6) share = 0;   // (OUTSIDE: the levels don't follow the band's power)
                std::vector<double> s(static_cast<size_t>(n));
                for (int i = 0; i < n; i++)
                    s[static_cast<size_t>(i)] = base + tr2 * i / n + wa * std::sin(2 * M_PI * i / wp + wf) + sd * G(rng) -
                                                share * ptrue[static_cast<size_t>(i)] + gk * c[static_cast<size_t>(i)];
                lv.push_back(std::move(s));
            }
            double raw = -2;
            const double r = together_r(lv, p, &raw);
            const bool hr = raw > TOGETHER_R, h = r > TOGETHER_R;
            if (r > -2 && raw > -2 && r > raw + 0.02) raised++;
            if (kind == 0 || kind == 4) {
                noise_raw += hr;
                noise_hit += h;
            } else if (kind == 1 || kind == 5) {
                path_raw += hr;
                path_kept += hr && h;
            } else if (kind == 2) {
                both_raw += hr;
                both_kept += hr && h;
            } else {
                gain_raw += hr;
                gain_hit += h;
            }
        }
    char b[500];
    snprintf(b, sizeof b,
             "levels together, %d skies each: noise (2 kinds) %d (as they are: %d), one path (2 kinds) kept %d of %d, path + noise kept %d of %d, gain step / "
             "a power not followed %d (as they are: %d), r raised %d",
             TR, noise_hit, noise_raw, path_kept, path_raw, both_kept, both_raw, gain_hit, gain_raw, raised);
    *why = b;
    return raised == 0 && noise_hit <= 2 * TR / 100 && path_kept >= 0.99 * path_raw && both_kept >= TOGETHER_BOTH * both_raw && gain_hit <= gain_raw + TR / 200;
}
const SelftestReg st_spoof_together("spoof_together", together_selftest);

// check 11 from the roof Pi's frames back in coherent mode: the monitor's last evaluation a single
// tuner's (independent mode: "in-band signal", coherent J/N unset) with 5 tuners and 16 tracked - no sign;
// an evaluation of the 5 with a measured -3 dB - the sign
bool inband_selftest(std::string* why) {
    Interference one;
    one.valid = true;
    one.kind = "in-band signal";
    one.m = 1;   // (coh_jn_db unset: -99)
    Interference five = one;
    five.m = 5;
    five.coh_jn_db = -3;
    const bool stale = inband_sign(one, 5, true, 16), real = inband_sign(five, 5, true, 16), off = inband_sign(five, 5, false, 16);
    char b[200];
    snprintf(b, sizeof b, "a single tuner's evaluation read with 5: %s; 5 antennas' at J/N -3 dB: %s; no array: %s", stale ? "sign" : "none",
             real ? "sign" : "none", off ? "sign" : "none");
    *why = b;
    return !stale && real && !off;
}
const SelftestReg st_spoof_inband("spoof_inband", inband_selftest);

// check 3 against what a fix can know: the roof Pi's GLONASS-only fix (4 satellites, k -2..+1, HDOP
// 18-45, 650 m - 2.4 km off) judges nothing; a GLONASS fix at HDOP 8 off by 80 m per HDOP (the Pi's:
// 34-56) is no sign; a spoofed GLONASS fix at good geometry is; the CDMA tolerance below HDOP 10 is the
// old one, to the metre; a CDMA fix beyond it judges nothing; the run of seconds ends with such a fix
bool position_selftest(std::string* why) {
    auto fix = [](Sys s, int n, double hdop) {
        Fix f;
        f.used = n;
        f.hdop = hdop;
        f.used_sys[static_cast<int>(s)] = n;
        return f;
    };
    auto run = [](const Fix& f, double dist, int secs) {
        double bad = 0;
        bool sign = false;
        for (int i = 0; i < secs; i++) sign = pos_second(pos_tolerance(f, 300), dist, &bad);
        return sign;
    };
    int pi = 0;
    for (double h : {18.1, 21.7, 28.2, 38.5, 45.3})
        for (double d : {650.0, 880.0, 1704.0, 2400.0}) pi += run(fix(Sys::GLO, 4, h), d, 10);
    const bool glo8 = run(fix(Sys::GLO, 4, 8), 640, 10);
    const bool spoofed = run(fix(Sys::GLO, 4, 2.5), 3000, 10), near = run(fix(Sys::GLO, 4, 2.5), 700, 10);
    int same = 0, tried = 0;
    for (double h = 0.5; h <= 10.0; h += 0.25, tried++) same += pos_tolerance(fix(Sys::GPS, 12, h), 300) == std::max(300.0, 6 * h * 5);
    const bool l1 = run(fix(Sys::GPS, 12, 1.0), 3000, 10) && !run(fix(Sys::GPS, 12, 1.0), 250, 10);
    const bool cdma20 = run(fix(Sys::GPS, 4, 20), 1000, 10);
    double bad = 0;
    bool held = false;
    for (int i = 0; i < 3; i++) pos_second(pos_tolerance(fix(Sys::GPS, 6, 1.5), 300), 3000, &bad);
    for (int i = 0; i < 5; i++) held |= pos_second(pos_tolerance(fix(Sys::GPS, 6, 40), 300), 3000, &bad);
    const bool none = pos_tolerance(fix(Sys::GPS, 4, 0), 300) < 0 && pos_tolerance(fix(Sys::GPS, 4, NAN), 300) < 0;
    char b[400];
    snprintf(b, sizeof b,
             "the Pi's GLONASS fix (HDOP 18-45, 650 m - 2.4 km): %d signs of 20; GLONASS HDOP 8 at 640 m: %s; spoofed GLONASS HDOP 2.5 "
             "at 3 km: %s, at 700 m: %s; CDMA tolerance as before at HDOP 0.5-10: %d of %d; L1 HDOP 1 at 3 km / 250 m: %s; CDMA HDOP 20 "
             "at 1 km: %s; 3 s far then HDOP 40: %s; no HDOP: %s",
             pi, glo8 ? "sign" : "none", spoofed ? "sign" : "none", near ? "sign" : "none", same, tried, l1 ? "sign / none" : "WRONG",
             cdma20 ? "sign" : "none", held ? "sign" : "none", none ? "judges nothing" : "judged");
    *why = b;
    return pi == 0 && !glo8 && spoofed && !near && same == tried && l1 && !cdma20 && !held && none;
}
const SelftestReg st_spoof_position("spoof_position", position_selftest);

// the RAIM side-peak rule (SIDE_*), episodes replayed at their fixes (ms after the first outlier; the
// page logs' 1 s frames: a jump logged in the frame at k s came after (k - 1) s): the roof's E28 (+126 m,
// 11 s tracked, 31 dB-Hz, out of one fix, off a side peak by 2 s), E32 (+74 m, 28 dB-Hz, out of one fix,
// off by 2 s; +75 m, 30 dB-Hz, out of one fix, lost 4 s later with no jump), E29 (+61 / +68 m at 0 /
// 1 s, 31 dB-Hz, off by 5 s; then +56 m alone, off in the same second), the Pi's E06 (28 s tracked,
// 29 dB-Hz: +60 / +91 / +69 m at 0 / 1 / 4 s, off by -1.9 / 2 / 6 s, back in the fix at 2 and 3 s -
// its main peak taken as proven at 3 s, the worst case) - no sign; an established strong satellite
// pulled off: signed in its first second; a young weak one pulled off for good: after SIDE_WAIT_S; one
// whose main peak the guard proves at 0.8 s: at 1 s; still out after the guard took it off at 0.9 s:
// once its main peak is proven (2.4 s: at 3 s), else SIDE_WAIT_S after the jump; past the side peak,
// BPSK: at once
bool side_selftest(std::string* why) {
    // -> the outlier's index the RAIM sign is raised at, -1 none (a fix a second: a gap over 1.5 s
    // between outliers starts a new run)
    auto first = [](double side_m, double resid, bool young, double cn0, const std::vector<double>& out, const std::vector<double>& jumps,
                    const std::vector<double>& mains) {
        double run0 = 0;
        for (size_t k = 0; k < out.size(); k++) {
            if (k == 0 || out[k] - out[k - 1] > 1500) run0 = out[k];
            double j = -1e9, mn = -1e9;
            for (double v : jumps)
                if (v <= out[k]) j = std::max(j, v);
            for (double v : mains)
                if (v <= out[k]) mn = std::max(mn, v);
            if (!side_fits(side_m, resid, young, cn0) || !side_held(out[k], out[0], run0, j, mn)) return static_cast<int>(k);
        }
        return -1;
    };
    std::vector<double> every;
    for (int k = 0; k < 30; k++) every.push_back(1000.0 * k);
    const double S = 146.5;
    const int e28 = first(S, 126, true, 31.0, {0}, {1500}, {}), e32 = first(S, 74, false, 28.1, {0}, {1500}, {});
    const int e32_lost = first(S, 75, false, 30.1, {0}, {}, {});
    const int e29 = first(S, 68, false, 30.7, {0, 1000}, {4500}, {}), e29b = first(S, 56, false, 33.3, {0}, {-500}, {});
    const int e06 = first(S, 91, true, 29.5, {0, 1000, 4000}, {-1900, 2000, 6000}, {3000});
    const int strong = first(S, 126, false, 45, every, {}, {});
    const int held = first(S, 126, true, 31.8, every, {}, {});
    const int proven = first(S, 140, true, 40, every, {}, {800});
    const int stays = first(S, 126, true, 31.8, every, {900}, {2400}), stays2 = first(S, 126, true, 31.8, every, {900}, {});
    const int far = first(S, 300, true, 31.8, every, {}, {}), bpsk = first(0, 126, true, 31.8, every, {}, {});
    char b[600];
    snprintf(b, sizeof b,
             "E28 / E32 / E32 lost / E29 / E29 again / E06: %d / %d / %d / %d / %d / %d (-1 = no sign); an established strong "
             "satellite pulled off: %d s; a young weak one for good: %d s; its main peak proven at 0.8 s: %d s; still out after the "
             "guard, its main peak proven at 2.4 s / never: %d / %d s; 300 m off: %d s; BPSK: %d s",
             e28, e32, e32_lost, e29, e29b, e06, strong, held, proven, stays, stays2, far, bpsk);
    *why = b;
    return e28 < 0 && e32 < 0 && e32_lost < 0 && e29 < 0 && e29b < 0 && e06 < 0 && strong == 0 && held == static_cast<int>(SIDE_WAIT_S) &&
           proven == 1 && stays == 3 && stays2 == 6 && far == 0 && bpsk == 0;
}
const SelftestReg st_spoof_side("spoof_side", side_selftest);

}  // namespace spoof_impl
}  // namespace

}  // namespace gnss
