#pragma once

// The scene generator's interface for its system modules (tools/gen_<sys>.hpp):
// what a module gets (GenEnv, the helpers below) and what it provides (SatGen,
// GenReg; SigComp, GenAddReg for a signal added to another system's
// satellites). gnss_gen.cpp's header documents how the pieces fit, DESIGN.md
// section 15 the rules. One translation unit: gnss_gen.cpp #includes the
// plugin's sources, this file, then the modules - everything here is in
// namespace gen inside the anonymous namespace (internal linkage, invisible to
// the plugin's code), a module's own names in its gen_<sys>_impl.

#include "eph.hpp"
#include "gnss.hpp"
#include "signals.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {
namespace gen {

using namespace gnss;

// ---- the scene (set by main() before any module runs) ----
IonoUtc g_iu;        // the GPS ionosphere + UTC parameters the scene uses (leap seconds: g_iu.dtls)
int g_week = 2390;   // GPS week of sample 0

// ---- the command line: a module's own options are --<sys>-<name> ----
double arg_d(int argc, char** argv, const char* k, double def) {
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], k)) return atof(argv[i + 1]);
    return def;
}
std::string arg_s(int argc, char** argv, const char* k, const char* def) {
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], k)) return argv[i + 1];
    return def;
}
bool arg_f(int argc, char** argv, const char* k) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], k)) return true;
    return false;
}

// ---- what a module sees of the scene ----
struct GenEnv {
    int argc = 0;
    char** argv = nullptr;
    double lat = 0, lon = 0, alt = 0;   // the station (deg, deg, m)
    Vec3 rx;                            // ... in ECEF
    int week = 0;                       // GPS week of sample 0
    double tow0 = 0;                    // GPS seconds of week of sample 0
    double toe = 0;                     // GPS's ephemeris reference: the 2-hour boundary before tow0 (GPS s of week)
    double seconds = 0;                 // the scene's length
    double rf = L1_HZ;                  // the band's centre (Hz): the receiver is tuned there
    std::string band = "L1";            // the band's key (signals.cpp bands(): L1, B1I, G1, L5)
    int leap() const { return g_iu.dtls; }   // GPS - UTC (s)
    double opt_d(const char* k, double def) const { return arg_d(argc, argv, k, def); }
    std::string opt_s(const char* k, const char* def) const { return arg_s(argc, argv, k, def); }
    bool opt_f(const char* k) const { return arg_f(argc, argv, k); }
};

// one --sky entry: NAME:az:el[:cn0] (NAME in sat_name()'s form)
struct SkySat {
    std::string name;            // as given: "E11", "Rk+3", "5" (a bare number = a GPS PRN)
    Sys sys = Sys::GPS;
    int num = 0;                 // PRN; QZSS: 193-202 (J01 = 193 ... - Jnn = 192 + nn, J193 also); SBAS: 120-158;
                                 // GLONASS: the orbital slot (R07), 0 = not given ("Rk+3")
    int k = GLO_K_NONE;          // GLONASS "Rk+3": the FDMA channel
    double az = 0, el = 0;       // where the satellite is at sample 0 (deg)
    double cn0 = NAN;            // dB-Hz as given, NAN = by elevation (--cn0)
};

// A component added to a satellite beside its own signal (GenAddReg: GPS L1C on
// the GPS satellites ...)
struct SatGen;
struct SigComp {
    virtual ~SigComp() = default;
    double gain = 1;             // amplitude relative to the satellite's own signal (sqrt of the power ratio)
    bool real = true;            // fill() writes real values only
    std::string name;            // set by the core: its --add name (the sidecar lists it)
    // as SatGen::fill (the satellite's own time, mean power 1)
    virtual void fill(const SatGen& sat, double t0, double dt, size_t k0, size_t n, cd* out) = 0;
    virtual std::unique_ptr<SigComp> clone() const = 0;
};

