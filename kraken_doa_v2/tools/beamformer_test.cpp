// SPDX-License-Identifier: LicenseRef-KrakenSDR-Source-Available
// The beamformer behind the real MUSIC, on simulated arrays: every mode's gain in SNR against the 10 log10(N) an
// array of N antennas can give, on every geometry (2 to 8 antennas, heights, cable delays, a wide VFO), the level a
// steered signal comes out with, what a held DoA steers to, and no old samples in a frequency-domain beam.
// Built and run by tests/suites/unit.
#include "signal_processing/beamformer.hpp"
#include "signal_processing/music_processor.hpp"
#include "array_cal.hpp"
#include "utils/parse_num.hpp"
#include <cstdio>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>

std::atomic<int> active_num_elements{5};
std::atomic<bool> doa_educational{false};

static std::vector<double> cable_s;      // the array calibration's cable delays; empty: none in use
static uint64_t cal_generation = 1;
namespace array_cal {
uint64_t generation() { return cal_generation; }
bool corrections(int n, const double*, const double*, double* dx, double* dy, double* tau) {
    if (static_cast<int>(cable_s.size()) != n) return false;
    for (int i = 0; i < n; i++) dx[i] = dy[i] = 0, tau[i] = cable_s[static_cast<size_t>(i)];
    return true;
}
}  // namespace array_cal

using cd = std::complex<double>;
using cf = std::complex<float>;
using Block = SharedDecimator::MultiChannelDecimated;
using Pos = std::vector<std::array<double, 3>>;
static std::mt19937 rng(3);
static std::normal_distribution<double> G(0, 1);
constexpr double LIGHT = 299792458.0, DEG = M_PI / 180;
constexpr size_t BLOCK = 16384;
constexpr BeamformingMode MODES[] = {BeamformingMode::DELAY_AND_SUM, BeamformingMode::FREQ_DOMAIN_DAS,
                                     BeamformingMode::MVDR, BeamformingMode::SELECTION_DIVERSITY};
constexpr const char* NAMES[] = {"DAS", "FREQ_DAS", "MVDR", "DIVERSITY"};
static int failed = 0;

static void check(bool ok, const std::string& what) {
    if (!ok) failed++;
    if (!ok) printf("  FAIL %s\n", what.c_str());
}

struct Quiet {   // the classes tell what they do
    std::ostringstream o;
    std::streambuf* was = std::cout.rdbuf(o.rdbuf());
    ~Quiet() { std::cout.rdbuf(was); }
};

struct Array { const char* name; ArrayTopology topology; Pos pos; double size_m, hz, rate; };
struct Source { double az, el, amp, offset_hz; };

// noise of power 1 on every antenna and the sources; want: the first one's waveform
static Block receive(const Array& a, const std::vector<Source>& sources, std::vector<cd>& want) {
    const size_t M = a.pos.size();
    std::vector<std::vector<cd>> x(M, std::vector<cd>(BLOCK));
    for (auto& ch : x) for (auto& v : ch) v = M_SQRT1_2 * cd(G(rng), G(rng));
    for (size_t q = 0; q < sources.size(); q++) {
        const Source& s = sources[q];
        std::vector<cd> w(BLOCK);
        const double keep = std::exp(-M_PI * 0.3), in = std::sqrt((1 - keep * keep) / 2);
        cd state = 0;
        for (size_t i = 0; i < BLOCK; i++) {
            state = keep * state + in * cd(G(rng), G(rng));
            w[i] = s.amp * state * std::polar(1.0, 2 * M_PI * s.offset_hz / a.rate * static_cast<double>(i));
        }
        for (size_t k = 0; k < M; k++) {
            const auto& p = a.pos[k];
            const double way = (p[0] * std::cos(s.az * DEG) + p[1] * std::sin(s.az * DEG)) * std::cos(s.el * DEG) + p[2] * std::sin(s.el * DEG);
            const cd turn = std::polar(1.0, 2 * M_PI * (a.hz + s.offset_hz) * (way / LIGHT - (cable_s.empty() ? 0 : cable_s[k])));
            for (size_t i = 0; i < BLOCK; i++) x[k][i] += turn * w[i];
        }
        if (q == 0) want = w;
    }
    Block b;
    b.num_channels = M;
    b.min_samples = BLOCK;
    b.output_rate_hz = static_cast<float>(a.rate);
    b.bandwidth_hz = static_cast<int>(a.rate);
    b.channels.resize(M);
    for (size_t k = 0; k < M; k++) {
        auto& ch = b.channels[k];
        ch.samples.assign(x[k].begin(), x[k].end());
        ch.num_samples = BLOCK;
        ch.output_rate_hz = b.output_rate_hz;
    }
    return b;
}

