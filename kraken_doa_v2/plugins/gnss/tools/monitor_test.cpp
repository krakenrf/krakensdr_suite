// The band monitor's one-antenna rules against random inputs from the envelope of real input
// (README *Jamming detection*, "One antenna"; the thresholds' test - its mutants: plugin-gnss.md).
// Build from kraken_doa_v2/plugins (pffft is C):
//   gcc -O2 -c ../external/pffft/pffft.c ../external/pffft/pffft_common.c
//   g++ -std=c++20 -O2 -Isdk -Ilib -Ignss -I../external/pffft -o monitor_test gnss/tools/monitor_test.cpp \
//       gnss/monitor.cpp gnss/signals.cpp pffft.o pffft_common.o
//   ./monitor_test [cases]      (24 cases: ~90 s)
//  quiet:  receiver noise, ADC 0.6..20 LSB rms (8-bit quantized), plus the real skies' power
//          disturbances: bursts of 0.1..10 ms at +3..+12 dB (Poisson, 0..30 / s), long ones of
//          50..200 ms at +1..+4 dB (0..1 / s: the 8091 capture's one at 14.25 s moved the median
//          power +1.7 dB in a single evaluation) and a slow wander of 0..1 dB (0.5..20 Hz). Its
//          windows' median power over the floor: p50 0.0 dB, p90 0.26, p99 2.2, max 3.6 - the roof
//          Pi's captures': tap 0.22 / 0.59 / 1.31 / 2.42, 8091 CH0 0.13 / 0.28 / 0.61 / 1.73.
//          Must give NO interference event.
//  jammer: the same quiet input + from 2 s a noise / chirp (the generator's: a 4..20 MHz sweep in
//          5..30 us through the band's window) / pulsed (50 kHz carrier, 10..30 % duty at 5..40 kHz)
//          jammer at J/N -4..+3 dB. Must give an event within 2 s of its start (the before code
//          reported every kind from -4 dB on the generator's scenes; H2: no later than before + 2 s).
// output: one line per failure, then "PASS n" / "FAIL k of n"
#include "monitor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using cf = std::complex<float>;

int main(int argc, char** argv) {
    const int cases = argc > 1 ? atoi(argv[1]) : 40;
    std::mt19937_64 rng(12345);
    auto U = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    std::normal_distribution<double> nd(0, 1);
    const double FS = 2.4e6;
    int fails = 0;
    for (int c = 0; c < cases; c++) {
        const bool jam = c % 2 == 1;
        const int kind = (c / 2) % 3;   // noise, chirp, pulse
        const double lsb = std::exp(U(std::log(0.6), std::log(20.0)));   // noise rms per component, LSB
        const double brate = U(0, 30), bdb_lo = 3, bdb_hi = 12, wander_db = U(0, 1), wander_hz = U(0.5, 20);
        const double lrate = U(0, 1);
        const double jn = U(-4, 3);
        const double sweep_us = U(5, 30), sweep_w = U(4e6, 20e6), prf = U(5e3, 40e3), duty = U(0.1, 0.3);
        auto chirp_w = [](double f) {
            const double af = std::fabs(f);
            if (af < 1.0e6) return 1.0;
            if (af > 1.25e6) return 0.0;
            return 0.5 + 0.5 * std::cos(M_PI * (af - 1.0e6) / 0.25e6);
        };
        double chirp_ms = 0;
        for (int i = 0; i < 1000; i++) chirp_ms += std::pow(chirp_w(-sweep_w / 2 + sweep_w * (i + 0.5) / 1000), 2) / 1000;
        gnss::Monitor mon;
        mon.set_rf(1575.42e6);
        const double secs = 6;
        const size_t blk = 24000;
        std::vector<cf> x(blk);
        double burst_left = 0, burst_g = 1, ph = 0, long_left = 0, long_g = 1;
        double t = 0;
        uint64_t abs = 0;
        std::string first;
        double first_t = -1;
        const double sig = lsb / 127.5;   // the input's +-1 scale
        for (size_t b = 0; b < static_cast<size_t>(secs * FS / blk); b++) {
            for (size_t i = 0; i < blk; i++) {
                const double tt = t + i / FS;
                if (burst_left <= 0 && U(0, 1) < brate / FS) {
                    burst_left = U(1e-4, 1e-2) * FS;
                    burst_g = std::pow(10, U(bdb_lo, bdb_hi) / 20);
                }
                double g = 1;
                if (long_left <= 0 && U(0, 1) < lrate / FS) {
                    long_left = U(0.05, 0.2) * FS;
                    long_g = std::pow(10, U(1, 4) / 20);
                }
                if (long_left > 0) {
                    g = long_g;
                    long_left--;
                }
                if (burst_left > 0) {
                    g *= burst_g;
                    burst_left--;
                }
                g *= std::pow(10, wander_db / 20 * std::sin(2 * M_PI * wander_hz * tt));
                double re = sig * g * nd(rng), im = sig * g * nd(rng);
                if (jam && tt >= 2) {
                    const double a = sig * std::pow(10, jn / 20);
                    if (kind == 0) {
                        re += a * nd(rng);
                        im += a * nd(rng);
                    } else if (kind == 1) {
                        const double T = sweep_us * 1e-6, f = -sweep_w / 2 + sweep_w * std::fmod(tt, T) / T;
                        ph += 2 * M_PI * f / FS;
                        const double w = std::sqrt(2.0 / chirp_ms) * chirp_w(f);
                        re += a * w * std::cos(ph);
                        im += a * w * std::sin(ph);
                    } else {
                        const bool on = std::fmod(tt * prf, 1.0) < duty;
                        ph += 2 * M_PI * 50e3 / FS;
                        if (on) {
                            re += a * std::sqrt(2.0 / duty) * std::cos(ph);
                            im += a * std::sqrt(2.0 / duty) * std::sin(ph);
                        }
                    }
                }
                // 8-bit quantized
                auto q = [](double v) { return static_cast<float>((std::floor(std::clamp(v * 127.5 + 128.0, 0.0, 255.0)) - 127.5) / 127.5); };
                x[i] = cf(q(re), q(im));
            }
            const cf* xs[1] = {x.data()};
            mon.feed(xs, 1, blk, false, t, abs);
            for (const auto& e : mon.events)
                if (first.empty() && (e.find("Interference in") != std::string::npos || e.find("JAMMING") != std::string::npos)) {
                    first = e;
                    first_t = t;
                }
            mon.events.clear();
            t += blk / FS;
            abs += blk;
        }
        const char* kn[] = {"noise", "chirp", "pulse"};
        if (!jam && !first.empty()) {
            printf("case %d quiet (lsb %.1f, bursts %.0f/s, wander %.1f dB): event at %.2f s: %s\n", c, lsb, brate, wander_db, first_t, first.c_str());
            fails++;
        } else if (jam && (first.empty() || first_t > 4.0 || first_t < 1.9)) {
            printf("case %d %s J/N %+.1f (lsb %.1f, bursts %.0f/s): %s at %.2f s\n", c, kn[kind], jn, lsb, brate, first.empty() ? "no event" : first.c_str(), first_t);
            fails++;
        }
    }
    if (fails) printf("FAIL %d of %d\n", fails, cases);
    else printf("PASS %d\n", cases);
    return fails ? 1 : 0;
}
