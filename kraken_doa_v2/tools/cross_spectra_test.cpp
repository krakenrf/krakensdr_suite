// CrossSpectra (include/signal_processing/cross_spectra.hpp) against the plain sums.
//   g++ -std=c++20 -O2 -fsanitize=address,undefined -Iinclude tools/cross_spectra_test.cpp -o /tmp/xs && /tmp/xs
//   -DBENCH -O3 -ffast-math -fno-finite-math-only -march=native: also times it against the whole rows it replaced
#include "signal_processing/cross_spectra.hpp"

#include <chrono>
#include <complex>
#include <cstdio>
#include <random>

using cf = std::complex<float>;

// the loops before 2026-12-25: whole rows of nb bins, 512 bins at a time
struct Rows {
    int nb, M;
    std::vector<float> re, im, rows, pow;
    Rows(int n, int m) : nb(n), M(m), re(size_t(n) * m), im(size_t(n) * m), rows(size_t(n) * m * m), pow(n) {}
    void load(int a, const float (*f)[2]) {
        const int half = nb / 2;
        float *r = re.data() + size_t(a) * nb, *i = im.data() + size_t(a) * nb;
        for (int k = 0; k < half; k++) { r[k] = f[k + half][0]; i[k] = f[k + half][1]; }
        for (int k = 0; k < half; k++) { r[k + half] = f[k][0]; i[k + half] = f[k][1]; }
    }
    void add(float fw) {
        constexpr int CH = 512;
        float sc[CH];
        for (int k0 = 0; k0 < nb; k0 += CH) {
            const int n = std::min(CH, nb - k0);
            for (int k = 0; k < n; k++) sc[k] = 0.0f;
            for (int a = 0; a < M; a++) {
                const float *ra = re.data() + size_t(a) * nb + k0, *ia = im.data() + size_t(a) * nb + k0;
                for (int k = 0; k < n; k++) sc[k] += ra[k] * ra[k] + ia[k] * ia[k];
            }
            float* pw = pow.data() + k0;
            for (int k = 0; k < n; k++) { pw[k] += fw * sc[k]; sc[k] = sc[k] > 0.0f ? std::sqrt(fw / sc[k]) : 0.0f; }
            for (int a = 0; a < M; a++) {
                float *ra = re.data() + size_t(a) * nb + k0, *ia = im.data() + size_t(a) * nb + k0;
                for (int k = 0; k < n; k++) { ra[k] *= sc[k]; ia[k] *= sc[k]; }
            }
            int row = M;
            for (int a = 0; a < M; a++) {
                const float *ra = re.data() + size_t(a) * nb + k0, *ia = im.data() + size_t(a) * nb + k0;
                float* p = rows.data() + size_t(a) * nb + k0;
                for (int k = 0; k < n; k++) p[k] += ra[k] * ra[k] + ia[k] * ia[k];
                for (int b = a + 1; b < M; b++, row += 2) {
                    const float *rb = re.data() + size_t(b) * nb + k0, *ib = im.data() + size_t(b) * nb + k0;
                    float *cr = rows.data() + size_t(row) * nb + k0, *ci = rows.data() + size_t(row + 1) * nb + k0;
                    for (int k = 0; k < n; k++) { cr[k] += ra[k] * rb[k] + ia[k] * ib[k]; ci[k] += ia[k] * rb[k] - ra[k] * ib[k]; }
                }
            }
        }
    }
};

int main() {
    std::mt19937 rng(3);
    std::normal_distribution<float> g;
    int bad = 0;
    double worst = 0;
    for (int M : {2, 3, 5, 8})
        for (int nb : {1024, 4096, 1000, 130}) {   // (the last two: no whole number of chunks)
            CrossSpectra x;
            x.setup(nb, M);
            Rows o(nb, M);
            std::vector<float> f(size_t(nb) * 2);
            for (int blk = 0; blk < 9; blk++) {
                for (int a = 0; a < M; a++) {
                    for (float& v : f) v = g(rng) * (a + 1);
                    if (blk == 4) std::fill(f.begin(), f.begin() + 40, 0.0f);   // bins without anything
                    x.load(a, reinterpret_cast<const float(*)[2]>(f.data()));
                    o.load(a, reinterpret_cast<const float(*)[2]>(f.data()));
                }
                x.add(1.0f + 0.3f * blk);
                o.add(1.0f + 0.3f * blk);
                if (blk == 5) {
                    x.scale(0.5f);
                    for (float& v : o.rows) v *= 0.5f;
                    for (float& v : o.pow) v *= 0.5f;
                }
            }
            std::vector<float> r, p;
            x.rows(r);
            x.power(p);
            bad += r.size() != o.rows.size() || p.size() != o.pow.size();
            for (size_t i = 0; i < r.size() && !bad; i++) worst = std::max(worst, double(std::abs(r[i] - o.rows[i])));
            for (size_t i = 0; i < p.size() && !bad; i++) worst = std::max(worst, double(std::abs(p[i] - o.pow[i]) / (1 + o.pow[i])));
            x.clear();
            x.rows(r);
            for (float v : r) bad += v != 0;
        }
    bad += !(worst < 1e-4);
    std::printf("%s: 2-8 antennas, 130-4096 bins: the same sums (largest difference %.1e)\n", bad ? "FAIL" : "ok", worst);
#ifdef BENCH
    for (int nb : {1024, 2048, 4096, 8192}) {
        const int M = 5, reps = 40000000 / nb / 8;
        CrossSpectra x;
        x.setup(nb, M);
        Rows o(nb, M);
        std::vector<float> f(size_t(nb) * 2);
        for (float& v : f) v = g(rng);
        const auto* F = reinterpret_cast<const float(*)[2]>(f.data());
        std::vector<float> other(1 << 21);   // 8 MB walked between blocks: what the other threads do to the caches
        volatile float sink = 0;
        double t[2] = {1e9, 1e9};
        for (int turn = 0; turn < 6; turn++) {
            const int n = std::min(reps / 6, 200);
            double sum = 0;
            for (int i = 0; i < n; i++) {
                float z = 0;
                for (size_t j = 0; j < other.size(); j += 16) z += other[j]++;
                sink = sink + z;
                const auto t0 = std::chrono::steady_clock::now();
                if (turn & 1) { for (int a = 0; a < M; a++) x.load(a, F); x.add(1.0f); }
                else { for (int a = 0; a < M; a++) o.load(a, F); o.add(1.0f); }
                sum += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            }
            t[turn & 1] = std::min(t[turn & 1], sum / n * 1e6);
        }
        std::printf("  %5d bins: whole rows %.1f us a block, chunks %.1f us (%.2f x)\n", nb, t[0], t[1], t[0] / t[1]);
    }
#endif
    return bad != 0;
}
