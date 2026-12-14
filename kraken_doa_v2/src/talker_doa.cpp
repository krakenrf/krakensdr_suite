#include "talker_doa.hpp"

#include "../plugins/sdk/kraken_plugin.hpp"   // kp::stream_grant (the rule the offline host uses too)
#include "array_cal.hpp"
#include "config.hpp"
#include "signal_processing/music_processor.hpp"
#include "utils/parse_num.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>

namespace tdoa {

namespace {

// a packet talker is forgotten after PACKET_TTL_MS, or 30 averaging times
// (AIS: a moored ship reports every 3 min), or the time its plugin asked
// for (kp::Talker::keep_s - ISM devices: 24 h by default)
int64_t packet_ttl_ms(const TalkerInfo& in) {
    if (in.keep_s > 0) return static_cast<int64_t>(in.keep_s * 1000);
    return std::max<int64_t>(PACKET_TTL_MS, static_cast<int64_t>(30 * in.avg_s * 1000));
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

static_assert(RING_S == kp::STREAM_DEFAULT_S, "the default stream is the SDK's");

// every VFO's granted longer streams together (KEEP_TOTAL_BYTES)
std::mutex keep_mu;
double keep_total = 0;
// bumped whenever a grant's bytes come back: a VFO that got less than it
// asked for tries again at its next block
std::atomic<uint64_t> keep_gen{0};
// TalkerDoa::carry_busy_ held for one add_block
struct CarryToken {
    std::atomic<bool>& busy;
    bool held = false;
    ~CarryToken() {
        if (held) busy.store(false);
    }
};

constexpr size_t MAX_FRAMES = 400;   // waiting frames (a few seconds at the narrowest bandwidths)
constexpr size_t MAX_SPANS = 200;
constexpr int64_t SPAN_KEEP_MS = 120000;
constexpr int64_t RECOMPUTE_MS = 2000;   // every talker's bearing again (follows array setting changes)

// A channel far narrower than the VFO (a wildlife collar's 1 kHz in a 2.4 MHz
// VFO): the 401-tap low-pass of packet_cov_raw / _wide resolves only ~3 fs /
// 200 (36 kHz at 2.4 MHz) - noise of 36 kHz instead of 1 kHz and the
// neighbouring collars 10 kHz away in the covariance. Narrow channels are
// therefore mixed down and summed over D samples first (to ~16 x bw; the
// boxcar's aliases at multiples of 16 bw fall >= 30 dB down), then the
// Hamming sinc runs at that rate. ring: (p % cap) * m + k
constexpr double NARROW_CHAN_MAX_BW = 10e3;
inline bool narrow_channel(double rate, double bw) {
    return bw > 0 && bw <= NARROW_CHAN_MAX_BW && 2 * std::ceil(3.0 * rate / bw) + 1 > 401;
}
template <typename T>
bool narrow_cov(const T* ring, size_t cap, int m, uint64_t lo, uint64_t hi, uint64_t a, uint64_t b, double freq,
                double bw, double rate, Eigen::MatrixXcd* R, char* why) {
    const uint64_t D = std::max<uint64_t>(1, static_cast<uint64_t>(rate / (16 * bw)));
    const double rd = rate / static_cast<double>(D);
    const int L = std::clamp(2 * static_cast<int>(std::ceil(3.0 * rd / bw)) + 1, 15, 401);
    std::vector<float> h(static_cast<size_t>(L));
    const double fc = bw / 2 / rd;
    double sum = 0;
    for (int i = 0; i < L; i++) {
        const double x = i - (L - 1) / 2.0;
        const double sinc = x == 0 ? 2 * fc : std::sin(2 * M_PI * fc * x) / (M_PI * x);
        h[static_cast<size_t>(i)] = static_cast<float>(sinc * (0.54 - 0.46 * std::cos(2 * M_PI * i / (L - 1))));
        sum += h[static_cast<size_t>(i)];
    }
    for (auto& v : h) v = static_cast<float>(v / sum);
    // output o (centred on a + o D + (D - 1) / 2) = sum_t h[t] z[o + t]; z[j]
    // = the mixed samples s0 + j D .. + D - 1
    const uint64_t pre = static_cast<uint64_t>(L / 2) * D;
    const uint64_t n_out = std::min<uint64_t>(std::max<uint64_t>(1, (b - a) / D), WIDE_MAX_OUT);
    const uint64_t nz = n_out + static_cast<uint64_t>(L) - 1;
    if (a < lo + pre || a - pre + nz * D > hi) {
        *why = a - pre + nz * D > hi ? 'e' : (hi - lo >= cap ? 'l' : 'g');
        return false;
    }
    const uint64_t s0 = a - pre;
    std::vector<std::complex<float>> z(static_cast<size_t>(nz) * static_cast<size_t>(m));
    const double w = -2 * M_PI * freq / rate;
    const std::complex<double> step = std::polar(1.0, w);
    std::complex<double> rot(1, 0);
    std::complex<float> acc_z[8];
    for (uint64_t j = 0; j < nz; j++) {
        for (int k = 0; k < m; k++) acc_z[k] = {};
        for (uint64_t i = 0; i < D; i++) {
            const T* q = ring + static_cast<size_t>((s0 + j * D + i) % cap) * static_cast<size_t>(m);
            const std::complex<float> r(static_cast<float>(rot.real()), static_cast<float>(rot.imag()));
            for (int k = 0; k < m; k++)
                acc_z[k] += r * std::complex<float>(static_cast<float>(q[k].real()), static_cast<float>(q[k].imag()));
            rot *= step;
        }
        rot /= std::abs(rot);
        for (int k = 0; k < m; k++) z[static_cast<size_t>(j) * static_cast<size_t>(m) + static_cast<size_t>(k)] = acc_z[k];
    }
    Eigen::MatrixXcd acc = Eigen::MatrixXcd::Zero(m, m);
    std::complex<float> y[8];
    for (uint64_t o = 0; o < n_out; o++) {
        for (int k = 0; k < m; k++) y[k] = {};
        for (int t = 0; t < L; t++) {
            const std::complex<float>* q = z.data() + static_cast<size_t>(o + static_cast<uint64_t>(t)) * static_cast<size_t>(m);
            const float g = h[static_cast<size_t>(t)];
            for (int k = 0; k < m; k++) y[k] += q[k] * g;
        }
        for (int r = 0; r < m; r++)
            for (int k = r; k < m; k++) acc(r, k) += std::complex<double>(y[r] * std::conj(y[k]));
    }
    double tr = 0;
    for (int r = 0; r < m; r++) {
        tr += acc(r, r).real();
        for (int k = r + 1; k < m; k++) acc(k, r) = std::conj(acc(r, k));
    }
    if (!(tr > 1e-30)) return false;
    *R = acc / tr;
    return true;
}

// a sample x scale as 16 bits, rounded (truncation toward zero lost a narrow
// VFO's noise: 99 % of the samples 0 at 1 kHz)
inline int16_t s16(float v, float scale) {
    return static_cast<int16_t>(std::lrint(std::clamp(v * scale, -32767.0f, 32767.0f)));
}

}  // namespace

void TalkerDoa::set_active(bool on) {
    if (active_.exchange(on) == on) return;
    if (!on) reset();
}

void TalkerDoa::set_plugin(const std::string& p) {
    std::lock_guard<std::mutex> lk(mu_);
    plugin_ = p;
    update_want_locked();
}

// --- a plugin's longer stream (kp::Host::keep_stream) ------------------------
void TalkerDoa::keep_stream(const std::string& plugin, double want_s) {
    if (want_s > 0 && !active()) return;   // off: forget all (a switched-off plugin's queued request too)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (want_s > 0) keep_req_[plugin] = want_s;
        else keep_req_.erase(plugin);
        update_want_locked();
    }
    // kept from now on - before its first packet: a fox's first burst is
    // reported at its end, from its start
    if (want_keep_.load() > RING_S) want_blocks_ = true;
}

void TalkerDoa::update_want_locked() {
    double w = 0;
    for (const auto& [p, sec] : keep_req_)
        if (plugin_.empty() || p == plugin_) w = std::max(w, sec);
    want_keep_ = w;
}

double TalkerDoa::keep_bytes_total() {
    std::lock_guard<std::mutex> g(keep_mu);
    return keep_total;
}

TalkerDoa::~TalkerDoa() {
    std::lock_guard<std::mutex> lk(ring_mu_);
    release_keep_locked();   // (a VFO deleted: its share of the budget back)
}

// (ring_mu_ held) its share of KEEP_TOTAL_BYTES back
void TalkerDoa::release_keep_locked() {
    if (keep_bytes_ > 0) {
        std::lock_guard<std::mutex> g(keep_mu);
        keep_total = std::max(0.0, keep_total - keep_bytes_);
        keep_gen++;
    }
    keep_bytes_ = 0;
    keep_ = false;
    keep_s_ = 0;
    keep_want_ = 0;
    raw16_ = wide_;
}

// (ring_mu_ held) the stream time of a block of n samples arriving now after
// the head: the head's time plus the wall time between them - the clock goes on
// over a freed ring (no blocks while a decoder idled) and positions going back
// (a restart, a loop wrap: then ~0), never backwards
double TalkerDoa::resume_sec(size_t n, double rate) const {
    if (head_wall_ms_ == 0) return head_sec();
    const double idle = static_cast<double>(now_ms() - head_wall_ms_) / 1000.0 - (rate > 0 ? static_cast<double>(n) / rate : 0);
    return head_sec() + std::max(0.0, idle);
}

// (ring_mu_ held) the stream starts over at position pos, stream time sec
void TalkerDoa::new_epoch(uint64_t pos, double sec) {
    epoch_++;
    pos0_ = pos;
    sec0_ = sec;
    raw_lo_ = raw_hi_ = pos;
}

void TalkerDoa::reset() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        reset_locked();
        keep_req_.clear();
        want_keep_ = 0;
    }
    want_blocks_ = false;
    want_wide_ = false;
    free_ring();
}

