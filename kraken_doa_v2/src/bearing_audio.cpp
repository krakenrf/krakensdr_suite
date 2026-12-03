// Bearing audio: the received audio recorded with the bearing history
// (bearing_audio.hpp, docs/dev/bearing-audio.md - section 7 is this file's
// design: the pairing with the tracks, the stamps, the limit, the CPU).
//
// Threads:
//   taps     the decimation thread (feed_iq) and the decoders' threads
//            (feed_voice): a copy into in_q under in_mu, nothing else
//   "baud-dsp"    per VFO: the pre-roll ring, the squelch / hang, the demod,
//            the Opus encoder, the runs and their chunks -> st_q
//   "baud-store"  the chunks' tracks (bhist::audio_track), the database
//            writes (one transaction every COMMIT_MS), the size limit, the
//            deletions; the status
//   "baud-read"   BRG_AUD_Q and the route, on a read-only connection of its own
// No lock is held while calling into another module, so the lock order with
// bearing_history.cpp (its mu -> s_mu in status_json) cannot invert.
#include "bearing_audio.hpp"

#include "bearing_history.hpp"
#include "config.hpp"
#include "decimator_manager.hpp"
#include "digital/digital_decoder.hpp"
#include "doa_logger.hpp"
#include "globals.hpp"
#include "playback.hpp"
#include "signal_processing/music_processor.hpp"
#include "utils/disk_util.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

#include <opus/opus.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#ifdef __linux__
#include <pthread.h>
#endif

