// NavIC's ionosphere for the fix (a MeasCorrReg, pvt.hpp): its satellites' delay from
// the broadcast MT11 model (nav_irn.cpp's irn::State) while GPS's isn't known - on L5
// there is no GPS signal to give it. NavIC's Klobuchar-type model gives the delay AT L5
// (ISRO-IRNSS-ICD-SPS-1.1 App. H: the GPS formulas, coefficients fitted over India).
// Away from India (New Zealand: geomagnetic latitude ~-0.3 semicircles) its amplitude
// polynomial is extrapolated - with 2026's coefficients it goes negative there, which
// leaves the model's 5 ns night value: little correction, but no wrong one. Whenever a
// GPS satellite gave GPS's (global) model, the fix uses that, scaled to L5 (the default).

#include "nav_irn.hpp"
#include "navdec.hpp"
#include "pvt.hpp"

#include <algorithm>

namespace gnss {

namespace {
namespace irn_corr_impl {

void iono_corr(const NavCtx& ctx, Meas& q, const Vec3* rx) {
    if (q.sys != Sys::IRN || ctx.iu.iono || !rx || !q.eph) return;
    const irn::State* s = ctx.find_state<irn::State>();
    if (!s || !s->iono) return;
    Vec3 p;
    double dt;
    sat_pos(*q.eph, q.t_tx, &p, &dt);
    double lat, lon, h, az, el;
    ecef_to_lla(*rx, &lat, &lon, &h);
    az_el(*rx, p, &az, &el);
    IonoUtc k;
    k.iono = true;
    for (int i = 0; i < 4; i++) {
        k.a[i] = s->eop.alpha[i];
        k.b[i] = s->eop.beta[i];
    }
    // (klobuchar: GPS seconds of week of the receive instant - IRNSST counts GPS seconds);
    // the model's delay is L5's: another carrier (NavIC L1) scales it by (f_L5 / f)^2
    const double f = C / q.lambda, s5 = (1176.45e6 / f) * (1176.45e6 / f);
    q.iono_m = C * klobuchar(k, lat, lon, az, std::max(el, 0.0), q.t_gps() + 0.075) * s5;
}
const MeasCorrReg corr_irn_corr_iono("irn_iono", iono_corr);

}  // namespace irn_corr_impl
}  // namespace

}  // namespace gnss