// how much of `want` is in y against everything else in it, dB; level: its amplitude, 1 = as received
static double snr_db(const std::vector<cf>& y, const std::vector<cd>& want, double* level = nullptr) {
    cd a = 0;
    double ss = 0, yy = 0;
    for (size_t i = 256; i < std::min(y.size(), want.size()); i++) {
        const cd v(y[i]);
        a += v * std::conj(want[i]);
        ss += std::norm(want[i]);
        yy += std::norm(v);
    }
    const double signal = std::norm(a) / ss;
    if (level) *level = std::abs(a) / ss;
    return 10 * std::log10(signal / std::max(1e-30, yy - signal));
}

static void setup(MUSICProcessor& m, const Array& a) {
    active_num_elements = static_cast<int>(a.pos.size());
    m.setFrequency(static_cast<float>(a.hz));
    m.setArrayRadius(static_cast<float>(a.size_m * 1000));
    m.setElementSpacing(static_cast<float>(a.size_m * 1000));
    if (a.topology == ArrayTopology::CUSTOM) {
        std::array<ElementPosition, DOA_NUM_ELEMENTS> p{};
        for (size_t k = 0; k < a.pos.size(); k++) {
            p[k].x_mm = static_cast<float>(a.pos[k][0] * 1000);
            p[k].y_mm = static_cast<float>(a.pos[k][1] * 1000);
            p[k].z_mm = static_cast<float>(a.pos[k][2] * 1000);
        }
        m.setCustomPositions(p);
    }
    m.setArrayTopology(a.topology);
    m.enable();
}

// what data_receiver.cpp does before each block
static void steer(Beamformer& b, MUSICProcessor& m, double rate) {
    float az, el;
    if (m.getSteering(&az, &el)) b.setSteeringAngle(az, el);
    b.setArrayTopology(m.getArrayTopology());
    b.setArrayRadius(m.getArrayRadius());
    b.setElementSpacing(m.getElementSpacing());
    if (m.getArrayTopology() == ArrayTopology::CUSTOM && m.hasValidCustomPositions()) b.setCustomPositions(m.getCustomPositions());
    b.setFrequency(m.getEffectiveFrequency());
    b.setSampleRate(static_cast<float>(rate));
}

// every mode on this array; least: the gain each combining mode must reach below 10 log10(N)
static void gains(const Array& a, const std::vector<Source>& sources, double short_of = 1.0) {
    double gain[4], level[4], one = 0;
    {
        Quiet q;
        MUSICProcessor m;
        setup(m, a);
        std::vector<cd> want;
        Block b;
        for (int r = 0; r < 3; r++) {
            b = receive(a, sources, want);
            m.processDecimatedIQ(b);
        }
        for (const auto& ch : b.channels) one += snr_db(ch.samples, want) / static_cast<double>(b.channels.size());
        for (int i = 0; i < 4; i++) {
            Beamformer f;
            f.enable();
            f.setBeamformingMode(MODES[i]);
            steer(f, m, a.rate);
            std::vector<cf> y;
            f.process(b, y);
            gain[i] = snr_db(y, want, &level[i]) - one;
        }
    }
    const double best = 10 * std::log10(static_cast<double>(a.pos.size()));
    char what[200];
    snprintf(what, sizeof what, "%s, %zu antennas, from %.0f / %.0f degrees", a.name, a.pos.size(), sources[0].az, sources[0].el);
    printf("%-58s one antenna %5.1f dB, best gain %.1f: %5.1f %5.1f %5.1f %5.1f\n", what, one, best, gain[0], gain[1], gain[2], gain[3]);
    for (int i = 0; i < 4; i++) {
        const double least = i == 3 ? -0.7 : best - short_of;
        check(gain[i] > least, std::string(what) + ", " + NAMES[i] + ": a gain of " + std::to_string(gain[i]) + " dB");
        check(std::abs(level[i] - 1) < 0.15, std::string(what) + ", " + NAMES[i] + ": the signal's level " + std::to_string(level[i]));
    }
}

static Pos circle(int n, double r) {   // clockwise
    Pos p;
    for (int k = 0; k < n; k++) p.push_back({r * std::cos(-2 * M_PI * k / n), r * std::sin(-2 * M_PI * k / n), 0});
    return p;
}
static Pos line(int n, double d) {
    Pos p;
    for (int k = 0; k < n; k++) p.push_back({0, ((n - 1) / 2.0 - k) * d, 0});
    return p;
}

