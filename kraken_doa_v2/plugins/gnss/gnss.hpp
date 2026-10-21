#pragma once

// GPS L1 C/A: constants (IS-GPS-200), the C/A and SBAS spreading codes, the
// receiver's sample rate. Shared by the decoder and tools/gps_gen.cpp.

#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <string>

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
constexpr double CHIP_HZ = 1.023e6;
constexpr int CODE_LEN = 1023;
constexpr double C = 299792458.0;             // m/s
constexpr double LAMBDA = C / L1_HZ;          // 0.1903 m
constexpr double PI = 3.1415926535898;        // IS-GPS-200's pi (orbit computations)
constexpr double MU = 3.986005e14;            // WGS 84 Earth gravitational parameter
constexpr double OMEGA_E = 7.2921151467e-5;   // Earth rotation rate, rad/s
constexpr double F_REL = -4.442807633e-10;    // relativistic clock term, s / sqrt(m)
constexpr double WGS84_A = 6378137.0;
constexpr double WGS84_F = 1.0 / 298.257223563;
constexpr double WEEK_S = 604800.0;
// GPS time - UTC before a UTC parameter set (subframe 4 page 18) is decoded
constexpr int LEAP_DEFAULT = 18;

// PRNs: GPS 1..32; SBAS 120..158 (same signal, 250 bit/s FEC data)
constexpr int NUM_GPS = 32;
inline bool is_sbas(int prn) { return prn >= 120 && prn <= 158; }
inline std::string prn_name(int prn) {
    char b[16];
    snprintf(b, sizeof b, is_sbas(prn) ? "S%d" : "G%02d", prn);
    return b;
}

// G2 delay (chips) of each PRN: IS-GPS-200 Table 3-Ia (1..37), SBAS from
// RTCA DO-229 (120..158)
inline int g2_delay(int prn) {
    static const short gps_d[37] = {5,   6,   7,   8,   17,  18,  139, 140, 141, 251, 252, 254, 255,
                                    256, 257, 258, 469, 470, 471, 472, 473, 474, 509, 512, 513, 514,
                                    515, 516, 859, 860, 861, 862, 863, 950, 947, 948, 950};
    static const short sbas_d[39] = {145, 175, 52,  21,  237, 235, 886, 657, 634, 762, 355, 1012, 176,
                                     603, 130, 359, 595, 68,  386, 797, 456, 499, 883, 307, 127,  211,
                                     121, 118, 163, 628, 853, 484, 289, 811, 202, 1021, 463, 568, 904};
    if (prn >= 1 && prn <= 37) return gps_d[prn - 1];
    if (is_sbas(prn)) return sbas_d[prn - 120];
    return -1;
}

// The 1023 chips of a PRN's code as 0 / 1 (chip 0 first). G1 = 1 + x^3 + x^10,
// G2 = 1 + x^2 + x^3 + x^6 + x^8 + x^9 + x^10, both from all ones; the code
// = G1 xor G2 delayed by the PRN's G2 delay. PRN 1 starts 1100100000 (octal 1440)
inline std::array<uint8_t, CODE_LEN> ca_bits(int prn) {
    std::array<uint8_t, CODE_LEN> g1{}, g2{}, out{};
    unsigned r1 = 0x3FF, r2 = 0x3FF;   // bit 9 = stage 10 (the output)
    for (int i = 0; i < CODE_LEN; i++) {
        g1[static_cast<size_t>(i)] = (r1 >> 9) & 1;
        g2[static_cast<size_t>(i)] = (r2 >> 9) & 1;
        const unsigned f1 = ((r1 >> 2) ^ (r1 >> 9)) & 1;
        const unsigned f2 = ((r2 >> 1) ^ (r2 >> 2) ^ (r2 >> 5) ^ (r2 >> 7) ^ (r2 >> 8) ^ (r2 >> 9)) & 1;
        r1 = ((r1 << 1) | f1) & 0x3FF;
        r2 = ((r2 << 1) | f2) & 0x3FF;
    }
    const int d = g2_delay(prn);
    for (int i = 0; i < CODE_LEN; i++)
        out[static_cast<size_t>(i)] = g1[static_cast<size_t>(i)] ^ g2[static_cast<size_t>((i - d + CODE_LEN) % CODE_LEN)];
    return out;
}

// the chips as +1 (bit 0) / -1 (bit 1)
inline std::array<float, CODE_LEN> ca_code(int prn) {
    const auto b = ca_bits(prn);
    std::array<float, CODE_LEN> c{};
    for (int i = 0; i < CODE_LEN; i++) c[static_cast<size_t>(i)] = b[static_cast<size_t>(i)] ? -1.0f : 1.0f;
    return c;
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

}  // namespace gnss
