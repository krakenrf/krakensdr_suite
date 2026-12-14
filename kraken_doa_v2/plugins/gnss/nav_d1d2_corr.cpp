// The BeiDou B1I satellites' own ionosphere model in the fix (a MeasCorrReg):
// a single-frequency B1I user applies the coefficients its D1 subframe 1 / D2
// subframe 1 page 2 broadcast (BDS-SIS-ICD-B1I-3.0 5.2.4.7) - not GPS's
// Klobuchar (other coefficients, geographic pierce-point latitude, a full
// cosine), and in the B1I band there are no GPS satellites to send one. The
// model gives the delay on B1I itself (no frequency scaling). Plugin only: the
// generator (one translation unit without pvt.cpp) applies the same model
// through nav_d1d2.cpp's klobuchar_bds

#include "nav_d1d2.hpp"
#include "navdec.hpp"
#include "pvt.hpp"

#include <cmath>

namespace gnss {
namespace {
namespace nav_d1d2_corr_impl {

// rx_pos: the last fix, before one the station's location (pvt.hpp); none known
// (null): the measurement keeps the default (GPS's Klobuchar if one came, else
// none). The solution's iterations move the receiver by metres - the pierce
// point by less
void correct(const NavCtx& ctx, Meas& q, const Vec3* rx_pos) {
    if (q.sys != Sys::BDS || !rx_pos || !q.eph || std::isfinite(q.iono_m)) return;
    if (std::fabs(C / q.lambda - b1i::B1I_HZ) > 1e6) return;   // (the model is B1I's delay)
    const b1i::State* s = ctx.find_state<b1i::State>();
    if (!s || !s->iono.ok) return;
    Vec3 p;
    double dt;
    sat_pos(*q.eph, q.t_tx, &p, &dt);
    if (!std::isfinite(p.x)) return;
    double lat, lon, h, az, el;
    ecef_to_lla(*rx_pos, &lat, &lon, &h);
    az_el(*rx_pos, p, &az, &el);
    q.iono_m = C * b1i::klobuchar_bds(s->iono, lat, lon, az, el, q.t_tx);
}

const MeasCorrReg reg_nav_d1d2_corr("bds_b1i_iono", correct);

}  // namespace nav_d1d2_corr_impl
}  // namespace
}  // namespace gnss