// a held DoA (squelch closed): noise leaves the beam where it is, a signal gets it
static void held() {
    const Array a{"UCA", ArrayTopology::UCA, circle(5, .3), .3, 446e6, 240000};
    float az = -1, el = 0, noise_az = -1, shown = -1, off_az = -1;
    {
        Quiet q;
        MUSICProcessor m;
        setup(m, a);
        std::vector<cd> want;
        const auto frames = [&](int n, std::vector<Source> s) { for (int r = 0; r < n; r++) m.processDecimatedIQ(receive(a, s, want)); };
        frames(3, {{60, 0, 1, 0}});
        m.setPublishHold(true, true);
        frames(100, {});
        m.getSteering(&noise_az, &el);
        frames(3, {{200, 0, 1, 0}});
        m.getSteering(&az, &el);
        shown = m.getPeakAngleWithConfidence().first;
        m.setPublishHold(true, false);
        frames(3, {{320, 0, 1, 0}});
        m.getSteering(&off_az, &el);
    }
    printf("held: %.1f degrees after noise, %.1f after a signal from 200, shown %.0f, %.1f not steering\n", noise_az, az, shown, off_az);
    check(std::abs(noise_az - 60) < 3, "held, 100 frames of noise: the beam stays");
    check(std::abs(az - 200) < 3, "held, a signal from another direction: the beam goes there");
    check(std::abs(shown - 60) < 3, "held: the bearing shown stays");
    check(std::abs(off_az - 200) < 3, "held and not steering: the beam stays");
}

// a frequency-domain beam after a gap in the stream has none of the samples before it
static void gap() {
    const Array a{"UCA", ArrayTopology::UCA, circle(5, .12), .12, 446e6, 240000};
    std::vector<cf> y;
    {
        Quiet q;
        std::vector<cd> want;
        active_num_elements = 5;
        Beamformer f;
        f.enable();
        f.setBeamformingMode(BeamformingMode::FREQ_DOMAIN_DAS);
        f.setFrequency(446e6f);
        f.setSampleRate(240000);
        Block loud = receive(a, {{0, 0, 1000, 0}}, want), zero = loud;
        for (auto& ch : loud.channels) ch.samples.resize(BLOCK - 100);   // (leaves some behind)
        loud.min_samples = BLOCK - 100;
        for (auto& ch : zero.channels) std::fill(ch.samples.begin(), ch.samples.end(), cf(0, 0));
        f.process(loud, y);
        zero.stream_pos = 10 * BLOCK;
        f.process(zero, y);
    }
    double top = 0;
    for (const cf& v : y) top = std::max(top, static_cast<double>(std::abs(v)));
    printf("after a gap: %zu samples, the loudest %.3g\n", y.size(), top);
    check(!y.empty() && top < 1e-3, "a gap in the stream: samples from before it in the beam");
}

int main() {
    const double f = 446e6;
    for (int n = 3; n <= 8; n++) gains({"UCA", ArrayTopology::UCA, circle(n, .12), .12, f, 240000}, {{33.4 + 40 * n, 0, 1, 0}});
    for (int n = 2; n <= 8; n++) gains({"ULA", ArrayTopology::ULA, line(n, .25), .25, f, 240000}, {{n % 2 ? 40.0 : 305.0, 0, 1, 0}});
    Pos flat = {{0, 0, 0}, {.2, .05, 0}, {-.1, .22, 0}, {.13, -.2, 0}, {-.2, -.12, 0}}, solid = flat;
    const double z[] = {0, .15, -.1, .25, .05};
    for (size_t k = 0; k < 5; k++) solid[k][2] = z[k];
    gains({"custom, flat", ArrayTopology::CUSTOM, flat, .12, f, 240000}, {{250, 0, 1, 0}});
    for (double el : {0.0, 20.0, 40.0, 60.0, -30.0}) gains({"custom, 3D", ArrayTopology::CUSTOM, solid, .12, f, 240000}, {{130, el, 1, 0}});
    gains({"UCA, 2.4 MHz VFO", ArrayTopology::UCA, circle(5, 1), 1, 100e6, 2400000}, {{70, 0, 1, 8e5}});
    cable_s = {0, 2e-10, -3e-10, 5e-10, 1e-10};
    cal_generation++;
    gains({"UCA, cable delays", ArrayTopology::UCA, circle(5, .12), .12, f, 240000}, {{70, 0, 1, 0}});
    cable_s.clear();
    cal_generation++;
    for (double amp : {.3, 10.0, 100.0}) gains({"UCA, weak to strong", ArrayTopology::UCA, circle(5, .12), .12, f, 240000}, {{75, 0, amp, 0}}, 1.5);
    held();
    gap();
    printf("%s\n", failed ? "FAILED" : "all right");
    return failed ? 1 : 0;
}