void TalkerDoa::reset_locked() {
    frames_.clear();
    sp_frames_.clear();
    spans_.clear();
    talkers_.clear();
    packets_.clear();
    done_.clear();
    cal_.clear();
    freq_ = 0;
    dig_done_ = 0;
    dig_R_.resize(0, 0);
    dig_w_ = 0;
    pstats_ = {};
    lags_.clear();
}

// --- digital squelch -------------------------------------------------------------
void TalkerDoa::set_digital(bool on) {
    if (dig_on_.exchange(on) == on) return;
    if (on) {
        want_blocks_ = true;   // keep the stream: the confirmed pieces are cut from it
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        dig_done_ = 0;
        dig_R_.resize(0, 0);
        dig_w_ = 0;
    }
}

uint64_t TalkerDoa::ring_low() const {
    if (raw_mode_) return raw_lo_;
    if (!ring_cap_ || ring_next_ == ~0ull) return 0;
    const uint64_t newest = ring_next_ / CHUNK;
    return newest >= ring_cap_ ? (newest - ring_cap_ + 1) * CHUNK : 0;
}

void TalkerDoa::dig_add_locked(const Eigen::MatrixXcd& R, double n) {
    if (dig_R_.rows() != R.rows()) {
        dig_R_ = Eigen::MatrixXcd::Zero(R.rows(), R.cols());
        dig_w_ = 0;
    }
    dig_R_ += n * R;
    dig_w_ += n;
}

// a piece of the stream the decoder confirmed: what wasn't taken yet and is
// still held (a span is reported again as it grows; the decoder's latency is
// well under RING_S)
void TalkerDoa::dig_confirm(uint64_t a, uint64_t b) {
    if (!digital() || b <= a) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        a = std::max(a, dig_done_);
    }
    {
        std::lock_guard<std::mutex> lk(ring_mu_);
        a = std::max(a, ring_low());
    }
    if (b <= a || b - a < DIG_MIN_SAMPLES) return;
    Eigen::MatrixXcd R;
    if (!packet_cov(a, b, NAN, 0, &R)) return;   // not held (calibration, a gap)
    std::lock_guard<std::mutex> lk(mu_);
    dig_done_ = std::max(dig_done_, b);
    dig_add_locked(R, static_cast<double>(b - a));
}

// one VFO at a time remakes a granted ring keeping its samples (old and new
// ring exist together while they are copied): the transient beyond
// KEEP_TOTAL_BYTES is one VFO's old ring at most (STREAM_KEEP_BYTES)
std::atomic<bool> TalkerDoa::carry_busy_{false};

// --- packets (kp::Talker::packet) -----------------------------------------------
void TalkerDoa::free_ring() {
    std::lock_guard<std::mutex> lk(ring_mu_);
    std::vector<std::complex<float>>().swap(ring_);
    std::vector<uint64_t>().swap(ring_tag_);
    std::vector<std::complex<float>>().swap(raw_);
    std::vector<std::complex<int16_t>>().swap(wide_raw_);
    release_keep_locked();
    sec0_ = head_sec();   // (the stream clock goes on: a talker's packets after it are not 'older')
    epoch_++;
    kept_s_ = 0;
    raw_cap_ = 0;
    raw_lo_ = raw_hi_ = 0;
    raw_mode_ = false;
    wide_ = false;
    raw16_ = false;
    ring_cap_ = 0;
    ring_m_ = ring_tri_ = 0;
    ring_rate_ = 0;
    part_chunk_ = ~0ull;
    part_n_ = 0;
    ring_next_ = ~0ull;
}

