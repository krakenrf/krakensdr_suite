// The heat map's cells whose bearing falls a hair under north, where the lobe's index goes round: none may
// get more than the lobe's own peak. (720 bins: such a cell's position rounded up to 720.0 while its index
// went back to 0, and it got 720 times the step between two bins - one cell took the whole map.)
#include <algorithm>
#include <cmath>
#include <cstdio>
#include "rdf_engine.hpp"

int main() {
    using namespace rdf;
    const double lat = -36.95, lon = 174.88, half = 10000;
    int bad = 0, seams = 0;
    for (double under = 1e-6; under < 1e-3; under *= 1.3) {   // degrees under north
        Record r;
        // the vehicle half a cell east of the window's middle: a column of cells is due north of it
        from_enu(lat, lon, half / 256, 0, &r.lat, &r.lon);
        double la, lo;
        from_enu(lat, lon, half / 256, 1000, &la, &lo);
        Options o;
        o.offsets_deg = {bearing_deg(r.lat, r.lon, la, lo) + under};   // (0 .. 360, as the engine has it)
        double sum = 0;
        for (int k = 0; k < BINS; k++) {   // a lobe 3 degrees wide whose flank crosses north
            const double d = std::fmod(k * 0.5 - 4 + 540, 360) - 180;
            sum += r.p[k] = static_cast<float>(std::exp(-0.5 * d * d / 9) + 1e-6);
        }
        for (float& x : r.p) x = static_cast<float>(x / sum);
        r.conf = 1;
        Grid g(o, lat, lon, half, 256);
        g.add(r);
        // the lobe's peak is 4 degrees east of north: so is the map's
        const Estimate e = g.estimate();
        const double b = bearing_deg(r.lat, r.lon, e.lat, e.lon);
        seams++;
        if (std::fabs(b - 4) > 1.5) {
            if (!bad++) std::printf("FAIL %.2g deg under north: the map's peak is at %.2f deg, the lobe's at 4\n", under, b);
        }
    }
    std::printf("%d of %d positions wrong\n", bad, seams);
    return bad ? 1 : 0;
}
