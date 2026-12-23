#pragma once
// The decoder engine's AFC mixer (digital_decoder.cpp; checked and timed by
// tools/afc_mixer_test.cpp).
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>

namespace dig {

// out[i] = x[i] * exp(j (phase + w i)); phase (radians) then moves on by w n,
// so the next block continues it. A sin / cos per AFC_MIX_RUN samples instead
// of one per sample: each run starts at its exact phase (double precision) and
// is turned by a table of the first AFC_MIX_RUN rotations, so no error builds
// up and nothing needs normalising. out may not overlap x.
constexpr size_t AFC_MIX_RUN = 64;

inline void afc_mix(const std::complex<float>* x, size_t n, double w, double& phase, std::complex<float>* out) {
    std::complex<float> rot[AFC_MIX_RUN];
    const size_t nrot = std::min(n, AFC_MIX_RUN);
    // (the table by recurrence, in double: 64 steps lose ~1e-14. A sin / cos per
    // entry made the ~85-sample blocks of a 12.5 kHz VFO slower than no table)
    const std::complex<double> step = std::polar(1.0, w);
    std::complex<double> r(1.0, 0.0);
    for (size_t k = 0; k < nrot; k++) {
        rot[k] = std::complex<float>(r);
        r *= step;
    }
    for (size_t p = 0; p < n; p += AFC_MIX_RUN) {
        const std::complex<float> start(std::polar(1.0, phase + w * static_cast<double>(p)));
        const std::complex<float>* a = x + p;
        std::complex<float>* o = out + p;
        const size_t k1 = std::min(AFC_MIX_RUN, n - p);
        for (size_t k = 0; k < k1; k++) o[k] = a[k] * (start * rot[k]);
    }
    phase = std::remainder(phase + w * static_cast<double>(n), 2.0 * M_PI);
}

}  // namespace dig
