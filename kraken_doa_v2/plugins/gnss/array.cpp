// Which tuners receive the sky (array.hpp)

#include "array.hpp"

#include "signals.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gnss {

void ArrayRx::reset() {
    m_ = 0;
    acc_.clear();
    n_ = 0;
    t_ = -1;
    known_ = false;
    prior_ = false;
    ants_.clear();
}

void ArrayRx::add(const SpatialCap& cp, const std::vector<std::complex<double>>& Rin, int m, double cn0, double t) {
    if (m < 2 || cp.m != m || cp.epochs < 10 || static_cast<int>(Rin.size()) != m * m || !(cn0 >= CN0_MIN) || cp.samples <= 0) return;
    if (m != m_) {
        reset();
        m_ = m;
        acc_.assign(static_cast<size_t>(m), 0.0);
    }
    const double k = t_ >= 0 ? std::exp(-std::max(0.0, t - t_) / TAU_S) : 1.0;
    // per epoch: the prompts' power on antenna a against the noise a correlation of that
    // length collects there (the covariance per sample x the samples per epoch)
    const double per = cp.samples / cp.epochs;
    for (int a = 0; a < m; a++) {
        const double p = cp.R[static_cast<size_t>(a * m + a)].real() / cp.epochs;
        const double nz = Rin[static_cast<size_t>(a * m + a)].real() * per;
        const double snr = nz > 0 ? (p - nz) / nz : 0.0;
        acc_[static_cast<size_t>(a)] = k * acc_[static_cast<size_t>(a)] + (std::isfinite(snr) ? snr : 0.0);
    }
    n_ = k * n_ + 1;
    t_ = t;
    prior_ = false;
}

std::vector<double> ArrayRx::rel_db() const {
    std::vector<double> r(acc_.size(), -99.0);
    double best = 0;
    for (double v : acc_) best = std::max(best, v);
    if (best <= 0) return r;
    for (size_t a = 0; a < acc_.size(); a++) r[a] = acc_[a] > 0 ? std::max(-99.0, 10 * std::log10(acc_[a] / best)) : -99.0;
    return r;
}

bool ArrayRx::update(int m, double t) {
    (void)t;
    if (m != m_ && m_ != 0) {   // the VFO's tuners changed: judged anew
        reset();
    }
    std::vector<int> want;
    if (m < 2) {
        want = {0};
        known_ = true;
    } else if (n_ < KNOWN_N || static_cast<int>(acc_.size()) != m) {
        // not known: every tuner - and not "known" (one tuner's judgement, from independent mode,
        // left it set: back in coherent mode all five open tuners counted as an array of five, and
        // the direction checks ran on the first frames)
        for (int a = 0; a < m; a++) want.push_back(a);
        known_ = false;
        prior_ = false;   // (nor a band change's prior: retuned() while on one tuner kept "known")
    } else {
        const std::vector<double> r = rel_db();
        for (int a = 0; a < m; a++) {
            const bool was = known_ && std::find(ants_.begin(), ants_.end(), a) != ants_.end();
            const double lim = !known_ ? 0.5 * (REL_IN_DB + REL_OUT_DB) : was ? REL_OUT_DB : REL_IN_DB;
            if (r[static_cast<size_t>(a)] >= lim) want.push_back(a);
        }
        known_ = true;
    }
    const bool changed = want != ants_;
    ants_ = want;
    return changed;
}

std::string ArrayRx::fact(int m) const {
    if (m < 2) return "";
    if (!known_) return fmt("%.0f tuners - which of them receive the satellites is not judged yet (needs satellites tracked)", m);
    std::string list;
    for (int a : ants_) list += (list.empty() ? "CH" : ", CH") + std::to_string(a);
    const std::vector<double> r = rel_db();
    std::string rest;
    for (int a = 0; a < m; a++)
        if (std::find(ants_.begin(), ants_.end(), a) == ants_.end())
            rest += (rest.empty() ? "" : ", ") + std::string("CH") + std::to_string(a) +
                    (r[static_cast<size_t>(a)] > -99 ? fmt(" %.0f dB", r[static_cast<size_t>(a)]) : std::string(" none"));
    if (ants_.size() == static_cast<size_t>(m))
        return fmt("%.0f antennas, every tuner receives the satellites", m) + (prior_ ? " (as judged before the band changed)" : "");
    std::string s = fmt("%.0f of ", ants_.size()) + fmt("%.0f tuners receive the satellites (", m) + list + ")";
    if (ants_.size() < 2) s += " - the direction checks and bearings need 2+ antennas: one-antenna checks only";
    if (!rest.empty()) s += "; the satellites on " + rest + " under the best antenna's";
    if (prior_) s += " (as judged before the band changed: no satellite on this band yet)";
    return s;
}

