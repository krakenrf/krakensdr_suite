// The band monitor's one-antenna rules against random inputs from the envelope of real input
// (README *Jamming detection*, "One antenna"; the thresholds' test - its mutants: plugin-gnss.md).
// Build from kraken_doa_v2/plugins (pffft is C):
//   gcc -O2 -c ../external/pffft/pffft.c ../external/pffft/pffft_common.c
//   g++ -std=c++20 -O2 -Isdk -Ilib -Ignss -I../external/pffft -o monitor_test gnss/tools/monitor_test.cpp \
//       gnss/monitor.cpp gnss/signals.cpp pffft.o pffft_common.o
//   ./monitor_test [cases] [shape cases]      (24 + 0 cases: ~90 s; 72 + 48: ~8 min)
//  quiet:  receiver noise, ADC 0.6..20 LSB rms (8-bit quantized), plus the real skies' power
//          disturbances: bursts of 0.1..10 ms at +3..+12 dB (Poisson, 0..30 / s), long ones of
//          50..200 ms at +1..+4 dB (0..1 / s: the 8091 capture's one at 14.25 s moved the median
//          power +1.7 dB in a single evaluation), swells of 0.25..1.5 s at +1..+4.5 dB (0..0.25 / s, 1 s
//          apart at least: the 20-minute tap capture's ran up to 1.5 s, up to +4.5 dB) and a slow
//          wander of 0..1 dB (0.5..20 Hz). Its
//          windows' median power over the floor: p90 2.1 dB, p99 4.2, max 4.5 - the roof Pi's
//          captures' p90 / p99 / max: tap 0.59 / 1.31 / 2.42, 8091 CH0 0.28 / 0.61 / 1.73, the
//          20-minute tap capture max 4.54.
//          Must give NO interference event.
//  jammer: the same quiet input + from 2 s a noise / chirp (the generator's: a 4..20 MHz sweep in
//          5..30 us through the band's window) / pulsed (50 kHz carrier, 10..30 % duty at 5..40 kHz)
//          jammer at J/N -4..+3 dB (a chirp -5.5..+3: at its low end ENV_LINE 400 names it noise).
//          Must give an event within 3 s of its start (the before code
//          reported every kind from -4 dB, 1 s after its start, on the generator's scenes; H2: no
//          later than before + 2 s), named for its kind (a chirp "swept (chirp)", pulses "pulsed"
//          or a sweep, noise "wideband noise" / "in-band signal"). 8 s a case.
//  weak:   the same quiet input + from 2 s a chirp / pulsed jammer at J/N -14..-10 dB: NO event
//          (its envelope line is there, but nothing over the floor gives a J/N to report: the
//          old code's "swept (chirp), J/N -99.0 dB"; the before code reported these kinds from
//          -4 dB).
// shape cases (a power step the C/N0 check sees, GAIN_SHAPE): the same quiet input, 8 tracked
// signals' C/N0 fed as the decoder does (sky(), every 0.25 s, 38..48 dB-Hz +-0.3), from 4 s:
//  gain:   every sample x +4..+15 dB (the floor at 0.6..10 LSB rms after it), the C/N0 unchanged:
//          NO interference event, its "gain changed" event.
//  shaped: a jammer at J/N +4..+12 dB whose C/N0 cost reads as a gain's - every signal's unchanged
//          but one's (-10..-25 dB: a pulsed jammer's uneven cost; the median says "the gain"): in
//          turn pulsed (as above), a chirp, band-limited noise (a moving average of 3..12 samples:
//          200..800 kHz wide, anywhere in the band) and noise bursts at random, without a period
//          (5..30 us each, duty 10..30 %: the 100 us blocks' median rises - longer, rarer bursts are
//          the real skies' kind, below every kind's threshold). Must give an interference event
//          within 3 s (random bursts: if a kind is named at all - aperiodic bursts have none of
//          their own; 15 of 16 were shown, the 16th clipped at 19 LSB under a swell), never
//          relearn. (The bursts' floor at 0..5 / s under them: on the harness' 0..30 / s the
//          windows' kurtosis scatters as much as such a jammer moves it - the gain can't be told
//          from it there: README *Limits*.)
//          (Shaped like noise - wideband noise with the C/N0 unchanged - it can't be told from the
//          gain: README *Limits*.)
// rise cases (CN0_RISE_DB: the C/N0 check is two-sided), 8 signals as above, in turn:
//  rise:      noise added at J/N -3..+6 dB (a spoofer's sum of PRNs: the band B +1.8..+7 dB, shaped like
//             the gain's) with every signal's C/N0 up max(3, B) + 0.5..5 dB, in turn at once and in a
//             ramp over 4..8 s (the power and the dB lift linear): never "gain changed", Monitor::rise
//             on within 4 s of the ramp's end and still on at the end (the floor kept). A ramp over up
//             to 20 s can be learned as the gain before the signals' rise outgrows the band's since the
//             run's start (a 20 s one: at 29 s, C/N0 +2.0 against the band +3.1) - README *Limits*;
//  gain up:   in turn a gain step of +1.6..+15 dB with every signal's C/N0 up 0..min(2, 0.7 x the
//             step) dB; +3.5..+15 dB with the C/N0 up 2.1..min(3, 0.7 x the step) (over CN0_RISE_DB,
//             under the band's step: a real one raised it +1.4 - less of the tuner's own noise; a large
//             one from there up to ~+2.5): learned as the gain ("gain changed" over 3 dB, its text never
//             a negative "down"; under it silently), the step not shown as interference, no rise; and
//             the band up 0.5..1 dB with the C/N0 up more, from max(1, the band) + 0.05 to 1.9 dB (a step of
//             +1.5..+2.9 dB with the receiver's own noise 1.5..4 x the antenna's; CN0_RISE_DB's floor,
//             the real logs' +0.67 at most): no rise, either verdict on the step;
//  dip:       a gain step of +4..+15 dB after every signal dipped 10..30 dB for 1..2 s (the decoder
//             stalled) and came back, in turn 3.2..4.2 s before the step (the gain check's 3 s reference
//             clear of it: the gain) and 0.5..1.5 s before (in that reference: the step reads as the
//             dip's loss - interference, or the gain - as before 2026-12-16; the base monitor gives the
//             same): no rise either way (the rise's reference is the larger of the mean and the median);
//  gain rise: a gain step of +4..+15 dB with every signal's C/N0 up more than it (+0.5..5 dB more):
//             C/N0 up more than the band is never the gain - as "rise".
//  the step at 16 s (the reference's RISE_REF_S of levels), 44 s a case (the slow check: 20 s).
// antenna cases (ANT_*: the antenna gone and back - the roof Pi's CH0 bias tee off for 30 s), in turn:
// the tuner's own noise at 0.6..3 LSB, the antenna's +5..+10 dB over it - the roof's: short pulses at
// random (5000..15000 / s, 2..8 us, +5..+7 dB: its kurtosis ~2.6 against the tuner's Gaussian 2.0, as
// the roof Pi's 20-minute L1 tap reads 2.6-2.8; rarer, stronger ones scatter the windows' kurtosis
// past the shape gate's own limit, README *Limits*), bursts 0..5 / s, a wander - 16 signals at
// 38..48 dB-Hz; at 16 s the antenna's
// noise goes and the signals are lost one by one within 0.5..3 s; 10..40 s later it is back:
//  back:      the signals return at their levels (+-0.7 dB, each moved -1..+1 dB): 3 within 1..2 s,
//             the rest within 5..20 s (the Pi: 3 at 1 s, 10 at 17 s): NO interference event, the
//             "antenna's signal came back" line by ANT_BACK_S;
//  jammer:    with it noise at J/N +2..+10 dB over the antenna's floor: the signals back down by what
//             it costs (those left over 28 dB-Hz): an interference event within ANT_BACK_S + 1 s of
//             the return, no "came back" line;
//  nothing:   the antenna back, no signal returns: shown within BLIND_S + 1 s (60: the searches' time -
//             a jammer on while the antenna was dead can't be told from it);
//  pulsed:    with it a pulsed jammer at J/N +4..+10 dB costing every signal nothing but one (-10..-25):
//             interference (the shape against the antenna's before), no "came back" line;
//  gain:      instead of the antenna, the receiver's gain down 5..10 dB with the signals kept, then back
//             up: no antenna line (the gain check's case: the "gain changed" line, no interference);
// and the antenna APPEARING (BLIND_*: noise can't bring satellites):
//  slow back: as back, but the signals return late - 3 at 12..30 s, the rest 20..45 s (the receiver
//             searching again); every 11th case from 11 off 300 / 1800 s (its blocks 10x their samples'
//             time), the levels 0..6 dB lower and half the satellites others: the antenna line by
//             BLIND_S + 1 s, no interference;
//  first use: no antenna from the start (the tuner's noise only, no signal) for 15..60 s, then the
//             antenna; the signals appear as a cold search finds them - 3 at 5..25 s, the rest 20..50 s:
//             the antenna line by BLIND_S + 1 s, no interference;
//  blind jammer: the antenna all along with no signal (indoors), a noise jammer at J/N +2..+10 dB:
//             shown within BLIND_S + 1 s;
//  jammer + antenna: first use with a noise jammer at J/N 0..+12 coming with the antenna (the signals
//             down by its cost, those over 28 dB-Hz): learned with the antenna when the third strongest
//             is >= 41.5 dB-Hz, shown when it is <= 38.5 (BLIND_CN0 40 between);
//  blind spoofer: the antenna all along with no signal, then 8..16 PRNs whose power is the step (noise at
//             J/N -3..+6, each C/N0 FS j / (K (1 + j))), 3 found within 1..2 s, the rest 2..6 s: shown
//             within ANT_BACK_S + 1 s (the step is signal: BLIND_SIG_DB), no antenna line;
//  cold jammer: the antenna all along, a noise jammer at J/N 0..+4 at 3..6 s before any signal is found
//             (they appear 1..8 s after it, down by its cost): shown 1.9..5 s after (BLIND_PRE_S: a cold
//             start's searches haven't had their time).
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

