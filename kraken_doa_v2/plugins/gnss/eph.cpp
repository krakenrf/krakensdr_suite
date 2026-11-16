// Orbits, satellite clocks, system times, atmosphere (eph.hpp)

#include "eph.hpp"
#include "signals.hpp"

#include <algorithm>
#include <cmath>

namespace gnss {

namespace {
namespace eph_impl {

// each system's Earth model in its orbit algorithm (GPS, QZSS, NavIC LNAV-type
// elements go through sat_pos_wgs84 below with WGS 84's literals; this one for
// the CNAV-type GPS / QZSS terms)
struct KConst {
    double mu, we, F;
};
KConst kconst(Sys s) {
    if (s == Sys::GAL) return {3.986004418e14, 7.2921151467e-5, -4.442807309e-10};   // Galileo OS SIS ICD Table 54
    if (s == Sys::BDS) return {3.986004418e14, 7.2921150e-5, -4.442807309044e-10};   // CGCS2000, BDS-SIS-ICD 5.2.4.9 / 5.2.4.12
    return {MU, OMEGA_E, F_REL};                                                       // WGS 84 (IS-GPS-200 / -800)
}

// the Kepler elements at system time tt -> ECEF, *Ek = the eccentric anomaly
// (Galileo, BeiDou incl. GEO, CNAV-type elements)
void kepler_at(const Eph& e, const KConst& k, double tt, Vec3* out, double* Ek) {
    const double A0 = e.sqrta * e.sqrta;
    const double n0 = std::sqrt(k.mu / (A0 * A0 * A0));
    const double tk = wrap_week(tt - e.toe);
    const double A = A0 + e.adot * tk;
    const double n = n0 + e.dn + 0.5 * e.dndot * tk;
    const double M = e.m0 + n * tk;
    double E = M;
    for (int i = 0; i < 20; i++) {
        const double dE = (M - (E - e.e * std::sin(E))) / (1 - e.e * std::cos(E));
        E += dE;
        if (std::fabs(dE) < 1e-14) break;
    }
    const double v = std::atan2(std::sqrt(1 - e.e * e.e) * std::sin(E), std::cos(E) - e.e);
    const double phi = v + e.omega;
    const double s2 = std::sin(2 * phi), c2 = std::cos(2 * phi);
    const double u = phi + e.cus * s2 + e.cuc * c2;
    const double r = A * (1 - e.e * std::cos(E)) + e.crs * s2 + e.crc * c2;
    const double inc = e.i0 + e.cis * s2 + e.cic * c2 + e.idot * tk;
    const double xp = r * std::cos(u), yp = r * std::sin(u);
    if (!e.geo) {
        const double om = e.omega0 + (e.omegadot - k.we) * tk - k.we * e.toe;
        out->x = xp * std::cos(om) - yp * std::cos(inc) * std::sin(om);
        out->y = xp * std::sin(om) + yp * std::cos(inc) * std::cos(om);
        out->z = yp * std::sin(inc);
    } else {
        // BeiDou GEO (BDS-SIS-ICD Table 5-11): the node inertial, the elements
        // in a frame tilted by -5 deg: [X Y Z] = R_Z(we tk) R_X(-5 deg) [X_G Y_G Z_G]
        const double om = e.omega0 + e.omegadot * tk - k.we * e.toe;
        const double xg = xp * std::cos(om) - yp * std::cos(inc) * std::sin(om);
        const double yg = xp * std::sin(om) + yp * std::cos(inc) * std::cos(om);
        const double zg = yp * std::sin(inc);
        const double f = -5.0 * PI / 180, cf5 = std::cos(f), sf5 = std::sin(f);
        const double y1 = cf5 * yg + sf5 * zg, z1 = -sf5 * yg + cf5 * zg;
        const double p = k.we * tk, cp = std::cos(p), sp = std::sin(p);
        out->x = cp * xg + sp * y1;
        out->y = -sp * xg + cp * y1;
        out->z = z1;
    }
    *Ek = E;
}

// GLONASS equations of motion in the rotating PZ-90.11 frame (m, s)
void glo_deriv(const double s[6], const double acc[3], double d[6]) {
    constexpr double GM = 398600.4418e9, AE = 6378136.0, J2 = 1082625.75e-9, W = 7.292115e-5;
    const double x = s[0], y = s[1], z = s[2];
    const double r2 = x * x + y * y + z * z, r = std::sqrt(r2);
    const double a = 1.5 * J2 * GM * AE * AE / (r2 * r2 * r);
    const double b = 5.0 * z * z / r2;
    const double c = -GM / (r2 * r) - a * (1.0 - b);
    d[0] = s[3];
    d[1] = s[4];
    d[2] = s[5];
    d[3] = (c + W * W) * x + 2 * W * s[4] + acc[0];
    d[4] = (c + W * W) * y - 2 * W * s[3] + acc[1];
    d[5] = (c - 2.0 * a) * z + acc[2];
}

// days from 1970-01-01 of a proleptic Gregorian date (H. Hinnant's algorithm)
int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

double wrap_to(double t, double period) {
    t = std::fmod(t, period);
    return t < 0 ? t + period : t;
}

}  // namespace eph_impl
}  // namespace

void glo_propagate(const Eph& e, double dt, double st[6]) {
    st[0] = e.x;
    st[1] = e.y;
    st[2] = e.z;
    st[3] = e.vx;
    st[4] = e.vy;
    st[5] = e.vz;
    const double acc[3] = {e.ax, e.ay, e.az};
    const int n = dt == 0 ? 0 : static_cast<int>(std::ceil(std::fabs(dt) / 60.0 - 1e-9));
    const double h = n ? dt / n : 0;
    for (int it = 0; it < n; it++) {
        double k1[6], k2[6], k3[6], k4[6], s[6];
        eph_impl::glo_deriv(st, acc, k1);
        for (int i = 0; i < 6; i++) s[i] = st[i] + 0.5 * h * k1[i];
        eph_impl::glo_deriv(s, acc, k2);
        for (int i = 0; i < 6; i++) s[i] = st[i] + 0.5 * h * k2[i];
        eph_impl::glo_deriv(s, acc, k3);
        for (int i = 0; i < 6; i++) s[i] = st[i] + h * k3[i];
        eph_impl::glo_deriv(s, acc, k4);
        for (int i = 0; i < 6; i++) st[i] += h / 6.0 * (k1[i] + 2 * k2[i] + 2 * k3[i] + k4[i]);
    }
}

double sat_clock(const Eph& e, double t) {
    if (e.kind == Eph::Kind::GLO) return -e.tau + e.gamma * wrap_day(t - e.tb);
    if (e.kind == Eph::Kind::STATE) return e.af0 + e.af1 * wrap_week(t - e.toe);
    const double dt = wrap_week(t - e.toc);
    return e.af0 + e.af1 * dt + e.af2 * dt * dt - e.tgd;
}

namespace {
namespace eph_impl {

// GPS / QZSS / NavIC (IS-GPS-200 Table 20-IV): the receiver's earlier LNAV
// orbit code verbatim - the same operations in the same order, the WGS 84
// constants as literals, the lambda - because this build contracts a * b + c
// into fused multiply-adds and which it fuses follows the code's shape: GPS
// positions and velocities stay bit-identical to before (checked: .tmp
// t_satpos, 40000 random cases at -O2 and -O3)
void sat_pos_wgs84(const Eph& e, double t, Vec3* p, double* dt_clk, Vec3* vel) {
    auto at = [&](double tt, Vec3* out, double* Ek) {
        const double A = e.sqrta * e.sqrta;
        const double n0 = std::sqrt(MU / (A * A * A));
        const double tk = wrap_week(tt - e.toe);
        const double n = n0 + e.dn;
        const double M = e.m0 + n * tk;
        double E = M;
        for (int i = 0; i < 20; i++) {
            const double dE = (M - (E - e.e * std::sin(E))) / (1 - e.e * std::cos(E));
            E += dE;
            if (std::fabs(dE) < 1e-14) break;
        }
        const double v = std::atan2(std::sqrt(1 - e.e * e.e) * std::sin(E), std::cos(E) - e.e);
        const double phi = v + e.omega;
        const double s2 = std::sin(2 * phi), c2 = std::cos(2 * phi);
        const double u = phi + e.cus * s2 + e.cuc * c2;
        const double r = A * (1 - e.e * std::cos(E)) + e.crs * s2 + e.crc * c2;
        const double inc = e.i0 + e.cis * s2 + e.cic * c2 + e.idot * tk;
        const double xp = r * std::cos(u), yp = r * std::sin(u);
        const double om = e.omega0 + (e.omegadot - OMEGA_E) * tk - OMEGA_E * e.toe;
        out->x = xp * std::cos(om) - yp * std::cos(inc) * std::sin(om);
        out->y = xp * std::sin(om) + yp * std::cos(inc) * std::cos(om);
        out->z = yp * std::sin(inc);
        *Ek = E;
    };
    double E = 0;
    at(t, p, &E);
    if (dt_clk) *dt_clk = sat_clock(e, t) + F_REL * e.e * e.sqrta * std::sin(E);
    if (vel) {
        Vec3 a, b;
        double E2;
        at(t - 0.5, &a, &E2);
        at(t + 0.5, &b, &E2);
        *vel = b - a;
    }
}

}  // namespace eph_impl
}  // namespace

void sat_pos(const Eph& e, double t, Vec3* p, double* dt_clk, Vec3* vel) {
    if (e.kind == Eph::Kind::GLO) {
        double st[6];
        glo_propagate(e, wrap_day(t - e.tb), st);
        *p = {st[0], st[1], st[2]};
        if (vel) *vel = {st[3], st[4], st[5]};
        if (dt_clk) *dt_clk = sat_clock(e, t);
        return;
    }
    if (e.kind == Eph::Kind::STATE) {
        // SBAS GEO (RTCA DO-229 A.4.4.11): the state at t0 carried quadratically
        const double dt = wrap_week(t - e.toe);
        *p = {e.x + e.vx * dt + 0.5 * e.ax * dt * dt, e.y + e.vy * dt + 0.5 * e.ay * dt * dt, e.z + e.vz * dt + 0.5 * e.az * dt * dt};
        if (vel) *vel = {e.vx + e.ax * dt, e.vy + e.ay * dt, e.vz + e.az * dt};
        if (dt_clk) *dt_clk = sat_clock(e, t);
        return;
    }
    if (e.sys != Sys::GAL && e.sys != Sys::BDS && e.adot == 0 && e.dndot == 0) {
        eph_impl::sat_pos_wgs84(e, t, p, dt_clk, vel);
        return;
    }
    const eph_impl::KConst k = eph_impl::kconst(e.sys);
    double E = 0;
    eph_impl::kepler_at(e, k, t, p, &E);
    if (dt_clk) *dt_clk = sat_clock(e, t) + k.F * e.e * e.sqrta * std::sin(E);
    if (vel) {
        Vec3 a, b;
        double E2;
        eph_impl::kepler_at(e, k, t - 0.5, &a, &E2);
        eph_impl::kepler_at(e, k, t + 0.5, &b, &E2);
        *vel = b - a;
    }
}

bool eph_stale(const Eph& e, double t) {
    if (e.kind == Eph::Kind::GLO) return std::fabs(wrap_day(t - e.tb)) > 3600.0;   // broadcast every 30 min, for +-15 min
    // SBAS GEO navigation data: DO-229's en-route timeout (sent every 120 s)
    if (e.kind == Eph::Kind::STATE) return std::fabs(wrap_week(t - e.toe)) > 360.0;
    if (e.sys == Sys::GPS) return std::fabs(wrap_week(t - e.toe)) > (e.fit4h ? 4 : 6) * 3600.0;
    // QZSS (IS-QZSS-PNT Table 4.1.2-6 / 4.1.2-15): the IODC's 2 MSBs give the fit
    // interval - 15 / 30 / 60 / 120 min (the fit-interval flag is always 0 = 2 h),
    // updated hourly: a kept ephemeris (QZO e ~ 0.075) is used up to that long from
    // toe (where toe sits inside the interval isn't stated: the whole of it, not half)
    if (e.sys == Sys::QZSS) {
        static const double FIT_S[4] = {900, 1800, 3600, 7200};
        const double fit = e.iodc >= 0 ? FIT_S[(e.iodc >> 8) & 3] : 7200;
        return std::fabs(wrap_week(t - e.toe)) > (e.fit4h ? fit : 4 * 3600.0);
    }
    return std::fabs(wrap_week(t - e.toe)) > 4 * 3600.0;
}

double sys_to_gpst(Sys s, double t, const TimeRefs& tr, double hint) {
    switch (s) {
    case Sys::BDS: return eph_impl::wrap_to(t + 14.0, WEEK_S);   // BDT began 2006-01-01, 14 leap seconds after GPS time
    case Sys::GLO: {
        // Moscow time (UTC + 3 h) -> UTC -> GPS
        const double sod = t - 10800.0 + tr.leap;   // GPS seconds since the Moscow day began, -3 h
        // the day: the broadcast date while it is known when it was taken (NT is
        // the day of the string it came in - a time of day half a day before
        // that string's is the next day, Moscow midnight passed since), else the
        // day nearest a GPS time (the last fix)
        if (tr.glo_date && (tr.glo_nt_tod >= 0 || !std::isfinite(hint))) {
            int64_t day = eph_impl::days_from_civil(1996 + 4 * (tr.glo_n4 - 1), 1, 1) + tr.glo_nt - 1 - eph_impl::days_from_civil(1980, 1, 6);
            if (tr.glo_nt_tod >= 0 && t < tr.glo_nt_tod - 43200) day++;
            else if (tr.glo_nt_tod >= 0 && t > tr.glo_nt_tod + 43200) day--;
            // (the day reduced to its weekday first: day x 86400 is ~1.4e9 s, where a double
            // keeps only 0.24 us - pseudoranges off by tens of metres)
            return eph_impl::wrap_to(static_cast<double>((day % 7 + 7) % 7) * 86400.0 + sod, WEEK_S);
        }
        if (!std::isfinite(hint)) return NAN;
        const double sg = eph_impl::wrap_to(sod, 86400.0);
        const double dow = std::round((hint - sg) / 86400.0);
        return eph_impl::wrap_to(dow * 86400.0 + sg, WEEK_S);
    }
    default: return t;   // GPS, SBAS, QZSS, Galileo, NavIC count GPS seconds of week (fractional offsets aside)
    }
}

double gpst_to_sys(Sys s, double t, const TimeRefs& tr) {
    switch (s) {
    case Sys::BDS: return eph_impl::wrap_to(t - 14.0, WEEK_S);
    case Sys::GLO: return eph_impl::wrap_to(t - tr.leap + 10800.0, 86400.0);
    default: return t;
    }
}

double klobuchar(const IonoUtc& iu, double lat, double lon, double az, double el, double t) {
    if (!iu.iono) return 0;
    // semicircles
    const double E = el / 180, phiu = lat / 180, lamu = lon / 180, A = az * M_PI / 180;
    const double psi = 0.0137 / (E + 0.11) - 0.022;
    double phii = phiu + psi * std::cos(A);
    phii = std::clamp(phii, -0.416, 0.416);
    const double lami = lamu + psi * std::sin(A) / std::cos(phii * M_PI);
    const double phim = phii + 0.064 * std::cos((lami - 1.617) * M_PI);
    double tl = 43200 * lami + t;
    tl = std::fmod(tl, 86400.0);
    if (tl < 0) tl += 86400;
    const double F = 1 + 16 * std::pow(0.53 - E, 3);
    double amp = iu.a[0] + phim * (iu.a[1] + phim * (iu.a[2] + phim * iu.a[3]));
    double per = iu.b[0] + phim * (iu.b[1] + phim * (iu.b[2] + phim * iu.b[3]));
    amp = std::max(0.0, amp);
    per = std::max(72000.0, per);
    const double x = 2 * M_PI * (tl - 50400) / per;
    if (std::fabs(x) < 1.57) return F * (5e-9 + amp * (1 - x * x / 2 + x * x * x * x / 24));
    return F * 5e-9;
}

double tropo_m(double el_deg, double h_m) {
    const double el = std::max(el_deg, 2.0) * M_PI / 180;
    const double zenith = 2.3 * std::exp(-std::max(0.0, h_m) / 8000.0);
    return zenith / std::sin(std::sqrt(el * el + 0.0019));
}

namespace {
namespace eph_impl {

// BeiDou C01 (GEO) / C19 (MEO), toe 172800 of 2026-10-20 (BRD400DLR RINEX 4),
// against the research's independent evaluation (.tmp/gnss_research/beidou_b1i,
// bds_orbit_visibility.py); GLONASS R01 records of 2026-10-19 10:45 / 11:15
// UTC (BRDC00WRD), each carried to the midpoint: they must agree within
// metres (the misprinted ICD equations put them ~40 km apart); a GEO sits
// ~35786 km above its longitude. The day of GLONASS time after Moscow midnight
// (NT from the evening before), a CNAV-type orbit with zero A-dot / dn-dot =
// the plain one, an SBAS state carried by its own equations
bool selftest(std::string* why) {
    auto bds = [](int prn, bool geo, const double v[]) {
        Eph e;
        e.sys = Sys::BDS;
        e.key = sat_key(Sys::BDS, prn);
        e.geo = geo;
        e.af0 = v[0];
        e.af1 = v[1];
        e.af2 = v[2];
        e.crs = v[4];
        e.dn = v[5];
        e.m0 = v[6];
        e.cuc = v[7];
        e.e = v[8];
        e.cus = v[9];
        e.sqrta = v[10];
        e.toe = e.toc = v[11];
        e.cic = v[12];
        e.omega0 = v[13];
        e.cis = v[14];
        e.i0 = v[15];
        e.crc = v[16];
        e.omega = v[17];
        e.omegadot = v[18];
        e.idot = v[19];
        e.tgd = v[25];
        return e;
    };
    static const double c01[] = {-7.501803338528e-07, 1.687538997430e-14, 0, 1, 3.474687500000e+02, 5.672379134502e-09, -8.149853948187e-01,
                                 1.132208853960e-05, 5.646339850500e-04, -3.243796527386e-06, 6.493507698059e+03, 172800,
                                 -7.310882210732e-08, -3.072434245916e+00, 1.257285475731e-08, 8.022573111801e-02, 9.257812500000e+01,
                                 8.173405232278e-02, -4.550546691392e-09, 6.143113028173e-11, 0, 1085, 0, 2, 0, 4.5e-09};
    static const double c19[] = {-9.356894297525e-04, -1.629807400150e-12, 0, 1, -2.189062500000e+01, 3.343353549810e-09, -2.281098920195e+00,
                                 -1.055654138327e-06, 5.939841503277e-04, 3.417953848839e-06, 5.282633043289e+03, 172800,
                                 5.122274160385e-09, 5.669585024973e-01, 5.541369318962e-08, 9.914320653993e-01, 3.077343750000e+02,
                                 -5.707561676111e-01, -6.850642499615e-09, 1.217907873609e-10, 0, 1085, 0, 2, 0, 9.3e-09};
    struct Vec {
        const double* rec;
        bool geo;
        int prn;
        double dt, x, y, z, clk;
    };
    const Vec vecs[] = {{c19, false, 19, 0, -20844298.763, -17338112.663, -6654256.320, -9.356976732317e-04},
                        {c19, false, 19, 1800, -19108558.551, -16535686.462, -11858102.063, -9.357004186462e-04},
                        {c01, true, 1, 0, -32252762.019, 27134584.057, 102545.144, -7.534944730584e-07},
                        {c01, true, 1, 1800, -32254023.271, 27129970.374, 61833.360, -7.536205346924e-07}};
    for (const Vec& t : vecs) {
        const Eph e = bds(t.prn, t.geo, t.rec);
        Vec3 p;
        double dt;
        sat_pos(e, e.toe + t.dt, &p, &dt);
        const double d = norm(p - Vec3{t.x, t.y, t.z});
        if (d > 0.01 || std::fabs(dt - t.clk) > 1e-14) {
            char b[160];
            snprintf(b, sizeof b, "BeiDou C%02d at toe + %.0f s: %.3f m / %.3g s from the reference", t.prn, t.dt, d, dt - t.clk);
            *why = b;
            return false;
        }
        if (t.geo) {
            double la, lo, h;
            ecef_to_lla(p, &la, &lo, &h);
            if (std::fabs(h - 35786e3) > 200e3 || std::fabs(lo - 140.0) > 0.5 || std::fabs(la) > 3) {
                *why = "BeiDou C01: not a GEO at 140 E";
                return false;
            }
        }
    }
    // a GPS orbit through the CNAV-type path (A-dot, dn-dot 0): the LNAV-type one's
    // position to well under a millimetre; with A-dot the radius grows by A-dot dt
    {
        Eph g = bds(19, false, c19);
        g.sys = Sys::GPS;
        g.key = 19;
        Vec3 p0, p1, p2;
        double c0, c1;
        sat_pos(g, g.toe + 900, &p0, &c0);
        g.dndot = 1e-30;   // (any non-zero: the general path)
        sat_pos(g, g.toe + 900, &p1, &c1);
        g.dndot = 0;
        g.adot = 0.01;
        sat_pos(g, g.toe + 900, &p2, &c1);
        const double d = norm(p0 - p1), dr = norm(p2) - norm(p1);
        if (d > 1e-3 || std::fabs(c0 - c1) > 1e-15 || std::fabs(dr - 9.0) > 0.05) {
            char b[160];
            snprintf(b, sizeof b, "CNAV-type orbit: %.3g m from the LNAV-type one, A-dot moved the radius %.3f m (9 expected)", d, dr);
            *why = b;
            return false;
        }
    }
    // an SBAS state: p + v dt + a dt^2 / 2, clock af0 + af1 dt
    {
        Eph s;
        s.sys = Sys::SBAS;
        s.kind = Eph::Kind::STATE;
        s.toe = 1000;
        s.x = 4.2e7;
        s.vx = 2;
        s.ax = 0.01;
        s.af0 = 1e-6;
        s.af1 = 1e-12;
        Vec3 p, v;
        double c;
        sat_pos(s, 1100, &p, &c, &v);
        if (std::fabs(p.x - (4.2e7 + 200 + 50)) > 1e-6 || std::fabs(v.x - 3) > 1e-12 || std::fabs(c - (1e-6 + 1e-10)) > 1e-18 ||
            eph_stale(s, 1100) || !eph_stale(s, 1500)) {
            *why = "SBAS GEO state";
            return false;
        }
    }
    // GLONASS R01: RINEX clock = -tau, km -> m, UTC epoch -> tb (Moscow)
    auto glo = [](double utc_sod, const double v[]) {
        Eph e;
        e.sys = Sys::GLO;
        e.kind = Eph::Kind::GLO;
        e.tb = utc_sod + 10800;
        e.tau = -v[0];
        e.gamma = v[1];
        e.x = v[3] * 1e3;
        e.vx = v[4] * 1e3;
        e.ax = v[5] * 1e3;
        e.y = v[7] * 1e3;
        e.vy = v[8] * 1e3;
        e.ay = v[9] * 1e3;
        e.z = v[11] * 1e3;
        e.vz = v[12] * 1e3;
        e.az = v[13] * 1e3;
        return e;
    };
    static const double ra[] = {1.899907365441e-04, 9.094947017729e-13, 0, 1.277306347656e+04, 4.257202148438e-03, -9.313225746155e-10, 0,
                                2.197537255859e+04, -3.558282852173e-01, 0, 1, -2.179307128906e+03, -3.569040298462e+00, -9.313225746155e-10};
    static const double rb[] = {1.899935305119e-04, 9.094947017729e-13, 0, 1.225751855469e+04, -6.025438308716e-01, -9.313225746155e-10, 0,
                                2.072285253906e+04, -1.002166748047e+00, 9.313225746155e-10, 1, -8.436367675781e+03, -3.338121414185e+00, -0.0};
    const Eph a = glo(10 * 3600 + 45 * 60, ra), b = glo(11 * 3600 + 15 * 60, rb);
    Vec3 pa, pb;
    double ca, cb;
    sat_pos(a, a.tb + 900, &pa, &ca);
    sat_pos(b, b.tb - 900, &pb, &cb);
    const double d = norm(pa - pb);
    if (d > 10 || std::fabs(ca - cb) > 1e-8) {
        char s[128];
        snprintf(s, sizeof s, "GLONASS R01: two records carried to their midpoint %.2f m / %.3g s apart", d, ca - cb);
        *why = s;
        return false;
    }
    // GLONASS time <-> GPS time (2026-10-19 = GPS week 2389 day 1; N4 8 = 2024..2027, NT 1023)
    TimeRefs tr;
    tr.glo_date = true;
    tr.glo_n4 = 8;
    tr.glo_nt = 366 + 365 + 292;
    const double g = sys_to_gpst(Sys::GLO, a.tb, tr);
    if (std::fabs(g - (86400 + 10 * 3600 + 45 * 60 + 18)) > 1e-6 || std::fabs(gpst_to_sys(Sys::GLO, g, tr) - a.tb) > 1e-6 ||
        std::fabs(sys_to_gpst(Sys::GLO, a.tb, TimeRefs{}, 86400 + 40000) - g) > 1e-6) {
        *why = "GLONASS time -> GPS time";
        return false;
    }
    // NT taken from a string at 23:50 Moscow time: 00:10 is the next day, 23:55 the same
    tr.glo_nt_tod = 23 * 3600 + 50 * 60;
    const double g1 = sys_to_gpst(Sys::GLO, 600, tr), g2 = sys_to_gpst(Sys::GLO, 23 * 3600 + 55 * 60, tr);
    if (std::fabs(wrap_week(g1 - g2) - 900) > 1e-6) {
        *why = "GLONASS time across Moscow midnight";
        return false;
    }
    char s[160];
    snprintf(s, sizeof s, "BeiDou MEO + GEO at the reference positions (< 1 cm), GLONASS records %.2f m apart at their midpoint", d);
    *why = s;
    return true;
}

const SelftestReg st_eph("eph", selftest);

// week_near: the 10-bit week (2048 + w10) against a PC week behind / ahead / years off, and a
// system's week (nearest); w = the true week, pc = the PC's
bool week_selftest(std::string* why) {
    struct C { int w, pc; bool is_pc; int want; const char* what; };
    const C cs[] = {
        {2445, 2445, true, 2445, "PC right"},
        {2445, 2443, true, 2445, "PC 2 weeks behind"},
        {2445, 2444, true, 2445, "PC days behind (last week)"},
        {2449, 2440, true, 2449, "PC 9 weeks behind"},
        {3072, 3070, true, 3072, "PC behind across the 1024-week era turn (2038-11)"},
        {3073, 3071, true, 3073, "... one week later"},
        {2445, 2460, true, 2445, "PC 15 weeks ahead"},
        {2445, 2990, true, 2445, "PC 10 years ahead"},
        {2445, 520, true, 2445, "PC in 1990 (no RTC): WEEK_MIN"},
        {2600, 2200, true, 2600, "PC 7.7 years behind, after WEEK_MIN + 3 years"},
        {1750, 2445, true, 1750, "a 2013 recording replayed"},
        {2187, 2445, true, 2187, "a 2021 recording replayed"},
        {2445, 2443, false, 2445, "Galileo's week"},
        {1750, 1751, false, 1750, "a system's week, 2013"},
    };
    for (const C& c : cs) {
        TimeRefs tr;
        tr.full_week = c.pc;
        tr.full_week_pc = c.is_pc;
        const int got = week_near(2048 + c.w % 1024, tr);
        if (got != c.want) {
            *why = std::string(c.what) + ": week " + std::to_string(got) + ", not " + std::to_string(c.want);
            return false;
        }
    }
    *why = std::to_string(sizeof cs / sizeof cs[0]) + " cases";
    return true;
}

const SelftestReg st_week("week_near", week_selftest);

}  // namespace eph_impl
}  // namespace

}  // namespace gnss
