// The GPS-only solver (pvt.hpp): the receiver's earlier solver, verbatim, in
// a translation unit of its own. This build contracts a * b + c into fused
// multiply-adds, and which products it fuses follows the code's shape (a
// literal 1.0 in H lets the compiler fuse w * H[p] straight into the normal
// matrix, a select in front of a product keeps it from being fused) - and the
// inliner's view of the whole translation unit: the helpers in an anonymous
// namespace (with external linkage GCC inlined them differently), and nothing
// else here - a string built in pvt.cpp's general solver once changed this
// fix's velocity in its last bits. pvt.cpp's dispatcher sends it the
// measurements the GPS-only receiver had (one clock group, L1, no time offset,
// no corrections); the fix is bit-identical to before (checked: .tmp t_rxcmp,
// the old and the new receiver side by side). Leave this file as it is.

#include "pvt.hpp"

#include <algorithm>
#include <cmath>

namespace gnss {

// ---- one clock group: the GPS-only solver, verbatim ----
namespace one {
namespace {

// solves A x = b (4 x 4) by Gauss-Jordan with pivoting; false if singular
bool solve4(double A[4][4], double b[4], double x[4]) {
    double M[4][5];
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) M[i][j] = A[i][j];
        M[i][4] = b[i];
    }
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++)
            if (std::fabs(M[r][c]) > std::fabs(M[p][c])) p = r;
        if (std::fabs(M[p][c]) < 1e-12) return false;
        if (p != c)
            for (int j = 0; j < 5; j++) std::swap(M[p][j], M[c][j]);
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            const double f = M[r][c] / M[c][c];
            for (int j = c; j < 5; j++) M[r][j] -= f * M[c][j];
        }
    }
    for (int i = 0; i < 4; i++) x[i] = M[i][4] / M[i][i];
    return true;
}

bool inv4(double A[4][4], double Q[4][4]) {
    for (int c = 0; c < 4; c++) {
        double b[4] = {0, 0, 0, 0}, x[4];
        b[c] = 1;
        double Ac[4][4];
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) Ac[i][j] = A[i][j];
        if (!solve4(Ac, b, x)) return false;
        for (int i = 0; i < 4; i++) Q[i][c] = x[i];
    }
    return true;
}

struct Pre {
    Vec3 sat, vel;
    double dt = 0, pr = 0;
};

// one least-squares solution over the satellites with use[i]; pos / b updated
bool lsq(const std::vector<Meas>& m, const std::vector<Pre>& pre, const std::vector<char>& use, const IonoUtc& iu,
         double t_rx, Vec3* pos, double* b, std::vector<double>* resid, std::vector<double>* az,
         std::vector<double>* el, double H_out[][4]) {
    const size_t n = m.size();
    int cnt = 0;
    for (size_t i = 0; i < n; i++) cnt += use[i];
    if (cnt < 4) return false;
    bool conv = false;
    for (int it = 0; it < 15; it++) {
        double N[4][4] = {}, g[4] = {};
        const bool near = norm(*pos) > 6.0e6;
        double lat = 0, lon = 0, h = 0;
        if (near) ecef_to_lla(*pos, &lat, &lon, &h);
        for (size_t i = 0; i < n; i++) {
            const double rho0 = near ? norm(pre[i].sat - *pos) : pre[i].pr;
            const double th = OMEGA_E * rho0 / C;
            const Vec3 s{std::cos(th) * pre[i].sat.x + std::sin(th) * pre[i].sat.y,
                         -std::sin(th) * pre[i].sat.x + std::cos(th) * pre[i].sat.y, pre[i].sat.z};
            const Vec3 d = s - *pos;
            const double rho = norm(d);
            const Vec3 u = (1.0 / rho) * d;
            double corr = 0, w = 1;
            double a = 0, e = 90;
            if (near) {
                az_el(*pos, s, &a, &e);
                corr = C * klobuchar(iu, lat, lon, a, std::max(e, 0.0), t_rx) + tropo_m(e, h);
                w = e >= 30 ? 1.0 : std::max(0.15, std::sin(std::max(e, 1.0) * M_PI / 180) / 0.5);
            }
            if (az) (*az)[i] = a;
            if (el) (*el)[i] = e;
            const double r = pre[i].pr - (rho + *b - C * pre[i].dt + corr);
            if (resid) (*resid)[i] = r;
            if (!use[i]) continue;
            const double H[4] = {-u.x, -u.y, -u.z, 1.0};
            if (H_out)
                for (int k = 0; k < 4; k++) H_out[i][k] = H[k];
            for (int p = 0; p < 4; p++) {
                g[p] += w * H[p] * r;
                for (int q = 0; q < 4; q++) N[p][q] += w * H[p] * H[q];
            }
        }
        double dx[4];
        if (!solve4(N, g, dx)) return false;
        pos->x += dx[0];
        pos->y += dx[1];
        pos->z += dx[2];
        *b += dx[3];
        if (std::fabs(dx[0]) + std::fabs(dx[1]) + std::fabs(dx[2]) + std::fabs(dx[3]) < 1e-3) {
            conv = true;
            break;
        }
    }
    if (!conv) return false;
    // final residuals at the solution
    std::vector<double> rr(n);
    const bool near = norm(*pos) > 6.0e6;
    double lat = 0, lon = 0, h = 0;
    if (near) ecef_to_lla(*pos, &lat, &lon, &h);
    for (size_t i = 0; i < n; i++) {
        const double rho0 = norm(pre[i].sat - *pos);
        const double th = OMEGA_E * rho0 / C;
        const Vec3 s{std::cos(th) * pre[i].sat.x + std::sin(th) * pre[i].sat.y,
                     -std::sin(th) * pre[i].sat.x + std::cos(th) * pre[i].sat.y, pre[i].sat.z};
        const Vec3 d = s - *pos;
        const double rho = norm(d);
        double a = 0, e = 90, corr = 0;
        if (near) {
            az_el(*pos, s, &a, &e);
            corr = C * klobuchar(iu, lat, lon, a, std::max(e, 0.0), t_rx) + tropo_m(e, h);
        }
        if (az) (*az)[i] = a;
        if (el) (*el)[i] = e;
        if (resid) (*resid)[i] = pre[i].pr - (rho + *b - C * pre[i].dt + corr);
        if (H_out) {
            const Vec3 u = (1.0 / rho) * d;
            H_out[i][0] = -u.x;
            H_out[i][1] = -u.y;
            H_out[i][2] = -u.z;
            H_out[i][3] = 1;
        }
    }
    return std::isfinite(pos->x) && std::isfinite(*b);
}

