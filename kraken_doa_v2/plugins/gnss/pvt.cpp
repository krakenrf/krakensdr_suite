// Position / velocity / time: least squares on pseudoranges and Dopplers (pvt.hpp)
//
// Measurements as the GPS-only receiver had them (one clock group, every
// carrier L1's, no time offset, no corrections) are solved by that receiver's
// solver, verbatim, in pvt_gps.cpp (a translation unit of its own: the code
// here changes its code generation - see there). Anything else - several
// systems, another carrier, BeiDou's 14 s, SBAS corrections - goes to the
// general solver: a clock column per group present.

#include "pvt.hpp"

#include <algorithm>
#include <cmath>

namespace gnss {

// ---- one clock group: the GPS-only solver (pvt_gps.cpp) ----
namespace one {
bool solve(std::vector<Meas>& m, const IonoUtc& iu, double t_rx_guess, const Vec3* pos_guess, Fix* f);
}  // namespace one

// ---- several clock groups ----
namespace {

constexpr int MAXU = 3 + NUM_CLK;   // unknowns: the position + a clock per group
// ---- n unknowns ----

bool solve_n(const double A[MAXU][MAXU], const double b[MAXU], double x[MAXU], int n) {
    double M[MAXU][MAXU + 1];
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) M[i][j] = A[i][j];
        M[i][n] = b[i];
    }
    for (int c = 0; c < n; c++) {
        int p = c;
        for (int r = c + 1; r < n; r++)
            if (std::fabs(M[r][c]) > std::fabs(M[p][c])) p = r;
        if (std::fabs(M[p][c]) < 1e-12) return false;
        if (p != c)
            for (int j = 0; j <= n; j++) std::swap(M[p][j], M[c][j]);
        for (int r = 0; r < n; r++) {
            if (r == c) continue;
            const double f = M[r][c] / M[c][c];
            for (int j = c; j <= n; j++) M[r][j] -= f * M[c][j];
        }
    }
    for (int i = 0; i < n; i++) x[i] = M[i][n] / M[i][i];
    return true;
}

bool inv_n(const double A[MAXU][MAXU], double Q[MAXU][MAXU], int n) {
    for (int c = 0; c < n; c++) {
        double b[MAXU] = {}, x[MAXU];
        b[c] = 1;
        if (!solve_n(A, b, x, n)) return false;
        for (int i = 0; i < n; i++) Q[i][c] = x[i];
    }
    return true;
}

struct Pre {
    Vec3 sat, vel;
    double dt = 0, pr = 0;
};

// the clock unknowns of the satellites with use[i]: col[g] = the column of
// group g (-1 = none), the number of unknowns
int columns(const std::vector<Meas>& m, const std::vector<char>& use, int col[NUM_CLK]) {
    bool on[NUM_CLK] = {};
    for (size_t i = 0; i < m.size(); i++)
        if (use[i]) on[clock_group(m[i].sys)] = true;
    int n = 3;
    for (int g = 0; g < NUM_CLK; g++) col[g] = on[g] ? n++ : -1;
    return n;
}

// the ionosphere (a correction's own delay, else the L1 Klobuchar delay scaled
// to the carrier) + the troposphere, m; unscaled the expression the GPS-only
// solver had
double iono_tropo(const IonoUtc& iu, const Meas& q, double lat, double lon, double az, double el, double h, double t_rx) {
    if (std::isfinite(q.iono_m)) return q.iono_m + tropo_m(el, h);
    if (q.iono_scale == 1.0) return C * klobuchar(iu, lat, lon, az, std::max(el, 0.0), t_rx) + tropo_m(el, h);
    return C * klobuchar(iu, lat, lon, az, std::max(el, 0.0), t_rx) * q.iono_scale + tropo_m(el, h);
}

