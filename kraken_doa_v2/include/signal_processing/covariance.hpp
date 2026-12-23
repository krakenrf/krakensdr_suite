#pragma once
// The antennas' sample covariance from one contiguous float stream per antenna:
// R(i, j) += sum over n samples of x_i conj(x_j), lower triangle (i >= j).
// Float sums over COV_CHUNK samples (L1-sized), added up in double: the rounding
// stays below 1e-6 of the strongest antenna's power, far under the 8-bit noise.
#include <algorithm>
#include <complex>
#include <cstddef>

namespace cov {

constexpr size_t COV_CHUNK = 256;
constexpr int COV_MAX = 8;   // antennas

struct Sum {
    double re[COV_MAX][COV_MAX] = {}, im[COV_MAX][COV_MAX] = {};
};

// one pair over at most COV_CHUNK samples; the 8 partial sums keep the
// vector units busy (one sum waits for each addition)
inline void pair(const float* a, const float* b, size_t n, float& re, float& im) {
    constexpr size_t L = 8;
    float sr[L] = {}, si[L] = {};
    size_t k = 0;
    for (; k + L <= n; k += L)
        for (size_t l = 0; l < L; l++) {
            const float ar = a[2 * (k + l)], ai = a[2 * (k + l) + 1], br = b[2 * (k + l)], bi = b[2 * (k + l) + 1];
            sr[l] += ar * br + ai * bi;
            si[l] += ai * br - ar * bi;
        }
    float r = 0.0f, i = 0.0f;
    for (; k < n; k++) {
        r += a[2 * k] * b[2 * k] + a[2 * k + 1] * b[2 * k + 1];
        i += a[2 * k + 1] * b[2 * k] - a[2 * k] * b[2 * k + 1];
    }
    for (size_t l = 0; l < L; l++) { r += sr[l]; i += si[l]; }
    re = r;
    im = i;
}

// x[ch] = that antenna's n samples; M <= COV_MAX
inline void add(const std::complex<float>* const* x, int M, size_t n, Sum& R) {
    for (size_t at = 0; at < n; at += COV_CHUNK) {
        const size_t m = std::min(COV_CHUNK, n - at);
        for (int i = 0; i < M; i++) {
            const float* a = reinterpret_cast<const float*>(x[i] + at);
            for (int j = 0; j <= i; j++) {
                float re, im;
                pair(a, reinterpret_cast<const float*>(x[j] + at), m, re, im);
                R.re[i][j] += re;
                R.im[i][j] += im;
            }
        }
    }
}

}  // namespace cov
