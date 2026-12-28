// The decoder engine's AFC mixer (include/digital/afc_mixer.hpp) against a
// double-precision reference and against one std::polar per sample (what it
// replaced): max |error| on unit samples over 2^20 samples per case, fed in
// blocks of odd lengths (the phase has to carry on over every block edge),
// then the cost per sample. Exit code 1 = an error above the limit.
// Build (from kraken_doa_v2; kraken_doa's own flags), a few seconds to run:
//   g++ -std=c++20 -O3 -ffast-math -fno-finite-math-only -march=native -Iinclude
//       tools/afc_mixer_test.cpp -o /tmp/afc_mixer_test && /tmp/afc_mixer_test
#include "digital/afc_mixer.hpp"

#include <cstdio>
#include <ctime>
#include <vector>

using cf = std::complex<float>;

static void per_sample(const cf* x, size_t n, double w, double& phase, cf* out) {
    for (size_t i = 0; i < n; i++) {
        out[i] = x[i] * std::polar(1.0f, static_cast<float>(phase));
        phase += w;
    }
    phase = std::remainder(phase, 2.0 * M_PI);
}

static double cpu_s() {
    timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) + 1e-9 * static_cast<double>(t.tv_nsec);
}

using Mixer = void (*)(const cf*, size_t, double, double&, cf*);

// ns per sample, the best of the repeats (a loaded machine only adds time)
static double cost(Mixer m, const std::vector<cf>& x, size_t block) {
    std::vector<cf> out(block);
    double best = 1e9, phase = 0;
    for (int rep = 0; rep < 15; rep++) {
        size_t done = 0;
        const double t0 = cpu_s();
        for (; done < 400000; done += block) m(x.data(), block, 1e-3, phase, out.data());
        best = std::min(best, (cpu_s() - t0) / static_cast<double>(done));
    }
    return best * 1e9;
}

int main() {
    constexpr size_t N = 1 << 20;
    constexpr double LIMIT = 5e-7;   // ~4 float roundings of a unit sample
    std::vector<cf> x(N), out(N);
    for (size_t i = 0; i < N; i++) x[i] = std::polar(1.0f, static_cast<float>(std::remainder(0.7 * static_cast<double>(i), 2 * M_PI)));
    bool ok = true;
    const size_t fixed[] = {1, 7, 63, 64, 65, 480, 16384, 24000};
    printf("   rate Hz    AFC Hz  blocks    max error   (one polar per sample)\n");
    for (const double rate : {12500.0, 48000.0, 2.4e6})
        for (const double hz : {0.5, -37.3, 1500.0, -3000.0})
            for (const size_t b : fixed) {
                const double w = -2 * M_PI * hz / rate;
                double err[2] = {0, 0};
                const Mixer mixers[2] = {dig::afc_mix, per_sample};
                for (int m = 0; m < 2; m++) {
                    double phase = 0;
                    size_t bl = b;
                    for (size_t p = 0; p < N; p += bl) {
                        bl = std::min(b, N - p);
                        mixers[m](x.data() + p, bl, w, phase, out.data() + p);
                    }
                    for (size_t i = 0; i < N; i++) {
                        const std::complex<double> ref =
                            std::complex<double>(x[i]) * std::polar(1.0, std::remainder(w * static_cast<double>(i), 2 * M_PI));
                        err[m] = std::max(err[m], std::abs(std::complex<double>(out[i]) - ref));
                    }
                }
                const bool good = err[0] <= LIMIT;
                ok = ok && good;
                if (!good || b == 1 || b == 24000)
                    printf("%10.0f %9.1f  %6zu    %.2e   %.2e%s\n", rate, hz, b, err[0], err[1], good ? "" : "   FAIL");
            }
    printf("\n   block   ns/sample   (one polar per sample)\n");
    for (const size_t b : {16, 85, 480, 2048, 16384, 24000}) {
        const double a = cost(dig::afc_mix, x, b), c = cost(per_sample, x, b);
        printf("  %6zu   %9.2f   %.2f   = %.1f x; %.2f %% -> %.2f %% of a core at 2.4 MS/s\n", b, a, c, c / a, c * 0.24, a * 0.24);
    }
    printf("%s\n", ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
