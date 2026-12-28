#pragma once

// The magnetic declination: how far a compass' north (magnetic) lies east of
// true north. The World Magnetic Model 2025 (WMM2025, NOAA NCEI and the British
// Geological Survey for NGA and DGC; public domain), good to about half a degree
// away from the magnetic poles, issued for 2025 - 2030: a date outside is taken
// as the nearer end. A phone's compass needs it (mobile_pos.cpp).
// Test: tools/geomag_test.cpp (NOAA's own values).

#include <algorithm>
#include <chrono>
#include <cmath>

namespace geomag {

constexpr double EPOCH = 2025.0, VALID_YEARS = 5.0;
constexpr int NMAX = 12;
// g, h (nT) and their change a year; n = 1..12, m = 0..n in order (WMM.COF, 13 November 2024)
struct Coef { double g, h, dg, dh; };
constexpr Coef WMM[90] = {
    {-29351.8, 0.0, 12.0, 0.0}, {-1410.8, 4545.4, 9.7, -21.5}, {-2556.6, 0.0, -11.6, 0.0},
    {2951.1, -3133.6, -5.2, -27.7}, {1649.3, -815.1, -8.0, -12.1}, {1361.0, 0.0, -1.3, 0.0},
    {-2404.1, -56.6, -4.2, 4.0}, {1243.8, 237.5, 0.4, -0.3}, {453.6, -549.5, -15.6, -4.1},
    {895.0, 0.0, -1.6, 0.0}, {799.5, 278.6, -2.4, -1.1}, {55.7, -133.9, -6.0, 4.1},
    {-281.1, 212.0, 5.6, 1.6}, {12.1, -375.6, -7.0, -4.4}, {-233.2, 0.0, 0.6, 0.0},
    {368.9, 45.4, 1.4, -0.5}, {187.2, 220.2, 0.0, 2.2}, {-138.7, -122.9, 0.6, 0.4},
    {-142.0, 43.0, 2.2, 1.7}, {20.9, 106.1, 0.9, 1.9}, {64.4, 0.0, -0.2, 0.0},
    {63.8, -18.4, -0.4, 0.3}, {76.9, 16.8, 0.9, -1.6}, {-115.7, 48.8, 1.2, -0.4},
    {-40.9, -59.8, -0.9, 0.9}, {14.9, 10.9, 0.3, 0.7}, {-60.7, 72.7, 0.9, 0.9},
    {79.5, 0.0, -0.0, 0.0}, {-77.0, -48.9, -0.1, 0.6}, {-8.8, -14.4, -0.1, 0.5},
    {59.3, -1.0, 0.5, -0.8}, {15.8, 23.4, -0.1, 0.0}, {2.5, -7.4, -0.8, -1.0},
    {-11.1, -25.1, -0.8, 0.6}, {14.2, -2.3, 0.8, -0.2}, {23.2, 0.0, -0.1, 0.0},
    {10.8, 7.1, 0.2, -0.2}, {-17.5, -12.6, 0.0, 0.5}, {2.0, 11.4, 0.5, -0.4},
    {-21.7, -9.7, -0.1, 0.4}, {16.9, 12.7, 0.3, -0.5}, {15.0, 0.7, 0.2, -0.6},
    {-16.8, -5.2, -0.0, 0.3}, {0.9, 3.9, 0.2, 0.2}, {4.6, 0.0, -0.0, 0.0},
    {7.8, -24.8, -0.1, -0.3}, {3.0, 12.2, 0.1, 0.3}, {-0.2, 8.3, 0.3, -0.3},
    {-2.5, -3.3, -0.3, 0.3}, {-13.1, -5.2, 0.0, 0.2}, {2.4, 7.2, 0.3, -0.1},
    {8.6, -0.6, -0.1, -0.2}, {-8.7, 0.8, 0.1, 0.4}, {-12.9, 10.0, -0.1, 0.1},
    {-1.3, 0.0, 0.1, 0.0}, {-6.4, 3.3, 0.0, 0.0}, {0.2, 0.0, 0.1, -0.0},
    {2.0, 2.4, 0.1, -0.2}, {-1.0, 5.3, -0.0, 0.1}, {-0.6, -9.1, -0.3, -0.1},
    {-0.9, 0.4, 0.0, 0.1}, {1.5, -4.2, -0.1, 0.0}, {0.9, -3.8, -0.1, -0.1},
    {-2.7, 0.9, -0.0, 0.2}, {-3.9, -9.1, -0.0, -0.0}, {2.9, 0.0, 0.0, 0.0},
    {-1.5, 0.0, -0.0, -0.0}, {-2.5, 2.9, 0.0, 0.1}, {2.4, -0.6, 0.0, -0.0},
    {-0.6, 0.2, 0.0, 0.1}, {-0.1, 0.5, -0.1, -0.0}, {-0.6, -0.3, 0.0, -0.0},
    {-0.1, -1.2, -0.0, 0.1}, {1.1, -1.7, -0.1, -0.0}, {-1.0, -2.9, -0.1, 0.0},
    {-0.2, -1.8, -0.1, 0.0}, {2.6, -2.3, -0.1, 0.0}, {-2.0, 0.0, 0.0, 0.0},
    {-0.2, -1.3, 0.0, -0.0}, {0.3, 0.7, -0.0, 0.0}, {1.2, 1.0, -0.0, -0.1},
    {-1.3, -1.4, -0.0, 0.1}, {0.6, -0.0, -0.0, -0.0}, {0.6, 0.6, 0.1, -0.0},
    {0.5, -0.1, -0.0, -0.0}, {-0.1, 0.8, 0.0, 0.0}, {-0.4, 0.1, 0.0, -0.0},
    {-0.2, -1.0, -0.1, -0.0}, {-1.3, 0.1, -0.0, 0.0}, {-0.7, 0.2, -0.1, -0.1},
};

inline double year_now() {
    const double s = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    return 1970.0 + s / (365.2425 * 86400.0);
}

// degrees, east positive (-180..180): true bearing = magnetic bearing + declination.
// lat, lon: WGS84 degrees; alt_km above the ellipsoid; year: a decimal year
inline double declination(double lat, double lon, double alt_km, double year) {
    constexpr double D2R = 3.14159265358979323846 / 180.0;
    constexpr double A = 6378.137, F = 1.0 / 298.257223563, E2 = F * (2.0 - F), RE = 6371.2;
    const double dt = std::clamp(year - EPOCH, 0.0, VALID_YEARS);
    // (a pole has no east: just beside it)
    const double phi = std::clamp(lat, -89.999, 89.999) * D2R, lam = lon * D2R;
    // geodetic -> geocentric
    const double sp = std::sin(phi), cp = std::cos(phi), rc = A / std::sqrt(1.0 - E2 * sp * sp);
    const double p = (rc + alt_km) * cp, z = (rc * (1.0 - E2) + alt_km) * sp, r = std::sqrt(p * p + z * z);
    const double x = z / r, s = p / r;   // cos, sin of the colatitude
    // P[n][m] and its derivative by the colatitude, Gauss-normalised; S: the factor to Schmidt's
    double P[NMAX + 1][NMAX + 1] = {}, D[NMAX + 1][NMAX + 1] = {}, S[NMAX + 1][NMAX + 1] = {};
    P[0][0] = S[0][0] = 1.0;
    double br = 0, bt = 0, bp = 0, q = (RE / r) * (RE / r);
    int i = 0;
    for (int n = 1; n <= NMAX; n++) {
        q *= RE / r;   // (RE / r)^(n + 2)
        for (int m = 0; m <= n; m++, i++) {
            if (n == m) {
                P[n][m] = s * P[n - 1][m - 1];
                D[n][m] = s * D[n - 1][m - 1] + x * P[n - 1][m - 1];
            } else {
                const double k = n == 1 ? 0.0 : static_cast<double>((n - 1) * (n - 1) - m * m) / ((2 * n - 1) * (2 * n - 3));
                const double p2 = n == 1 ? 0.0 : P[n - 2][m], d2 = n == 1 ? 0.0 : D[n - 2][m];
                P[n][m] = x * P[n - 1][m] - k * p2;
                D[n][m] = x * D[n - 1][m] - s * P[n - 1][m] - k * d2;
            }
            S[n][m] = m == 0 ? S[n - 1][0] * (2 * n - 1) / n
                             : S[n][m - 1] * std::sqrt((n - m + 1) * (m == 1 ? 2.0 : 1.0) / (n + m));
            const double g = (WMM[i].g + dt * WMM[i].dg) * S[n][m], h = (WMM[i].h + dt * WMM[i].dh) * S[n][m];
            const double c = std::cos(m * lam), e = std::sin(m * lam);
            br += q * (n + 1) * (g * c + h * e) * P[n][m];
            bt -= q * (g * c + h * e) * D[n][m];
            bp -= q * m * (h * c - g * e) * P[n][m] / s;
        }
    }
    // geocentric -> geodetic
    const double psi = std::atan2(z, p) - phi;
    const double north = -bt * std::cos(psi) + br * std::sin(psi);
    return std::atan2(bp, north) / D2R;
}

}  // namespace geomag
