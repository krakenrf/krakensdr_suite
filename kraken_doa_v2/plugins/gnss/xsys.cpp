// Cross-system and cross-signal spoofing checks (xsys.hpp)

#include "xsys.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>

namespace gnss {

// (a namespace of the file's own inside the anonymous one: see spoof.cpp)
namespace {
namespace xsys_impl {

// a distance as the facts give them
std::string dist_txt(double m) { return m >= 2000 ? fmt("%.1f km", m / 1000) : fmt("%.0f m", m); }
// a time offset: ns under 10 us, else us / ms / s
std::string dt_txt(double s) {
    const double a = std::fabs(s);
    if (a < 10e-6) return fmt("%+.0f ns", s * 1e9);
    if (a < 10e-3) return fmt("%+.2f us", s * 1e6);
    if (a < 1) return fmt("%+.2f ms", s * 1e3);
    return fmt("%+.1f s", s);
}
// the clock group's own broadcast offset name (system time - GPS time)
const char* bcast_name(int g) {
    switch (g) {
    case 1: return "GGTO";
    case 2: return "BeiDou - GPS offset (BGTO / A0GPS)";
    case 3: return "tau_GPS";
    case 4: return "NavIC - GPS offset (MT26 / MT17)";
    default: return "offset";
    }
}

constexpr double TIME_TOL_S = 300e-9;   // an offset this far from the broadcast one ...
constexpr int TIME_RUN = 10;            // ... in this many fixes in a row (GPS / Galileo receiver delays: a few ns;
                                        // the generator's BOC vs C/A +2..+4)
constexpr double STEP_MIN_S = 150e-9;   // a step of a system's offset: at least this and 8 MAD of its last fixes
constexpr double STEP_HOLD_S = 120;     // its finding held this long
// ... and only between estimates of comparable quality: an offset's standard error = SIG_RANGE_M (or
// the fix's residual rms, if larger) x its DOP from the solution's covariance (pvt isb_dop); a step
// needs STEP_SIG x the two levels' errors combined, the new fixes' errors at most STEP_WORSE x the
// level's, and the level is made of fixes as good as the new ones (the Pi after a gap train: Galileo
// on 1-2 satellites at HDOP 4 read "stepped -211 ns" for 150 s)
constexpr double SIG_RANGE_M = 5;
constexpr double STEP_SIG = 5;
constexpr double STEP_WORSE = 2;
constexpr int POS_RUN = 3;              // a system's own position far this many seconds in a row: flagged, left out
constexpr int POS_CLEAR = 5;            // ... near again this many: back
constexpr double TM_TOL_M = 300;        // the station's ranges: a residual this far (no height in H_MIN..H_MAX explains)
constexpr int TM_RUN = 3;
constexpr double H_MIN_M = -500, H_MAX_M = 9000;   // the station's height while no good fix gave it
constexpr double FIX_OK_RMS_M = 30;     // a fix whose height is taken / whose GPS clock QZSS is compared with
constexpr int HEIGHTS = 30;             // good fixes' heights kept (their median)
constexpr double JUMP_S = 1e-6, JUMP_PER_S2 = 5e-9;   // the timing solution's step limit (+ x the gap's seconds squared)
constexpr double CODE_TOL_S = 300e-9;   // C/A vs L1C code phase (the same satellite clock: a few ns apart)
constexpr double DOP_TOL_HZ = 10;       // their Dopplers (one carrier, both PLL-tracked: < 1 Hz)
constexpr double DIR_RHO = 0.5;         // their spatial signatures |u^H u2|^2 at least this
constexpr int SIG_RUN = 5;
constexpr double L1C_MISS_S = 90;       // a satellite that sends L1C without it this long (C/A strong, slots free)

// a measurement's pseudorange residual at a known position P (m, before the receiver
// clock): pr - (range - satellite clock + atmosphere), pr from the receive time t_rx (GPS s
// of week); *sin_el = sin(elevation), *dop_m = its Doppler's range rate residual for a
// receiver standing still (m/s: -lambda f - v_sat . u = lambda_L1 x the oscillator's offset)
bool resid_at(const Meas& q, const Vec3& P, double lat, double lon, double h, const IonoUtc& iu, double t_rx, double* r, double* sin_el,
              double* el_deg, double* dop_m) {
    if (!q.eph) return false;
    double dt = 0;
    Vec3 p, v;
    sat_pos(*q.eph, q.t_tx, &p, &dt);
    sat_pos(*q.eph, q.t_tx - dt, &p, &dt, &v);
    double pr = C * wrap_week(t_rx - q.t_gps());
    if (q.corrected()) {
        p = p + q.dsat;
        dt += q.dclk_s;
        pr += q.dpr_m;
    }
    const double rho0 = norm(p - P);
    const double th = OMEGA_E * rho0 / C;
    const Vec3 s{std::cos(th) * p.x + std::sin(th) * p.y, -std::sin(th) * p.x + std::cos(th) * p.y, p.z};
    const Vec3 d = s - P;
    const double rho = norm(d);
    double az, el;
    az_el(P, s, &az, &el);
    double corr;
    if (std::isfinite(q.iono_m)) corr = q.iono_m + tropo_m(el, h);
    else corr = C * klobuchar(iu, lat, lon, az, std::max(el, 0.0), t_rx) * q.iono_scale + tropo_m(el, h);
    *r = pr - (rho - C * dt + corr);
    *sin_el = std::sin(el * M_PI / 180);
    *el_deg = el;
    const Vec3 u = (1.0 / rho) * d;
    *dop_m = -q.lambda * q.doppler - dot(v, u);
    return std::isfinite(*r);
}

// a clock group's residuals r (m, at an assumed height h0) with their sin(elevation) se and
// weights w: r = b + c se - its clock b and, while the station's height isn't known (free_h),
// c = h0 - the true height, kept to a height within H_MIN..H_MAX (going up shortens a range by
// h sin(el): 2 satellites fit exactly while their height lies in there - before, 0 m was
// assumed and a station at 3600 m had two genuine GLONASS satellites "2.9 km apart");
// residuals e = r - b - c se
void fit_group(const std::vector<double>& r, const std::vector<double>& se, const std::vector<double>& w, bool free_h, double h0, double* b,
               double* c, std::vector<double>* e) {
    double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (size_t i = 0; i < r.size(); i++) {
        sw += w[i];
        sx += w[i] * se[i];
        sy += w[i] * r[i];
        sxx += w[i] * se[i] * se[i];
        sxy += w[i] * se[i] * r[i];
    }
    *c = 0;
    const double den = sw * sxx - sx * sx;
    if (free_h && r.size() >= 2 && den > 1e-9 * sw * sw) *c = std::clamp((sw * sxy - sx * sy) / den, h0 - H_MAX_M, h0 - H_MIN_M);
    *b = (sy - *c * sx) / sw;
    e->resize(r.size());
    for (size_t i = 0; i < r.size(); i++) (*e)[i] = r[i] - *b - *c * se[i];
}

}  // namespace xsys_impl
}  // namespace

void XCheck::input_gap(double t, bool told, unsigned coast_groups) {
    gaps_.push_back({t, told, coast_groups});
    while (!gaps_.empty() && t - gaps_.front().t > 180) gaps_.pop_front();
    if (!told) reanchored_ = false;
    // (what was measured since that straddles it: out)
    for (int g = 0; g < NUM_CLK; g++) {
        GroupTime& G = gt_[static_cast<size_t>(g)];
        while (!G.hist.empty() && straddle(g, G.hist.back().first)) G.hist.pop_back();
        if (straddle(g, G.step_t)) G.step_txt.clear();
    }
}

bool XCheck::straddle(int g, double t) const {
    static const double settle[NUM_CLK] = {8, 32, 20, 4, 14};
    for (const XGap& x : gaps_) {
        const double s = g < 0 ? 32 : settle[static_cast<size_t>(g)];
        const bool coast = g < 0 ? x.groups != 0 : ((x.groups >> g) & 1u) != 0;
        if (x.told ? (t >= x.t && t <= x.t + 2) : (t >= x.t - 3 && t <= x.t + (coast ? s : 0))) return true;
    }
    return false;
}

void XCheck::reset() {
    gaps_.clear();
    reanchored_ = false;
    anchor_ = NAN;
    anchor_t_ = -1e9;
    sf_ = {};
    out_.fill(false);
    tried_.fill(false);
    gone_.fill(false);
    h_known_ = false;
    hs_.clear();
    gt_ = {};
    qz_bad_ = gq_bad_ = 0;
    qz_out_ = false;
    qz_off_ = NAN;
    tm_ = Timing{};
    st_t_.clear();
    tm_drift_ = 0;
    kp_bad_.clear();
    pend_t_ = jump_t_ = -1e9;
    pairs_.clear();
    l1c_seen_.clear();
    l1c_miss_.clear();
    sig_fact_.clear();
}

std::string XCheck::left_out_names() const {
    std::string s;
    for (int i = 0; i < NUM_SYS; i++)
        if (left_out(static_cast<Sys>(i))) s += (s.empty() ? "" : ", ") + std::string(sys_name(static_cast<Sys>(i)));
    return s;
}

void XCheck::note_height(double h) {
    using namespace xsys_impl;
    if (!std::isfinite(h) || h < H_MIN_M || h > H_MAX_M) return;
    hs_.push_back(h);
    while (hs_.size() > static_cast<size_t>(HEIGHTS)) hs_.pop_front();
    h_ = gnss::median(std::vector<double>(hs_.begin(), hs_.end()));
    h_known_ = true;
}

// ---- POSITION ----

void XCheck::positions(const std::vector<Meas>& meas, const IonoUtc& iu, double t_guess, const Vec3* pg, const double* st, bool first) {
    using namespace xsys_impl;
    std::array<int, NUM_SYS> n{};
    for (const auto& q : meas) n[static_cast<size_t>(q.sys)]++;
    int systems = 0;
    for (int c : n) systems += c > 0;
    for (int s = 0; s < NUM_SYS; s++) {
        SysFix& f = sf_[static_cast<size_t>(s)];
        f.ok = false;
        f.far = false;
        f.n = n[static_cast<size_t>(s)];
        f.dist = f.spread = -1;
    }
    if (systems < 2) {
        for (auto& f : sf_) {
            f.far_n = f.near_n = 0;
            f.flagged = false;
        }
        out_.fill(false);
        return;
    }
    // each system with >= 4 satellites solved alone
    for (int s = 0; s < NUM_SYS; s++) {
        SysFix& f = sf_[static_cast<size_t>(s)];
        if (f.n < 4) continue;
        std::vector<Meas> m;
        for (const auto& q : meas)
            if (static_cast<int>(q.sys) == s) m.push_back(q);
        Fix fx;
        if (!solve(m, iu, t_guess, pg, &fx) || fx.used < 4 || fx.pdop > 50 || !std::isfinite(fx.lat)) continue;
        f.ok = true;
        f.pos = fx.pos;
        f.lat = fx.lat;
        f.lon = fx.lon;
        f.h = fx.h;
        f.hdop = fx.hdop;
        f.t_rx = fx.t_rx;
    }
    auto tol_of = [&](const SysFix& f) { return std::max(pos_tol_m, 30 * f.hdop); };
    // the reference: the station's location; without it the systems' own fixes - a system
    // apart from two others that agree with each other
    Vec3 P;
    bool have_p = false, p_h_known = h_known_, p_h_meas = false;
    double plat = 0, plon = 0, ph = h_known_ ? h_ : 0;
    if (st) {
        plat = st[0];
        plon = st[1];
        for (int s = 0; s < NUM_SYS; s++) {
            SysFix& f = sf_[static_cast<size_t>(s)];
            if (!f.ok) continue;
            f.dist = ground_dist_m(st[0], st[1], f.lat, f.lon);
            f.far = f.dist > tol_of(f);
        }
        P = lla_to_ecef(plat, plon, ph);
        have_p = true;
    } else {
        for (int s = 0; s < NUM_SYS; s++) {
            SysFix& f = sf_[static_cast<size_t>(s)];
            if (!f.ok) continue;
            // two other systems agreeing with each other, this one far from both
            std::vector<int> o;
            for (int k = 0; k < NUM_SYS; k++)
                if (k != s && sf_[static_cast<size_t>(k)].ok) o.push_back(k);
            for (size_t a = 0; a < o.size() && !f.far; a++)
                for (size_t b = a + 1; b < o.size() && !f.far; b++) {
                    const SysFix &A = sf_[static_cast<size_t>(o[a])], &B = sf_[static_cast<size_t>(o[b])];
                    const double ab = ground_dist_m(A.lat, A.lon, B.lat, B.lon);
                    const double da = ground_dist_m(f.lat, f.lon, A.lat, A.lon), db = ground_dist_m(f.lat, f.lon, B.lat, B.lon);
                    if (ab <= std::max(tol_of(A), tol_of(B)) && da > std::max(tol_of(f), tol_of(A)) && db > std::max(tol_of(f), tol_of(B))) {
                        f.far = true;
                        f.dist = std::min(da, db);
                    }
                }
        }
        // the position of the systems that agree (not far; two or more of them agreeing with
        // each other - one alone might be the faked one): the others' clock-only check below
        int k = 0;
        bool agree = true;
        Vec3 acc;
        for (int s = 0; s < NUM_SYS; s++) {
            const SysFix& f = sf_[static_cast<size_t>(s)];
            if (!f.ok || f.far) continue;
            for (int q = 0; q < s; q++) {
                const SysFix& o = sf_[static_cast<size_t>(q)];
                if (o.ok && !o.far && ground_dist_m(f.lat, f.lon, o.lat, o.lon) > std::max(tol_of(f), tol_of(o))) agree = false;
            }
            acc = acc + f.pos;
            k++;
            ph = f.h;
        }
        if (k >= 2 && agree && k < systems) {
            P = (1.0 / k) * acc;
            ecef_to_lla(P, &plat, &plon, &ph);
            have_p = true;
            p_h_known = true;
            p_h_meas = true;
        }
    }
    // a system with 2-3 satellites: its own clock at that position - its ranges' spread (the
    // height not known: what no height within H_MIN..H_MAX explains - fit_group)
    if (have_p) {
        double tmax = -1e30;
        for (const auto& q : meas) tmax = std::max(tmax, q.t_gps());
        const double trx = t_guess > 0 ? t_guess : tmax + 0.075;
        for (int s = 0; s < NUM_SYS; s++) {
            SysFix& f = sf_[static_cast<size_t>(s)];
            if (f.ok || f.n < 2) continue;
            std::vector<double> r, ses;
            for (const auto& q : meas) {
                if (static_cast<int>(q.sys) != s) continue;
                double x, se, el, dm;
                if (resid_at(q, P, plat, plon, ph, iu, trx, &x, &se, &el, &dm)) {
                    r.push_back(x);
                    ses.push_back(se);
                }
            }
            if (r.size() < 2) continue;
            double b, c;
            std::vector<double> e;
            fit_group(r, ses, std::vector<double>(r.size(), 1.0), !p_h_known, ph, &b, &c, &e);
            double sp = 0;
            for (double x : e) sp = std::max(sp, std::fabs(x));
            f.spread = sp;
            f.h_free = !p_h_known;
            f.h_meas = p_h_meas;
            f.far = sp > pos_tol_m;
        }
    }
    // every system far from the station: the whole sky faked, or the station's location
    // wrong - the fix's own check says so; none is singled out
    int eval = 0, far = 0;
    for (const auto& f : sf_)
        if (f.ok || f.spread >= 0) {
            eval++;
            far += f.far;
        }
    if (far == eval)
        for (auto& f : sf_) f.far = false;
    // hysteresis -> flagged (left out of the fix; an own fix far before the first fix at once - it
    // would pull that fix: a QZSS-spoofed sky's first fix was 6 km under the ground. A clock-only
    // spread then at once too when no height explains it (free height: what is left of the QZSS
    // spoofer's 3 km was 570-610 m) or at the height the other systems' fixes measure (no
    // station location), at the station's height from the good fixes only far beyond the limit)
    for (int s = 0; s < NUM_SYS; s++) {
        SysFix& f = sf_[static_cast<size_t>(s)];
        if (f.far) {
            f.far_n++;
            f.near_n = 0;
            if (f.far_n >= (first && (f.ok || f.spread > (f.h_free || f.h_meas ? 1 : 5) * pos_tol_m) ? 1 : POS_RUN)) f.flagged = true;
        } else {
            f.far_n = 0;
            if (f.flagged && (f.ok || f.spread >= 0) && ++f.near_n >= POS_CLEAR) f.flagged = false;
            if (!f.n) f.flagged = false;
        }
        out_[static_cast<size_t>(s)] = f.flagged;
    }
}

void XCheck::position_hints(const double* st, const std::vector<Meas>& fix_meas, std::vector<SpoofHint>* out) {
    using namespace xsys_impl;
    // (a system is out when none of its satellites is left in the fix - by this check or another:
    // the one-direction PRNs ...; GPS faked beside 2 Galileo + 2 QZSS satellites stayed in it and
    // the text said it was out)
    std::array<bool, NUM_SYS> in{};
    for (const auto& q : fix_meas) in[static_cast<size_t>(q.sys)] = true;
    for (int s = 0; s < NUM_SYS; s++) {
        tried_[static_cast<size_t>(s)] = left_out(static_cast<Sys>(s));
        gone_[static_cast<size_t>(s)] = !in[static_cast<size_t>(s)];
    }
    auto tol_of = [&](const SysFix& f) { return std::max(pos_tol_m, 30 * f.hdop); };
    // the findings
    for (int s = 0; s < NUM_SYS; s++) {
        const SysFix& f = sf_[static_cast<size_t>(s)];
        if (!f.flagged || !f.far) continue;
        std::string others;
        for (int k = 0; k < NUM_SYS; k++) {
            const SysFix& o = sf_[static_cast<size_t>(k)];
            if (k == s || !o.ok || o.far) continue;
            others += (others.empty() ? "" : ", ") + std::string(sys_name(static_cast<Sys>(k))) + "'s " +
                      (st ? dist_txt(ground_dist_m(st[0], st[1], o.lat, o.lon)) : std::string("agreeing"));
        }
        const std::string nm = sys_name(static_cast<Sys>(s));
        std::string txt;
        if (f.ok)
            txt = nm + "'s own fix (" + std::to_string(f.n) + " satellites) is " + dist_txt(f.dist) +
                  (st ? " from the station's location" : " from the other systems' fixes") + (others.empty() ? "" : " (" + others + ")");
        else
            txt = nm + "'s " + std::to_string(f.n) + " satellites' ranges disagree by " + dist_txt(f.spread) + " at " +
                  (st ? "the station's location" : "the other systems' position") +
                  (f.h_free ? " (its own clock, at any height from -500 to 9000 m; too few for a fix of its own)"
                            : " (its own clock; too few for a fix of its own)");
        txt += std::string(" - its signals are not the satellites'") +
               (gone_[static_cast<size_t>(s)] ? " (left out of the fix)" : " (it can't be left out of the fix: too few satellites of the other systems)");
        out->push_back({"xpos|" + nm, 0, 3, txt});
    }
    // without the station: two systems' own fixes apart, nothing to tell which
    if (!st) {
        std::vector<int> ok;
        for (int s = 0; s < NUM_SYS; s++)
            if (sf_[static_cast<size_t>(s)].ok) ok.push_back(s);
        if (ok.size() == 2) {
            const SysFix &A = sf_[static_cast<size_t>(ok[0])], &B = sf_[static_cast<size_t>(ok[1])];
            const double d = ground_dist_m(A.lat, A.lon, B.lat, B.lon);
            if (d > std::max(tol_of(A), tol_of(B)))
                out->push_back({"xpos2", 0, 2,
                                std::string(sys_name(static_cast<Sys>(ok[0]))) + "'s and " + sys_name(static_cast<Sys>(ok[1])) + "'s own fixes " +
                                    dist_txt(d) + " apart - one system's signals faked (the station's location would tell which)"});
        }
    }
}

// ---- TIME ----

void XCheck::offset(int g, int ref, double off, double sig, double t, std::vector<SpoofHint>* out) {
    using namespace xsys_impl;
    GroupTime& G = gt_[static_cast<size_t>(g)];
    if (G.ref != ref) {
        G.hist.clear();
        G.ref = ref;
        G.bad_n = 0;
    }
    G.last = off;
    if (straddle(g, t)) return;   // (measured while a gap's times settle)
    G.hist.push_back({t, off, sig});
    while (G.hist.size() > 60 || (!G.hist.empty() && t - G.hist.front().first > 120)) G.hist.pop_front();
    const double bg = bcast[static_cast<size_t>(g)], br = ref == 0 ? 0.0 : bcast[static_cast<size_t>(ref)];
    G.diff = NAN;
    if (!std::isfinite(bg) || !std::isfinite(br)) {
        G.bad_n = 0;
        return;
    }
    G.diff = off - (bg - br);
    G.bad_n = std::fabs(G.diff) > TIME_TOL_S ? G.bad_n + 1 : 0;
    if (G.bad_n < TIME_RUN) return;
    const int w = std::fabs(G.diff) >= 1e-6 ? 2 : 1;
    if (g == 1 && ref == 0 && std::fabs(G.diff) < 1e-6)   // (Galileo's as it was)
        out->push_back({"ggto", 0, 1, fmt("Galileo - GPS time %+.0f ns off the broadcast GGTO (one system's time disagrees)", G.diff * 1e9)});
    else
        out->push_back({std::string("xtime|") + clock_group_name(g), 0, w,
                        std::string(clock_group_name(g)) + " - " + clock_group_name(ref) + " time " + dt_txt(G.diff) + " off the broadcast " +
                            (ref == 0 ? bcast_name(g) : "offsets") + " (one system's time disagrees)"});
}

// a step of a group's offset: its last 3 fixes all beyond the earlier ones' median, together
void XCheck::steps(double t) {
    using namespace xsys_impl;
    std::array<double, NUM_CLK> step{};
    std::array<bool, NUM_CLK> stepped{};
    int ref = -1, present = 0;
    for (int g = 0; g < NUM_CLK; g++) {
        GroupTime& G = gt_[static_cast<size_t>(g)];
        if (G.hist.empty() || t - G.hist.back().first > 2) continue;
        present++;
        ref = G.ref;
        if (G.hist.size() < 3) continue;
        // the new fixes (the last 3) and the level before them - of fixes as good as the new ones
        double sl = 0;
        for (size_t i = G.hist.size() - 3; i < G.hist.size(); i++) sl = std::max(sl, G.hist[i].sig);
        // a remark from fixes worse than the level's: back at that level (as good an estimate), it ends
        if (!G.step_txt.empty() && std::isfinite(G.pre) && G.step_sig > G.pre_sig && sl <= G.pre_sig * 1.25) {
            bool back = true;
            for (size_t i = G.hist.size() - 3; i < G.hist.size(); i++)
                back = back && std::fabs(G.hist[i].second - G.pre) <= std::max(STEP_MIN_S, STEP_SIG * std::hypot(sl, G.pre_sig)) / 2;
            if (back) {
                G.step_txt.clear();
                G.step_t = -1e9;
            }
        }
        if (G.hist.size() < 13) continue;
        std::vector<double> base, last, bsig;
        for (size_t i = 0; i < G.hist.size(); i++) {
            if (i + 3 >= G.hist.size()) last.push_back(G.hist[i].second);
            else if (G.hist[i].sig <= STEP_WORSE * sl) {
                base.push_back(G.hist[i].second);
                bsig.push_back(G.hist[i].sig);
            }
        }
        if (base.size() > 30) {
            base.erase(base.begin(), base.end() - 30);
            bsig.erase(bsig.begin(), bsig.end() - 30);
        }
        if (base.size() < 10) continue;
        const double b = median(base), sb = median(bsig);
        if (sl > STEP_WORSE * sb) continue;   // (the new fixes worse than the level's: no verdict)
        std::vector<double> dev;
        for (double x : base) dev.push_back(std::fabs(x - b));
        const double thr = std::max({STEP_MIN_S, 8 * 1.4826 * median(dev), STEP_SIG * std::hypot(sl, sb)});
        bool all = true;
        int sgn = 0;
        double lo = 1e30, hi = -1e30;
        for (double x : last) {
            const double d = x - b;
            all = all && std::fabs(d) > thr && (sgn == 0 || (d > 0) == (sgn > 0));
            sgn = d > 0 ? 1 : -1;
            lo = std::min(lo, x);
            hi = std::max(hi, x);
        }
        if (!all || hi - lo > thr / 2) continue;
        G.pre = b;
        G.pre_sig = sb;
        G.step_sig = sl;
        stepped[static_cast<size_t>(g)] = true;
        step[static_cast<size_t>(g)] = median(last) - b;
    }
    if (ref < 0) return;
    // every other group (two or more) stepped alike against the reference: the reference's time stepped
    std::vector<int> st;
    for (int g = 0; g < NUM_CLK; g++)
        if (stepped[static_cast<size_t>(g)]) st.push_back(g);
    if (st.empty()) return;
    bool alike = st.size() >= 2 && static_cast<int>(st.size()) == present;
    for (size_t i = 1; i < st.size(); i++)
        alike = alike && std::fabs(step[static_cast<size_t>(st[i])] - step[static_cast<size_t>(st[0])]) <=
                             std::max(100e-9, 0.2 * std::fabs(step[static_cast<size_t>(st[0])]));
    std::string txt;
    if (alike) {
        std::string names;
        for (int g : st) names += (names.empty() ? "" : ", ") + std::string(clock_group_name(g));
        txt = std::string(clock_group_name(ref)) + "'s time stepped " + dt_txt(-step[static_cast<size_t>(st[0])]) + fmt(" at %.0f s", t) +
              " against " + names + " (steady among themselves): " + clock_group_name(ref) + "'s signals' time changed (faked?)";
    }
    for (int g : st) {
        GroupTime& G = gt_[static_cast<size_t>(g)];
        if (!alike) {
            G.step_txt = std::string(clock_group_name(g)) + " - " + clock_group_name(ref) + " time stepped " + dt_txt(step[static_cast<size_t>(g)]) +
                         fmt(" at %.0f s", t) +
                         (present >= 2 ? " while the other systems' stayed: " + std::string(clock_group_name(g)) + "'s signals' time changed (faked?)"
                                       : std::string(": one of the two systems' time changed (faked?)"));
        } else {
            G.step_txt = txt;
        }
        G.step = step[static_cast<size_t>(g)];
        G.step_t = t;
        // the new level is the base from now on
        while (G.hist.size() > 3) G.hist.pop_front();
    }
}

// the steps' findings, held STEP_HOLD_S (one per text: a reference's step names every group alike)
void XCheck::step_hints(double t, std::vector<SpoofHint>* out) const {
    using namespace xsys_impl;
    std::vector<std::string> told;
    for (const auto& G : gt_) {
        if (t - G.step_t >= STEP_HOLD_S || G.step_txt.empty()) continue;
        if (std::find(told.begin(), told.end(), G.step_txt) != told.end()) continue;
        told.push_back(G.step_txt);
        out->push_back({"xstep|" + G.step_txt, 0, 2, G.step_txt});
    }
}

void XCheck::times(const Fix& f, const std::vector<Meas>& meas, const std::vector<Meas>& all, const IonoUtc& iu, const double* st, double t,
                   std::vector<SpoofHint>* out) {
    using namespace xsys_impl;
    // GPS itself in doubt: its own fix far from the station's location / the agreeing systems'
    const SysFix& GP = sf_[static_cast<size_t>(Sys::GPS)];
    const bool gps_doubt = GP.flagged || GP.far;
    // the station's height: only from a good fix (near the station, small residuals, no system
    // flagged - F1 of the verification: a GPS-spoofed compromise fix's 2358 m)
    {
        bool good = f.rms <= FIX_OK_RMS_M && !qz_out_ && !gps_doubt;
        for (const auto& x : sf_) good = good && !x.flagged;
        if (st) good = good && ground_dist_m(st[0], st[1], f.lat, f.lon) <= pos_tol_m;
        if (good) note_height(f.h);
    }
    tm_.ok = false;
    const int ref = f.ref_group;
    // the systems in the reference's clock group changed (one left out, back): the offsets' history
    // starts over - it moves that clock (QZSS 3.9 us off, left out: Galileo's and BeiDou's offsets
    // to GPS "stepped" 0.9 / 1.1 us). (Another group leaving the fix goes on by its own fix)
    {
        int mask = 1 << (8 + ref);
        for (int s = 0; s < NUM_SYS; s++)
            if (f.used_sys[static_cast<size_t>(s)] && clock_group(static_cast<Sys>(s)) == ref) mask |= 1 << s;
        if (mask != comp_)
            for (auto& G : gt_) G.hist.clear();
        comp_ = mask;
    }
    for (int g = 0; g < NUM_CLK; g++) {
        if (g == ref) continue;
        if (f.group_on[static_cast<size_t>(g)]) {
            offset(g, ref, -f.isb_s[static_cast<size_t>(g)], std::max(SIG_RANGE_M, f.rms) * f.isb_dop[static_cast<size_t>(g)] / C, t, out);
            continue;
        }
        // a system not in the fix (left out: its position, its PRNs from one direction or with
        // second signals): its own fix's time against the fix's
        for (int s = 0; s < NUM_SYS; s++)
            if (clock_group(static_cast<Sys>(s)) == g && sf_[static_cast<size_t>(s)].ok) {
                // (its own fix's clock: an error as its position's - its HDOP, at least 1)
                offset(g, ref, wrap_week(sf_[static_cast<size_t>(s)].t_rx - f.t_rx),
                       std::max(SIG_RANGE_M, f.rms) * std::max(1.0, sf_[static_cast<size_t>(s)].hdop) / C, t, out);
                break;
            }
    }
    // QZSS runs on GPS time (QZSST = GPST): its satellites' mean residual at the fix's position and
    // GPS time (in the fix or left out of it: all = the measurements before the exclusions) against
    // the GPS satellites' (QZSS in the fix pulls the shared clock: GPS's residuals then share a bias)
    {
        int ngps = 0;
        double sg = 0;
        std::vector<double> rq;
        for (const auto& q : meas) {
            double r, se, el, dm;
            if (q.used && q.sys == Sys::GPS && resid_at(q, f.pos, f.lat, f.lon, f.h, iu, f.t_rx, &r, &se, &el, &dm)) {
                ngps++;
                sg += r;
            }
        }
        for (const auto& q : all) {
            double r, se, el, dm;
            if (q.sys == Sys::QZSS && resid_at(q, f.pos, f.lat, f.lon, f.h, iu, f.t_rx, &r, &se, &el, &dm)) rq.push_back(r);
        }
        qz_off_ = NAN;
        if (ngps >= 5 && !rq.empty() && f.ref_group == 0) {
            double s = 0;
            for (double x : rq) s += x / static_cast<double>(rq.size());
            qz_off_ = (s - sg / ngps) / C;
            const bool big = std::fabs(qz_off_) >= 1e-6;
            if (gps_doubt) {
                // GPS itself in doubt (its own fix far / flagged): GPS time is no reference - the
                // faked GPS made genuine QZSS "1110 ns off GPS" and left it out (F2).
                // QZSS agreeing at the station's location then points at GPS
                qz_bad_ = 0;
                qz_out_ = false;
                const SysFix& Q = sf_[static_cast<size_t>(Sys::QZSS)];
                const bool qz_fine = st && Q.n >= 2 && !Q.flagged && !Q.far && (Q.ok ? Q.dist >= 0 : Q.spread >= 0);
                gq_bad_ = big && qz_fine ? gq_bad_ + 1 : 0;
                if (gq_bad_ >= TIME_RUN)
                    out->push_back({"xtime|GPS-QZSS", 0, 1,
                                    "GPS time " + dt_txt(-qz_off_) + " off QZSS time (QZSST = GPST) while QZSS's satellites agree at the station's "
                                    "location and GPS's own position doesn't - GPS's signals' time is not the satellites'"});
            } else {
                gq_bad_ = 0;
                qz_bad_ = std::fabs(qz_off_) > TIME_TOL_S ? qz_bad_ + 1 : 0;
                // (left out from 1 us on, after 3 fixes: its satellites pull the GPS group's clock and with
                // it the fix - a QZSS-only time spoofer's 3.9 us made residuals of 352 m rms)
                qz_out_ = big && qz_bad_ >= 3;
                const bool really = tried_[static_cast<size_t>(Sys::QZSS)], gone = gone_[static_cast<size_t>(Sys::QZSS)];
                if (qz_bad_ >= (big ? 3 : TIME_RUN))
                    out->push_back({"xtime|QZSS", 0, big ? 2 : 1,
                                    "QZSS time " + dt_txt(qz_off_) + " off GPS time (its satellites' mean residual; QZSST = GPST) - one system's time disagrees" +
                                        (!qz_out_ ? std::string()
                                                  : !really ? std::string(" (to be left out of the fix)")
                                                            : gone ? std::string(" (left out of the fix)")
                                                                       : std::string(" (it can't be left out of the fix: too few satellites of the other systems)"))});
            }
        } else {
            qz_bad_ = gq_bad_ = 0;
            qz_out_ = false;
        }
    }
    steps(t);
    step_hints(t, out);
}

// ---- known-position TIMING ----

void XCheck::timing(std::vector<Meas>& meas, const IonoUtc& iu, const double* st, double n_rx, double t, int need,
                    std::vector<SpoofHint>* out) {
    using namespace xsys_impl;
    tm_ = Timing{};
    if (!st || meas.empty()) return;
    const double ph = h_known_ ? h_ : 0;
    const Vec3 P = lla_to_ecef(st[0], st[1], ph);
    double tmax = -1e30;
    for (const auto& q : meas) tmax = std::max(tmax, q.t_gps());
    const double trx = tmax + 0.075;
    const size_t n = meas.size();
    std::vector<double> r(n, NAN), se(n, 0), el(n, 0), dm(n, NAN);
    std::vector<char> ok(n, 0);
    for (size_t i = 0; i < n; i++) ok[i] = resid_at(meas[i], P, st[0], st[1], ph, iu, trx, &r[i], &se[i], &el[i], &dm[i]) && el[i] > -5;
    // each clock group's clock - and, while the height isn't known, ONE height for all of them within
    // H_MIN..H_MAX that fits the satellites best (r = b_group + c sin(el), c = assumed - true height,
    // the groups' clocks eliminated: c from the deviations from each group's mean; a station at
    // 3600 m had "2.9 km apart" from two genuine GLONASS satellites with 0 m assumed)
    std::array<double, NUM_CLK> b{};
    std::array<int, NUM_CLK> ng{};
    std::vector<double> e(n, 0), w(n, 0);
    std::array<double, NUM_CLK> sw{}, sr{}, ssv{};
    for (size_t i = 0; i < n; i++) {
        if (!ok[i]) continue;
        const size_t g = static_cast<size_t>(clock_group(meas[i].sys));
        w[i] = el[i] >= 30 ? 1.0 : std::max(0.15, se[i] / 0.5);
        ng[g]++;
        sw[g] += w[i];
        sr[g] += w[i] * r[i];
        ssv[g] += w[i] * se[i];
    }
    double c = 0;
    if (!h_known_) {
        double num = 0, den = 0, tot = 0;
        for (size_t i = 0; i < n; i++) {
            if (!ok[i]) continue;
            const size_t g = static_cast<size_t>(clock_group(meas[i].sys));
            const double dr = r[i] - sr[g] / sw[g], ds = se[i] - ssv[g] / sw[g];
            num += w[i] * dr * ds;
            den += w[i] * ds * ds;
            tot += w[i];
        }
        if (den > 1e-9 * tot) c = std::clamp(num / den, ph - H_MAX_M, ph - H_MIN_M);
    }
    for (int g = 0; g < NUM_CLK; g++)
        if (ng[static_cast<size_t>(g)]) b[static_cast<size_t>(g)] = (sr[static_cast<size_t>(g)] - c * ssv[static_cast<size_t>(g)]) / sw[static_cast<size_t>(g)];
    for (size_t i = 0; i < n; i++)
        if (ok[i]) e[i] = r[i] - b[static_cast<size_t>(clock_group(meas[i].sys))] - c * se[i];
    int ref = -1, groups = 0, cnt = 0;
    for (int g = 0; g < NUM_CLK; g++)
        if (ng[static_cast<size_t>(g)]) {
            groups++;
            cnt += ng[static_cast<size_t>(g)];
            if (ref < 0) ref = g;
        }
    if (ref < 0) return;
    tm_.ok = true;
    tm_.n = cnt;
    tm_.groups = groups;
    tm_.need = need;
    tm_.n_rx = n_rx;
    tm_.t_rx = trx - b[static_cast<size_t>(ref)] / C;
    {
        std::string s;
        for (int g = 0; g < NUM_CLK; g++)
            if (ng[static_cast<size_t>(g)])
                s += (s.empty() ? "" : ", ") + std::string(clock_group_name(g)) + " " + std::to_string(ng[static_cast<size_t>(g)]);
        tm_.sys = s;
    }
    double ss = 0;
    for (size_t i = 0; i < n; i++)
        if (ok[i]) {
            ss += e[i] * e[i];
            if (std::fabs(e[i]) > std::fabs(tm_.worst_m) || tm_.worst.empty()) {
                tm_.worst_m = e[i];
                tm_.worst = sat_name(meas[i].key);
            }
        }
    tm_.rms = std::sqrt(ss / std::max(1, cnt));
    // the oscillator from the Dopplers (the station standing still)
    {
        std::vector<double> d;
        for (size_t i = 0; i < n; i++)
            if (ok[i] && std::isfinite(dm[i])) d.push_back(dm[i] / LAMBDA);
        if (!d.empty()) {
            tm_.drift = median(d);
            tm_.have_drift = true;
        }
    }
    // the ranges' consistency: a group's 2+ satellites (a spoofed one's range is off)
    const double tol = TM_TOL_M;
    for (int g = 0; g < NUM_CLK; g++) {
        if (ng[static_cast<size_t>(g)] < 2) continue;
        size_t w = n;
        for (size_t i = 0; i < n; i++)
            if (ok[i] && clock_group(meas[i].sys) == g && (w == n || std::fabs(e[i]) > std::fabs(e[w]))) w = i;
        if (w == n) continue;
        const int key = meas[w].key;
        // (counted per group: which satellite is the worst may change from second to second)
        int& bad = kp_bad_[-1 - g];
        if (std::fabs(e[w]) <= tol) {
            bad = 0;
            continue;
        }
        if (++bad < TM_RUN) continue;
        std::string txt;
        if (ng[static_cast<size_t>(g)] == 2) {
            std::string other;
            for (size_t i = 0; i < n; i++)
                if (ok[i] && i != w && clock_group(meas[i].sys) == g) other = sat_name(meas[i].key);
            txt = sat_name(key) + " and " + other + ": their ranges disagree by " + dist_txt(2 * std::fabs(e[w])) +
                  " at the station's location (" + clock_group_name(g) + "'s own clock" + (h_known_ ? "" : ", at any height from -500 to 9000 m");
        } else {
            txt = sat_name(key) + "'s range " + dist_txt(std::fabs(e[w])) + (e[w] > 0 ? " long" : " short") + " against the other " +
                  clock_group_name(g) + " satellites' at the station's location (their own clock" + (h_known_ ? "" : " and height");
        }
        txt += fmt("; no fix: %.0f satellites needed) - a spoofed satellite, or the station's location wrong", need);
        out->push_back({std::string("xkp|") + clock_group_name(g), key, 2, txt});
    }
    // the other groups' offsets to the reference (against the broadcast ones, steps)
    for (int g = 0; g < NUM_CLK; g++)
        if (g != ref && ng[static_cast<size_t>(g)])   // (each clock a mean of its group's ranges: 1 / n each)
            offset(g, ref, -(b[static_cast<size_t>(g)] - b[static_cast<size_t>(ref)]) / C,
                   std::max(SIG_RANGE_M, tm_.rms) * std::sqrt(1.0 / ng[static_cast<size_t>(g)] + 1.0 / std::max(1, ng[static_cast<size_t>(ref)])) / C, t, out);
    steps(t);
    step_hints(t, out);
    // the time against the sample clock: a step of it (the signals' time changed). Each satellite's
    // own receive-time estimate against its last one (<= 30 s back: across a takeover too - all
    // lost, the counterfeits found under the same PRNs), the median of them: a change of the set or
    // of the height fitted moves the solution's time by the residuals (2 NavIC satellites at 4300 m
    // "jumped -3464 ns"), not each satellite's. The oscillator's drift rate (a TCXO's 0.01 ppm / s)
    // grows quadratically over a gap
    {
        const double drift = tm_.have_drift ? tm_.drift : tm_drift_;
        if (tm_.have_drift) tm_drift_ = tm_.drift;
        std::vector<double> jumps, lims;
        for (size_t i = 0; i < n; i++) {
            if (!ok[i]) continue;
            const double ti = trx - r[i] / C;
            SatTime& S = st_t_[meas[i].key];
            if (t - S.t <= 30 && t > S.t && S.h == ph) {
                const double ds = (n_rx - S.n_rx) / FS;
                jumps.push_back(wrap_week(ti - (S.t_rx + ds * (1 - drift / L1_HZ))));
                lims.push_back(JUMP_S + JUMP_PER_S2 * ds * ds);
            }
            S = {ti, n_rx, t, ph};
        }
        for (auto it = st_t_.begin(); it != st_t_.end();) {
            if (t - it->second.t > 30) it = st_t_.erase(it);
            else ++it;
        }
        if (!jumps.empty()) {
            const double jump = median(jumps), lim = median(lims);
            if (std::fabs(jump) > lim) {
                pend_jump_ = jump;
                pend_t_ = t;
                pend_common_ = jumps.size() >= 3;
                for (size_t i = 0; i < jumps.size(); i++) pend_common_ = pend_common_ && std::fabs(jumps[i] - jump) <= 2 * lims[i];
            } else if (t - pend_t_ < 3) {
                // (the step held: the next second follows from the new time; the first one ahead
                // in an inferred gap's window: its re-anchor - a told gap's count is in the clock)
                bool gaps = false;
                for (const XGap& x : gaps_) gaps = gaps || (!x.told && t >= x.t - 3 && t <= x.t + 32);
                // (a step equal to the latest gap's anchor - a channel that re-timed late: GLONASS's
                // string 1 comes every 30 s, after its time mark is found again)
                const bool same = std::isfinite(anchor_) && t - anchor_t_ <= ANCHOR_S && pend_jump_ > 0 &&
                                  std::fabs(pend_jump_ - anchor_) <= 2e-3 + 0.02 * anchor_;
                if (pend_jump_ > 0 && gaps && !reanchored_) {
                    reanchored_ = true;
                    anchor_ = pend_jump_;
                    anchor_t_ = t;
                } else if (same) {
                } else if (pend_jump_ > 0 && pend_jump_ < 1 && pend_common_) {
                    // (ahead alike on every satellite: samples lost upstream - Spoof::lost_samples)
                    lost_t_ = t;
                    lost_s_ = pend_jump_;
                    anchor_ = pend_jump_;
                    anchor_t_ = t;
                } else {
                    jump_ = pend_jump_;
                    jump_t_ = t;
                }
                pend_t_ = -1e9;
            }
        }
    }
    if (t - jump_t_ < STEP_HOLD_S) {
        const std::string who = clock_group_name(ref);
        // (back in time: "xkp_back" - no gap in the input makes that, the spoofing checks keep it
        // near one; ahead: what samples lost make - Spoof::input_gap)
        const char* id = jump_ < 0 ? "xkp_back" : "xkp_jump";
        if (std::fabs(jump_) >= 1)
            out->push_back({id, 0, 2, who + " time jumped " + fmt("%+.1f s", jump_) +
                                                  " (at the station's location, no fix) - the signal starts over in time: replayed (meaconing), or a recording looping"});
        else
            out->push_back({id, 0, 2, who + " time jumped " + dt_txt(jump_) +
                                                  " between seconds (at the station's location, no fix) - its signals' time changed (faked?)"});
    }
}

// ---- cross-SIGNAL ----

void XCheck::signals(const Receiver& rx, const Spoof& sp, double t, std::vector<SpoofHint>* out) {
    using namespace xsys_impl;
    std::map<int, const Channel*> rng;                 // the satellite's ranging channel (tracked)
    std::map<int, std::vector<const Channel*>> other;  // its second signals (L1C, L1S)
    std::map<int, bool> has_l1c;                       // an L1C channel of it in any state
    int tracked = 0;
    bool l1c_now = false;
    for (const auto& c : rx.ch) {
        if (c.st == ChState::IDLE) continue;
        tracked += c.sig != Sig::SBAS_L1;   // (the GEOs have slots beside max_ch)
        const bool l1c = c.sig == Sig::GPS_L1C || c.sig == Sig::QZS_L1C;
        if (l1c) has_l1c[c.key] = true;
        if (c.st != ChState::TRACK) continue;
        if (c.def->in_pvt) rng[c.key] = &c;
        else if (l1c || c.sig == Sig::QZS_L1S) other[c.key].push_back(&c);
        if (l1c && c.locked_ms > 1000) {
            l1c_now = true;
            l1c_seen_[c.key] = t;
        }
    }
    int pairs = 0, bad = 0;
    double wcode = 0, wdop = 0, wrho = 1;
    for (const auto& [key, v] : other) {
        auto it = rng.find(key);
        if (it == rng.end()) continue;
        const Channel& A = *it->second;
        if (A.locked_ms < 2000) continue;
        for (const Channel* B : v) {
            if (B->ms() < 3000) continue;
            Pair& p = pairs_[key * 16 + sig_index(B->sig)];
            p.t = t;
            pairs++;
            std::string why;
            // code phase (C/A vs L1C: the same satellite clock, the codes' epochs together on its
            // time; not L1S - an SBAS-format signal, its code timing not taken to be the C/A's)
            if (B->sig != Sig::QZS_L1S && B->locked_ms > 1000) {
                const double s = (A.t_epoch - B->t_epoch) / FS * B->code_rate / B->chip_hz;
                double f = s - std::floor(s / 1e-3) * 1e-3;
                if (f > 0.5e-3) f -= 1e-3;
                p.code_ns = f * 1e9;
                p.code_n = std::fabs(f) > CODE_TOL_S ? p.code_n + 1 : 0;
                wcode = std::max(wcode, std::fabs(f));
                if (p.code_n >= SIG_RUN) why += (why.empty() ? "" : ", ") + std::string("code ") + dt_txt(f) + " apart";
            }
            // Doppler (one carrier: both read the same within a Hz) - once the second signal's
            // carrier is proven: its secondary code found (an L1C pilot false-locked 50 Hz off
            // fits no secondary code; on the Pi it read "-50 Hz apart" for 5 s until the receiver
            // moved it). Settled, the roof tap's 931 C/A-L1C pairs stayed within 0.13 Hz.
            p.dop_hz = A.doppler_avg() - B->doppler_avg();
            const bool proven = B->sec.code.empty() || B->sec.synced;
            p.dop_n = !proven ? 0 : std::fabs(p.dop_hz) > DOP_TOL_HZ ? p.dop_n + 1 : 0;
            if (proven) wdop = std::max(wdop, std::fabs(p.dop_hz));
            if (p.dop_n >= SIG_RUN) why += (why.empty() ? "" : ", ") + fmt("Doppler %+.0f Hz apart", p.dop_hz);
            // the spatial signatures (the array): one antenna sends both
            p.rho = -1;
            const SatInfo* si = sp.sat(key);
            if (si && sp.array_on && si->sig_n >= 5 && si->sig2_n >= 5 && si->sig_q >= 0.6 && si->sig2_q >= 0.6 && si->u.size() == si->u2.size() &&
                !si->u.empty() && t - si->sig_t < 10 && t - si->sig2_t < 10) {
                cd d = 0;
                for (size_t k = 0; k < si->u.size(); k++) d += std::conj(si->u[k]) * si->u2[k];
                p.rho = std::norm(d);
                wrho = std::min(wrho, p.rho);
                p.dir_n = p.rho < DIR_RHO ? p.dir_n + 1 : 0;
                if (p.dir_n >= SIG_RUN) why += (why.empty() ? "" : ", ") + fmt("directions %.2f alike", p.rho);
            } else {
                p.dir_n = 0;
            }
            if (why.empty()) continue;
            bad++;
            out->push_back({"xsig|" + sat_name(key) + "|" + B->def->tag, key, 2,
                            sat_name(key) + ": its " + B->def->tag + " and its " + A.def->tag + " are not one transmitter's (" + why +
                                ") - one of the two signals is not the satellite's"});
        }
    }
    for (auto it = pairs_.begin(); it != pairs_.end();) {
        if (t - it->second.t > 5) it = pairs_.erase(it);
        else ++it;
    }
    // L1C missing on a satellite that sends it (every QZSS satellite; a GPS PRN whose L1C was
    // tracked this session) while L1C comes from others - a C/A alone: a simulator's, as a rule
    for (auto it = l1c_miss_.begin(); it != l1c_miss_.end();) {
        if (!rng.count(it->first) || has_l1c.count(it->first)) it = l1c_miss_.erase(it);
        else ++it;
    }
    for (const auto& [key, A] : rng) {
        const Sys s = sat_sys(key);
        if (s != Sys::GPS && s != Sys::QZSS) continue;
        const Sig l1c = s == Sys::GPS ? Sig::GPS_L1C : Sig::QZS_L1C;
        const auto& sl = rx.signals();
        const bool on = !rx.sig_off[static_cast<size_t>(sig_index(l1c))] && std::find(sl.begin(), sl.end(), l1c) != sl.end();
        const bool sends = s == Sys::QZSS || l1c_seen_.count(key);
        // (nor while the CPU governor sheds second signals: it dropped the L1C - decoder.cpp; the
        // 20-minute capture on a loaded machine read "J02: no L1C though its C/A is at 42 dB-Hz")
        if (!on || !sends || !l1c_now || has_l1c.count(key) || A->cn0 < 40 || tracked >= rx.max_ch || rx.shed_second) {
            l1c_miss_.erase(key);
            continue;
        }
        if (!l1c_miss_.count(key)) l1c_miss_[key] = t;
        if (t - l1c_miss_[key] < L1C_MISS_S) continue;
        std::string from;
        for (const auto& [k2, v2] : other)
            for (const Channel* c : v2)
                if ((c->sig == Sig::GPS_L1C || c->sig == Sig::QZS_L1C) && from.size() < 40) from += (from.empty() ? "" : ", ") + sat_name(k2);
        out->push_back({"xl1c|" + sat_name(key), key, 1,
                        sat_name(key) + ": no L1C though its " + A->def->tag + fmt(" is at %.0f dB-Hz", A->cn0) +
                            (s == Sys::QZSS ? " (every QZSS satellite sends L1C)" : " (its L1C was received earlier)") +
                            (from.empty() ? "" : " and L1C comes from " + from) + " - a signal of the satellite missing (a simulator's C/A alone?)"});
    }
    sig_fact_.clear();
    if (pairs)
        sig_fact_ = std::to_string(pairs) + (pairs == 1 ? " satellite" : " satellites") + " on two signals: " +
                    (bad ? std::to_string(bad) + " NOT one transmitter's" : std::string("one transmitter's")) + " (code within " + dt_txt(wcode).substr(1) +
                    fmt(", Doppler within %.1f Hz", wdop) + (wrho < 1 ? fmt(", directions %.2f+ alike", wrho) : std::string()) + ")";
}

// ---- facts ----

std::vector<std::pair<std::string, std::string>> XCheck::facts() const {
    using namespace xsys_impl;
    std::vector<std::pair<std::string, std::string>> f;
    // each system's own position
    {
        std::string s;
        for (int i = 0; i < NUM_SYS; i++) {
            const SysFix& x = sf_[static_cast<size_t>(i)];
            if (!x.ok && x.spread < 0) continue;
            s += (s.empty() ? "" : "; ") + std::string(sys_name(static_cast<Sys>(i))) + " " +
                 (x.ok ? (x.dist >= 0 ? dist_txt(x.dist) + " from the station" : std::string("fix")) : "ranges within " + dist_txt(x.spread)) +
                 (x.flagged ? " (left out)" : "");
        }
        f.push_back({"Systems' own fixes", s});
    }
    // the systems' time offsets against the broadcast ones
    {
        std::string s;
        for (int g = 0; g < NUM_CLK; g++) {
            const GroupTime& G = gt_[static_cast<size_t>(g)];
            if (!std::isfinite(G.last) || G.hist.empty()) continue;
            s += (s.empty() ? "" : "; ") + std::string(clock_group_name(g)) + " - " + clock_group_name(G.ref) + " " + dt_txt(G.last) +
                 (std::isfinite(G.diff) ? ", " + dt_txt(G.diff).substr(0) + " off the broadcast" : std::string(", nothing broadcast to compare"));
        }
        if (std::isfinite(qz_off_)) s += (s.empty() ? "" : "; ") + std::string("QZSS - GPS ") + dt_txt(qz_off_) + " (its residuals)";
        f.push_back({"System times", s});
    }
    // known-position timing
    {
        std::string s;
        if (tm_.ok)
            s = tm_.sys + fmt(" satellites at the station's location (no fix: %.0f needed)", tm_.need) + fmt(": residuals %.0f m rms", tm_.rms) +
                (tm_.rms > 50 ? " (" + tm_.worst + fmt(" %+.0f m)", tm_.worst_m) : std::string()) +
                (tm_.have_drift ? fmt(", receiver clock %+.3f ppm", tm_.drift / L1_HZ * 1e6) : std::string()) + fmt(", TOW %.3f s", tm_.t_rx);
        f.push_back({"Time (station's position)", s});
    }
    f.push_back({"Satellites on two signals", sig_fact_});
    return f;
}

// ---- the offset-step rule's self-test (GNSS_SELFTEST=1): randomized offset series ----
// A level of good fixes (standard error 8-16 ns, scatter 2-6 ns - the roof tap's: 12 ns, ~3 ns),
// then one of: A degraded fixes (2.5-12x the error) biased 150-500 ns - never a step remark (the
// Pi's "-211 ns" after a gap train); B a step of 200-3000 ns on good fixes - a remark within 4 fixes;
// C the same step after a degraded stretch - a remark within 4 good fixes; D a remark from fixes
// up to 2x worse, the offset back at its level on good fixes - the remark ends within 4 fixes; E a
// level of a poorer steady geometry (30-50 ns), fixes 1.3-1.9x worse off by 170 ns .. 0.8 x their
// STEP_SIG sigma - no remark (over 150 ns and the MAD's, under the errors')
bool XCheck::steps_selftest(std::string* why) {
    std::mt19937 rng(20261216);
    auto U = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    auto Nn = [&](double s) { return std::normal_distribution<double>(0, s)(rng); };
    char b[200];
    for (int trial = 0; trial < 400; trial++) {
        const int kind = trial % 5;
        XCheck x;
        x.bcast.fill(NAN);
        std::vector<SpoofHint> out;
        const double sg = (kind == 4 ? U(30, 50) : U(8, 16)) * 1e-9, sc = U(2, 6) * 1e-9, l0 = U(-60, 60) * 1e-9;
        const double sgn = U(0, 1) < 0.5 ? -1 : 1;
        double t = 0;
        auto fix = [&](double off, double sig) {
            t += 1;
            out.clear();
            x.offset(1, 0, off, sig, t, &out);
            x.steps(t);
            x.step_hints(t, &out);
            for (const auto& h : out)
                if (h.check.rfind("xstep|", 0) == 0) return true;
            return false;
        };
        for (int i = 0; i < 40; i++)
            if (fix(l0 + Nn(sc), sg)) {
                snprintf(b, sizeof b, "trial %d: a step remark on the steady level", trial);
                return *why = b, false;
            }
        if (kind == 0) {
            const double sd = sg * U(2.5, 12), bias = sgn * U(150, 500) * 1e-9;
            for (int i = 0; i < 30; i++)
                if (fix(l0 + bias + Nn(10e-9), sd)) {
                    snprintf(b, sizeof b, "trial %d: a step remark from degraded fixes (error %.0f ns vs %.0f, bias %+.0f ns)", trial, sd * 1e9, sg * 1e9,
                             bias * 1e9);
                    return *why = b, false;
                }
            for (int i = 0; i < 20; i++)
                if (fix(l0 + Nn(sc), sg)) {
                    snprintf(b, sizeof b, "trial %d: a step remark back on the level after degraded fixes", trial);
                    return *why = b, false;
                }
        } else if (kind == 1 || kind == 2) {
            if (kind == 2)
                for (int i = 0; i < 15; i++) fix(l0 + sgn * U(0, 400) * 1e-9, sg * U(2.5, 12));
            const double step = sgn * U(200, 3000) * 1e-9;
            int got = -1;
            for (int i = 0; i < 4 && got < 0; i++)
                if (fix(l0 + step + Nn(sc), sg)) got = i;
            if (got < 0) {
                snprintf(b, sizeof b, "trial %d: a %+.0f ns step on good fixes not remarked in 4 fixes%s", trial, step * 1e9,
                         kind == 2 ? " (after a degraded stretch)" : "");
                return *why = b, false;
            }
        } else if (kind == 4) {
            const double sd = sg * U(1.3, 1.9), lim = 0.8 * xsys_impl::STEP_SIG * std::hypot(sd, sg);
            const double bias = sgn * U(170e-9, std::max(171e-9, lim));
            for (int i = 0; i < 20; i++)
                if (fix(l0 + bias + Nn(3e-9), sd)) {
                    snprintf(b, sizeof b, "trial %d: a remark from a %+.0f ns offset on fixes of %.0f ns error (level's %.0f)", trial, bias * 1e9,
                             sd * 1e9, sg * 1e9);
                    return *why = b, false;
                }
        } else {
            // a remark from fixes up to 2x worse (a step of 300-600 ns: over its 5 sigma), then back
            const double sd = sg * U(1.3, 1.9), step = sgn * U(300, 600) * 1e-9;
            bool rem = false;
            for (int i = 0; i < 6 && !rem; i++) rem = fix(l0 + step + Nn(sc), sd);
            if (!rem) continue;   // (not every such stretch makes one)
            bool still = true;
            for (int i = 0; i < 4 && still; i++) still = fix(l0 + Nn(sc), sg);
            if (still) {
                snprintf(b, sizeof b, "trial %d: a remark from fixes %.1fx worse held with the offset back at its level", trial, sd / sg);
                return *why = b, false;
            }
        }
    }
    return true;
}
const SelftestReg xstep_test("xsys: the offset-step rule (randomized series: degraded, real steps, back)", &XCheck::steps_selftest);

}  // namespace gnss