// One satellite of the scene. The module makes it (GenReg's place / constellation)
// and fills its first block; the core computes the signal's path from ge (delay with
// Earth rotation, ionosphere scaled to fc, troposphere, the satellite's clock),
// applies the carrier phase / Doppler, the receiver's oscillator, the direction on
// every antenna, the power, noise - and asks fill() for the baseband signal.
struct SatGen {
    virtual ~SatGen() = default;
    // ---- the module sets these when it makes the satellite ----
    int key = 0;                 // sat_key(sys, num) (GLONASS: the slot's, or glo_fcn_key(k)); the sidecar's name = sat_name(key)
    Sig sig = Sig::GPS_CA;       // its ranging signal (the sidecar names it unless GPS L1 C/A)
    double fc = L1_HZ;           // its carrier (Hz): carrier_of(sig_def(sig), prn / k)
    double t_off = 0;            // its system's time - GPS time (s): sys_offset_s(sys, leap) - the core reads ge at GPS + t_off
    Eph ge;                      // the orbit + clock it really flies = what its message says, at the message's
                                 // resolution (encode the ephemeris, decode it back: the receiver's fix is exact)
    bool real = true;            // fill() writes real values only (BPSK on one component): the core's cheaper path
    double cn0_set = NAN;        // a fixed C/N0 (dB-Hz; the core sets the sky entry's), NAN = by elevation
    // ---- the core sets these ----
    double az = 0, el = 0;       // at sample 0 (deg)
    double cn0 = 0, amp = 0;     // dB-Hz (of this signal, extra components on top); amplitude per sample
    std::vector<cd> steer;       // per antenna
    bool spoof = false;          // the spoofer's copy (made by clone())
    // ---- the signal ----
    // The baseband signal at the satellite clock's readings t = t0 + k dt for k = k0 ..
    // k0 + n - 1 -> out[k - k0]: t in its own system time (GPS time + t_off, NOT wrapped
    // into its week / day - wrap it yourself, a scene may cross the week's end; compute
    // t exactly so, t0 + k * dt with k the size_t index), carrier and Doppler taken off by
    // the core, the code / subcarrier / navigation symbols / secondary code of every
    // component, mean power 1 in all. Called per millisecond of signal (n ~ 2400), in
    // time order; k0 > 0 only where a spoofer's copy starts inside the millisecond (the
    // samples before aren't sent - a cache that depends on the order of the calls, as
    // GPS's nav bit cache does at bit edges, then sees only what is sent).
    virtual void fill(double t0, double dt, size_t k0, size_t n, cd* out) = 0;
    // a copy for the spoofer (SatGenOf<T> makes it; the core then sets spoof, cn0, steer)
    virtual std::unique_ptr<SatGen> clone() const = 0;
    // more of the sidecar's truth for this satellite, appended inside its object: ", \"k\": 3"
    virtual std::string truth() const { return ""; }
};
template <class T>
struct SatGenOf : SatGen {
    std::unique_ptr<SatGen> clone() const override { return std::make_unique<T>(static_cast<const T&>(*this)); }
};
template <class T>
struct SigCompOf : SigComp {
    std::unique_ptr<SigComp> clone() const override { return std::make_unique<T>(static_cast<const T&>(*this)); }
};

// ---- the registry ----
// place: a satellite of the module's system at the sky entry's direction (nullptr +
// *why when it can't: an unknown PRN ...); constellation (optional): the default
// satellites when there is no --sky (--const SYS); ready (optional): called once
// with every satellite of the scene (all systems, before the spoofer's copies) -
// almanacs, SBAS masks / corrections of the satellites in view
using PlaceFn = std::unique_ptr<SatGen> (*)(const GenEnv& env, const SkySat& want, std::mt19937& rng, std::string* why);
using ConstFn = std::vector<std::unique_ptr<SatGen>> (*)(const GenEnv& env, std::mt19937& rng);
using ReadyFn = void (*)(const GenEnv& env, const std::vector<SatGen*>& sats);
struct GenEntry {
    Sys sys;
    const char* band;
    PlaceFn place;
    ConstFn constellation;
    ReadyFn ready;
};
std::vector<GenEntry>& gen_table() {
    static std::vector<GenEntry> v;
    return v;
}
// one module per system and band (main() refuses two)
struct GenReg {
    GenReg(Sys sys, const char* band, PlaceFn place, ConstFn constellation = nullptr, ReadyFn ready = nullptr) {
        gen_table().push_back({sys, band, place, constellation, ready});
    }
};
// a component added to every satellite of sys in band when --add names it
using CompFn = std::unique_ptr<SigComp> (*)(const GenEnv& env, const SatGen& sat);
struct AddEntry {
    Sys sys;
    const char* band;
    const char* name;
    CompFn make;
};
std::vector<AddEntry>& add_table() {
    static std::vector<AddEntry> v;
    return v;
}
struct GenAddReg {
    GenAddReg(Sys sys, const char* band, const char* name, CompFn make) { add_table().push_back({sys, band, name, make}); }
};
const GenEntry* find_gen(Sys sys, const std::string& band) {
    for (const GenEntry& g : gen_table())
        if (g.sys == sys && band == g.band) return &g;
    return nullptr;
}