void TalkerDoa::add_block(const SharedDecimator::MultiChannelDecimated& d) {
    if (d.min_samples > 0 && d.output_rate_hz > 0) {
        head_rate_.store(d.output_rate_hz, std::memory_order_relaxed);
        head_pos_.store(d.stream_pos + d.min_samples, std::memory_order_relaxed);
    }
    if (!wants_blocks()) return;
    const int m = static_cast<int>(std::min<size_t>(std::min(d.num_channels, d.channels.size()), 8));
    const size_t n = d.min_samples;
    const float rate = d.output_rate_hz;
    if (m < 2 || n == 0 || !(rate > 0)) return;
    const std::complex<float>* ch[8];
    for (int k = 0; k < m; k++) {
        if (d.channels[static_cast<size_t>(k)].samples.size() < n) return;
        ch[k] = d.channels[static_cast<size_t>(k)].samples.data();
    }
    std::lock_guard<std::mutex> lk(ring_mu_);
    if (rate <= RAW_MAX_RATE) {
        // keep the samples themselves: RING_S as floats, or what a plugin was
        // granted (kp::Host::keep_stream) - 16-bit above KEEP_FLOAT_MAX_RATE
        const double want = want_keep_.load(std::memory_order_relaxed);
        const bool same = raw_mode_ && !wide_ && m == ring_m_ && rate == ring_rate_ && raw_cap_ != 0;
        bool changed = want != keep_want_;
        if (changed && same && want > RING_S && now_ms() - keep_changed_ms_ < KEEP_CHANGE_MIN_MS)
            changed = false;   // a plugin changing its request again and again: at most every KEEP_CHANGE_MIN_MS (a withdrawal at once)
        const bool flt = rate <= KEEP_FLOAT_MAX_RATE;
        const double bpe = static_cast<double>(flt ? sizeof(std::complex<float>) : sizeof(std::complex<int16_t>));
        // the grant possible now, this VFO's own bytes counted as free (keep_mu held)
        auto grant_now = [&] {
            const double avail = std::max(0.0, KEEP_TOTAL_BYTES - keep_total + keep_bytes_ - 8.0 * m * bpe);
            // (kp::stream_grant counts 4 bytes a sample: the float ring's budget halved)
            return kp::stream_grant(want, rate, m, std::min(kp::STREAM_KEEP_BYTES, avail) * 4.0 / bpe);
        };
        // less than the VFO's own cap because the others had the budget: tried
        // again when bytes came back - only for KEEP_GROW_MIN_S more (a VFO's
        // own re-grant is no generation change: two short VFOs don't take turns
        // wiping their rings)
        bool grow = false;
        const uint64_t gen_seen = keep_gen_seen_;
        if (same && !changed && want > RING_S && keep_gen.load() != keep_gen_seen_) {
            std::lock_guard<std::mutex> gl(keep_mu);
            keep_gen_seen_ = keep_gen.load();
            if (keep_s_ + KEEP_GROW_MIN_S <= kp::stream_grant(want, rate, m)) grow = grant_now() >= keep_s_ + KEEP_GROW_MIN_S;
        }
        // a granted ring made keeping the samples held: one VFO at a time (the
        // others at a later block - a grow tried again, a request applied then)
        CarryToken carrying{carry_busy_};
        if ((grow || (same && changed)) && want > RING_S && raw_hi_ > raw_lo_) {
            bool f = false;
            carrying.held = carry_busy_.compare_exchange_strong(f, true);
            if (!carrying.held) {
                if (grow) keep_gen_seen_ = gen_seen;
                grow = false;
                changed = false;
            }
        }
        if (!same || changed || grow) {
            if (changed) keep_changed_ms_ = now_ms();
            const double old_bytes = keep_bytes_;
            double g = 0, nb = 0;
            {
                std::lock_guard<std::mutex> gl(keep_mu);
                if (want > RING_S) g = grant_now();
                nb = g > 0 ? (std::ceil(g * rate) + 1) * m * bpe : 0;
                keep_total = std::max(0.0, keep_total + nb - old_bytes);
                if (nb < old_bytes) keep_gen++;   // bytes came back: a short VFO may grow
                keep_gen_seen_ = keep_gen.load();
            }
            keep_bytes_ = nb;
            // the samples held so far stay when only the length changes (same
            // rate and antennas); else a new epoch (packets over the old: 'gap')
            std::vector<std::complex<float>> old_f;
            std::vector<std::complex<int16_t>> old_i;
            const bool carry = same && raw_hi_ > raw_lo_;
            const bool old16 = raw16_;
            const float old_sc = keep_scale_;
            const size_t old_cap = raw_cap_;
            const uint64_t old_lo = raw_lo_, old_hi = raw_hi_;
            const double hs = head_sec();
            raw_.swap(old_f);
            wide_raw_.swap(old_i);
            if (!carry) {   // nothing to keep: the old ring goes before the new one is made
                std::vector<std::complex<float>>().swap(old_f);
                std::vector<std::complex<int16_t>>().swap(old_i);
            }
            std::vector<std::complex<float>>().swap(ring_);
            std::vector<uint64_t>().swap(ring_tag_);
            ring_cap_ = 0;
            raw_mode_ = true;
            wide_ = false;
            ring_m_ = m;
            keep_want_ = want;
            keep_ = g > 0;
            keep_s_ = g;
            raw16_ = keep_ && !flt;
            raw_cap_ = static_cast<size_t>(std::ceil((keep_ ? g : RING_S) * rate)) + 1;
            if (raw16_) wide_raw_.assign(raw_cap_ * static_cast<size_t>(m), {});
            else raw_.assign(raw_cap_ * static_cast<size_t>(m), {});
            ring_made_++;
            kept_s_ = keep_ ? keep_s_ : RING_S;
            const int bwh = d.bandwidth_hz > 0 ? std::min(d.bandwidth_hz, static_cast<int>(rate)) : static_cast<int>(rate);
            keep_bw_ = bwh;
            keep_scale_ = KEEP_SCALE * static_cast<float>(bwh) / static_cast<float>(SAMPLE_RATE_HZ);
            if (carry && (!old16 || !raw16_ || old_sc == keep_scale_)) {
                // in pieces contiguous in both rings (at most 3): the same
                // storage (a grow, a shorter grant) is copied as it is; a
                // format change (the default float ring <-> a 16-bit grant at
                // one rate) converts - at most the default ring's RING_S
                const uint64_t lo = std::max(old_lo, old_hi > raw_cap_ ? old_hi - raw_cap_ : 0);
                const size_t mm = static_cast<size_t>(m);
                for (uint64_t p0 = lo; p0 < old_hi;) {
                    const size_t io = static_cast<size_t>(p0 % old_cap), in = static_cast<size_t>(p0 % raw_cap_);
                    const size_t len = static_cast<size_t>(std::min<uint64_t>(old_hi - p0, std::min(old_cap - io, raw_cap_ - in))) * mm;
                    if (old16 && raw16_) {
                        std::copy_n(old_i.data() + io * mm, len, wide_raw_.data() + in * mm);
                    } else if (!old16 && !raw16_) {
                        std::copy_n(old_f.data() + io * mm, len, raw_.data() + in * mm);
                    } else if (old16) {
                        const float inv = 1.0f / old_sc;
                        for (size_t j = 0; j < len; j++)
                            raw_[in * mm + j] = std::complex<float>(old_i[io * mm + j].real(), old_i[io * mm + j].imag()) * inv;
                    } else {
                        for (size_t j = 0; j < len; j++)
                            wide_raw_[in * mm + j] = {s16(old_f[io * mm + j].real(), keep_scale_), s16(old_f[io * mm + j].imag(), keep_scale_)};
                    }
                    p0 += len / mm;
                }
                raw_lo_ = lo;
                raw_hi_ = old_hi;
            } else {
                new_epoch(d.stream_pos, std::max(hs, resume_sec(n, rate)));
            }
            ring_rate_ = rate;
        }
        if (d.stream_pos != raw_hi_) {   // a gap / positions jumped: start over
            const double hs = head_sec();
            const double gap = d.stream_pos > raw_hi_ ? static_cast<double>(d.stream_pos - raw_hi_) / rate : 0;
            new_epoch(d.stream_pos, std::max(hs + gap, resume_sec(n, rate)));
        }
        head_wall_ms_ = now_ms();
        if (raw16_) {
            // 16-bit: the decimator's passband gain (~2.4 MHz / the width)
            // divided out, so the tuner's full scale is KEEP_SCALE counts at
            // every width (an 8-bit input can't drive it past ~2.5 x); rounded
            const int bwh = d.bandwidth_hz > 0 ? std::min(d.bandwidth_hz, static_cast<int>(rate)) : static_cast<int>(rate);
            if (bwh != keep_bw_) {   // another scale: the samples held are of the old one - start over
                keep_bw_ = bwh;
                keep_scale_ = KEEP_SCALE * static_cast<float>(bwh) / static_cast<float>(SAMPLE_RATE_HZ);
                new_epoch(d.stream_pos, head_sec());
            }
            const float sc = keep_scale_;
            size_t slot = static_cast<size_t>(d.stream_pos % raw_cap_);
            for (size_t i = 0; i < n; i++) {
                std::complex<int16_t>* q = wide_raw_.data() + slot * static_cast<size_t>(m);
                for (int k = 0; k < m; k++) q[k] = {s16(ch[k][i].real(), sc), s16(ch[k][i].imag(), sc)};
                if (++slot == raw_cap_) slot = 0;
            }
        } else {
            for (size_t i = 0; i < n; i++) {
                std::complex<float>* q = raw_.data() + ((d.stream_pos + i) % raw_cap_) * static_cast<size_t>(m);
                for (int k = 0; k < m; k++) q[k] = ch[k][i];
            }
        }
        raw_hi_ = d.stream_pos + n;
        if (raw_hi_ - raw_lo_ > raw_cap_) raw_lo_ = raw_hi_ - raw_cap_;
        return;
    }
    if (want_wide_.load(std::memory_order_relaxed)) {
        // narrow channels in a wide VFO (ISM devices in 2.4 MHz): the samples
        // themselves too, 16-bit, for WIDE_RING_S
        if (!raw_mode_ || !wide_ || m != ring_m_ || rate != ring_rate_ || raw_cap_ == 0) {
            release_keep_locked();
            std::vector<std::complex<float>>().swap(ring_);
            std::vector<uint64_t>().swap(ring_tag_);
            std::vector<std::complex<float>>().swap(raw_);
            ring_cap_ = 0;
            const double hs = head_sec();
            raw_mode_ = true;
            wide_ = true;
            raw16_ = true;
            ring_m_ = m;
            ring_rate_ = rate;
            raw_cap_ = static_cast<size_t>(std::ceil(WIDE_RING_S * rate)) + 1;
            wide_raw_.assign(raw_cap_ * static_cast<size_t>(m), {});
            ring_made_++;
            kept_s_ = WIDE_RING_S;
            new_epoch(d.stream_pos, hs);
        }
        if (d.stream_pos != raw_hi_) new_epoch(d.stream_pos, head_sec());   // a gap: start over
        size_t slot = static_cast<size_t>(d.stream_pos % raw_cap_);
        for (size_t i = 0; i < n; i++) {
            std::complex<int16_t>* q = wide_raw_.data() + slot * static_cast<size_t>(m);
            for (int k = 0; k < m; k++) q[k] = {s16(ch[k][i].real(), WIDE_SCALE), s16(ch[k][i].imag(), WIDE_SCALE)};
            if (++slot == raw_cap_) slot = 0;
        }
        raw_hi_ = d.stream_pos + n;
        if (raw_hi_ - raw_lo_ > raw_cap_) raw_lo_ = raw_hi_ - raw_cap_;
        return;
    }
    if (raw_mode_) {
        release_keep_locked();
        sec0_ = head_sec();
        epoch_++;
        std::vector<std::complex<float>>().swap(raw_);
        std::vector<std::complex<int16_t>>().swap(wide_raw_);
        raw_cap_ = 0;
        raw_mode_ = false;
        wide_ = false;
        raw16_ = false;
        ring_cap_ = 0;
    }
    if (m != ring_m_ || rate != ring_rate_ || ring_cap_ == 0) {
        ring_m_ = m;
        ring_tri_ = m * (m + 1) / 2;
        ring_rate_ = rate;
        ring_cap_ = static_cast<size_t>(std::ceil(RING_S * rate / CHUNK)) + 2;
        ring_.assign(ring_cap_ * static_cast<size_t>(ring_tri_), {});
        ring_tag_.assign(ring_cap_, 0);
        part_.assign(static_cast<size_t>(ring_tri_), {});
        part_chunk_ = ~0ull;
        part_n_ = 0;
        kept_s_ = RING_S;
    }
    if (d.stream_pos != ring_next_) part_chunk_ = ~0ull;   // a gap: the chunk in progress is incomplete
    ring_next_ = d.stream_pos + n;
    std::complex<float>* acc = part_.data();
    size_t i = 0;
    while (i < n) {
        const uint64_t p = d.stream_pos + i;
        const uint64_t c = p / CHUNK;
        const int at = static_cast<int>(p % CHUNK);
        if (c != part_chunk_) {
            if (at != 0) {   // joined mid-chunk: start with the next one
                i += static_cast<size_t>(CHUNK - at);
                continue;
            }
            part_chunk_ = c;
            part_n_ = 0;
            std::fill(part_.begin(), part_.end(), std::complex<float>{});
        }
        const size_t take = std::min(n - i, static_cast<size_t>(CHUNK - at));
        for (size_t s = i; s < i + take; s++) {
            std::complex<float> x[8];
            for (int k = 0; k < m; k++) x[k] = ch[k][s];
            int idx = 0;
            for (int a = 0; a < m; a++)
                for (int b = a; b < m; b++) acc[idx++] += x[a] * std::conj(x[b]);
        }
        part_n_ += static_cast<int>(take);
        i += take;
        if (part_n_ == CHUNK) {
            const size_t slot = static_cast<size_t>(c % ring_cap_);
            std::copy(part_.begin(), part_.end(), ring_.begin() + static_cast<long>(slot * static_cast<size_t>(ring_tri_)));
            ring_tag_[slot] = c + 1;
            part_chunk_ = ~0ull;
        }
    }
}

