// BDGIM in the fix: a MeasCorrReg (pvt.hpp) giving every satellite's ionospheric delay
// from B-CNAV1 page 1 (nav_bcnav1.cpp keeps it in NavCtx::state<bds::Iono>) while GPS's
// Klobuchar isn't known - a BeiDou-only fix had none (a B1C scene: +7 m of height), and
// GPS's page 18 comes once in 12.5 min, BDGIM every 72 s. Once it is known Klobuchar
// stays the one model of the fix (the generator's scenes and the regression are
// Klobuchar's). Another module's own delay (SBAS's grid) is left as it is.

#include "nav_bcnav1.hpp"
#include "navdec.hpp"
#include "pvt.hpp"

#include <cmath>

namespace gnss {
namespace {
namespace bdgim_corr_impl {

constexpr double MAX_AGE_S = 86400;   // page 1's alphas are a day's (BDGIM is fitted per 2 h; older ones still beat none)

void corr(const NavCtx& ctx, Meas& q, const Vec3* rx) {
    if (!rx || ctx.iu.iono || std::isfinite(q.iono_m) || !q.eph) return;
    const bds::Iono* io = ctx.find_state<bds::Iono>();
    if (!io || !io->ok) return;
    const double dt = wrap_week(q.t_gps() - io->gps_ref);
    if (std::fabs(dt) > MAX_AGE_S) return;
    Vec3 p;
    double clk;
    sat_pos(*q.eph, q.t_tx, &p, &clk);
    double lat, lon, h, az, el;
    ecef_to_lla(*rx, &lat, &lon, &h);
    az_el(*rx, p, &az, &el);
    if (!std::isfinite(el) || el < 0) return;
    const double d2r = PI / 180;
    q.iono_m = bdgim_delay(io->alpha, lat * d2r, lon * d2r, az * d2r, el * d2r, io->mjd_ref + dt / 86400, C / q.lambda);
}

const MeasCorrReg reg_bdgim_corr("bdgim", corr);

}  // namespace bdgim_corr_impl
}  // namespace
}  // namespace gnss
