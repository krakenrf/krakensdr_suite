// Band-limited code replicas (replica.hpp)

#include "replica.hpp"
#include "kraken_fft.hpp"

#include <cmath>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>

namespace gnss {

namespace {
namespace replica_impl {

double sinc(double x) { return std::fabs(x) < 1e-12 ? 1.0 : std::sin(M_PI * x) / (M_PI * x); }

// one complex FFT of n points (dir: KFFT_FORWARD e^-, KFFT_BACKWARD e^+, unscaled)
std::vector<cd> fft(const std::vector<cd>& x, int dir) {
    const int n = static_cast<int>(x.size());
    kfft_complex* in = kfft_alloc_complex(n);
    kfft_complex* out = kfft_alloc_complex(n);
    kfft_plan p = kfft_plan_dft_1d(n, in, out, dir);
    for (int i = 0; i < n; i++) {
        in[i][0] = static_cast<float>(x[static_cast<size_t>(i)].real());
        in[i][1] = static_cast<float>(x[static_cast<size_t>(i)].imag());
    }
    kfft_execute(p);
    std::vector<cd> y(static_cast<size_t>(n));
    for (int i = 0; i < n; i++) y[static_cast<size_t>(i)] = cd(out[i][0], out[i][1]);
    kfft_destroy_plan(p);
    kfft_free(in);
    kfft_free(out);
    return y;
}

}  // namespace replica_impl
}  // namespace

std::complex<double> pulse_ft(Mod mod, double u) {
    if (mod == Mod::BOC11) return 0.5 * std::polar(1.0, -M_PI * u / 2) * replica_impl::sinc(u / 2) * (1.0 - std::polar(1.0, -M_PI * u));
    return std::polar(1.0, -M_PI * u) * replica_impl::sinc(u);
}

Replica::Replica(const std::vector<int8_t>& chips, Mod mod, double chip_hz, double bw_hz, int os, double centre_hz)
    : n_(static_cast<int>(chips.size())), os_(os), centre_(centre_hz) {
    const int N = n_, L = N * os;
    // C_k = sum_n c_n e^-j2pi k n / N (periodic in k): the code's spectrum
    std::vector<cd> c(static_cast<size_t>(N));
    for (int i = 0; i < N; i++) c[static_cast<size_t>(i)] = chips[static_cast<size_t>(i)];
    const std::vector<cd> C = replica_impl::fft(c, KFFT_FORWARD);
    // W_k = C_k P(k / N) / N: the waveform's Fourier series (period T = N
    // chips); the band keeps k / T within centre +- bw_hz (symmetric: |k| / T <=
    // bw_hz). Total power of the unfiltered waveform = 1 (+-1 chips, a unit pulse)
    const bool asym = centre_hz != 0;
    const int kmax = asym ? static_cast<int>(std::floor((centre_hz + bw_hz) * N / chip_hz)) : static_cast<int>(std::floor(bw_hz * N / chip_hz));
    const int kmin = asym ? static_cast<int>(std::ceil((centre_hz - bw_hz) * N / chip_hz)) : -kmax;
    std::vector<cd> W(static_cast<size_t>(L), 0.0), P(static_cast<size_t>(L), 0.0);
    double pw = 0;
    for (int k = kmin; k <= kmax; k++) {
        const cd w = C[static_cast<size_t>(((k % N) + N) % N)] * pulse_ft(mod, static_cast<double>(k) / N) / static_cast<double>(N);
        W[static_cast<size_t>(((k % L) + L) % L)] = w;
        P[static_cast<size_t>(((k % L) + L) % L)] = std::norm(w);
        pw += std::norm(w);
    }
    kept_ = pw;
    rms_ = std::sqrt(pw);
    // the waveform at t = i / os chips, and its autocorrelation sum |W_k|^2 e^j2pi k tau / T
    const std::vector<cd> w = replica_impl::fft(W, KFFT_BACKWARD), r = replica_impl::fft(P, KFFT_BACKWARD);
    // the period with margin() entries of its neighbours either side (lookups
    // around the period's ends need no wrap)
    const int M = margin();
    tab_.resize(static_cast<size_t>(L + 2 * M));
    for (int i = -M; i < L + M; i++) tab_[static_cast<size_t>(i + M)] = static_cast<float>(w[static_cast<size_t>(((i % L) + L) % L)].real());
    acf_.resize(static_cast<size_t>(L));
    for (int i = 0; i < L; i++) acf_[static_cast<size_t>(i)] = static_cast<float>(r[static_cast<size_t>(i)].real() / std::max(pw, 1e-30));
    if (asym) {
        tabi_.resize(static_cast<size_t>(L + 2 * M));
        for (int i = -M; i < L + M; i++) tabi_[static_cast<size_t>(i + M)] = static_cast<float>(w[static_cast<size_t>(((i % L) + L) % L)].imag());
        acfi_.resize(static_cast<size_t>(L));
        for (int i = 0; i < L; i++) acfi_[static_cast<size_t>(i)] = static_cast<float>(r[static_cast<size_t>(i)].imag() / std::max(pw, 1e-30));
    }
    // BOC: the first side peak (a negative lobe of R between 1/4 and 1 chip)
    if (mod == Mod::BOC11)
        for (int i = os / 4; i <= os && i < L; i++)
            if (acf_[static_cast<size_t>(i)] < side_r_) {
                side_r_ = acf_[static_cast<size_t>(i)];
                side_tau_ = static_cast<double>(i) / os;
            }
}

double Replica::autocorr(double tau) const {
    const double L = static_cast<double>(acf_.size());
    double x = std::fmod(tau * os_, L);
    if (x < 0) x += L;
    const size_t i0 = static_cast<size_t>(x) % acf_.size(), i1 = (i0 + 1) % acf_.size();
    const double f = x - std::floor(x);
    return (1 - f) * acf_[i0] + f * acf_[i1];
}

double Replica::autocorr_abs(double tau) const {
    if (acfi_.empty()) return std::fabs(autocorr(tau));
    const double L = static_cast<double>(acf_.size());
    double x = std::fmod(tau * os_, L);
    if (x < 0) x += L;
    const size_t i0 = static_cast<size_t>(x) % acf_.size(), i1 = (i0 + 1) % acf_.size();
    const double f = x - std::floor(x);
    return std::hypot((1 - f) * acf_[i0] + f * acf_[i1], (1 - f) * acfi_[i0] + f * acfi_[i1]);
}

double Replica::dll_gain(double d) const {
    // E = R(tau + d), L = R(tau - d) for tau = true - local delay (E: the
    // replica advanced by d chips) - a central difference over one grid step
    auto D = [&](double tau) {
        const double e = autocorr_abs(tau + d), l = autocorr_abs(tau - d);
        return e + l > 0 ? (e - l) / (e + l) : 0.0;
    };
    const double h = 1.0 / os_;
    return (D(h) - D(-h)) / (2 * h);
}

std::vector<float> Replica::sampled(int ns) const {
    std::vector<float> v(static_cast<size_t>(ns));
    for (int n = 0; n < ns; n++) v[static_cast<size_t>(n)] = at(static_cast<double>(n) * n_ / ns);
    return v;
}

namespace {
std::mutex rep_mu;
std::map<long long, std::weak_ptr<const Replica>> rep_cache;
long long rep_key(Sig s, int prn, bool pilot, double centre_hz) {
    const long long ckhz = std::llround(centre_hz / 1e3);   // the band's middle, kHz (0: symmetric)
    return ((static_cast<long long>(sig_index(s)) * 4096 + prn + 2048) * 2 + (pilot ? 1 : 0)) * 8192 + ckhz + 4096;
}
}  // namespace

bool replica_cached(Sig s, int prn, bool pilot, double centre_hz) {
    const std::lock_guard<std::mutex> lock(rep_mu);
    const auto it = rep_cache.find(rep_key(s, prn, pilot, centre_hz));
    return it != rep_cache.end() && !it->second.expired();
}

std::shared_ptr<const Replica> get_replica(Sig s, int prn, bool pilot, double centre_hz) {
    // (locked: the acquisition may move to a thread of its own one day)
    std::mutex& mu = rep_mu;
    auto& cache = rep_cache;
    // the last KEEP replicas asked for stay alive even when nobody holds them: one
    // acquisition asks for the same one up to three times (the search's code FFT, the
    // cross-correlation estimate, the channel) and a weak entry alone was rebuilt each
    // time - two Bluestein FFTs of chips x 16 points. An entry holds its table + its
    // autocorrelation, (chips x 16 + margins) floats each, twice for a complex one:
    // 1.3 MB for B1C / L1C (10230 chips), 2.6 MB off centre, 0.5 MB Galileo E1, so
    // KEEP 8 pins at most ~21 MB, ~10 MB in the bands' normal (centred) case
    static std::deque<std::shared_ptr<const Replica>> recent;
    constexpr size_t KEEP = 8;
    // a channel's own replicas that come back - a noise correlator's (one per signal) and a second
    // signal's (L1C: its satellites take turns every minute or so) - stay in PINNED of their own (at
    // most PIN entries, ~1.3 MB each): the searches' PRN sweeps pushed them out of `recent`, and every
    // L1C start rebuilt its data and noise replicas - 55 + 55 ms of Bluestein FFTs in one call on the
    // x86, ~3 x on a Pi: the window over real time at each second signal's start, and the Pi's pipe
    // overflowed within 0-2 s of three of them (eeab5648)
    static std::deque<std::shared_ptr<const Replica>> pinned;
    constexpr size_t PIN = 16;
    const auto keep = [&](const std::shared_ptr<const Replica>& sp, bool pin) {
        auto& q = pin ? pinned : recent;
        for (auto r = q.begin(); r != q.end(); ++r)
            if (*r == sp) { q.erase(r); break; }
        q.push_front(sp);
        if (q.size() > (pin ? PIN : KEEP)) q.pop_back();
    };
    const std::lock_guard<std::mutex> lock(mu);
    const long long ckhz = std::llround(centre_hz / 1e3);   // the band's middle, kHz (0: symmetric)
    const long long key = rep_key(s, prn, pilot, centre_hz);
    const SigDef& d = sig_def(s);
    const bool pin = prn == 0 || (!d.in_pvt && d.sys != Sys::SBAS);
    auto it = cache.find(key);
    if (it != cache.end())
        if (auto sp = it->second.lock()) {
            keep(sp, pin);
            return sp;
        }
    std::vector<int8_t> chips;
    if (prn == 0) {
        // the noise correlator's sequence: pseudo-random, the signal's length
        chips.resize(static_cast<size_t>(d.chips));
        uint32_t x = 0x9E3779B9u + static_cast<uint32_t>(sig_index(s));
        for (auto& c : chips) {
            x = x * 1664525u + 1013904223u;
            c = (x >> 31) ? -1 : 1;
        }
    } else {
        chips = primary_code(s, prn, pilot);
    }
    if (chips.empty()) return nullptr;
    auto sp = std::make_shared<const Replica>(chips, d.mod, d.chip_hz, d.rep_bw_hz, 16, static_cast<double>(ckhz) * 1e3);
    cache[key] = sp;
    keep(sp, pin);
    // forget the entries nobody holds any more
    for (auto e = cache.begin(); e != cache.end();)
        e = e->second.expired() ? cache.erase(e) : std::next(e);
    return sp;
}

}  // namespace gnss
