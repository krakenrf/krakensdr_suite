#pragma once
// The FM quadrature discriminator over a block: out[i] = arg(x[i] * conj(x[i-1])),
// x[-1] = prev. A plain loop the compiler vectorizes (4 samples at a time on a Pi).
//
// atan2_block's polynomial is within 3e-7 rad of atan2 (float rounding), so
// it is exact for audio: no AGC in front, a positive gain doesn't change an angle.
#include <cmath>
#include <complex>
#include <cstddef>
#include <limits>

namespace fm {

// atan2(y, x), branch-free; 0 at (0, 0)
inline float atan2_fast(float y, float x) {
    const float ax = std::fabs(x), ay = std::fabs(y);
    const float mx = ax > ay ? ax : ay, mn = ax > ay ? ay : ax;
    const float t = mn / (mx + std::numeric_limits<float>::min());
    const float s = t * t;
    float p = -0.004054550547152758f;
    p = p * s + 0.021862896159291267f;
    p = p * s - 0.055912237614393234f;
    p = p * s + 0.09642190486192703f;
    p = p * s - 0.1390862762928009f;
    p = p * s + 0.19946564733982086f;
    p = p * s - 0.33329859375953674f;
    p = p * s + 0.9999993443489075f;
    p *= t;
    p = ay > ax ? 1.5707963267948966f - p : p;
    p = x < 0.0f ? 3.1415926535897932f - p : p;
    return y < 0.0f ? -p : p;
}

inline void discriminate(const std::complex<float>* x, size_t n, std::complex<float> prev, float* out) {
    if (n == 0) return;
    const std::complex<float> s0 = x[0] * std::conj(prev);
    out[0] = atan2_fast(s0.imag(), s0.real());
    const float* f = reinterpret_cast<const float*>(x);
    for (size_t i = 1; i < n; i++) {
        const float pr = f[2 * i - 2], pi = f[2 * i - 1], r = f[2 * i], q = f[2 * i + 1];
        out[i] = atan2_fast(q * pr - r * pi, r * pr + q * pi);
    }
}

}  // namespace fm
