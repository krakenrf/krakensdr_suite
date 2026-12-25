#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>

// Every antenna's samples as 16-bit, sample by sample (antenna 0 first):
// out[i * m + k] = ch[k][i] * scale, limited to +-32767; ROUND = to the
// nearest, else towards 0. An antenna at a time, in stretches short enough
// that what is written stays in the cache for the next antenna.
// Tested by tools/pack16_test.cpp.
namespace pack16 {

template <bool ROUND>
inline int16_t one(float v) {
    v = std::min(std::max(v, -32767.0f), 32767.0f);
    if constexpr (ROUND) v = std::rint(v);
    return static_cast<int16_t>(static_cast<int32_t>(v));
}

template <bool ROUND>
inline void pack(const std::complex<float>* const* ch, int m, size_t n, float scale, std::complex<int16_t>* out) {
    constexpr size_t LEN = 256;
    const size_t mm = static_cast<size_t>(m);
    for (size_t at = 0; at < n; at += LEN) {
        const size_t end = std::min(n, at + LEN);
        for (size_t k = 0; k < mm; k++) {
            const std::complex<float>* q = ch[k];
            for (size_t i = at; i < end; i++)
                out[i * mm + k] = {one<ROUND>(q[i].real() * scale), one<ROUND>(q[i].imag() * scale)};
        }
    }
}

}  // namespace pack16