bool TalkerDoa::packet_cov(uint64_t a, uint64_t b, double freq, double bw, Eigen::MatrixXcd* R, char* why,
                           double* lag_s, CutInfo* cut) const {
    std::unique_lock<std::mutex> lk(ring_mu_);
    char w = 'x';
    if (!why) why = &w;
    if (lag_s) {
        const uint64_t head = raw_mode_ ? raw_hi_ : ring_next_ != ~0ull ? ring_next_ : 0;
        *lag_s = head && ring_rate_ > 0 ? (static_cast<double>(head) - static_cast<double>(b)) / ring_rate_ : NAN;
    }
    if (cut) {
        cut->granted = raw_mode_ && keep_;
        cut->kept = kept_s_.load(std::memory_order_relaxed);
        cut->epoch = epoch_;
        cut->ts = raw_mode_ && ring_rate_ > 0 ? sec0_ + (static_cast<double>(a) - static_cast<double>(pos0_)) / ring_rate_ : 0;
    }
    if (raw_mode_) return wide_ ? packet_cov_wide(a, b, freq, bw, R, why) : packet_cov_raw(lk, a, b, freq, bw, R, why);
    if (!ring_cap_) {
        *why = 'g';
        return false;
    }
    const uint64_t c0 = (a + CHUNK - 1) / CHUNK, c1 = b / CHUNK;   // chunks entirely inside
    if (c1 < c0 + MIN_PACKET_CHUNKS || c1 - c0 >= ring_cap_) return false;
    std::vector<std::complex<double>> sum(static_cast<size_t>(ring_tri_));
    for (uint64_t c = c0; c < c1; c++) {
        const size_t slot = static_cast<size_t>(c % ring_cap_);
        if (ring_tag_[slot] != c + 1) {   // not taken (calibration, gap) or overwritten
            const uint64_t newest = ring_next_ == ~0ull ? 0 : ring_next_ / CHUNK;
            *why = c >= newest ? 'e' : c + ring_cap_ <= newest ? 'l' : 'g';
            return false;
        }
        const std::complex<float>* q = ring_.data() + slot * static_cast<size_t>(ring_tri_);
        for (int k = 0; k < ring_tri_; k++) sum[static_cast<size_t>(k)] += std::complex<double>(q[k]);
    }
    const int m = ring_m_;
    R->resize(m, m);
    int idx = 0;
    double tr = 0;
    for (int i = 0; i < m; i++)
        for (int j = i; j < m; j++) {
            const std::complex<double> v = sum[static_cast<size_t>(idx++)];
            (*R)(i, j) = v;
            (*R)(j, i) = std::conj(v);
            if (i == j) tr += v.real();
        }
    if (!(tr > 1e-30)) return false;
    *R /= tr;
    return true;
}

// Raw mode (ring_mu_ held): the packet's samples of every antenna; with a
// channel, each antenna is mixed down by freq and low-pass filtered (Hamming
// windowed sinc, cut-off bw / 2, taps ~ 3 fs / bw), the filter's run-in taken
// from the samples before the packet
// why [a - half, b + half) isn't in the raw ring (ring_mu_ held)
char TalkerDoa::raw_miss(uint64_t a, uint64_t b, uint64_t half) const {
    if (b + half > raw_hi_) return 'e';
    (void)a;
    return raw_hi_ - raw_lo_ >= raw_cap_ ? 'l' : 'g';   // gone from a full ring / it started after a
}

bool TalkerDoa::packet_cov_raw(std::unique_lock<std::mutex>& lk, uint64_t a, uint64_t b, double freq, double bw,
                               Eigen::MatrixXcd* R, char* why) const {
    const int m = ring_m_;
    if (!raw_cap_ || m < 2 || b <= a) {
        *why = raw_cap_ ? 'x' : 'g';
        return false;
    }
    const bool filt = is_finite_value(freq) && bw > 0 && bw < ring_rate_;
    if (filt && narrow_channel(ring_rate_, bw))
        return raw16_ ? narrow_cov(wide_raw_.data(), raw_cap_, m, raw_lo_, raw_hi_, a, b, freq, bw, ring_rate_, R, why)
                      : narrow_cov(raw_.data(), raw_cap_, m, raw_lo_, raw_hi_, a, b, freq, bw, ring_rate_, R, why);
    int L = 0;
    std::vector<float> h;
    if (filt) {
        L = std::clamp(2 * static_cast<int>(std::ceil(3.0 * ring_rate_ / bw)) + 1, 15, 401);
        h.resize(static_cast<size_t>(L));
        const double fc = bw / 2 / ring_rate_;
        double sum = 0;
        for (int i = 0; i < L; i++) {
            const double x = i - (L - 1) / 2.0;
            const double sinc = x == 0 ? 2 * fc : std::sin(2 * M_PI * fc * x) / (M_PI * x);
            h[static_cast<size_t>(i)] = static_cast<float>(sinc * (0.54 - 0.46 * std::cos(2 * M_PI * i / (L - 1))));
            sum += h[static_cast<size_t>(i)];
        }
        for (auto& v : h) v = static_cast<float>(v / sum);
    }
    const uint64_t half = static_cast<uint64_t>(L / 2);
    if (a < raw_lo_ + half || b + half > raw_hi_) {
        *why = raw_miss(a, b, half);
        return false;
    }
    const size_t n = static_cast<size_t>(b - a);
    // the packet's samples (+ the filter's margins). With a channel they are
    // copied out and the filter runs without the lock: the pipeline's
    // add_block waits on it (a 0.24 s packet at 300 kHz through 151 taps is
    // ~50 M multiply-adds - a whole burst of them reported at once)
    const uint64_t s0 = a - half;
    const size_t ns = n + 2 * static_cast<size_t>(half);
    const double rate = ring_rate_;
    const bool strided = keep_;
    std::vector<std::complex<float>> x(ns * static_cast<size_t>(m));
    if (raw16_) {
        for (size_t i = 0; i < ns; i++) {
            const std::complex<int16_t>* q = wide_raw_.data() + ((s0 + i) % raw_cap_) * static_cast<size_t>(m);
            for (int k = 0; k < m; k++)
                x[i * static_cast<size_t>(m) + static_cast<size_t>(k)] = {static_cast<float>(q[k].real()), static_cast<float>(q[k].imag())};
        }
    } else {
        for (size_t i = 0; i < ns; i++) {
            const std::complex<float>* q = raw_.data() + ((s0 + i) % raw_cap_) * static_cast<size_t>(m);
            std::copy(q, q + m, x.begin() + static_cast<std::ptrdiff_t>(i * static_cast<size_t>(m)));
        }
    }
    if (filt) lk.unlock();
    Eigen::MatrixXcd acc = Eigen::MatrixXcd::Zero(m, m);
    std::vector<std::complex<float>> y(static_cast<size_t>(m));
    if (filt && strided) {
        // a granted stream (a whole burst comes at once: the decoder's worker
        // must not stall - it would drop its queue): the low-pass shifted to
        // the channel (complex taps; the mixing's phase is common to every
        // antenna, the covariance doesn't see it) evaluated every rate / bw
        // samples: the channel's own (complex) rate, every independent point
        // (bearings as from every sample: rms within 1.7 %, medians equal -
        // every rate / (2 bw) took 1.9 - 4.3 x the time for no measurable gain)
        const size_t step = std::max<size_t>(1, static_cast<size_t>(rate / bw));
        const double wv = -2 * M_PI * freq / rate;
        // (h x a unit phasor, not std::polar(h, .): the sinc has negative taps
        // and libc++'s polar gives NaN for a negative magnitude - macOS)
        std::vector<std::complex<float>> g(static_cast<size_t>(L));
        for (int t = 0; t < L; t++)
            g[static_cast<size_t>(t)] = h[static_cast<size_t>(t)] * std::polar(1.0f, static_cast<float>(std::remainder(wv * t, 2 * M_PI)));
        std::complex<double> A[36] = {};   // the upper triangle (m <= 8)
        for (size_t i = 0; i < n; i += step) {
            std::complex<float> yk[8] = {};
            const std::complex<float>* q = x.data() + i * static_cast<size_t>(m);
            for (int t = 0; t < L; t++, q += m) {
                const std::complex<float> gt = g[static_cast<size_t>(t)];
                for (int k = 0; k < m; k++) yk[k] += q[k] * gt;
            }
            int idx = 0;
            for (int r = 0; r < m; r++)
                for (int c = r; c < m; c++) A[idx++] += std::complex<double>(yk[r] * std::conj(yk[c]));
        }
        int idx = 0;
        for (int r = 0; r < m; r++)
            for (int c = r; c < m; c++) acc(r, c) = A[idx++];
    } else {
        // mixed to the channel
        if (filt) {
            const double w = -2 * M_PI * freq / rate;
            for (size_t i = 0; i < ns; i++) {
                const std::complex<float> rot = std::polar(1.0f, static_cast<float>(std::remainder(w * static_cast<double>(s0 + i), 2 * M_PI)));
                for (int k = 0; k < m; k++) x[i * static_cast<size_t>(m) + static_cast<size_t>(k)] *= rot;
            }
        }
        for (size_t i = 0; i < n; i++) {
            if (filt) {
                std::fill(y.begin(), y.end(), std::complex<float>{});
                for (int t = 0; t < L; t++) {
                    const std::complex<float>* q = x.data() + (i + static_cast<size_t>(t)) * static_cast<size_t>(m);
                    const float gg = h[static_cast<size_t>(L - 1 - t)];
                    for (int k = 0; k < m; k++) y[static_cast<size_t>(k)] += q[k] * gg;
                }
            } else {
                for (int k = 0; k < m; k++) y[static_cast<size_t>(k)] = x[i * static_cast<size_t>(m) + static_cast<size_t>(k)];
            }
            for (int r = 0; r < m; r++)
                for (int c = r; c < m; c++)
                    acc(r, c) += std::complex<double>(y[static_cast<size_t>(r)] * std::conj(y[static_cast<size_t>(c)]));
        }
    }
    double tr = 0;
    for (int r = 0; r < m; r++) {
        tr += acc(r, r).real();
        for (int c = r + 1; c < m; c++) acc(c, r) = std::conj(acc(r, c));
    }
    if (!(tr > 1e-30)) return false;
    *R = acc / tr;
    return true;
}