double rms_of(const std::vector<double>& r, const std::vector<char>& use) {
    double s = 0;
    int n = 0;
    for (size_t i = 0; i < r.size(); i++)
        if (use[i]) {
            s += r[i] * r[i];
            n++;
        }
    return n ? std::sqrt(s / n) : 0;
}

}  // namespace

bool solve(std::vector<Meas>& m, const IonoUtc& iu, double t_rx_guess, const Vec3* pos_guess, Fix* f) {
    *f = Fix{};
    const size_t n = m.size();
    if (n < 4) {
        f->why = "fewer than 4 satellites with an ephemeris";
        return false;
    }
    double tmax = -1e30;
    for (const auto& q : m) tmax = std::max(tmax, q.t_tx);
    double t_rx = t_rx_guess > 0 ? t_rx_guess : tmax + 0.075;
    std::vector<Pre> pre(n);
    for (size_t i = 0; i < n; i++) {
        double dt = 0;
        Vec3 p, v;
        sat_pos(*m[i].eph, m[i].t_tx, &p, &dt);
        sat_pos(*m[i].eph, m[i].t_tx - dt, &p, &dt, &v);
        pre[i] = {p, v, dt, C * wrap_week(t_rx - m[i].t_tx)};
        m[i].sat = p;
        m[i].vel = v;
        m[i].dt_sv = dt;
    }
    Vec3 pos = pos_guess ? *pos_guess : Vec3{};
    double b = 0;
    std::vector<char> use(n, 1);
    std::vector<double> resid(n), az(n), el(n);
    static thread_local double H[64][4];
    if (n > 64) {
        f->why = "too many satellites";
        return false;
    }
    if (!lsq(m, pre, use, iu, t_rx, &pos, &b, &resid, &az, &el, H)) {
        f->why = "no solution (the least squares did not converge)";
        return false;
    }
    // an elevation mask of 5 degrees, if 4 stay
    {
        std::vector<char> u2 = use;
        int cnt = 0;
        for (size_t i = 0; i < n; i++) {
            if (el[i] < 5) u2[i] = 0;
            cnt += u2[i];
        }
        if (cnt >= 4 && cnt < static_cast<int>(n)) {
            Vec3 p2 = pos;
            double b2 = b;
            // (a failed re-solve leaves its last iteration in these: the first solve's are kept)
            const std::vector<double> r0 = resid, a0 = az, e0 = el;
            static thread_local double H0[64][4];
            std::copy(&H[0][0], &H[0][0] + 64 * 4, &H0[0][0]);
            if (lsq(m, pre, u2, iu, t_rx, &p2, &b2, &resid, &az, &el, H)) {
                use = u2;
                pos = p2;
                b = b2;
            } else {
                resid = r0;
                az = a0;
                el = e0;
                std::copy(&H0[0][0], &H0[0][0] + 64 * 4, &H[0][0]);
            }
        }
    }
    double rms = rms_of(resid, use);
    f->rms_all = rms;
    // RAIM: with 6+ satellites a large residual is looked for one bad satellite
    int cnt = 0;
    for (char c : use) cnt += c;
    if (cnt >= 6 && rms > 25) {
        int best = -1;
        double brms = rms;
        Vec3 bp;
        double bb = 0;
        for (size_t j = 0; j < n; j++) {
            if (!use[j]) continue;
            std::vector<char> u2 = use;
            u2[j] = 0;
            Vec3 p2 = pos;
            double b2 = b;
            std::vector<double> r2(n);
            if (!lsq(m, pre, u2, iu, t_rx, &p2, &b2, &r2, nullptr, nullptr, nullptr)) continue;
            const double q = rms_of(r2, u2);
            if (q < brms) {
                brms = q;
                best = static_cast<int>(j);
                bp = p2;
                bb = b2;
            }
        }
        if (best >= 0 && brms < 25 && brms < rms / 2) {
            f->excluded = m[static_cast<size_t>(best)].key;
            f->excluded_resid = resid[static_cast<size_t>(best)];
            use[static_cast<size_t>(best)] = 0;
            pos = bp;
            b = bb;
            lsq(m, pre, use, iu, t_rx, &pos, &b, &resid, &az, &el, H);
            rms = rms_of(resid, use);
        }
    }
    cnt = 0;
    for (size_t i = 0; i < n; i++) {
        m[i].used = use[i];
        m[i].resid = resid[i];
        m[i].az = az[i];
        m[i].el = el[i];
        cnt += use[i];
    }
    f->ok = true;
    f->pos = pos;
    ecef_to_lla(pos, &f->lat, &f->lon, &f->h);
    f->clk_s = b / C;
    f->t_rx = t_rx - b / C;
    f->used = cnt;
    f->rms = rms;
    // DOP (east / north / up)
    {
        double N[4][4] = {}, Q[4][4];
        for (size_t i = 0; i < n; i++) {
            if (!use[i]) continue;
            for (int p = 0; p < 4; p++)
                for (int q = 0; q < 4; q++) N[p][q] += H[i][p] * H[i][q];
        }
        if (inv4(N, Q)) {
            const double la = f->lat * M_PI / 180, lo = f->lon * M_PI / 180;
            const double R[3][3] = {{-std::sin(lo), std::cos(lo), 0},
                                    {-std::sin(la) * std::cos(lo), -std::sin(la) * std::sin(lo), std::cos(la)},
                                    {std::cos(la) * std::cos(lo), std::cos(la) * std::sin(lo), std::sin(la)}};
            double G[3][3] = {};
            for (int a = 0; a < 3; a++)
                for (int c = 0; c < 3; c++)
                    for (int p = 0; p < 3; p++)
                        for (int q = 0; q < 3; q++) G[a][c] += R[a][p] * Q[p][q] * R[c][q];
            f->hdop = std::sqrt(std::max(0.0, G[0][0] + G[1][1]));
            f->vdop = std::sqrt(std::max(0.0, G[2][2]));
            f->pdop = std::sqrt(std::max(0.0, Q[0][0] + Q[1][1] + Q[2][2]));
            f->gdop = std::sqrt(std::max(0.0, Q[0][0] + Q[1][1] + Q[2][2] + Q[3][3]));
        }
    }
    // velocity + clock drift from the Dopplers: -lambda f - v_s . u = -v . u + lambda d
    {
        double N[4][4] = {}, g[4] = {};
        int k = 0;
        std::vector<Vec3> us(n);
        for (size_t i = 0; i < n; i++) {
            const Vec3 d = m[i].sat - pos;
            us[i] = (1.0 / norm(d)) * d;
            if (!use[i]) continue;
            const double y = -LAMBDA * m[i].doppler - dot(m[i].vel, us[i]);
            const double Hr[4] = {-us[i].x, -us[i].y, -us[i].z, LAMBDA};
            for (int p = 0; p < 4; p++) {
                g[p] += Hr[p] * y;
                for (int q = 0; q < 4; q++) N[p][q] += Hr[p] * Hr[q];
            }
            k++;
        }
        double x[4];
        if (k >= 4 && solve4(N, g, x)) {
            f->vel = {x[0], x[1], x[2]};
            f->drift_hz = x[3];
            f->have_vel = true;
            const double la = f->lat * M_PI / 180, lo = f->lon * M_PI / 180;
            f->ve = -std::sin(lo) * x[0] + std::cos(lo) * x[1];
            f->vn = -std::sin(la) * std::cos(lo) * x[0] - std::sin(la) * std::sin(lo) * x[1] + std::cos(la) * x[2];
            f->vu = std::cos(la) * std::cos(lo) * x[0] + std::cos(la) * std::sin(lo) * x[1] + std::sin(la) * x[2];
            for (size_t i = 0; i < n; i++) {
                const double pred = -(dot(m[i].vel - f->vel, us[i])) / LAMBDA - f->drift_hz;
                m[i].dop_resid = m[i].doppler - pred;
            }
        }
    }
    return true;
}
}  // namespace one

}  // namespace gnss