// ---- names ----
// a satellite name in sat_name()'s form (G05, E11, C30, J02 = PRN 194, S122, R07,
// Rk+3, I05) or a bare number (a GPS PRN)
bool parse_sat_name(const std::string& s, Sys* sys, int* num, int* k) {
    if (s.empty()) return false;
    auto whole = [](const std::string& t, int* v) {
        if (t.empty()) return false;
        char* end = nullptr;
        const long long x = strtoll(t.c_str(), &end, 10);
        if (*end || x < -1000 || x > 1000) return false;
        *v = static_cast<int>(x);
        return true;
    };
    *k = GLO_K_NONE;
    if (s[0] >= '0' && s[0] <= '9') {
        *sys = Sys::GPS;
        return whole(s, num);
    }
    const std::string rest = s.substr(1);
    switch (s[0]) {
    case 'G': *sys = Sys::GPS; break;
    case 'S': *sys = Sys::SBAS; break;
    case 'E': *sys = Sys::GAL; break;
    case 'C': *sys = Sys::BDS; break;
    case 'J': *sys = Sys::QZSS; break;
    case 'I': *sys = Sys::IRN; break;
    case 'R':
        *sys = Sys::GLO;
        if (!rest.empty() && (rest[0] == 'k' || rest[0] == 'K')) {
            *num = 0;
            return whole(rest.substr(1), k);
        }
        break;
    default: return false;
    }
    if (rest.empty() || rest[0] < '0' || rest[0] > '9' || !whole(rest, num)) return false;
    if (*sys == Sys::QZSS && *num < 100) *num += 192;
    return true;
}
// NAME:az:el[:cn0]
bool parse_sky(const std::string& item, SkySat* w, std::string* why) {
    std::vector<std::string> f;
    size_t a = 0;
    while (a <= item.size()) {
        size_t b = item.find(':', a);
        if (b == std::string::npos) b = item.size();
        f.push_back(item.substr(a, b - a));
        a = b + 1;
    }
    if (f.size() < 3 || f.size() > 4) {
        *why = "not NAME:az:el[:cn0]";
        return false;
    }
    w->name = f[0];
    if (!parse_sat_name(f[0], &w->sys, &w->num, &w->k)) {
        *why = "not a satellite name (G05, E11, C30, J02, S122, R07, Rk+3, I05 or a GPS PRN)";
        return false;
    }
    double v[3] = {0, 0, NAN};
    for (size_t i = 1; i < f.size(); i++) {
        char* end = nullptr;
        v[i - 1] = strtod(f[i].c_str(), &end);
        if (f[i].empty() || *end || !std::isfinite(v[i - 1])) {
            *why = "a number expected: '" + f[i] + "'";
            return false;
        }
    }
    w->az = v[0];
    w->el = v[1];
    w->cn0 = v[2];
    return true;
}
// a system by name: GPS / G, SBAS / S, GAL / Galileo / E, BDS / BeiDou / C, QZSS / J,
// GLO / GLONASS / R, IRN / NavIC / I
bool parse_sys(const std::string& s, Sys* sys) {
    static const struct {
        const char* n;
        Sys s;
    } T[] = {{"GPS", Sys::GPS}, {"G", Sys::GPS}, {"SBAS", Sys::SBAS}, {"S", Sys::SBAS}, {"GAL", Sys::GAL}, {"Galileo", Sys::GAL},
             {"E", Sys::GAL}, {"BDS", Sys::BDS}, {"BeiDou", Sys::BDS}, {"C", Sys::BDS}, {"QZSS", Sys::QZSS}, {"J", Sys::QZSS},
             {"GLO", Sys::GLO}, {"GLONASS", Sys::GLO}, {"R", Sys::GLO}, {"IRN", Sys::IRN}, {"NavIC", Sys::IRN}, {"I", Sys::IRN}};
    for (const auto& t : T)
        if (s == t.n) {
            *sys = t.s;
            return true;
        }
    return false;
}