// Wide raw mode (ring_mu_ held): 16-bit samples of a VFO above RAW_MAX_RATE.
// With a channel: the low-pass of packet_cov_raw shifted to freq (complex
// taps h[t] e^(-i w t)) - the same as mixing every antenna down first, up to
// a phase common to all antennas, which the covariance doesn't see -
// evaluated at <= WIDE_MAX_OUT points spread evenly over the packet, at most
// one per rate / (3 bw) samples. Without one: <= WIDE_MAX_PLAIN samples
// spread over it (the covariance of the whole band, as the chunk ring)
bool TalkerDoa::packet_cov_wide(uint64_t a, uint64_t b, double freq, double bw, Eigen::MatrixXcd* R, char* why) const {
    const int m = ring_m_;
    if (!raw_cap_ || m < 2 || b <= a) {
        *why = raw_cap_ ? 'x' : 'g';
        return false;
    }
    const double rate = ring_rate_;
    const bool filt = is_finite_value(freq) && bw > 0 && bw < rate;
    if (filt && narrow_channel(rate, bw))
        return narrow_cov(wide_raw_.data(), raw_cap_, m, raw_lo_, raw_hi_, a, b, freq, bw, rate, R, why);
    std::vector<std::complex<float>> g(1, {1, 0});
    if (filt) {
        const int L = std::clamp(2 * static_cast<int>(std::ceil(3.0 * rate / bw)) + 1, 15, 401);
        std::vector<double> h(static_cast<size_t>(L));
        const double fc = bw / 2 / rate, w = -2 * M_PI * freq / rate;
        double sum = 0;
        for (int i = 0; i < L; i++) {
            const double x = i - (L - 1) / 2.0;
            const double sinc = x == 0 ? 2 * fc : std::sin(2 * M_PI * fc * x) / (M_PI * x);
            h[static_cast<size_t>(i)] = sinc * (0.54 - 0.46 * std::cos(2 * M_PI * i / (L - 1)));
            sum += h[static_cast<size_t>(i)];
        }
        g.resize(static_cast<size_t>(L));
        for (int i = 0; i < L; i++)
            g[static_cast<size_t>(i)] = static_cast<float>(h[static_cast<size_t>(i)] / sum) *
                                        std::polar(1.0f, static_cast<float>(std::remainder(w * i, 2 * M_PI)));
    }
    const int L = static_cast<int>(g.size());
    const uint64_t half = static_cast<uint64_t>(L / 2);
    if (a < raw_lo_ + half || b + half > raw_hi_) {
        *why = raw_miss(a, b, half);
        return false;
    }
    const uint64_t n = b - a;
    const uint64_t step = filt ? std::max<uint64_t>(1, static_cast<uint64_t>(rate / (3 * bw))) : 1;
    const uint64_t n_out = std::max<uint64_t>(1, std::min((n + step - 1) / step, filt ? WIDE_MAX_OUT : WIDE_MAX_PLAIN));
    const double spacing = static_cast<double>(n) / static_cast<double>(n_out);
    Eigen::MatrixXcd acc = Eigen::MatrixXcd::Zero(m, m);
    std::complex<float> y[8];
    for (uint64_t o = 0; o < n_out; o++) {
        const uint64_t c = a + static_cast<uint64_t>((static_cast<double>(o) + 0.5) * spacing);
        size_t slot = static_cast<size_t>((c - half) % raw_cap_);
        for (int k = 0; k < m; k++) y[k] = {};
        for (int t = 0; t < L; t++) {
            const std::complex<int16_t>* q = wide_raw_.data() + slot * static_cast<size_t>(m);
            const std::complex<float> gt = g[static_cast<size_t>(t)];
            for (int k = 0; k < m; k++) y[k] += gt * std::complex<float>(q[k].real(), q[k].imag());
            if (++slot == raw_cap_) slot = 0;
        }
        for (int r = 0; r < m; r++)
            for (int k = r; k < m; k++) acc(r, k) += std::complex<double>(y[r] * std::conj(y[k]));
    }
    double tr = 0;
    for (int r = 0; r < m; r++) {
        tr += acc(r, r).real();
        for (int k = r + 1; k < m; k++) acc(k, r) = std::conj(acc(r, k));
    }
    if (!(tr > 1e-30)) return false;
    *R = acc / tr;
    return true;
}

void TalkerDoa::add_packet(const dig::TalkerSpan& s) {
    Eigen::MatrixXcd R;
    char why = 'x';
    double lag = NAN;
    CutInfo cut;
    bool ok = false;
    const bool coded = s.cov_m >= 2 && s.cov.size() == static_cast<size_t>(s.cov_m * s.cov_m);
    if (coded) {
        // the plugin's own covariance of the packet (separation by code): no
        // stream needed - and none kept for it
        const int m = s.cov_m;
        R.resize(m, m);
        for (int i = 0; i < m; i++)
            for (int j = 0; j < m; j++) R(i, j) = s.cov[static_cast<size_t>(i * m + j)];
        R = 0.5 * (R + R.adjoint().eval());   // Hermitian (text round trip)
        const double tr = R.trace().real();
        ok = tr > 1e-30;
        if (ok) R /= tr;
        // (its air time as a ring packet's: the stream's newest sample now minus its end - the plugin's stream
        // positions; a report without them, or one past the stream, keeps the report's time)
        const uint64_t hp = head_pos_.load(std::memory_order_relaxed);
        const float hr = head_rate_.load(std::memory_order_relaxed);
        if (hp && hr > 0 && s.end > 0 && s.end <= hp) {
            const double l = static_cast<double>(hp - s.end) / hr;
            if (l <= 60) lag = l;
        }
    } else {
        want_blocks_ = true;   // the stream is kept from now on (this first packet may come too early)
        if (is_finite_value(s.freq_hz) && s.bw_hz > 0 && s.bw_hz <= WIDE_CHAN_MAX_BW) want_wide_ = true;
        ok = packet_cov(s.start, s.end, s.freq_hz, s.bw_hz, &R, &why, &lag, &cut);
    }
    uint64_t low = 0;   // the oldest stream position still kept: older committed packets can't overlap a new one
    if (cut.granted) {
        std::lock_guard<std::mutex> rl(ring_mu_);
        low = ring_low();
    }
    const int64_t t = now_ms();
    std::lock_guard<std::mutex> lk(mu_);
    last_packet_ms_ = t;
    pstats_.in++;
    if (coded) pstats_.coded++;
    if (is_finite_value(lag)) {
        pstats_.lag_last_s = lag;
        lags_.emplace_back(t, lag);
        while (lags_.size() > 2000 || t - lags_.front().first > 60000) lags_.pop_front();
    }
    if (!ok) {
        packet_drop_locked(s.id, why, lag, t);
        return;
    }
    if (digital()) dig_add_locked(R, static_cast<double>(s.end - s.start));
    Packet p{s.plugin, s.id, s.label, s.start, s.end, s.rate, s.freq_hz, s.bw_hz, s.avg_s, std::move(R), t, false,
             s.lat, s.lon, s.alt_m, s.keep_s};
    p.lag = lag;
    p.coded = coded;
    p.granted = cut.granted && !coded;
    p.label_private = s.label_private;
    // overlapping another talker's packet on the same channel (both decoded
    // through each other): neither holds one talker's signal alone - unless
    // its covariance came by code (that one holds its own transmitter; the
    // other, cut from the stream, still holds both)
    auto same_channel = [](double f1, double b1, double f2, double b2) {
        if (!is_finite_value(f1) || !is_finite_value(f2)) return true;
        return std::fabs(f1 - f2) < 0.5 * std::max(b1, b2) + 1;
    };
    if (!p.granted) {
        // the default stream (every plugin that didn't ask for a longer one):
        // packets come in stream order, so an overlapping one is among the
        // latest - nothing is kept once committed
        int k = 0;
        for (auto it = packets_.rbegin(); it != packets_.rend() && k < 64; ++it, ++k)
            if (it->a < p.b && p.a < it->b && it->id != p.id && same_channel(it->freq, it->bw, p.freq, p.bw)) {
                if (!it->coded) it->bad = true;
                if (!p.coded) p.bad = true;
            }
        packets_.push_back(std::move(p));
        while (packets_.size() > 20000) packets_.pop_front();
        return;
    }
    // a granted longer stream: its samples' wall-clock times are the report
    // less how far the stream was past its end (a packet reported 20 s late
    // is a packet of 20 s ago); its stream time continues over rate changes
    p.ts = cut.ts;
    p.kept = cut.kept;
    p.epoch = cut.epoch;
    p.t1_ms = t - (is_finite_value(lag) && lag > 0 ? static_cast<int64_t>(std::llround(lag * 1000)) : 0);
    p.t0_ms = p.t1_ms - (s.rate > 0 ? static_cast<int64_t>(std::llround(static_cast<double>(s.end - s.start) / s.rate * 1000)) : 0);
    // Overlaps whenever it is reported: against the packets waiting
    // PACKET_HOLD_MS and against those committed already (a packet reported
    // seconds late - the morse plugin's whole carrier at the end of a burst) -
    // a committed one is taken out of its talker's sum again
    int k = 0;
    for (auto it = packets_.rbegin(); it != packets_.rend() && k < 4096; ++it, ++k)
        if (it->a < p.b && p.a < it->b && it->id != p.id && (!it->granted || it->epoch == p.epoch) &&
            same_channel(it->freq, it->bw, p.freq, p.bw)) {
            if (!it->coded) it->bad = true;
            p.bad = true;
        }
    if (low) prune_done_locked(low, p.epoch);
    // (one dropped or taken out already still counts: it overlapped this one as well)
    for (auto& d : done_)
        if (d.epoch == p.epoch && d.a < p.b && p.a < d.b && d.id != p.id && same_channel(d.freq, d.bw, p.freq, p.bw)) {
            p.bad = true;
            if (!d.coded && !d.gone) withdraw_locked(d, t);
        }
    packets_.push_back(std::move(p));
    while (packets_.size() > 20000) packets_.pop_front();
}