// the same with a clock column per group present
bool lsq_n(const std::vector<Meas>& m, const std::vector<Pre>& pre, const std::vector<char>& use, const IonoUtc& iu, double t_rx,
           Vec3* pos, double b[NUM_CLK], std::vector<double>* resid, std::vector<double>* az, std::vector<double>* el,
           double H_out[][MAXU]) {
    const size_t n = m.size();
    int col[NUM_CLK];
    const int nu = columns(m, use, col);
    int cnt = 0;
    for (size_t i = 0; i < n; i++) cnt += use[i];
    if (cnt < nu) return false;
    bool conv = false;
    for (int it = 0; it < 15; it++) {
        double N[MAXU][MAXU] = {}, g[MAXU] = {};
        const bool near = norm(*pos) > 6.0e6;
        double lat = 0, lon = 0, h = 0;
        if (near) ecef_to_lla(*pos, &lat, &lon, &h);
        for (size_t i = 0; i < n; i++) {
            const int grp = clock_group(m[i].sys);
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
                corr = iono_tropo(iu, m[i], lat, lon, a, e, h, t_rx);
                w = e >= 30 ? 1.0 : std::max(0.15, std::sin(std::max(e, 1.0) * M_PI / 180) / 0.5);
            }
            if (az) (*az)[i] = a;
            if (el) (*el)[i] = e;
            const double r = pre[i].pr - (rho + b[grp] - C * pre[i].dt + corr);
            if (resid) (*resid)[i] = r;
            if (!use[i]) continue;
            double H[MAXU] = {-u.x, -u.y, -u.z};
            H[col[grp]] = 1.0;
            if (H_out)
                for (int k = 0; k < nu; k++) H_out[i][k] = H[k];
            for (int p = 0; p < nu; p++) {
                g[p] += w * H[p] * r;
                for (int q = 0; q < nu; q++) N[p][q] += w * H[p] * H[q];
            }
        }
        double dx[MAXU];
        if (!solve_n(N, g, dx, nu)) return false;
        pos->x += dx[0];
        pos->y += dx[1];
        pos->z += dx[2];
        for (int k = 0; k < NUM_CLK; k++)
            if (col[k] >= 0) b[k] += dx[col[k]];
        double step = 0;
        for (int k = 0; k < nu; k++) step += std::fabs(dx[k]);
        if (step < 1e-3) {
            conv = true;
            break;
        }
    }
    if (!conv) return false;
    const bool near = norm(*pos) > 6.0e6;
    double lat = 0, lon = 0, h = 0;
    if (near) ecef_to_lla(*pos, &lat, &lon, &h);
    for (size_t i = 0; i < n; i++) {
        const int grp = clock_group(m[i].sys);
        const double rho0 = norm(pre[i].sat - *pos);
        const double th = OMEGA_E * rho0 / C;
        const Vec3 s{std::cos(th) * pre[i].sat.x + std::sin(th) * pre[i].sat.y,
                     -std::sin(th) * pre[i].sat.x + std::cos(th) * pre[i].sat.y, pre[i].sat.z};
        const Vec3 d = s - *pos;
        const double rho = norm(d);
        double a = 0, e = 90, corr = 0;
        if (near) {
            az_el(*pos, s, &a, &e);
            corr = iono_tropo(iu, m[i], lat, lon, a, e, h, t_rx);
        }
        if (az) (*az)[i] = a;
        if (el) (*el)[i] = e;
        if (resid) (*resid)[i] = pre[i].pr - (rho + b[grp] - C * pre[i].dt + corr);
        if (H_out) {
            const Vec3 u = (1.0 / rho) * d;
            for (int k = 0; k < nu; k++) H_out[i][k] = 0;
            H_out[i][0] = -u.x;
            H_out[i][1] = -u.y;
            H_out[i][2] = -u.z;
            if (col[grp] >= 0) H_out[i][col[grp]] = 1;
        }
    }
    bool fin = std::isfinite(pos->x);
    for (int k = 0; k < NUM_CLK; k++) fin = fin && std::isfinite(b[k]);
    return fin;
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

struct CorrEntry {
    const char* name;
    MeasCorrFn fn;
};
std::vector<CorrEntry>& corr_table() {
    static std::vector<CorrEntry> v;
    return v;
}

}  // namespace

MeasCorrReg::MeasCorrReg(const char* name, MeasCorrFn fn) {
    if (fn) corr_table().push_back({name, fn});
}

void correct_meas(const NavCtx& ctx, Meas& q, const Vec3* rx_pos) {
    for (const CorrEntry& e : corr_table()) e.fn(ctx, q, rx_pos);
}

int unknowns(const std::vector<Meas>& m) {
    bool on[NUM_CLK] = {};
    int n = 3;
    for (const auto& q : m) {
        const int g = clock_group(q.sys);
        if (!on[g]) n++;
        on[g] = true;
    }
    return n;
}