namespace {

// self-test `array_rx`: random installations from the envelope of real input - 2..8 tuners, 1..4
// of them antennas (any of the tuners; besides the best one each 0..10 dB weaker), the open
// tuners' noise 0..12 dB under the antennas' (the roof Pi's: 8.2-9.2 dB), each fed a leak of one
// antenna at -70..-40 dB (measured there: <= -56 dB), 8 satellites at C/N0 30..52 dB-Hz, their
// captures (50 epochs of 1 ms, 2400 samples) drawn per epoch from that model, once a second. After
// 2 s the receiving antennas must be known and exactly the antennas; nothing may change over the
// next 30 s; fewer than two antennas = no array (120 installations). The open tuners read -29..-36
// dB under the best antenna there (the estimate's own noise), a weak antenna -10: the limits sit
// between (docs/dev/plugin-gnss.md "Which tuners receive": the mutants this test catches).
struct Rng {
    uint64_t s;
    double u() {   // [0, 1)
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<double>(s >> 11) * (1.0 / 9007199254740992.0);
    }
    double uni(double a, double b) { return a + (b - a) * u(); }
    std::complex<double> cn(double var) {   // complex Gaussian, E|z|^2 = var
        const double r = std::sqrt(-var * std::log(std::max(1e-300, 1.0 - u()))), ph = 2 * M_PI * u();
        return {r * std::cos(ph), r * std::sin(ph)};
    }
};

bool selftest(std::string* why) {
    Rng g{0x9e3779b97f4a7c15ULL};
    constexpr double PER = 2400;   // samples per epoch
    constexpr int EP = 50;
    ArrayRx judged;   // (the last trial's array of 2+: the band / mode change cases below)
    int judged_m = 0;
    for (int trial = 0; trial < 120; trial++) {
        const int m = 2 + static_cast<int>(g.u() * 7);
        const int r = 1 + static_cast<int>(g.u() * std::min(4, m));
        std::vector<int> idx(static_cast<size_t>(m));
        for (int a = 0; a < m; a++) idx[static_cast<size_t>(a)] = a;
        for (int a = m - 1; a > 0; a--) std::swap(idx[static_cast<size_t>(a)], idx[static_cast<size_t>(g.u() * (a + 1))]);
        std::vector<int> want(idx.begin(), idx.begin() + r);
        std::sort(want.begin(), want.end());
        std::vector<double> gain(static_cast<size_t>(m), 0.0), noise(static_cast<size_t>(m), 1.0), leak(static_cast<size_t>(m), 0.0);
        std::vector<int> src(static_cast<size_t>(m), -1);
        for (int k = 0; k < r; k++) gain[static_cast<size_t>(want[static_cast<size_t>(k)])] = k == 0 ? 1.0 : std::pow(10, -g.uni(0, 10) / 20);
        for (int a = 0; a < m; a++) {
            if (std::find(want.begin(), want.end(), a) != want.end()) continue;
            noise[static_cast<size_t>(a)] = std::pow(10, -g.uni(0, 12) / 10);
            leak[static_cast<size_t>(a)] = std::pow(10, g.uni(-70, -40) / 20);
            src[static_cast<size_t>(a)] = want[static_cast<size_t>(g.u() * r)];
        }
        std::vector<std::complex<double>> Rin(static_cast<size_t>(m * m), 0.0);
        for (int a = 0; a < m; a++) {
            const double l2 = src[static_cast<size_t>(a)] >= 0 ? leak[static_cast<size_t>(a)] * leak[static_cast<size_t>(a)] : 0.0;
            Rin[static_cast<size_t>(a * m + a)] = noise[static_cast<size_t>(a)] + l2;
        }
        double cn0[8];
        for (double& c : cn0) c = g.uni(30, 52);
        ArrayRx ar;
        std::vector<int> first;
        for (int t = 1; t <= 32; t++) {
            for (double c : cn0) {
                SpatialCap cp;
                cp.m = m;
                cp.epochs = EP;
                cp.samples = EP * PER;
                cp.R.assign(static_cast<size_t>(m * m), 0.0);
                const double amp = std::sqrt(std::pow(10, c / 10) * 1e-3 * PER);   // the prompt's |s| on a 1.0-noise antenna
                std::vector<double> ph(static_cast<size_t>(m));
                for (int a = 0; a < m; a++) ph[static_cast<size_t>(a)] = g.uni(0, 2 * M_PI);
                std::vector<std::complex<double>> p(static_cast<size_t>(m)), own(static_cast<size_t>(m));
                for (int e = 0; e < EP; e++) {
                    const std::complex<double> d = g.u() < 0.5 ? 1.0 : -1.0;   // the data bit
                    for (int a = 0; a < m; a++)
                        own[static_cast<size_t>(a)] =
                            d * gain[static_cast<size_t>(a)] * amp * std::polar(1.0, ph[static_cast<size_t>(a)]) + g.cn(noise[static_cast<size_t>(a)] * PER);
                    for (int a = 0; a < m; a++) {
                        const int s = src[static_cast<size_t>(a)];
                        p[static_cast<size_t>(a)] = s >= 0 ? own[static_cast<size_t>(a)] + leak[static_cast<size_t>(a)] * own[static_cast<size_t>(s)] : own[static_cast<size_t>(a)];
                    }
                    for (int a = 0; a < m; a++)
                        for (int b = 0; b < m; b++) cp.R[static_cast<size_t>(a * m + b)] += p[static_cast<size_t>(a)] * std::conj(p[static_cast<size_t>(b)]);
                }
                ar.add(cp, Rin, m, c, t);
            }
            ar.update(m, t);
            if (t == 2) {
                if (!ar.known() || ar.ants() != want || ar.array() != (r >= 2)) {
                    if (why) {
                        std::string got, exp;
                        for (int a : ar.ants()) got += std::to_string(a) + " ";
                        for (int a : want) exp += std::to_string(a) + " ";
                        *why = "trial " + std::to_string(trial) + ": " + std::to_string(m) + " tuners, antennas " + exp + "- judged " + got +
                               (ar.known() ? "" : "(not known)") + " - " + ar.fact(m);
                    }
                    return false;
                }
                first = ar.ants();
            } else if (t > 2 && ar.ants() != first) {
                if (why) *why = "trial " + std::to_string(trial) + ": the antennas changed after " + std::to_string(t) + " s - " + ar.fact(m);
                return false;
            }
        }
        if (ar.array()) {
            judged = ar;
            judged_m = m;
        }
    }
    // a band change keeps the judgement as a prior (retuned) ...
    if (judged_m >= 2) {
        ArrayRx band = judged;
        const std::vector<int> before = band.ants();
        band.retuned();
        band.update(judged_m, 40);
        if (!band.known() || !band.prior() || !band.array() || band.ants() != before) {
            if (why) *why = "a band change lost the judgement (" + band.fact(judged_m) + ")";
            return false;
        }
        // ... a mode change doesn't: independent (one tuner), a band change there, back to coherent
        ArrayRx mode = judged;
        mode.update(1, 41);
        mode.retuned();
        mode.update(judged_m, 42);
        if (mode.array() || mode.known() || mode.prior()) {
            if (why) *why = "back from independent mode across a band change: judged without a capture (" + mode.fact(judged_m) + ")";
            return false;
        }
    }
    // one tuner: no array, nothing to say
    ArrayRx one;
    one.update(1, 1);
    if (one.array() || !one.known() || !one.fact(1).empty()) {
        if (why) *why = "one tuner";
        return false;
    }
    // ... and back to five (independent -> coherent mode): not judged until captures say so
    one.update(5, 2);
    if (one.array() || one.known()) {
        if (why) *why = "back from one tuner to five: an array of " + std::to_string(one.ants().size()) + " without a capture";
        return false;
    }
    if (judged_m < 2) {
        if (why) *why = "no trial judged an array";
        return false;
    }
    return true;
}

const SelftestReg st_array_rx("array_rx", selftest);

}  // namespace

}  // namespace gnss