// ---- system times (the whole offsets, as eph.cpp's gpst_to_sys) ----
// a system's time - GPS time (s): BDT = GPST - 14 s; GLONASS = UTC(SU) + 3 h = GPST -
// leap + 10800 s (seconds of the Moscow day once wrapped); Galileo GST, QZSS, SBAS and
// NavIC IRNSST count GPS seconds (their fractional offsets are the receiver's
// inter-system biases)
inline double sys_offset_s(Sys s, int leap) {
    switch (s) {
    case Sys::BDS: return -14.0;
    case Sys::GLO: return 10800.0 - leap;
    default: return 0.0;
    }
}
// the GLONASS date of a GPS time: N4 = the 4-year interval since 1996 (1 = 1996-1999),
// NT = the day in it (1..1461), tod = Moscow seconds of that day
inline void glo_date(int gps_week, double gps_tow, int leap, int* n4, int* nt, double* tod) {
    // Moscow seconds since 1996-01-01 00:00 (5839 days after the GPS epoch 1980-01-06)
    const double s = static_cast<double>(static_cast<int64_t>(gps_week) * 604800 - 5839LL * 86400) + gps_tow - leap + 10800.0;
    const int64_t day = static_cast<int64_t>(std::floor(s / 86400.0));
    *tod = s - static_cast<double>(day) * 86400.0;
    *n4 = static_cast<int>(day / 1461) + 1;
    *nt = static_cast<int>(day % 1461) + 1;
}
// a GPS time (week, s of week) -> the same instant in system s: its week number and
// seconds of week - Galileo GST and NavIC IRNSST weeks from GPS week 1024 (1999-08-22),
// BeiDou BDT weeks from GPS week 1356 (2006-01-01), 14 s behind; GLONASS: *week = the
// day count since 1996-01-01 ((N4 - 1) 1461 + NT - 1), *tow = Moscow seconds of day
inline void sys_time(Sys s, int gps_week, double gps_tow, int leap, int* week, double* tow) {
    switch (s) {
    case Sys::GAL:
    case Sys::IRN:
        *week = gps_week - 1024;
        *tow = gps_tow;
        return;
    case Sys::BDS: {
        double t = gps_tow - 14.0;
        int w = gps_week - 1356;
        if (t < 0) {
            t += WEEK_S;
            w--;
        }
        *week = w;
        *tow = t;
        return;
    }
    case Sys::GLO: {
        int n4, nt;
        glo_date(gps_week, gps_tow, leap, &n4, &nt, tow);
        *week = (n4 - 1) * 1461 + nt - 1;
        return;
    }
    default:
        *week = gps_week;
        *tow = gps_tow;
    }
}

