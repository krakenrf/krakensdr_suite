// BDGIM, the BeiDou global ionosphere model of B-CNAV1 page 1 (BDS-SIS-ICD-B1C-1.0
// 7.8.2): nav_bcnav1.hpp's bdgim_delay / bdgim_terms + the `bdgim` self-test.
//
// The vertical TEC at the pierce point (400 km shell) is the predicted background A0
// (17 spherical-harmonic terms of degree 3-5 whose coefficients follow 12 periods,
// Table 7-12 - nothing broadcast) plus the 9 broadcast alphas on the degree 0-2 terms
// (Table 7-11), in a sun-fixed geomagnetic frame (7-9, 7-10). The ICD's arctans of
// (7-8) - (7-10) are taken as atan2: the longitudes span the whole circle (with the
// magnetic pole on the geographic one (7-9) gives lambda_g - lambda_M and (7-10) the
// local hour angle only that way - a plain arctan jumps by pi when the denominator
// turns over)

#include "nav_bcnav1.hpp"
#include "signals.hpp"

#include <cmath>
#include <cstdio>
#include <string>

namespace gnss {

namespace {
namespace bdgim_impl {

constexpr double RE = 6378.0e3, H_ION = 400.0e3;   // the ICD's values (7.8.2 end)
constexpr double LAT_M = 80.27 * PI / 180, LON_M = -72.58 * PI / 180;   // the north magnetic pole
// (n, m) of the broadcast terms (Table 7-11) and of the background's (Table 7-12)
constexpr int NM_B[9][2] = {{0, 0}, {1, 0}, {1, 1}, {1, -1}, {2, 0}, {2, 1}, {2, -1}, {2, 2}, {2, -2}};
constexpr int NM_P[17][2] = {{3, 0}, {3, 1}, {3, -1}, {3, 2}, {3, -2}, {3, 3}, {3, -3}, {4, 0}, {4, 1},
                             {4, -1}, {4, 2}, {4, -2}, {5, 0}, {5, 1}, {5, -1}, {5, 2}, {5, -2}};
// Table 7-12 (TECu): a_{k,j} k = 0 .. 12, b_{k,j} k = 1 .. 12, periods T_k (days)
constexpr double TK[12] = {1, 0.5, 0.33, 14.6, 27.0, 121.6, 182.51, 365.25, 4028.71, 2014.35, 1342.90, 1007.18};
constexpr double AK[13][17] = {
    {-0.61, -1.31, -2, -0.03, 0.15, -0.48, -0.4, 2.28, -0.16, -0.21, -0.1, -0.13, 0.21, 0.68, 1.06, 0, -0.12},
    {-0.51, -0.43, 0.34, -0.01, 0.17, 0.02, -0.06, 0.3, 0.44, -0.28, -0.31, -0.17, 0.04, 0.39, -0.12, 0.12, 0},
    {-0.06, -0.05, 0.06, 0.17, 0.15, 0, 0.11, -0.05, -0.16, 0.02, 0.11, 0.04, 0.12, 0.07, 0.02, -0.14, -0.14},
    {0.01, -0.03, 0.01, -0.01, 0.05, -0.03, 0.05, -0.03, -0.01, 0, -0.08, -0.04, 0, -0.02, -0.03, 0, -0.03},
    {-0.01, 0, 0.01, 0, 0.01, 0, -0.01, -0.01, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0.03, 0.01, 0.02, 0.01, 0, -0.02, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {-0.19, -0.02, 0.12, -0.1, 0.06, 0, -0.02, -0.08, -0.02, -0.07, 0.01, 0.03, 0.15, 0.06, -0.05, -0.03, -0.1},
    {-0.18, 0.06, -0.55, -0.02, 0.09, -0.08, 0, 0.86, -0.18, -0.05, -0.07, 0.04, 0.14, -0.03, 0.37, -0.11, -0.12},
    {1.09, -0.14, -0.21, 0.52, 0.27, 0, 0.11, 0.17, 0.23, 0.35, -0.05, 0.02, -0.6, 0.02, 0.01, 0.27, 0.32},
    {-0.34, -0.09, -1.22, 0.05, 0.15, -0.29, -0.17, 1.58, -0.06, -0.15, 0, 0.13, 0.28, -0.08, 0.62, -0.01, -0.04},
    {-0.13, 0.07, -0.37, 0.05, 0.06, -0.11, -0.07, 0.46, 0, -0.04, 0.01, 0.07, 0.09, -0.05, 0.15, -0.01, 0.01},
    {-0.06, 0.13, -0.07, 0.03, 0.02, -0.05, -0.05, 0.01, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {-0.03, 0.08, -0.01, 0.04, 0.01, -0.02, -0.02, -0.04, 0, 0, 0, 0, 0, 0, 0, 0, 0},
};
constexpr double BK[12][17] = {
    {0.23, -0.2, -0.31, 0.16, -0.03, 0.02, 0.04, 0.18, 0.34, 0.45, 0.19, -0.25, -0.12, 0.18, 0.4, -0.09, 0.21},
    {0.02, -0.08, -0.06, -0.11, 0.15, -0.14, 0.01, 0.01, 0.04, -0.14, -0.05, 0.08, 0.08, -0.01, 0.01, 0.11, -0.12},
    {0, -0.02, -0.03, -0.05, -0.01, -0.07, -0.03, -0.01, 0.02, -0.01, 0.03, -0.1, 0.01, 0.05, -0.01, 0.04, 0},
    {0, -0.02, 0.01, 0, -0.01, 0.01, 0, -0.02, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {0.01, 0, 0, 0.01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {-0.09, 0.07, 0.03, 0.06, 0.09, 0.01, 0.02, 0, -0.04, -0.02, -0.01, 0.01, -0.1, 0, -0.01, 0.02, 0.05},
    {0.15, -0.31, 0.13, 0.05, -0.09, -0.03, 0.06, -0.36, 0.08, 0.05, 0.06, -0.02, -0.05, 0.06, -0.2, 0.04, 0.07},
    {0.5, -0.08, -0.38, 0.36, 0.14, 0.04, 0, 0.25, 0.17, 0.27, -0.03, -0.03, -0.32, -0.1, 0.2, 0.1, 0.3},
    {0, -0.11, -0.22, 0.01, 0.02, -0.03, -0.01, 0.49, -0.03, -0.02, 0.01, 0.02, 0.04, -0.04, 0.16, -0.02, -0.01},
    {0.05, 0.03, 0.07, 0.02, -0.01, 0.03, 0.02, -0.04, -0.01, -0.01, 0.02, 0.03, 0.02, -0.04, -0.04, -0.01, 0},
    {0.03, -0.02, 0.04, -0.01, -0.03, 0.02, 0.01, 0.04, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {0.04, -0.02, -0.04, 0, -0.01, 0, 0.01, 0.07, 0, 0, 0, 0, 0, 0, 0, 0, 0},
};

// the normalised Legendre function P~_{n,m}(x) = N_{n,m} P_{n,m}(x), m <= n (7-12, 7-13)
double plm(int n, int m, double x) {
    double pmm = std::pow(std::max(0.0, 1 - x * x), 0.5 * m);   // P_{m,m} = (2m - 1)!! (1 - x^2)^(m / 2)
    for (int i = 1; i <= m; i++) pmm *= 2 * i - 1;
    double p = pmm;
    if (n > m) {
        double p0 = pmm, p1 = x * (2 * m + 1) * pmm;   // P_{m+1,m}
        for (int k = m + 2; k <= n; k++) {
            const double pk = ((2 * k - 1) * x * p1 - (k + m - 1) * p0) / (k - m);
            p0 = p1;
            p1 = pk;
        }
        p = p1;
    }
    double r = (2 * n + 1) * (m == 0 ? 1.0 : 2.0);   // (n - m)! (2n + 1) (2 - delta_0m) / (n + m)!
    for (int i = n - m + 1; i <= n + m; i++) r /= i;
    return std::sqrt(r) * p;
}

// a term of (7-11) / (7-14): cos(m lambda') for m >= 0, sin(-m lambda') for m < 0
double term(int n, int m, double sphi, double lam) {
    const int am = m < 0 ? -m : m;
    return plm(n, am, sphi) * (m >= 0 ? std::cos(m * lam) : std::sin(-m * lam));
}

// the selftest's reference: an independent evaluation (.tmp/b1cfix/bdgim_ref.py, from the
// ICD's equations) of the quiet-day alphas below at 47 N 8 E, MJD 61333.5 (2026-10-20 12 h)
const double REF_ALPHA[9] = {12.5, 2.0, 3.25, 1.5, -0.5, 0.25, -0.5, 0.125, -0.25};
struct RefCase {
    double az_deg, el_deg, mjd, delay_m;
};
const RefCase REF[] = {{0, 90, 61333.5, 1.901741185}, {135, 30, 61333.5, 3.270400846}, {300, 12, 61333.0625, 6.007037560}};

}  // namespace bdgim_impl
}  // namespace

void bdgim_terms(double lat, double lon, double az, double el, double mjd, double* a0, double a[9], double* mf) {
    using namespace bdgim_impl;
    const double k = RE / (RE + H_ION) * std::cos(el);
    // the pierce point (7-7, 7-8)
    const double psi = PI / 2 - el - std::asin(k);
    const double lat_g = std::asin(std::sin(lat) * std::cos(psi) + std::cos(lat) * std::sin(psi) * std::cos(az));
    const double lon_g = lon + std::atan2(std::sin(psi) * std::sin(az) * std::cos(lat), std::cos(psi) - std::sin(lat) * std::sin(lat_g));
    // geomagnetic (7-9), then sun-fixed (7-10)
    const double lat_m = std::asin(std::sin(LAT_M) * std::sin(lat_g) + std::cos(LAT_M) * std::cos(lat_g) * std::cos(lon_g - LON_M));
    const double lon_m = std::atan2(std::cos(lat_g) * std::sin(lon_g - LON_M) * std::cos(LAT_M), std::sin(LAT_M) * std::sin(lat_m) - std::sin(lat_g));
    const double s_lon = PI * (1 - 2 * (mjd - std::floor(mjd)));
    const double lam = lon_m - std::atan2(std::sin(s_lon - LON_M), std::sin(LAT_M) * std::cos(s_lon - LON_M));
    const double sphi = std::sin(lat_m);
    for (int i = 0; i < 9; i++) a[i] = term(NM_B[i][0], NM_B[i][1], sphi, lam);
    // the background (7-14, 7-15): its coefficients at the odd hour nearest the epoch
    const double tp = (2 * std::floor(mjd * 24 / 2) + 1) / 24;
    double s = 0;
    for (int j = 0; j < 17; j++) {
        double beta = AK[0][j];
        for (int q = 0; q < 12; q++) {
            const double w = 2 * PI / TK[q];
            beta += AK[q + 1][j] * std::cos(w * tp) + BK[q][j] * std::sin(w * tp);
        }
        s += beta * term(NM_P[j][0], NM_P[j][1], sphi, lam);
    }
    *a0 = s;
    *mf = 1 / std::sqrt(1 - k * k);   // (7-17)
}

double bdgim_delay(const double alpha[9], double lat, double lon, double az, double el, double mjd, double f_hz, double* vtec, double* mf) {
    double a0, a[9], m;
    bdgim_terms(lat, lon, az, el, mjd, &a0, a, &m);
    double v = a0;
    for (int i = 0; i < 9; i++) v += alpha[i] * a[i];
    if (vtec) *vtec = v;
    if (mf) *mf = m;
    return m * 40.28e16 / (f_hz * f_hz) * v;   // (7-6)
}

namespace {
namespace bdgim_impl {

// closed forms of the normalised Legendre functions, and the delay against the reference
bool selftest(std::string* why) {
    const double x = 0.3, c = std::sqrt(1 - x * x);
    const bool leg = std::fabs(plm(0, 0, x) - 1) < 1e-12 && std::fabs(plm(1, 0, x) - std::sqrt(3.0) * x) < 1e-12 &&
                     std::fabs(plm(1, 1, x) - std::sqrt(3.0) * c) < 1e-12 &&
                     std::fabs(plm(2, 0, x) - std::sqrt(5.0) * (3 * x * x - 1) / 2) < 1e-12 &&
                     std::fabs(plm(2, 2, x) - std::sqrt(15.0) / 2 * c * c) < 1e-12 &&
                     std::fabs(plm(3, 1, x) - std::sqrt(7.0 / 6) * 1.5 * (5 * x * x - 1) * c) < 1e-12;
    if (!leg) {
        *why = "BDGIM: normalised Legendre functions differ from their closed forms";
        return false;
    }
    for (const RefCase& r : REF) {
        const double d2r = PI / 180;
        const double d = bdgim_delay(REF_ALPHA, 47 * d2r, 8 * d2r, r.az_deg * d2r, r.el_deg * d2r, r.mjd, 1575.42e6);
        if (!(std::fabs(d - r.delay_m) < 1e-6)) {
            char b[160];
            snprintf(b, sizeof b, "BDGIM: %.9f m at az %.0f el %.0f, the reference %.9f m", d, r.az_deg, r.el_deg, r.delay_m);
            *why = b;
            return false;
        }
    }
    *why = "BDGIM Legendre functions, 3 delays vs an independent evaluation";
    return true;
}

const SelftestReg st_bdgim("bdgim", selftest);

}  // namespace bdgim_impl
}  // namespace

}  // namespace gnss
