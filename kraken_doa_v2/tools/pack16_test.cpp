// pack16 (include/utils/pack16.hpp) against the plain conversion, bit for bit.
//   g++ -std=c++20 -O2 -fsanitize=address,undefined -Iinclude tools/pack16_test.cpp -o /tmp/p16 && /tmp/p16
//   -DBENCH -O3 -ffast-math -fno-finite-math-only -march=native: also times it against the loops it replaced
#include "utils/pack16.hpp"

#include <chrono>
#include <cstdio>
#include <random>
#include <vector>

using cf = std::complex<float>;
using c16 = std::complex<int16_t>;

int main() {
    std::mt19937 rng(5);
    std::normal_distribution<float> g(0, 1.7f);   // (x 8192: some past the limits)
    int bad = 0;
    for (int m = 2; m <= 8; m++)
        for (size_t n : {size_t(1), size_t(255), size_t(256), size_t(257), size_t(5000)}) {
            std::vector<std::vector<cf>> x(m, std::vector<cf>(n));
            const cf* q[8];
            for (int k = 0; k < m; k++) {
                for (size_t i = 0; i < n; i++) x[k][i] = {g(rng), i % 7 ? g(rng) : (static_cast<int>(rng() % 100) - 50 + 0.5f) / 8192.0f};   // (halves too)
                q[k] = x[k].data();
            }
            std::vector<c16> a(n * m), b(n * m);
            for (bool round : {false, true}) {
                auto one = [&](float v) {
                    v = std::clamp(v * 8192.0f, -32767.0f, 32767.0f);
                    return round ? static_cast<int16_t>(std::lrint(v)) : static_cast<int16_t>(v);
                };
                for (size_t i = 0; i < n; i++)
                    for (int k = 0; k < m; k++) a[i * m + k] = {one(x[k][i].real()), one(x[k][i].imag())};
                if (round) pack16::pack<true>(q, m, n, 8192.0f, b.data());
                else pack16::pack<false>(q, m, n, 8192.0f, b.data());
                bad += a != b;
            }
        }
    std::printf("%s: 2-8 antennas, 1-5000 samples, rounded and cut: the same as one by one\n", bad ? "FAIL" : "ok");
#ifdef BENCH
    const size_t n = 16384;
    const int m = 5;
    std::vector<std::vector<cf>> x(m, std::vector<cf>(n));
    const cf* q[8];
    for (int k = 0; k < m; k++) { for (cf& v : x[k]) v = {g(rng) / 10, g(rng) / 10}; q[k] = x[k].data(); }
    std::vector<c16> o(n * m), cp;
    double t[4] = {1e9, 1e9, 1e9, 1e9};
    for (int r = 0; r < 400; r++)
        for (int w = 0; w < 4; w++) {
            const auto t0 = std::chrono::steady_clock::now();
            if (w == 0) {
                auto s16 = [](float v) { return static_cast<int16_t>(std::clamp(v, -32767.0f, 32767.0f)); };
                for (int k = 0; k < m; k++)
                    for (size_t i = 0; i < n; i++) o[i * m + k] = {s16(q[k][i].real() * 8192.0f), s16(q[k][i].imag() * 8192.0f)};
                cp.assign(o.begin(), o.end());
            } else if (w == 1) {
                pack16::pack<false>(q, m, n, 8192.0f, o.data());
            } else if (w == 2) {
                auto s16 = [](float v) { return static_cast<int16_t>(std::lrint(std::clamp(v * 8192.0f, -32767.0f, 32767.0f))); };
                for (size_t i = 0; i < n; i++)
                    for (int k = 0; k < m; k++) o[i * m + k] = {s16(q[k][i].real()), s16(q[k][i].imag())};
            } else {
                pack16::pack<true>(q, m, n, 8192.0f, o.data());
            }
            t[w] = std::min(t[w], std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1e6);
        }
    std::printf("  a packet of five antennas: for the decoder %.0f -> %.0f us, for the bearings %.0f -> %.0f us\n", t[0], t[1], t[2], t[3]);
#endif
    return bad != 0;
}