// ---- orbits ----
// The orbit class: MEO / IGSO = an orbit through the asked direction (inclination
// raised to the point's latitude when needed); GEO = geostationary at the longitude
// whose azimuth from the station is the one asked (the elevation follows - the
// sidecar's truth says where it is)
enum class OrbitClass { MEO, IGSO, GEO };
struct OrbitSpec {
    OrbitClass cls;
    double a_m;                  // the orbit's radius at the point (keep_a false) or its semi-major axis (keep_a true), m
    double inc_deg;              // nominal inclination (raised for a point at a higher latitude); GEO: its inclination
    double e0, e_span;           // eccentricity drawn in [e0, e0 + e_span)
    double mu, omega_e;          // the system's Earth model (its ICD's mu, Omega_e)
    double omegadot;             // the node's drift (rad / s; the J2 regression at this orbit)
    bool keep_a;                 // the semi-major axis is a_m (the point on the orbit where its eccentricity puts it);
                                 // false: the radius at the point is a_m (GPS's generator as it always was)
};
// the systems' orbits (ICD nominal values; omegadot = -3/2 n J2 (Re / a)^2 cos i)
constexpr OrbitSpec ORBIT_GPS = {OrbitClass::MEO, 26559700.0, 55, 0.002, 0.006, MU, OMEGA_E, -8.1e-9, false};
constexpr OrbitSpec ORBIT_GAL = {OrbitClass::MEO, 29599801.0, 56, 0.0002, 0.0004, 3.986004418e14, 7.2921151467e-5, -5.2e-9, true};
constexpr OrbitSpec ORBIT_BDS_MEO = {OrbitClass::MEO, 27906100.0, 55, 0.0005, 0.001, 3.986004418e14, 7.2921150e-5, -6.6e-9, true};
constexpr OrbitSpec ORBIT_BDS_IGSO = {OrbitClass::IGSO, 42164170.0, 55, 0.001, 0.004, 3.986004418e14, 7.2921150e-5, -1.6e-9, true};
constexpr OrbitSpec ORBIT_BDS_GEO = {OrbitClass::GEO, 42164170.0, 0.5, 0.0001, 0.0004, 3.986004418e14, 7.2921150e-5, 0, true};
constexpr OrbitSpec ORBIT_QZO = {OrbitClass::IGSO, 42164000.0, 41, 0.07, 0.01, MU, OMEGA_E, -2.1e-9, true};          // QZSS quasi-zenith
constexpr OrbitSpec ORBIT_QZS_GEO = {OrbitClass::GEO, 42164000.0, 0.1, 0.0001, 0.0002, MU, OMEGA_E, 0, true};         // QZS-3
constexpr OrbitSpec ORBIT_SBAS_GEO = {OrbitClass::GEO, 42164000.0, 0.5, 0.0001, 0.0004, MU, OMEGA_E, 0, true};
constexpr OrbitSpec ORBIT_IRN_GEO = {OrbitClass::GEO, 42164000.0, 1.5, 0.0001, 0.001, MU, OMEGA_E, 0, true};
constexpr OrbitSpec ORBIT_IRN_IGSO = {OrbitClass::IGSO, 42164000.0, 29, 0.001, 0.002, MU, OMEGA_E, -2.4e-9, true};
constexpr OrbitSpec ORBIT_GLO = {OrbitClass::MEO, 25508000.0, 64.8, 0.0005, 0.001, 398600.4418e9, 7.292115e-5, -6.7e-9, true};

// Kepler elements (radians, m^0.5; the system's own seconds of week for toe) as every
// Kepler ephemeris holds them - omega0 = the node at the week's start
struct KeplerSet {
    double sqrta = 0, e = 0, i0 = 0, omega0 = 0, omega = 0, m0 = 0, dn = 0, idot = 0, omegadot = 0;
};

namespace orbit_impl {
// the unit vector of a direction (deg) seen from rx
inline Vec3 dir_of(const Vec3& rx, double az_deg, double el_deg) {
    double lat, lon, h;
    ecef_to_lla(rx, &lat, &lon, &h);
    const double la = lat * M_PI / 180, lo = lon * M_PI / 180, az = az_deg * M_PI / 180, el = el_deg * M_PI / 180;
    const Vec3 e{-std::sin(lo), std::cos(lo), 0};
    const Vec3 n{-std::sin(la) * std::cos(lo), -std::sin(la) * std::sin(lo), std::cos(la)};
    const Vec3 up{std::cos(la) * std::cos(lo), std::cos(la) * std::sin(lo), std::sin(la)};
    return (std::cos(el) * std::sin(az)) * e + (std::cos(el) * std::cos(az)) * n + std::sin(el) * up;
}
// the point of that direction at radius r: rx + d u, |rx + d u| = r
inline Vec3 point_at(const Vec3& rx, const Vec3& u, double r) {
    const double b = dot(rx, u), c = dot(rx, rx) - r * r;
    const double d = -b + std::sqrt(b * b - c);
    return rx + d * u;
}
}  // namespace orbit_impl