bool solve_groups(std::vector<Meas>& m, const IonoUtc& iu, double t_rx_guess, const Vec3* pos_guess, Fix* f) {
    *f = Fix{};
    const size_t n = m.size();
    const int nu0 = unknowns(m);
    if (n < 4 || static_cast<int>(n) < nu0) {
        f->why = nu0 > 4 ? "fewer satellites than unknowns (3 + " + std::to_string(nu0 - 3) + " receiver clocks)"
                         : std::string("fewer than 4 satellites with an ephemeris");
        return false;
    }
    double tmax = -1e30;
    for (const auto& q : m) tmax = std::max(tmax, q.t_gps());
    double t_rx = t_rx_guess > 0 ? t_rx_guess : tmax + 0.075;
    std::vector<Pre> pre(n);
    for (size_t i = 0; i < n; i++) {
        double dt = 0;
        Vec3 p, v;
        sat_pos(*m[i].eph, m[i].t_tx, &p, &dt);
        sat_pos(*m[i].eph, m[i].t_tx - dt, &p, &dt, &v);
        double pr = C * wrap_week(t_rx - m[i].t_gps());
        if (m[i].corrected()) {
            // the outside corrections (SBAS ...): the satellite's position and clock, the range
            p = p + m[i].dsat;
            dt += m[i].dclk_s;
            pr += m[i].dpr_m;
        }
        pre[i] = {p, v, dt, pr};
        m[i].sat = p;
        m[i].vel = v;
        m[i].dt_sv = dt;
    }
    Vec3 pos = pos_guess ? *pos_guess : Vec3{};
    double b[NUM_CLK] = {};
    std::vector<char> use(n, 1);
    std::vector<double> resid(n), az(n), el(n);
    static thread_local double H[64][MAXU];
    if (n > 64) {
        f->why = "too many satellites";
        return false;
    }
    if (!lsq_n(m, pre, use, iu, t_rx, &pos, b, &resid, &az, &el, H)) {
        f->why = "no solution (the least squares did not converge)";
        return false;
    }
    int col[NUM_CLK];
    // an elevation mask of 5 degrees, if enough stay
    {
        std::vector<char> u2 = use;
        int cnt = 0;
        for (size_t i = 0; i < n; i++) {
            if (el[i] < 5) u2[i] = 0;
            cnt += u2[i];
        }
        if (cnt >= std::max(4, columns(m, u2, col)) && cnt < static_cast<int>(n)) {
            Vec3 p2 = pos;
            double b2[NUM_CLK];
            std::copy(b, b + NUM_CLK, b2);
            // (a failed re-solve leaves its last iteration in these: the first solve's are kept)
            const std::vector<double> r0 = resid, a0 = az, e0 = el;
            static thread_local double H0[64][MAXU];
            std::copy(&H[0][0], &H[0][0] + 64 * MAXU, &H0[0][0]);
            if (lsq_n(m, pre, u2, iu, t_rx, &p2, b2, &resid, &az, &el, H)) {
                use = u2;
                pos = p2;
                std::copy(b2, b2 + NUM_CLK, b);
            } else {
                resid = r0;
                az = a0;
                el = e0;
                std::copy(&H0[0][0], &H0[0][0] + 64 * MAXU, &H[0][0]);
            }
        }
    }
    double rms = rms_of(resid, use);
    f->rms_all = rms;
    // RAIM: with 2 satellites more than unknowns a large residual is looked for one bad satellite
    int cnt = 0;
    for (char c : use) cnt += c;
    if (cnt >= columns(m, use, col) + 2 && rms > 25) {
        int best = -1;
        double brms = rms;
        Vec3 bp;
        double bb[NUM_CLK] = {};
        for (size_t j = 0; j < n; j++) {
            if (!use[j]) continue;
            std::vector<char> u2 = use;
            u2[j] = 0;
            Vec3 p2 = pos;
            double b2[NUM_CLK];
            std::copy(b, b + NUM_CLK, b2);
            std::vector<double> r2(n);
            if (!lsq_n(m, pre, u2, iu, t_rx, &p2, b2, &r2, nullptr, nullptr, nullptr)) continue;
            const double q = rms_of(r2, u2);
            if (q < brms) {
                brms = q;
                best = static_cast<int>(j);
                bp = p2;
                std::copy(b2, b2 + NUM_CLK, bb);
            }
        }
        if (best >= 0 && brms < 25 && brms < rms / 2) {
            f->excluded = m[static_cast<size_t>(best)].key;
            f->excluded_resid = resid[static_cast<size_t>(best)];
            use[static_cast<size_t>(best)] = 0;
            pos = bp;
            std::copy(bb, bb + NUM_CLK, b);
            lsq_n(m, pre, use, iu, t_rx, &pos, b, &resid, &az, &el, H);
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
        if (use[i]) f->used_sys[static_cast<size_t>(m[i].sys)]++;
    }
    const int nu = columns(m, use, col);
    for (int g = 0; g < NUM_CLK; g++) f->group_on[static_cast<size_t>(g)] = col[g] >= 0;
    f->ref_group = 0;
    while (f->ref_group < NUM_CLK - 1 && col[f->ref_group] < 0) f->ref_group++;
    const double bref = b[f->ref_group];
    for (int g = 0; g < NUM_CLK; g++)
        if (col[g] >= 0 && g != f->ref_group) f->isb_s[static_cast<size_t>(g)] = (b[g] - bref) / C;
    f->ok = true;
    f->pos = pos;
    ecef_to_lla(pos, &f->lat, &f->lon, &f->h);
    f->clk_s = bref / C;
    f->t_rx = t_rx - bref / C;
    f->used = cnt;
    f->rms = rms;
    // DOP (east / north / up; the time = the reference group's clock)
    {
        double N[MAXU][MAXU] = {}, Q[MAXU][MAXU] = {};
        for (size_t i = 0; i < n; i++) {
            if (!use[i]) continue;
            for (int p = 0; p < nu; p++)
                for (int q = 0; q < nu; q++) N[p][q] += H[i][p] * H[i][q];
        }
        if (inv_n(N, Q, nu)) {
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
            const int cr = col[f->ref_group];
            for (int g = 0; g < NUM_CLK; g++)
                if (col[g] >= 0 && g != f->ref_group)
                    f->isb_dop[static_cast<size_t>(g)] = std::sqrt(std::max(0.0, Q[col[g]][col[g]] + Q[cr][cr] - 2 * Q[col[g]][cr]));
        }
    }
    // velocity + clock drift from the Dopplers: -lambda f - v_s . u = -v . u + lambda_L1 d
    // (one oscillator: its offset at L1 x lambda_L1 is the same on every carrier)
    {
        double N[MAXU][MAXU] = {}, g[MAXU] = {};
        int k = 0;
        std::vector<Vec3> us(n);
        for (size_t i = 0; i < n; i++) {
            const Vec3 d = m[i].sat - pos;
            us[i] = (1.0 / norm(d)) * d;
            if (!use[i]) continue;
            const double y = -m[i].lambda * m[i].doppler - dot(m[i].vel, us[i]);
            const double Hr[4] = {-us[i].x, -us[i].y, -us[i].z, LAMBDA};
            for (int p = 0; p < 4; p++) {
                g[p] += Hr[p] * y;
                for (int q = 0; q < 4; q++) N[p][q] += Hr[p] * Hr[q];
            }
            k++;
        }
        double x[MAXU];
        if (k >= 4 && solve_n(N, g, x, 4)) {
            f->vel = {x[0], x[1], x[2]};
            f->drift_hz = x[3];
            f->have_vel = true;
            const double la = f->lat * M_PI / 180, lo = f->lon * M_PI / 180;
            f->ve = -std::sin(lo) * x[0] + std::cos(lo) * x[1];
            f->vn = -std::sin(la) * std::cos(lo) * x[0] - std::sin(la) * std::sin(lo) * x[1] + std::cos(la) * x[2];
            f->vu = std::cos(la) * std::cos(lo) * x[0] + std::cos(la) * std::sin(lo) * x[1] + std::sin(la) * x[2];
            for (size_t i = 0; i < n; i++) {
                const double pred = -(dot(m[i].vel - f->vel, us[i])) / m[i].lambda - f->drift_hz * LAMBDA / m[i].lambda;
                m[i].dop_resid = m[i].doppler - pred;
            }
        }
    }
    return true;
}

bool solve(std::vector<Meas>& m, const IonoUtc& iu, double t_rx_guess, const Vec3* pos_guess, Fix* f) {
    bool as_before = !m.empty();
    for (const auto& q : m)
        as_before = as_before && clock_group(q.sys) == clock_group(m[0].sys) && q.lambda == LAMBDA && q.iono_scale == 1.0 && q.to_gpst == 0.0 &&
                    !q.corrected();
    if (!as_before) return solve_groups(m, iu, t_rx_guess, pos_guess, f);
    const bool ok = one::solve(m, iu, t_rx_guess, pos_guess, f);
    // its group, the satellites per system (the general solver's extra outputs)
    const int g = clock_group(m[0].sys);
    f->ref_group = g;
    f->group_on[static_cast<size_t>(g)] = true;
    for (const auto& q : m)
        if (q.used) f->used_sys[static_cast<size_t>(q.sys)]++;
    return ok;
}

}  // namespace gnss