// the committed packets that lie entirely before the stream kept (no new
// packet can overlap them any more), and the oldest past KEPT_PACKETS
void TalkerDoa::prune_done_locked(uint64_t low, uint64_t epoch) {
    std::erase_if(done_, [low, epoch](const Done& d) { return d.epoch != epoch || d.b <= low; });
    while (done_.size() > KEPT_PACKETS) done_.pop_front();
}

// a committed packet out of its talker's sum again (a late packet of another
// talker overlapped it): its weight now is exp(-(newest - its time) / avg_s),
// as the sum's decay left it
void TalkerDoa::withdraw_locked(Done& d, int64_t now) {
    d.gone = true;
    auto it = talkers_.find(d.id);
    if (it != talkers_.end() && it->second.info.packet && it->second.R.rows() == d.R.rows()) {
        Talker& tk = it->second;
        const double k = std::exp(-std::max(0.0, tk.last_s - d.ts) / std::max(1e-3, tk.info.avg_s));
        tk.R -= k * d.R;
        tk.w -= k;
        if (tk.w < 1e-6) {   // nothing of it left: no bearing
            tk.R.setZero();
            tk.w = 0;
            tk.info.spec.clear();
            tk.info.doa = -1;
            tk.info.conf = 0;
        }
        tk.info.tx = std::max(0, tk.info.tx - 1);
        tk.info.frames = std::max(0, tk.info.frames - 1);
        tk.info.tx_frames = static_cast<int>(std::lround(tk.w));
        tk.dirty = true;
        tk.computed_ms = 0;   // its bearing again at the next update
        if (tk.info.tx == 0) talkers_.erase(it);   // nothing of it left: no row
    }
    if (pstats_.ok) pstats_.ok--;
    packet_drop_locked(d.id, 'o', NAN, now);
}

void TalkerDoa::packet_drop_locked(const std::string& id, char why, double lag_s, int64_t t) {
    switch (why) {
        case 'l': pstats_.late++; break;
        case 'g': pstats_.gap++; break;
        case 'e': pstats_.early++; break;
        case 'o': pstats_.overlap++; break;
        default: pstats_.other++; break;
    }
    pstats_.drops.push_back({id, why, lag_s, t});
    if (pstats_.drops.size() > DROPS_KEPT) pstats_.drops.erase(pstats_.drops.begin());
}

PacketStats TalkerDoa::packet_stats() const {
    PacketStats o;
    std::vector<double> v;
    {
        std::lock_guard<std::mutex> lk(mu_);
        o = pstats_;
        const int64_t t = now_ms();
        for (const auto& [when, lag] : lags_)
            if (t - when <= 60000) v.push_back(lag);
    }
    if (!v.empty()) {
        std::sort(v.begin(), v.end());
        o.lag_med_s = v[v.size() / 2];
        o.lag_max_s = v.back();
    }
    std::lock_guard<std::mutex> rl(ring_mu_);
    if (ring_rate_ > 0)
        o.ring_s = raw_mode_ ? static_cast<double>(raw_cap_) / ring_rate_
                             : static_cast<double>(ring_cap_) * CHUNK / ring_rate_;
    return o;
}

void TalkerDoa::commit_packet_locked(Packet& p, int64_t now) {
    // a packet from a known position: the array calibration's material
    if (is_finite_value(p.lat) && array_cal::collecting() && cal_.size() < 4000)
        cal_.push_back({p.id, p.R, p.lat, p.lon, p.alt_m});
    Talker& tk = talkers_[p.id];
    if (tk.info.id.empty()) {
        tk.info.id = p.id;
        tk.info.first_ms = p.granted ? std::min(now, p.t0_ms) : now;
    }
    tk.info.packet = true;
    tk.info.avg_s = p.avg > 0 ? p.avg : PACKET_TAU_S;
    tk.info.keep_s = p.keep;
    tk.info.plugin = p.plugin;
    tk.coded = p.coded;
    if (!p.label.empty()) {
        tk.info.label = p.label;
        tk.info.label_private = p.label_private;
    }
    // a talker moving between the default and a granted stream (a grant comes
    // or goes): their clocks don't compare - the old sum decays by the wall
    // time between its newest samples and this packet's, the clock restarts
    // at this packet (weight 1)
    const int clk = p.granted ? 1 : 0;
    const int64_t pw = p.granted ? p.t1_ms : p.stamp_ms;
    const int64_t wall_before = tk.wall_ms;
    const bool other_clock = tk.clk >= 0 && tk.clk != clk && tk.R.rows() == p.R.rows();
    if (other_clock) {
        const double k = std::exp(-static_cast<double>(std::max<int64_t>(0, pw - tk.wall_ms)) / 1000.0 / tk.info.avg_s);
        tk.R *= k;
        tk.w *= k;
        tk.last_s = p.granted ? p.ts : static_cast<double>(p.a) / p.rate;
    }
    tk.clk = clk;
    tk.wall_ms = std::max(tk.wall_ms, pw);
    // (the bearing history's time of its next bearing: when its newest packet was on the air - reported lag s
    // after its end in the stream, as the stream's newest sample is now. Both streams: the default stream's
    // packets returned below before this was reached since the granted stream came in - no packet talker of
    // the default stream had a point in the history)
    const int64_t air = p.stamp_ms - (is_finite_value(p.lag) && p.lag > 0 ? static_cast<int64_t>(std::llround(p.lag * 1000)) : 0);
    tk.air_ms = std::max(tk.air_ms, air);
    tk.npk++;
    if (!p.granted) {
        // the default stream: summed by stream time as it comes
        const double ts = static_cast<double>(p.a) / p.rate;
        if (tk.R.rows() != p.R.rows()) {
            tk.R = Eigen::MatrixXcd::Zero(p.R.rows(), p.R.cols());
            tk.w = 0;
            tk.last_s = ts;
        } else if (ts > tk.last_s) {
            const double k = std::exp(-(ts - tk.last_s) / tk.info.avg_s);
            tk.R *= k;
            tk.w *= k;
        }
        tk.R += p.R;
        tk.w += 1;
        tk.last_s = std::max(tk.last_s, ts);
        tk.info.tx++;
        tk.info.frames++;
        tk.info.tx_frames = static_cast<int>(std::lround(tk.w));
        if (!tk.info.tx_start_ms) tk.info.tx_start_ms = p.stamp_ms;
        tk.info.tx_end_ms = p.stamp_ms;
        tk.info.last_ms = now;
        tk.open_ms = now;
        tk.dirty = true;
        return;
    }
    tk.late = true;
    // a granted stream: summed by its stream time (CutInfo::ts - continuous
    // over rate changes): the sum decays by exp(-dt / avg_s) as the talker's
    // newest packet moves on; a packet older than that (reported late - the
    // morse plugin's whole carrier once the callsign was read) goes in with
    // the weight it would have now had it come in order. Older than the
    // stream kept (+ the queue's lead) it can't be a late packet: the clock
    // jumped (the stream started over, the talker's earlier packets came from
    // the default stream) - the decay clock restarts at it
    const double ts = p.ts;
    double wgt = 1;
    if (tk.R.rows() != p.R.rows()) {
        tk.R = Eigen::MatrixXcd::Zero(p.R.rows(), p.R.cols());
        tk.w = 0;
        tk.last_s = ts;
    } else if (ts > tk.last_s) {
        const double k = std::exp(-(ts - tk.last_s) / tk.info.avg_s);
        tk.R *= k;
        tk.w *= k;
    } else if (tk.last_s - ts > p.kept + kp::STREAM_MARGIN_S) {
        // (no late packet is that late: decayed by the wall time instead)
        const double k = std::exp(-static_cast<double>(std::max<int64_t>(0, pw - wall_before)) / 1000.0 / tk.info.avg_s);
        tk.R *= k;
        tk.w *= k;
        tk.last_s = ts;
    } else {
        wgt = std::exp(-(tk.last_s - ts) / tk.info.avg_s);
    }
    tk.R += wgt * p.R;
    tk.w += wgt;
    tk.last_s = std::max(tk.last_s, ts);
    tk.info.tx++;
    tk.info.frames++;
    tk.info.tx_frames = static_cast<int>(std::lround(tk.w));
    // times = its samples' (t0_ms .. t1_ms): a late packet is of then, not of now
    if (!tk.info.tx_start_ms || p.t0_ms < tk.info.tx_start_ms) tk.info.tx_start_ms = p.t0_ms;
    tk.info.tx_end_ms = std::max(tk.info.tx_end_ms, p.t1_ms);
    tk.info.last_ms = std::max(tk.info.last_ms, p.t1_ms);
    tk.open_ms = std::max(tk.open_ms, p.t1_ms);
    tk.dirty = true;
    // kept while the stream still holds its samples: a late packet of another
    // talker overlapping it takes it out again (withdraw_locked)
    done_.push_back({p.id, p.a, p.b, p.rate, p.freq, p.bw, ts, p.R, p.coded, false, p.epoch});
    while (done_.size() > KEPT_PACKETS) done_.pop_front();
}