// An orbit of class o through the direction az / el (deg) from rx at time t0, its
// elements referenced to toe (t0, toe: the system's own seconds of week). Draws three
// numbers from rng (eccentricity, ascending / descending pass, argument of perigee).
// GPS (keep_a false) is the generator's original placement, operation for operation.
KeplerSet orbit_through(const OrbitSpec& o, const Vec3& rx, double az_deg, double el_deg, double t0, double toe, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(0, 1);
    KeplerSet k;
    const double tk = wrap_week(t0 - toe);
    if (o.cls == OrbitClass::GEO) {
        k.e = o.e0 + o.e_span * U(rng);
        (void)U(rng);
        k.omega = (360 * U(rng) - 180) * PI / 180;
        // geostationary in the system's model: n = Omega_e
        const double A = std::cbrt(o.mu / (o.omega_e * o.omega_e));
        double lat, lon, h;
        ecef_to_lla(rx, &lat, &lon, &h);
        auto az_err = [&](double lon_s) {
            const Vec3 p{A * std::cos(lon_s * M_PI / 180), A * std::sin(lon_s * M_PI / 180), 0};
            double az, el;
            az_el(rx, p, &az, &el);
            const double d = std::remainder(az - az_deg, 360.0);
            return el < 0 ? 1e9 : std::fabs(d);
        };
        double best = lon, err = 1e18;
        for (double l = lon - 80; l <= lon + 80; l += 0.5)
            if (az_err(l) < err) {
                err = az_err(l);
                best = l;
            }
        for (double step = 0.1; step > 1e-7; step /= 4) {
            for (int it = 0; it < 12; it++) {
                if (az_err(best - step) < err) {
                    best -= step;
                    err = az_err(best);
                } else if (az_err(best + step) < err) {
                    best += step;
                    err = az_err(best);
                }
            }
        }
        // nearly circular, inclined o.inc_deg about its line of nodes, at its ascending
        // node at t0 (argument of latitude 0: on the equator at that longitude)
        k.i0 = o.inc_deg * M_PI / 180;
        k.omegadot = o.omegadot;
        const double W = best * M_PI / 180;   // the node (ECEF) at t0
        k.omega0 = std::remainder(W - (k.omegadot - o.omega_e) * tk + o.omega_e * toe, 2 * PI);
        const double nu = -k.omega;
        const double E = 2 * std::atan(std::sqrt((1 - k.e) / (1 + k.e)) * std::tan(nu / 2));
        const double M = E - k.e * std::sin(E);
        k.sqrta = std::sqrt(A);
        const double n0 = std::sqrt(o.mu / (A * A * A));
        k.m0 = std::remainder(M - n0 * tk, 2 * PI);
        return k;
    }
    if (!o.keep_a) {
        // GPS's placement as it always was: the radius at the point is o.a_m
        const double A = o.a_m;
        const Vec3 p = orbit_impl::point_at(rx, orbit_impl::dir_of(rx, az_deg, el_deg), A);
        k.e = o.e0 + o.e_span * U(rng);
        const double pz = p.z / norm(p);
        const double inc = std::max(o.inc_deg * M_PI / 180, std::asin(std::min(0.999, std::fabs(pz))) + 0.03);
        double uu = std::asin(std::clamp(pz / std::sin(inc), -1.0, 1.0));
        if (U(rng) < 0.5) uu = M_PI - uu;   // ascending or descending pass
        const double xp = std::cos(uu), yp = std::sin(uu) * std::cos(inc);
        const double W = std::atan2(p.y, p.x) - std::atan2(yp, xp);   // the node at t0 (ECEF)
        // at t0 (tk = t0 - toe): W = omega0 + (omegadot - OMEGA_E) tk - OMEGA_E toe
        k.omegadot = o.omegadot;
        double om0 = W - (k.omegadot - o.omega_e) * tk + o.omega_e * toe;
        om0 = std::remainder(om0, 2 * PI);
        k.omega0 = om0;
        k.i0 = inc;
        k.idot = 0;
        k.omega = (360 * U(rng) - 180) * PI / 180;
        // the anomaly at t0: true anomaly = uu - omega -> eccentric -> mean, back to toe
        const double nu = uu - k.omega;
        const double E = 2 * std::atan(std::sqrt((1 - k.e) / (1 + k.e)) * std::tan(nu / 2));
        const double M = E - k.e * std::sin(E);
        k.sqrta = std::sqrt(A / (1 - k.e * std::cos(E)));   // the radius at t0 = A
        k.dn = 0;
        const double n0 = std::sqrt(o.mu / std::pow(k.sqrta, 6));
        k.m0 = std::remainder(M - n0 * tk, 2 * PI);
        return k;
    }
    // the semi-major axis kept: the point's radius follows from where the eccentricity
    // puts it (r = a (1 - e^2) / (1 + e cos nu)) - a few rounds to agree
    k.e = o.e0 + o.e_span * U(rng);
    const bool desc = U(rng) < 0.5;
    k.omega = (360 * U(rng) - 180) * PI / 180;
    const Vec3 u = orbit_impl::dir_of(rx, az_deg, el_deg);
    double r = o.a_m, uu = 0, inc = 0;
    Vec3 p;
    for (int it = 0; it < 8; it++) {
        p = orbit_impl::point_at(rx, u, r);
        const double pz = p.z / norm(p);
        inc = std::max(o.inc_deg * M_PI / 180, std::asin(std::min(0.999, std::fabs(pz))) + 0.03);
        uu = std::asin(std::clamp(pz / std::sin(inc), -1.0, 1.0));
        if (desc) uu = M_PI - uu;
        r = o.a_m * (1 - k.e * k.e) / (1 + k.e * std::cos(uu - k.omega));
    }
    const double xp = std::cos(uu), yp = std::sin(uu) * std::cos(inc);
    const double W = std::atan2(p.y, p.x) - std::atan2(yp, xp);
    k.omegadot = o.omegadot;
    k.omega0 = std::remainder(W - (k.omegadot - o.omega_e) * tk + o.omega_e * toe, 2 * PI);
    k.i0 = inc;
    const double nu = uu - k.omega;
    const double E = 2 * std::atan(std::sqrt((1 - k.e) / (1 + k.e)) * std::tan(nu / 2));
    const double M = E - k.e * std::sin(E);
    k.sqrta = std::sqrt(o.a_m);
    const double n0 = std::sqrt(o.mu / (o.a_m * o.a_m * o.a_m));
    k.m0 = std::remainder(M - n0 * tk, 2 * PI);
    return k;
}
// an Eph of those elements (kind KEPLER, toc = toe, no clock, no harmonics) - fill in
// the clock, the group delay, issue of data ... and the CNAV-type / GEO fields yourself
inline Eph kepler_eph(Sys sys, int key, const KeplerSet& k, double toe) {
    Eph e;
    e.key = key;
    e.sys = sys;
    e.toe = e.toc = toe;
    e.sqrta = k.sqrta;
    e.e = k.e;
    e.i0 = k.i0;
    e.omega0 = k.omega0;
    e.omega = k.omega;
    e.m0 = k.m0;
    e.dn = k.dn;
    e.idot = k.idot;
    e.omegadot = k.omegadot;
    return e;
}

