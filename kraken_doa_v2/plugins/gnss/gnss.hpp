#pragma once

// GNSS constants, satellite identities (every system), coordinates. Shared
// by the decoder and tools/gnss_gen.cpp. Signals and their codes:
// signals.hpp; orbits and system times: eph.hpp.

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <string>
#include <vector>

namespace gnss {

using cf = std::complex<float>;
using cd = std::complex<double>;

// a plain complex product: std::complex's operator* checks for NaN results
// (Annex G) without -ffast-math, which keeps loops from vectorising
inline cf cmul(cf a, cf b) {
    return {a.real() * b.real() - a.imag() * b.imag(), a.real() * b.imag() + a.imag() * b.real()};
}

constexpr double FS = 2.4e6;                  // input rate (the KrakenSDR's 2.4 MHz, no decimation)
constexpr double L1_HZ = 1575.42e6;
constexpr double CHIP_HZ = 1.023e6;           // GPS C/A
constexpr int CODE_LEN = 1023;                // GPS C/A
constexpr double C = 299792458.0;             // m/s
constexpr double LAMBDA = C / L1_HZ;          // 0.1903 m
constexpr double PI = 3.1415926535898;        // IS-GPS-200's pi (orbit computations)
constexpr double MU = 3.986005e14;            // WGS 84 Earth gravitational parameter (GPS, QZSS, NavIC)
constexpr double OMEGA_E = 7.2921151467e-5;   // Earth rotation rate, rad/s (GPS, QZSS, NavIC, Galileo)
constexpr double F_REL = -4.442807633e-10;    // relativistic clock term, s / sqrt(m) (GPS)
constexpr double WGS84_A = 6378137.0;
constexpr double WGS84_F = 1.0 / 298.257223563;
constexpr double WEEK_S = 604800.0;
// GPS time - UTC before a UTC parameter set (subframe 4 page 18) is decoded
constexpr int LEAP_DEFAULT = 18;
constexpr int NUM_GPS = 32;

// ---- satellite identities ----
// A satellite is an int KEY = system * 1000 + its number: GPS = the PRN (so
// GPS keys are the PRNs they always were), SBAS 1000 + PRN (120-158),
// Galileo 2000 + PRN, BeiDou 3000 + PRN, QZSS 4000 + PRN (193-202), GLONASS
// 5000 + orbital slot (1-24) once string 4 named it - before that 5100 + k + 7
// (the FDMA channel k = -7..+6, all a receiver knows at first), NavIC 6000 +
// PRN. Talker ids, table keys and map point ids are sat_name(key).
enum class Sys : int { GPS = 0, SBAS = 1, GAL = 2, BDS = 3, QZSS = 4, GLO = 5, IRN = 6 };
constexpr int NUM_SYS = 7;
constexpr int sat_key(Sys s, int num) { return static_cast<int>(s) * 1000 + num; }
inline Sys sat_sys(int key) { return static_cast<Sys>(key / 1000); }
inline int sat_num(int key) { return key % 1000; }
// GLONASS before its slot is known: the FDMA channel k
constexpr int glo_fcn_key(int k) { return sat_key(Sys::GLO, 100 + k + 7); }
inline bool glo_is_fcn(int key) { return sat_sys(key) == Sys::GLO && sat_num(key) >= 100; }
inline int glo_fcn_of(int key) { return sat_num(key) - 100 - 7; }

inline const char* sys_name(Sys s) {
    switch (s) {
    case Sys::GPS: return "GPS";
    case Sys::SBAS: return "SBAS";
    case Sys::GAL: return "Galileo";
    case Sys::BDS: return "BeiDou";
    case Sys::QZSS: return "QZSS";
    case Sys::GLO: return "GLONASS";
    case Sys::IRN: return "NavIC";
    }
    return "?";
}

// G05, S122, E11, C30, J02 (= PRN 194), R07, Rk+3 (slot unknown: channel k), I05
inline std::string sat_name(int key) {
    const int n = sat_num(key);
    char b[24];
    switch (sat_sys(key)) {
    case Sys::GPS: snprintf(b, sizeof b, "G%02d", n); break;
    case Sys::SBAS: snprintf(b, sizeof b, "S%d", n); break;
    case Sys::GAL: snprintf(b, sizeof b, "E%02d", n); break;
    case Sys::BDS: snprintf(b, sizeof b, "C%02d", n); break;
    case Sys::QZSS: snprintf(b, sizeof b, "J%02d", n >= 193 ? n - 192 : n); break;
    case Sys::GLO:
        if (n >= 100) snprintf(b, sizeof b, "Rk%+d", n - 100 - 7);
        else snprintf(b, sizeof b, "R%02d", n);
        break;
    case Sys::IRN: snprintf(b, sizeof b, "I%02d", n); break;
    default: snprintf(b, sizeof b, "?%d", key); break;
    }
    return b;
}

// ---- coordinates ----
struct Vec3 {
    double x = 0, y = 0, z = 0;
};
inline Vec3 operator-(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator+(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator*(double s, const Vec3& a) { return {s * a.x, s * a.y, s * a.z}; }
inline double dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline double norm(const Vec3& a) { return std::sqrt(dot(a, a)); }

// WGS 84 geodetic (degrees, metres above the ellipsoid) <-> ECEF
inline Vec3 lla_to_ecef(double lat_deg, double lon_deg, double h) {
    const double la = lat_deg * M_PI / 180, lo = lon_deg * M_PI / 180;
    const double e2 = WGS84_F * (2 - WGS84_F);
    const double N = WGS84_A / std::sqrt(1 - e2 * std::sin(la) * std::sin(la));
    return {(N + h) * std::cos(la) * std::cos(lo), (N + h) * std::cos(la) * std::sin(lo), (N * (1 - e2) + h) * std::sin(la)};
}
inline void ecef_to_lla(const Vec3& p, double* lat_deg, double* lon_deg, double* h) {
    const double e2 = WGS84_F * (2 - WGS84_F);
    const double r = std::hypot(p.x, p.y);
    double la = std::atan2(p.z, r * (1 - e2)), N = WGS84_A;
    for (int i = 0; i < 8; i++) {
        N = WGS84_A / std::sqrt(1 - e2 * std::sin(la) * std::sin(la));
        const double hh = r / std::max(1e-9, std::cos(la)) - N;
        la = std::atan2(p.z, r * (1 - e2 * N / (N + hh)));
    }
    N = WGS84_A / std::sqrt(1 - e2 * std::sin(la) * std::sin(la));
    *lat_deg = la * 180 / M_PI;
    *lon_deg = std::atan2(p.y, p.x) * 180 / M_PI;
    *h = std::fabs(la) < 1.4 ? r / std::cos(la) - N : std::fabs(p.z) / std::sin(std::fabs(la)) - N * (1 - e2);
}
// azimuth (degrees clockwise from north) and elevation of `sat` seen from `rx`
inline void az_el(const Vec3& rx, const Vec3& sat, double* az_deg, double* el_deg) {
    double lat, lon, h;
    ecef_to_lla(rx, &lat, &lon, &h);
    const double la = lat * M_PI / 180, lo = lon * M_PI / 180;
    const Vec3 d = sat - rx;
    const double e = -std::sin(lo) * d.x + std::cos(lo) * d.y;
    const double n = -std::sin(la) * std::cos(lo) * d.x - std::sin(la) * std::sin(lo) * d.y + std::cos(la) * d.z;
    const double u = std::cos(la) * std::cos(lo) * d.x + std::cos(la) * std::sin(lo) * d.y + std::sin(la) * d.z;
    double az = std::atan2(e, n) * 180 / M_PI;
    if (az < 0) az += 360;
    *az_deg = az;
    *el_deg = std::atan2(u, std::hypot(e, n)) * 180 / M_PI;
}
// great-circle distance (m) on the WGS 84 mean sphere
inline double ground_dist_m(double lat1, double lon1, double lat2, double lon2) {
    const double p1 = lat1 * M_PI / 180, p2 = lat2 * M_PI / 180, dl = (lon2 - lon1) * M_PI / 180;
    const double a = std::sin((p2 - p1) / 2) * std::sin((p2 - p1) / 2) + std::cos(p1) * std::cos(p2) * std::sin(dl / 2) * std::sin(dl / 2);
    return 2 * 6371008.8 * std::asin(std::min(1.0, std::sqrt(a)));
}

// the small helpers every file had a copy of (one place: the generator #includes the files
// into one translation unit, and a fix had to be made in each copy)
// x modulo m in [0, m) (fmod keeps x's sign)
inline double wrap_mod(double x, double m) {
    x = std::fmod(x, m);
    return x < 0 ? x + m : x;
}
// one number into a printf format: a text longer than the buffer is printed again at its
// length, never cut (snprintf's count)
inline std::string fmt(const char* f, double v) {
    char b[160];
    const int n = std::snprintf(b, sizeof b, f, v);
    if (n < 0) return {};
    if (static_cast<size_t>(n) < sizeof b) return std::string(b, static_cast<size_t>(n));
    std::string s(static_cast<size_t>(n), '\0');
    std::snprintf(s.data(), s.size() + 1, f, v);
    return s;
}
// the upper median (element n / 2 of the sorted values; 0 for none)
inline double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
    return v[v.size() / 2];
}

}  // namespace gnss
