// SBAS corrections in the fix (sbas.hpp; pvt.hpp MeasCorrReg): a GEO's long-term
// (satellite position / clock), fast (pseudorange) corrections and its ionosphere
// grid applied to the GPS satellites in its PRN mask - the user algorithms of RTCA
// DO-229 A.4.4 as RTKLIB 2.4.3 sbas.c implements them (sbslongcorr, sbsfastcorr,
// sbsioncorr / searchigp; BSD-2-Clause, (c) 2007-2020 T. Takasu). Off unless the
// option says (`sbas_corr`: 1 = from GEOs not in test mode, 2 = test mode / MT0
// too - SouthPAN broadcasts only "MT0/2" until its safety-of-life service); the
// decoded state shows either way.

#include "navdec.hpp"
#include "pvt.hpp"
#include "sbas.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace gnss {

namespace {
namespace sbas_corr_impl {

using namespace sbas;

// time-outs (ICAO Annex 10 Table B-94, en route): fast corrections (UDREI) 18 s, long-term
// 360 s, the mask 600 s, ionospheric delays 600 s (their mask 1200 s); MT0: a minute
constexpr double FC_MAX_S = 18, LC_MAX_S = 360, MASK_MAX_S = 600, IONO_MAX_S = 600, IGP_MASK_MAX_S = 1200, TEST_HOLD_S = 60;
constexpr double RE_KM = 6378.1363, HION_KM = 350;   // DO-229 A.4.4.10.1

int corr_mode(const NavCtx& ctx) {
    auto it = ctx.opt.find("sbas_corr");
    return it == ctx.opt.end() || it->second.empty() ? 0 : std::atoi(it->second.c_str());
}

// the GEO whose corrections are used: a fresh mask, in test mode only when allowed; the
// most fresh fast corrections (several GEOs of one provider send the same)
const Geo* pick(const State& s, double now, bool test_ok, std::string* why) {
    const Geo* best = nullptr;
    int bn = -1;
    bool any = false, test = false;
    for (const auto& [k, g] : s.geo) {
        if (g.l1s || g.mask.empty() || now - g.mask_t > MASK_MAX_S) continue;
        any = true;
        if (!test_ok && g.test_t >= 0 && now - g.test_t < TEST_HOLD_S) {
            test = true;
            continue;
        }
        int n = 0;
        for (size_t i = 0; i < g.mask.size(); i++) n += g.fc[i].t >= 0 && now - g.fc[i].t < FC_MAX_S;
        if (n > bn) {
            bn = n;
            best = &g;
        }
    }
    if (!best) *why = !any ? "none: no GEO's PRN mask (MT1) yet" : test ? "none: the GEO is in test mode (MT0) - the option's 'also in test mode' uses it" : "none";
    return best;
}

// the ionospheric pierce point (DO-229 A.4.4.10.1) of a satellite at az / el (rad)
// seen from lat / lon (rad): its latitude / longitude (deg) and the obliquity factor
double pierce(double lat, double lon, double az, double el, double* plat, double* plon) {
    const double rp = RE_KM / (RE_KM + HION_KM) * std::cos(el);
    const double psi = M_PI / 2 - el - std::asin(rp);
    const double sp = std::sin(lat) * std::cos(psi) + std::cos(lat) * std::sin(psi) * std::cos(az);
    const double phi = std::asin(std::clamp(sp, -1.0, 1.0));
    double lam;
    const double s = std::sin(psi) * std::sin(az) / std::cos(phi);
    if ((lat > 70 * M_PI / 180 && std::tan(psi) * std::cos(az) > std::tan(M_PI / 2 - lat)) ||
        (lat < -70 * M_PI / 180 && -std::tan(psi) * std::cos(az) > std::tan(M_PI / 2 + lat)))
        lam = lon + M_PI - std::asin(std::clamp(s, -1.0, 1.0));
    else
        lam = lon + std::asin(std::clamp(s, -1.0, 1.0));
    *plat = phi * 180 / M_PI;
    *plon = std::remainder(lam * 180 / M_PI, 360.0);
    return 1 / std::sqrt(1 - rp * rp);
}

// the vertical delay at a pierce point from the grid (A.4.4.10.2-3: the 5 deg cell around
// it between 55 S and 55 N, 10 deg ones beyond, three corners if one is missing)
bool grid_delay(const Geo& g, double now, double lat, double lon, double* vd) {
    int latp[2], lonp[4];
    double x, y;
    if (lon >= 180) lon -= 360;
    if (lat >= -55 && lat < 55) {
        latp[0] = static_cast<int>(std::floor(lat / 5)) * 5;
        latp[1] = latp[0] + 5;
        lonp[0] = lonp[1] = static_cast<int>(std::floor(lon / 5)) * 5;
        lonp[2] = lonp[3] = lonp[0] + 5;
        x = (lon - lonp[0]) / 5;
        y = (lat - latp[0]) / 5;
    } else {
        latp[0] = static_cast<int>(std::floor((lat - 5) / 10)) * 10 + 5;
        latp[1] = latp[0] + 10;
        lonp[0] = lonp[1] = static_cast<int>(std::floor(lon / 10)) * 10;
        lonp[2] = lonp[3] = lonp[0] + 10;
        x = (lon - lonp[0]) / 10;
        y = (lat - latp[0]) / 10;
        if (lat >= 75 && lat < 85) {
            lonp[1] = static_cast<int>(std::floor(lon / 90)) * 90;
            lonp[3] = lonp[1] + 90;
        } else if (lat >= -85 && lat < -75) {
            lonp[0] = static_cast<int>(std::floor((lon - 50) / 90)) * 90 + 40;
            lonp[2] = lonp[0] + 90;
        } else if (lat >= 85 || lat < -85) {
            return false;   // (the poles' four-point rule: not needed for a receiver below 75 deg)
        }
    }
    for (int& l : lonp)
        if (l == 180) l = -180;
    const Geo::Igp* p[4] = {};   // SW, NW, SE, NE
    const int want[4][2] = {{latp[0], lonp[0]}, {latp[1], lonp[1]}, {latp[0], lonp[2]}, {latp[1], lonp[3]}};
    for (size_t b = 0; b < static_cast<size_t>(NUM_BANDS); b++) {
        if (g.band_t[b] <= 0 || now - g.band_t[b] > IGP_MASK_MAX_S) continue;
        for (const Geo::Igp& ip : g.igp[b]) {
            if (ip.t < 0 || now - ip.t > IONO_MAX_S || ip.givei >= 15) continue;
            for (int i = 0; i < 4; i++)
                if (!p[i] && ip.lat == want[i][0] && ip.lon == want[i][1]) p[i] = &ip;
        }
    }
    double w[4] = {};
    if (p[0] && p[1] && p[2] && p[3]) {
        w[0] = (1 - x) * (1 - y);
        w[1] = (1 - x) * y;
        w[2] = x * (1 - y);
        w[3] = x * y;
    } else if (p[0] && p[1] && p[2]) {
        w[1] = y;
        w[2] = x;
        w[0] = 1 - w[1] - w[2];
    } else if (p[0] && p[2] && p[3]) {
        w[0] = 1 - x;
        w[3] = y;
        w[2] = 1 - w[0] - w[3];
    } else if (p[0] && p[1] && p[3]) {
        w[0] = 1 - y;
        w[3] = x;
        w[1] = 1 - w[0] - w[3];
    } else if (p[1] && p[2] && p[3]) {
        w[1] = 1 - x;
        w[2] = 1 - y;
        w[3] = 1 - w[1] - w[2];
    } else {
        return false;
    }
    double v = 0;
    for (int i = 0; i < 4; i++) {
        if (w[i] < 0) return false;   // (outside the triangle)
        if (p[i]) v += w[i] * p[i]->delay;
    }
    *vd = v;
    return true;
}

void correct(const NavCtx& ctx, Meas& q, const Vec3* rx_pos) {
    const State* s = ctx.find_state<State>();
    if (!s) return;
    const double now = ctx.host_t;
    if (s->corr_t != now) {   // a new fix: the counts start over
        s->corr_t = now;
        s->corr_n = s->corr_iono = 0;
        s->corr_geo = 0;
        s->corr_why.clear();
    }
    const int mode = corr_mode(ctx);
    if (mode <= 0) {
        s->corr_why = "off (the option 'SBAS corrections')";
        return;
    }
    if (q.sys != Sys::GPS || !q.eph) return;
    std::string why;
    const Geo* g = pick(*s, now, mode >= 2, &why);
    if (!g) {
        s->corr_why = why;
        return;
    }
    s->corr_geo = g->key;
    // its mask slot (positions 1-37 = GPS PRNs)
    const int prn = sat_num(q.key);
    size_t slot = g->mask.size();
    for (size_t i = 0; i < g->mask.size(); i++)
        if (g->mask[i] == prn) slot = i;
    if (slot == g->mask.size()) return;   // not in the mask: not corrected
    const Geo::Fc& f = g->fc[slot];
    const Geo::Lc& l = g->lc[slot];
    const double t = q.t_gps();
    // both, with the IODE of the ephemeris used, and monitored (UDREI <= 13)
    if (f.t >= 0 && now - f.t < FC_MAX_S && f.udrei <= 13 && l.t >= 0 && now - l.t < LC_MAX_S && l.iode == (q.eph->iode & 0xFF)) {
        const double dt = l.vel ? wrap_day(std::fmod(t, 86400.0) - l.t0) : 0.0;   // (t0: a time of day)
        q.dsat = l.d + dt * l.dv;
        q.dclk_s = l.daf0 + l.daf1 * dt;
        q.dpr_m = f.prc;
        s->corr_n++;
    }
    // the ionosphere: the grid's slant delay at its pierce point (the last fix's position)
    if (!rx_pos || norm(*rx_pos) < 6.0e6) return;
    Vec3 sp;
    double dts;
    sat_pos(*q.eph, q.t_tx, &sp, &dts);
    double az, el, lat, lon, h;
    az_el(*rx_pos, sp, &az, &el);
    if (el <= 0) return;
    ecef_to_lla(*rx_pos, &lat, &lon, &h);
    double plat, plon, vd;
    const double fpp = pierce(lat * M_PI / 180, lon * M_PI / 180, az * M_PI / 180, el * M_PI / 180, &plat, &plon);
    if (!grid_delay(*g, now, plat, plon, &vd)) return;
    q.iono_m = fpp * vd * q.iono_scale;
    s->corr_iono++;
}

const MeasCorrReg reg_sbas_corr("sbas", correct);

// a satellite seen at 30 deg elevation from 37 S 175 E: its pierce point and obliquity
// (DO-229's geometry, computed independently with the spherical law of cosines); a grid
// cell's bilinear and triangular interpolation
bool selftest(std::string* why) {
    const double la = -37 * M_PI / 180, lo = 175 * M_PI / 180, az = 30 * M_PI / 180, el = 30 * M_PI / 180;
    double plat, plon;
    const double f = pierce(la, lo, az, el, &plat, &plon);
    // the Earth central angle of the pierce point: pi/2 - E - asin(Re cos E / (Re + h))
    const double psi = M_PI / 2 - el - std::asin(RE_KM / (RE_KM + HION_KM) * std::cos(el));
    const double lat2 = std::asin(std::sin(la) * std::cos(psi) + std::cos(la) * std::sin(psi) * std::cos(az));
    const double lon2 = lo + std::atan2(std::sin(az) * std::sin(psi) * std::cos(la), std::cos(psi) - std::sin(la) * std::sin(lat2));
    if (std::fabs(plat - lat2 * 180 / M_PI) > 1e-9 || std::fabs(std::remainder(plon - lon2 * 180 / M_PI, 360.0)) > 1e-9 ||
        std::fabs(f - 1 / std::cos(std::asin(RE_KM / (RE_KM + HION_KM) * std::cos(el)))) > 1e-12)
        return *why = "pierce point", false;
    Geo g;
    g.band_t[8] = 1;
    for (int a = -40; a <= -35; a += 5)
        for (int o = 175; o <= 180; o += 5) {
            Geo::Igp ip;
            ip.lat = a;
            ip.lon = o == 180 ? -180 : o;
            ip.delay = 1.0 + (a + 40) * 0.1 + (o - 175) * 0.2;   // a plane: interpolation exact
            ip.givei = 5;
            ip.t = 1;
            g.igp[8].push_back(ip);
        }
    double vd;
    if (!grid_delay(g, 2, -36.0, 177.0, &vd) || std::fabs(vd - (1.0 + 4 * 0.1 + 2 * 0.2)) > 1e-12) return *why = "bilinear", false;
    g.igp[8][3].givei = 15;   // one corner gone: the triangle of the other three
    if (!grid_delay(g, 2, -38.0, 176.0, &vd) || std::fabs(vd - (1.0 + 2 * 0.1 + 1 * 0.2)) > 1e-12) return *why = "triangle", false;
    *why = "pierce point = the spherical triangle's, bilinear + triangular grid interpolation exact on a plane";
    return true;
}
const SelftestReg st_sbas_corr("sbas_corr", selftest);

}  // namespace sbas_corr_impl
}  // namespace

}  // namespace gnss