// ---- signals ----
inline double frac_of(double x) { return x - std::floor(x); }
// a unit's index (symbol, chip, page ...) of length len_s at time t: floor(t / len_s)
inline int64_t unit_at(double t, double len_s) { return static_cast<int64_t>(std::floor(t / len_s)); }
// the chip of a code of n chips at chip_hz at time t (s, the code starts at whole periods)
inline int chip_at(double t, double chip_hz, int n) { return std::min(n - 1, static_cast<int>(frac_of(t * chip_hz / n) * n)); }
// BOC(1,1)'s subcarrier at a code phase in chips (sin-phased: +1 in each chip's first half)
inline double boc11(double chips) { return frac_of(chips) < 0.5 ? 1.0 : -1.0; }
// A navigation message's frames by index, built on first use, those within KEEP of
// the one asked for kept (fill() asks for the same frame thousands of times a second):
//   const auto& f = frames.get(idx, [&](int64_t i, Frame& out) { ...encode frame i... });
// A reference get() returned stays valid while the later get()s ask for frames within
// KEEP of it: holding frame i - 1 while asking for frame i, or build() of frame i
// asking for frame i - 1, is safe (a clear() of the whole cache freed those)
template <class Frame>
struct FrameCache {
    static constexpr int64_t KEEP = 8;
    template <class Build>
    const Frame& get(int64_t idx, Build&& build) {
        auto it = m_.find(idx);
        if (it != m_.end()) return it->second;
        for (auto e = m_.begin(); e != m_.end();) {
            if (e->first < idx - KEEP || e->first > idx + KEEP) e = m_.erase(e);
            else ++e;
        }
        Frame& f = m_[idx];
        build(idx, f);
        return f;
    }

private:
    std::map<int64_t, Frame> m_;
};

}  // namespace gen
}  // namespace
