#include "sdr_pipeline.hpp"
#include "pipeline_control.hpp"
#include "downconverter.hpp"
#include "sweep.hpp"
#include "../core/utils.hpp"
#include "../core/config.hpp"
#include "../core/buffer_pool.hpp"
#include "../net/tcp_data_server.hpp"  // Need full definition to call methods
#include "../net/rtl_tcp_server.hpp"   // Need full definition to call methods
#include <iostream>
#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

// Global L2 buffer
moodycamel::BlockingConcurrentQueue<std::vector<ComplexBuffer>> l2_buffer;
std::atomic<size_t> l2_buffer_size{0};

// OPTIMIZED: Buffer pool to eliminate L2 copy overhead
// Pool size = 4 allows: 1 being filled, 1 in queue, 1 being processed, 1 spare
BufferPool<std::vector<ComplexBuffer>> l2_buffer_pool(4);

// ---- L2-raw staging (#4: decouple the time-critical L1 drain from heavy DSP) -
// The sample drain (sample_processor) now does ONLY the cheap aligned L1->raw
// collection and hands each aligned raw set off here; the conversion_worker does
// the heavy IQ conversion / compensation / TCP serialization. This keeps USB
// keep-up independent of DSP load: if conversion falls behind, whole ALIGNED
// raw sets drop here (coherence-safe), and L1 never backs up.
//
// The INNER SampleBuffers are owned by the per-device sample_pools (the callback
// acquires them, the drain moves them in, the conversion worker returns each to
// devices[i]->sample_pool). Only the OUTER vector is recycled via this pool.
moodycamel::BlockingConcurrentQueue<RawSet> l2_raw_buffer;
std::atomic<size_t> l2_raw_buffer_size{0};
BufferPool<std::vector<SampleBuffer>> l2_raw_buffer_pool(L2_RAW_MAX + 4);
std::atomic<uint64_t> l2_raw_dropped_sets{0};
// RawSet::seq of the last set the drain handed off. The drain only (one drain
// at a time: a restart joins the old one first); never reset, so a restarted
// drain doesn't reuse numbers the worker has seen.
static uint64_t l2_raw_last_seq = 0;

// C5: runtime L2-raw depth cap. Starts at the tighter L2_RAW_CAL_MAX (calibration
// runs from boot) so the lag/phase loops see fresher data under conversion-worker
// saturation; restored to L2_RAW_MAX by complete_phase_calibration_locked() once
// CONVERGED, and set back to L2_RAW_CAL_MAX whenever a recal starts
// (handle_settings_change / recover_coherence). The pools stay sized at L2_RAW_MAX.
std::atomic<size_t> l2_raw_cap{L2_RAW_CAL_MAX};

// Return an aligned raw set's inner buffers to their per-device pools and the
// outer vector to the raw pool. element i always belongs to devices[i] (aligned
// collection order), which is the invariant that keeps pool ownership correct.
static void recycle_raw_set(std::vector<SampleBuffer>& set) {
    const size_t n = std::min(set.size(), devices.size());
    for (size_t i = 0; i < n; i++) {
        if (devices[i]) devices[i]->sample_pool.release(std::move(set[i]));
    }
    l2_raw_buffer_pool.release(std::move(set));
}

// ---- L1 flush protocol ----
// Coherence needs the N-th L1 buffer of every device to be the same instant, so
// a flush (coherence recovery, lag reset, scanner retune) must drop exactly the
// same packets on every device. Two ways it used to slip a channel by a whole
// packet:
//  - the flush emptied the queues one by one while the USB callbacks kept
//    delivering: a packet round arriving mid-flush (the devices' copies land
//    up to ~ms apart) was dropped on some devices and kept on others;
//  - the drain, a second consumer of the same queues, discarded a set that
//    straddled the flush, including post-flush packets on the devices it
//    collected after the flush.
// So the drain - the only L1 consumer - performs every flush itself:
// clear_l1_buffer() files a request and waits; the drain drops its partial set
// and empties all queues at a quiet point (every device has delivered the same
// round and the next is still ~half a period away).
static std::atomic<uint32_t> flush_requests{0};    // bumped by clear_l1_buffer()
static std::atomic<uint32_t> flush_completed{0};   // last request the drain served
static std::atomic<bool> drain_active{false};
// whether the flush the drain served last found its quiet point (stored
// before flush_completed, read after it)
static std::atomic<bool> last_served_quiet{true};
static std::atomic<std::thread::id> drain_thread_id{};

// The sweep's per-hop gate (sweep_gate_l1, sweep mode only), served by the
// drain like a flush: every dongle drops its packets that can hold a sample
// from before gate_from_ns, each on its own - no cross-device quiet point:
// in sweep mode no channel's packet has to pair with another's, and with
// spread buffer timing that point never comes (serve_gate_now;
// docs/dev/operating-modes.md, "Hop timing").
static std::atomic<uint32_t> gate_requests{0};
static std::atomic<uint32_t> gate_completed{0};
static std::atomic<int64_t> gate_from_ns{0};     // stored before gate_requests is bumped
static std::atomic<int> gate_last_outcome{0};    // GateOutcome, stored before gate_completed

// a flush or a gate waits for the drain
static bool l1_request_pending() {
    return flush_requests.load(std::memory_order_acquire) != flush_completed.load(std::memory_order_relaxed) ||
           gate_requests.load(std::memory_order_acquire) != gate_completed.load(std::memory_order_relaxed);
}

// Downstream flush epoch. Every flush (clear_l1_buffer / clear_l2_buffer)
// bumps it under l2_flush_mutex while emptying L2-raw and L2. The conversion
// worker notes the epoch BEFORE it dequeues a raw set and only broadcasts /
// pushes the converted set if no flush happened meanwhile (the L2 push is
// checked under the same mutex). Without it the set the worker was holding
// across a flush - and one the drain finished just after the L2-raw clear -
// reached L2 after the flush: pre-retune / pre-recovery data measured by the
// fresh calibration.
static std::mutex l2_flush_mutex;
static std::atomic<uint32_t> l2_flush_epoch{0};

static int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Empty every device's L1 (buffers back to their pools). With wait_quiet, first
// wait - at most four packet periods - for a point where the active devices'
// latest packets all belong to the same round and the next round isn't due for
// another half period, so no round can straddle the flush:
//  - every device's latest arrival within half a period of the others and of now
//  - every device's last gap about one period (0.5-1.5): a reader thread that
//    stalled delivers its backlog late and then in a burst, so its latest
//    packet can be an OLDER round arriving next to the others' newer one -
//    flushed then, it keeps one packet fewer (a one-packet slip)
// If there is no such point (arrival skew above half a period, a reader stuck
// in catch-up) flush anyway after the timeout, as before, with a warning.
// L1 flushes that found no quiet point (a channel may have slipped by a packet)
static std::atomic<uint32_t> l1_unquiet_flush_count{0};
uint32_t l1_unquiet_flushes() { return l1_unquiet_flush_count.load(std::memory_order_relaxed); }

// Returns whether the flush found its quiet point (true without wait_quiet
// or with no device: nothing to pair)
std::atomic<bool> l1_keep_pairing{false};