namespace baud {

#ifdef BAUD_TEST
// the test harness (the job's scratch folder) drives the clock, the disk's free
// bytes, the bearing store's id and the track lookup; nothing changes otherwise
namespace test {
std::function<int64_t()> now;
std::function<int64_t()> free_bytes;
std::function<std::string()> store;
std::function<int64_t(int, double, int64_t, int64_t)> resolve;
std::function<double()> wall_off;   // the wall clock - the steady clock (ms)
}  // namespace test
#endif

namespace {

using cf = std::complex<float>;
const char* const DB_FILE = "bearing_audio.sqlite";
constexpr int FORMAT = 1;
constexpr int64_t COMMIT_MS = 2000;          // the chunks are written in one transaction this often
constexpr size_t COMMIT_CHUNKS = 200;        // ... or when this many wait
constexpr size_t STORE_Q_MAX = 1500;         // chunks waiting for the writer (~25 min of one VFO) - then dropped
constexpr size_t PENDING_MAX = 64;           // chunks per VFO waiting for their track
constexpr double QUEUE_S = 3.0;              // input per VFO waiting for the dsp thread at most ...
constexpr size_t QUEUE_BYTES = 16u << 20;    // ... and every VFO's together
constexpr int64_t RESERVE_BYTES = 100LL << 20;   // the disk keeps this much free (rot::RESERVE, voice2text's)
constexpr int64_t TRIM_BATCH = 400;          // chunks deleted per transaction by the limit
constexpr int TRIM_BATCHES = 25;             // ... and per pass (the writer goes on between passes)
constexpr double TRIM_TO = 0.95;             // the limit trims down to this share of it
constexpr int64_t STALL_MS = 400;            // a VFO without blocks: its run ends when the stream is this far past its hang
constexpr int64_t STALL_IDLE_MS = 3000;      // no packet this long (steady): every run ends
constexpr double RUN_SETTLE_MS = 3000;       // a run's first chunks are held back this long (its start may still move earlier)
constexpr double RF_STEP_HZ = 2500;          // a VFO moved further ends its run (a chunk is on one frequency)
constexpr int64_t READ_Q_MAX = 8;            // route requests waiting for the reader
constexpr int OPUS_COMPLEXITY = 3;           // (section 7: CPU) voice at 16 kbit/s

#ifdef BAUD_TEST
int64_t wall_ms() { return test::now ? test::now() : std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
#else
int64_t wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
#endif
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void name_thread(const char* n) {
#ifdef __linux__
    pthread_setname_np(pthread_self(), n);
#else
    (void)n;
#endif
}

std::atomic<bool> g_on{false};
std::atomic<double> g_mb{DEFAULT_MB};
std::atomic<bool> g_running{false};
std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_dropped_ms{0};       // audio dropped at the input queue (ms; the status counts it in chunks)
std::atomic<uint64_t> g_dropped_chunks{0};   // chunks dropped after encoding (writer queue, failed writes, the reserve)

// ============================================================================
// status (s_mu)
// ============================================================================
std::mutex s_mu;
struct Status {
    int64_t bytes = 0, oldest_s = 0, newest_s = 0;
    std::set<int> rec;
    std::string err;
    uint64_t ver = 1, sent = 0;
} g_st;
void st_changed() {   // s_mu held
    g_st.ver++;
}

// ============================================================================
// the stream clock (the decimation thread's)
// ============================================================================
// The IQ stream's sample count, anchored to the steady clock by the packets'
// arrivals: a packet can come late (a stalled link, a busy machine), never
// early, so the anchor (the steady time of the epoch's sample 0) is the lower
// envelope of "arrival - samples so far / rate": it follows an earlier arrival
// at once and a later one by at most CREEP_PPM (the sample clock's own drift
// against the steady clock - a crystal is good to ~50 ppm). The wall clock is
// the steady clock + an offset read at every packet; a step of the offset is
// a discontinuity (NTP's slewing is not one). Discontinuities also: packets
// lost after the parse (the numbers jump: the count goes on by them), a
// reconnect (a new epoch), heimdall calibrating (a new epoch at every packet:
// its flushes drop samples), lateness lasting LASTING_MS (samples the sender
// left out look like lateness that never comes back) and, once settled, a
// packet more than LOSS_MS earlier than the anchor.
constexpr double CREEP_PPM = 200;
constexpr double LOSS_MS = 15;
constexpr double WALL_STEP_MS = 50;
constexpr double SETTLE_MS = 10000;   // an epoch's first seconds: an early packet corrects the anchor (a late start)
constexpr double LASTING_MS = 60000;  // lateness this long without one packet on time: samples were left out
struct StreamClock {
    bool init = false;
    uint64_t seq = 0;
    uint32_t last_n = 0;
    double k = 0;              // the epoch's samples before this packet
    double anchor = 0;         // steady ms of the epoch's sample 0
    double off = 0;            // wall - steady (ms)
    double last_arrival = 0;   // steady ms
    double epoch_start = 0;    // steady ms
    double late_since = -1;    // steady ms the packets began to come late (-1: on time)
    double late_min = 0;       // the earliest anchor they showed since
    uint64_t disc = 0;
} g_sc;
std::atomic<int64_t> g_stream_ms{0};       // the wall ms the stream clock has reached (the end of the newest packet)
std::atomic<int64_t> g_stream_steady{0};   // ... updated then (steady ms)
std::atomic<uint64_t> g_stream_disc{0};

double steady_ms_d(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(t.time_since_epoch()).count();
}

// ============================================================================
// the taps -> the dsp thread
// ============================================================================
struct In {
    int vfo = -1;
    bool voice = false;
    std::vector<cf> x;           // IQ
    std::vector<float> v;        // voice, 8 kHz
    float rate = 0;
    double rf = 0;
    DemodulatorMode mode = DemodulatorMode::NBFM;
    bool sq_on = false, sq_open = false, dig = false;
    uint64_t seq = 0;
    uint64_t disc = 0;           // the stream clock's discontinuity number
    int64_t t_ms = 0;            // wall ms of the first sample (voice: of the block's end)
};
std::mutex in_mu;
std::condition_variable in_cv;
std::deque<In> in_q;
std::map<int, size_t> in_bytes;   // per VFO, waiting
size_t in_total = 0;

bool gates_global() {
    return g_running.load(std::memory_order_relaxed) && g_on.load(std::memory_order_relaxed) && bhist::enabled() &&
           !multi_tuner_mode() && doa_enabled.load(std::memory_order_relaxed) && !playback::active() && !doa_is_calibrating();
}

void push_in(In&& in, size_t bytes, double dur_s) {
    {
        std::lock_guard<std::mutex> lk(in_mu);
        if (in.vfo < 0 && in_q.size() > 4096) return;   // (ticks: the dsp thread is far behind - it has blocks to go by)
        size_t& q = in_bytes[in.vfo];
        const double rate_bytes = in.voice ? 8000.0 * 4 : static_cast<double>(in.rate) * sizeof(cf);
        if (bytes && (q + bytes > std::max<double>(64 * 1024, QUEUE_S * rate_bytes) || in_total + bytes > QUEUE_BYTES)) {
            // (the dsp thread sees the sequence jump / the gap: its run ends there)
            g_dropped_ms.fetch_add(static_cast<uint64_t>(std::llround(dur_s * 1000)), std::memory_order_relaxed);
            return;
        }
        q += bytes;
        in_total += bytes;
        in_q.push_back(std::move(in));
    }
    in_cv.notify_one();
}

// ============================================================================
// chunks: dsp -> the writer
// ============================================================================
struct Chunk {
    int vfo = -1;
    double rf = 0;
    int64_t t = 0;               // wall ms of its first sample (decoded)
    uint16_t flags = 0;
    uint64_t run = 0;
    int n = 0;                   // packets
    std::string data;            // n x {u16 len, bytes}
    int64_t end() const { return t + static_cast<int64_t>(n) * FRAME_MS; }
};
std::mutex st_mu;
std::condition_variable st_cv;
std::deque<Chunk> st_q;
std::deque<std::function<void(struct Store&)>> st_jobs;

void put16(std::string& s, uint16_t v) {
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>(v >> 8));
}
void put32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; i++) s.push_back(static_cast<char>(v >> (8 * i)));
}
void put64(std::string& s, uint64_t v) {
    for (int i = 0; i < 8; i++) s.push_back(static_cast<char>(v >> (8 * i)));
}
uint16_t get16(const unsigned char* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

void emit_chunk(Chunk&& c) {
    if (c.n <= 0) return;
    {
        std::lock_guard<std::mutex> lk(st_mu);
        if (st_q.size() >= STORE_Q_MAX) {
            g_dropped_chunks.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        st_q.push_back(std::move(c));
    }
    st_cv.notify_one();
}

// ============================================================================
// the dsp thread: runs
// ============================================================================
std::atomic<uint64_t> g_run_seq{0};
uint64_t g_run_base = 0;

struct Run {
    OpusEncoder* enc = nullptr;
    int rate = 48000;            // the encoder's input rate
    int frame = 960;             // samples of 20 ms at it
    int64_t t0 = 0;              // wall ms of the first decoded sample (the first input sample - the lookahead)
    int64_t la_ms = 0;
    uint64_t id = 0;
    int64_t packets = 0;         // encoded so far
    int64_t t_first = 0;         // stamp of the first input sample
    double in_ms = 0;            // input fed so far (ms; the demodulator's own delay left out)
    // its first RUN_SETTLE_MS: the chunks are held back - an earlier anchor (the
    // stream clock settles on its earliest packets) still moves them all
    std::vector<Chunk> held;
    bool settled = false;
    double rf = 0;
    std::vector<float> pend;     // < one frame
    Chunk cur;
    bool active() const { return enc != nullptr; }
    // wall ms the next input sample has on the run's count
    int64_t expected() const {
        return t0 + la_ms + static_cast<int64_t>(std::llround((static_cast<double>(packets) * frame + static_cast<double>(pend.size())) * 1000.0 / rate));
    }
};

bool run_begin(Run& r, int rate, int64_t t_first, double rf, int vfo) {
    int err = 0;
    r.enc = opus_encoder_create(rate, 1, OPUS_APPLICATION_VOIP, &err);
    if (!r.enc || err != OPUS_OK) {
        r.enc = nullptr;
        return false;
    }
    opus_encoder_ctl(r.enc, OPUS_SET_BITRATE(BRG_AUD_KBPS * 1000));
    opus_encoder_ctl(r.enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(r.enc, OPUS_SET_COMPLEXITY(OPUS_COMPLEXITY));
    opus_int32 la = 0;
    opus_encoder_ctl(r.enc, OPUS_GET_LOOKAHEAD(&la));
    r.rate = rate;
    r.frame = rate / 50;
    r.la_ms = std::llround(la * 1000.0 / rate);
    // (the decoder's output lags the input by the lookahead: the stamps are the
    // decoded audio's, so sample k of a decoded run is at t0 + k / 48 ms)
    r.t0 = t_first - r.la_ms;
    r.t_first = t_first;
    r.in_ms = 0;
    r.held.clear();
    r.settled = false;
    r.id = g_run_base + g_run_seq.fetch_add(1);
    r.packets = 0;
    r.rf = rf;
    r.pend.clear();
    r.cur = Chunk();
    r.cur.vfo = vfo;
    r.cur.rf = rf;
    r.cur.t = r.t0;
    r.cur.flags = FLAG_RUN_START;
    r.cur.run = r.id;
    return true;
}

void run_frame(Run& r, const float* f) {
    unsigned char out[1500];
    const int len = opus_encode_float(r.enc, f, r.frame, out, sizeof out);
    if (len <= 0) {
        // (never seen: the frame is left out - the run's later stamps would be 20 ms late, inside T3)
        static int64_t logged = 0;
        if (steady_ms() - logged > 60000) {
            logged = steady_ms();
            std::cerr << "Bearing audio: Opus encode failed (" << len << ")" << std::endl;
        }
        return;
    }
    put16(r.cur.data, static_cast<uint16_t>(len));
    r.cur.data.append(reinterpret_cast<const char*>(out), static_cast<size_t>(len));
    r.cur.n++;
    r.packets++;
    if (r.cur.n >= CHUNK_PACKETS) {
        Chunk c = std::move(r.cur);
        r.cur = Chunk();
        r.cur.vfo = c.vfo;
        r.cur.rf = c.rf;
        r.cur.run = c.run;
        r.cur.t = r.t0 + r.packets * FRAME_MS;
        if (!r.settled && r.in_ms >= RUN_SETTLE_MS) {
            r.settled = true;
            for (auto& h : r.held) emit_chunk(std::move(h));
            r.held.clear();
        }
        if (r.settled) emit_chunk(std::move(c));
        else r.held.push_back(std::move(c));
    }
}

void run_pcm(Run& r, const float* x, size_t n) {
    size_t i = 0;
    while (i < n) {
        if (r.pend.empty() && n - i >= static_cast<size_t>(r.frame)) {
            run_frame(r, x + i);
            i += static_cast<size_t>(r.frame);
            continue;
        }
        const size_t k = std::min(n - i, static_cast<size_t>(r.frame) - r.pend.size());
        r.pend.insert(r.pend.end(), x + i, x + i + k);
        i += k;
        if (r.pend.size() == static_cast<size_t>(r.frame)) {
            run_frame(r, r.pend.data());
            r.pend.clear();
        }
    }
}

void run_end(Run& r) {
    if (!r.enc) return;
    // the encoder's lookahead and the last partial frame (zeros): every input
    // sample is in a packet
    std::vector<float> z(static_cast<size_t>(r.la_ms * r.rate / 1000 + 1), 0.0f);
    run_pcm(r, z.data(), z.size());
    if (!r.pend.empty()) {
        r.pend.resize(static_cast<size_t>(r.frame), 0.0f);
        run_frame(r, r.pend.data());
        r.pend.clear();
    }
    for (auto& h : r.held) emit_chunk(std::move(h));
    r.held.clear();
    if (r.cur.n > 0) emit_chunk(std::move(r.cur));
    r.cur = Chunk();
    opus_encoder_destroy(r.enc);
    r.enc = nullptr;
}

// the drift rule (T3): the block's stamp (the stream clock: lateness filtered
// out already) against the run's count - the anchor moved for good (the
// sample clock's drift, NTP slewing the wall clock, a late start settling)
bool run_drifted(Run& r, int64_t tb) {
    const int64_t d = tb - (r.t_first + std::llround(r.in_ms));
    // in the run's first RUN_SETTLE_MS (its chunks held back) an earlier anchor
    // (the stream clock settles on the earliest packets) moves it all back
    if (d < 0 && d >= -DRIFT_MS && !r.settled) {
        r.t0 += d;
        r.t_first += d;
        r.cur.t += d;
        for (auto& h : r.held) h.t += d;
        return false;
    }
    return d < -DRIFT_MS || d > DRIFT_MS;
}

struct Blk {
    std::vector<cf> x;
    int64_t t = 0;
    float rate = 0;
};

struct Vfo {
    int vfo = -1;
    // analog
    std::unique_ptr<FMDemodulatorRobust> fm;
    DemodulatorMode fm_mode = DemodulatorMode::NBFM;
    float fm_rate = 0;
    std::deque<Blk> ring;        // the pre-roll while closed
    double ring_ms = 0;
    uint64_t last_seq = 0;
    double rf = 0;
    float rate = 0;
    DemodulatorMode mode = DemodulatorMode::NBFM;
    int64_t open_until = 0;      // stamp the hang ends at
    uint64_t last_disc = 0;
    int64_t last_steady = 0;     // steady ms of its last block
    Run run;
    bool run_voice = false;      // the run is a decoder's voice (8 kHz)
    std::vector<float> a48;
};

void clear_ring(Vfo& v) {
    if (v.ring.empty()) return;
    v.ring.clear();
    v.ring_ms = 0;
}

void end_run(Vfo& v) { run_end(v.run); }

void demod_into_run(Vfo& v, std::vector<cf>&& x, float rate, DemodulatorMode mode) {
    v.run.in_ms += x.size() * 1000.0 / rate;
    if (!v.fm || v.fm_mode != mode || std::fabs(v.fm_rate - rate) > 0.5f) {
        v.fm = std::make_unique<FMDemodulatorRobust>();
        v.fm->setInputSampleRate(rate);
        v.fm->setDemodulatorMode(mode);
        v.fm_mode = mode;
        v.fm_rate = rate;
    }
    v.fm->process_decimated_samples(std::move(x), v.a48);
    if (!v.a48.empty()) run_pcm(v.run, v.a48.data(), v.a48.size());
}

void on_iq(Vfo& v, In& in) {
    // lost samples (the VFO's packets jumped: lost, or it was not recorded
    // meanwhile), a discontinuity of the stream clock: the run ends; a new one
    // starts with this block if the squelch is open
    const bool gap = v.last_seq && (in.seq != v.last_seq + 1 || in.disc != v.last_disc);
    v.last_seq = in.seq;
    v.last_disc = in.disc;
    const bool moved = std::fabs(in.rf - v.rf) > RF_STEP_HZ || in.mode != v.mode || std::fabs(in.rate - v.rate) > 0.5f;
    if (gap || moved || in.dig) {
        if (v.run.active() && !v.run_voice) end_run(v);
        clear_ring(v);
    }
    v.rf = in.rf;
    v.mode = in.mode;
    v.rate = in.rate;
    // demod Digital: the decoder's voice is the audio (feed_voice); a mode without audio records none
    if (in.dig || in.mode == DemodulatorMode::DIGITAL || !(in.rate > 0)) return;
    const int64_t dur = static_cast<int64_t>(std::llround(in.x.size() * 1000.0 / in.rate));
    const bool open = !in.sq_on || in.sq_open;
    if (open) v.open_until = in.t_ms + dur + HANG_MS;
    if (v.run.active() && !v.run_voice) {
        if (in.t_ms > v.open_until) {
            end_run(v);   // the hang is over
        } else if (run_drifted(v.run, in.t_ms)) {
            end_run(v);   // (T3: a new run from this block on)
            if (!run_begin(v.run, 48000, in.t_ms, in.rf, v.vfo)) return;
            v.run_voice = false;
            demod_into_run(v, std::move(in.x), in.rate, in.mode);
            return;
        } else {
            demod_into_run(v, std::move(in.x), in.rate, in.mode);
            return;
        }
    }
    if (open && !v.run.active()) {
        // the pre-roll: the ring's blocks from PREROLL_MS before this one (contiguous - a gap cleared it)
        while (!v.ring.empty() && v.ring.front().t + std::llround(v.ring.front().x.size() * 1000.0 / v.ring.front().rate) <= in.t_ms - PREROLL_MS) {
            v.ring_ms -= v.ring.front().x.size() * 1000.0 / v.ring.front().rate;
            v.ring.pop_front();
        }
        const int64_t t_first = v.ring.empty() ? in.t_ms : v.ring.front().t;
        if (!run_begin(v.run, 48000, t_first, in.rf, v.vfo)) return;
        v.run_voice = false;
        for (auto& b : v.ring) demod_into_run(v, std::move(b.x), b.rate, in.mode);
        clear_ring(v);
        demod_into_run(v, std::move(in.x), in.rate, in.mode);
        return;
    }
    // closed: into the ring (PREROLL_MS + one block)
    Blk b;
    b.t = in.t_ms;
    b.rate = in.rate;
    v.ring_ms += in.x.size() * 1000.0 / in.rate;
    b.x = std::move(in.x);
    v.ring.push_back(std::move(b));
    while (v.ring.size() > 1 && v.ring_ms - v.ring.front().x.size() * 1000.0 / v.ring.front().rate >= PREROLL_MS) {
        v.ring_ms -= v.ring.front().x.size() * 1000.0 / v.ring.front().rate;
        v.ring.pop_front();
    }
}

void on_voice(Vfo& v, In& in) {
    // a decoder's voice: stamped where the stream clock was when it came (the
    // block's end), on the run's count while it keeps coming (gaps up to the
    // hang filled with silence)
    const int64_t dur = static_cast<int64_t>(std::llround(in.v.size() / 8.0));
    const int64_t tb = in.t_ms - dur;
    if (v.run.active() && !v.run_voice) {
        end_run(v);
        clear_ring(v);
    }
    if (v.run.active()) {
        const int64_t e = v.run.expected();
        if (tb > e + HANG_MS || tb < e - DRIFT_MS || std::fabs(in.rf - v.run.rf) > RF_STEP_HZ) {
            end_run(v);
        } else if (tb > e + 2 * FRAME_MS) {
            std::vector<float> z(static_cast<size_t>((tb - e) * 8), 0.0f);
            run_pcm(v.run, z.data(), z.size());
        }
    }
    if (!v.run.active()) {
        if (!run_begin(v.run, 8000, tb, in.rf, v.vfo)) return;
        v.run_voice = true;
    }
    run_pcm(v.run, in.v.data(), in.v.size());
    v.open_until = in.t_ms + HANG_MS;
}

std::map<int, Vfo> g_vfos;   // the dsp thread's
std::thread dsp_thr, store_thr, read_thr;

void publish_rec() {
    std::set<int> rec;
    for (auto& [id, v] : g_vfos)
        if (v.run.active()) rec.insert(id);
    std::lock_guard<std::mutex> lk(s_mu);
    if (rec != g_st.rec) {
        g_st.rec = std::move(rec);
        st_changed();
    }
}

// the decoders of the VFOs whose voice is recorded run their vocoder for us
void sync_voice_taps() {
    const bool g = gates_global();
    for (const auto& dec : decimator_manager.getAllDecimators()) {
        if (!dec) continue;
        auto dd = dec->getDigital();
        if (!dd) continue;
        const bool want = g && !dec->being_deleted.load() && dec->music_processor && dec->music_processor->isEnabled() &&
                          dec->demod_mode.load() == DemodulatorMode::DIGITAL && dec->digital_mode.load() != 0;
        if (dd->brg_tap() != want) dd->set_brg_tap(want);
    }
}

void dsp_main() {
    name_thread("baud-dsp");
    int64_t last_tick = 0;
    int64_t latest = INT64_MIN;     // the stream's time (stamp) the newest block reached
    uint64_t latest_disc = 0;
    int64_t last_in = steady_ms();  // when a block came last
    for (;;) {
        std::deque<In> q;
        bool stop;
        {
            std::unique_lock<std::mutex> lk(in_mu);
            in_cv.wait_for(lk, std::chrono::milliseconds(100), [] { return !in_q.empty() || g_stop.load(); });
            q.swap(in_q);
            in_bytes.clear();
            in_total = 0;
            stop = g_stop.load();
        }
        const int64_t ts = steady_ms();
        for (auto& in : q) {
            if (in.vfo < 0) {   // a tick
                if (in.disc != latest_disc || in.t_ms > latest) latest = in.t_ms;
                latest_disc = in.disc;
                last_in = ts;
                continue;
            }
            Vfo& v = g_vfos[in.vfo];
            v.vfo = in.vfo;
            v.last_steady = ts;
            if (in.voice) {
                on_voice(v, in);
            } else {
                on_iq(v, in);
                const int64_t e = in.t_ms + (in.rate > 0 ? static_cast<int64_t>(std::llround(in.x.size() * 1000.0 / in.rate)) : 0);
                if (in.disc != latest_disc || e > latest) latest = e;
                latest_disc = in.disc;
            }
            last_in = ts;
        }
        // A run whose VFO gets no more blocks (its gates closed - the tap's
        // decision, in the stream's order -, it was removed, its voice stopped)
        // ends once the stream (every packet ticks) has gone STALL_MS past its
        // hang - the stream's time, not the steady clock's: a stalled link (no
        // packet for seconds, then the backlog at once) ends nothing. No packet
        // at all for STALL_IDLE_MS (heimdall gone, recording off): every run ends
        const bool dead = ts - last_in > STALL_IDLE_MS;
        for (auto it = g_vfos.begin(); it != g_vfos.end();) {
            Vfo& v = it->second;
            const bool idle = dead || (latest != INT64_MIN && (latest_disc != v.last_disc || latest > v.open_until + STALL_MS));
            if (idle && v.run.active()) end_run(v);
            if (dead) clear_ring(v);
            if (ts - v.last_steady > 60000 && !v.run.active()) it = g_vfos.erase(it);
            else ++it;
        }
        if (ts - last_tick >= 1000 || stop) {
            last_tick = ts;
            if (!stop) sync_voice_taps();
        }
        publish_rec();
        if (stop) break;
    }
    for (auto& [id, v] : g_vfos)
        if (v.run.active()) end_run(v);
    g_vfos.clear();
    publish_rec();
    for (const auto& dec : decimator_manager.getAllDecimators())
        if (dec)
            if (auto dd = dec->getDigital()) dd->set_brg_tap(false);
}

// ============================================================================
// the store
// ============================================================================
bool valid_store_id(const std::string& s) {
    return s.size() >= 8 && s.size() <= 64 && s.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

struct Stmt {
    sqlite3_stmt* s = nullptr;
    ~Stmt() {
        if (s) sqlite3_finalize(s);
    }
};

struct Store {
    sqlite3* db = nullptr;
    sqlite3_stmt *ins = nullptr, *overlap = nullptr, *del_id = nullptr, *pred = nullptr, *succ = nullptr, *upd = nullptr;
    std::string why;

    static int64_t scalar(sqlite3* d, const char* sql) {
        int64_t v = 0;
        sqlite3_stmt* st = nullptr;
        if (d && sqlite3_prepare_v2(d, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        if (st) sqlite3_finalize(st);
        return v;
    }
    static std::string text(sqlite3* d, const char* sql) {
        std::string v;
        sqlite3_stmt* st = nullptr;
        if (d && sqlite3_prepare_v2(d, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            if (c) v = reinterpret_cast<const char*>(c);
        }
        if (st) sqlite3_finalize(st);
        return v;
    }
    bool exec(const char* sql) { return db && sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

    // another bearing store's audio file: set aside (never deleted, never trimmed)
    static bool set_aside(const std::string& other) {
        const std::string id = valid_store_id(other) ? other : std::string("unknown");
        std::error_code ec;
        std::string to;
        for (int i = 0; i < 1000; i++) {
            to = "bearing_audio." + id + (i ? "." + std::to_string(i) : std::string()) + ".sqlite";
            if (!std::filesystem::exists(to, ec) && !std::filesystem::exists(to + "-wal", ec)) break;
            to.clear();
        }
        if (to.empty()) return false;
        std::filesystem::rename(DB_FILE, to, ec);
        if (ec) return false;
        for (const char* sfx : {"-wal", "-shm"}) {
            std::error_code e2;
            if (std::filesystem::exists(std::string(DB_FILE) + sfx, e2)) std::filesystem::rename(std::string(DB_FILE) + sfx, to + sfx, e2);
        }
        std::cout << "Bearing audio: " << DB_FILE << " belongs to bearing store " << other << " - kept as " << to << ", a new one starts" << std::endl;
        return true;
    }

    bool open(const std::string& store) {
        std::error_code ec;
        if (std::filesystem::exists(DB_FILE, ec)) {
            // whose audio is it?
            sqlite3* d = nullptr;
            std::string theirs;
            int fmt = 0;
            if (sqlite3_open_v2(DB_FILE, &d, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK) {
                sqlite3_busy_timeout(d, 2000);
                theirs = text(d, "SELECT value FROM meta WHERE key='store'");
                fmt = std::atoi(text(d, "SELECT value FROM meta WHERE key='format'").c_str());
            }
            if (d) sqlite3_close(d);
            if (fmt > FORMAT) {
                why = std::string(DB_FILE) + " is of a newer format (a newer kraken_doa made it): not used - move it away to record audio";
                std::cerr << "Bearing audio: " << why << std::endl;
                return false;
            }
            if (!theirs.empty() && theirs != store && !set_aside(theirs)) {
                why = std::string(DB_FILE) + " belongs to another bearing store and cannot be set aside";
                std::cerr << "Bearing audio: " << why << std::endl;
                return false;
            }
        }
        if (sqlite3_open(DB_FILE, &db) != SQLITE_OK) {
            why = std::string("cannot open ") + DB_FILE + ": " + (db ? sqlite3_errmsg(db) : "?");
            std::cerr << "Bearing audio: " << why << std::endl;
            if (db) sqlite3_close(db);
            db = nullptr;
            return false;
        }
        sqlite3_busy_timeout(db, 2000);
        // synchronous FULL: every commit (COMMIT_MS) is on the medium - a power cut loses the last seconds only
        const char* schema =
            "PRAGMA auto_vacuum=INCREMENTAL;"
            "PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=FULL;"
            "PRAGMA journal_size_limit=4194304;"
            "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);"
            "CREATE TABLE IF NOT EXISTS chunks(id INTEGER PRIMARY KEY, track INTEGER NOT NULL, t INTEGER NOT NULL, t_end INTEGER NOT NULL,"
            " run INTEGER NOT NULL, flags INTEGER NOT NULL, n INTEGER NOT NULL, hz INTEGER, data BLOB NOT NULL);"
            "CREATE INDEX IF NOT EXISTS chunks_track ON chunks(track, t, t_end, run);"
            "CREATE INDEX IF NOT EXISTS chunks_t ON chunks(t);";
        char* e = nullptr;
        if (sqlite3_exec(db, schema, nullptr, nullptr, &e) != SQLITE_OK) {
            why = std::string("cannot open ") + DB_FILE + ": " + (e ? e : sqlite3_errmsg(db));
            std::cerr << "Bearing audio: " << why << std::endl;
            sqlite3_free(e);
            close();
            return false;
        }
        {
            sqlite3_stmt* st = nullptr;
            bool ok = sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO meta(key, value) VALUES('store', ?), ('format', ?)", -1, &st, nullptr) == SQLITE_OK;
            if (ok) {
                sqlite3_bind_text(st, 1, store.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 2, std::to_string(FORMAT).c_str(), -1, SQLITE_TRANSIENT);
                ok = sqlite3_step(st) == SQLITE_DONE;
            }
            if (st) sqlite3_finalize(st);
            if (!ok) {
                why = std::string("cannot write ") + DB_FILE + ": " + sqlite3_errmsg(db);
                close();
                return false;
            }
        }
        const bool p = sqlite3_prepare_v2(db, "INSERT INTO chunks(track, t, t_end, run, flags, n, hz, data) VALUES(?,?,?,?,?,?,?,?)", -1, &ins, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT id, t, run, flags, n, data, hz FROM chunks WHERE track=? AND t>? AND t<? AND t_end>?", -1, &overlap, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "DELETE FROM chunks WHERE id=?", -1, &del_id, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT t_end, run FROM chunks WHERE track=? AND t<? ORDER BY t DESC LIMIT 1", -1, &pred, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT id, t, run, flags, n, data FROM chunks WHERE track=? AND t>=? ORDER BY t LIMIT 1", -1, &succ, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "UPDATE chunks SET t=?, flags=?, n=?, data=? WHERE id=?", -1, &upd, nullptr) == SQLITE_OK;
        if (!p) {
            why = std::string("cannot prepare ") + DB_FILE + ": " + sqlite3_errmsg(db);
            close();
            return false;
        }
        return true;
    }
    void close() {
        for (auto** s : {&ins, &overlap, &del_id, &pred, &succ, &upd})
            if (*s) {
                sqlite3_finalize(*s);
                *s = nullptr;
            }
        if (db) {
            sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
            sqlite3_close(db);
        }
        db = nullptr;
    }
    int64_t used_bytes() {
        const int64_t ps = scalar(db, "PRAGMA page_size"), pc = scalar(db, "PRAGMA page_count"), fl = scalar(db, "PRAGMA freelist_count");
        return std::max<int64_t>(0, (pc - fl) * ps);
    }

    static bool drop_first_packet(int64_t* t, int* n, std::string* data) {
        if (*n <= 1 || data->size() < 2) return false;
        const size_t len = get16(reinterpret_cast<const unsigned char*>(data->data()));
        if (2 + len > data->size()) return false;
        data->erase(0, 2 + len);
        *t += FRAME_MS;
        (*n)--;
        return true;
    }

    // one chunk (inside the caller's transaction). The rules (section 7): the
    // newer audio wins where it overlaps older audio of the track; a chunk is
    // flagged a run start unless the chunk before it in the store is of its run
    // and ends where it starts - and a run start never touches the audio before
    // it (its first packet goes), so "flagged" and "a gap before it" are one
    bool insert(int64_t track, Chunk c) {
        int64_t a = c.t, b = c.end();
        // older audio the new one overlaps: its packets inside [a, b) go (the
        // packets before a and after b stay - the part after b as a chunk of its own)
        sqlite3_reset(overlap);
        sqlite3_bind_int64(overlap, 1, track);
        sqlite3_bind_int64(overlap, 2, a - FRAME_MS * CHUNK_PACKETS);
        sqlite3_bind_int64(overlap, 3, b);
        sqlite3_bind_int64(overlap, 4, a);
        struct Old {
            int64_t id, t, run, hz;
            int flags, n;
            std::string data;
        };
        std::vector<Old> olds;
        int rc;
        while ((rc = sqlite3_step(overlap)) == SQLITE_ROW) {
            Old o;
            o.id = sqlite3_column_int64(overlap, 0);
            o.t = sqlite3_column_int64(overlap, 1);
            o.run = sqlite3_column_int64(overlap, 2);
            o.flags = sqlite3_column_int(overlap, 3);
            o.n = sqlite3_column_int(overlap, 4);
            const void* d = sqlite3_column_blob(overlap, 5);
            o.data.assign(static_cast<const char*>(d), static_cast<size_t>(sqlite3_column_bytes(overlap, 5)));
            o.hz = sqlite3_column_int64(overlap, 6);
            olds.push_back(std::move(o));
        }
        sqlite3_reset(overlap);
        if (rc != SQLITE_DONE) return false;
        for (auto& o : olds) {
            // the packets' byte offsets
            std::vector<size_t> at;
            size_t p = 0;
            for (int i = 0; i < o.n && p + 2 <= o.data.size(); i++) {
                at.push_back(p);
                p += 2 + get16(reinterpret_cast<const unsigned char*>(o.data.data()) + p);
            }
            at.push_back(std::min(p, o.data.size()));
            const int n = static_cast<int>(at.size()) - 1;
            const int keep_head = static_cast<int>(std::clamp<int64_t>((a - o.t) / FRAME_MS, 0, n));                       // packets ending <= a
            const int tail_from = static_cast<int>(std::clamp<int64_t>((b - o.t + FRAME_MS - 1) / FRAME_MS, keep_head, n));   // packets starting >= b
            sqlite3_reset(del_id);
            sqlite3_bind_int64(del_id, 1, o.id);
            if (sqlite3_step(del_id) != SQLITE_DONE) return false;
            auto put = [&](int from, int to, int flags) {
                if (to <= from) return true;
                const std::string part = o.data.substr(at[static_cast<size_t>(from)], at[static_cast<size_t>(to)] - at[static_cast<size_t>(from)]);
                sqlite3_reset(ins);
                sqlite3_bind_int64(ins, 1, track);
                sqlite3_bind_int64(ins, 2, o.t + static_cast<int64_t>(from) * FRAME_MS);
                sqlite3_bind_int64(ins, 3, o.t + static_cast<int64_t>(to) * FRAME_MS);
                sqlite3_bind_int64(ins, 4, o.run);
                sqlite3_bind_int64(ins, 5, flags);
                sqlite3_bind_int64(ins, 6, to - from);
                sqlite3_bind_int64(ins, 7, o.hz);
                sqlite3_bind_blob(ins, 8, part.data(), static_cast<int>(part.size()), SQLITE_TRANSIENT);
                return sqlite3_step(ins) == SQLITE_DONE;
            };
            if (!put(0, keep_head, o.flags)) return false;
            if (!put(tail_from, n, FLAG_RUN_START)) return false;
        }
        // the chunk before it
        sqlite3_reset(pred);
        sqlite3_bind_int64(pred, 1, track);
        sqlite3_bind_int64(pred, 2, a);
        bool have_pred = false;
        int64_t p_end = 0;
        uint64_t p_run = 0;
        rc = sqlite3_step(pred);
        if (rc == SQLITE_ROW) {
            have_pred = true;
            p_end = sqlite3_column_int64(pred, 0);
            p_run = static_cast<uint64_t>(sqlite3_column_int64(pred, 1));
        } else if (rc != SQLITE_DONE) {
            return false;
        }
        if (have_pred && p_end == a && p_run == c.run) {
            c.flags &= static_cast<uint16_t>(~FLAG_RUN_START);
        } else {
            c.flags |= FLAG_RUN_START;
            if (have_pred && p_end == a && !drop_first_packet(&c.t, &c.n, &c.data)) return true;   // (one packet: left out)
        }
        a = c.t;
        b = c.end();
        sqlite3_reset(ins);
        sqlite3_bind_int64(ins, 1, track);
        sqlite3_bind_int64(ins, 2, a);
        sqlite3_bind_int64(ins, 3, b);
        sqlite3_bind_int64(ins, 4, static_cast<int64_t>(c.run));
        sqlite3_bind_int64(ins, 5, c.flags);
        sqlite3_bind_int64(ins, 6, c.n);
        sqlite3_bind_int64(ins, 7, std::llround(c.rf));
        sqlite3_bind_blob(ins, 8, c.data.data(), static_cast<int>(c.data.size()), SQLITE_STATIC);
        if (sqlite3_step(ins) != SQLITE_DONE) return false;
        // the chunk after it (its audio before it may be gone, or this one is new before it)
        sqlite3_reset(succ);
        sqlite3_bind_int64(succ, 1, track);
        sqlite3_bind_int64(succ, 2, b);
        rc = sqlite3_step(succ);
        if (rc == SQLITE_ROW) {
            const int64_t id = sqlite3_column_int64(succ, 0);
            int64_t st = sqlite3_column_int64(succ, 1);
            const uint64_t srun = static_cast<uint64_t>(sqlite3_column_int64(succ, 2));
            int sflags = sqlite3_column_int(succ, 3);
            int sn = sqlite3_column_int(succ, 4);
            const void* d = sqlite3_column_blob(succ, 5);
            std::string sdata(static_cast<const char*>(d), static_cast<size_t>(sqlite3_column_bytes(succ, 5)));
            sqlite3_reset(succ);
            if (srun != c.run && (!(sflags & FLAG_RUN_START) || st == b)) {
                sflags |= FLAG_RUN_START;
                if (st == b && !drop_first_packet(&st, &sn, &sdata)) {
                    sqlite3_reset(del_id);
                    sqlite3_bind_int64(del_id, 1, id);
                    return sqlite3_step(del_id) == SQLITE_DONE;
                }
                sqlite3_reset(upd);
                sqlite3_bind_int64(upd, 1, st);
                sqlite3_bind_int64(upd, 2, sflags);
                sqlite3_bind_int64(upd, 3, sn);
                sqlite3_bind_blob(upd, 4, sdata.data(), static_cast<int>(sdata.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int64(upd, 5, id);
                if (sqlite3_step(upd) != SQLITE_DONE) return false;
            }
        } else if (rc != SQLITE_DONE) {
            return false;
        }
        sqlite3_reset(succ);
        return true;
    }
};

std::atomic<uint64_t> g_store_gen{0};   // the file the reader may open (0: none yet)

struct Writer {
    Store st;
    std::string store_id;
    bool tried = false;
    int64_t last_commit = 0, last_free_check = 0, last_stats = 0, last_open_try = 0;
    bool disk_low = false;
    std::string werr;            // the last write failed
    std::map<int, std::deque<Chunk>> pending;   // per VFO, waiting for its track
    std::vector<std::pair<int64_t, Chunk>> batch;
    int64_t sandbox_since = 0;   // wall ms a playback began (0: none)
    int64_t cut_ms = INT64_MIN;  // BRG_AUD_DELETE: audio from before this stamp is not written any more
    bool limit_dirty = true;

    void set_err() {
        std::string e = !st.why.empty() && !st.db ? st.why : disk_low ? std::string("the disk is full: audio is not recorded (100 MiB are kept free)") : werr;
        std::lock_guard<std::mutex> lk(s_mu);
        if (e != g_st.err) {
            g_st.err = e;
            st_changed();
        }
    }

    std::string bearing_store() {
#ifdef BAUD_TEST
        if (test::store) return test::store();
#endif
        return bhist::store_id();
    }
    int64_t free_bytes() {
#ifdef BAUD_TEST
        if (test::free_bytes) return test::free_bytes();
#endif
        uint64_t fr = 0, tot = 0;
        if (!diskutil::disk_space(".", &fr, &tot)) return INT64_MAX;
        return static_cast<int64_t>(std::min<uint64_t>(fr, static_cast<uint64_t>(INT64_MAX)));
    }
    int64_t resolve(const Chunk& c, int64_t now) {
#ifdef BAUD_TEST
        if (test::resolve) return test::resolve(c.vfo, c.rf, c.t, now);
#endif
        return bhist::audio_track(c.vfo, c.rf, c.t, now);
    }

    // the store opens once the bearing store's id is known - and only when
    // audio is on, there is audio to write (recorded before a BRG_AUD:0: a run's
    // held chunks), or a file of it is there already (nothing is created for a
    // receiver that never records audio)
    void ensure_open(bool have) {
        if (st.db) return;
        const int64_t ts = steady_ms();
        if (tried && ts - last_open_try < 10000) return;
        std::error_code ec;
        if (!g_on.load() && !have && !std::filesystem::exists(DB_FILE, ec)) return;
        const std::string id = bearing_store();
        if (id.empty()) return;
        last_open_try = ts;
        tried = true;
        store_id = id;
        st.why.clear();
        if (st.open(id)) {
            g_store_gen.fetch_add(1);
            stats(true);
            limit_dirty = true;
        }
        set_err();
    }

    void stats(bool force) {
        if (!st.db) return;
        const int64_t ts = steady_ms();
        if (!force && ts - last_stats < 1000) return;
        last_stats = ts;
        const int64_t used = st.used_bytes();
        const int64_t oldest = Store::scalar(st.db, "SELECT MIN(t) FROM chunks");
        const int64_t newest = Store::scalar(st.db, "SELECT MAX(t_end) FROM chunks WHERE t >= (SELECT MAX(t) FROM chunks) - 1000");
        std::lock_guard<std::mutex> lk(s_mu);
        const int64_t os = oldest ? oldest / 1000 : 0, ns = newest ? (newest + 999) / 1000 : 0;
        if (std::llabs(used - g_st.bytes) > 0 || os != g_st.oldest_s || ns != g_st.newest_s) {
            const bool big = (g_st.oldest_s == 0) != (os == 0);
            g_st.bytes = used;
            g_st.oldest_s = os;
            g_st.newest_s = ns;
            if (big) st_changed();
        }
    }

    // each VFO's chunks in their order: the track the bearing rows of that moment got
    void drain(std::deque<Chunk>& p, int64_t now) {
        while (!p.empty()) {
            const int64_t tr = resolve(p.front(), now);
            if (tr < 0) break;   // not watched yet: later
            // (not: recorded during a playback; recorded before a BRG_AUD_DELETE - a run's held chunks)
            if (tr > 0 && !(sandbox_since && p.front().t >= sandbox_since) && p.front().t >= cut_ms) batch.emplace_back(tr, std::move(p.front()));
            p.pop_front();
        }
    }
    void take(std::deque<Chunk>& q, int64_t now) {
        for (auto& c : q) {
            auto& p = pending[c.vfo];
            p.push_back(std::move(c));
            drain(p, now);
            // (only chunks whose moment the bearing history has not reached yet wait - a bounded few)
            if (p.size() > PENDING_MAX) {
                p.pop_front();
                g_dropped_chunks.fetch_add(1, std::memory_order_relaxed);
            }
        }
        q.clear();
        for (auto& [vfo, p] : pending) drain(p, now);
    }

    bool commit() {
        if (batch.empty()) return true;
        if (!st.db) {
            g_dropped_chunks.fetch_add(batch.size(), std::memory_order_relaxed);
            batch.clear();
            return false;
        }
        const int64_t ts = steady_ms();
        if (ts - last_free_check >= 5000 || disk_low) {
            last_free_check = ts;
            const bool low = free_bytes() < RESERVE_BYTES;
            if (low != disk_low) {
                disk_low = low;
                std::cerr << "Bearing audio: " << (low ? "the disk is below its reserve (100 MiB free) - audio is not recorded" : "the disk has room again - recording audio")
                          << std::endl;
                set_err();
            }
        }
        if (disk_low) {
            g_dropped_chunks.fetch_add(batch.size(), std::memory_order_relaxed);
            batch.clear();
            return false;
        }
        bool ok = st.exec("BEGIN IMMEDIATE");
        for (auto& [tr, c] : batch) {
            if (!ok) break;
            ok = st.insert(tr, std::move(c));
        }
        if (ok) ok = st.exec("COMMIT");
        if (!ok) {
            const std::string e = st.db ? sqlite3_errmsg(st.db) : "?";
            st.exec("ROLLBACK");
            g_dropped_chunks.fetch_add(batch.size(), std::memory_order_relaxed);
            if (werr.empty()) std::cerr << "Bearing audio: writing " << DB_FILE << " failed: " << e << std::endl;
            werr = "writing " + std::string(DB_FILE) + " failed: " + e;
        } else {
            werr.clear();
        }
        batch.clear();
        set_err();
        limit_dirty = true;
        return ok;
    }

    // the size limit: the oldest chunks (any track) until the used bytes are
    // under TRIM_TO of it; never the newest PROTECT_MS; at most TRIM_BATCHES
    // transactions a pass (the next pass goes on)
    void bound() {
        if (!st.db || !limit_dirty || playback::active()) return;
        limit_dirty = false;
        const int64_t limit = static_cast<int64_t>(g_mb.load() * 1e6);
        int64_t used = st.used_bytes();
        if (used <= limit) return;
        const int64_t target = static_cast<int64_t>(TRIM_TO * static_cast<double>(limit));
        const int64_t newest = Store::scalar(st.db, "SELECT MAX(t_end) FROM chunks WHERE t >= (SELECT MAX(t) FROM chunks) - 1000");
        const int64_t keep_from = newest - PROTECT_MS;
        int64_t deleted = 0;
        for (int pass = 0; pass < TRIM_BATCHES && used > target; pass++) {
            // (an estimate of what a batch frees; the used bytes are measured after it)
            std::vector<int64_t> ids;
            int64_t est = 0;
            {
                sqlite3_stmt* q = nullptr;
                if (sqlite3_prepare_v2(st.db, "SELECT id, t_end, length(data) FROM chunks ORDER BY t LIMIT ?", -1, &q, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int64(q, 1, TRIM_BATCH);
                    while (sqlite3_step(q) == SQLITE_ROW && used - est > target) {
                        if (sqlite3_column_int64(q, 1) > keep_from) break;   // the protected newest audio (and all after it)
                        ids.push_back(sqlite3_column_int64(q, 0));
                        est += sqlite3_column_int64(q, 2) + 64;
                    }
                }
                if (q) sqlite3_finalize(q);
            }
            if (ids.empty()) break;
            bool ok = st.exec("BEGIN IMMEDIATE");
            for (int64_t id : ids) {
                if (!ok) break;
                sqlite3_reset(st.del_id);
                sqlite3_bind_int64(st.del_id, 1, id);
                ok = sqlite3_step(st.del_id) == SQLITE_DONE;
            }
            if (ok) ok = st.exec("COMMIT");
            if (!ok) {
                st.exec("ROLLBACK");
                break;
            }
            deleted += static_cast<int64_t>(ids.size());
            used = st.used_bytes();
        }
        if (used > target) limit_dirty = true;   // (more next pass)
        if (deleted) give_back(limit);
        stats(true);
    }
    // free pages past a tenth of the limit go back to the file system (a lowered limit, a deletion)
    void give_back(int64_t limit) {
        const int64_t ps = Store::scalar(st.db, "PRAGMA page_size"), fl = Store::scalar(st.db, "PRAGMA freelist_count");
        if (ps <= 0 || fl * ps <= limit / 10) return;
        const int64_t keep = limit / 20 / ps;
        const std::string sql = "PRAGMA incremental_vacuum(" + std::to_string(std::max<int64_t>(1, fl - keep)) + ")";
        st.exec(sql.c_str());
    }

    void delete_where(const std::string& where) {
        if (!st.db) return;
        commit();
        if (st.exec(("DELETE FROM chunks" + where).c_str())) give_back(static_cast<int64_t>(g_mb.load() * 1e6));
        stats(true);
        std::lock_guard<std::mutex> lk(s_mu);
        st_changed();
    }

    void run() {
        name_thread("baud-store");
        last_commit = steady_ms();
        for (;;) {
            std::deque<Chunk> q;
            std::deque<std::function<void(Store&)>> jobs;
            bool stop;
            {
                std::unique_lock<std::mutex> lk(st_mu);
                st_cv.wait_for(lk, std::chrono::milliseconds(200), [] { return !st_jobs.empty() || g_stop.load(); });
                q.swap(st_q);
                jobs.swap(st_jobs);
                stop = g_stop.load() && !g_running.load();
            }
            {
                bool have = !q.empty() || !batch.empty();
                for (auto& [v, p] : pending) have = have || !p.empty();
                ensure_open(have);
            }
            const int64_t now = wall_ms();
            if (playback::active()) {
                if (!sandbox_since) sandbox_since = now;
            } else {
                sandbox_since = 0;
            }
            take(q, now);
            const int64_t ts = steady_ms();
            if (ts - last_commit >= COMMIT_MS || batch.size() >= COMMIT_CHUNKS || stop) {
                commit();
                last_commit = ts;
            }
            for (auto& j : jobs) j(st);
            bound();
            stats(false);
            if (stop) break;
        }
        // shutdown: what still waits for its track gets a last chance (the bearing
        // history's worker still watches), then it is written
        const int64_t until = steady_ms() + 1500;
        for (;;) {
            std::deque<Chunk> q;
            {
                std::lock_guard<std::mutex> lk(st_mu);
                q.swap(st_q);
            }
            take(q, wall_ms());
            bool waiting = false;
            for (auto& [v, p] : pending) waiting = waiting || !p.empty();
            if (!waiting || steady_ms() > until) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        ensure_open(!batch.empty());
        commit();
        st.close();
    }
};

Writer* g_writer = nullptr;

// ============================================================================
// the reader: BRG_AUD_Q and the route
// ============================================================================
std::mutex rd_mu;
std::condition_variable rd_cv;
std::map<uint64_t, std::function<void(sqlite3*)>> rd_questions;   // page -> its newest question
std::deque<uint64_t> rd_order;                                     // pages with a question, in order
std::deque<std::function<void(sqlite3*)>> rd_fetches;

struct Reader {
    sqlite3* db = nullptr;
    uint64_t gen = 0;
    sqlite3* get() {
        const uint64_t g = g_store_gen.load();
        if (!g) return nullptr;
        if (db && gen == g) return db;
        if (db) sqlite3_close(db);
        db = nullptr;
        if (sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            db = nullptr;
            return nullptr;
        }
        sqlite3_busy_timeout(db, 2000);
        gen = g;
        return db;
    }
};

void read_main() {
    name_thread("baud-read");
    Reader r;
    for (;;) {
        std::function<void(sqlite3*)> f;
        {
            std::unique_lock<std::mutex> lk(rd_mu);
            rd_cv.wait(lk, [] { return !rd_order.empty() || !rd_fetches.empty() || g_stop.load(); });
            if (g_stop.load() && !g_running.load()) break;
            if (!rd_fetches.empty()) {
                f = std::move(rd_fetches.front());
                rd_fetches.pop_front();
            } else {
                const uint64_t page = rd_order.front();
                rd_order.pop_front();
                auto it = rd_questions.find(page);
                if (it == rd_questions.end()) continue;
                f = std::move(it->second);
                rd_questions.erase(it);
            }
        }
        f(r.get());
    }
    if (r.db) sqlite3_close(r.db);
    // what is still queued gets its answer (the route's: 503)
    std::lock_guard<std::mutex> lk(rd_mu);
    for (auto& f : rd_fetches) f(nullptr);
    rd_fetches.clear();
    rd_questions.clear();
    rd_order.clear();
}

// the runs of a track in [t0, t1): (contiguous stretches merged across gaps < res)
std::string runs_answer(sqlite3* db, uint32_t req, int64_t track, int64_t t0, int64_t t1) {
    std::vector<std::pair<int64_t, int64_t>> e;   // merged at res
    int64_t res = 1000;
    if (db) {
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT t, t_end FROM chunks WHERE track=? AND t>? AND t<? ORDER BY t", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, track);
            sqlite3_bind_int64(q, 2, t0 - FRAME_MS * CHUNK_PACKETS);
            sqlite3_bind_int64(q, 3, t1);
            while (sqlite3_step(q) == SQLITE_ROW) {
                int64_t a = sqlite3_column_int64(q, 0), b = sqlite3_column_int64(q, 1);
                if (b <= t0) continue;
                a = std::max(a, t0);
                b = std::min(b, t1);
                if (!e.empty() && a - e.back().second < res) e.back().second = std::max(e.back().second, b);
                else e.push_back({a, b});
                // (too many at this res: merge what there is at twice the gap - the same as merging the stretches so)
                while (e.size() > static_cast<size_t>(MAX_RUNS)) {
                    res *= 2;
                    std::vector<std::pair<int64_t, int64_t>> m;
                    for (const auto& x : e)
                        if (!m.empty() && x.first - m.back().second < res) m.back().second = std::max(m.back().second, x.second);
                        else m.push_back(x);
                    e.swap(m);
                }
            }
        }
        if (q) sqlite3_finalize(q);
    }
    std::ostringstream o;
    o << "{\"brg_aud\":{\"req\":" << req << ",\"track\":" << track << ",\"t0\":" << t0 << ",\"t1\":" << t1 << ",\"res\":" << res << ",\"runs\":[";
    for (size_t i = 0; i < e.size(); i++) o << (i ? "," : "") << "[" << e[i].first << "," << e[i].second << "]";
    o << "]}}";
    return o.str();
}

// the chunks of a track overlapping [t0, t1), in order, with their run flags
// as the route sends them; at most max_ms of audio (then *next = the first one
// not taken). false: a read error
struct RChunk {
    int64_t t;
    int n;
    uint16_t flags;
    std::string data;
    int64_t hz;
};
bool read_chunks(sqlite3* db, int64_t track, int64_t t0, int64_t t1, int64_t max_ms, std::vector<RChunk>* out, int64_t* next,
                 int64_t* total_ms) {
    *next = 0;
    if (total_ms) *total_ms = 0;
    if (!db) return true;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT t, t_end, run, flags, n, data, hz FROM chunks WHERE track=? AND t>? AND t<? ORDER BY t", -1, &q, nullptr) != SQLITE_OK) {
        if (q) sqlite3_finalize(q);
        return false;
    }
    sqlite3_bind_int64(q, 1, track);
    sqlite3_bind_int64(q, 2, t0 - FRAME_MS * CHUNK_PACKETS);
    sqlite3_bind_int64(q, 3, t1);
    int64_t prev_end = INT64_MIN, dur = 0;
    uint64_t prev_run = 0;
    bool first = true, ok = true;
    int rc;
    while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
        const int64_t t = sqlite3_column_int64(q, 0), te = sqlite3_column_int64(q, 1);
        if (te <= t0) continue;
        const uint64_t run = static_cast<uint64_t>(sqlite3_column_int64(q, 2));
        uint16_t flags = 0;
        const int n = sqlite3_column_int(q, 4);
        if (n <= 0 || n > CHUNK_PACKETS) continue;   // (never written so)
        if (dur + static_cast<int64_t>(n) * FRAME_MS > max_ms && !out->empty()) {
            *next = t;
            break;
        }
        if (first) {
            // contiguous with the chunk before it in the store?
            sqlite3_stmt* p = nullptr;
            bool cont = false;
            if (sqlite3_prepare_v2(db, "SELECT t_end, run FROM chunks WHERE track=? AND t<? ORDER BY t DESC LIMIT 1", -1, &p, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(p, 1, track);
                sqlite3_bind_int64(p, 2, t);
                if (sqlite3_step(p) == SQLITE_ROW) cont = sqlite3_column_int64(p, 0) == t && static_cast<uint64_t>(sqlite3_column_int64(p, 1)) == run;
            }
            if (p) sqlite3_finalize(p);
            if (!cont) flags |= FLAG_RUN_START;
            first = false;
        } else if (prev_end != t || prev_run != run) {
            flags |= FLAG_RUN_START;
        }
        prev_end = te;
        prev_run = run;
        RChunk c;
        c.t = t;
        c.n = n;
        c.flags = flags;
        const void* d = sqlite3_column_blob(q, 5);
        c.data.assign(static_cast<const char*>(d), static_cast<size_t>(sqlite3_column_bytes(q, 5)));
        c.hz = sqlite3_column_int64(q, 6);
        out->push_back(std::move(c));
        dur += static_cast<int64_t>(n) * FRAME_MS;
        if (g_stop.load()) break;
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) ok = false;
    sqlite3_finalize(q);
    if (total_ms) *total_ms = dur;
    return ok;
}

std::string kba1(const Fetch& f, const std::vector<RChunk>& ch, int64_t next) {
    std::string b = "KBA1";
    put32(b, 1);
    put32(b, static_cast<uint32_t>(f.track));
    put32(b, static_cast<uint32_t>(ch.size()));
    put64(b, static_cast<uint64_t>(f.t0));
    put64(b, static_cast<uint64_t>(f.t1));
    put64(b, static_cast<uint64_t>(next));
    for (const auto& c : ch) {
        put64(b, static_cast<uint64_t>(c.t));
        put16(b, c.flags);
        put16(b, static_cast<uint16_t>(c.n));
        b += c.data;
    }
    return b;
}

// --- Ogg Opus (RFC 7845) ---------------------------------------------------------
uint32_t ogg_crc(const std::string& d) {
    static const auto T = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t r = i << 24;
            for (int k = 0; k < 8; k++) r = (r & 0x80000000u) ? (r << 1) ^ 0x04C11DB7u : r << 1;
            t[i] = r;
        }
        return t;
    }();
    uint32_t crc = 0;
    for (unsigned char c : d) crc = (crc << 8) ^ T[((crc >> 24) ^ c) & 0xFF];
    return crc;
}
void ogg_page(std::string& out, uint32_t serial, uint32_t seq, uint64_t granule, uint8_t flags, const std::vector<std::string>& packets) {
    std::string lacing, body;
    for (const auto& p : packets) {
        size_t n = p.size();
        for (; n >= 255; n -= 255) lacing.push_back(static_cast<char>(255));
        lacing.push_back(static_cast<char>(n));
        body += p;
    }
    std::string page = "OggS";
    page.push_back(0);
    page.push_back(static_cast<char>(flags));
    put64(page, granule);
    put32(page, serial);
    put32(page, seq);
    put32(page, 0);
    page.push_back(static_cast<char>(lacing.size()));
    page += lacing;
    page += body;
    const uint32_t crc = ogg_crc(page);
    for (int i = 0; i < 4; i++) page[22 + static_cast<size_t>(i)] = static_cast<char>(crc >> (8 * i));
    out += page;
}
std::string utc_text(int64_t ms, bool file) {
    const time_t s = static_cast<time_t>(ms / 1000);
    struct tm tmv{};
#ifdef _WIN32
    gmtime_s(&tmv, &s);
#else
    gmtime_r(&s, &tmv);
#endif
    char b[40];
    strftime(b, sizeof b, file ? "%Y%m%dT%H%M%SZ" : "%Y-%m-%dT%H:%M:%SZ", &tmv);
    return b;
}
// the chunks' packets, pauses dropped, as one logical stream (pre-skip 0: the
// stamps are the decoded audio's - section 7); a page holds whole packets
std::string ogg_file(const std::vector<RChunk>& ch, int64_t track) {
    std::string out;
    const uint32_t serial = static_cast<uint32_t>(std::random_device{}());
    uint32_t seq = 0;
    std::string head = "OpusHead";
    head.push_back(1);
    head.push_back(1);
    put16(head, 0);       // pre-skip
    put32(head, 48000);
    put16(head, 0);
    head.push_back(0);
    ogg_page(out, serial, seq++, 0, 0x02, {head});
    const double mhz = ch.empty() ? 0.0 : ch.front().hz / 1e6;
    char mh[32];
    snprintf(mh, sizeof mh, "%.6f", mhz);
    std::vector<std::string> tags = {"TITLE=Bearing audio " + std::string(mh) + " MHz", "KRAKEN_MHZ=" + std::string(mh),
                                     "KRAKEN_TRACK=" + std::to_string(track),
                                     "KRAKEN_START_UTC=" + (ch.empty() ? std::string() : utc_text(ch.front().t, false)),
                                     "DATE=" + (ch.empty() ? std::string() : utc_text(ch.front().t, false))};
    std::string tg = "OpusTags";
    const std::string vendor = std::string("kraken_doa bearing audio, ") + opus_get_version_string();
    put32(tg, static_cast<uint32_t>(vendor.size()));
    tg += vendor;
    put32(tg, static_cast<uint32_t>(tags.size()));
    for (const auto& t : tags) {
        put32(tg, static_cast<uint32_t>(t.size()));
        tg += t;
    }
    ogg_page(out, serial, seq++, 0, 0, {tg});
    std::vector<std::string> pk;
    size_t lacing = 0;
    uint64_t granule = 0;
    for (const auto& c : ch) {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(c.data.data());
        size_t o = 0;
        for (int i = 0; i < c.n && o + 2 <= c.data.size(); i++) {
            const size_t len = get16(p + o);
            o += 2;
            if (o + len > c.data.size()) break;
            const size_t lv = len / 255 + 1;
            if (lacing + lv > 255) {
                ogg_page(out, serial, seq++, granule, 0, pk);
                pk.clear();
                lacing = 0;
            }
            pk.emplace_back(c.data.data() + o, len);
            lacing += lv;
            o += len;
            granule += 960;
        }
    }
    ogg_page(out, serial, seq++, granule, 0x04, pk);
    return out;
}

}  // namespace

// ============================================================================
// public
// ============================================================================
Stamp stream_stamp(uint64_t seq, uint32_t samples, std::chrono::steady_clock::time_point arrival, bool reanchor) {
    StreamClock& c = g_sc;
    const double a = steady_ms_d(arrival);
    double off;
#ifdef BAUD_TEST
    if (test::wall_off) off = test::wall_off();
    else
#endif
    {
        const auto sn = std::chrono::steady_clock::now();
        const auto wn = std::chrono::system_clock::now();
        off = std::chrono::duration<double, std::milli>(wn.time_since_epoch()).count() - steady_ms_d(sn);
    }
    const double per_ms = 1000.0 / static_cast<double>(SAMPLE_RATE);
    const double dur = samples * per_ms;
    bool d = !c.init || reanchor || std::fabs(off - c.off) > WALL_STEP_MS;
    if (!d && seq != c.seq + 1) {
        // packets lost after they arrived (a full queue): the count goes on by
        // them, the anchor stays - unless this packet is far off it (a
        // reconnect, heimdall restarted: a new epoch)
        const double k2 = c.k + c.last_n + static_cast<double>(seq - c.seq - 1) * c.last_n;
        const double obs = a - (k2 + samples) * per_ms;
        if (seq > c.seq && std::fabs(obs - c.anchor) < DRIFT_MS) {
            c.k = k2 - c.last_n;   // (+ last_n below)
            c.disc++;
        } else {
            d = true;
        }
    }
    if (!d) {
        c.k += c.last_n;
        // the epoch's sample 0 if this packet came on time
        const double obs = a - (c.k + samples) * per_ms;
        if (obs < c.anchor - LOSS_MS && a - c.epoch_start > SETTLE_MS) {
            // a settled anchor proved late (it was moved up by a lateness that
            // came back after LASTING_MS): earlier at once, a discontinuity
            c.anchor = obs;
            c.disc++;
            c.late_since = -1;
        } else {
            // the lower envelope: an earlier arrival at once, a later one by the creep at most
            const double up = c.anchor + std::max(0.0, a - c.last_arrival) * CREEP_PPM * 1e-6;
            c.anchor = std::min(up, obs);
            // lateness that never comes back (samples the sender left out - not
            // seen in the packet numbers): after LASTING_MS the anchor moves up
            // to the earliest of it, a discontinuity
            if (obs > c.anchor + LOSS_MS) {
                if (c.late_since < 0) {
                    c.late_since = a;
                    c.late_min = obs;
                }
                c.late_min = std::min(c.late_min, obs);
                if (a - c.late_since >= LASTING_MS) {
                    c.anchor = c.late_min;
                    c.disc++;
                    c.late_since = -1;
                }
            } else {
                c.late_since = -1;
            }
        }
    } else {
        c.disc++;
        c.k = 0;
        c.anchor = a - dur;
        c.epoch_start = a;
        c.late_since = -1;
        c.init = true;
    }
    c.seq = seq;
    c.last_n = samples;
    c.off = off;
    c.last_arrival = a;
    Stamp s;
    s.disc = c.disc;
    s.t_ms = std::llround(c.anchor + c.k * per_ms + off);
    g_stream_ms.store(std::llround(c.anchor + (c.k + samples) * per_ms + off));
    if (g_running.load(std::memory_order_relaxed) && g_on.load(std::memory_order_relaxed)) {
        // (a tick: the dsp thread ends a run by the stream's time - no VFO fed, the gates closed)
        In tk;
        tk.vfo = -1;
        tk.disc = c.disc;
        tk.t_ms = std::llround(c.anchor + (c.k + samples) * per_ms + off);
        push_in(std::move(tk), 0, 0);
    }
    g_stream_disc.store(c.disc);
    g_stream_steady.store(std::max<int64_t>(1, steady_ms()));
    return s;
}

void start() {
    if (g_running.load()) return;
    g_stop = false;
    {
        std::random_device rd;
        g_run_base = (static_cast<uint64_t>(rd()) << 32) & 0x7FFFFFFF00000000ull;
    }
    g_writer = new Writer;   // (never deleted: a late status call may still read the status)
    g_running = true;
    dsp_thr = std::thread(dsp_main);
    store_thr = std::thread([] { g_writer->run(); });
    read_thr = std::thread(read_main);
    dig::set_brg_voice_handler([](dig::DigitalDecoder* d, const float* x, size_t n) { feed_voice(d->vfo(), x, n); });
}

void stop() {
    if (!g_running.exchange(false)) return;
    dig::set_brg_voice_handler(nullptr);
    // the dsp thread ends its runs (their chunks queued), then the writer writes
    // everything, then the reader goes
    g_stop = true;
    in_cv.notify_all();
    if (dsp_thr.joinable()) dsp_thr.join();
    st_cv.notify_all();
    if (store_thr.joinable()) store_thr.join();
    rd_cv.notify_all();
    if (read_thr.joinable()) read_thr.join();
}

void set_enabled(bool on) {
    if (g_on.exchange(on) != on) {
        std::lock_guard<std::mutex> lk(s_mu);
        st_changed();
    }
}
bool enabled() { return g_on.load(); }

bool set_max_mb(double mb) {
    if (!is_finite_value(mb) || mb < MIN_MB || mb > MAX_MB) return false;
    if (g_mb.exchange(mb) != mb) {
        {
            std::lock_guard<std::mutex> lk(s_mu);
            st_changed();
        }
        std::lock_guard<std::mutex> lk(st_mu);
        st_jobs.push_back([](Store&) {
            if (g_writer) g_writer->limit_dirty = true;
        });
        st_cv.notify_one();
    }
    return true;
}
double max_mb() { return g_mb.load(); }

bool delete_all() {
    if (playback::active()) return false;
    // (what the dsp thread still holds or has queued is from before it: cut by its stamp)
    const int64_t cut = std::max<int64_t>(g_stream_ms.load(), wall_ms());
    {
        std::lock_guard<std::mutex> lk(st_mu);
        st_jobs.push_back([cut](Store&) {
            if (!g_writer || playback::active()) return;
            g_writer->cut_ms = cut;
            g_writer->pending.clear();
            g_writer->batch.clear();
            g_writer->delete_where("");
            std::cout << "Bearing audio: every recording deleted" << std::endl;
        });
    }
    st_cv.notify_one();
    return true;
}

void delete_tracks(const std::vector<int64_t>& tracks) {
    if (tracks.empty()) return;
    std::string in;
    for (int64_t t : tracks) in += (in.empty() ? "" : ",") + std::to_string(t);
    {
        std::lock_guard<std::mutex> lk(st_mu);
        st_jobs.push_back([in](Store&) {
            if (!g_writer || playback::active()) return;
            g_writer->delete_where(" WHERE track IN (" + in + ")");
        });
    }
    st_cv.notify_one();
}

std::string status_json() {
    const uint64_t dropped = g_dropped_chunks.load() + (g_dropped_ms.load() + 999) / 1000;
    std::lock_guard<std::mutex> lk(s_mu);
    g_st.sent = g_st.ver;
    std::ostringstream o;
    o << "{\"on\":" << (g_on.load() ? "true" : "false") << ",\"mb\":" << std::llround(g_mb.load()) << ",\"bytes\":" << g_st.bytes
      << ",\"oldest\":" << g_st.oldest_s << ",\"newest\":" << g_st.newest_s << ",\"rec\":[";
    bool first = true;
    for (int v : g_st.rec) {
        o << (first ? "" : ",") << v;
        first = false;
    }
    o << "],\"dropped\":" << dropped << ",\"err\":\"" << json_escape(g_st.err) << "\"}";
    return o.str();
}

bool status_changed() {
    std::lock_guard<std::mutex> lk(s_mu);
    return g_st.ver != g_st.sent;
}

bool wants(int vfo, bool music_on) {
    (void)vfo;
    return music_on && gates_global();
}

void feed_iq(int vfo, const std::complex<float>* x, size_t n, float rate_hz, double rf_hz, DemodulatorMode mode, bool squelch_on,
             bool squelch_open, bool digital_voice, uint64_t seq, uint64_t disc, int64_t t_ms) {
    if (!g_running.load(std::memory_order_relaxed) || !(rate_hz > 0)) return;
    In in;
    in.vfo = vfo;
    // (a VFO on demod Digital records its decoder's voice: its IQ is not needed, its sequence is)
    const bool keep = !(digital_voice || mode == DemodulatorMode::DIGITAL);
    if (keep && n) in.x.assign(x, x + n);
    in.rate = rate_hz;
    in.rf = rf_hz;
    in.mode = mode;
    in.sq_on = squelch_on;
    in.sq_open = squelch_open;
    in.dig = digital_voice;
    in.seq = seq;
    in.disc = disc;
    in.t_ms = t_ms;
    const size_t bytes = in.x.size() * sizeof(cf);
    push_in(std::move(in), bytes, n / static_cast<double>(rate_hz));
}

void feed_voice(int vfo, const float* x8k, size_t n) {
    if (!g_running.load(std::memory_order_relaxed) || n == 0 || !gates_global()) return;
    {
        auto inst = decimator_manager.getDecimator(vfo);
        if (!inst || inst->being_deleted.load() || !inst->music_processor || !inst->music_processor->isEnabled() ||
            inst->demod_mode.load() != DemodulatorMode::DIGITAL)
            return;
        In in;
        in.vfo = vfo;
        in.voice = true;
        in.v.reserve(n);
        for (size_t i = 0; i < n; i++) in.v.push_back(is_finite_value(x8k[i]) ? x8k[i] : 0.0f);
        in.rate = 8000;
        in.rf = static_cast<double>(coherent_tuner_hz()) + inst->frequency_offset_hz.load();
        in.mode = DemodulatorMode::DIGITAL;
        // the stream clock's time (the decoder's input reached it; a stall holds it), else the wall clock
        const int64_t sst = g_stream_steady.load();
        in.t_ms = sst && steady_ms() - sst < 3000 ? g_stream_ms.load() : wall_ms();
        in.disc = g_stream_disc.load();
        push_in(std::move(in), n * sizeof(float), n / 8000.0);
    }
}

// Every number from a page or a request: decimal digits only, parsed by
// std::from_chars (never throws), in range - else the input is refused
static bool parse_count(std::string_view s, int64_t lo, int64_t hi, int64_t* out) {
    if (s.empty() || s.size() > 19) return false;
    int64_t v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size() || v < lo || v > hi) return false;
    *out = v;
    return true;
}

bool query(const std::string& cmd, std::function<void(std::string)> reply, uint64_t page) {
    // BRG_AUD_Q:<req>:<track>:<t0_ms>:<t1_ms>
    if (cmd.rfind("BRG_AUD_Q:", 0) != 0) return false;
    std::vector<std::string> f;
    size_t p = 10;
    for (int i = 0; i < 4; i++) {
        const size_t e = i < 3 ? cmd.find(':', p) : cmd.size();
        if (e == std::string::npos) return false;
        f.push_back(cmd.substr(p, e - p));
        p = e + 1;
    }
    int64_t v[4];
    for (int i = 0; i < 4; i++)
        if (f[i].find_first_not_of("0123456789") != std::string::npos || !parse_count(f[i], 0, INT64_MAX, &v[i])) return false;
    if (v[0] > 0xFFFFFFFFLL || v[1] <= 0 || v[3] <= v[2] || v[3] - v[2] > 400LL * 86400 * 1000) return false;
    const uint32_t req = static_cast<uint32_t>(v[0]);
    const int64_t track = v[1], t0 = v[2], t1 = v[3];
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        const bool queued = rd_questions.count(page) > 0;
        rd_questions[page] = [reply, req, track, t0, t1](sqlite3* db) { reply(runs_answer(db, req, track, t0, t1)); };
        if (!queued) rd_order.push_back(page);
    }
    rd_cv.notify_one();
    return true;
}

bool parse_fetch(const std::string& track, const std::string& t0, const std::string& t1, const std::string& fmt, Fetch* f, std::string* err) {
    auto num = [](const std::string& s, int64_t* out) {
        return s.find_first_not_of("0123456789") == std::string::npos && parse_count(s, 0, INT64_MAX, out);
    };
    if (!num(track, &f->track) || f->track <= 0 || f->track > 0xFFFFFFFFLL) return *err = "track must be a track id", false;
    if (!num(t0, &f->t0) || !num(t1, &f->t1) || f->t1 <= f->t0) return *err = "t0 / t1 must be epoch ms, t0 < t1", false;
    if (fmt.empty() || fmt == "kba") f->ogg = false;
    else if (fmt == "ogg") f->ogg = true;
    else return *err = "fmt must be ogg (or none)", false;
    return true;
}

bool fetch(const Fetch& f, FetchDone done) {
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!g_running.load() || static_cast<int64_t>(rd_fetches.size()) >= READ_Q_MAX) return false;
        rd_fetches.push_back([f, done](sqlite3* db) {
            if (!g_running.load() && g_stop.load()) return done(503, "shutting down", "");
            std::vector<RChunk> ch;
            int64_t next = 0, total = 0;
            if (!f.ogg) {
                if (!read_chunks(db, f.track, f.t0, f.t1, RESPONSE_MS, &ch, &next, &total)) return done(500, "cannot read the audio store", "");
                return done(200, kba1(f, ch, next), "");
            }
            if (!read_chunks(db, f.track, f.t0, f.t1, OGG_MAX_MS + 1, &ch, &next, &total)) return done(500, "cannot read the audio store", "");
            if (next) return done(413, "more than 6 h of audio: choose a shorter span", "");
            if (ch.empty()) return done(404, "no audio of this track in this range", "");
            const std::string mhz = ch.empty() ? std::string("0") : [&] {
                char b[32];
                snprintf(b, sizeof b, "%.4f", ch.front().hz / 1e6);
                return std::string(b);
            }();
            const std::string name = "bearing_audio_" + mhz + "_" + (ch.empty() ? utc_text(f.t0, true) : utc_text(ch.front().t, true)) + ".opus";
            done(200, ogg_file(ch, f.track), name);
        });
    }
    rd_cv.notify_one();
    return true;
}

#ifdef BAUD_TEST
namespace test {
// a chunk straight into the writer's queue (as the dsp thread emits it)
void submit(int vfo, double rf, int64_t t, uint16_t flags, uint64_t run, const std::vector<std::string>& packets) {
    Chunk c;
    c.vfo = vfo;
    c.rf = rf;
    c.t = t;
    c.flags = flags;
    c.run = run;
    for (const auto& p : packets) {
        put16(c.data, static_cast<uint16_t>(p.size()));
        c.data += p;
        c.n++;
    }
    emit_chunk(std::move(c));
}
size_t queued() {
    std::lock_guard<std::mutex> lk(st_mu);
    return st_q.size();
}
size_t in_queued() {
    std::lock_guard<std::mutex> lk(in_mu);
    return in_q.size();
}}  // namespace test
#endif

}  // namespace baud