void TalkerDoa::add_spatial(const dig::SpatialReport& s) {
    if (!s.remove && !active()) return;   // off: forget all (a switched-off plugin's queued reports too)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!plugin_.empty() && s.plugin != plugin_) return;   // the VFO's previous plugin
    }
    if (s.remove) {
        // the plugin dropped it (lost / separation off): gone now, not after SPATIAL_TTL_MS
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = talkers_.begin(); it != talkers_.end();)
            if (it->second.info.spatial && it->second.info.plugin == s.plugin && (s.id.empty() || it->first == s.id))
                it = talkers_.erase(it);
            else ++it;
        // its reports not yet run as mobile DF records too
        std::erase_if(sp_frames_, [&](const SpFrame& f) { return s.id.empty() || f.id == s.id; });
        return;
    }
    const int m = s.m;
    if (!active() || s.id.empty() || m < 2 || s.cov.size() != static_cast<size_t>(m * m) || !(s.rate > 0)) return;
    Eigen::MatrixXcd R(m, m);
    double tr = 0;
    for (int i = 0; i < m; i++)
        for (int j = 0; j < m; j++) R(i, j) = s.cov[static_cast<size_t>(i * m + j)];
    R = 0.5 * (R + R.adjoint().eval());   // Hermitian (text round trip)
    for (int i = 0; i < m; i++) tr += R(i, i).real();
    if (!(tr > 1e-30)) return;
    R /= tr;
    const int64_t t = now_ms();
    std::lock_guard<std::mutex> lk(mu_);
    Talker& tk = talkers_[s.id];
    if (tk.info.id.empty()) {
        tk.info.id = s.id;
        tk.info.first_ms = t;
    }
    tk.info.spatial = true;
    tk.info.plugin = s.plugin;
    if (!s.label.empty()) {
        tk.info.label = s.label;
        tk.info.label_private = s.label_private;
    }
    tk.info.sp_delay_us = is_finite_value(s.delay_us) ? s.delay_us : 0;
    tk.info.sp_db = is_finite_value(s.power_db) ? s.power_db : 0;
    tk.info.sp_snr = is_finite_value(s.snr_db) ? s.snr_db : 0;
    tk.info.sp_ref = s.ref;
    tk.info.avg_s = s.avg_s > 0 ? s.avg_s : SPATIAL_AVG_S;
    // averaged over avg_s of stream time (like packet talkers)
    const double ts = static_cast<double>(s.start) / s.rate;
    if (tk.R.rows() != m) {
        tk.R = Eigen::MatrixXcd::Zero(m, m);
        tk.w = 0;
        tk.last_s = ts;
    } else if (ts > tk.last_s) {
        const double k = std::exp(-(ts - tk.last_s) / tk.info.avg_s);
        tk.R *= k;
        tk.w *= k;
    }
    tk.R += R;
    tk.w += 1;
    tk.last_s = std::max(tk.last_s, ts);
    tk.info.tx++;
    tk.info.frames++;
    tk.info.tx_frames = static_cast<int>(std::lround(tk.w));
    if (!tk.info.tx_start_ms) tk.info.tx_start_ms = t;
    tk.info.last_ms = t;
    tk.open_ms = t;
    tk.dirty = true;
    sp_frames_.push_back({s.id, s.label, std::move(R), t, s.label_private});
    while (sp_frames_.size() > MAX_SPATIAL_FRAMES) sp_frames_.pop_front();
}

void TalkerDoa::add_frame(const Eigen::MatrixXcd& R, uint64_t a, uint64_t b, float rate_hz, double freq_hz,
                          float /*eig_ratio*/) {
    if (!active() || b <= a || !(rate_hz > 0)) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (freq_ != 0 && std::fabs(freq_hz - freq_) > RETUNE_RESET_HZ) reset_locked();   // another signal
    freq_ = freq_hz;
    frames_.push_back({R, a, b, rate_hz, freq_hz, now_ms()});
    while (frames_.size() > MAX_FRAMES) frames_.pop_front();
}

void TalkerDoa::add_span(const dig::TalkerSpan& s) {
    if (!active()) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!plugin_.empty() && !s.plugin.empty() && s.plugin != plugin_) return;   // the VFO's previous plugin
    }
    if (s.signal) {   // a confirmed frame: only the Digital squelch uses it
        dig_confirm(s.start, s.end);
        return;
    }
    if (s.id.empty()) return;
    if (s.forget) {   // kp::Host::talker_forget: gone now, with its waiting packets
        std::lock_guard<std::mutex> lk(mu_);
        talkers_.erase(s.id);
        for (auto it = packets_.begin(); it != packets_.end();)
            it = it->id == s.id ? packets_.erase(it) : std::next(it);
        return;
    }
    if (s.packet) {
        add_packet(s);
        return;
    }
    dig_confirm(s.start, s.end);   // a transmission (confirmed up to its end; "?" too)
    const int64_t t = now_ms();
    std::lock_guard<std::mutex> lk(mu_);
    Span* sp = nullptr;
    for (auto it = spans_.rbegin(); it != spans_.rend(); ++it)
        if (it->id == s.id && it->plugin == s.plugin && it->start == s.start) { sp = &*it; break; }
    if (!sp) {
        spans_.push_back({s.plugin, s.id, s.label, s.start, s.end, s.closed, s.channel, next_seq_++, t, s.label_private});
        sp = &spans_.back();
        if (unnamed_talker(s.id)) {
            prune_locked(t);
            return;
        }
        Talker& tk = talkers_[s.id];
        if (tk.info.id.empty()) {
            tk.info.id = s.id;
            tk.info.first_ms = t;
        }
        tk.info.tx++;
    } else {
        sp->end = std::max(sp->start, s.closed ? s.end : std::max(sp->end, s.end));
        sp->closed = sp->closed || s.closed;
        sp->updated_ms = t;
        if (!s.label.empty()) {
            sp->label = s.label;
            sp->label_private = s.label_private;
        }
    }
    if (unnamed_talker(s.id)) return;
    Talker& tk = talkers_[s.id];
    if (s.rate > 0 && sp->end >= sp->start) {
        // the transmission's length (and the total: the earlier ones' + this)
        const double d = static_cast<double>(sp->end - sp->start) / s.rate;
        if (sp->seq != tk.dur_seq) {
            tk.air_done += tk.info.dur_s;
            tk.dur_seq = sp->seq;
        }
        tk.info.dur_s = d;
        tk.info.air_s = tk.air_done + d;
    }
    tk.info.plugin = s.plugin;
    if (!s.label.empty()) {
        tk.info.label = s.label;
        tk.info.label_private = s.label_private;
    }
    tk.info.last_ms = t;
    tk.open_ms = s.closed ? 0 : t;
    prune_locked(t);
}

void TalkerDoa::prune_locked(int64_t now) {
    while (spans_.size() > MAX_SPANS || (!spans_.empty() && spans_.front().closed &&
                                         now - spans_.front().updated_ms > SPAN_KEEP_MS))
        spans_.pop_front();
    for (auto it = talkers_.begin(); it != talkers_.end();)
        if (now - it->second.info.last_ms > (it->second.info.packet    ? packet_ttl_ms(it->second.info)
                                             : it->second.info.spatial ? SPATIAL_TTL_MS
                                                                       : TALKER_TTL_MS))
            it = talkers_.erase(it);
        else ++it;
    while (talkers_.size() > MAX_TALKERS) {
        auto oldest = talkers_.begin();
        for (auto it = talkers_.begin(); it != talkers_.end(); ++it)
            if (it->second.info.last_ms < oldest->second.info.last_ms) oldest = it;
        talkers_.erase(oldest);
    }
}