static bool flush_l1_now(int num_elements, bool wait_quiet, bool warn = true) {
    bool found_quiet = true;
    if (l1_keep_pairing.load(std::memory_order_acquire)) {   // whole aligned sets only (see the header)
        size_t k = SIZE_MAX;
        const int n = std::min(num_elements, static_cast<int>(devices.size()));
        for (int i = 0; i < n; i++)
            if (devices[i] && devices[i]->dev) k = std::min(k, devices[i]->l1_buffer_size.load(std::memory_order_acquire));
        for (int i = 0; i < n && k != SIZE_MAX; i++) {
            if (!devices[i] || !devices[i]->dev) continue;
            SampleBuffer discard;
            for (size_t j = 0; j < k; j++) {
                // (the callback counts a packet before it queues it: wait for one on its way)
                bool got = devices[i]->l1_buffer.try_dequeue(discard);
                for (int w = 0; !got && w < 50; w++) {
                    std::this_thread::sleep_for(std::chrono::microseconds(20));
                    got = devices[i]->l1_buffer.try_dequeue(discard);
                }
                if (!got) break;   // (counted, then dropped by the callback: a coherence loss of its own)
                devices[i]->l1_buffer_size.fetch_sub(1, std::memory_order_relaxed);
                devices[i]->sample_pool.release(std::move(discard));
            }
        }
        return true;
    }
    if (wait_quiet && num_elements > 0) {
        const int64_t period = static_cast<int64_t>(1e9 * NUM_SAMPLES / SAMPLE_RATE);
        const int64_t deadline = steady_now_ns() + 4 * period;
        bool quiet = false;
        while (!quiet && steady_now_ns() < deadline) {
            int64_t lo = INT64_MAX, hi = 0;
            bool steady = true;
            for (int i = 0; i < num_elements && i < static_cast<int>(devices.size()); i++) {
                if (!devices[i] || !devices[i]->dev) continue;
                const auto& d = devices[i];
                int64_t t, prev;
                do {  // prev/last are two stores: re-read until the pair is consistent
                    t = d->last_arrival_ns.load(std::memory_order_acquire);
                    prev = d->prev_arrival_ns.load(std::memory_order_acquire);
                } while (d->last_arrival_ns.load(std::memory_order_acquire) != t);
                lo = std::min(lo, t); hi = std::max(hi, t);
                const int64_t gap = t - prev;
                if (prev != 0 && (gap < period / 2 || gap > period + period / 2)) steady = false;
            }
            // No device delivered for two periods: the stream is stopped
            // (readers joined / not started yet) - nothing can straddle.
            // Two, not one: a round up to 1.5 periods late is normal jitter
            // (see `steady`), and flushing as it lands would slip a channel.
            const bool stopped = hi != 0 && steady_now_ns() - hi > 2 * period;
            quiet = hi == 0 || stopped ||
                    (steady && hi - lo < period / 2 && steady_now_ns() - hi < period / 2);
            if (!quiet) std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        found_quiet = quiet;
        if (!quiet && warn) l1_unquiet_flush_count.fetch_add(1, std::memory_order_relaxed);
        if (!quiet && warn) {
            static int64_t last_warn_ns = 0;  // flush callers are serialized by the drain
            const int64_t now = steady_now_ns();
            if (now - last_warn_ns > 10'000'000'000LL) {
                last_warn_ns = now;
                std::cerr << "L1 flush: no quiet point between USB packet rounds (uneven delivery) - "
                             "flushing anyway, a channel may slip by a packet" << std::endl;
            }
        }
    }
    for (const auto& device : devices) {
        if (!device) continue;
        SampleBuffer discard;
        while (device->l1_buffer.try_dequeue(discard)) {
            device->l1_buffer_size.fetch_sub(1, std::memory_order_relaxed);
            device->sample_pool.release(std::move(discard));  // Return to pool
        }
        // No store(0) - see clear_l2_raw_buffer(); a phantom here is fatal
        // (callback would see l1 size == SIZE_MAX and drop every packet).
    }
    return found_quiet;
}

// The sweep's gate, on the drain (the only L1 consumer): for each active
// dongle, drop every packet that can hold a sample taken before `from_ns`
// (T: the hop's retune end + settle), and nothing it does not have to.
//
// What a packet holds is decided from when its samples were TAKEN, not from
// when it happened to arrive. Packet n of a stream ends at E_n (its last
// sample) and arrives at A_n = E_n + L_n, with a latency L_n >= 0 (never
// negative; large for a packet a held-up reader delivers late or in a
// burst). In the dongle's own time its full packets end one period P apart:
// E_s - E_n >= (s - n) P (1 - eps) for s > n - samples the RTL2832 loses
// (a FIFO overflow) and a packet the callback drops only make the
// difference larger (a SHORT packet would make it smaller: the line starts
// again after one, sdr_device.cpp); eps is the sample clock's error against
// the host clock (crystal, <= 100 ppm). So for every packet n <= s:
//     E_s >= A_n + (s - n) P - L_n - d,   d <= LINE_PACKETS P eps (33 us).
// The earliest-arrival line through the stamps (the callback numbers and
// stamps every packet, sdr_device.hpp)
//     f(s) = min over the LINE_PACKETS packets n = s - W + 1 .. s of (A_n + (s - n) P)
// is at most every one of those terms, hence
//     E_s >= f(s) - L* - d,   L* = min over the same packets of L_n:
// the fastest delivery among them. Which is small by construction: a
// stalled reader delivers at most RTL_USB_BUF_COUNT packets late (the
// transfers that completed while it stood; later samples are lost in the
// FIFO), and the window is longer (W = RTL_USB_BUF_COUNT + 16) and complete
// - all W packets readable and none before a stream (re)start or a short
// transfer, else f(s) counts as "before T" -, so it always holds packets a
// running reader delivered: L* is the USB transfer's floor (~1 ms on a PC).
// Not bounded by anything here: a reader that runs steadily behind (every
// packet of the window late) - then L* is that lateness, and the settle has
// to cover it. The gate drops every packet up to and including the first s
// with f(s) >= T, per dongle, and keeps s + 1 on; the first sample of
// packet s + 1 is the one after E_s, so
//     every sample of a kept packet was taken at or after T - L* - d.
// f is non-decreasing (stamps are in order), so "the first s" is found by
// a scan; all packets with f < T are dropped as they arrive. Indices: the
// head of L1 is l1_put - l1_buffer_size, read in that order (the callback
// counts the size first): never later than the true head, so a race drops
// one packet more, never one too few. Allocation-free; the callback only
// stamps.
// Outcome: GATE_DONE; GATE_STALLED - a dongle delivered nothing for
// GATE_STALL_NS (gate_stalled_mask says which; after
// STUCK_DEVICE_MAX_TIMEOUTS x 100 ms of silence it is reported as the
// drain's stuck device, as outside the gate); GATE_SLOW - packets arrive but
// the line hasn't passed T within GATE_MAX_NS (gate_slow_mask: lost
// packets, a stream restart's gap - the line catches up after W packets);
// GATE_LEFT - the mode was left. After a failed gate the drain keeps every
// L1 empty until the next gate or the mode is left (gate_hold).
enum GateOutcome { GATE_DONE, GATE_STALLED, GATE_SLOW, GATE_LEFT };
static constexpr int GATE_LINE_PACKETS = SDRDevice::LINE_PACKETS;
static_assert(GATE_LINE_PACKETS > RTL_USB_BUF_COUNT, "the gate's window must outlast a stalled reader's backlog");
static_assert(SDRDevice::ARRIVAL_RING >= 2 * GATE_LINE_PACKETS, "the stamp ring must hold two windows");
static constexpr int64_t GATE_STALL_NS = 100'000'000;
static constexpr int64_t GATE_MAX_NS = 400'000'000;
// a dongle past its straddler keeps at most this many packets while the gate
// waits for another (no L1 can approach its overflow during a gate)
static constexpr size_t GATE_KEEP_PACKETS = 16;
static std::atomic<uint32_t> gate_stalled_mask{0};
static std::atomic<uint32_t> gate_slow_mask{0};
// after a failed gate (sweep mode): the drain drops every packet of every
// dongle until the next gate is served or the mode is left
static std::atomic<bool> gate_hold{false};
static std::atomic<uint32_t> gate_late_count{0};
static std::atomic<uint32_t> gate_failed_count{0};
uint32_t sweep_gate_stalled() { return gate_stalled_mask.load(std::memory_order_relaxed); }
uint32_t sweep_gate_slow() { return gate_slow_mask.load(std::memory_order_relaxed); }
void sweep_gate_reset_diagnostics() {
    gate_stalled_mask.store(0, std::memory_order_relaxed);
    gate_slow_mask.store(0, std::memory_order_relaxed);
}
uint32_t sweep_gates_late() { return gate_late_count.load(std::memory_order_relaxed); }
uint32_t sweep_gates_failed() { return gate_failed_count.load(std::memory_order_relaxed); }

// Arrival stamp of packet n of `d` (0: not in the ring any more / being written)
static int64_t arrival_of(const SDRDevice& d, uint64_t n) {
    const size_t slot = static_cast<size_t>(n % SDRDevice::ARRIVAL_RING);
    const uint64_t q1 = d.ring_n[slot].load(std::memory_order_acquire);
    const int64_t t = d.ring_t[slot].load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t q2 = d.ring_n[slot].load(std::memory_order_relaxed);
    return (q1 == n && q2 == n) ? t : 0;
}

// f(s): the earliest-arrival line at packet s over its whole window;
// INT64_MIN ("before T") if the window is not complete: fewer than W packets
// since the stream's first / a short one, or a stamp not readable (the ring
// overwrote it - the packet is that old)
static int64_t line_at(const SDRDevice& d, uint64_t s, double period_ns) {
    const uint64_t first = d.stream_first.load(std::memory_order_relaxed);
    if (s + 1 < first + GATE_LINE_PACKETS) return INT64_MIN;
    int64_t f = INT64_MAX;
    for (uint64_t n = s + 1 - GATE_LINE_PACKETS; n <= s; n++) {
        const int64_t a = arrival_of(d, n);
        if (a == 0) return INT64_MIN;
        f = std::min(f, a + static_cast<int64_t>(static_cast<double>(s - n) * period_ns));
    }
    return f;
}

static GateOutcome serve_gate_now(int num_elements, int64_t from_ns) {
    const double period_ns = 1e9 * NUM_SAMPLES / SAMPLE_RATE;
    const int64_t start = steady_now_ns();
    const int n = std::min({num_elements, static_cast<int>(devices.size()), NUM_DEVICES});
    bool done[NUM_DEVICES] = {};
    uint64_t head[NUM_DEVICES] = {};   // number of the packet at the head of L1
    for (int i = 0; i < n; i++) {
        if (!devices[i] || !devices[i]->dev) { done[i] = true; continue; }
        const uint64_t put = devices[i]->l1_put.load(std::memory_order_acquire);
        const size_t size = devices[i]->l1_buffer_size.load(std::memory_order_relaxed);
        head[i] = put >= size ? put - size : 0;
    }
    auto drop = [](SDRDevice& d, uint64_t count) {
        SampleBuffer discard;
        for (uint64_t k = 0; k < count && d.l1_buffer.try_dequeue(discard); k++) {
            d.l1_buffer_size.fetch_sub(1, std::memory_order_relaxed);
            d.sample_pool.release(std::move(discard));
        }
    };
    for (;;) {
        if (operating_mode.load() != OperatingMode::SWEEP || !global_running.load()) return GATE_LEFT;
        bool all = true;
        uint32_t silent = 0;
        const int64_t now = steady_now_ns();
        for (int i = 0; i < n; i++) {
            if (done[i]) {
                // past its straddler: what it delivers now is valid, but
                // while another dongle holds the gate up it piles up -
                // keep the newest GATE_KEEP_PACKETS (later packets are as
                // valid as earlier ones; sweep mode pairs nothing)
                const size_t depth = devices[i]->l1_buffer_size.load(std::memory_order_relaxed);
                if (depth > GATE_KEEP_PACKETS) drop(*devices[i], depth - GATE_KEEP_PACKETS);
                continue;
            }
            SDRDevice& d = *devices[i];
            const uint64_t put = d.l1_put.load(std::memory_order_acquire);
            // the first packet s >= head - 1 with f(s) >= T among those
            // arrived: packets before the head are gone already (the
            // partial set the drain held when it served the gate - the one
            // that woke it -, sets before it are flushed downstream), so if
            // the last of them ends past T nothing more goes
            uint64_t s = head[i] > 0 ? head[i] - 1 : 0;
            int64_t f = INT64_MIN;
            for (; s < put; s++) {
                f = line_at(d, s, period_ns);
                if (f >= from_ns) break;
            }
            if (s < put) {
                if (s >= head[i]) drop(d, s + 1 - head[i]);
                head[i] = s + 1;
                done[i] = true;
                // a straddler delivered more than half a period after the line
                if (const int64_t a = arrival_of(d, s); a && a - f > static_cast<int64_t>(period_ns / 2))
                    gate_late_count.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            drop(d, put - head[i]);   // all of them before T's packet: they go in any case
            head[i] = put;
            all = false;
            const int64_t last = d.last_arrival_ns.load(std::memory_order_acquire);
            if (now - std::max(last, start) > GATE_STALL_NS) silent |= 1u << i;
            // the drain's stuck-device alarm (its wait loop is not reached
            // while a gate is pending)
            static int64_t last_stuck_ns = 0;   // (the drain thread only)
            if (last && now - last > STUCK_DEVICE_MAX_TIMEOUTS * 100'000'000LL &&
                now - last_stuck_ns > STUCK_DEVICE_MAX_TIMEOUTS * 100'000'000LL) {
                last_stuck_ns = now;   // re-alerted as often as the drain's own alarm
                signal_coherence_lost("sample drain: a device stalled (no data)");
            }
        }
        if (all) {
            gate_stalled_mask.store(0, std::memory_order_relaxed);
            gate_slow_mask.store(0, std::memory_order_relaxed);
            return GATE_DONE;
        }
        uint32_t pending = 0;
        for (int i = 0; i < n; i++) if (!done[i]) pending |= 1u << i;
        if (silent || now - start > GATE_MAX_NS) {
            // failed: the hop thread tries again; until then nothing of
            // this hop can be kept - every L1 stays empty (gate_hold)
            gate_stalled_mask.store(silent, std::memory_order_relaxed);
            gate_slow_mask.store(pending & ~silent, std::memory_order_relaxed);
            gate_failed_count.fetch_add(1, std::memory_order_relaxed);
            gate_hold.store(true, std::memory_order_relaxed);
            return silent ? GATE_STALLED : GATE_SLOW;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

// One read of everything the conversion applies set-wide (see SetConversionState).
static void snapshot_conversion_state(SetConversionState& st, int num_elements) {
    // Forward (feed-forward) S2P compensation: removes the differential through-
    // response (S21) of the per-channel RF chain (cable / filter / LNA) that
    // sits in FRONT of the KrakenSDR, OUTSIDE the noise-source calibration loop.
    // It is folded into the SAME per-chunk scalar as the closed-loop phase vector
    // (zero per-sample cost) and kept in a SEPARATE vector so it survives the
    // identity resets the closed-loop vector undergoes on every recalibration /
    // retune. Off by default; gated like the per-bin EQ (enabled relaxed, then
    // ready acquire).
    // NOT applied while the noise source is on: the noise is injected inside
    // the KrakenSDR, after the external chain, so the calibration must measure
    // the internal path alone. Applied during calibration, the closed-loop
    // vector measured it too and cancelled its phase (only |fwd| survived).
    const bool fwd = forward_comp.enabled.load(std::memory_order_relaxed) &&
                     forward_comp.ready.load(std::memory_order_acquire) &&
                     !bias_tee_enabled.load(std::memory_order_relaxed);
    // Independent / sweep mode: every tuner is its own receiver - no array
    // correction
    const OperatingMode mode = operating_mode.load(std::memory_order_relaxed);
    const bool independent = mode == OperatingMode::INDEPENDENT || mode == OperatingMode::SWEEP;
    for (int ch = 0; ch < num_elements && ch < NUM_DEVICES; ch++) {
        if (independent) { st.comp[ch] = Complex(1.0f, 0.0f); continue; }
        // Lock-free atomic load - no mutex
        st.comp[ch] = phase_compensation->compensation_vector.load(ch);
        if (fwd) st.comp[ch] *= forward_comp.vector.load(ch);
    }
    // Wideband variant, high-side injection (LO = IF + RF): the mixer hands us
    // the conjugated baseband - mirrored spectrum, negated steering phases.
    // Un-mirror it at the source by negating Q, so our own correlation/phase
    // cal, the TCP broadcast and the DoA client all see the signal upright
    // with the true RF phase relationships.
    st.spectral_inversion = downconverter.spectral_inversion_active();
    st.eq_active = per_bin_cal.enabled.load(std::memory_order_relaxed) &&
                   per_bin_cal.ready.load(std::memory_order_acquire);
    // (`st` lives as long as the worker: the taps are copied once per design)
    if (st.eq_active && st.eq_generation != per_bin_cal.generation.load(std::memory_order_acquire))
        st.eq_taps = per_bin_cal.taps(&st.eq_generation);
}

// ---- One channel's set, in blocks -------------------------------------------
// convblk uses no heimdall globals: tools/convert_blocks/convert_blocks_test.cpp
// includes the text between the CONVBLK markers and checks it (every block size
// gives the same output, carried across sets; the filters against a
// double-precision reference).
// CONVBLK-BEGIN
namespace convblk {

constexpr int TRIM_TAPS = 16;              // SDRDevice::FRAC_TAPS
constexpr int TRIM_HIST = TRIM_TAPS - 1;   // input samples the trim carries
constexpr int EQ_TAPS = 12;                // PerBinCalibration::FIR_LEN
constexpr int EQ_HIST = EQ_TAPS - 1;       // input samples the EQ carries
constexpr int EQ_DELAY = EQ_TAPS / 2;      // PerBinCalibration::DELAY: CH0's delay
// Where a block starts in its scratch buffer: the history sits right in front
// of it, and the block starts a multiple of 16 samples (128 bytes) in, so it
// is as aligned as the buffer. Started TRIM_HIST in (8 bytes off 16) the
// IQ-to-complex stores straddled cache lines: 20 % slower on a Pi 4 and a Pi 5.
constexpr int TRIM_PAD = (TRIM_HIST + 15) / 16 * 16;
constexpr int EQ_PAD = (EQ_HIST + 15) / 16 * 16;   // floats in front of the planar block

// uint8 IQ -> complex, times the set's phase vector (cr + j ci); qs = -1
// negates Q (high-side spectral inversion), one multiply folded into the
// auto-vectorized loop
inline void iq_block(const uint8_t* __restrict p, int n, const float* __restrict lut,
                     float cr, float ci, float qs, Complex* __restrict dst) {
    for (int i = 0; i < n; ++i) {
        const float I = lut[p[2 * i]];
        const float Q = qs * lut[p[2 * i + 1]];
        // Complex multiply: (I + jQ) * (cr + jci)
        const float re = std::fmaf(I, cr, -Q * ci);  // I*cr - Q*ci
        const float im = std::fmaf(I, ci,  Q * cr);  // I*ci + Q*cr
        dst[i] = Complex{re, im};
    }
}

// The fractional-delay trim (see samples_to_complex_with_compensation): 16 real
// taps on complex samples. x points at sample 0 of the block with TRIM_HIST
// samples of history in front of it, so every output is computed by this one
// loop. Pure convolution over the interleaved floats (real taps, so I and Q
// filter alike: float k's tap n is float k - 2n). Written on floats because
// clang doesn't vectorize the std::complex form (6x slower on macOS); one
// statement per multiply and per add, written out tap by tap so the compiler
// vectorizes over k with every tap in a register. GCC fuses each multiply-add
// into an FMA all the same (its C++ default is -ffp-contract=fast; only C's
// ISO modes turn that off - seen in the x86 build), clang doesn't
// (-ffp-contract=on stops at a statement).
// No predictive commoning on 64-bit ARM: with it (-O3) GCC keeps 14 of the 16
// shifted inputs in registers and rotates them with 13 register moves an
// iteration, which compete with the 16 FMAs for the vector pipes of a
// Cortex-A72 / A76 - the conversion ran 20 % slower on a Pi 4 and a Pi 5
// (13.4 -> 16.1 / 4.8 -> 5.8 ns a sample); on x86 the same transformation is a
// gain (2.0 -> 1.2 ns). Clang does not do it.
#if defined(__aarch64__) && defined(__GNUC__) && !defined(__clang__)
#define CONVBLK_TRIM_ATTR __attribute__((optimize("no-predictive-commoning")))
#else
#define CONVBLK_TRIM_ATTR
#endif
CONVBLK_TRIM_ATTR inline void trim_fir(const float* __restrict h, const Complex* __restrict x, Complex* __restrict y,
                                       int n) {
    static_assert(TRIM_TAPS == 16, "the body below is written out for 16 taps");
    const float* __restrict xf = reinterpret_cast<const float*>(x);
    float* __restrict yf = reinterpret_cast<float*>(y);
    const float h0 = h[0], h1 = h[1], h2 = h[2], h3 = h[3];
    const float h4 = h[4], h5 = h[5], h6 = h[6], h7 = h[7];
    const float h8 = h[8], h9 = h[9], h10 = h[10], h11 = h[11];
    const float h12 = h[12], h13 = h[13], h14 = h[14], h15 = h[15];
    for (int k = 0; k < 2 * n; k++) {
        float a = 0.0f, m;
        m = h0  * xf[k];      a += m;
        m = h1  * xf[k - 2];  a += m;
        m = h2  * xf[k - 4];  a += m;
        m = h3  * xf[k - 6];  a += m;
        m = h4  * xf[k - 8];  a += m;
        m = h5  * xf[k - 10]; a += m;
        m = h6  * xf[k - 12]; a += m;
        m = h7  * xf[k - 14]; a += m;
        m = h8  * xf[k - 16]; a += m;
        m = h9  * xf[k - 18]; a += m;
        m = h10 * xf[k - 20]; a += m;
        m = h11 * xf[k - 22]; a += m;
        m = h12 * xf[k - 24]; a += m;
        m = h13 * xf[k - 26]; a += m;
        m = h14 * xf[k - 28]; a += m;
        m = h15 * xf[k - 30]; a += m;
        yf[k] = a;
    }
}

#if defined(__GNUC__) || defined(__clang__)
#define CONVBLK_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define CONVBLK_ALWAYS_INLINE inline
#endif

// The per-bin EQ kernel: EQ_TAPS complex taps on planar data (re / im in
// separate arrays, so the compilers vectorize over the samples), the output
// stored interleaved. xr / xi point at sample 0 with EQ_HIST samples of history
// in front. tools/eq_bench row "K1c planar": on a Pi 4 1.8x faster at 12 taps
// than the chunked kernel of the eq-fast prototype (11.9 vs 21.9 ns a
// sample), on x86 within 10 % of it.
template <int L, int t = 0>
CONVBLK_ALWAYS_INLINE void eq_taps(float& ar, float& ai, const float* __restrict xr, const float* __restrict xi,
                                   const float* r, const float* q, int i) {
    if constexpr (t < L) {
        ar += r[t] * xr[i - t];
        ar -= q[t] * xi[i - t];
        ai += r[t] * xi[i - t];
        ai += q[t] * xr[i - t];
        eq_taps<L, t + 1>(ar, ai, xr, xi, r, q, i);
    }
}
inline void eq_planar(const float* r, const float* q, const float* __restrict xr, const float* __restrict xi,
                      float* __restrict yf, int n) {
    for (int i = 0; i < n; i++) {
        float ar = 0.0f, ai = 0.0f;
        eq_taps<EQ_TAPS>(ar, ai, xr, xi, r, q, i);
        yf[2 * i] = ar;
        yf[2 * i + 1] = ai;
    }
}

// The EQ stage of the block loop: gives the trim the buffer to write a block
// into, then filters that block into y, carrying its last EQ_HIST input
// samples in `tail`. The reference channel (CH0, whose design is a delta at
// EQ_DELAY) runs as a plain delay of EQ_DELAY samples, so every channel shares
// the same group delay. `fill`: the first block after a flush or a new design
// - the history becomes the block's first sample (as the trim's after a flush).
struct PlanarEq {
    const Complex* h;            // EQ_TAPS taps (not read by the delay)
    Complex* tail;               // EQ_HIST samples carried between blocks and sets
    bool delay_only;             // CH0
    bool fill;
    std::vector<Complex>* in;    // thread_local scratch: the trim's output block
    std::vector<float>* xr;      // thread_local scratch: the planar input
    std::vector<float>* xi;
    Complex* input(int n) {
        if (in->size() < static_cast<size_t>(n)) in->resize(static_cast<size_t>(n));
        return in->data();
    }
    void run(Complex* y, int n) {
        const Complex* const x = in->data();
        if (fill) {
            std::fill(tail, tail + EQ_HIST, x[0]);
            fill = false;
        }
        if (delay_only) {
            for (int i = 0; i < n; i++) y[i] = (i < EQ_DELAY) ? tail[EQ_HIST - EQ_DELAY + i] : x[i - EQ_DELAY];
        } else {
            if (xr->size() < static_cast<size_t>(EQ_PAD + n)) {
                xr->resize(static_cast<size_t>(EQ_PAD + n));
                xi->resize(static_cast<size_t>(EQ_PAD + n));
            }
            float* const pr = xr->data() + EQ_PAD;
            float* const pi = xi->data() + EQ_PAD;
            for (int t = 0; t < EQ_HIST; t++) {
                pr[t - EQ_HIST] = tail[t].real();
                pi[t - EQ_HIST] = tail[t].imag();
            }
            const float* const xf = reinterpret_cast<const float*>(x);
            for (int i = 0; i < n; i++) {
                pr[i] = xf[2 * i];
                pi[i] = xf[2 * i + 1];
            }
            float r[EQ_TAPS], q[EQ_TAPS];
            for (int t = 0; t < EQ_TAPS; t++) {
                r[t] = h[t].real();
                q[t] = h[t].imag();
            }
            eq_planar(r, q, pr, pi, reinterpret_cast<float*>(y), n);
        }
        // the carry: the last EQ_HIST samples of [history | block]
        if (n >= EQ_HIST) {
            std::copy(x + n - EQ_HIST, x + n, tail);
        } else {
            std::copy(tail + n, tail + EQ_HIST, tail);
            std::copy(x, x + n, tail + EQ_HIST - n);
        }
    }
};

// One channel's set: `count` samples (interleaved uint8 at p) into y, in blocks
// of `block` samples (<= 0: one block), each through every stage before the
// next. trim_tail carries the trim's last TRIM_HIST input samples between
// blocks and sets; fill_tail (the first set after a flush) replaces it with
// the set's first sample. eq == nullptr: no EQ stage.
template <class Eq>
void convert(const uint8_t* p, int count, int block, const float* lut, Complex comp, float qs,
             const float* trim_h, Complex* trim_tail, bool fill_tail, Eq* eq,
             std::vector<Complex>& xbuf, Complex* y) {
    if (count <= 0) return;
    const int B = (block <= 0 || block > count) ? count : block;
    if (xbuf.size() < static_cast<size_t>(TRIM_PAD + B)) xbuf.resize(static_cast<size_t>(TRIM_PAD + B));
    Complex* const x = xbuf.data() + TRIM_PAD;
    for (int b = 0; b < count; b += B) {
        const int n = std::min(B, count - b);
        iq_block(p + 2 * static_cast<size_t>(b), n, lut, comp.real(), comp.imag(), qs, x);
        if (fill_tail && b == 0) std::fill(trim_tail, trim_tail + TRIM_HIST, x[0]);
        std::copy(trim_tail, trim_tail + TRIM_HIST, x - TRIM_HIST);
        Complex* const t = eq ? eq->input(n) : y + b;
        trim_fir(trim_h, x, t, n);
        std::copy(x + n - TRIM_HIST, x + n, trim_tail);   // the last TRIM_HIST of [history | block]
        if (eq) eq->run(y + b, n);
    }
}

}  // namespace convblk
// CONVBLK-END

void samples_to_complex_with_compensation(const uint8_t* samples, int count, int channel,
                                          const SetConversionState& st, ComplexBuffer& out) {
    // Validate channel index
    if (channel < 0 || channel >= NUM_DEVICES) {
        std::cerr << "ERROR: Invalid channel " << channel
                  << " in samples_to_complex_with_compensation" << std::endl;
        out.assign(count, Complex(0.0f, 0.0f));
        return;
    }
    // `out` is the caller's (pooled) buffer, written in place so a recycled
    // buffer's capacity is reused
    out.resize(count);
    auto& dev = devices[channel];

    // Software fractional-delay FIR (SDRDevice::FRAC_TAPS = 16 taps, Hann-
    // windowed sinc, group delay FRAC_CENTRE (7) + d). Runs on EVERY channel so
    // they all share the same base group delay; the kernel is a pure delta
    // until a correction is commanded. This gives deterministic sub-sample
    // alignment - hardware register writes kick the lag by a random +/-0.2-0.3
    // samples, so the final trim must be digital. 16 taps, not 8: after the
    // lag lock the 8-tap kernel's phase was off by up to 5.0 deg at 0.3 fs and
    // 11.8 deg at 0.4 fs (trim -0.45; up to 3.1 dB droop) - bearing error for
    // a VFO away from the centre; 16 taps: <= 0.15 / 0.20 deg, <= 0.07 dB over
    // the whole trim range (docs/dev/calibration.md *Fractional-delay trim
    // filter*). The filter itself: convblk::trim_fir.
    static_assert(SDRDevice::FRAC_TAPS == convblk::TRIM_TAPS, "convblk's trim length");
    static_assert(PerBinCalibration::FIR_LEN == convblk::EQ_TAPS, "convblk's EQ length");
    {
        constexpr int TAPS = SDRDevice::FRAC_TAPS;
        const float d = dev->compensation.frac_delay.load(std::memory_order_relaxed);
        if (d != dev->frac_coeff_for) {
            float g = 0.0f;
            for (int n = 0; n < TAPS; n++) {
                const float x = static_cast<float>(n - SDRDevice::FRAC_CENTRE) - d;
                const float s = (std::abs(x) < 1e-6f) ? 1.0f
                    : std::sin(static_cast<float>(M_PI) * x) / (static_cast<float>(M_PI) * x);
                const float w = 0.5f - 0.5f * std::cos(2.0f * static_cast<float>(M_PI) * (n + 0.5f) /
                                                       static_cast<float>(TAPS));
                dev->frac_coeff[n] = s * w;
                g += dev->frac_coeff[n];
            }
            if (std::abs(g) > 1e-6f) {
                for (auto& c : dev->frac_coeff) c /= g;  // unity DC gain
            }
            dev->frac_coeff_for = d;
        }
    }
    // the first set after a flush (see frac_tail_epoch): the trim's history
    // becomes this set's first sample
    const bool fill_tail = dev->frac_tail_epoch != st.epoch;
    dev->frac_tail_epoch = st.epoch;

    // ---- Per-bin phase equalizer (final stage) ----
    // Runs while per-bin mode is on (the default) AND the equalizers of the
    // current calibration are published (`ready`). A complex FIR_LEN-tap filter
    // per channel that flattens the residual frequency-dependent phase over
    // |f| <= FIT_BAND (PerBinCalibration); the reference channel is a plain
    // delay of DELAY samples, so all channels share the same group delay.
    static thread_local std::vector<Complex> xbuf, ebuf;   // per conversion thread
    static thread_local std::vector<float> exr, exi;
    convblk::PlanarEq eq{st.eq_taps[channel].data(), dev->eq_tail.data(), channel == REF_CHANNEL, false, &ebuf, &exr, &exi};
    if (st.eq_active) {
        // a flush or a new design: the EQ's history is not this stream's past
        eq.fill = dev->eq_tail_epoch != st.epoch || dev->eq_generation_seen != st.eq_generation;
        dev->eq_tail_epoch = st.epoch;
        dev->eq_generation_seen = st.eq_generation;
    }
    const float qs = st.spectral_inversion ? -1.0f : 1.0f;
    convblk::convert(samples, count, st.block, iq_lut(), st.comp[channel], qs,
                     dev->frac_coeff.data(), dev->frac_tail.data(), fill_tail,
                     st.eq_active ? &eq : nullptr, xbuf, out.data());
}

static void flush_downstream();

// Startup flush, once per pipeline start, before the drain's first set: as
// soon as every active stream has delivered two packets, flush at a quiet
// point (flush_l1_now). Without it the drain paired each stream's buffers by
// count from that stream's own first packet, so a stream whose first transfer
// went out late started that many samples behind - beyond the correlator's
// +-NUM_SAMPLES when a reader was held up (one CPU core, a slow buffer
// mapping): no lag peak at all. Flushed at a quiet point, the buffers pair by
// arrival time, which keeps the startup lag within a packet (about half a
// packet when the streams' packet times lie within half a period); smaller
// lags are left as they are (docs/dev/calibration.md, *Stream start*). Two packets, so the quiet point's inter-arrival check has a
// gap to look at. A stream silent for STARTUP_FLUSH_WAIT_MS: no flush - the
// stuck-device check handles it.
static void startup_flush(int num_elements) {
    const int64_t start = steady_now_ns();
    num_elements = std::min(num_elements, std::min(static_cast<int>(devices.size()), NUM_DEVICES));
    // Each stream's first packet: last_arrival_ns holds it until the second
    // arrives a packet period later. The spread is the startup lag (first lag
    // ~= -2.4 x difference in us), logged for checking a machine's start.
    int64_t first[NUM_DEVICES] = {};
    for (;;) {
        if (!global_running || !pipeline_running.load(std::memory_order_acquire)) return;
        bool all = true;
        for (int i = 0; i < num_elements; i++) {
            if (!devices[i] || !devices[i]->dev) continue;
            if (!first[i] && devices[i]->prev_arrival_ns.load(std::memory_order_acquire) == 0)
                first[i] = devices[i]->last_arrival_ns.load(std::memory_order_acquire);
            if (devices[i]->prev_arrival_ns.load(std::memory_order_acquire) == 0) all = false;
        }
        if (all) break;
        if (steady_now_ns() - start > STARTUP_FLUSH_WAIT_MS * 1'000'000LL) {
            std::cerr << "Sample drain: a USB stream delivered nothing within " << STARTUP_FLUSH_WAIT_MS
                      << " ms of the start - no startup flush" << std::endl;
            return;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    // A slip at a non-quiet point is harmless here - nothing is calibrated yet
    flush_l1_now(num_elements, true, false);
    flush_downstream();

    int64_t lo = INT64_MAX;
    for (int i = 0; i < num_elements; i++)
        if (first[i]) lo = std::min(lo, first[i]);
    std::string per;
    for (int i = 0; i < num_elements; i++) {
        if (!devices[i] || !devices[i]->dev) continue;
        per += (per.empty() ? "" : " ") + (first[i] ? std::to_string((first[i] - lo) / 1000) : std::string("?"));
    }
    std::cout << "Sample drain: first packets at " << per << " us (channel order), startup flush done" << std::endl;
}

// The 8091 header's noise flag travels WITH the samples: the drain stamps each
// set it collects (RawSet::noise); the data server used to read
// bias_tee_enabled when it SENT a set, so sets taken before the switch-off but
// still in the pipeline (USB transfers, L1, the L2-raw queue, the conversion)
// went out flagged clean while holding noise-source samples - 0-1 packets per
// burst on the rig, ~8 with the L2-raw queue at its cap. The rule is
// asymmetric: the flag may rise early and fall late by a few sets, never fall
// early.
//  - On: noise_switching_on is set before the GPIO writes, bias_tee_enabled
//    after them: a set collected while either is on is a noise set. A packet
//    holding a noise sample arrived after the write began, so it is collected
//    after the flag rose.
//  - Off: the drain sees both off at T (no earlier than the writes ended) and
//    holds the flag until a set is proven clean: its reference-channel packet
//    follows packet s whose earliest-arrival line (line_at, the sweep gate's
//    bound above: E_s >= f(s) - L* - d, L* the fastest delivery among the
//    window's packets, ~1 ms) lies at T + NOISE_HOLD_MARGIN_NS or later - so
//    its first sample was taken after the switch-off as long as L* + d plus
//    the noise source's decay stay under the margin: four packet periods
//    (27 ms at 2.4 MS/s) - a reader running steadily ~20 ms behind still
//    keeps the flag up. Without a line (a window not complete yet, a stamp
//    overwritten, a stream restart) the hold ends after a count of sets: the
//    deepest L1 at T plus the transfers a stalled USB reader can still
//    deliver (RTL_USB_BUF_COUNT; later samples are lost in the RTL2832's
//    FIFO) plus the packet being filled plus NOISE_HOLD_MARGIN_SETS - every
//    packet that can hold a sample from before T. What this costs a client:
//    the flag falls 4-7 packets after the last noise packet on the rig,
//    ~30-50 ms of clean signal per check.
// Only what the header says changes: bias_tee_enabled, the switching times and
// the calibration that reads them are untouched.
static constexpr int64_t NOISE_HOLD_MARGIN_NS =
    static_cast<int64_t>(4 * 1e9 * NUM_SAMPLES / SAMPLE_RATE);
static constexpr uint64_t NOISE_HOLD_MARGIN_SETS = 2;
struct NoiseStamp {
    // false: a drain starting with the noise off (generic RTL-SDRs, a restart
    // after a flush) starts no hold - nothing in its pipeline predates it
    bool was_on = false;
    bool hold = false;
    int64_t off_ns = 0;      // when the drain saw the noise source off
    uint64_t sets = 0;       // sets collected since then
    uint64_t count = 0;      // the hold's fallback length in sets
    // stamp a set just collected; ref_packet = l1_put number of its
    // reference-channel packet (0 = unknown)
    bool stamp(int num_elements, uint64_t ref_packet) {
        // switching first: it is cleared only after bias_tee_enabled is stored,
        // so a switch-on can't fall between the two reads unseen
        const bool switching = noise_switching_on.load();
        const bool on = switching || bias_tee_enabled.load();
        bool noise = on;
        if (on) {
            hold = false;
        } else {
            if (was_on) {
                hold = true;
                off_ns = steady_now_ns();
                sets = 0;
                size_t depth = 0;
                for (int i = 0; i < num_elements && i < static_cast<int>(devices.size()); i++)
                    if (devices[i]) depth = std::max(depth, devices[i]->l1_buffer_size.load(std::memory_order_relaxed));
                count = depth + RTL_USB_BUF_COUNT + 1 + NOISE_HOLD_MARGIN_SETS;
            }
            if (hold) {
                sets++;
                const double period_ns = 1e9 * NUM_SAMPLES / SAMPLE_RATE;
                const int64_t f = (ref_packet >= 1 && !devices.empty() && devices[0])
                                      ? line_at(*devices[0], ref_packet - 1, period_ns) : INT64_MIN;
                if ((f != INT64_MIN && f >= off_ns + NOISE_HOLD_MARGIN_NS) || sets > count) hold = false;
                else noise = true;
            }
        }
        was_on = on;
        return noise;
    }
};

// Minimal, time-critical L1 -> L2-raw drain (#4). Does ONLY the cheap aligned
// collection: pull one block from each device's L1 in lockstep and hand the
// aligned raw set to the conversion_worker. No IQ conversion, no compensation,
// no TCP serialization here, so USB keep-up is independent of DSP load. Runs at
// realtime priority (below the USB readers).
void sample_processor(const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    set_thread_realtime("sample-drain", RT_PRIO_SAMPLE_DRAIN);

    static bool first_run = true;

    // Serve flush requests from here on (see flush_l1_now); stop on every exit
    drain_thread_id.store(std::this_thread::get_id());
    drain_active.store(true, std::memory_order_release);
    struct DrainActiveGuard { ~DrainActiveGuard() { drain_active.store(false, std::memory_order_release); } } drain_guard;

    // Release only the slots actually filled: recycling an unfilled
    // (moved-from, zero-capacity) slot used to plant empty buffers in the pools.
    auto recycle_partial = [](std::vector<SampleBuffer>& set, int filled) {
        set.resize(static_cast<size_t>(std::max(filled, 0)));
        recycle_raw_set(set);
    };
    // A pending clear_l1_buffer() request: drop the partial set (its buffers
    // are pre-flush) and flush every queue at a quiet point.
    // A pending sweep gate first, then a flush: a flush filed meanwhile (the
    // re-pairing one on the way out of sweep mode) is served after the gate,
    // so it is the last word. A gate still pending once the mode was left
    // (its requester gave up) drops nothing from L1 - but when it is served
    // mid-collection, the partial set (devices 0 .. i) is still dropped: a
    // one-packet slip of those channels, which the paired flush on every
    // way back to coherent repairs.
    auto serve_flush = [](int n) {
        bool served = false;
        if (const uint32_t g = gate_requests.load(std::memory_order_acquire);
            g != gate_completed.load(std::memory_order_relaxed)) {
            gate_hold.store(false, std::memory_order_relaxed);   // the gate itself drains (or sets it again)
            const GateOutcome o = operating_mode.load() != OperatingMode::SWEEP
                                      ? GATE_LEFT : serve_gate_now(n, gate_from_ns.load(std::memory_order_relaxed));
            gate_last_outcome.store(o, std::memory_order_relaxed);
            gate_completed.store(g, std::memory_order_release);
            served = true;
        }
        const uint32_t req = flush_requests.load(std::memory_order_acquire);
        if (req == flush_completed.load(std::memory_order_relaxed)) return served;
        last_served_quiet.store(flush_l1_now(n, true), std::memory_order_relaxed);
        flush_completed.store(req, std::memory_order_release);
        return true;
    };

    startup_flush(std::min(active_num_elements.load(), static_cast<int>(devices.size())));
    NoiseStamp noise_stamp;

    while (global_running && pipeline_running.load(std::memory_order_acquire)) {
        // Re-read per pass: the thread is restarted by a reconfiguration, but a
        // stale count here would index closed channels for a whole run.
        const int num_elements = std::min(active_num_elements.load(),
                                          static_cast<int>(devices.size()));

        // Outer vector recycled from the pool; inner buffers are filled by the
        // L1 dequeues below (each owned by its device's sample_pool).
        serve_flush(num_elements);

        // Sweep mode after a failed gate (a dongle silent or its line short
        // of T): nothing can be kept until the next gate, so every L1 is
        // emptied as packets come - none can overflow while the gate is
        // retried, however long that takes (serve_gate_now)
        if (gate_hold.load(std::memory_order_relaxed)) {
            if (operating_mode.load() != OperatingMode::SWEEP) {
                gate_hold.store(false, std::memory_order_relaxed);
            } else {
                for (int i = 0; i < num_elements; i++) {
                    if (!devices[i]) continue;
                    SampleBuffer discard;
                    while (devices[i]->l1_buffer.try_dequeue(discard)) {
                        devices[i]->l1_buffer_size.fetch_sub(1, std::memory_order_relaxed);
                        devices[i]->sample_pool.release(std::move(discard));
                    }
                }
                std::this_thread::sleep_for(std::chrono::microseconds(500));
                continue;
            }
        }

        auto raw_set = l2_raw_buffer_pool.acquire();
        raw_set.resize(num_elements);
        bool flushed_mid_set = false;
        // Lags scrambled far (l1_keep_pairing): a flush waits until this set is
        // complete - dropping a partial one would slip the channels it holds
        const bool whole_sets = l1_keep_pairing.load(std::memory_order_acquire);
        uint64_t ref_packet = 0;   // the l1_put number of the reference channel's packet (NoiseStamp)

        // -------- Phase 1: Collect in device order (only active elements) --------
        for (int i = 0; i < num_elements; i++) {
            const auto& device = devices[i];

            // Short timeout so we can notice global_running. A single device that
            // keeps timing out while the others produce is starving the set (and
            // overflowing their L1): bound the wait, then declare coherence lost
            // so the watchdog flushes+recalibrates instead of spinning forever on
            // a stuck dongle.
            // Sweep mode waits in 5 ms slices: a hop's gate is filed while the
            // drain may be waiting here for a silent dongle, and every other
            // dongle's L1 fills until it notices (100 ms slices elsewhere;
            // the stuck-device alarm counts the time waited either way)
            const int slice_ms = operating_mode.load(std::memory_order_relaxed) == OperatingMode::SWEEP ? 5 : 100;
            int waited_ms = 0;
            while (!device->l1_buffer.wait_dequeue_timed(raw_set[i], std::chrono::milliseconds(slice_ms))) {
                if (!global_running || !pipeline_running.load(std::memory_order_acquire)) {
                    recycle_partial(raw_set, i);
                    return;
                }
                if (!whole_sets && l1_request_pending()) {
                    break;  // served below, with the partial set dropped
                }
                waited_ms += slice_ms;
                if (waited_ms >= STUCK_DEVICE_MAX_TIMEOUTS * 100) {
                    signal_coherence_lost("sample drain: a device stalled (no data)");
                    waited_ms = 0;  // re-alert periodically if it stays stuck
                }
            }
            if (!whole_sets && l1_request_pending()) {
                // slot i holds a dequeued buffer unless the wait above broke out
                // empty-handed; either way everything collected is pre-flush
                const bool got = !raw_set[i].empty();
                if (got) device->l1_buffer_size.fetch_sub(1, std::memory_order_relaxed);
                recycle_partial(raw_set, got ? i + 1 : i);
                serve_flush(num_elements);
                flushed_mid_set = true;
                break;
            }

            if (!global_running || !pipeline_running.load(std::memory_order_acquire)) {
                device->l1_buffer_size.fetch_sub(1, std::memory_order_relaxed);
                recycle_partial(raw_set, i + 1);
                return;
            }
            if (i == 0) {
                // the head's number: l1_put first, the size after (the callback
                // counts the size before it numbers the packet), so a race
                // gives an earlier number - a later proof, never an early one
                const uint64_t put = device->l1_put.load(std::memory_order_acquire);
                const size_t before = device->l1_buffer_size.fetch_sub(1, std::memory_order_relaxed);
                ref_packet = put >= before ? put - before : 0;
            } else {
                device->l1_buffer_size.fetch_sub(1, std::memory_order_relaxed);
            }

            if (first_run) {
                std::cout << "Sample processor: Position " << i
                     << " -> Channel " << device->index
                     << " (Serial: " << device->serial_number
                     << ", Physical device: " << device->device_id
                     << ") buffer size=" << raw_set[i].size() << std::endl;

                if (device->index != i) [[unlikely]] {
                    std::cerr << "ERROR: Device index mismatch! Position " << i
                         << " has device with index " << device->index << std::endl;
                }
            }
        }

        if (first_run) {
            first_run = false;
            std::cout << "Sample processor: Successfully collected first sample set from "
                 << num_elements << " active channels" << std::endl;
        }

        if (flushed_mid_set) continue;  // partial set already dropped with the flush

        // -------- Phase 2: Hand the aligned raw set to the conversion worker -----
        // If the worker has fallen behind, drop the OLDEST whole aligned set.
        // Dropping a full set is coherence-safe (every channel loses the same
        // set, so the next set stays aligned) - unlike the old per-device L1
        // drop, which shifted one channel by a packet and silently desynced.
        // Not silent: counted here, logged by the worker (no stream I/O on
        // this realtime thread), and the hole it leaves in the sets' seq is
        // told to the 8091 clients with the first set sent after it.
        if (l2_raw_buffer_size.load(std::memory_order_relaxed) >= l2_raw_cap.load(std::memory_order_relaxed)) {
            RawSet discard;
            if (l2_raw_buffer.try_dequeue(discard)) {
                l2_raw_buffer_size.fetch_sub(1, std::memory_order_relaxed);
                recycle_raw_set(discard.ch);
                l2_raw_dropped_sets.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const bool noise = noise_stamp.stamp(num_elements, ref_packet);
        l2_raw_buffer.enqueue(RawSet{std::move(raw_set), ++l2_raw_last_seq, noise});
        l2_raw_buffer_size.fetch_add(1, std::memory_order_relaxed);
    }
}

// ---- Parallel conversion: a set's channels on a small fork-join pool ----
// The conversion worker plus (threads - 1) helpers. run() hands out the
// channels of ONE set through an atomic counter (each channel to exactly one
// thread) and returns when all are converted, before the next set is dequeued:
// sets stay in order, and every channel's state (the trim's and the EQ's
// tails and coefficients) is touched by one thread per set. Whichever thread
// converts a channel next, it sees that state as the last set left it: a
// helper's writes are released by its mutex-protected `pending_` decrement and
// acquired by the worker's wait, and the next set's start is released by the
// worker and acquired by every helper's wait. Scratch buffers in the
// conversion are thread_local, so each helper has its own. Helpers run at
// normal priority like the worker (see conversion_worker on why not RT).
namespace {

class ConvertPool {
public:
    explicit ConvertPool(int helpers) {
        threads_.reserve(static_cast<size_t>(helpers));
        for (int t = 0; t < helpers; ++t) threads_.emplace_back([this, t] { helper_loop(t + 1); });
    }
    ~ConvertPool() {
        {
            std::lock_guard<std::mutex> lk(m_);
            quit_ = true;
        }
        go_.notify_all();
        for (auto& th : threads_) th.join();
    }
    ConvertPool(const ConvertPool&) = delete;
    ConvertPool& operator=(const ConvertPool&) = delete;

    // the priority the helpers take with their next job (set_thread_boost)
    void boost(int prio) {   // (the worker, between runs)
        std::lock_guard<std::mutex> lk(m_);
        prio_ = prio;
    }

    // fn(i) for every i in [0, n), on the calling thread and the helpers;
    // returns when every call has returned
    void run(int n, const std::function<void(int)>& fn) {
        if (threads_.empty() || n <= 1) {
            for (int i = 0; i < n; ++i) fn(i);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_);
            job_ = &fn;
            n_ = n;
            next_.store(0, std::memory_order_relaxed);
            pending_ = static_cast<int>(threads_.size());
            ++gen_;
        }
        go_.notify_all();
        work();  // the worker takes its share
        std::unique_lock<std::mutex> lk(m_);
        done_.wait(lk, [this] { return pending_ == 0; });
        job_ = nullptr;
    }

private:
    void work() {
        for (int i = next_.fetch_add(1, std::memory_order_relaxed); i < n_;
             i = next_.fetch_add(1, std::memory_order_relaxed)) {
            (*job_)(i);
        }
    }
    void helper_loop(int index) {
        const std::string name = "convert" + std::to_string(index);  // <= NUM_DEVICES: fits the 15-char limit
        set_thread_realtime(name.c_str(), 0);
        uint64_t seen = 0;
        int mine = 0;   // this thread's boost
        std::unique_lock<std::mutex> lk(m_);
        for (;;) {
            go_.wait(lk, [&] { return quit_ || gen_ != seen; });
            if (quit_) return;
            seen = gen_;
            const int prio = prio_;
            lk.unlock();
            if (prio != mine) {
                set_thread_boost(prio);
                mine = prio;
            }
            work();
            lk.lock();
            if (--pending_ == 0) done_.notify_one();
        }
    }

    std::mutex m_;
    std::condition_variable go_, done_;
    std::vector<std::thread> threads_;
    const std::function<void(int)>* job_ = nullptr;  // written under m_ before gen_ moves
    int n_ = 0;                                       // likewise
    std::atomic<int> next_{0};
    int prio_ = 0;                                    // likewise
    int pending_ = 0;                                 // helpers still working on this set
    uint64_t gen_ = 0;                                // one per set handed out
    bool quit_ = false;
};

// Conversion threads, worker included: HEIMDALL_CONVERT_THREADS, else
// CONVERT_THREADS, else (0) automatic: CPUs - 1, at most 3. Measured on a
// Pi 4 / Pi 5 (docs/dev/architecture.md *Parallel conversion*): with the
// conversion in blocks (CONVERT_BLOCK) the threads cost at most ~1-2 points
// of a core in all and take 10-60 % off the busiest one; with the per-bin EQ
// they are what keeps a Pi 4 up with a client.
struct ConvertThreads {
    int n;           // threads, the worker included
    bool automatic;  // chosen from the CPU count
};
ConvertThreads convert_thread_config() {
    int n = CONVERT_THREADS;
    if (const char* e = std::getenv("HEIMDALL_CONVERT_THREADS")) {
        char* end = nullptr;
        const long v = std::strtol(e, &end, 10);
        if (end != e && *end == '\0' && v >= 0 && v <= NUM_DEVICES) {
            n = static_cast<int>(v);
        } else {
            std::cerr << "HEIMDALL_CONVERT_THREADS=" << e << " ignored (0 - " << NUM_DEVICES << ")" << std::endl;
        }
    }
    if (n <= 0) {
        const int cpus = static_cast<int>(std::thread::hardware_concurrency());
        return {std::clamp(cpus - 1, 1, 3), true};
    }
    return {std::clamp(n, 1, NUM_DEVICES), false};
}

// Conversion block (samples): HEIMDALL_CONVERT_BLOCK, else CONVERT_BLOCK;
// 0 = the whole set
int convert_block_config() {
    int b = CONVERT_BLOCK;
    if (const char* e = std::getenv("HEIMDALL_CONVERT_BLOCK")) {
        char* end = nullptr;
        const long v = std::strtol(e, &end, 10);
        if (end != e && *end == '\0' && v >= 0 && v <= 1 << 20) {
            b = static_cast<int>(v);
        } else {
            std::cerr << "HEIMDALL_CONVERT_BLOCK=" << e << " ignored (0 - " << (1 << 20) << ")" << std::endl;
        }
    }
    return std::max(b, 0);
}

// TEST ONLY - HEIMDALL_TEST_CONVERT_STALL=<every>:<ms>: the conversion worker
// sleeps <ms> after every <every>-th set, so it falls behind and the drain
// drops sets at the L2-raw cap on a machine that keeps up (checks of the
// drop count and the 8091 gap signal; docs/dev/configuration.md). Unset in
// normal use; read once per worker start.
struct ConvertStall {
    uint64_t every = 0;
    int ms = 0;
};
ConvertStall convert_stall_config() {
    ConvertStall s;
    const char* e = std::getenv("HEIMDALL_TEST_CONVERT_STALL");
    if (!e || !*e) return s;
    char* end = nullptr;
    const long long every = std::strtoll(e, &end, 10);
    long ms = -1;
    if (end != e && *end == ':') {
        const char* m = end + 1;
        ms = std::strtol(m, &end, 10);
        if (end == m || *end != '\0') ms = -1;
    }
    if (every >= 1 && ms >= 1 && ms <= 10000) {
        s.every = static_cast<uint64_t>(every);
        s.ms = static_cast<int>(ms);
        std::cerr << "HEIMDALL_TEST_CONVERT_STALL: the conversion stalls " << s.ms << " ms after every "
                  << s.every << " set(s) - a TEST setting, sets will be dropped" << std::endl;
    } else {
        std::cerr << "HEIMDALL_TEST_CONVERT_STALL=" << e << " ignored (<every>:<ms>, ms 1 - 10000)" << std::endl;
    }
    return s;
}

}  // namespace

// Heavy DSP stage (#4): consume aligned raw sets, convert uint8 IQ -> complex
// with phase/lag/EQ compensation (parallel across channels on ConvertPool),
// broadcast every set to the TCP/RTL-TCP streamers in order, and push the
// converted set to L2 for the correlation processor. Decoupled from the drain
// so it can fall behind (dropping whole sets upstream at L2-raw) without ever
// stalling USB reads. The per-channel FIR state stays correct: sets are
// processed in order (each set's channels are joined before the next set),
// and the parallel loop touches each channel's state from exactly one task.
std::atomic<uint64_t> convert_boosts{0};

bool pipeline_behind() {
    // (the conversion worker only, once per set)
    static int64_t until_ns = 0;
    static uint64_t drops_seen = 0;
    const uint64_t drops = l2_raw_dropped_sets.load(std::memory_order_relaxed);
    bool behind = drops != drops_seen || l2_raw_buffer_size.load(std::memory_order_relaxed) >= BEHIND_L2_RAW_SETS;
    drops_seen = drops;
    for (const auto& d : devices)
        if (d && d->l1_buffer_size.load(std::memory_order_relaxed) >= BEHIND_L1_PACKETS) behind = true;
    const int64_t now = steady_now_ns();
    if (behind) until_ns = now + BEHIND_HOLD_MS * 1'000'000LL;
    return now < until_ns;
}

namespace {
// The conversion's catch-up priority (config.h CONVERT_BOOST_*): raised while
// sets pile up in L2-raw, in bursts. The queue holds ~107 ms, so nothing slower
// than this can save it; what loads the computer is lowered by the clients
// (pipeline_behind). Test: HEIMDALL_CONVERT_BOOST=0 leaves it off.
class CatchUp {
public:
    explicit CatchUp(ConvertPool& pool) : pool_(pool) {
        const char* e = std::getenv("HEIMDALL_CONVERT_BOOST");
        off_ = e && std::strcmp(e, "0") == 0;
    }
    ~CatchUp() { if (on_) set_thread_boost(0); }
    // before each set, with the number still waiting
    void step(size_t waiting) {
        if (off_) return;
        if (!on_) {
            const size_t limit = l2_raw_cap.load(std::memory_order_relaxed) < L2_RAW_MAX ? CONVERT_BOOST_DEPTH_CAL
                                                                                          : CONVERT_BOOST_DEPTH;
            if (waiting < limit) return;
            const int64_t now = steady_now_ns();
            if (now < rest_until_ns_) return;
            if (!set_thread_boost(RT_PRIO_CONVERT_BOOST)) { off_ = true; return; }   // not granted (USB readers' line says so)
            on_ = true;
            since_ns_ = now;
            pool_.boost(RT_PRIO_CONVERT_BOOST);
            convert_boosts.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const int64_t now = steady_now_ns();
        const bool long_enough = now - since_ns_ >= CONVERT_BOOST_MAX_MS * 1'000'000LL;
        if (waiting > 0 && !long_enough) return;
        set_thread_boost(0);
        pool_.boost(0);
        on_ = false;
        if (long_enough) rest_until_ns_ = now + CONVERT_BOOST_REST_MS * 1'000'000LL;
    }

private:
    ConvertPool& pool_;
    bool off_ = false, on_ = false;
    int64_t since_ns_ = 0, rest_until_ns_ = 0;
};
}  // namespace

void conversion_worker(const std::vector<std::unique_ptr<SDRDevice>>& devices,
                       TcpDataServer* tcp_data_server,
                       RtlTcpServer* rtl_tcp_server) {
    // Name only, NORMAL priority on purpose (but see CatchUp). This stage allocates (ComplexBuffers,
    // the ~160 KB TCP packet) and takes the TCP clients_mutex / glibc arena lock;
    // at realtime priority those become unbounded priority-inversion sources
    // against normal-priority web/correlation threads. It does not need RT: if it falls
    // behind, whole aligned sets drop at L2-raw (coherence-safe) and only the
    // converted-output rate dips - USB keep-up is unaffected (that is the drain).
    set_thread_realtime("convert", 0);

    const ConvertThreads ct = convert_thread_config();
    ConvertPool pool(ct.n - 1);
    CatchUp catch_up(pool);
    SetConversionState conv_state;
    conv_state.block = convert_block_config();
    std::cout << "Conversion: " << ct.n << " thread(s)"
              << (ct.automatic ? " (automatic)" : "")
              << ", blocks of " << (conv_state.block > 0 ? std::to_string(conv_state.block) : std::string("a whole set"))
              << std::endl;
    const ConvertStall stall = convert_stall_config();
    uint64_t sets_converted = 0;
    // The 8091 gap signal: the seq of the last set sent to the taps. A hole
    // in seq before the next set sent is the sets that never went out - the
    // drain's drops at the L2-raw cap, and also the sets a downstream flush
    // emptied from L2-raw or caught mid-conversion - told in that next set's
    // header: exactly once, with the set that follows the hole. Across an L1
    // flush (retune, coherence recovery, lag reset, sweep hop) the count is a
    // lower bound: the packets the flush empties from L1 never became sets;
    // those events show in the header by themselves (frequency, state, flags).
    bool sent_any = false;
    uint64_t sent_seq = 0;
    // The drop count's log line, throttled (here, not on the realtime drain)
    uint64_t drops_reported = 0;
    std::chrono::steady_clock::time_point drops_logged{};
    while (global_running && pipeline_running.load(std::memory_order_acquire)) {
        // Read BEFORE the dequeue: a set dequeued before a flush must carry
        // the pre-flush epoch (see l2_flush_epoch)
        const uint32_t epoch = l2_flush_epoch.load(std::memory_order_acquire);
        RawSet raw_set;
        // Sweep mode waits in short slices: a wait that spans a flush keeps
        // the epoch read before it, so the first set after every hop's flush
        // (the first valid one, a packet period later) was dropped as
        // "converted across a flush" - a whole packet of every hop.
        // Re-reading the epoch every 2 ms drops nothing that wasn't dequeued
        // after the flush (every dequeue still follows its own epoch read).
        const auto wait = operating_mode.load(std::memory_order_relaxed) == OperatingMode::SWEEP
                              ? std::chrono::milliseconds(SWEEP_CONVERT_WAIT_MS) : std::chrono::milliseconds(100);
        if (!l2_raw_buffer.wait_dequeue_timed(raw_set, wait)) {
            if (!global_running || !pipeline_running.load(std::memory_order_acquire)) return;
            continue;  // timeout: nothing to convert yet
        }
        // Matched with the drain's fetch_add on EVERY dequeue - including the
        // stop path below, which used to return first and leave a phantom +1
        // in the depth counter after each pipeline stop (element-count change).
        l2_raw_buffer_size.fetch_sub(1, std::memory_order_relaxed);
        if (!global_running || !pipeline_running.load(std::memory_order_acquire)) {
            recycle_raw_set(raw_set.ch);
            return;
        }

        // The drain's drops, on stderr at most every 5 s (one relaxed load
        // per set otherwise)
        if (const uint64_t dropped = l2_raw_dropped_sets.load(std::memory_order_relaxed); dropped != drops_reported) {
            const auto now = std::chrono::steady_clock::now();
            if (drops_reported == 0 || now - drops_logged >= std::chrono::seconds(5)) {
                std::cerr << "Sample pipeline: conversion fell behind, dropped " << (dropped - drops_reported)
                          << " set(s) (" << (raw_set.ch.empty() ? size_t{0} : raw_set.ch[0].size() / 2)
                          << " samples per channel each; " << dropped << " since the start) - "
                          << "the computer can't keep up; 8091 clients are told of the gap" << std::endl;
                drops_reported = dropped;
                drops_logged = now;
            }
        }

        // -------- Convert (in place into the pooled set) --------
        // Channel count comes from the SET, not a captured constant: the drain
        // sizes each aligned set to the element count it collected under.
        const int num_elements = static_cast<int>(std::min(raw_set.ch.size(), devices.size()));

        auto complex_samples = l2_buffer_pool.acquire();
        complex_samples.resize(num_elements);
        snapshot_conversion_state(conv_state, num_elements);
        conv_state.epoch = epoch;
        // conv_state is only read by the tasks; each writes its own complex_samples[i]
        const auto convert_one = [&](int i) {
            auto& sb = raw_set.ch[i];
            // sb.size() is bytes of interleaved IQ; divide by 2 for complex count
            samples_to_complex_with_compensation(
                sb.data(), static_cast<int>(sb.size()) / 2, devices[i]->index,
                conv_state, complex_samples[i]);
        };
        catch_up.step(l2_raw_buffer_size.load(std::memory_order_relaxed));
        pool.run(num_elements, convert_one);

        // -------- Broadcast + push to L2, unless flushed meanwhile --------
        // Under the flush mutex with the epoch re-checked, so a flush can't
        // land between the check and the handoff: a set converted across a
        // flush goes neither to the TCP taps nor to L2 (calibration). Safe to
        // broadcast under it: the data server reads the phase state with a
        // try_lock (get_phase_compensation_state_nonblocking), and its
        // clients_mutex / the RTL-TCP buffer lock never wait on a flush.
        {
            std::lock_guard<std::mutex> flush_lock(l2_flush_mutex);
            if (l2_flush_epoch.load(std::memory_order_relaxed) != epoch) {
                l2_buffer_pool.release(std::move(complex_samples));
            } else {
                // Sweep mode: count the sets sent as valid (retuning flag 0
                // before and after the header was built, so the header said
                // 0 too) - a hop's dwell lasts until one has gone out
                const bool sweep = operating_mode.load(std::memory_order_relaxed) == OperatingMode::SWEEP;
                const bool valid_before = sweep && !sweep_state.retuning_in_progress.load();
                // sets dropped between the last set sent and this one (see sent_seq)
                uint64_t dropped_before = 0;
                if (sent_any && raw_set.seq > sent_seq + 1) dropped_before = raw_set.seq - sent_seq - 1;
                sent_any = true;
                sent_seq = raw_set.seq;
                if (tcp_data_server) tcp_data_server->broadcast_data(complex_samples, dropped_before, raw_set.noise);
                if (rtl_tcp_server)  rtl_tcp_server->broadcast_data(complex_samples);
                if (valid_before && !sweep_state.retuning_in_progress.load()) sweep_note_valid_set();

                // Drop oldest if full - coherence-safe
                if (l2_buffer_size.load(std::memory_order_relaxed) >= BUFFER_SIZE) {
                    std::vector<ComplexBuffer> discard;
                    if (l2_buffer.try_dequeue(discard)) {
                        l2_buffer_size.fetch_sub(1, std::memory_order_relaxed);
                        l2_buffer_pool.release(std::move(discard));
                    }
                }
                l2_buffer.enqueue(std::move(complex_samples));
                l2_buffer_size.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // -------- Recycle the raw set (inner buffers -> per-device pools) --------
        recycle_raw_set(raw_set.ch);

        if (stall.every && ++sets_converted % stall.every == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(stall.ms));   // TEST ONLY (convert_stall_config)
    }
}

void signal_coherence_lost(const char* reason) {
    // Latch the flag (set exactly once per outstanding event) and tally it. The
    // watchdog clears the flag when it begins recovery, so a desync that recurs
    // after recovery re-arms cleanly. Logging is throttled to the first setter so
    // a storm of callback overflows doesn't flood the console.
    bool expected = false;
    if (coherence_lost.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        uint32_t n = coherence_event_count.fetch_add(1, std::memory_order_relaxed) + 1;
        std::cerr << "!! COHERENCE LOST (event #" << n << "): " << reason
                  << " - flushing and recalibrating" << std::endl;
    }
}

// Flush the aligned L2-raw staging queue, returning inner buffers to their
// per-device pools. Folded into clear_l1_buffer()/clear_l2_buffer() below so
// every existing stale-data flush (frequency change, scanner retune, lag reset,
// coherence recovery) also drains L2-raw - otherwise stale raw sets sitting
// between L1 and L2 would be converted and leak downstream after the flush.
void clear_l2_raw_buffer() {
    RawSet discard;
    while (l2_raw_buffer.try_dequeue(discard)) {
        l2_raw_buffer_size.fetch_sub(1, std::memory_order_relaxed);
        recycle_raw_set(discard.ch);
    }
    // NO store(0): these size counters are maintained purely by matched
    // fetch_add (on enqueue) / fetch_sub (on every dequeue, including the loop
    // above), so they track the true depth and never underflow. A store(0) here
    // would race a concurrent producer enqueue/consumer dequeue and could leave a
    // phantom item whose later fetch_sub wraps the size_t to SIZE_MAX -
    // permanently defeating the depth cap and (for L1) wedging the callback's
    // "L1 full" check so every packet is dropped.
}

uint32_t sweep_valid_sets_barrier() {
    std::lock_guard<std::mutex> flush_lock(l2_flush_mutex);
    return sweep_state.valid_sets.load();
}

// Everything downstream of L1: bump the flush epoch, empty L2-raw and L2.
static void flush_downstream() {
    std::lock_guard<std::mutex> flush_lock(l2_flush_mutex);
    clear_l2_raw_buffer();
    std::vector<ComplexBuffer> discard;
    while (l2_buffer.try_dequeue(discard)) {
        l2_buffer_size.fetch_sub(1, std::memory_order_relaxed);
        l2_buffer_pool.release(std::move(discard));  // Return to pool
    }
    // No store(0): see clear_l2_raw_buffer (avoids the size_t underflow race).
    // Epoch AFTER the clears: bumped first, a worker could read the new epoch
    // and still dequeue a stale set the clear hadn't reached yet
    l2_flush_epoch.fetch_add(1, std::memory_order_acq_rel);
}

// quiet: nothing on stdout, and the "did not respond" fault throttled (the
// re-pairing flush on leaving sweep mode)
static bool clear_l1_buffer_impl(bool quiet) {
    if (!quiet) std::cout << "Clearing L1 buffers for all devices..." << std::endl;
    // The drain performs the flush (see flush_l1_now); wait for it. Flush
    // directly when there is no drain (pipeline stopped) or it doesn't answer.
    bool served = false, found_quiet = true;
    if (drain_active.load(std::memory_order_acquire) &&
        drain_thread_id.load() != std::this_thread::get_id()) {
        const uint32_t req = flush_requests.fetch_add(1, std::memory_order_acq_rel) + 1;
        for (int waited_ms = 0; waited_ms < 500 && !served; waited_ms++) {
            if (static_cast<int32_t>(flush_completed.load(std::memory_order_acquire) - req) >= 0) {
                served = true;
                found_quiet = last_served_quiet.load(std::memory_order_relaxed);
                break;
            }
            if (!drain_active.load(std::memory_order_acquire)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!served) {
            // throttled against the last LOG line (an exchange on every
            // occurrence kept a fault recurring faster than 10 s silent)
            static std::atomic<int64_t> last_warn_ns{-20'000'000'000LL};
            const int64_t now = steady_now_ns();
            const bool log = !quiet || now - last_warn_ns.load() > 10'000'000'000LL;
            if (log) last_warn_ns.store(now);
            if (log) std::cerr << "L1 flush: sample drain did not respond - flushing directly" << std::endl;
        }
    }
    if (!served) found_quiet = flush_l1_now(active_num_elements.load(), true);
    // AFTER the L1 flush: a set the drain completed before serving it went
    // into L2-raw, and anything already downstream is older still
    flush_downstream();
    return found_quiet;
}

void clear_l1_buffer() { clear_l1_buffer_impl(false); }
bool clear_l1_buffer_paired() { return clear_l1_buffer_impl(true); }

void sweep_gates_quiesce() {
    // (the mode has left SWEEP and no gate can be filed any more: the
    // caller holds sweep.cpp's flush_mutex) Every gate filed is served by
    // the drain before this returns - a stale one (its requester gave up
    // when the mode was left) is completed without touching L1 but still
    // drops the partial set it interrupted - so the re-pairing flush that
    // follows is the last thing to touch the pairing. No drain: nothing to
    // serve them, nothing streams.
    gate_hold.store(false, std::memory_order_relaxed);
    const int64_t give_up = steady_now_ns() + 1'000'000'000LL;
    while (gate_completed.load(std::memory_order_acquire) != gate_requests.load(std::memory_order_acquire)) {
        if (!drain_active.load(std::memory_order_acquire) || steady_now_ns() > give_up) {
            if (drain_active.load(std::memory_order_acquire))
                std::cerr << "Sweep: the sample drain did not serve a pending gate within 1 s of leaving sweep mode"
                          << std::endl;
            gate_completed.store(gate_requests.load(std::memory_order_acquire), std::memory_order_release);
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

int sweep_gate_l1(int64_t from_ns) {
    int result = -2;   // 1 done, 0 not (a dongle stalled, too slow, no answer), -1 mode left, -2 no drain
    if (drain_active.load(std::memory_order_acquire) && drain_thread_id.load() != std::this_thread::get_id()) {
        gate_from_ns.store(from_ns, std::memory_order_relaxed);
        const uint32_t req = gate_requests.fetch_add(1, std::memory_order_acq_rel) + 1;
        // the drain starts it at its next packet (or its 100 ms wait's end);
        // the gate itself ends within GATE_MAX_NS
        const int64_t give_up = std::max(steady_now_ns(), from_ns) + 600'000'000LL;
        for (;;) {
            if (static_cast<int32_t>(gate_completed.load(std::memory_order_acquire) - req) >= 0) {
                const int o = gate_last_outcome.load(std::memory_order_relaxed);
                result = o == GATE_DONE ? 1 : o == GATE_LEFT ? -1 : 0;
                break;
            }
            if (!drain_active.load(std::memory_order_acquire)) { result = -2; break; }
            // leaving the mode: don't wait (the drain completes it without effect)
            if (operating_mode.load() != OperatingMode::SWEEP) { result = -1; break; }
            if (steady_now_ns() > give_up) {
                result = 0;
                gate_failed_count.fetch_add(1, std::memory_order_relaxed);
                static std::atomic<int64_t> last_warn_ns{-20'000'000'000LL};
                const int64_t now = steady_now_ns();
                if (now - last_warn_ns.load() > 10'000'000'000LL) {
                    last_warn_ns.store(now);
                    std::cerr << "Sweep: the sample drain did not serve a hop's gate in 600 ms" << std::endl;
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
    if (result == -2) {
        // no drain (the pipeline stopped or not started): nothing streams,
        // so nothing can straddle - empty L1 directly
        flush_l1_now(active_num_elements.load(), true, false);
        result = 1;
    }
    // AFTER L1, as every flush: what the drain completed before the gate is
    // in L2-raw or in the conversion worker's hands
    flush_downstream();
    return result;
}

void clear_l2_buffer() {
    std::cout << "Clearing entire L2 buffer..." << std::endl;
    flush_downstream();  // L2-raw too, so it can't refill L2
}

void clear_l2_buffer_quiet() { flush_downstream(); }