static int shape_cases(int cases);
static int rise_cases(int cases);
static int ant_cases(int cases);
static std::string fmt3(const char* f, double v) {
    char b[64];
    snprintf(b, sizeof b, f, v);
    return b;
}

int main(int argc, char** argv) {
    const int cases = argc > 1 ? atoi(argv[1]) : 40;
    const int scases = argc > 2 ? atoi(argv[2]) : 0;
    const int rcases = argc > 3 ? atoi(argv[3]) : 0;
    const int acases = argc > 4 ? atoi(argv[4]) : 0;
    std::mt19937_64 rng(12345);
    auto U = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    std::normal_distribution<double> nd(0, 1);
    const double FS = 2.4e6;
    int fails = 0;
    for (int c = 0; c < cases; c++) {
        // case c % 3: 0 quiet, 1 a jammer (noise / chirp / pulsed in turn), 2 a WEAK chirp / pulsed one
        const bool weak = c % 3 == 2, jam = c % 3 != 0;
        const int kind = weak ? 1 + (c / 3) % 2 : (c / 3) % 3;   // noise, chirp, pulse
        const double lsb = std::exp(U(std::log(0.6), std::log(20.0)));   // noise rms per component, LSB
        const double brate = U(0, 30), bdb_lo = 3, bdb_hi = 12, wander_db = U(0, 1), wander_hz = U(0.5, 20);
        const double lrate = U(0, 1);
        const double srate = U(0, 0.25);   // swells (the 20-minute capture's)
        const double jn = weak ? U(-14, -10) : kind == 1 ? U(-5.5, 3) : U(-4, 3);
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
        const double secs = 8;
        const size_t blk = 24000;
        std::vector<cf> x(blk);
        double burst_left = 0, burst_g = 1, ph = 0, long_left = 0, long_g = 1, swell_left = 0, swell_g = 1, swell_rest = 0;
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
                if (swell_left <= 0 && swell_rest <= 0 && U(0, 1) < srate / FS) {
                    swell_left = U(0.25, 1.5) * FS;
                    swell_g = std::pow(10, U(1, 4.5) / 20);
                    swell_rest = swell_left + FS;   // (1 s before the next)
                }
                if (swell_rest > 0) swell_rest--;
                if (swell_left > 0) {
                    g *= swell_g;
                    swell_left--;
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
        // (the kind the event names: a chirp is a sweep, pulses pulses or a sweep, noise noise / in-band)
        const bool named = kind == 0 ? first.find("wideband noise") != std::string::npos || first.find("in-band") != std::string::npos
                         : kind == 1 ? first.find("swept") != std::string::npos
                                     : first.find("pulsed") != std::string::npos || first.find("swept") != std::string::npos;
        if (weak && !first.empty()) {
            printf("case %d weak %s J/N %+.1f (lsb %.1f): event at %.2f s: %s\n", c, kind == 1 ? "chirp" : "pulse", jn, lsb, first_t, first.c_str());
            fails++;
        } else if (!jam && !first.empty()) {
            printf("case %d quiet (lsb %.1f, bursts %.0f/s, wander %.1f dB): event at %.2f s: %s\n", c, lsb, brate, wander_db, first_t, first.c_str());
            fails++;
        } else if (jam && !weak && (first.empty() || first_t > 5.0 || first_t < 1.9 || !named)) {
            printf("case %d %s J/N %+.1f (lsb %.1f, bursts %.0f/s): %s at %.2f s\n", c, kn[kind], jn, lsb, brate, first.empty() ? "no event" : first.c_str(), first_t);
            fails++;
        }
    }
    fails += shape_cases(scases);
    fails += rise_cases(rcases);
    fails += ant_cases(acases);
    if (fails) printf("FAIL %d of %d\n", fails, cases + scases + rcases + acases);
    else printf("PASS %d\n", cases + scases + rcases + acases);
    return fails ? 1 : 0;
}

static int shape_cases(int cases) {
    std::mt19937_64 rng(67890);
    auto U = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    std::normal_distribution<double> nd(0, 1);
    const double FS = 2.4e6, T_ON = 4, secs = 10;
    int fails = 0;
    for (int c = 0; c < cases; c++) {
        // case c % 5: 0 a gain step; 1 pulsed, 2 a chirp, 3 band-limited noise, 4 random bursts
        const int kind = c % 5;
        const double gdb = U(4, 15), g_on = std::pow(10, gdb / 20);
        const double lsb = std::exp(U(std::log(0.6), std::log(kind == 0 ? 10.0 / g_on : 20.0)));
        // (bursts: the harness' 0..30 / s under a gain step; 0..5 / s under a burst jammer - a floor
        // three times burstier than the real skies' reads its kurtosis as noisily as the jammer's)
        const double brate = kind == 4 ? U(0, 5) : U(0, 30), wander_db = U(0, 1), wander_hz = U(0.5, 20), lrate = U(0, 1), srate = U(0, 0.25);
        const double jn = U(4, 12);
        const double sweep_us = U(5, 30), sweep_w = U(4e6, 20e6), prf = U(5e3, 40e3), duty = U(0.1, 0.3);
        const int ma = 3 + static_cast<int>(U(0, 10));   // band-limited noise: a moving average of ma samples
        const double f_bl = U(-1.0e6 + 0.5 * FS / ma, 1.0e6 - 0.5 * FS / ma);
        const double bduty = U(0.1, 0.3), bw_s = U(5e-6, 30e-6);   // random bursts
        const double brst_rate = bduty / bw_s;
        auto chirp_w = [](double f) {
            const double af = std::fabs(f);
            if (af < 1.0e6) return 1.0;
            if (af > 1.25e6) return 0.0;
            return 0.5 + 0.5 * std::cos(M_PI * (af - 1.0e6) / 0.25e6);
        };
        double chirp_ms = 0;
        for (int i = 0; i < 1000; i++) chirp_ms += std::pow(chirp_w(-sweep_w / 2 + sweep_w * (i + 0.5) / 1000), 2) / 1000;
        std::vector<double> cn0(8);
        for (auto& v : cn0) v = U(38, 48);
        const int hit = static_cast<int>(U(0, 8));
        const double hit_db = U(10, 25);
        gnss::Monitor mon;
        mon.set_rf(1575.42e6);
        const size_t blk = 24000;
        std::vector<cf> x(blk);
        std::vector<std::complex<double>> mab(static_cast<size_t>(ma));
        std::complex<double> masum = 0;
        size_t mai = 0;
        double burst_left = 0, burst_g = 1, ph = 0, ph2 = 0, long_left = 0, long_g = 1, swell_left = 0, swell_g = 1, swell_rest = 0, rb_left = 0;
        double t = 0, sky_t = -1;
        uint64_t abs = 0;
        std::string first, gain_ev;
        double first_t = -1;
        const double sig = lsb / 127.5;
        for (size_t b = 0; b < static_cast<size_t>(secs * FS / blk); b++) {
            if (t - sky_t >= 0.25) {
                sky_t = t;
                std::vector<std::pair<int, double>> sk;
                for (int i = 0; i < 8; i++)
                    sk.push_back({i + 1, cn0[static_cast<size_t>(i)] + 0.3 * nd(rng) - (kind != 0 && i == hit && t >= T_ON + 0.25 ? hit_db : 0.0)});
                mon.sky(t, sk);
            }
            for (size_t i = 0; i < blk; i++) {
                const double tt = t + i / FS;
                if (burst_left <= 0 && U(0, 1) < brate / FS) {
                    burst_left = U(1e-4, 1e-2) * FS;
                    burst_g = std::pow(10, U(3, 12) / 20);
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
                if (swell_left <= 0 && swell_rest <= 0 && U(0, 1) < srate / FS) {
                    swell_left = U(0.25, 1.5) * FS;
                    swell_g = std::pow(10, U(1, 4.5) / 20);
                    swell_rest = swell_left + FS;
                }
                if (swell_rest > 0) swell_rest--;
                if (swell_left > 0) {
                    g *= swell_g;
                    swell_left--;
                }
                if (burst_left > 0) {
                    g *= burst_g;
                    burst_left--;
                }
                g *= std::pow(10, wander_db / 20 * std::sin(2 * M_PI * wander_hz * tt));
                double re = sig * g * nd(rng), im = sig * g * nd(rng);
                const bool on = tt >= T_ON;
                if (on && kind == 0) {
                    re *= g_on;
                    im *= g_on;
                } else if (on) {
                    const double a = sig * std::pow(10, jn / 20);
                    if (kind == 1) {
                        const bool p = std::fmod(tt * prf, 1.0) < duty;
                        ph += 2 * M_PI * 50e3 / FS;
                        if (p) {
                            re += a * std::sqrt(2.0 / duty) * std::cos(ph);
                            im += a * std::sqrt(2.0 / duty) * std::sin(ph);
                        }
                    } else if (kind == 2) {
                        const double T = sweep_us * 1e-6, f = -sweep_w / 2 + sweep_w * std::fmod(tt, T) / T;
                        ph += 2 * M_PI * f / FS;
                        const double w = std::sqrt(2.0 / chirp_ms) * chirp_w(f);
                        re += a * w * std::cos(ph);
                        im += a * w * std::sin(ph);
                    } else if (kind == 3) {
                        const std::complex<double> v(nd(rng), nd(rng));
                        masum += v - mab[mai];
                        mab[mai] = v;
                        mai = (mai + 1) % mab.size();
                        ph2 += 2 * M_PI * f_bl / FS;
                        const std::complex<double> y = masum * std::polar(a / std::sqrt(2.0 * ma), ph2);
                        re += y.real();
                        im += y.imag();
                    } else {
                        if (rb_left <= 0 && U(0, 1) < brst_rate / FS) rb_left = bw_s * FS;
                        if (rb_left > 0) {
                            re += a / std::sqrt(bduty) * nd(rng);
                            im += a / std::sqrt(bduty) * nd(rng);
                            rb_left--;
                        }
                    }
                }
                auto q = [](double v) { return static_cast<float>((std::floor(std::clamp(v * 127.5 + 128.0, 0.0, 255.0)) - 127.5) / 127.5); };
                x[i] = cf(q(re), q(im));
            }
            const cf* xs[1] = {x.data()};
            mon.feed(xs, 1, blk, false, t, abs);
            for (const auto& e : mon.events) {
                if (first.empty() && (e.find("Interference in") != std::string::npos || e.find("JAMMING") != std::string::npos)) {
                    first = e;
                    first_t = t;
                }
                if (gain_ev.empty() && e.find("gain changed") != std::string::npos) gain_ev = e;
            }
            mon.events.clear();
            t += blk / FS;
            abs += blk;
        }
        const char* kn[] = {"gain", "pulsed", "chirp", "band-limited noise", "random bursts"};
        if (kind == 0 && (!first.empty() || gain_ev.empty())) {
            printf("shape case %d gain %+.1f dB (lsb %.1f, bursts %.0f/s): %s at %.2f s\n", c, gdb, lsb, brate,
                   first.empty() ? "not relearned" : first.c_str(), first_t);
            fails++;
        } else if (kind != 0 && ((kind != 4 && (first.empty() || first_t > T_ON + 3)) || !gain_ev.empty())) {
            printf("shape case %d %s J/N %+.1f (lsb %.1f, bursts %.0f/s, ma %d, burst %.0f us %.0f %%): %s at %.2f s%s\n", c, kn[kind], jn, lsb, brate,
                   ma, bw_s * 1e6, bduty * 100, first.empty() ? "no event" : first.c_str(), first_t, gain_ev.empty() ? "" : " - relearned as the gain");
            fails++;
        }
    }
    return fails;
}

static int rise_cases(int cases) {
    std::mt19937_64 rng(24680);
    auto U = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    std::normal_distribution<double> nd(0, 1);
    const double FS = 2.4e6, T_ON = 16, secs = 44;
    int fails = 0;
    for (int c = 0; c < cases; c++) {
        // case c % 4: 0 a rise (noise added: more signal), 1 a gain step with the C/N0 up within CN0_RISE_DB,
        // 2 a dip, then the gain, 3 a gain step with the C/N0 up
        const int kind = c % 4;
        const bool rise = kind == 0 || kind == 3;
        const bool alt = (c / 4) % 2;   // (rise: a ramp; dip: 3.2..4.2 s before)
        const int gv = (c / 4) % 3;      // (gain up: the C/N0 up 0..2 dB / 2.1..3 dB / over the band's small step)
        const double gdb = kind == 1 ? (gv == 1 ? U(3.5, 15) : gv == 2 ? U(0.5, 1.0) : U(1.6, 15)) : U(4, 15), g_on = std::pow(10, gdb / 20);
        const double jn = U(-3, 6), band = kind == 0 ? 10 * std::log10(1 + std::pow(10, jn / 10)) : gdb;
        const double up = rise ? std::max(3.0, band) + U(0.5, 5)
                        : kind == 1 ? (gv == 1 ? U(2.1, std::min(3.0, 0.7 * gdb)) : gv == 2 ? U(std::max(1.0, gdb) + 0.05, 1.9) : U(0, std::min(2.0, 0.7 * gdb)))
                                    : U(0, 1);
        const double ramp = kind == 0 && alt ? U(4, 8) : 0.0;
        auto frac = [&](double tt) { return tt < T_ON ? 0.0 : ramp > 0 ? std::min(1.0, (tt - T_ON) / ramp) : 1.0; };
        const double dip_db = U(10, 30), dip_len = U(1, 2), dip_gap = U(0.5, 1.5) + (alt ? 2.7 : 0.0);
        const double lsb = std::exp(U(std::log(0.6), std::log(kind == 0 ? 20.0 : 10.0 / g_on)));
        const double brate = U(0, 30), wander_db = U(0, 1), wander_hz = U(0.5, 20);
        std::vector<double> cn0(8);
        for (auto& v : cn0) v = U(38, 48);
        gnss::Monitor mon;
        mon.set_rf(1575.42e6);
        const size_t blk = 24000;
        std::vector<cf> x(blk);
        double burst_left = 0, burst_g = 1, t = 0, sky_t = -1;
        uint64_t abs = 0;
        std::string first, gain_ev;
        double first_t = -1, rise_t = -1;
        const double sig = lsb / 127.5;
        for (size_t b = 0; b < static_cast<size_t>(secs * FS / blk); b++) {
            if (t - sky_t >= 0.25) {
                sky_t = t;
                const bool dip = kind == 2 && t >= T_ON - dip_gap - dip_len && t < T_ON - dip_gap;
                const double lift = ramp > 0 ? up * frac(t) : t >= T_ON + 0.25 ? up : 0.0;
                std::vector<std::pair<int, double>> sk;
                for (int i = 0; i < 8; i++) sk.push_back({i + 1, cn0[static_cast<size_t>(i)] + 0.3 * nd(rng) + lift - (dip ? dip_db : 0.0)});
                mon.sky(t, sk);
            }
            for (size_t i = 0; i < blk; i++) {
                const double tt = t + i / FS;
                if (burst_left <= 0 && U(0, 1) < brate / FS) {
                    burst_left = U(1e-4, 1e-2) * FS;
                    burst_g = std::pow(10, U(3, 12) / 20);
                }
                double g = burst_left > 0 ? burst_g : 1.0;
                if (burst_left > 0) burst_left--;
                g *= std::pow(10, wander_db / 20 * std::sin(2 * M_PI * wander_hz * tt));
                double re = sig * g * nd(rng), im = sig * g * nd(rng);
                if (tt >= T_ON && kind != 0) {   // (a gain step: 1, 2, 3)
                    re *= g_on;
                    im *= g_on;
                } else if (tt >= T_ON) {
                    const double a = sig * std::sqrt(frac(tt) * std::pow(10, jn / 10));
                    re += a * nd(rng);
                    im += a * nd(rng);
                }
                auto q = [](double v) { return static_cast<float>((std::floor(std::clamp(v * 127.5 + 128.0, 0.0, 255.0)) - 127.5) / 127.5); };
                x[i] = cf(q(re), q(im));
            }
            const cf* xs[1] = {x.data()};
            mon.feed(xs, 1, blk, false, t, abs);
            for (const auto& e : mon.events) {
                // (the step's own: the harness' floor makes a rare event of its own over 30 s)
                if (first.empty() && t < T_ON + 5 && (e.find("Interference in") != std::string::npos || e.find("JAMMING") != std::string::npos)) {
                    first = e;
                    first_t = t;
                }
                if (gain_ev.empty() && e.find("gain changed") != std::string::npos) gain_ev = e;
            }
            mon.events.clear();
            if (rise_t < 0 && mon.rise().on) rise_t = t;
            t += blk / FS;
            abs += blk;
        }
        const char* kn[] = {"rise", "gain up", "dip", "gain rise"};
        bool bad = false;
        if (rise) bad = !gain_ev.empty() || rise_t < 0 || rise_t > T_ON + ramp + 4 || !mon.rise().on;
        else if ((kind == 2 && !alt) || (kind == 1 && gv == 2)) bad = rise_t >= 0 || gain_ev.find("down only -") != std::string::npos;   // (either verdict, as before)
        else bad = rise_t >= 0 || (kind == 2 && gain_ev.empty()) || !first.empty() || gain_ev.find("down only -") != std::string::npos;
        if (bad) {
            printf("rise case %d %s (gain %+.1f dB, J/N %+.1f, C/N0 up %.1f, dip %.0f dB %.1f s before, lsb %.1f, bursts %.0f/s): rise at %.2f s (now %s), %s, %s at %.2f s\n", c,
                   kn[kind], gdb, jn, up, dip_db, dip_gap, lsb, brate, rise_t, mon.rise().on ? "on" : "off", gain_ev.empty() ? "no gain event" : gain_ev.c_str(),
                   first.empty() ? "no interference" : first.c_str(), first_t);
            fails++;
        }
    }
    return fails;
}

static int ant_cases(int cases) {
    std::mt19937_64 rng(13579);
    auto U = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    std::normal_distribution<double> nd(0, 1);
    const double FS = 2.4e6, ANT_BACK_S = 10, BLIND_S = 60;
    int fails = 0;
    for (int c = 0; c < cases; c++) {
        // 0 back, 1 jammer, 2 nothing, 3 pulsed, 4 gain, 5 slow back, 6 first use, 7 blind jammer, 8 jammer with the
        // antenna, 9 blind spoofer, 10 cold jammer; long dropouts (the mirror) every 11th case from 11 on: off 300 / 1800 s
        const int kind = c % 11;
        const bool fresh = kind >= 6;   // no antenna before (6, 8) / no sky before (7, 9, 10)
        const double longoff = kind == 5 && c >= 11 ? ((c / 11) % 2 ? 300.0 : 1800.0) : 0;
        const double T_OFF = fresh ? 0 : 16;
        const double off = longoff > 0 ? longoff : kind == 10 ? U(3, 6) : fresh ? U(15, 60) : U(10, 40), T_ON = T_OFF + off;
        const double secs = T_ON + (kind >= 5 || kind == 2 ? 65 : 25);
        const double lsb = std::exp(U(std::log(0.6), std::log(3.0))), ant_db = U(5, 10);
        const double brate = U(0, 5), wander_db = U(0, 1), wander_hz = U(0.5, 20), prate = U(5000, 15000);
        const double jn = kind == 1 ? U(2, 10) : kind == 7 ? U(2, 10) : kind == 8 ? U(0, 12) : kind == 9 ? U(-3, 6) : kind == 10 ? U(0, 4) : U(4, 10);
        const double cost = 10 * std::log10(1 + std::pow(10, jn / 10));
        const double prf = U(5e3, 40e3), duty = U(0.1, 0.3), gdn = U(5, 10);
        const int nsp = kind == 9 ? static_cast<int>(U(8, 16.99)) : 16;
        // (a spoofer's PRNs: their sum is the step - each C/N0 FS x j / (K (1 + j)))
        const double jl = std::pow(10, jn / 10), sp_cn0 = 10 * std::log10(FS * jl / (nsp * (1 + jl)));
        std::vector<double> cn0(16), lost(16), back(16), mv(16);
        for (int i = 0; i < 16; i++) {
            cn0[static_cast<size_t>(i)] = kind == 9 ? sp_cn0 : U(38, 48);
            lost[static_cast<size_t>(i)] = T_OFF + U(0.5, 3);
            back[static_cast<size_t>(i)] = kind == 5   ? T_ON + (i < 3 ? U(12, 30) : U(20, 45))
                                         : kind == 6 || kind == 8 ? T_ON + (i < 3 ? U(5, 25) : U(20, 50))
                                         : kind == 9 ? T_ON + (i < 3 ? U(1, 2) : U(2, 6))
                                         : kind == 10 ? T_ON + U(1, 8)
                                                     : T_ON + (i < 3 ? U(1, 2) : U(5, 20));
            // (minutes later the same satellites stand elsewhere: 0..6 dB lower - the levels before would read a loss)
            mv[static_cast<size_t>(i)] = longoff > 0 ? U(-6, 0) : U(-1, 1);
        }
        gnss::Monitor mon;
        mon.set_rf(1575.42e6);
        const size_t blk = 24000;
        std::vector<cf> x(blk);
        double burst_left = 0, burst_g = 1, t = 0, sky_t = -1, ph = 0, p_left = 0, p_g = 1;
        uint64_t abs = 0;
        std::string first, ant_ev, wait_row;
        double first_t = -1, ant_t = -1;
        const double sd = lsb / 127.5, sa = sd * std::pow(10, ant_db / 20);
        while (t < secs) {
            // the antenna's noise: 0-4 always but while off; 5 off for the dropout; 6 / 8 from T_ON; 7 / 9 all along
            const bool ant = kind == 4 || kind == 7 || kind == 9 || kind == 10 || ((kind == 6 || kind == 8) ? t >= T_ON : t < T_OFF || t >= T_ON);
            const double g4 = kind == 4 && t >= T_OFF && t < T_ON ? std::pow(10, -gdn / 20) : 1.0;
            if (t - sky_t >= 0.25) {
                sky_t = t;
                std::vector<std::pair<int, double>> sk;
                for (int i = 0; i < 16; i++) {
                    const size_t k = static_cast<size_t>(i);
                    if (kind == 9 && i >= nsp) continue;
                    if (kind == 7) continue;   // (no sky: indoors)
                    double v = cn0[k] + 0.3 * nd(rng);
                    if (fresh && t < back[k]) continue;
                    if (!fresh && kind != 4 && t >= lost[k] && (t < back[k] || kind == 2)) continue;
                    if (kind != 4 && kind != 9 && t >= T_ON) {
                        v += mv[k] + 0.7 * nd(rng);
                        if (kind == 1 || kind == 8 || kind == 10) v -= cost;
                        if (kind == 3 && i == 5) v -= 18;
                        if (v < 28) continue;
                    }
                    sk.push_back({(longoff > 0 && i >= 8 ? 100 : 0) + i + 1, v});   // (long: half the sky other satellites)
                }
                mon.sky(t, sk);
            }
            // (a long dropout passes 10x faster: its blocks stand for 10x their samples' time)
            const double tk = longoff > 0 && t > T_OFF + 5 && t < T_ON - 5 ? 10.0 : 1.0;
            for (size_t i = 0; i < blk; i++) {
                const double tt = t + tk * i / FS;
                if (burst_left <= 0 && U(0, 1) < brate / FS) {
                    burst_left = U(1e-4, 1e-2) * FS;
                    burst_g = std::pow(10, U(3, 12) / 20);
                }
                double g = burst_left > 0 ? burst_g : 1.0;
                if (burst_left > 0) burst_left--;
                g *= std::pow(10, wander_db / 20 * std::sin(2 * M_PI * wander_hz * tt));
                if (p_left <= 0 && U(0, 1) < prate / FS) {
                    p_left = U(2e-6, 8e-6) * FS;
                    p_g = std::pow(10, U(5, 7) / 20);
                }
                if (p_left > 0) {
                    g *= p_g;
                    p_left--;
                }
                double re = sd * nd(rng), im = sd * nd(rng);
                if (ant) {
                    re += sa * g * nd(rng);
                    im += sa * g * nd(rng);
                }
                if ((kind == 1 || kind == 3 || kind >= 7) && tt >= T_ON) {
                    // (7 / 9 over the antenna's noise; 8 over the antenna's appearing; the spoofer's PRNs: noise-like)
                    const double a = sa * std::pow(10, jn / 20);
                    if (kind != 3) {
                        re += a * nd(rng);
                        im += a * nd(rng);
                    } else {
                        ph += 2 * M_PI * 50e3 / FS;
                        if (std::fmod(tt * prf, 1.0) < duty) {
                            re += a * std::sqrt(2.0 / duty) * std::cos(ph);
                            im += a * std::sqrt(2.0 / duty) * std::sin(ph);
                        }
                    }
                }
                re *= g4;
                im *= g4;
                auto q = [](double v) { return static_cast<float>((std::floor(std::clamp(v * 127.5 + 128.0, 0.0, 255.0)) - 127.5) / 127.5); };
                x[i] = cf(q(re), q(im));
            }
            const cf* xs[1] = {x.data()};
            mon.feed(xs, 1, blk, false, t, abs);
            for (const auto& e : mon.events) {
                if (first.empty() && t >= T_OFF && (e.find("Interference in") != std::string::npos || e.find("JAMMING") != std::string::npos)) {
                    first = e;
                    first_t = t;
                }
                if (ant_ev.empty() && (e.find("antenna's signal came back") != std::string::npos || e.find("antenna's signal appeared") != std::string::npos)) {
                    ant_ev = e;
                    ant_t = t;
                }
            }
            mon.events.clear();
            // (the Interference row while a step waits: its text, once)
            if (wait_row.empty())
                for (const auto& [k, v] : mon.facts(1))
                    if (k == "Interference" && v.find("judged when") != std::string::npos) wait_row = v;
            t += tk * blk / FS;
            abs += blk;
        }
        const char* kn[] = {"back", "jammer", "nothing", "pulsed", "gain", "slow back", "first use", "blind jammer", "jammer + antenna", "blind spoofer", "cold jammer"};
        // (8: the third strongest signal after the jammer's cost against BLIND_CN0 40 - learned into the floor over it)
        std::vector<double> after;
        for (int i = 0; i < 16; i++) after.push_back(cn0[static_cast<size_t>(i)] + mv[static_cast<size_t>(i)] - cost);
        std::sort(after.rbegin(), after.rend());
        fprintf(stderr, "ANTCASE %d %s off %.0f ant %+.1f jn %+.1f%s: interference %.2f, antenna line %.2f s after the return%s%s\n", c, kn[kind], off, ant_db, jn,
                kind == 8 ? fmt3(", third strongest %.1f", after[2]).c_str() : kind == 9 ? fmt3(", %.0f PRNs", nsp).c_str() : "",
                first.empty() ? -1 : first_t - T_ON, ant_ev.empty() ? -1 : ant_t - T_ON, wait_row.empty() ? "" : " | ", wait_row.c_str());
        bool bad;
        if (kind == 0) bad = !first.empty() || ant_ev.empty() || ant_t > T_ON + ANT_BACK_S + 1;
        else if (kind == 4) bad = !ant_ev.empty();
        else if (kind == 5 || kind == 6) bad = !first.empty() || ant_ev.empty() || ant_t > T_ON + BLIND_S + 1;
        else if (kind == 2 || kind == 7) bad = !ant_ev.empty() || first.empty() || first_t < T_ON || first_t > T_ON + BLIND_S + 1;
        else if (kind == 10) bad = !ant_ev.empty() || first.empty() || first_t < T_ON + 1.9 || first_t > T_ON + 5;
        else if (kind == 8) bad = after[2] >= 41.5 ? (!first.empty() || ant_ev.empty()) : after[2] <= 38.5 ? (!ant_ev.empty() || first.empty()) : false;
        else bad = !ant_ev.empty() || first.empty() || first_t < T_ON || first_t > T_ON + ANT_BACK_S + 1;
        if (bad) {
            printf("antenna case %d %s (off %.0f s, antenna +%.1f dB, lsb %.1f, J/N %+.1f, bursts %.0f/s): %s at %.2f s; %s at %.2f s\n", c, kn[kind], off, ant_db,
                   lsb, jn, brate, first.empty() ? "no interference" : first.c_str(), first_t - T_ON, ant_ev.empty() ? "no antenna line" : ant_ev.c_str(), ant_t - T_ON);
            fails++;
        }
    }
    return fails;
}