void TalkerDoa::update(MUSICProcessor& mp, std::vector<TalkerFrame>* out) {
    struct Job {
        std::string id, label;
        uint64_t seq;             // talker jobs: the transmission summed
        bool talker;              // false = one frame (a mobile DF record)
        int64_t stamp_ms;
        Eigen::MatrixXcd R;
        int sources = 0;          // MUSIC signal sources (0 = the processor's setting; spatial talkers: 1)
        // (the bearing history's IDs: a frame's plugin and kind; a packet talker's air time and packets)
        std::string plugin;
        int kind = TF_FRAME;
        int64_t air_ms = 0;
        int n = 1;
        bool label_private = false;   // (TalkerFrame::label_private)
    };
    std::vector<Job> jobs;
    const int64_t t = now_ms();
    bool idle = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        // 0. packets that waited long enough for an overlapping one
        while (!packets_.empty() && t - packets_.front().stamp_ms >= PACKET_HOLD_MS) {
            Packet& p = packets_.front();
            if (!p.bad) {
                commit_packet_locked(p, t);
                pstats_.ok++;
            } else {
                packet_drop_locked(p.id, 'o', p.lag, t);
                if (p.granted) {   // still there for a later packet over the same samples (in no sum)
                    done_.push_back({p.id, p.a, p.b, p.rate, p.freq, p.bw, 0, {}, p.coded, true, p.epoch});
                    while (done_.size() > KEPT_PACKETS) done_.pop_front();
                }
            }
            packets_.pop_front();
        }
        // (not the 16-bit stream of narrow channels - ISM devices: a key fob or
        // a door sensor after a quiet spell would lose its transmission, as
        // the stream starts again only with a packet; it goes with the decoder)
        // nor a granted longer stream (kp::Host::keep_stream): an FM fox silent
        // for minutes still has its next burst kept - it goes with the request)
        idle = want_blocks_.load() && !digital() && !want_wide_.load() && !(want_keep_.load() > RING_S) &&
               t - last_packet_ms_ > PACKET_IDLE_MS;
        // 1. waiting frames -> talkers
        std::deque<Frame> keep;
        for (auto& f : frames_) {
            const double g = GUARD_S * f.rate;
            const double fa = static_cast<double>(f.a), fb = static_cast<double>(f.b);
            std::set<std::string> ids;
            const Span* inside = nullptr;
            bool may_extend = false;
            for (const auto& s : spans_) {
                const double sa = static_cast<double>(s.start), se = static_cast<double>(s.end);
                const bool touches = fa < se + g && fb + g > sa;
                const bool extend = !s.closed && fa >= sa + g && fb + g > se;   // could still end up inside
                if (!touches && !extend) continue;
                ids.insert(s.id);
                if (sa + g <= fa && fb + g <= se) inside = &s;
                if (extend) may_extend = true;
            }
            if (ids.size() > 1) continue;                  // two radios in one frame: unusable
            const bool young = t - f.stamp_ms < static_cast<int64_t>(FRAME_WAIT_S * 1000);
            if (inside && (unnamed_talker(inside->id) ||
                           (inside->channel != 0 && t - f.stamp_ms < CHANNEL_HOLD_MS))) {
                // its radio not named yet / another channel's radio may still be reported over it
                if (young) keep.push_back(std::move(f));
                continue;
            }
            if (inside) {
                const Span& s = *inside;
                Talker& tk = talkers_[s.id];
                if (tk.info.id.empty()) {
                    tk.info.id = s.id;
                    tk.info.first_ms = t;
                    tk.info.last_ms = t;
                }
                if (tk.seq != s.seq || tk.R.rows() != f.R.rows()) {
                    // a new transmission: the previous one goes to the history
                    if (tk.info.tx_frames > 0 && tk.info.doa >= 0) {
                        tk.info.hist.push_back({tk.info.tx_end_ms, tk.info.doa, tk.info.conf, tk.info.tx_frames});
                        if (tk.info.hist.size() > MAX_HIST) tk.info.hist.erase(tk.info.hist.begin());
                    }
                    tk.seq = s.seq;
                    tk.R = Eigen::MatrixXcd::Zero(f.R.rows(), f.R.cols());
                    tk.w = 0;
                    tk.info.tx_frames = 0;
                    tk.info.tx_start_ms = f.stamp_ms;
                    tk.info.spec.clear();
                    tk.info.doa = -1;
                    tk.info.conf = 0;
                }
                const double n = fb - fa;
                tk.R += n * f.R;
                tk.w += n;
                tk.info.tx_frames++;
                tk.info.frames++;
                tk.info.tx_end_ms = f.stamp_ms;
                tk.dirty = true;
                jobs.push_back({s.id, s.label, 0, false, f.stamp_ms, f.R, 0, s.plugin, TF_FRAME, 0, 1, s.label_private});
                continue;
            }
            // not decided yet: its talker may still be reported, or extended over it
            if ((ids.empty() && young) || (may_extend && young)) keep.push_back(std::move(f));
        }
        frames_.swap(keep);
        // spatial reports: each one a mobile DF record of its talker
        for (auto& f : sp_frames_) jobs.push_back({f.id, f.label, 0, false, f.stamp_ms, std::move(f.R), 1, "", TF_SPATIAL, 0, 1, f.label_private});
        sp_frames_.clear();
        // 2. the bearings to (re)compute
        const bool all = t - recompute_ms_ > RECOMPUTE_MS;
        if (all) recompute_ms_ = t;
        for (auto& [id, tk] : talkers_) {
            if (tk.w <= 0) continue;
            if (tk.info.packet) {   // follows its packets (and the array settings with them), throttled
                if (!tk.dirty || t - tk.computed_ms < PACKET_RECOMPUTE_MS) continue;
                tk.computed_ms = t;
            } else if (!tk.dirty && !all) {
                continue;
            }
            tk.dirty = false;
            jobs.push_back({id, tk.info.label, tk.seq, true, tk.info.tx_end_ms, tk.R / tk.w, tk.info.spatial || tk.coded ? 1 : 0, tk.info.plugin,
                            tk.info.packet && !tk.info.spatial ? TF_PACKET : TF_FRAME, tk.air_ms, std::max(1, tk.npk), tk.info.label_private});
            if (tk.info.packet) tk.npk = 0;
            if (tk.info.packet) tk.spec_t_ms = tk.info.tx_end_ms;   // the newest samples behind this bearing
        }
        prune_locked(t);
        if (idle) done_.clear();   // their stream goes: nothing can overlap them any more
    }
    if (idle) {   // no packets for a while: stop keeping the stream
        want_blocks_ = false;
        want_wide_ = false;
        free_ring();
    }

    // Digital squelch: the VFO's DoA from the samples confirmed since the
    // last publish, averaged like the processor's own frames
    if (digital()) {
        Eigen::MatrixXcd Rn;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (dig_w_ > 0 && t - dig_pub_ms_ >= DIG_PUBLISH_MS) {
                Rn = dig_R_ / dig_w_;
                dig_R_.setZero();
                dig_w_ = 0;
                dig_pub_ms_ = t;
            }
        }
        if (Rn.size()) {
            const float alpha = mp.getCovarianceAveragingAlpha();   // 1 = no averaging
            if (dig_avg_.rows() != Rn.rows() || alpha >= 0.999f) dig_avg_ = Rn;
            else dig_avg_ = (1.0f - alpha) * dig_avg_ + alpha * Rn;
            mp.publishFromCovariance(dig_avg_);
        }
    } else if (dig_avg_.size()) {
        dig_avg_.resize(0, 0);
    }
    if (jobs.empty()) return;

    // 3. MUSIC (the processor's lock, not ours)
    struct Res { Eigen::VectorXd spec; float peak = -1, conf = 0; bool ok = false; };
    std::vector<Res> res(jobs.size());
    for (size_t i = 0; i < jobs.size(); i++)
        res[i].ok = mp.spectrumFromCovariance(jobs[i].R, &res[i].spec, &res[i].peak, &res[i].conf, jobs[i].sources);
    const double step = mp.getAngularResolution();

    std::lock_guard<std::mutex> lk(mu_);
    for (size_t i = 0; i < jobs.size(); i++) {
        if (!res[i].ok) continue;
        const Job& j = jobs[i];
        std::vector<float> spec(static_cast<size_t>(res[i].spec.size()));
        for (size_t k = 0; k < spec.size(); k++) spec[k] = static_cast<float>(res[i].spec(static_cast<Eigen::Index>(k)));
        if (!j.talker) {
            if (out) out->push_back({j.id, j.label, j.stamp_ms, std::move(spec), step, res[i].conf, j.plugin, j.kind, 1, j.label_private});
            continue;
        }
        auto it = talkers_.find(j.id);
        if (it == talkers_.end() || it->second.seq != j.seq) continue;   // reset / a newer transmission meanwhile
        TalkerInfo& in = it->second.info;
        const bool late = it->second.late;
        if ((in.packet || in.spatial) && (late || in.doa >= 0) && t - it->second.hist_ms >= PACKET_HIST_MS) {
            // an aircraft's bearing track: the previous bearing every PACKET_HIST_MS
            // (a packet talker's row at the time of the newest samples behind
            // that bearing - not when it was computed: the morse plugin's fox
            // bursts are reported at their end, up to 30 s later). The clock
            // starts at the first bearing: a fox's first burst is a row when
            // its second comes (it waited for a third)
            // (a talker of the default stream: as before - its rows at the computation's time)
            if (it->second.hist_ms && in.doa >= 0) {
                in.hist.push_back({late && it->second.hist_t_ms ? it->second.hist_t_ms : in.spec_ms, in.doa, in.conf, in.tx_frames});
                if (in.hist.size() > MAX_HIST) in.hist.erase(in.hist.begin());
            }
            it->second.hist_ms = t;
        }
        in.spec_ms = t;
        it->second.hist_t_ms = it->second.spec_t_ms;   // (the time of this bearing for its hist row)
        in.spec_t_ms = late ? it->second.spec_t_ms : 0;
        if (in.spatial) in.tx_end_ms = t;   // the lobe follows each recomputation (rdf_mapper)
        // a packet talker's new bearing: to the bearing history (its time: its newest packet's air time)
        if (out && j.kind == TF_PACKET && j.air_ms > 0) out->push_back({j.id, j.label, j.air_ms, spec, step, res[i].conf, j.plugin, TF_PACKET, j.n, j.label_private});
        in.spec = std::move(spec);
        in.res = step;
        in.doa = res[i].peak;
        in.conf = res[i].conf;
    }
}

void TalkerDoa::take_cal(std::vector<CalPacket>* out) {
    out->clear();
    std::lock_guard<std::mutex> lk(mu_);
    out->swap(cal_);
}

int TalkerDoa::talker_at(uint64_t a, uint64_t b, uint64_t settle, int64_t age_ms, std::string* id) const {
    std::lock_guard<std::mutex> lk(mu_);
    const Span* inside = nullptr;
    const std::string* who = nullptr;
    bool two = false, may_extend = false;
    for (const auto& s : spans_) {
        const bool touches = a < s.end && b > s.start;
        const bool extend = !s.closed && a >= s.start && b > s.end;   // could still end up inside
        if (!touches && !extend) continue;
        if (who && *who != s.id) two = true;
        who = &s.id;
        if (s.start <= a && b <= s.end) inside = &s;
        if (extend) may_extend = true;
    }
    if (two) return -1;
    if (inside) {
        if (unnamed_talker(inside->id) || (!inside->closed && inside->end < b + settle) ||
            (inside->channel != 0 && age_ms < CHANNEL_HOLD_MS))
            return 0;
        *id = inside->id;
        return 1;
    }
    return !who || may_extend ? 0 : -1;
}

std::vector<TalkerInfo> TalkerDoa::snapshot() const {
    const int64_t t = now_ms();
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<TalkerInfo> v;
    v.reserve(talkers_.size());
    for (const auto& [id, tk] : talkers_) {
        v.push_back(tk.info);
        v.back().active = tk.open_ms != 0 && t - tk.open_ms < ACTIVE_MS;
    }
    std::sort(v.begin(), v.end(), [](const TalkerInfo& a, const TalkerInfo& b) { return a.last_ms > b.last_ms; });
    return v;
}

}  // namespace tdoa
