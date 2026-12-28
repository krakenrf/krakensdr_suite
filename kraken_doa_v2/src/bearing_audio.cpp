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
#include "bearing_recs.hpp"
#include "config.hpp"
#include "decimator_manager.hpp"
#include "digital/digital_decoder.hpp"
#include "doa_logger.hpp"
#include "globals.hpp"
#include "playback.hpp"
#include "signal_processing/music_processor.hpp"
#include "utils/sqlite_space.hpp"
#include "utils/disk_util.hpp"
#include "utils/fs_compat.hpp"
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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
std::function<int64_t(int, int64_t, int64_t, bool)> resolve;   // (vfo, t, now, wait)
std::function<double()> wall_off;   // the wall clock - the steady clock (ms)
double voice_rf = 0;                // > 0: feed_voice takes any VFO as a Digital one on this rf
bool window = false;                // settings_replay_begins() forces a writer pass (KRAKEN_BAUD_TEST_WINDOW)
}  // namespace test
#endif

namespace {

using cf = std::complex<float>;
const char* const DB_FILE = "bearing_audio.sqlite";
constexpr int FORMAT = 1;
constexpr int64_t COMMIT_MS = 1000;          // the chunks are written in one transaction this often (`final` waits for it)
constexpr size_t COMMIT_CHUNKS = 200;        // ... or when this many wait
constexpr size_t STORE_Q_MAX = 1500;         // chunks waiting for the writer (~25 min of one VFO) - then dropped
constexpr size_t PENDING_MAX = 64;           // chunks per VFO waiting for their track ...
constexpr int64_t PEND_MAX_MS = 60000;       // ... and this long at most (then decided as they stand)
constexpr double QUEUE_S = 3.0;              // input per VFO waiting for the dsp thread at most ...
constexpr size_t QUEUE_BYTES = 16u << 20;    // ... and every VFO's together
constexpr int64_t RESERVE_BYTES = sqspace::RESERVE;   // the disk keeps this much free (rot::RESERVE)
constexpr int64_t TRIM_BATCH = 400;          // chunks deleted per transaction by the limit
constexpr int TRIM_BATCHES = 25;             // ... and per pass (the writer goes on between passes)
constexpr double TRIM_TO = 0.95;             // the limit trims down to this share of it
constexpr int64_t STALL_MS = 400;            // a VFO without blocks: its run ends when the stream is this far past its hang
constexpr double RING_STALE_MS = 2000;      // a VFO without blocks this far behind the stream: its pre-roll ring is let go (held `final` back)
constexpr int64_t STALL_IDLE_MS = 3000;      // no packet this long (steady): every run ends
constexpr int64_t SHUTDOWN_WAIT_MS = 3000;   // the last chunks wait for the bearing store's last rows this long at most
constexpr int64_t SEG_IDLE_MS = 150000;      // a run's stretch waiting for its 11th packet with nothing new this long: ended (a backstop: > HOLD_MAX_MS)
constexpr int64_t READ_Q_MAX = 8;            // route requests waiting for the reader
// ("Audio quality", by measurement - docs "Audio quality", WBFM) a WBFM run from this bitrate on: fullband (the cap at
// superwideband lifted: the 8 - 12 kHz band's content kept better, above 12 kHz its energy - at 64 kbit/s its content);
// and from WBFM_MUSIC_KBPS on coded as music (CELT): better than hybrid by every measure there, worse at 24 kbit/s
// (the 8 - 12 kHz band) and mixed at 32. Below WBFM_FB_KBPS: superwideband and voice, as before the setting
constexpr int WBFM_FB_KBPS = 24;
constexpr int WBFM_MUSIC_KBPS = 64;
constexpr int OPUS_COMPLEXITY = 3;           // (section 7: CPU) voice at 16 kbit/s - at every setting ("Audio quality": its CPU)
constexpr int64_t ENV_PASS_MS = 15;          // (the envelope) the writer's work on the dirty minutes a pass at most ...
constexpr int64_t ENV_PASS_MAX = 400;        // ... and minutes
constexpr int64_t ENV_LIVE_MAX = 240;        // a reader makes at most this many dirty minutes itself an answer (the rest "--")
constexpr int64_t ENV_RIPE_MS = 120000;      // the writer makes a dirty minute once `final` is past its end - or the wall clock this much
constexpr int64_t ENV_SEG_MAX = 256;         // (a segmented time axis) segments a BRG_AUD_ENV question may have
// (W9-PACK, 2026-12-19; section 7, "The store's page size") the store's pages: a one-second chunk (~2 kB at 16 kbit/s)
// sat alone in a 4096-byte page - the store took 1.9 x its audio. With small pages a chunk's bytes fill whole overflow
// pages and its head shares a leaf. A new store is made with PAGE_SIZE; an older one is copied into PACK_FILE in slices
// of the writer's time while it records on (Pack), then put in its place
constexpr int PAGE_SIZE = 512;
const char* const PACK_FILE = "bearing_audio.pack.sqlite";
constexpr int64_t WAL_CHECKPOINT_BYTES = 4096 * 1000;   // the WAL is checkpointed (and synced) at this size, whatever the pages
constexpr int64_t PACK_SLICE_MS = 25;        // the copy's work a writer pass at most ...
constexpr int64_t PACK_WAIT_MS = 50;         // ... and the writer's wait between passes while it copies (200 otherwise)
constexpr int64_t PACK_DELAY_MS = 20000;     // after the store opened (the start-up's own work first)
constexpr int64_t PACK_RETRY_MS = 600000;    // put off (the disk's room): looked at again after this
constexpr int64_t PACK_MARGIN = 32LL << 20;  // free bytes beyond the reserve and what the copy still needs, to begin
// (W9-PACK round 2: the Pi 5's SD card) the copy paced by what the storage does, not by CPU time: copied as fast as
// the CPU went (~2 MB/s of audio, its own 4 MB checkpoints) it held the card for seconds at a time and the web loop's
// small writes waited behind it - the live audio overran. Now: a slice copies PACK_SLICE_BYTES at most; the copy's
// WAL grows by PACK_RATE_BPS a second at most; it is checkpointed (synced) every PACK_SYNC_BYTES, and a sync of
// t ms is followed by PACK_SYNC_REST x t ms of rest (a slow card: a slower copy). Section 7: 38 - 72 min for 500 MB on a Pi 5's SD card
constexpr int64_t PACK_SLICE_BYTES = 128 * 1024;
constexpr int64_t PACK_RATE_BPS = 768 * 1024;
constexpr int64_t PACK_SYNC_BYTES = 256 * 1024;
constexpr int64_t PACK_SYNC_REST = 2;
constexpr int PACK_FAIL_MAX = 30;            // slices failed in a row (a second apart) before the copy is given up
static_assert(LATE_MAX_MS >= CHUNK_PACKETS * 20 + SEG_IDLE_MS + PEND_MAX_MS + static_cast<int64_t>(QUEUE_S * 1000) + COMMIT_MS, "a chunk's lateness (bearing_audio.hpp)");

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
// (W24, By time) the bearings' rule in force (set_time_rule): no size limit; the audio before cut goes
std::atomic<bool> g_by_time{false};
std::atomic<int64_t> g_keep_cut_ms{0};
// (fix round 1) the cut is the disk's (the status' disk_s when it deletes); the disk tight: free pages given back
std::atomic<bool> g_cut_disk{false}, g_tight{false};
constexpr int64_t APPEND_PIN_MARGIN_MS = 2000;   // (W24 round 2) before a zip append's load: its first second's chunk too
constexpr int64_t KEEP_DISK_SLACK = 50LL << 20;   // (rot::DISK_SLACK: under the reserve + this free, the oldest goes)
std::atomic<int> g_kbps{BRG_AUD_KBPS};   // ("Audio quality", 2026-12-18) the bitrate in force: each run's encoder follows it
std::atomic<bool> g_running{false};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_dsp_done{false};   // stop(): the dsp thread has released its last chunks (the writer may end)
std::atomic<uint64_t> g_dropped_ms{0};       // audio dropped at the input queue (ms; the status counts it in chunks)
std::atomic<uint64_t> g_dropped_chunks{0};   // chunks dropped after encoding (writer queue, failed writes, the reserve)
// the dsp thread cannot keep up: the input queue dropped a block of this VFO at this steady ms
// (the status' err says so for OVER_SHOW_MS after the last such drop; the log once per episode)
std::atomic<int> g_over_vfo{-1};
std::atomic<int64_t> g_over_ms{0};
constexpr int64_t OVER_SHOW_MS = 10000;

// ============================================================================
// status (s_mu)
// ============================================================================
std::mutex s_mu;
struct Status {
    int64_t bytes = 0, oldest_s = 0, newest_s = 0;
    std::set<int> rec;
    std::set<int> armed;   // (2026-12-18) the VFOs whose audio is recorded when their squelch opens (fed now)
    std::string err;
    uint64_t ver = 1, sent = 0;
    // (the counters, 2026-12-17: section 4's "rate" ... "cut") what the writes take in the store (bytes) since the start
    // and the seconds recording was on; the rate over the recent window (bytes / h, -1 not known: off, or under a
    // minute since it began) and the seconds it covers; the last write (epoch s); the disk's free bytes (-1 unknown);
    // the last deletion by the limit (epoch s)
    int64_t wrote = 0, wrote_s = 0, rate = -1, rate_s = 0, last_w_s = 0, free = -1, cut_s = 0;
    // (W24) the rate over the last hour (or since recording began) and its seconds; the last deletion by the disk
    // rule of By time (epoch s)
    int64_t rate_h = -1, rate_hs = 0, disk_s = 0;
} g_st;
void st_changed() {   // s_mu held
    g_st.ver++;
}

// ============================================================================
// the stream clock (section 7: "Time")
// ============================================================================
// The dsp thread works on the IQ stream's own sample count: a position is
// (epoch, ms since the epoch's sample 0). A wall time is given to a position
// only once it is FINAL, HOLD_MS of stream later (longer while a late episode
// is open): the chunks wait for it (the hold-back), so nothing is stored
// before what came after it is known.
//
// obs = arrival - (pos + dur): the steady time of the epoch's sample 0 if the
// packet came with no delay. A packet can be late, never early, and the
// sender only ever LOSES samples (heimdall drops whole packets for a client
// that is behind - tcp_data_server.cpp; its header has no counter), which
// moves the anchor later for good. So the final anchor of a packet is
//   min(earliest obs of the packet and its future in the window,
//       the previous packet's anchor + CREEP_PPM)  + the losses placed at it.
// A late episode (lateness above LOSS_MIN_MS) ends caught up (a stall: no
// loss), or flat at the nominal rate (a loss of that lateness, in whole
// packets). Where the losses were is found by the sender's own queue model:
// a FIFO of Q packets whose new packet is dropped whole when it is full - the
// Q that drops as many packets as were lost places each drop (a stall: after
// Q packets of the backlog; a throttle: spread over it).
// The wall time of a final position: anchor + its packet's (wall - steady)
// offset. Pieces: stretches of positions whose wall times follow one anchor;
// a new piece (a run restart at release) where it jumps, drifts DRIFT_MS or
// the wall clock steps.
constexpr double CREEP_PPM = 200;
constexpr double HOLD_MS = 2000;          // a position is final this much stream later ...
constexpr double HOLD_MAX_MS = 120000;    // ... or later while a late episode / a catch-up is open, at most this
constexpr double EPOCH_HOLD_MS = 6000;    // nothing of an epoch is final before its stream has run this long (T3b)
constexpr double ANCHOR_TOL_MS = 20;      // a piece's anchor this far from the final anchor: a new piece (T3b: no offset lasts)
constexpr double CATCH_MS = 4;            // the least lateness of a 1 s window this much under the one before: catching up
constexpr double LOSS_MIN_MS = 10;        // lateness that opens an episode; the smallest loss taken
constexpr double FLAT_W_MS = 1000;        // an episode resolves after two such windows ...
constexpr double FLAT_TOL_MS = 10;        // ... whose least lateness grew no more than this (and fell no more than CATCH_MS)
constexpr double FLAT_RATE = 0.9;         // ... each with packets at >= this share of the nominal rate
constexpr double JUMP_MS = 5;             // the final anchor moving more between packets: a new piece
constexpr double WALL_STEP_MS = 50;       // the wall - steady offset stepping more: a new piece
static_assert(HOLD_MAX_MS <= SEG_IDLE_MS, "LATE_MAX_MS counts the longer of the hold-back and a stretch's wait");
constexpr double GAP_FAR_MS = 1000;       // a packet number jump whose arrival is this far off: a new epoch
constexpr double MARK_SPAN_MS = 1000;     // drops placed within this much stream ...
constexpr double MARK_MAX_MS = 300;       // ... up to this much loss in all: one restart
constexpr double UNSURE_MS = 100;         // a placed loss this large: the packets around it ...
constexpr int UNSURE_PK = 3;              // ... (this many each side) are not stored
constexpr int MIN_RUN_PK = 10;            // a run shorter than this (200 ms) is not stored: only stream faults make one
constexpr double FINAL_MARGIN_MS = 50;    // `final` is this much before the earliest audio still to come (jitter)
constexpr int64_t STRADDLE_MS = FRAME_MS; // ... and a chunk waiting for its commit this much (the packet its insert may cut)
constexpr double EARLY_MS = 500;          // ... and a position not final yet this much before its anchor now (a backlog that drains)
constexpr double EARLY_START_MS = 2500;   // ... this much while an epoch starts (its first 6 s and the catch-up they run into)
constexpr double VOICE_BACK_MS = 2000;    // a decoder's voice block is never placed earlier than this before it came

struct PktRec {
    uint64_t seq = 0;
    double pos = 0, dur = 0, a = 0, obs = 0, off = 0;
};
struct Piece {
    uint64_t epoch = 0;
    double from = 0;     // epoch ms it starts at
    uint64_t id = 0;
    double wall0 = 0;    // wall ms of the epoch's position 0 on it
    double off = 0;      // the wall - steady offset it was made with
};
std::mutex ck_mu;
struct Clock {
    bool init = false;
    uint64_t epoch = 0, seq = 0;
    double next = 0;           // the next packet's position (ms)
    double last_dur = 0;
    double a_ref = 0;          // the reference anchor of the newest packets (lateness = obs - a_ref)
    double last_a = 0;
    std::deque<PktRec> win;    // not final yet (this epoch)
    std::deque<size_t> minq;   // indices into win (+ popped) of its running minimum of obs
    size_t popped = 0;         // packets taken off win's front so far (minq's indices are absolute)
    // the open late episode
    bool ep = false;
    double ep_pos = 0, ep_a0 = 0;
    std::deque<std::pair<double, double>> marks;   // losses placed: (pos, ms), not final yet
    bool cu = false;           // catching up (catchup_step): nothing is final
    bool starting = false;     // the epoch's start: its first 6 s and the catch-up they run into (`final`'s margin)
    // finalisation
    bool fin_init = false;
    double a_fin = 0, fin_last_a = 0, wall_prev = 0;
    bool have_piece = false;
    Piece cur;
    uint64_t piece_ids = 0;
    std::deque<Piece> pieces;  // final, oldest first (read by the dsp thread under ck_mu)
    // around a large placed loss: positions whose side of it the arrivals cannot tell (epoch, from, to)
    std::deque<std::tuple<uint64_t, double, double>> unsure;
    uint64_t fr_epoch = 0;
    double fr_pos = -1e300;    // positions of fr_epoch before this are final (every older epoch's are)
    double newest = 0;         // the newest packet's end
    double newest_off = 0;     // the newest packet's wall - steady offset
    uint64_t losses = 0;       // (counts, for the tests and the log)
    double lost_ms = 0;
} g_ck;
std::atomic<int64_t> g_stream_steady{0};   // steady ms of the newest packet (0: none yet)

double steady_ms_d(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(t.time_since_epoch()).count();
}

const PktRec& win_at(const Clock& c, size_t abs) { return c.win[abs - c.popped]; }

// the sender's queue (tcp_data_server.cpp): received packets E (in order) in an
// episode that began with an empty queue at anchor a0; capacity q packets. The
// packets produced since the first one are enqueued unless the queue is full
// (then dropped whole); the k-th enqueued one is the k-th received. -> drops in
// all; before[k]: drops before the k-th received
int64_t queue_sim(const std::vector<const PktRec*>& E, double a0, size_t q, std::vector<int64_t>* before) {
    if (before) before->assign(E.size(), 0);
    const double dur = E.front()->dur, p0 = E.front()->pos;
    size_t enq = 0, deliv = 0;
    int64_t drops = 0;
    const int64_t cap = static_cast<int64_t>(E.size()) * 4 + 100000;
    for (int64_t m = 0; enq < E.size() && drops < cap; m++) {
        const double t = a0 + p0 + static_cast<double>(m + 1) * dur;   // its last sample produced
        while (deliv < enq && E[deliv]->a <= t) deliv++;
        if (enq - deliv < q) {
            if (before) (*before)[enq] = drops;
            enq++;
        } else {
            drops++;
        }
    }
    return drops;
}

// an episode resolved with n_lost packets lost: place them (the queue model)
void place_losses(Clock& c, int64_t n_lost) {
    std::vector<const PktRec*> E;
    for (const auto& p : c.win)
        if (p.pos >= c.ep_pos) E.push_back(&p);
    if (E.empty() || n_lost <= 0) return;
    const double dur = E.front()->dur;
    // drops(Q) does not grow with Q: the least Q with drops <= n_lost, or the one below it if nearer
    size_t lo = 1, hi = E.size() + 1;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (queue_sim(E, c.ep_a0, mid, nullptr) <= n_lost) hi = mid;
        else lo = mid + 1;
    }
    size_t q = lo;
    if (q > 1) {
        const int64_t d1 = queue_sim(E, c.ep_a0, q, nullptr), d0 = queue_sim(E, c.ep_a0, q - 1, nullptr);
        if (std::llabs(d0 - n_lost) < std::llabs(d1 - n_lost)) q--;
    }
    std::vector<int64_t> before;
    int64_t total = queue_sim(E, c.ep_a0, q, &before);
    if (total <= 0) {
        // (the model cannot make them: they go where the flat lateness began - the last packets before it keep the old anchor)
        total = n_lost;
        before.assign(E.size(), 0);
        size_t k = E.size();
        while (k > 0 && E[k - 1]->obs - c.ep_a0 >= n_lost * dur - FLAT_TOL_MS) k--;
        for (size_t i = k; i < E.size(); i++) before[i] = n_lost;
    }
    // the drops in groups (a throttle drops a packet every few: one restart per
    // drop would cut the audio into 20 ms runs): a group spans at most
    // MARK_SPAN_MS of the stream and MARK_MAX_MS of loss; its loss goes where
    // half of it has happened (the stamps between are off by half a group at most)
    int64_t prev = 0;
    for (size_t k = 0; k < E.size();) {
        if (before[k] <= prev) {
            k++;
            continue;
        }
        const double g0 = E[k]->pos;
        const int64_t base = prev;
        size_t e = k;
        for (size_t i = k; i < E.size() && E[i]->pos - g0 <= MARK_SPAN_MS && static_cast<double>(before[i] - base) * dur <= MARK_MAX_MS; i++) e = i;
        const int64_t sum = before[e] - base;
        size_t h = k;
        while (h < e && 2 * (before[h] - base) < sum) h++;
        c.marks.push_back({E[h]->pos, static_cast<double>(sum) * dur});
        prev = before[e];
        k = e + 1;
    }
    // what comes after the episode is on the anchor after all of them
    c.a_ref = std::max(c.a_ref, c.ep_a0 + static_cast<double>(prev) * dur);
    c.losses++;
    c.lost_ms += static_cast<double>(prev) * dur;
}

// T3b: the stream catching up - the earliest arrivals of the last 1 s earlier
// (by CATCH_MS) than those of the 1 s before - proves the anchor so far late:
// nothing is final meanwhile, so the whole catch-up takes the anchor it ends on
void catchup_step(Clock& c) {
    const PktRec& n = c.win.back();
    double m1 = 1e300, m0 = 1e300;
    for (auto it = c.win.rbegin(); it != c.win.rend(); ++it) {
        const double age = n.a - it->a;
        if (age >= 2 * FLAT_W_MS) break;
        if (age < FLAT_W_MS) m1 = std::min(m1, it->obs);
        else m0 = std::min(m0, it->obs);
    }
    c.cu = m0 < 1e299 && m1 < m0 - CATCH_MS;
}

// the newest packet (c.win.back()): open / resolve the late episode
void episode_step(Clock& c) {
    const PktRec& n = c.win.back();
    const double l = n.obs - c.a_ref;
    if (!c.ep) {
        if (l > LOSS_MIN_MS) {
            c.ep = true;
            c.ep_pos = n.pos;
            c.ep_a0 = c.a_ref;
        }
        return;
    }
    // the least lateness in the last two windows (arrival time)
    double m1 = 1e300, m0 = 1e300;
    size_t n1 = 0, n0 = 0;
    for (auto it = c.win.rbegin(); it != c.win.rend(); ++it) {
        const double age = n.a - it->a;
        if (age >= 2 * FLAT_W_MS || it->pos < c.ep_pos) break;
        const double li = it->obs - c.a_ref;
        if (age < FLAT_W_MS) {
            m1 = std::min(m1, li);
            n1++;
        } else {
            m0 = std::min(m0, li);
            n0++;
        }
    }
    if (m1 <= LOSS_MIN_MS) {   // caught up: it was a stall
        c.ep = false;
        return;
    }
    const double need = FLAT_RATE * FLAT_W_MS / std::max(0.1, n.dur);
    // (flat: a lateness that still falls - a slow catch-up, 1.02x is 20 ms a window - is not a loss)
    if (static_cast<double>(n1) >= need && static_cast<double>(n0) >= need && m1 - m0 <= FLAT_TOL_MS && m0 - m1 <= CATCH_MS) {
        const int64_t nl = std::llround(m1 / n.dur);
        if (nl >= 1) place_losses(c, nl);
        c.ep = false;
    }
}

void publish_piece(Clock& c, const PktRec& j, double wall0) {
    if (c.have_piece && std::fabs(wall0 - c.wall_prev) <= JUMP_MS && std::fabs(wall0 - c.cur.wall0) <= ANCHOR_TOL_MS) {
        c.wall_prev = wall0;
        return;
    }
    c.cur.epoch = c.epoch;
    c.cur.from = j.pos;
    c.cur.id = ++c.piece_ids;
    c.cur.wall0 = wall0;
    c.cur.off = j.off;
    c.have_piece = true;
    c.wall_prev = wall0;
    c.pieces.push_back(c.cur);
    while (c.pieces.size() > 20000) c.pieces.pop_front();
}

// the packets whose future is known (all: an epoch ends, the stream stopped)
void finalize(Clock& c, bool all) {
    while (!c.win.empty()) {
        const PktRec& j = c.win.front();
        const double age = c.newest - (j.pos + j.dur);
        const bool in_ep = c.ep && j.pos >= c.ep_pos;
        bool ripe = all || (age >= HOLD_MS && !in_ep && !c.cu && c.newest >= EPOCH_HOLD_MS);
        if (!ripe && age >= HOLD_MAX_MS) {
            // (an episode not resolved in time: the oldest goes on the anchor it has - no loss assumed)
            ripe = true;
            if (in_ep) {
                c.ep_pos = j.pos + j.dur;
                c.ep_a0 = c.a_fin;
            }
        }
        if (!ripe) break;
        const double u = win_at(c, c.minq.front()).obs;   // the earliest of it and its future
        double a;
        if (!c.fin_init) {
            a = u;
            c.fin_init = true;
        } else {
            double jump = 0;
            while (!c.marks.empty() && c.marks.front().first <= j.pos + 1e-6) {
                // The sender's model can put a loss a packet or two off where two drop
                // places are close (the fresh packet arrives in the tail of the backlog's
                // burst: by arrival it fits either side). A packet on the wrong side is
                // off by the whole loss, so near a large one nothing is stored.
                if (c.marks.front().second >= UNSURE_MS) {
                    const double m = c.marks.front().first;
                    c.unsure.emplace_back(c.epoch, m - UNSURE_PK * j.dur, m + UNSURE_PK * j.dur);
                    while (c.unsure.size() > 4096) c.unsure.pop_front();
                }
                jump += c.marks.front().second;
                c.marks.pop_front();
            }
            c.a_fin += jump;
            a = std::min(u, c.a_fin + std::max(0.0, j.a - c.fin_last_a) * CREEP_PPM * 1e-6);
        }
        c.a_fin = a;
        c.fin_last_a = j.a;
        publish_piece(c, j, a + j.off);
        c.fr_epoch = c.epoch;
        c.fr_pos = j.pos + j.dur;
        if (c.minq.front() == c.popped) c.minq.pop_front();
        c.win.pop_front();
        c.popped++;
    }
    if (all) {
        c.ep = false;
        c.cu = false;
        c.marks.clear();
    }
}

// the wall ms of position pos of epoch e (final; the piece it is on) -> its piece id
double wall_of(uint64_t e, double pos, uint64_t* piece) {   // ck_mu held
    const auto& P = g_ck.pieces;
    // the last piece (e, from <= pos); before the epoch's first one: that one
    auto it = std::upper_bound(P.begin(), P.end(), std::make_pair(e, pos),
                               [](const std::pair<uint64_t, double>& k, const Piece& p) { return k.first < p.epoch || (k.first == p.epoch && k.second < p.from); });
    if (it == P.begin() || std::prev(it)->epoch != e) {
        if (it != P.end() && it->epoch == e) {
            *piece = it->id;
            return it->wall0 + pos;
        }
        if (it != P.begin()) {   // (pruned / never final: the nearest older one)
            *piece = std::prev(it)->id;
            return std::prev(it)->wall0 + pos;
        }
        *piece = 0;
        return 0;
    }
    --it;
    *piece = it->id;
    return it->wall0 + pos;
}
// a position near a large placed loss (finalize): not stored
bool is_unsure(uint64_t e, double pos) {   // ck_mu held
    for (auto it = g_ck.unsure.rbegin(); it != g_ck.unsure.rend(); ++it)
        if (std::get<0>(*it) == e && pos >= std::get<1>(*it) && pos < std::get<2>(*it)) return true;
    return false;
}
bool is_final(uint64_t e, double pos) {   // ck_mu held
    return e < g_ck.epoch || (e == g_ck.fr_epoch && pos <= g_ck.fr_pos);
}
// The earliest wall ms position pos of epoch e can get (the store's `final`):
// final - its wall time; not final yet - the anchor it would get now (the
// newest piece's, or the epoch's reference before its first piece) with the
// newest packet's wall offset where that is lower (a wall clock stepped back).
// The anchor only moves later from there (a loss), except where a packet comes
// earlier than every one before it (jitter: FINAL_MARGIN_MS covers that)
double earliest_wall(uint64_t e, double pos) {   // ck_mu held
    const Clock& c = g_ck;
    uint64_t pid = 0;
    if (is_final(e, pos)) return wall_of(e, pos, &pid);
    // (T3b: an anchor not final yet can still fall - by a standing backlog that drains, at most the
    // buffers' span; while an epoch starts, by its whole lateness. Later catch-ups - after a stall -
    // run above the reference the on-time packets set: they move no projection back)
    const double early = c.starting ? EARLY_START_MS : EARLY_MS;
    if (c.have_piece && c.cur.epoch == e) return c.cur.wall0 - c.cur.off + std::min(c.cur.off, c.newest_off) + pos - early;
    if (e == c.epoch && c.init) return c.a_ref + c.newest_off + pos - early;
    return wall_of(e, pos, &pid);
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
    uint64_t epoch = 0;
    double pos = 0;              // position of the first sample (voice: the stream's newest when it came)
};
std::mutex in_mu;
std::condition_variable in_cv;
std::deque<In> in_q;
std::map<int, size_t> in_bytes;   // per VFO, waiting
size_t in_total = 0;
std::atomic<bool> g_restored{false};   // the settings replay is done (main.cpp)
std::atomic<double> g_delay_max{0};    // the largest decimator delay a block came with (ms)

// The playback sandbox (section 7): from the moment a debug playback is seen
// until the user's settings are restored after it, nothing is recorded and the
// store is not created, set aside, written, trimmed or deleted.
// playback::stop() clears the active flag BEFORE the settings replay, so the
// sandbox's BRG_AUD / BRG_AUD_MB are still in force in between: a playback seen
// at restore generation g holds the sandbox until a settings replay outside a
// playback has counted past g (whoever looks first - the tap, the writer, a
// command - raises the mark; a look that races the replay can only see it late)
std::atomic<uint64_t> g_restore_gen{0};      // settings replays done outside a playback
std::atomic<uint64_t> g_sandbox_until{0};    // sandboxed while g_restore_gen is below this
bool sandboxed() {
    const uint64_t g = g_restore_gen.load();
    if (playback::active()) {
        for (uint64_t u = g_sandbox_until.load(); u < g + 1 && !g_sandbox_until.compare_exchange_weak(u, g + 1);) {
        }
        return true;
    }
    return g < g_sandbox_until.load();
}

bool gates_global() {
    return g_running.load(std::memory_order_relaxed) && g_on.load(std::memory_order_relaxed) && g_restored.load(std::memory_order_relaxed) &&
           bhist::enabled() && !multi_tuner_mode() && doa_enabled.load(std::memory_order_relaxed) && !sandboxed() &&
           !doa_is_calibrating();
}

void push_in(In&& in, size_t bytes, double dur_s) {
    {
        std::lock_guard<std::mutex> lk(in_mu);
        if (in.vfo < 0 && in_q.size() > 4096) return;   // (ticks: the dsp thread is far behind - it has blocks to go by)
        size_t& q = in_bytes[in.vfo];
        const double rate_bytes = in.voice ? 8000.0 * 4 : static_cast<double>(in.rate) * sizeof(cf);
        if (bytes && (q + bytes > std::max<double>(64 * 1024, QUEUE_S * rate_bytes) || in_total + bytes > QUEUE_BYTES)) {
            // (the dsp thread sees the sequence jump / the gap: its run ends there; the status'
            // err says the audio thread is behind while this goes on)
            g_dropped_ms.fetch_add(static_cast<uint64_t>(std::llround(dur_s * 1000)), std::memory_order_relaxed);
            g_over_vfo.store(in.vfo, std::memory_order_relaxed);
            g_over_ms.store(steady_ms(), std::memory_order_relaxed);
            return;
        }
        q += bytes;
        in_total += bytes;
        in_q.push_back(std::move(in));
    }
}

// ============================================================================
// chunks: dsp -> the writer
// ============================================================================
struct Chunk {
    int vfo = -1;
    double rf = 0;
    int64_t t = 0;               // wall ms of its first sample (decoded) - given at release
    uint16_t flags = 0;
    uint64_t run = 0;
    int n = 0;                   // packets
    std::string data;            // n x {u16 len, bytes}
    std::string env;             // (the envelope, 2026-12-15) n level codes, one a packet (env_code); "" = not kept
    std::string rms;             // (2026-12-16) n codes of the same packets' RMS (env_code of it); "" = not kept
    // until release (the dsp thread's)
    uint64_t epoch = 0;
    double pos = 0;              // position of its first decoded sample
    double lk = 0;               // + this: the position of that sample's IQ packet
    int64_t pk = 0;              // packets of its run before it
    bool last = false;           // its run's last chunk
    double cap = 1e300;          // its run ended: the position of its last input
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

// ---- the envelope (2026-12-15; docs "The envelope"): one byte a packet (20 ms), the peak of the PCM that went into
// the encoder for it, as a level code: 2 + 253 x (dBFS + 60) / 60, rounded - 2 = -60 dBFS or quieter (digital silence
// too), 255 = 0 dBFS or over. 0 and 1 are the answers' "no audio" and "recorded, level not kept" (never a packet's)
constexpr int ENV_FLOOR_DB = -60;
constexpr int64_t ENV_MIN_MS = 60000;     // the coarse level's row: a minute of one track, a code a second
constexpr int ENV_SECS = 60;
int64_t env_fdiv(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
uint8_t env_code(float peak) {
    if (!(peak > 0.001f)) return 2;   // (NaN too)
    if (peak >= 1.0f) return 255;
    const double db = 20.0 * std::log10(static_cast<double>(peak));
    return static_cast<uint8_t>(std::clamp<long>(std::lround(2.0 + 253.0 * (db - ENV_FLOOR_DB) / -ENV_FLOOR_DB), 2, 255));
}
// (the mean, 2026-12-16; docs "The envelope") a code's amplitude, linear (full scale 1): 10^(dBFS / 20) of the code's
// dBFS - code 2 = -60 dBFS = 0.001. A column's mean level is the mean of its packets' amplitudes, back to a code
// (env_code of it: the same rounding); a table, made once
double env_amp(int code) {
    static const std::array<double, 256> T = [] {
        std::array<double, 256> t{};
        for (int c = 0; c < 256; c++) t[static_cast<size_t>(c)] = std::pow(10.0, ((std::max(c, 2) - 2) * 60.0 / 253.0 + ENV_FLOOR_DB) / 20.0);
        return t;
    }();
    return T[static_cast<size_t>(std::clamp(code, 0, 255))];
}
uint8_t env_code_amp(double a) {
    if (!(a > 0.001)) return 2;
    if (a >= 1.0) return 255;
    const double db = 20.0 * std::log10(a);
    return static_cast<uint8_t>(std::clamp<long>(std::lround(2.0 + 253.0 * (db - ENV_FLOOR_DB) / -ENV_FLOOR_DB), 2, 255));
}
// A minute's coarse level (env_min's row; 2026-12-16 format 2): per second the largest code (0 none, 1 recorded with no
// level kept, 2..255), the packets whose level was kept and their mean level. The mean level (the answers' avg): where
// a packet has its RMS (chunks.rms) the power mean - sqrt of the mean square - of the packets' RMS (a packet without
// one: its peak); where none has (recorded before the RMS was kept) the mean of the packets' peak amplitudes. The row
// (180 bytes): 60 bytes the largest codes (format 1 was only these - an older build reads a row's first 60 bytes as
// before), 60 bytes the counts (bit 7: the second's mean is a power mean - it has a packet with its RMS), 60 bytes the
// mean level as a code (env_code_amp; 0 where the count is 0 - a column's mean from them is within a code of the
// packets' own: 0.24 dB). A row of 60 bytes (format 1): the mean not known where a second has a level (`mean` false)
constexpr int ENV_ROW2 = 180;   // (format 1: 60 bytes)
constexpr uint8_t ENV_PW = 0x80;   // (a count's bit: the second's mean is the power mean)
struct EnvMin {
    uint8_t mx[60];
    uint8_t cnt[60];
    double sum[60];     // the kept packets' peak amplitudes, summed (a row read: cnt x the mean code's amplitude)
    double sq[60];      // (2026-12-16) their levels squared, summed - the RMS where a packet has one, else the peak
    bool pw[60];        // a packet of the second has its RMS: its mean is the power mean (sq)
    bool mean = true;   // (false: a format-1 row - the means not known)
    void clear() {
        std::memset(mx, 0, sizeof mx);
        std::memset(cnt, 0, sizeof cnt);
        for (double& s : sum) s = 0;
        for (double& s : sq) s = 0;
        for (bool& b : pw) b = false;
        mean = true;
    }
    // a packet with a level: its peak code, its RMS code (0: none)
    void add(int s, uint8_t peak, uint8_t rms) {
        cnt[s] = static_cast<uint8_t>(std::min(cnt[s] + 1, 127));
        const double p = env_amp(std::max<uint8_t>(2, peak));
        sum[s] += p;
        if (rms) {
            const double r = env_amp(std::max<uint8_t>(2, rms));
            sq[s] += r * r;
            pw[s] = true;
        } else {
            sq[s] += p * p;
        }
    }
    bool any() const {
        for (uint8_t v : mx)
            if (v) return true;
        return false;
    }
    void row(uint8_t* o) const {   // ENV_ROW2 bytes
        std::memcpy(o, mx, 60);
        for (int s = 0; s < 60; s++) {
            o[60 + s] = static_cast<uint8_t>(cnt[s] | (cnt[s] && pw[s] ? ENV_PW : 0));
            o[120 + s] = !cnt[s] ? 0 : pw[s] ? env_code_amp(std::sqrt(sq[s] / cnt[s])) : env_code_amp(sum[s] / cnt[s]);
        }
    }
    // (a row read: a second's mean level stands for each of its packets - a peak-only second's mean of peaks also as
    // their squares' share where a column mixes it with power means: the only approximation, at the seconds the RMS
    // began to be kept)
    void read(const uint8_t* p, int n) {
        clear();
        if (!p || n <= 0) return;
        std::memcpy(mx, p, static_cast<size_t>(std::min(n, 60)));
        mean = n >= ENV_ROW2;
        if (!mean) return;
        for (int s = 0; s < 60; s++) {
            cnt[s] = p[60 + s] & 0x7F;
            pw[s] = cnt[s] && (p[60 + s] & ENV_PW);
            const double a = env_amp(p[120 + s]);
            sum[s] = cnt[s] ? cnt[s] * a : 0.0;
            sq[s] = cnt[s] ? cnt[s] * a * a : 0.0;
        }
    }
};
// a chunk's envelope cut as its packets are: [from, to) of n packets ("" when it was not kept, or not n long - a store
// an older program changed: its data cut, the envelope left as it was)
std::string env_slice(const std::string& env, int n, int from, int to) {
    if (env.size() != static_cast<size_t>(n) || from < 0 || to > n || to <= from) return std::string();
    return env.substr(static_cast<size_t>(from), static_cast<size_t>(to - from));
}
// the byte offsets of a chunk's packets (n + 1 entries: the last is the end)
std::vector<size_t> packet_offsets(const std::string& data, int n) {
    std::vector<size_t> at;
    size_t p = 0;
    for (int i = 0; i < n && p + 2 <= data.size(); i++) {
        at.push_back(p);
        p += 2 + get16(reinterpret_cast<const unsigned char*>(data.data()) + p);
    }
    at.push_back(std::min(p, data.size()));
    return at;
}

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

// ---- the hold-back: chunks wait until their positions are final, then get
// their wall times (split where the piece changes: a new run from there)
std::deque<Chunk> g_hold;   // the dsp thread's, in the order made
struct RunMap {
    uint64_t piece = 0, out = 0;
    int64_t t0 = 0, pk0 = 0;   // the out-run's first packet: wall ms, packet index in the run
    int64_t n = 0;             // the out-run's packets so far
    std::vector<Chunk> wait;   // its chunks while it is shorter than MIN_RUN_PK
};
std::map<uint64_t, RunMap> g_runmap;
std::atomic<uint64_t> g_run_seq{0};
uint64_t g_run_base = 0;

// an out-run that ended shorter than MIN_RUN_PK: not stored, counted as dropped
void drop_short(RunMap& m) {
    if (!m.wait.empty()) g_dropped_chunks.fetch_add(m.wait.size(), std::memory_order_relaxed);
    m.wait.clear();
}

void release(bool all) {
    std::vector<Chunk> out;
    {
        std::lock_guard<std::mutex> lk(ck_mu);
        while (!g_hold.empty()) {
            Chunk& c = g_hold.front();
            // (an ended run's last chunks end in the padding after its last input; its
            // input's length is summed from block sizes - it can pass the packets'
            // positions by a fraction of a sample: 1 ms of slack)
            const double last_in = std::min(c.pos + static_cast<double>(c.n) * FRAME_MS + c.lk, c.cap - 1.0);
            if (!all && !is_final(c.epoch, last_in)) break;
            const std::vector<size_t> at = packet_offsets(c.data, c.n);
            const int n = static_cast<int>(at.size()) - 1;
            int from = 0;
            const size_t out0 = out.size();
            while (from < n) {
                // (a packet whose samples are near a large loss: left out - what follows is a new run)
                const double pin = c.pos + from * FRAME_MS + c.lk;
                if (is_unsure(c.epoch, pin) || is_unsure(c.epoch, pin + FRAME_MS)) {
                    auto it = g_runmap.find(c.run);
                    if (it != g_runmap.end()) it->second.piece = UINT64_MAX;
                    from++;
                    continue;
                }
                uint64_t pid = 0;
                const double w = wall_of(c.epoch, c.pos + from * FRAME_MS + c.lk, &pid);
                // the packets on the same piece
                int to = from + 1;
                for (uint64_t p2 = 0; to < n; to++) {
                    const double pt = c.pos + to * FRAME_MS + c.lk;
                    if (is_unsure(c.epoch, pt) || is_unsure(c.epoch, pt + FRAME_MS)) break;
                    wall_of(c.epoch, pt, &p2);
                    if (p2 != pid) break;
                }
                auto it = g_runmap.find(c.run);
                const bool start = it == g_runmap.end() || it->second.piece != pid;
                if (start) {
                    if (it != g_runmap.end()) drop_short(it->second);
                    RunMap m;
                    m.piece = pid;
                    m.out = it == g_runmap.end() ? c.run : g_run_base + g_run_seq.fetch_add(1);
                    m.t0 = std::llround(w - c.lk);
                    m.pk0 = c.pk + from;
                    g_runmap[c.run] = m;
                    it = g_runmap.find(c.run);
                }
                Chunk o;
                o.vfo = c.vfo;
                o.rf = c.rf;
                o.run = it->second.out;
                o.flags = (start || ((c.flags & FLAG_RUN_START) && from == 0)) ? FLAG_RUN_START : 0;
                o.t = it->second.t0 + (c.pk + from - it->second.pk0) * FRAME_MS;
                o.n = to - from;
                o.data = c.data.substr(at[static_cast<size_t>(from)], at[static_cast<size_t>(to)] - at[static_cast<size_t>(from)]);
                o.env = env_slice(c.env, n, from, to);
                o.rms = env_slice(c.rms, n, from, to);
                RunMap& rm = it->second;
                rm.n += o.n;
                rm.wait.push_back(std::move(o));
                if (rm.n > MIN_RUN_PK) {   // (one more: the writer may leave a run start's first packet out)
                    for (auto& x : rm.wait) out.push_back(std::move(x));
                    rm.wait.clear();
                }
                from = to;
            }
            // (the run's last stored packets: the writer's stretch of it ends there)
            if (c.last && out.size() > out0) out.back().last = true;
            if (c.last) {
                auto it = g_runmap.find(c.run);
                if (it != g_runmap.end()) {
                    drop_short(it->second);
                    g_runmap.erase(it);
                }
            }
            g_hold.pop_front();
        }
    }
    for (auto& o : out) emit_chunk(std::move(o));
}

// ============================================================================
// the dsp thread: runs
// ============================================================================
struct Run {
    OpusEncoder* enc = nullptr;
    int kbps = 0;                // ("Audio quality") the bitrate its encoder was given (g_kbps when it differs: set again)
    bool wbfm = false;           // a WBFM run (its band and signal type by the bitrate - enc_apply)
    int rate = 48000;            // the encoder's input rate
    int frame = 960;             // samples of 20 ms at it
    int64_t la_ms = 0;
    int la_n = 0;                // the lookahead in samples at `rate`
    float env_tail = 0;          // (the envelope) the peak of the last frame's last la_n samples
    double env_tail_sq = 0;      // (2026-12-16) their squares summed (the RMS)
    uint64_t id = 0;
    int64_t packets = 0;         // encoded so far
    uint64_t epoch = 0;
    double p0 = 0;               // position of its first decoded sample (the first input sample's - the lookahead)
    double lk = 0;
    double in_ms = 0;            // input fed so far (ms)
    double rf = 0;
    std::vector<float> pend;     // < one frame
    Chunk cur;
    bool active() const { return enc != nullptr; }
};

void chunk_new(Run& r, int vfo) {
    r.cur = Chunk();
    r.cur.vfo = vfo;
    r.cur.rf = r.rf;
    r.cur.run = r.id;
    r.cur.epoch = r.epoch;
    r.cur.pos = r.p0 + static_cast<double>(r.packets) * FRAME_MS;
    r.cur.lk = r.lk;
    r.cur.pk = r.packets;
}

// ("Audio quality", 2026-12-18; section 7) the encoder's bitrate, and a WBFM run's band and signal type, for the
// bitrate in force - on the dsp thread, the encoder's owner: at a run's start and before the first frame encoded after
// a change (OPUS_SET_* between two packets; every packet stays self-describing - its TOC byte -, so a decoder needs
// nothing). Below WBFM_FB_KBPS exactly the settings before the setting existed: voice; WBFM capped at superwideband
// (12 kHz - the 19 kHz stereo pilot reaches the coder). A WBFM run from WBFM_FB_KBPS on: fullband (the pilot is coded
// then - inaudible, 0.4 - 1.7 % more bytes measured); from WBFM_MUSIC_KBPS on: music (measured: "Audio quality", WBFM). The signal
// type left to the coder (OPUS_AUTO) measured the same bytes as voice at this complexity: not used
void enc_apply(Run& r) {
    r.kbps = g_kbps.load(std::memory_order_relaxed);
    const int k = std::clamp(r.kbps, BRG_AUD_KBPS_MIN, BRG_AUD_KBPS_MAX);
    opus_encoder_ctl(r.enc, OPUS_SET_BITRATE(k * 1000));
    const bool music = r.wbfm && k >= WBFM_MUSIC_KBPS;
    opus_encoder_ctl(r.enc, OPUS_SET_SIGNAL(music ? OPUS_SIGNAL_MUSIC : OPUS_SIGNAL_VOICE));
    if (r.wbfm) opus_encoder_ctl(r.enc, OPUS_SET_MAX_BANDWIDTH(k >= WBFM_FB_KBPS ? OPUS_BANDWIDTH_FULLBAND : OPUS_BANDWIDTH_SUPERWIDEBAND));
}

bool run_begin(Run& r, int rate, uint64_t epoch, double p_first, double lk, double rf, int vfo, bool wbfm = false) {
    int err = 0;
    r.enc = opus_encoder_create(rate, 1, OPUS_APPLICATION_VOIP, &err);
    if (!r.enc || err != OPUS_OK) {
        r.enc = nullptr;
        return false;
    }
    r.wbfm = wbfm;
    enc_apply(r);
    opus_encoder_ctl(r.enc, OPUS_SET_COMPLEXITY(OPUS_COMPLEXITY));
    opus_int32 la = 0;
    opus_encoder_ctl(r.enc, OPUS_GET_LOOKAHEAD(&la));
    r.rate = rate;
    r.frame = rate / 50;
    r.la_ms = std::llround(la * 1000.0 / rate);
    r.la_n = static_cast<int>(la);
    r.env_tail = 0;
    r.env_tail_sq = 0;
    // (the decoder's output lags the input by the lookahead: the stamps are the
    // decoded audio's, so sample k of a decoded run is at p0 + k / 48 ms)
    r.epoch = epoch;
    r.p0 = p_first - static_cast<double>(r.la_ms);
    r.lk = lk + static_cast<double>(r.la_ms);
    r.in_ms = 0;
    r.id = g_run_base + g_run_seq.fetch_add(1);
    r.packets = 0;
    r.rf = rf;
    r.pend.clear();
    chunk_new(r, vfo);
    r.cur.flags = FLAG_RUN_START;
    return true;
}

void run_frame(Run& r, const float* f) {
    if (r.kbps != g_kbps.load(std::memory_order_relaxed)) enc_apply(r);   // ("Audio quality" changed: from this packet on)
    // (the largest packet Opus makes is 1275 bytes (RFC 6716 3.2.1) - at any bitrate; a chunk's packet length is 16 bits)
    unsigned char out[1500];
    const int len = opus_encode_float(r.enc, f, r.frame, out, sizeof out);
    if (len <= 0) {
        // (never seen: a frame of silence keeps the count - a packet of 1 byte is not valid, so one encoded from zeros)
        static int64_t logged = 0;
        if (steady_ms() - logged > 60000) {
            logged = steady_ms();
            std::cerr << "Bearing audio: Opus encode failed (" << len << ")" << std::endl;
        }
        return;
    }
    put16(r.cur.data, static_cast<uint16_t>(len));
    r.cur.data.append(reinterpret_cast<const char*>(out), static_cast<size_t>(len));
    // (the envelope: the peak of what this packet decodes to - the decoder's output lags the input by the lookahead, so
    // packet i holds the last `la` samples of input frame i - 1 and the first frame - la of frame i; kept only while
    // every packet of the chunk has its code). (2026-12-16) Its RMS from the same samples in the same loops: the squares
    // summed beside the peak, over the frame's length - the packet decodes to `frame` samples (the run's first packet:
    // its lookahead's samples silence) - as a code on the same scale; kept as the peaks are
    {
        const int la = std::clamp(r.la_n, 0, r.frame);
        float head = 0, tail = 0;
        double hsq = 0, tsq = 0;
        for (int i = 0; i < r.frame - la; i++) {
            head = std::max(head, std::fabs(f[i]));
            hsq += static_cast<double>(f[i]) * f[i];
        }
        for (int i = r.frame - la; i < r.frame; i++) {
            tail = std::max(tail, std::fabs(f[i]));
            tsq += static_cast<double>(f[i]) * f[i];
        }
        if (r.cur.env.size() == static_cast<size_t>(r.cur.n)) r.cur.env.push_back(static_cast<char>(env_code(std::max(r.env_tail, head))));
        if (r.cur.rms.size() == static_cast<size_t>(r.cur.n))
            r.cur.rms.push_back(static_cast<char>(env_code(static_cast<float>(std::sqrt((r.env_tail_sq + hsq) / std::max(1, r.frame))))));
        r.env_tail = tail;
        r.env_tail_sq = tsq;
    }
    r.cur.n++;
    r.packets++;
    if (r.cur.n >= CHUNK_PACKETS) {
        Chunk c = std::move(r.cur);
        chunk_new(r, c.vfo);
        g_hold.push_back(std::move(c));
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
    const double in_end = r.p0 + static_cast<double>(r.la_ms) + r.in_ms;
    for (auto& c : g_hold)
        if (c.run == r.id) c.cap = in_end;
    if (r.cur.n > 0) {
        r.cur.last = true;
        r.cur.cap = in_end;
        g_hold.push_back(std::move(r.cur));
    } else {
        auto it = std::find_if(g_hold.rbegin(), g_hold.rend(), [&](const Chunk& c) { return c.run == r.id; });
        if (it != g_hold.rend()) it->last = true;
        else {   // (its last chunk already released: no more of it)
            auto m = g_runmap.find(r.id);
            if (m != g_runmap.end()) {
                drop_short(m->second);
                g_runmap.erase(m);
            }
        }
    }
    r.cur = Chunk();
    opus_encoder_destroy(r.enc);
    r.enc = nullptr;
}

struct Blk {
    std::vector<cf> x;
    double pos = 0;
    float rate = 0;
};
struct VBlk {
    std::vector<float> v;
    uint64_t epoch = 0;
    double end = 0;              // the stream's position when it came (its last sample's, at the latest)
    double rf = 0;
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
    float rate = 0;
    DemodulatorMode mode = DemodulatorMode::NBFM;
    double open_until = 0;       // position the hang ends at
    uint64_t last_epoch = 0;
    int64_t last_steady = 0;     // steady ms of its last block
    Run run;
    bool run_voice = false;      // the run is a decoder's voice (8 kHz)
    std::vector<float> a48;
    // digital voice: held VOICE_HOLD_MS (its blocks' times are known from what comes after them)
    std::deque<VBlk> vq;
    double v_count = 0;          // voice fed to the run (ms, silence included)
};
constexpr double VOICE_HOLD_MS = 1000;
int64_t g_voice_until = 0;   // (the dsp thread's) steady ms until which voice may come: a tap on, a block seen + 10 s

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

void voice_release(Vfo& v, bool all);

void on_iq(Vfo& v, In& in) {
    // lost samples (the VFO's packets jumped: lost, or it was not recorded
    // meanwhile), a new epoch: the run ends; a new one starts with this block
    // if the squelch is open. (A retune does not end it: the pairing follows
    // the bearing rows per moment, and the demodulator goes on.)
    const bool gap = v.last_seq && (in.seq != v.last_seq + 1 || in.epoch != v.last_epoch);
    v.last_seq = in.seq;
    v.last_epoch = in.epoch;
    const bool moved = in.mode != v.mode || std::fabs(in.rate - v.rate) > 0.5f;
    if (gap || moved || in.dig) {
        if (v.run.active() && !v.run_voice) end_run(v);
        clear_ring(v);
    }
    v.mode = in.mode;
    v.rate = in.rate;
    // demod Digital: the decoder's voice is the audio (feed_voice); a mode without audio records none
    if (in.dig || in.mode == DemodulatorMode::DIGITAL || !(in.rate > 0)) return;
    if (v.run.active() && v.run_voice) {   // (the VFO left Digital)
        voice_release(v, true);
        end_run(v);
    }
    const double dur = in.x.size() * 1000.0 / in.rate;
    const bool open = !in.sq_on || in.sq_open;
    if (open) v.open_until = in.pos + dur + HANG_MS;
    if (v.run.active()) {
        if (in.pos > v.open_until) {
            end_run(v);   // the hang is over
        } else {
            v.run.rf = in.rf;
            demod_into_run(v, std::move(in.x), in.rate, in.mode);
            return;
        }
    }
    if (open && !v.run.active()) {
        // the pre-roll: the ring's blocks from PREROLL_MS before this one (contiguous - a gap cleared it)
        while (!v.ring.empty() && v.ring.front().pos + v.ring.front().x.size() * 1000.0 / v.ring.front().rate <= in.pos - PREROLL_MS) {
            v.ring_ms -= v.ring.front().x.size() * 1000.0 / v.ring.front().rate;
            v.ring.pop_front();
        }
        const double p_first = v.ring.empty() ? in.pos : v.ring.front().pos;
        // WBFM: the 19 kHz stereo pilot reaches the encoder (the live demodulator's resampler passes
        // it, -24 dB under the audio) and at 16 kbit/s Opus codes fullband: capped at superwideband
        // (12 kHz; it keeps nothing above ~12 kHz at this rate anyway - section 7); from WBFM_FB_KBPS
        // on fullband (enc_apply - "Audio quality"). A run keeps its mode
        if (!run_begin(v.run, 48000, in.epoch, p_first, 0.0, in.rf, v.vfo, in.mode == DemodulatorMode::WBFM)) return;
        v.run_voice = false;
        for (auto& b : v.ring) demod_into_run(v, std::move(b.x), b.rate, in.mode);
        clear_ring(v);
        demod_into_run(v, std::move(in.x), in.rate, in.mode);
        return;
    }
    // closed: into the ring (PREROLL_MS + one block)
    Blk b;
    b.pos = in.pos;
    b.rate = in.rate;
    v.ring_ms += dur;
    b.x = std::move(in.x);
    v.ring.push_back(std::move(b));
    while (v.ring.size() > 1 && v.ring_ms - v.ring.front().x.size() * 1000.0 / v.ring.front().rate >= PREROLL_MS) {
        v.ring_ms -= v.ring.front().x.size() * 1000.0 / v.ring.front().rate;
        v.ring.pop_front();
    }
}

// A decoder's voice: a block came when the stream had reached `end`; it can
// come late (the decoder works in bursts), never early. Held VOICE_HOLD_MS: a
// block's start is the earliest its own and the later blocks' arrivals allow
// (each later block's arrival less the voice between) - so lateness that the
// next blocks take back inserts nothing, and silence goes in only for a gap
// that the later blocks confirm.
void voice_release(Vfo& v, bool all) {
    while (!v.vq.empty()) {
        const VBlk& f = v.vq.front();
        if (!all && v.vq.back().epoch == f.epoch && v.vq.back().end - f.end < VOICE_HOLD_MS) break;
        // the front's start: min over k of (end_k - its voice - the voice between the front and it)
        double s = 1e300, between = 0;
        for (const auto& b : v.vq) {
            if (b.epoch != f.epoch) break;
            const double d = b.v.size() / 8.0;
            s = std::min(s, b.end - d - between);
            between += d;
        }
        // (a decoder that stalled longer than VOICE_BACK_MS: its backlog is placed
        // later than it was - `final` can rely on no voice going further back)
        s = std::max(s, f.end - VOICE_BACK_MS);
        if (v.run.active() && (!v.run_voice || v.run.epoch != f.epoch)) end_run(v);
        if (v.run.active()) {
            const double e = v.run.p0 + static_cast<double>(v.run.la_ms) + v.v_count;   // where the next sample is on the run's count
            const double gap = s - e;
            if (gap > HANG_MS || gap < -DRIFT_MS) {
                end_run(v);
            } else if (gap > 2 * FRAME_MS) {
                std::vector<float> z(static_cast<size_t>(gap * 8), 0.0f);
                run_pcm(v.run, z.data(), z.size());
                v.v_count += z.size() / 8.0;
            }
        }
        if (!v.run.active()) {
            if (!run_begin(v.run, 8000, f.epoch, s, 0.0, f.rf, v.vfo)) {
                v.vq.pop_front();
                continue;
            }
            v.run_voice = true;
            v.v_count = 0;
        }
        v.run.rf = f.rf;
        run_pcm(v.run, f.v.data(), f.v.size());
        v.v_count += f.v.size() / 8.0;
        v.vq.pop_front();
    }
}

void on_voice(Vfo& v, In& in) {
    if (v.run.active() && !v.run_voice) {
        end_run(v);
        clear_ring(v);
    }
    g_voice_until = steady_ms() + 10000;   // (`final`: more of it may come)
    VBlk b;
    b.v = std::move(in.v);
    b.epoch = in.epoch;
    b.end = in.pos;
    b.rf = in.rf;
    v.vq.push_back(std::move(b));
    v.open_until = in.pos + HANG_MS + VOICE_HOLD_MS;
    v.last_epoch = in.epoch;
    voice_release(v, false);
}

std::map<int, Vfo> g_vfos;   // the dsp thread's
std::thread dsp_thr, store_thr, read_thr;

constexpr int64_t ARMED_MS = 2000;   // a VFO fed within this long is armed: its audio is recorded when its squelch opens
void publish_rec() {
    // (the dsp thread only: the status lock is taken when a set changed)
    static std::vector<int> last, last_armed;
    std::vector<int> now, armed;
    const int64_t ts = steady_ms();
    for (auto& [id, v] : g_vfos) {
        if (v.run.active() || !v.vq.empty()) now.push_back(id);
        if (ts - v.last_steady <= ARMED_MS) armed.push_back(id);
    }
    if (now == last && armed == last_armed) return;
    last = now;
    last_armed = armed;
    std::set<int> rec(now.begin(), now.end()), arm(armed.begin(), armed.end());
    std::lock_guard<std::mutex> lk(s_mu);
    if (rec != g_st.rec || arm != g_st.armed) {
        g_st.rec = std::move(rec);
        g_st.armed = std::move(arm);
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
        if (want) g_voice_until = steady_ms() + 10000;   // (before the tap: `final` allows for its voice)
        if (dd->brg_tap() != want) dd->set_brg_tap(want);
    }
#ifdef BAUD_TEST
    if (test::voice_rf > 0) g_voice_until = steady_ms() + 10000;
#endif
}

constexpr int64_t DSP_WAKE_MS = 20;   // the dsp thread takes its input in batches this often (one packet of audio)

// `final` (section 7): the earliest wall ms that audio the dsp thread has not
// released yet can be stamped with - what it holds (held chunks, the runs'
// chunks being filled, the pre-roll rings, held voice), what waits in in_q, and
// what is still to come (the next packet's blocks: the clock's newest position
// less a packet and the largest decimator delay; voice VOICE_BACK_MS before
// it). Handed to the writer with the chunks released before it (st_mu): every
// chunk released after it starts at or after it
double g_dsp_floor = -1e300;          // st_mu
std::atomic<int64_t> g_wpos{-1};         // (recordings, round 4) the newest chunk id written (-1: no store open) - a mark keeps it
std::atomic<int64_t> g_final{0};        // `final`: the store is complete up to this wall ms (0: nothing yet)
void publish_floor() {
    struct P {
        uint64_t e;
        double pos, sub;
    };
    std::vector<P> ps;
    for (const auto& c : g_hold) {
        ps.push_back({c.epoch, c.pos + c.lk, c.lk});
        // (and its end: where a correction moved the anchor back inside it, the packets after it
        // are stamped by the newer, earlier anchor - their least stamp is the chunk's start on it)
        const double pe = std::min(c.pos + static_cast<double>(c.n) * FRAME_MS + c.lk, c.cap - 1.0);
        ps.push_back({c.epoch, pe, pe - c.pos});
    }
    double f = 1e300;
    for (const auto& [id, m] : g_runmap)   // (a short run's chunks: released, waiting for the run to reach MIN_RUN_PK)
        if (!m.wait.empty()) f = std::min(f, static_cast<double>(m.wait.front().t));
    for (const auto& [id, v] : g_vfos) {
        if (v.run.active()) ps.push_back({v.run.epoch, v.run.cur.pos + v.run.cur.lk, v.run.cur.lk});
        if (!v.ring.empty()) ps.push_back({v.last_epoch, v.ring.front().pos, 0});
        for (const auto& b : v.vq) ps.push_back({b.epoch, b.end - VOICE_BACK_MS, 0});
    }
    const bool voice = steady_ms() < g_voice_until;
    {
        std::lock_guard<std::mutex> lk(in_mu);
        for (const auto& in : in_q) {
            if (in.vfo < 0) continue;   // (a tick: what is to come covers it)
            ps.push_back({in.epoch, in.voice ? in.pos - VOICE_BACK_MS : in.pos, 0});
        }
        // (in_mu -> ck_mu: nothing takes in_mu while holding ck_mu)
        std::lock_guard<std::mutex> lk2(ck_mu);
        const Clock& c = g_ck;
        for (const auto& p : ps) f = std::min(f, earliest_wall(p.e, p.pos) - p.sub);
        if (c.init) {
            const double back = std::max(c.last_dur + g_delay_max.load(), voice ? VOICE_BACK_MS : 0.0);
            f = std::min(f, earliest_wall(c.epoch, c.next - back));
        } else {
            f = std::min(f, static_cast<double>(wall_ms()) - 100 - g_delay_max.load() - EARLY_START_MS);   // (no packet yet: the first one's, if it started late)
        }
    }
    std::lock_guard<std::mutex> lk(st_mu);
    g_dsp_floor = f - FINAL_MARGIN_MS;
}

// the dsp thread, every pass: an overload (the input queue dropping blocks) begins or ends - one
// log line each, and the status (its err) goes out at once
void note_overload(int64_t ts) {
    static bool over = false;
    const int64_t at = g_over_ms.load(std::memory_order_relaxed);
    const bool now = at && ts - at < OVER_SHOW_MS;
    if (now == over) return;
    over = now;
    if (now)
        std::cerr << "Bearing audio: the audio thread cannot keep up - audio is dropped (D" << g_over_vfo.load() << " first)" << std::endl;
    else
        std::cout << "Bearing audio: the audio thread keeps up again" << std::endl;
    std::lock_guard<std::mutex> lk(s_mu);
    st_changed();
}

void dsp_main() {
    name_thread("baud-dsp");
    int64_t last_tick = 0;
    double latest = -1e300;         // the stream position the newest block / tick reached
    uint64_t latest_epoch = 0;
    int64_t last_in = steady_ms();  // when a block came last
    for (;;) {
        std::deque<In> q;
        bool stop;
        {
            std::unique_lock<std::mutex> lk(in_mu);
            in_cv.wait_for(lk, std::chrono::milliseconds(DSP_WAKE_MS), [] { return g_stop.load(); });
            q.swap(in_q);
            in_bytes.clear();
            in_total = 0;
            stop = g_stop.load();
        }
        const int64_t ts = steady_ms();
        for (auto& in : q) {
            if (in.vfo < 0) {   // a tick
                if (in.epoch != latest_epoch || in.pos > latest) latest = in.pos;
                latest_epoch = in.epoch;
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
            const bool idle = dead || stop || (latest > -1e299 && (latest_epoch != v.last_epoch || latest > v.open_until + STALL_MS));
            if (idle) {
                voice_release(v, true);
                if (v.run.active()) end_run(v);
            }
            if (dead) clear_ring(v);
            // (TL3-ROWS round 3, 2026-12-18) a VFO whose blocks stopped - removed, or no longer recorded - keeps its
            // pre-roll ring, and the ring's first block holds `final` (publish_floor) until the entry goes 60 s later:
            // every lane's audio past it was "not known yet" for a minute after a decimator was closed. A block after
            // such a stop comes after a gap (its sequence jumped: on_iq clears the ring), so the ring can never be its
            // pre-roll: let go once the stream is RING_STALE_MS past its end
            else if (!v.ring.empty() && latest > -1e299 &&
                     (latest_epoch != v.last_epoch || latest > v.ring.back().pos + v.ring.back().x.size() * 1000.0 / v.ring.back().rate + RING_STALE_MS))
                clear_ring(v);
            if (ts - v.last_steady > 60000 && !v.run.active() && v.vq.empty()) it = g_vfos.erase(it);
            else ++it;
        }
        if (dead || stop) {
            // (nothing comes after the newest packets: they are final as they are)
            std::lock_guard<std::mutex> lk(ck_mu);
            finalize(g_ck, true);
        }
        release(stop || dead);   // (no packet for STALL_IDLE_MS: every run ended, everything final)
        if (ts - last_tick >= 1000 || stop) {
            last_tick = ts;
            if (!stop) sync_voice_taps();
        }
        publish_rec();
        publish_floor();
        note_overload(steady_ms());
        if (stop) break;
    }
    g_vfos.clear();
    publish_rec();
    for (const auto& dec : decimator_manager.getAllDecimators())
        if (dec)
            if (auto dd = dec->getDigital()) dd->set_brg_tap(false);
}

// ============================================================================
// the store
// ============================================================================
// (the envelope) a minute m of a track from its chunks: out->mx[s] = the largest code of the packets starting in its
// second s (0 none; 1 a chunk without its envelope); (2026-12-16) out->cnt / sum / sq / pw: its packets with a level,
// their mean level's sums (EnvMin::add). q: ENV_MINUTE_SQL. false: not read (a read error)
constexpr const char* ENV_MINUTE_SQL = "SELECT t, n, env, rms FROM chunks WHERE track=? AND t>? AND t<?";
bool env_minute(sqlite3_stmt* q, int64_t track, int64_t m, EnvMin* em) {
    em->clear();
    uint8_t* out = em->mx;
    const int64_t m0 = m * ENV_MIN_MS;
    sqlite3_reset(q);
    sqlite3_bind_int64(q, 1, track);
    sqlite3_bind_int64(q, 2, m0 - FRAME_MS * CHUNK_PACKETS);
    sqlite3_bind_int64(q, 3, m0 + ENV_MIN_MS);
    int rc;
    while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
        const int64_t t = sqlite3_column_int64(q, 0);
        const int n = sqlite3_column_int(q, 1);
        const void* e = sqlite3_column_blob(q, 2);
        const bool kept = e && sqlite3_column_bytes(q, 2) == n;
        const auto* ev = static_cast<const uint8_t*>(e);
        const void* r = sqlite3_column_blob(q, 3);
        const auto* rv = kept && r && sqlite3_column_bytes(q, 3) == n ? static_cast<const uint8_t*>(r) : nullptr;
        for (int i = 0; i < n && i < CHUNK_PACKETS; i++) {
            const int64_t p = t + static_cast<int64_t>(i) * FRAME_MS - m0;
            if (p < 0 || p >= ENV_MIN_MS) continue;
            uint8_t& o = out[p / 1000];
            o = std::max<uint8_t>(o, kept ? std::max<uint8_t>(2, ev[i]) : 1);
            if (kept) em->add(static_cast<int>(p / 1000), ev[i], rv ? std::max<uint8_t>(2, rv[i]) : 0);
        }
    }
    sqlite3_reset(q);
    return rc == SQLITE_DONE;
}

bool valid_store_id(const std::string& s) {
    return s.size() >= 8 && s.size() <= 64 && s.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

struct Stmt {
    sqlite3_stmt* s = nullptr;
    ~Stmt() {
        if (s) sqlite3_finalize(s);
    }
};

// (the envelope) its tables and the triggers on chunks that mark a minute dirty (Store::env_schema; Pack's copy too)
constexpr const char* ENV_TABLES =
    "CREATE TABLE IF NOT EXISTS env_min(track INTEGER NOT NULL, m INTEGER NOT NULL, lv BLOB NOT NULL, PRIMARY KEY(track, m)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS env_dirty(track INTEGER NOT NULL, m INTEGER NOT NULL, PRIMARY KEY(track, m)) WITHOUT ROWID;"
    "CREATE INDEX IF NOT EXISTS env_dirty_m ON env_dirty(m);";
constexpr const char* ENV_TRIGGERS =
    "CREATE TRIGGER IF NOT EXISTS env_ins AFTER INSERT ON chunks BEGIN"
    " INSERT OR IGNORE INTO env_dirty(track, m) VALUES(NEW.track, NEW.t / 60000), (NEW.track, (NEW.t_end - 1) / 60000); END;"
    "CREATE TRIGGER IF NOT EXISTS env_del AFTER DELETE ON chunks BEGIN"
    " INSERT OR IGNORE INTO env_dirty(track, m) VALUES(OLD.track, OLD.t / 60000), (OLD.track, (OLD.t_end - 1) / 60000); END;"
    "CREATE TRIGGER IF NOT EXISTS env_upd AFTER UPDATE ON chunks BEGIN"
    " INSERT OR IGNORE INTO env_dirty(track, m) VALUES(OLD.track, OLD.t / 60000), (OLD.track, (OLD.t_end - 1) / 60000),"
    " (NEW.track, NEW.t / 60000), (NEW.track, (NEW.t_end - 1) / 60000); END;";

// (W9-PACK) the store's checkpoints since the start (Store::on_wal): how many, their ms, the longest
std::atomic<int64_t> g_ckpt_n{0}, g_ckpt_ms{0}, g_ckpt_max{0};

struct Store {
    sqlite3* db = nullptr;
    sqlite3_stmt *ins = nullptr, *overlap = nullptr, *del_id = nullptr, *pred = nullptr, *succ = nullptr, *upd = nullptr, *seg_prev = nullptr;
    // (the envelope: the dirty minutes, a minute's chunks, its row written / removed, the minute done)
    sqlite3_stmt *env_q = nullptr, *env_ch = nullptr, *env_put = nullptr, *env_rm = nullptr, *env_done = nullptr;
    // (2026-12-16, format 2: a track's minutes below a cursor, newest first - the format-1 ones made again -, the cursors
    // kept, is a minute dirty)
    sqlite3_stmt *env_upq = nullptr, *env_upd = nullptr, *env_isd = nullptr;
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
    // (W9-PACK) the WAL checkpointed (and synced) at WAL_CHECKPOINT_BYTES whatever the page size - SQLite counts pages
    // (1000 by default: 4 MB of 4096-byte pages, as before). Done by this WAL hook as SQLite's own does it (PASSIVE,
    // in the committing thread, once the WAL has that many frames) - timed: the log's line at the end (stop()), and
    // one for a checkpoint of a second or more (a slow disk; one a minute at most)
    static int on_wal(void* p, sqlite3* d, const char* name, int frames) {
        if (frames < static_cast<int>(reinterpret_cast<intptr_t>(p))) return SQLITE_OK;
        const int64_t s0 = steady_ms();
        sqlite3_wal_checkpoint_v2(d, name, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
        const int64_t t = steady_ms() - s0;
        g_ckpt_n.fetch_add(1);
        g_ckpt_ms.fetch_add(t);
        if (t > g_ckpt_max.load()) g_ckpt_max.store(t);   // (the writer's connection only: one thread)
        static int64_t said = 0;
        static bool once = false;
        if (t >= 1000 && (!once || s0 - said >= 60000)) {
            said = s0;
            once = true;
            std::cout << "Bearing audio: a checkpoint of the store took " << t << " ms (the disk is slow)" << std::endl;
        }
        return SQLITE_OK;
    }
    static void wal_bytes(sqlite3* d) {
        // (a test hook: KRAKEN_BAUD_TEST_CKPT_KB, the checkpoint's size in kB - to measure other sizes)
        static const int64_t bytes = [] {
            const char* e = std::getenv("KRAKEN_BAUD_TEST_CKPT_KB");
            const long long v = e ? std::atoll(e) : 0;
            return v > 0 ? static_cast<int64_t>(v) * 1000 : WAL_CHECKPOINT_BYTES;
        }();
        const int64_t ps = scalar(d, "PRAGMA page_size");
        if (ps > 0) sqlite3_wal_hook(d, on_wal, reinterpret_cast<void*>(static_cast<intptr_t>(std::max<int64_t>(1, bytes / ps))));
    }
    static std::string col_blob(sqlite3_stmt* s, int i) {
        const void* d = sqlite3_column_blob(s, i);
        const int n = sqlite3_column_bytes(s, i);
        return d && n > 0 ? std::string(static_cast<const char*>(d), static_cast<size_t>(n)) : std::string();
    }
    static void bind_env(sqlite3_stmt* s, int i, const std::string& e) {
        if (e.empty()) sqlite3_bind_null(s, i);
        else sqlite3_bind_blob(s, i, e.data(), static_cast<int>(e.size()), SQLITE_TRANSIENT);
    }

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

    // (the envelope, 2026-12-15) the chunks' `env` column, the coarse level env_min (a row a minute of a track: a code a
    // second - 0 none, 1 recorded with no level, 2..255 the peak) and env_dirty (the minutes whose env_min row may not be
    // what their chunks say). The triggers mark a minute dirty at EVERY change of chunks - this program's, and an older
    // one's that knows nothing of the envelope (its chunks have no `env`: "level not kept") - so env_min is a cache that
    // can never be trusted wrongly; the writer works the dirty minutes off (env_pass), a reader computes the few left
    // from the chunks themselves. A store from before: every minute of its chunks marked dirty once (in the open's
    // transaction). The format stays 1: an older program reads and writes this file as before
    // (2026-12-15, the review) env_dirty_m: the writer's pass takes the newest ended minutes through it - without it
    // every pass scanned and sorted the whole backlog. A store whose tables an earlier build of the envelope made gets
    // it here (one sort of its backlog, once); a program that knows nothing of it keeps it up like any index
    bool env_index() {
        if (scalar(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='env_dirty_m'") > 0) return true;
        const int64_t t0 = steady_ms();
        if (!exec("CREATE INDEX IF NOT EXISTS env_dirty_m ON env_dirty(m)")) return false;
        std::cout << "Bearing audio: the envelope's dirty minutes indexed by time (" << steady_ms() - t0 << " ms)" << std::endl;
        return true;
    }
    bool env_schema() {
        bool has_env = false, has_rms = false;
        {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db, "PRAGMA table_info(chunks)", -1, &st, nullptr) != SQLITE_OK) return false;
            while (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char* c = sqlite3_column_text(st, 1);
                if (c && std::strcmp(reinterpret_cast<const char*>(c), "env") == 0) has_env = true;
                if (c && std::strcmp(reinterpret_cast<const char*>(c), "rms") == 0) has_rms = true;
            }
            sqlite3_finalize(st);
        }
        // (2026-12-16) the packets' RMS (chunks.rms, beside env): a nullable column added in place - no rewrite; the
        // chunks before it have none (their mean level is their peaks'). An older build reads and writes the file as
        // before: its chunks get none, a chunk it cuts keeps a column of the old length (not kept: env_slice)
        if (!has_rms && !exec("ALTER TABLE chunks ADD COLUMN rms BLOB")) return false;
        // (2026-12-16, the mean: format 2 of env_min's rows - EnvMin; meta env 2) a store whose rows are format 1 (meta
        // env 1: the build before, or an older build that opened this one since - it sets 1 again and makes its rows
        // anew) keeps them: their largest codes stay right. The writer makes them again in bounded passes
        // (env_up_pass), newest first, track by track from a cursor kept in meta `env_up`, while recording goes on;
        // nothing is marked up front. Meanwhile a row of 60 bytes answers its largest codes as before and its means are
        // made from the chunks by the reader (ENV_LIVE_MAX) or "--"
        const std::string ver = has_env ? text(db, "SELECT value FROM meta WHERE key='env'") : std::string();
        if (has_env && ver == "2") return env_index();
        if (has_env && ver == "1") return env_index() && env_upgrade();
        const std::string trig = std::string(ENV_TABLES) + ENV_TRIGGERS +
                                 "INSERT OR IGNORE INTO env_dirty(track, m) SELECT track, t / 60000 FROM chunks;"
                                 "INSERT OR IGNORE INTO env_dirty(track, m) SELECT track, (t_end - 1) / 60000 FROM chunks;"
                                 "INSERT OR REPLACE INTO meta(key, value) VALUES('env', '2');";
        if (!exec("BEGIN IMMEDIATE")) return false;
        const int64_t t0 = steady_ms();
        bool ok = has_env || exec("ALTER TABLE chunks ADD COLUMN env BLOB");
        ok = ok && exec(trig.c_str()) && exec("COMMIT");
        if (!ok) {
            exec("ROLLBACK");
            return false;
        }
        const int64_t n = scalar(db, "SELECT COUNT(*) FROM env_dirty");
        std::cout << "Bearing audio: the envelope's tables made (" << n << " minutes of audio recorded before it to index, "
                  << steady_ms() - t0 << " ms)" << std::endl;
        return true;
    }
    // format 1 -> 2: a cursor per track of env_min (the tracks found one index step each - nothing scanned, nothing
    // marked) into meta `env_up` ("<track>:<m bound>,..."; the writer's env_up_pass moves them), meta env 2
    bool env_upgrade() {
        const int64_t t0 = steady_ms();
        std::string cur;
        int64_t n = 0;
        {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT MIN(track) FROM env_min WHERE track > ?", -1, &q, nullptr) != SQLITE_OK) return false;
            int64_t tr = INT64_MIN;
            for (;;) {
                sqlite3_reset(q);
                sqlite3_bind_int64(q, 1, tr);
                if (sqlite3_step(q) != SQLITE_ROW || sqlite3_column_type(q, 0) == SQLITE_NULL) break;
                tr = sqlite3_column_int64(q, 0);
                cur += (n++ ? "," : "") + std::to_string(tr) + ":" + std::to_string(INT64_MAX);
            }
            sqlite3_finalize(q);
        }
        sqlite3_stmt* w = nullptr;
        bool ok = exec("BEGIN IMMEDIATE") && sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(key, value) VALUES('env_up', ?)", -1, &w, nullptr) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_text(w, 1, cur.c_str(), -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(w) == SQLITE_DONE;
        }
        if (w) sqlite3_finalize(w);
        ok = ok && exec("INSERT OR REPLACE INTO meta(key, value) VALUES('env', '2')") && exec("COMMIT");
        if (!ok) {
            exec("ROLLBACK");
            return false;
        }
        std::cout << "Bearing audio: the envelope's minutes of " << n << " tracks to make again with their mean level (" << steady_ms() - t0
                  << " ms)" << std::endl;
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
                why = std::string(DB_FILE) + " is from a newer kraken_doa: move it away to record audio";
                return false;
            }
            if (!theirs.empty() && theirs != store && !set_aside(theirs)) {
                why = std::string(DB_FILE) + " belongs to another bearing store and cannot be set aside";
                return false;
            }
        }
        if (sqlite3_open(DB_FILE, &db) != SQLITE_OK) {
            why = std::string("cannot open ") + DB_FILE + ": " + (db ? sqlite3_errmsg(db) : "?");
            if (db) sqlite3_close(db);
            db = nullptr;
            return false;
        }
        sqlite3_busy_timeout(db, 2000);
        // WAL + synchronous NORMAL, as the bearing store: no fsync per commit (SD cards), only at the
        // WAL's checkpoints. A crash of the process loses nothing committed; a power cut can lose the
        // last commits (the WAL not yet synced), never the file's consistency (section 7)
        // (W9-PACK) page_size only acts on a new file (an older store keeps its pages until Pack copies it)
        const char* schema =
            "PRAGMA page_size=512;"
            "PRAGMA auto_vacuum=INCREMENTAL;"
            "PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=NORMAL;"
            "PRAGMA secure_delete=FAST;"   // (deleted pages not written over with zeros: SD cards)
            "PRAGMA journal_size_limit=4194304;"
            "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);"
            "CREATE TABLE IF NOT EXISTS chunks(id INTEGER PRIMARY KEY, track INTEGER NOT NULL, t INTEGER NOT NULL, t_end INTEGER NOT NULL,"
            " run INTEGER NOT NULL, flags INTEGER NOT NULL, n INTEGER NOT NULL, hz INTEGER, data BLOB NOT NULL);"
            "CREATE INDEX IF NOT EXISTS chunks_track ON chunks(track, t, t_end, run);"
            "CREATE INDEX IF NOT EXISTS chunks_t ON chunks(t);";
        char* e = nullptr;
        if (sqlite3_exec(db, schema, nullptr, nullptr, &e) != SQLITE_OK) {
            why = std::string("cannot open ") + DB_FILE + ": " + (e ? e : sqlite3_errmsg(db));
            sqlite3_free(e);
            close();
            return false;
        }
        static_assert(PAGE_SIZE == 512, "the schema's page_size");
        wal_bytes(db);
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
        if (!env_schema()) {
            why = std::string("cannot open ") + DB_FILE + " (its envelope): " + sqlite3_errmsg(db);
            close();
            return false;
        }
        const bool p = sqlite3_prepare_v2(db, "INSERT INTO chunks(track, t, t_end, run, flags, n, hz, data, env, rms) VALUES(?,?,?,?,?,?,?,?,?,?)", -1, &ins, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT id, t, run, flags, n, data, hz, env, rms FROM chunks WHERE track=? AND t>? AND t<? AND t_end>?", -1, &overlap, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "DELETE FROM chunks WHERE id=?", -1, &del_id, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT t_end, run FROM chunks WHERE track=? AND t<? ORDER BY t DESC LIMIT 1", -1, &pred, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT id, t, run, flags, n, data, env, rms FROM chunks WHERE track=? AND t>=? ORDER BY t LIMIT 1", -1, &succ, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "UPDATE chunks SET t=?, flags=?, n=?, data=?, env=?, rms=? WHERE id=?", -1, &upd, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT id, t, flags, n FROM chunks WHERE track=? AND t_end=? AND run=? LIMIT 1", -1, &seg_prev, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT track, m FROM env_dirty WHERE m < ? ORDER BY m DESC LIMIT ?", -1, &env_q, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, ENV_MINUTE_SQL, -1, &env_ch, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO env_min(track, m, lv) VALUES(?,?,?)", -1, &env_put, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "DELETE FROM env_min WHERE track=? AND m=?", -1, &env_rm, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "DELETE FROM env_dirty WHERE track=? AND m=?", -1, &env_done, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT m, length(lv) FROM env_min WHERE track=? AND m<? ORDER BY m DESC LIMIT ?", -1, &env_upq, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(key, value) VALUES('env_up', ?)", -1, &env_upd, nullptr) == SQLITE_OK &&
                       sqlite3_prepare_v2(db, "SELECT 1 FROM env_dirty WHERE track=? AND m=?", -1, &env_isd, nullptr) == SQLITE_OK;
        if (!p) {
            why = std::string("cannot prepare ") + DB_FILE + ": " + sqlite3_errmsg(db);
            close();
            return false;
        }
        return true;
    }
    void close() {
        for (auto** s : {&ins, &overlap, &del_id, &pred, &succ, &upd, &seg_prev, &env_q, &env_ch, &env_put, &env_rm, &env_done, &env_upq, &env_upd, &env_isd})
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

    // (env, rms: the chunk's envelope - its first code goes with the packet; one of another length is not kept)
    static bool drop_first_packet(int64_t* t, int* n, std::string* data, std::string* env, std::string* rms) {
        if (*n <= 1 || data->size() < 2) return false;
        const size_t len = get16(reinterpret_cast<const unsigned char*>(data->data()));
        if (2 + len > data->size()) return false;
        data->erase(0, 2 + len);
        *env = env_slice(*env, *n, 1, *n);
        *rms = env_slice(*rms, *n, 1, *n);
        *t += FRAME_MS;
        (*n)--;
        return true;
    }

    // the older run's part before newer audio cut it (its head: complete - nothing of
    // that run can follow it now): shorter than MIN_RUN_PK in all, it goes (counted)
    bool drop_short_head(int64_t track, int64_t id, int64_t t, int n, int64_t run, int flags) {
        std::vector<int64_t> ids{id};
        int64_t total = n;
        while (!(flags & FLAG_RUN_START) && total < MIN_RUN_PK) {
            sqlite3_reset(seg_prev);
            sqlite3_bind_int64(seg_prev, 1, track);
            sqlite3_bind_int64(seg_prev, 2, t);
            sqlite3_bind_int64(seg_prev, 3, run);
            const int rc = sqlite3_step(seg_prev);
            if (rc != SQLITE_ROW) {
                sqlite3_reset(seg_prev);
                if (rc != SQLITE_DONE) return false;
                break;
            }
            ids.push_back(sqlite3_column_int64(seg_prev, 0));
            t = sqlite3_column_int64(seg_prev, 1);
            flags = sqlite3_column_int(seg_prev, 2);
            total += sqlite3_column_int(seg_prev, 3);
            sqlite3_reset(seg_prev);
        }
        if (total >= MIN_RUN_PK) return true;
        // (a head that reaches below the published `final` stays, short as it is: audio below
        // `final` never changes - only the user's deletions and the limit take it)
        if (t < g_final.load()) return true;
        for (const int64_t x : ids) {
            sqlite3_reset(del_id);
            sqlite3_bind_int64(del_id, 1, x);
            if (sqlite3_step(del_id) != SQLITE_DONE) return false;
        }
        g_dropped_chunks.fetch_add(ids.size(), std::memory_order_relaxed);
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
            std::string data, env, rms;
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
            o.env = col_blob(overlap, 7);
            o.rms = col_blob(overlap, 8);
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
                sqlite3_bind_int64(ins, 5, flags | FLAG_MOVED);
                sqlite3_bind_int64(ins, 6, to - from);
                sqlite3_bind_int64(ins, 7, o.hz);
                sqlite3_bind_blob(ins, 8, part.data(), static_cast<int>(part.size()), SQLITE_TRANSIENT);
                bind_env(ins, 9, env_slice(o.env, o.n, from, to));
                bind_env(ins, 10, env_slice(o.rms, o.n, from, to));
                return sqlite3_step(ins) == SQLITE_DONE;
            };
            if (!put(0, keep_head, o.flags)) return false;
            if (keep_head > 0 && !drop_short_head(track, sqlite3_last_insert_rowid(db), o.t, keep_head, o.run, o.flags)) return false;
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
        }
        // (reset at once: a statement left on its row keeps a read transaction open past the
        // COMMIT - the WAL could then never start again from its beginning and grew without bound)
        sqlite3_reset(pred);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
        if (have_pred && p_end == a && p_run == c.run) {
            c.flags &= static_cast<uint16_t>(~FLAG_RUN_START);
        } else {
            c.flags |= FLAG_RUN_START;
            if (have_pred && p_end == a && !drop_first_packet(&c.t, &c.n, &c.data, &c.env, &c.rms)) return true;   // (one packet: left out)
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
        bind_env(ins, 9, env_slice(c.env, c.n, 0, c.n));
        bind_env(ins, 10, env_slice(c.rms, c.n, 0, c.n));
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
            std::string senv = col_blob(succ, 6), srms = col_blob(succ, 7);
            sqlite3_reset(succ);
            if (srun != c.run && (!(sflags & FLAG_RUN_START) || st == b)) {
                sflags |= FLAG_RUN_START;
                if (st == b && !drop_first_packet(&st, &sn, &sdata, &senv, &srms)) {
                    sqlite3_reset(del_id);
                    sqlite3_bind_int64(del_id, 1, id);
                    return sqlite3_step(del_id) == SQLITE_DONE;
                }
                sqlite3_reset(upd);
                sqlite3_bind_int64(upd, 1, st);
                sqlite3_bind_int64(upd, 2, sflags);
                sqlite3_bind_int64(upd, 3, sn);
                sqlite3_bind_blob(upd, 4, sdata.data(), static_cast<int>(sdata.size()), SQLITE_TRANSIENT);
                bind_env(upd, 5, env_slice(senv, sn, 0, sn));
                bind_env(upd, 6, env_slice(srms, sn, 0, sn));
                sqlite3_bind_int64(upd, 7, id);
                if (sqlite3_step(upd) != SQLITE_DONE) return false;
            }
        }
        sqlite3_reset(succ);
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
};

// ============================================================================
// (W9-PACK, 2026-12-19) an older store packed: its pages made PAGE_SIZE (section 7, "The store's page size")
// ============================================================================
// SQLite fixes a file's page size when it is made (and in WAL mode for good), so a store made before (4096-byte pages)
// is copied: the writer copies it into PACK_FILE (PAGE_SIZE pages) in slices of its time (PACK_SLICE_MS a pass) while
// it records on into the old file - nothing waits for the copy, the old file stays the store until the end.
// - From the copy's first moment, triggers in the old file log every change of a chunk (its id) or of an env_min row
//   (its track and minute) into pack_log, in the same transaction as the change.
// - A slice applies the log to what was copied (the row deleted in the copy and copied again as the old file has it
//   now: applying an entry twice does no harm), then copies on from its cursors (chunks by id, then env_min by track
//   and minute); the cursors are written in the copy's own transaction. The applied entries are deleted from the old
//   file only after that commit (a kill between: they are applied again).
//   Invariant: every row of the copy at or below the cursors is the old file's row, but for those with an entry in
//   the log.
// - When the log is empty and nothing lies past the cursors, the copy holds the store: the reader closes its
//   connection and waits (rd_hold); the old file leaves WAL (no -wal is left beside it; refused while any other
//   connection has it open - then later again); the copy gets env_dirty, meta and the envelope's triggers and leaves
//   WAL too; fs_replace puts it in the old file's place; the writer opens it, the reader opens it again.
// - A kill at any moment: each file is consistent by its own commits, and the next start goes on from the cursors -
//   on the same boot (Linux' boot id) only: after a power cut or a reboot the last commits of either file may be
//   lost (synchronous=NORMAL), the copy could be ahead of the old file's log, so it starts again from nothing (also
//   at every start outside Linux, where no boot id is read). A start that finds the store replaced but not yet opened
//   finds the copy's meta pack_done and only tidies.
// - The disk: the copy begins only with room for what it still needs (the old file's used bytes less the copy's)
//   plus the reserve and PACK_MARGIN, and is given up (deleted, the old file as it was) when the room for it shrinks
//   below the reserve; looked at again after PACK_RETRY_MS. Not in a playback's sandbox (the files are not touched).
// An older build opening the old file meanwhile keeps the log by the triggers (a table and triggers it does not know);
// a packed file is an ordinary store of the same schema to it.
std::string boot_id() {
#ifdef __linux__
    std::FILE* f = std::fopen("/proc/sys/kernel/random/boot_id", "r");
    if (!f) return std::string();
    char b[80] = {0};
    const size_t n = std::fread(b, 1, sizeof b - 1, f);
    std::fclose(f);
    std::string s(b, n);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
#else
    return std::string();
#endif
}
bool exec_db(sqlite3* d, const char* sql) { return d && sqlite3_exec(d, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }
std::string mb1(int64_t b) {   // (the log's MB, one decimal)
    char t[32];
    std::snprintf(t, sizeof t, "%.1f", static_cast<double>(b) / 1e6);
    return t;
}
int64_t file_bytes(const std::string& f) {
    std::error_code ec;
    const auto n = std::filesystem::file_size(f, ec);
    return ec ? 0 : static_cast<int64_t>(n);
}
// (the test hooks, KRAKEN_BAUD_TEST_PACK: "1" - the old file kept as bearing_audio.preswap.sqlite just before it is
// replaced (and the new one as bearing_audio.postswap.sqlite just after), the copy begun 2 s after the store opened;
// "delay:<ms>" the same, begun <ms> after; "kill:<n>" also: the process ends at once at step n of the last step - 1 the
// old file out of WAL, 2 the copy finished, 3 the old file closed, 4 replaced, 5 opened again.
// KRAKEN_BAUD_TEST_PACK_FREE: see pack_room)
const char* pack_test() {
    static const char* v = std::getenv("KRAKEN_BAUD_TEST_PACK");
    return v && *v ? v : nullptr;
}
int64_t pack_test_delay() {
    const char* v = pack_test();
    return v && std::strncmp(v, "delay:", 6) == 0 ? std::atoll(v + 6) : 2000;
}
void pack_test_kill(int step) {
    const char* v = pack_test();
    if (v && std::strncmp(v, "kill:", 5) == 0 && std::atoi(v + 5) == step) std::_Exit(137);
}

constexpr const char* PACK_OLD_SQL =
    "CREATE TABLE IF NOT EXISTS pack_log(seq INTEGER PRIMARY KEY AUTOINCREMENT, k INTEGER NOT NULL, a INTEGER NOT NULL, b INTEGER NOT NULL);"
    "CREATE TRIGGER IF NOT EXISTS pack_ci AFTER INSERT ON chunks BEGIN INSERT INTO pack_log(k, a, b) VALUES(0, NEW.id, 0); END;"
    "CREATE TRIGGER IF NOT EXISTS pack_cd AFTER DELETE ON chunks BEGIN INSERT INTO pack_log(k, a, b) VALUES(0, OLD.id, 0); END;"
    "CREATE TRIGGER IF NOT EXISTS pack_cu AFTER UPDATE ON chunks BEGIN INSERT INTO pack_log(k, a, b) VALUES(0, OLD.id, 0), (0, NEW.id, 0); END;"
    "CREATE TRIGGER IF NOT EXISTS pack_ei AFTER INSERT ON env_min BEGIN INSERT INTO pack_log(k, a, b) VALUES(1, NEW.track, NEW.m); END;"
    "CREATE TRIGGER IF NOT EXISTS pack_ed AFTER DELETE ON env_min BEGIN INSERT INTO pack_log(k, a, b) VALUES(1, OLD.track, OLD.m); END;"
    "CREATE TRIGGER IF NOT EXISTS pack_eu AFTER UPDATE ON env_min BEGIN INSERT INTO pack_log(k, a, b) VALUES(1, OLD.track, OLD.m), (1, NEW.track, NEW.m); END;";
constexpr const char* PACK_OLD_DROP =
    "DROP TRIGGER IF EXISTS pack_ci; DROP TRIGGER IF EXISTS pack_cd; DROP TRIGGER IF EXISTS pack_cu;"
    "DROP TRIGGER IF EXISTS pack_ei; DROP TRIGGER IF EXISTS pack_ed; DROP TRIGGER IF EXISTS pack_eu;"
    "DROP TABLE IF EXISTS pack_log; DELETE FROM meta WHERE key LIKE 'pack%';";
// the copy: the store's schema (the columns in one order), its pages PAGE_SIZE
constexpr const char* PACK_NEW_SQL =
    "PRAGMA page_size=512;"
    "PRAGMA auto_vacuum=INCREMENTAL;"
    "PRAGMA journal_mode=WAL;"
    "PRAGMA synchronous=NORMAL;"
    "PRAGMA journal_size_limit=4194304;"
    "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);"
    "CREATE TABLE IF NOT EXISTS chunks(id INTEGER PRIMARY KEY, track INTEGER NOT NULL, t INTEGER NOT NULL, t_end INTEGER NOT NULL,"
    " run INTEGER NOT NULL, flags INTEGER NOT NULL, n INTEGER NOT NULL, hz INTEGER, data BLOB NOT NULL, env BLOB, rms BLOB);"
    "CREATE INDEX IF NOT EXISTS chunks_track ON chunks(track, t, t_end, run);"
    "CREATE INDEX IF NOT EXISTS chunks_t ON chunks(t);";
constexpr const char* PACK_COLS = "id, track, t, t_end, run, flags, n, hz, data, env, rms";

struct Pack {
    sqlite3* db = nullptr;    // PACK_FILE
    sqlite3* odb = nullptr;   // the old store's connection (the writer's) the o_ statements were made on
    sqlite3_stmt *ins = nullptr, *del = nullptr, *eins = nullptr, *edel = nullptr, *put = nullptr;
    sqlite3_stmt *o_from = nullptr, *o_one = nullptr, *o_efrom = nullptr, *o_eone = nullptr, *o_log = nullptr, *o_logdel = nullptr;
    int64_t cur = 0, et = INT64_MIN, em = INT64_MIN;   // copied: the chunks up to id cur, env_min up to (et, em)
    int64_t t0 = 0;                                    // wall ms the copy began (meta pack_t0)
    int64_t rows = 0, longest = 0, slices = 0;         // this program's: chunks copied, the longest slice (ms), slices
    static constexpr int LOG_MAX = 2000;               // log entries a slice at most
    // (the pacing) the copy's WAL frames after its last commit (its WAL hook - no automatic checkpoint), those at the
    // slice before, the bytes the last slice wrote; syncs: this program's checkpoints, the longest (ms)
    int64_t wal_frames = 0, wal_prev = 0, wrote = 0, syncs = 0, sync_max = 0;
    static int on_wal(void* p, sqlite3*, const char*, int n) {
        static_cast<Pack*>(p)->wal_frames = n;
        return SQLITE_OK;
    }
    void hook() {
        sqlite3_wal_hook(db, on_wal, this);   // (replaces wal_autocheckpoint: the copy checkpoints itself, sync())
        wal_frames = wal_prev = 0;
    }
    static int64_t frame_bytes() { return PAGE_SIZE + 24; }
    // the copy's WAL into its file and synced (all of it: no reader has the copy open). ms it took, -1: failed
    int64_t sync() {
        if (!db) return -1;
        const int64_t s0 = steady_ms();
        const bool ok = sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr) == SQLITE_OK;
        const int64_t t = steady_ms() - s0;
        syncs++;
        sync_max = std::max(sync_max, t);
        return ok ? t : -1;
    }
    bool sync_due() const { return wal_frames * frame_bytes() >= PACK_SYNC_BYTES; }

    static int64_t num(const std::string& s, int64_t dflt) {
        int64_t v = 0;
        const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
        return !s.empty() && r.ec == std::errc() && r.ptr == s.data() + s.size() ? v : dflt;
    }
    static void remove_files() {
        for (const char* sfx : {"", "-wal", "-shm", "-journal"}) {
            std::error_code ec;
            std::filesystem::remove(std::string(PACK_FILE) + sfx, ec);
        }
    }
    int64_t bytes() const { return file_bytes(PACK_FILE) + file_bytes(std::string(PACK_FILE) + "-wal"); }
    static bool has_log(sqlite3* o) { return Store::scalar(o, "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='pack_log'") > 0; }

    void close_old() {
        for (auto** s : {&o_from, &o_one, &o_efrom, &o_eone, &o_log, &o_logdel})
            if (*s) {
                sqlite3_finalize(*s);
                *s = nullptr;
            }
        odb = nullptr;
    }
    void close_new() {
        for (auto** s : {&ins, &del, &eins, &edel, &put})
            if (*s) {
                sqlite3_finalize(*s);
                *s = nullptr;
            }
        if (db) sqlite3_close(db);
        db = nullptr;
    }
    void close() {
        close_old();
        close_new();
    }
    bool prep_new() {
        const std::string i = std::string("INSERT OR REPLACE INTO chunks(") + PACK_COLS + ") VALUES(?,?,?,?,?,?,?,?,?,?,?)";
        return sqlite3_prepare_v2(db, i.c_str(), -1, &ins, nullptr) == SQLITE_OK &&
               sqlite3_prepare_v2(db, "DELETE FROM chunks WHERE id=?", -1, &del, nullptr) == SQLITE_OK &&
               sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO env_min(track, m, lv) VALUES(?,?,?)", -1, &eins, nullptr) == SQLITE_OK &&
               sqlite3_prepare_v2(db, "DELETE FROM env_min WHERE track=? AND m=?", -1, &edel, nullptr) == SQLITE_OK &&
               sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(key, value) VALUES(?,?)", -1, &put, nullptr) == SQLITE_OK;
    }
    bool prep_old(sqlite3* o) {
        if (odb == o && o_from) return true;
        close_old();
        odb = o;
        const std::string f = std::string("SELECT ") + PACK_COLS + " FROM chunks WHERE id > ? ORDER BY id LIMIT ?";
        const std::string one = std::string("SELECT ") + PACK_COLS + " FROM chunks WHERE id = ?";
        const bool ok = sqlite3_prepare_v2(o, f.c_str(), -1, &o_from, nullptr) == SQLITE_OK &&
                        sqlite3_prepare_v2(o, one.c_str(), -1, &o_one, nullptr) == SQLITE_OK &&
                        sqlite3_prepare_v2(o, "SELECT track, m, lv FROM env_min WHERE (track, m) > (?1, ?2) ORDER BY track, m LIMIT ?3", -1, &o_efrom, nullptr) == SQLITE_OK &&
                        sqlite3_prepare_v2(o, "SELECT track, m, lv FROM env_min WHERE track = ? AND m = ?", -1, &o_eone, nullptr) == SQLITE_OK &&
                        sqlite3_prepare_v2(o, "SELECT seq, k, a, b FROM pack_log ORDER BY seq LIMIT ?", -1, &o_log, nullptr) == SQLITE_OK &&
                        sqlite3_prepare_v2(o, "DELETE FROM pack_log WHERE seq <= ?", -1, &o_logdel, nullptr) == SQLITE_OK;
        if (!ok) close_old();
        return ok;
    }
    bool put_meta(const char* k, const std::string& v) {
        sqlite3_reset(put);
        sqlite3_bind_text(put, 1, k, -1, SQLITE_STATIC);
        sqlite3_bind_text(put, 2, v.c_str(), -1, SQLITE_TRANSIENT);
        const bool ok = sqlite3_step(put) == SQLITE_DONE;
        sqlite3_reset(put);
        return ok;
    }
    bool put_cursors() {
        return put_meta("pack_cur", std::to_string(cur)) && put_meta("pack_et", std::to_string(et)) && put_meta("pack_em", std::to_string(em));
    }
    // the old file's pack objects gone (a copy given up, or stale)
    static void drop_old(sqlite3* o) {
        if (!o || (!has_log(o) && Store::scalar(o, "SELECT COUNT(*) FROM meta WHERE key LIKE 'pack%'") == 0)) return;
        if (!exec_db(o, "BEGIN IMMEDIATE")) return;
        if (exec_db(o, PACK_OLD_DROP)) {
            exec_db(o, "COMMIT");
            exec_db(o, "DELETE FROM sqlite_sequence WHERE name='pack_log'");
        } else {
            exec_db(o, "ROLLBACK");
        }
    }
    // a copy given up: its file deleted, the old file as it was
    void discard(sqlite3* o) {
        close();
        remove_files();
        drop_old(o);
    }
    // a store with PAGE_SIZE pages (a new one, or the copy in its place): the copy's keys and any copy beside it go
    static void tidy(sqlite3* o) {
        drop_old(o);
        std::error_code ec;
        if (std::filesystem::exists(PACK_FILE, ec)) remove_files();
    }
    // the copy put in the store's place but not opened (a kill between; or a rename that is not atomic): finished it
    static void rescue() {
        std::error_code ec;
        if (std::filesystem::exists(DB_FILE, ec) || !std::filesystem::exists(PACK_FILE, ec) || std::filesystem::exists(std::string(PACK_FILE) + "-wal", ec)) return;
        sqlite3* d = nullptr;
        std::string done;
        if (sqlite3_open_v2(PACK_FILE, &d, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) done = Store::text(d, "SELECT value FROM meta WHERE key='pack_done'");
        if (d) sqlite3_close(d);
        if (done == "1" && fs_replace(PACK_FILE, DB_FILE) == 0) std::cout << "Bearing audio: the packed store put in place" << std::endl;
    }
    bool begin_db(int flags) {
        close_new();
        if (sqlite3_open_v2(PACK_FILE, &db, flags, nullptr) != SQLITE_OK) {
            close_new();
            return false;
        }
        sqlite3_busy_timeout(db, 2000);
        return true;
    }
    // a new copy (none beside the store, or one given up)
    bool create(sqlite3* o) {
        close();
        remove_files();
        drop_old(o);
        if (!begin_db(SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)) return false;
        static_assert(PAGE_SIZE == 512, "PACK_NEW_SQL's page_size");
        if (!exec_db(db, PACK_NEW_SQL) || !exec_db(db, ENV_TABLES) || Store::scalar(db, "PRAGMA page_size") != PAGE_SIZE || !prep_new()) return false;
        hook();
        std::random_device rd;
        char id[24];
        std::snprintf(id, sizeof id, "%08x%08x", static_cast<unsigned>(rd()), static_cast<unsigned>(rd()));
        t0 = wall_ms();
        cur = 0;
        et = em = INT64_MIN;
        rows = longest = slices = syncs = sync_max = 0;
        bool ok = exec_db(db, "BEGIN IMMEDIATE") && put_meta("pack_id", id) && put_meta("pack_boot", boot_id()) && put_meta("pack_t0", std::to_string(t0)) &&
                  put_cursors() && exec_db(db, "COMMIT");
        if (!ok) return false;
        // (the old file logs its changes from here, before the first row is copied)
        ok = exec_db(o, "BEGIN IMMEDIATE");
        if (ok) {
            sqlite3_stmt* w = nullptr;
            ok = exec_db(o, PACK_OLD_SQL) && sqlite3_prepare_v2(o, "INSERT OR REPLACE INTO meta(key, value) VALUES('pack_id', ?)", -1, &w, nullptr) == SQLITE_OK;
            if (ok) {
                sqlite3_bind_text(w, 1, id, -1, SQLITE_TRANSIENT);
                ok = sqlite3_step(w) == SQLITE_DONE;
            }
            if (w) sqlite3_finalize(w);
            ok = ok && exec_db(o, "COMMIT");
            if (!ok) exec_db(o, "ROLLBACK");
        }
        return ok && prep_old(o);
    }
    // the copy beside the store taken up again: the same copy (its id in both files), made on this boot
    bool resume(sqlite3* o) {
        close();
        std::error_code ec;
        if (!std::filesystem::exists(PACK_FILE, ec)) return false;
        const std::string boot = boot_id();
        if (boot.empty() || !has_log(o) || !begin_db(SQLITE_OPEN_READWRITE)) return false;
        // (after a last step that did not end: the copy may have left WAL)
        if (Store::text(db, "PRAGMA journal_mode=WAL") != "wal" || Store::scalar(db, "PRAGMA page_size") != PAGE_SIZE) return false;
        hook();
        const std::string id = Store::text(db, "SELECT value FROM meta WHERE key='pack_id'");
        if (id.empty() || id != Store::text(o, "SELECT value FROM meta WHERE key='pack_id'") || Store::text(db, "SELECT value FROM meta WHERE key='pack_boot'") != boot) return false;
        if (!prep_new() || !exec_db(db, "DELETE FROM meta WHERE key='pack_done'")) return false;
        cur = num(Store::text(db, "SELECT value FROM meta WHERE key='pack_cur'"), -1);
        et = num(Store::text(db, "SELECT value FROM meta WHERE key='pack_et'"), INT64_MIN);
        em = num(Store::text(db, "SELECT value FROM meta WHERE key='pack_em'"), INT64_MIN);
        t0 = num(Store::text(db, "SELECT value FROM meta WHERE key='pack_t0'"), wall_ms());
        rows = longest = slices = syncs = sync_max = 0;
        return cur >= 0 && prep_old(o);
    }

    // one row of the old file's chunks (a statement on its row) into the copy
    int64_t row_bytes = 0;   // the blobs copied in this slice (its PACK_SLICE_BYTES)
    bool copy_row(sqlite3_stmt* q) {
        sqlite3_reset(ins);
        for (int i = 0; i < 11; i++) sqlite3_bind_value(ins, i + 1, sqlite3_column_value(q, i));
        row_bytes += 64 + sqlite3_column_bytes(q, 8) + sqlite3_column_bytes(q, 9) + sqlite3_column_bytes(q, 10);
        const bool ok = sqlite3_step(ins) == SQLITE_DONE;
        sqlite3_reset(ins);
        return ok;
    }
    bool apply_chunk(int64_t id) {
        sqlite3_reset(del);
        sqlite3_bind_int64(del, 1, id);
        bool ok = sqlite3_step(del) == SQLITE_DONE;
        sqlite3_reset(del);
        if (!ok || id > cur) return ok;   // (past the cursor: the copy takes it as it stands when it gets there)
        sqlite3_reset(o_one);
        sqlite3_bind_int64(o_one, 1, id);
        const int rc = sqlite3_step(o_one);
        if (rc == SQLITE_ROW) ok = copy_row(o_one);
        else ok = rc == SQLITE_DONE;
        sqlite3_reset(o_one);
        return ok;
    }
    bool apply_env(int64_t tr, int64_t m) {
        sqlite3_reset(edel);
        sqlite3_bind_int64(edel, 1, tr);
        sqlite3_bind_int64(edel, 2, m);
        bool ok = sqlite3_step(edel) == SQLITE_DONE;
        sqlite3_reset(edel);
        if (!ok || tr > et || (tr == et && m > em)) return ok;
        sqlite3_reset(o_eone);
        sqlite3_bind_int64(o_eone, 1, tr);
        sqlite3_bind_int64(o_eone, 2, m);
        const int rc = sqlite3_step(o_eone);
        if (rc == SQLITE_ROW) {
            sqlite3_reset(eins);
            for (int i = 0; i < 3; i++) sqlite3_bind_value(eins, i + 1, sqlite3_column_value(o_eone, i));
            ok = sqlite3_step(eins) == SQLITE_DONE;
            sqlite3_reset(eins);
        } else {
            ok = rc == SQLITE_DONE;
        }
        sqlite3_reset(o_eone);
        return ok;
    }
    bool copy_chunks(int lim, int* got) {
        *got = 0;
        sqlite3_reset(o_from);
        sqlite3_bind_int64(o_from, 1, cur);
        sqlite3_bind_int(o_from, 2, lim);
        int rc = SQLITE_DONE;
        bool ok = true;
        while (ok && (rc = sqlite3_step(o_from)) == SQLITE_ROW) {
            ok = copy_row(o_from);
            if (ok) {
                cur = sqlite3_column_int64(o_from, 0);
                ++*got;
                rows++;
            }
        }
        sqlite3_reset(o_from);
        return ok && rc == SQLITE_DONE;
    }
    bool copy_env(int lim, int* got) {
        *got = 0;
        sqlite3_reset(o_efrom);
        sqlite3_bind_int64(o_efrom, 1, et);
        sqlite3_bind_int64(o_efrom, 2, em);
        sqlite3_bind_int(o_efrom, 3, lim);
        int rc = SQLITE_DONE;
        bool ok = true;
        while (ok && (rc = sqlite3_step(o_efrom)) == SQLITE_ROW) {
            sqlite3_reset(eins);
            for (int i = 0; i < 3; i++) sqlite3_bind_value(eins, i + 1, sqlite3_column_value(o_efrom, i));
            ok = sqlite3_step(eins) == SQLITE_DONE;
            sqlite3_reset(eins);
            row_bytes += 32 + sqlite3_column_bytes(o_efrom, 2);
            if (ok) {
                et = sqlite3_column_int64(o_efrom, 0);
                em = sqlite3_column_int64(o_efrom, 1);
                ++*got;
            }
        }
        sqlite3_reset(o_efrom);
        return ok && rc == SQLITE_DONE;
    }
    // one slice: the log applied, then on from the cursors for budget_ms and about max_bytes at most, in one
    // transaction of the copy. *done: the copy holds everything the old file has. false: a failure (the copy as it
    // was before the slice)
    // (a failure: both files consistent - the copy's transaction rolled back, or committed with the log entries
    // still in the old file, applied again next time: `why` says which step, with both connections' errors)
    std::string why;
    bool fail(const char* step, sqlite3* o) {
        why = std::string(step) + " (the copy: " + (db ? sqlite3_errmsg(db) : "closed") + (o ? std::string(", the store: ") + sqlite3_errmsg(o) : std::string()) + ")";
        return false;
    }
    bool slice(sqlite3* o, int64_t budget_ms, int64_t max_bytes, bool* done) {
        *done = false;
        if (!db || !o || !prep_old(o)) return fail("prepare", o);
        const int64_t s0 = steady_ms();
        std::vector<std::array<int64_t, 4>> lg;
        sqlite3_reset(o_log);
        sqlite3_bind_int(o_log, 1, LOG_MAX);
        int rc = SQLITE_DONE;
        while ((rc = sqlite3_step(o_log)) == SQLITE_ROW)
            lg.push_back({sqlite3_column_int64(o_log, 0), sqlite3_column_int64(o_log, 1), sqlite3_column_int64(o_log, 2), sqlite3_column_int64(o_log, 3)});
        sqlite3_reset(o_log);
        if (rc != SQLITE_DONE) return fail("reading the log", o);
        const int64_t c0 = cur, et0 = et, em0 = em;
        if (!exec_db(db, "BEGIN IMMEDIATE")) return fail("begin", o);
        bool ok = true, ch_end = false, env_end = false;
        for (const auto& e : lg) {
            ok = e[1] == 0 ? apply_chunk(e[2]) : apply_env(e[2], e[3]);
            if (!ok) break;
        }
        row_bytes = 0;
        while (ok && steady_ms() - s0 < budget_ms && row_bytes < max_bytes) {
            int got = 0;
            ok = copy_chunks(8, &got);
            if (ok && got == 0) {
                ch_end = true;
                break;
            }
        }
        while (ok && ch_end && steady_ms() - s0 < budget_ms && row_bytes < max_bytes) {
            int got = 0;
            ok = copy_env(128, &got);
            if (ok && got == 0) {
                env_end = true;
                break;
            }
        }
        ok = ok && put_cursors() && exec_db(db, "COMMIT");
        if (!ok) {
            fail("copying", o);
            exec_db(db, "ROLLBACK");
            cur = c0;
            et = et0;
            em = em0;
            return false;
        }
        // (applied and committed in the copy: now out of the old file's log - a kill between applies them again)
        if (!lg.empty()) {
            sqlite3_reset(o_logdel);
            sqlite3_bind_int64(o_logdel, 1, lg.back()[0]);
            ok = sqlite3_step(o_logdel) == SQLITE_DONE;
            if (!ok) fail("deleting the applied log", o);
            sqlite3_reset(o_logdel);
            if (!ok) return false;
        }
        slices++;
        longest = std::max(longest, steady_ms() - s0);
        // (the WAL restarts after a sync: then all its frames are this slice's)
        wrote = (wal_frames >= wal_prev ? wal_frames - wal_prev : wal_frames) * frame_bytes();
        wal_prev = wal_frames;
        *done = ch_end && env_end && lg.size() < static_cast<size_t>(LOG_MAX);
        return true;
    }
    // the last of the copy (the old file out of WAL: nothing changes in it now): env_dirty and meta as the old file has
    // them, the envelope's triggers, pack_done; out of WAL itself, closed
    bool finish(sqlite3* o) {
        if (!db || !exec_db(db, "BEGIN IMMEDIATE")) return false;
        bool ok = exec_db(db, ENV_TRIGGERS) && exec_db(db, "DELETE FROM env_dirty");
        sqlite3_stmt *q = nullptr, *w = nullptr;
        if (ok) ok = sqlite3_prepare_v2(o, "SELECT track, m FROM env_dirty", -1, &q, nullptr) == SQLITE_OK &&
                     sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO env_dirty(track, m) VALUES(?,?)", -1, &w, nullptr) == SQLITE_OK;
        int rc = SQLITE_DONE;
        while (ok && (rc = sqlite3_step(q)) == SQLITE_ROW) {
            sqlite3_reset(w);
            sqlite3_bind_value(w, 1, sqlite3_column_value(q, 0));
            sqlite3_bind_value(w, 2, sqlite3_column_value(q, 1));
            ok = sqlite3_step(w) == SQLITE_DONE;
        }
        ok = ok && rc == SQLITE_DONE;
        if (q) sqlite3_finalize(q);
        q = nullptr;
        if (ok) ok = sqlite3_prepare_v2(o, "SELECT key, value FROM meta WHERE key NOT LIKE 'pack%'", -1, &q, nullptr) == SQLITE_OK;
        while (ok && (rc = sqlite3_step(q)) == SQLITE_ROW) {
            sqlite3_reset(put);
            sqlite3_bind_value(put, 1, sqlite3_column_value(q, 0));
            sqlite3_bind_value(put, 2, sqlite3_column_value(q, 1));
            ok = sqlite3_step(put) == SQLITE_DONE;
        }
        ok = ok && rc == SQLITE_DONE;
        if (q) sqlite3_finalize(q);
        if (w) sqlite3_finalize(w);
        sqlite3_reset(put);
        ok = ok && put_meta("pack_done", "1") && exec_db(db, "COMMIT");
        if (!ok) {
            exec_db(db, "ROLLBACK");
            return false;
        }
        for (auto** s : {&ins, &del, &eins, &edel, &put})
            if (*s) {
                sqlite3_finalize(*s);
                *s = nullptr;
            }
        ok = Store::text(db, "PRAGMA journal_mode=DELETE") == "delete";
        close_new();
        return ok;
    }
};

// (W9-PACK) the reader's connection closed for the last step of a copy (it waits meanwhile, its questions queued)
void rd_hold();
bool rd_held();
void rd_release();

std::atomic<uint64_t> g_store_gen{0};   // the file the reader may open (0: none yet)
std::atomic<uint64_t> g_packed{0};      // (W9-PACK) copies put in the store's place since the start (the status' "packed")
std::atomic<uint64_t> g_forced_done{0};  // writer passes forced by settings_replay_begins() (a test hook)

struct Writer {
    Store st;
    std::string store_id;
    bool tried = false;
    int64_t last_commit = 0, last_free_check = 0, last_stats = 0, last_open_try = 0;
    bool disk_low = false;
    std::string werr;            // the last write failed
    std::string logged;          // the cause last written to the log
    // the status' `err` names the store's fault while it lasts; the log gets it once per cause
    // (the open is retried every 10 s, a write every commit) and one line when it went
    void set_err() {
        std::string e = !st.why.empty() && !st.db ? st.why : disk_low ? std::string("the disk is full: audio is not recorded - free some room") : werr;
        if (e != logged) {
            if (!e.empty())
                std::cerr << "Bearing audio: " << e << std::endl;
            else
                std::cout << "Bearing audio: " << DB_FILE << " is usable again - recording audio" << std::endl;
            logged = e;
        }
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
        const int64_t f = brec::test_free(static_cast<int64_t>(std::min<uint64_t>(fr, static_cast<uint64_t>(INT64_MAX))));   // (the test switches)
        return f;
    }
    // free_bytes(), also into the status' "free" (-1: not known)
    int64_t look_free() {
        const int64_t f = free_bytes();
        std::lock_guard<std::mutex> lk(s_mu);
        g_st.free = f == INT64_MAX ? -1 : f;
        return f;
    }
    // the track of the bearing rows of vfo at wall ms t (bhist::audio_track: -1 not watched yet)
    int64_t resolve(int vfo, int64_t t, int64_t now, bool wait = true) {
#ifdef BAUD_TEST
        if (test::resolve) return test::resolve(vfo, t, now, wait);
#endif
        (void)now;
        return bhist::audio_track(vfo, t, wait);
    }

    // the store opens once the bearing store's id is known - and only when
    // audio is on, there is audio to write (recorded before a BRG_AUD:0: a run's
    // held chunks), or a file of it is there already (nothing is created for a
    // receiver that never records audio)
    void ensure_open(bool have) {
        if (st.db || sb) return;   // (the sandbox: nothing created or set aside)
        const int64_t ts = steady_ms();
        if (tried && ts - last_open_try < 10000) return;
        Pack::rescue();   // (W9-PACK: a packed copy put in place but not opened)
        std::error_code ec;
        if (!g_on.load() && !have && !std::filesystem::exists(DB_FILE, ec)) return;
        const std::string id = bearing_store();
        if (id.empty()) return;
        last_open_try = ts;
        tried = true;
        store_id = id;
        st.why.clear();
        if (st.open(id)) opened();
        set_err();
    }
    void opened() {
        g_store_gen.fetch_add(1);
        g_wpos.store(Store::scalar(st.db, "SELECT IFNULL(MAX(id), 0) FROM chunks"));
        up_read = false;   // (the format-1 rows' cursors: read from this store's meta at the next pass)
        stats(true);
        limit_dirty = true;
        pack_opened();
    }

    // (W9-PACK) the store's pages (Pack): 0 nothing to do, 1 a copy to begin at pack_next, 2 copying, 3 the copy
    // complete - the reader asked to let go of the file (rd_hold) for the last step
    Pack pk;
    int pack_state = 0;
    int64_t pack_next = 0, pack_room_at = 0, pack_hold_at = 0, pack_since = 0, pack_tries = 0;
    std::string pack_said;   // the last "put off" logged
    // (the pacing) no slice before pack_rest; pack_synced: both files' WAL checkpointed once the copy had caught up
    // (before the reader is held: the last step's syncs small), pack_pre_ms what that took
    int64_t pack_rest = 0, pack_pre_ms = 0;
    int pack_fails = 0;   // slices failed in a row
    bool pack_synced = false;
    static int64_t pack_rate() {
        // (a test hook: KRAKEN_BAUD_TEST_PACK_RATE, kB a second)
        static const int64_t r = [] {
            const char* e = std::getenv("KRAKEN_BAUD_TEST_PACK_RATE");
            const long long v = e ? std::atoll(e) : 0;
            return v > 0 ? static_cast<int64_t>(v) * 1024 : PACK_RATE_BPS;
        }();
        return r;
    }
    void pack_opened() {
        pk.close();
        pack_synced = false;
        pack_fails = 0;
        pack_rest = 0;
        if (pack_state == 3) rd_release();
        if (Store::scalar(st.db, "PRAGMA page_size") == PAGE_SIZE) {
            Pack::tidy(st.db);
            pack_state = 0;
            return;
        }
        pack_since = steady_ms();
        pack_tries = 0;
        if (pk.resume(st.db)) {
            pack_state = 2;
            std::cout << "Bearing audio: packing the store goes on (" << mb1(pk.bytes()) << " MB written of a " << mb1(st.used_bytes()) << " MB store)" << std::endl;
            return;
        }
        pk.discard(st.db);
        pack_state = 1;
        pack_next = steady_ms() + (pack_test() ? pack_test_delay() : PACK_DELAY_MS);
    }
    // the room the copy still needs (the old store's used bytes less what the copy has - it ends smaller): the disk
    // keeps its reserve after it; to begin, PACK_MARGIN more
    bool pack_room(bool begin, int64_t* free_b = nullptr, int64_t* need_b = nullptr) {
        const int64_t need = std::max<int64_t>(0, st.used_bytes() - (begin ? 0 : pk.bytes()));
        int64_t f = look_free();
        // (a test hook: KRAKEN_BAUD_TEST_PACK_FREE names a file whose number stands for the free bytes - here only)
        if (const char* tf = pack_test() ? std::getenv("KRAKEN_BAUD_TEST_PACK_FREE") : nullptr) {
            if (std::FILE* fp = std::fopen(tf, "r")) {
                long long v = 0;
                if (std::fscanf(fp, "%lld", &v) == 1) f = v;
                std::fclose(fp);
            }
        }
        if (free_b) *free_b = f;
        if (need_b) *need_b = need;
        return f == INT64_MAX || f - need >= RESERVE_BYTES + (begin ? PACK_MARGIN : 0);
    }
    void pack_stop(const std::string& why, int64_t ts) {
        std::cerr << "Bearing audio: packing the store stopped (" << why << ") - the store goes on as it is; tried again in "
                  << PACK_RETRY_MS / 60000 << " min" << std::endl;
        if (pack_state == 3) rd_release();
        pk.discard(st.db);
        pack_state = 1;
        pack_synced = false;
        pack_next = ts + PACK_RETRY_MS;
    }
    void pack_pass() {
        if (pack_state == 0) return;
        if (!st.db || sb || disk_low || !werr.empty()) {   // (not now: nothing touched)
            if (pack_state == 3) {
                rd_release();
                pack_state = 2;
            }
            return;
        }
        const int64_t ts = steady_ms();
        if (pack_state == 1) {
            if (ts < pack_next) return;
            int64_t f = 0, need = 0;
            if (!pack_room(true, &f, &need)) {
                const std::string w = "the disk has " + std::to_string(f / 1000000) + " MB free, the copy needs " + std::to_string(need / 1000000) + " MB and " +
                                      std::to_string((RESERVE_BYTES + PACK_MARGIN) / 1000000) + " MB stay free";
                if (w != pack_said) std::cout << "Bearing audio: packing the store put off - " << w << std::endl;
                pack_said = w;
                pack_next = ts + PACK_RETRY_MS;
                return;
            }
            if (!pk.create(st.db)) {
                pack_stop(std::string("cannot make ") + PACK_FILE + ": " + (pk.db ? sqlite3_errmsg(pk.db) : sqlite3_errmsg(st.db)), ts);
                return;
            }
            pack_said.clear();
            pack_state = 2;
            pack_synced = false;
            pack_fails = 0;
            pack_rest = 0;
            pack_since = ts;
            std::cout << "Bearing audio: packing the store (" << mb1(st.used_bytes()) << " MB, pages of " << Store::scalar(st.db, "PRAGMA page_size")
                      << " -> " << PAGE_SIZE << " bytes) - recording goes on" << std::endl;
        }
        if (ts - pack_room_at >= 1000) {
            pack_room_at = ts;
            if (!pack_room(false)) {
                pack_stop("the disk is getting full", ts);
                return;
            }
        }
        if (pack_state == 3) {
            if (rd_held()) {
                pack_swap();
            } else if (ts - pack_hold_at > 5000) {   // (the reader on a long step: the last step later)
                rd_release();
                pack_state = 2;
            }
            return;
        }
        if (ts < pack_rest) return;
        // (a slice or a sync that failed: both files as they were - tried again in a second: another program's lock
        // on the old file passes; given up after PACK_FAIL_MAX in a row)
        auto failed = [&] {
            if (++pack_fails >= PACK_FAIL_MAX) {
                pack_stop("copying failed " + std::to_string(pack_fails) + " times in a row: " + pk.why, ts);
                return;
            }
            if (pack_fails == 1) std::cerr << "Bearing audio: packing the store: " << pk.why << " failed - tried again" << std::endl;
            pack_rest = ts + 1000;
        };
        bool done = false;
        if (!pk.slice(st.db, PACK_SLICE_MS, PACK_SLICE_BYTES, &done)) {
            failed();
            return;
        }
        pack_rest = ts + pk.wrote * 1000 / pack_rate();
        if (pk.sync_due() || (done && !pack_synced)) {
            const int64_t t = pk.sync();
            if (t < 0) {
                pk.fail("syncing", nullptr);
                failed();
                return;
            }
            pack_rest = std::max(pack_rest, steady_ms() + PACK_SYNC_REST * t);
            if (done && !pack_synced) pack_pre_ms = t;
        }
        pack_fails = 0;
        if (done && !pack_synced) {
            // (the old file's WAL as well - what the reader reads now stays; a rest after it, then the hold)
            const int64_t s0 = steady_ms();
            sqlite3_wal_checkpoint_v2(st.db, "main", SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
            const int64_t t = steady_ms() - s0;
            pack_pre_ms += t;
            pack_rest = std::max(pack_rest, steady_ms() + PACK_SYNC_REST * t);
            pack_synced = true;
            return;
        }
        if (done) {
            rd_hold();
            pack_state = 3;
            pack_hold_at = ts;
        }
    }
    // the last step: the copy put in the store's place (the reader has let go of the file). Recording waits meanwhile
    // (the dsp thread's chunks queue up); measured in section 7
    void pack_swap() {
        const int64_t s0 = steady_ms();
        pack_tries++;
        bool done = false;
        // (what was written since the reader was asked)
        if (!pk.slice(st.db, 1000, INT64_MAX, &done) || !done) {
            rd_release();
            pack_state = 2;
            return;
        }
        const int64_t s1 = steady_ms();
        // (refused while another connection has the old file open: later again)
        if (Store::text(st.db, "PRAGMA journal_mode=DELETE") != "delete") {
            rd_release();
            pack_state = 2;
            return;
        }
        pack_test_kill(1);
        const int64_t old_b = st.used_bytes(), n = pk.rows, s2 = steady_ms();
        bool ok = pk.finish(st.db);
        const int64_t s3 = steady_ms();
        pack_test_kill(2);
        pk.close_old();
        st.close();
        pack_test_kill(3);
        std::error_code ec;
        ok = ok && !std::filesystem::exists(std::string(DB_FILE) + "-wal", ec) && !std::filesystem::exists(std::string(PACK_FILE) + "-wal", ec);
        if (ok && pack_test() && !std::filesystem::copy_file(DB_FILE, "bearing_audio.preswap.sqlite", std::filesystem::copy_options::overwrite_existing, ec)) ok = false;
        if (ok) ok = fs_replace(PACK_FILE, DB_FILE) == 0;
        if (ok) {
            fs_fsync_dir(".");
            std::filesystem::remove(std::string(PACK_FILE) + "-shm", ec);
            if (pack_test()) std::filesystem::copy_file(DB_FILE, "bearing_audio.postswap.sqlite", std::filesystem::copy_options::overwrite_existing, ec);
        }
        pack_test_kill(4);
        const int64_t tries = pack_tries, since = pack_since, began = pk.t0, syncs = pk.syncs, sync_max = pk.sync_max, s4 = steady_ms();
        if (ok) g_packed.fetch_add(1);   // (before the status' bytes fall: a page tells the copy from a deletion)
        if (st.open(store_id)) {
            opened();   // (the packed store: tidied; the old one again: its copy taken up again)
        } else {
            pk.close();
            pack_state = 0;
            rd_release();
        }
        pack_test_kill(5);
        set_err();
        if (ok && st.db)
            std::cout << "Bearing audio: the store is packed - " << mb1(old_b) << " MB -> " << mb1(st.used_bytes()) << " MB, " << n
                      << " chunks copied in " << (steady_ms() - since) / 1000 << " s (" << (wall_ms() - began) / 1000 << " s since it began), its last step "
                      << steady_ms() - s0 << " ms" << (tries > 1 ? " (" + std::to_string(tries) + " tries)" : std::string()) << " - " << s1 - s0 << " the last slice, "
                      << s2 - s1 << " the store's WAL, " << s3 - s2 << " the copy's, " << s4 - s3 << " the swap, " << steady_ms() - s4 << " the open; "
                      << syncs << " syncs of the copy (the longest " << sync_max << " ms), " << pack_pre_ms << " ms before the reader's hold" << std::endl;
        else if (!ok)
            std::cerr << "Bearing audio: packing the store: its last step did not succeed - it goes on" << std::endl;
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

    // (the counters, 2026-12-17) the write rate over the recent recording: every RATE_STEP_MS a sample of what the
    // writes took (g_st.wrote); the rate is the newest less the oldest within RATE_WIN_MS, once that spans RATE_MIN_MS.
    // The window starts again when recording begins (switched on, a playback's sandbox over): the time it was off is
    // not averaged in. Off: no rate (-1). And the disk's free bytes while the store is not open (check_reserve's otherwise)
    static constexpr int64_t RATE_STEP_MS = 5000, RATE_WIN_MS = 600000, RATE_MIN_MS = 60000;
    std::deque<std::pair<int64_t, int64_t>> rate_q;   // (steady ms, wrote)
    std::deque<std::pair<int64_t, int64_t>> rate_hq;  // (W24: the same over the last hour - rate_h)
    static constexpr int64_t RATE_H_WIN_MS = 3600000;
    bool rate_on = false;
    int64_t rate_last = 0, on_ms = 0;
    void rate_tick() {
        const int64_t ts = steady_ms();
        if (!st.db && ts - last_free_check >= 5000) {
            last_free_check = ts;
            look_free();
        }
        if (rate_last && ts - rate_last < RATE_STEP_MS) return;
        const int64_t dt = rate_last ? ts - rate_last : 0;
        rate_last = ts;
        const bool on = g_on.load() && !sb;
        std::lock_guard<std::mutex> lk(s_mu);
        if (on && rate_on) on_ms += dt;
        g_st.wrote_s = on_ms / 1000;
        if (on != rate_on) rate_q.clear(), rate_hq.clear();
        rate_on = on;
        if (!on) {
            g_st.rate = -1;
            g_st.rate_s = 0;
            g_st.rate_h = -1;
            g_st.rate_hs = 0;
            return;
        }
        rate_q.push_back({ts, g_st.wrote});
        while (rate_q.size() > 1 && ts - rate_q[1].first >= RATE_WIN_MS) rate_q.pop_front();
        const int64_t span = ts - rate_q.front().first;
        g_st.rate_s = span / 1000;
        g_st.rate = span >= RATE_MIN_MS ? std::llround(static_cast<double>(g_st.wrote - rate_q.front().second) * 3600000.0 / static_cast<double>(span)) : -1;
        rate_hq.push_back({ts, g_st.wrote});
        while (rate_hq.size() > 1 && ts - rate_hq[1].first >= RATE_H_WIN_MS) rate_hq.pop_front();
        const int64_t hs = ts - rate_hq.front().first;
        g_st.rate_hs = hs / 1000;
        g_st.rate_h = hs >= RATE_MIN_MS ? std::llround(static_cast<double>(g_st.wrote - rate_hq.front().second) * 3600000.0 / static_cast<double>(hs)) : -1;
    }

    struct Pend {
        Chunk c;
        int64_t since = 0;       // steady ms it came
    };
    std::map<int, std::deque<Pend>> pending;   // per VFO, waiting for the bearing store to have watched its moment
    std::vector<std::pair<int64_t, Chunk>> batch;
    // The short-run rule at the writer (rx4): what is stored of a run is cut again here - by the
    // track (a packet goes under the track of its moment, a moment without a row is not kept) and by
    // the deletions' cuts - so a stretch of a run under one track can be shorter than the run. Per
    // VFO the stretch being made waits here until it has more than MIN_RUN_PK packets (then it and
    // the rest of it go to the batch); one that ends shorter (its run ended, another run or track
    // follows, a packet of it is not kept, nothing came for SEG_IDLE_MS) is not stored (counted)
    struct Seg {
        uint64_t run = 0;
        int64_t track = 0, end = 0, n = 0, since = 0;
        bool passed = false;
        std::vector<std::pair<int64_t, Chunk>> wait;
    };
    std::map<int, Seg> segs;
    void seg_close(int vfo) {
        auto it = segs.find(vfo);
        if (it == segs.end()) return;
        if (!it->second.passed && !it->second.wait.empty()) g_dropped_chunks.fetch_add(it->second.wait.size(), std::memory_order_relaxed);
        segs.erase(it);
    }
    void seg_put(int vfo, int64_t k, Chunk&& p) {
        auto it = segs.find(vfo);
        if (it != segs.end() && !(it->second.run == p.run && it->second.track == k && it->second.end == p.t)) {
            seg_close(vfo);
            it = segs.end();
        }
        if (it == segs.end()) {
            it = segs.emplace(vfo, Seg{}).first;
            it->second.run = p.run;
            it->second.track = k;
        }
        Seg& sg = it->second;
        sg.end = p.end();
        sg.n += p.n;
        sg.since = steady_ms();
        const bool last = p.last;
        if (sg.passed) {
            batch.emplace_back(k, std::move(p));
        } else {
            sg.wait.emplace_back(k, std::move(p));
            if (sg.n > MIN_RUN_PK) {   // (one more: the insert may leave a run start's first packet out)
                for (auto& w : sg.wait) batch.push_back(std::move(w));
                sg.wait.clear();
                sg.passed = true;
            }
        }
        if (last) seg_close(vfo);
    }
    void segs_idle(bool all) {
        const int64_t ts = steady_ms();
        for (auto it = segs.begin(); it != segs.end();) {
            const int v = it->first;
            ++it;
            const Seg& sg = segs[v];
            if (all || ts - sg.since > (sg.passed ? 2 * SEG_IDLE_MS : SEG_IDLE_MS)) seg_close(v);
        }
    }
    int64_t fin_off = 0;         // the wall - steady offset at the last `final` (a step back lets it go back)
    bool sb = false;             // sandboxed() at this pass: the file is not touched
    bool forced = false;         // this pass was asked for by settings_replay_begins() (a test hook)
    int64_t sandbox_since = 0;   // wall ms the sandbox began (0: none)
    std::deque<std::function<void()>> deferred;   // deletions' file parts made in the sandbox (run when it ends)
    // a deletion's file part: now, or when the sandbox ends (its cut is in force at once)
    void file_job(std::function<void()> f) {
        if (sb) deferred.push_back(std::move(f));
        else f();
    }
    // the deletions' cuts (section 7): BRG_AUD_DELETE - nothing before cut_all;
    // BRG_HIST_DELETE - nothing of a deleted track before the deletion ran (job:
    // its id may be used again after it), nothing of that VFO (-1: any) before
    // the command (t) on a track that did not exist then and was not kept
    int64_t cut_all = INT64_MIN;
    struct Cut {
        int vfo = -1;
        int64_t t = 0, job = 0, made = 0;
        std::vector<int64_t> deleted, kept;   // sorted
    };
    std::deque<Cut> cuts;
    bool limit_dirty = true;

    bool is_cut(int vfo, int64_t track, int64_t t) const {
        if (t < cut_all) return true;
        for (const auto& c : cuts) {
            if (t < c.job && std::binary_search(c.deleted.begin(), c.deleted.end(), track)) return true;
            if ((c.vfo < 0 || c.vfo == vfo) && t < c.t && !std::binary_search(c.kept.begin(), c.kept.end(), track)) return true;
        }
        return false;
    }

    // A chunk is paired by its VFO and its moment alone (section 7): each
    // packet goes under the track the bearing rows of that VFO and moment went
    // under (a track change inside a chunk splits it); a moment with no row is
    // not kept (not dropped: there is nothing it belongs to). false: a moment
    // the bearing store has not reached yet (the chunk waits, unless `force`:
    // its unknown packets are dropped and counted)
    bool place(Chunk& c, int64_t now, bool force) {
        const std::vector<size_t> at = packet_offsets(c.data, c.n);
        const int n = static_cast<int>(at.size()) - 1;
        std::vector<int64_t> tr(static_cast<size_t>(n));
        for (int i = 0; i < n; i++) {
            tr[static_cast<size_t>(i)] = resolve(c.vfo, c.t + static_cast<int64_t>(i) * FRAME_MS + FRAME_MS / 2, now, !force);
            if (tr[static_cast<size_t>(i)] < 0 && !force) return false;
        }
        // (recorded during a playback: never kept)
        const bool sandboxed = sandbox_since && c.t >= sandbox_since;
        int i = 0;
        while (i < n) {
            const int64_t k = tr[static_cast<size_t>(i)];
            const int64_t ti = c.t + static_cast<int64_t>(i) * FRAME_MS;
            int j = i + 1;
            if (k > 0 && !sandboxed) {
                const bool cut_i = is_cut(c.vfo, k, ti);
                while (j < n && tr[static_cast<size_t>(j)] == k && is_cut(c.vfo, k, c.t + static_cast<int64_t>(j) * FRAME_MS) == cut_i) j++;
                if (cut_i) seg_close(c.vfo);
                if (!cut_i) {
                    Chunk p;
                    p.vfo = c.vfo;
                    p.rf = c.rf;
                    p.run = c.run;
                    p.flags = i == 0 ? c.flags : FLAG_RUN_START;
                    p.t = ti;
                    p.n = j - i;
                    p.data = c.data.substr(at[static_cast<size_t>(i)], at[static_cast<size_t>(j)] - at[static_cast<size_t>(i)]);
                    p.env = env_slice(c.env, n, i, j);
                    p.rms = env_slice(c.rms, n, i, j);
                    p.last = c.last && j == n;
                    seg_put(c.vfo, k, std::move(p));
                }
            } else {
                while (j < n && tr[static_cast<size_t>(j)] == k) j++;
                seg_close(c.vfo);
                if (k < 0 && !sandboxed) g_dropped_chunks.fetch_add(1, std::memory_order_relaxed);   // (could not be paired in time)
            }
            i = j;
        }
        return true;
    }
    // each VFO's chunks in their order
    void drain(std::deque<Pend>& p, int64_t now, bool force) {
        const int64_t ts = steady_ms();
        while (!p.empty()) {
            if (!place(p.front().c, now, force || ts - p.front().since > PEND_MAX_MS)) break;
            p.pop_front();
        }
    }
    void take(std::deque<Chunk>& q, int64_t now, bool force) {
        const int64_t ts = steady_ms();
        for (auto& c : q) {
            auto& p = pending[c.vfo];
            p.push_back(Pend{std::move(c), ts});
            // (a bearing store far behind: the oldest is decided as it stands)
            if (p.size() > PENDING_MAX) {
                place(p.front().c, now, true);
                p.pop_front();
            }
        }
        q.clear();
        for (auto& [vfo, p] : pending) drain(p, now, force);
        while (cuts.size() > 1 && steady_ms() - cuts.front().made > 600000) cuts.pop_front();
    }

    // the disk's reserve: looked at every 5 s while the store is open, every 1 s while below it
    // (recording resumes by itself), and at once when a write failed - a full disk is then one
    // cause, not a failed write and then the reserve
    void check_reserve(bool now) {
        if (!st.db) return;
        const int64_t ts = steady_ms();
        if (!now && ts - last_free_check < (disk_low ? 1000 : 5000)) return;
        last_free_check = ts;
        const int64_t fr = look_free();
        const bool low = fr < RESERVE_BYTES;
        if (g_by_time.load() && fr < RESERVE_BYTES + KEEP_DISK_SLACK) limit_dirty = true;   // (W24: By time's disk rule - bound())
        if (low != disk_low) {
            disk_low = low;
            werr.clear();   // (a write that failed before is the same cause; the next commit tells)
            set_err();
        }
    }

    bool commit() {
        if (batch.empty() || sb) return true;   // (the sandbox: what came before it waits for its end)
        if (!st.db) {
            g_dropped_chunks.fetch_add(batch.size(), std::memory_order_relaxed);
            batch.clear();
            return false;
        }
        if (disk_low) {
            g_dropped_chunks.fetch_add(batch.size(), std::memory_order_relaxed);
            batch.clear();
            return false;
        }
        // (the counters: what this commit takes in the store - its pages, SQLite's own included -, the rate's source)
        const int64_t u0 = st.used_bytes();
        bool ok = st.exec("BEGIN IMMEDIATE");
        for (auto& [tr, c] : batch) {
            if (!ok) break;
            ok = st.insert(tr, std::move(c));
        }
        if (ok) ok = st.exec("COMMIT");
        if (ok) {
            g_wpos.store(std::max(g_wpos.load(), static_cast<int64_t>(sqlite3_last_insert_rowid(st.db))));
            const int64_t w = st.used_bytes() - u0;
            std::lock_guard<std::mutex> lk(s_mu);
            g_st.wrote += std::max<int64_t>(0, w);
            g_st.last_w_s = wall_ms() / 1000;
        }
        if (!ok) {
            const std::string e = st.db ? sqlite3_errmsg(st.db) : "?";
            st.exec("ROLLBACK");
            g_dropped_chunks.fetch_add(batch.size(), std::memory_order_relaxed);
            werr = "writing " + std::string(DB_FILE) + " failed: " + e;
            check_reserve(true);
        } else {
            werr.clear();
        }
        batch.clear();
        set_err();
        limit_dirty = true;
        return ok;
    }

    // (the envelope) the dirty minutes' env_min rows made again from their chunks - the newest ENDED minutes first (what
    // was just recorded, then a store from before, back in time), at most ENV_PASS_MS of work and ENV_PASS_MAX minutes
    // a pass, in a transaction of their own (the recording's commit never waits for it beyond one pass).
    // (2026-12-15, the review) Only minutes that have ended: the minute being recorded stays dirty until `final` (or the
    // wall clock less ENV_RIPE_MS) is past its end, so its row is written once, not at every commit - the trigger's
    // INSERT OR IGNORE of a minute already dirty writes nothing. Before, each second's commit dirtied the minute and the
    // pass wrote its row and removed it from env_dirty again: +36 - 48 % on the store's WAL bytes (SD-card writes). A
    // reader makes the minutes not ended yet from their chunks (at most a minute or two a track). A pass's cost does
    // not grow with the backlog: the dirty minutes are taken through env_dirty_m, and the backlog is never counted
    int64_t env_from = 0, env_done = 0;   // (a backlog being indexed: when it began, the minutes made - the log line)
    bool env_more = false;                // (the last pass left ended dirty minutes)
    void env_pass() {
        if (!st.db || sb || disk_low || !st.env_q) return;
        const int64_t t0 = steady_ms();
        // (the minutes before this one have ended: no chunk below `final` is still to come)
        const int64_t ripe = env_fdiv(std::max(g_final.load(), wall_ms() - ENV_RIPE_MS), ENV_MIN_MS);
        std::vector<std::pair<int64_t, int64_t>> dm;
        sqlite3_reset(st.env_q);
        sqlite3_bind_int64(st.env_q, 1, ripe);
        sqlite3_bind_int64(st.env_q, 2, ENV_PASS_MAX);
        while (sqlite3_step(st.env_q) == SQLITE_ROW) dm.push_back({sqlite3_column_int64(st.env_q, 0), sqlite3_column_int64(st.env_q, 1)});
        sqlite3_reset(st.env_q);
        if (dm.empty()) {
            env_indexed();
            return;
        }
        if (!env_more) {
            env_from = t0;
            env_done = 0;
        }
        if (!st.exec("BEGIN IMMEDIATE")) return;
        bool ok = true;
        size_t done = 0;
        for (const auto& [tr, m] : dm) {
            ok = env_make(tr, m);
            sqlite3_reset(st.env_done);
            sqlite3_bind_int64(st.env_done, 1, tr);
            sqlite3_bind_int64(st.env_done, 2, m);
            ok = ok && sqlite3_step(st.env_done) == SQLITE_DONE;
            sqlite3_reset(st.env_done);
            if (ok) done++;
            if (!ok || steady_ms() - t0 >= ENV_PASS_MS) break;
        }
        if (ok) ok = st.exec("COMMIT");
        if (!ok) {
            st.exec("ROLLBACK");
            done = 0;
        }
        env_done += static_cast<int64_t>(done);
        env_more = true;
        // (all the ended dirty minutes taken and made: the backlog is done)
        if (ok && done == dm.size() && static_cast<int64_t>(dm.size()) < ENV_PASS_MAX) env_indexed();
    }
    // a minute's env_min row made from its chunks (format 2), or removed when it has no audio - in the caller's transaction
    bool env_make(int64_t tr, int64_t m) {
        EnvMin em;
        if (!env_minute(st.env_ch, tr, m, &em)) return false;
        const bool any = em.any();
        uint8_t row[ENV_ROW2];
        if (any) em.row(row);
        sqlite3_stmt* w = any ? st.env_put : st.env_rm;
        sqlite3_reset(w);
        sqlite3_bind_int64(w, 1, tr);
        sqlite3_bind_int64(w, 2, m);
        if (any) sqlite3_bind_blob(w, 3, row, ENV_ROW2, SQLITE_STATIC);
        const bool ok = sqlite3_step(w) == SQLITE_DONE;
        sqlite3_reset(w);
        return ok;
    }
    // (2026-12-16, format 2) the rows of format 1 (an upgraded store: meta env_up, a cursor per track - the minutes below
    // it are still to look at) made again with their means, after the dirty minutes and within what they left of the
    // same budget (ENV_PASS_MS, at most ENV_PASS_MAX rows looked at), in a transaction of their own that moves the
    // cursors too: the newest first - each step takes the track whose cursor is newest -, a row already in format 2
    // (made by the dirty pass) only passed over, a dirty minute left to the dirty pass. Its cost does not grow with the
    // backlog (an index range a step); a restart goes on from the cursors; the log says when it is done and how long
    std::map<int64_t, int64_t> up_cur;   // track -> the minute bound (exclusive) still to look below
    bool up_read = false;                // (up_cur read from meta since the store was opened)
    int64_t up_from = 0, up_done = 0;
    void env_up_pass(int64_t t0) {
        if (!st.db || sb || disk_low || !st.env_upq) return;
        if (!up_read) {
            up_read = true;
            up_cur.clear();
            const std::string v = Store::text(st.db, "SELECT value FROM meta WHERE key='env_up'");
            for (size_t p = 0; p < v.size();) {
                size_t e = v.find(',', p);
                if (e == std::string::npos) e = v.size();
                const std::string it = v.substr(p, e - p);
                const size_t c = it.find(':');
                int64_t tr = 0, m = 0;
                auto num = [](const std::string& x, int64_t* o) {
                    const auto r = std::from_chars(x.data(), x.data() + x.size(), *o);
                    return !x.empty() && r.ec == std::errc() && r.ptr == x.data() + x.size();
                };
                if (c != std::string::npos && num(it.substr(0, c), &tr) && num(it.substr(c + 1), &m)) up_cur[tr] = m;
                p = e + 1;
            }
            up_from = steady_ms();
            up_done = 0;
        }
        if (up_cur.empty() || ENV_PASS_MS - (steady_ms() - t0) <= 0) return;
        if (!st.exec("BEGIN IMMEDIATE")) return;
        auto cur = up_cur;
        bool ok = true;
        int64_t looked = 0, made = 0;
        while (ok && !cur.empty() && looked < ENV_PASS_MAX && steady_ms() - t0 < ENV_PASS_MS) {
            auto it = std::max_element(cur.begin(), cur.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
            const int64_t tr = it->first;
            std::vector<std::pair<int64_t, int>> rows;
            sqlite3_reset(st.env_upq);
            sqlite3_bind_int64(st.env_upq, 1, tr);
            sqlite3_bind_int64(st.env_upq, 2, it->second);
            sqlite3_bind_int64(st.env_upq, 3, std::min<int64_t>(64, ENV_PASS_MAX - looked));
            int rc;
            while ((rc = sqlite3_step(st.env_upq)) == SQLITE_ROW) rows.push_back({sqlite3_column_int64(st.env_upq, 0), sqlite3_column_int(st.env_upq, 1)});
            sqlite3_reset(st.env_upq);
            ok = rc == SQLITE_DONE;
            if (!ok) break;
            if (rows.empty()) {
                cur.erase(it);   // (this track's rows all looked at)
                continue;
            }
            for (const auto& [m, len] : rows) {
                looked++;
                if (len < ENV_ROW2) {
                    sqlite3_reset(st.env_isd);
                    sqlite3_bind_int64(st.env_isd, 1, tr);
                    sqlite3_bind_int64(st.env_isd, 2, m);
                    const int r2 = sqlite3_step(st.env_isd);
                    sqlite3_reset(st.env_isd);
                    ok = r2 == SQLITE_ROW || r2 == SQLITE_DONE;
                    if (ok && r2 == SQLITE_DONE) {
                        ok = env_make(tr, m);
                        made++;
                    }
                }
                if (!ok) break;
                it->second = m;
                if (steady_ms() - t0 >= ENV_PASS_MS) break;
            }
        }
        if (ok) {
            std::string v;
            for (const auto& [tr, m] : cur) v += (v.empty() ? "" : ",") + std::to_string(tr) + ":" + std::to_string(m);
            sqlite3_stmt* w = st.env_upd;
            sqlite3_reset(w);
            sqlite3_bind_text(w, 1, v.c_str(), -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(w) == SQLITE_DONE;
            sqlite3_reset(w);
        }
        if (ok) ok = st.exec("COMMIT");
        if (!ok) {
            st.exec("ROLLBACK");
            return;
        }
        up_cur.swap(cur);
        up_done += made;
        if (up_cur.empty()) {
            st.exec("DELETE FROM meta WHERE key='env_up'");
            std::cout << "Bearing audio: the envelope's minutes made again with their mean level (" << up_done << " minutes in "
                      << (steady_ms() - up_from) / 1000 << " s)" << std::endl;
        }
    }
    // (an older store's index: said when it is complete)
    void env_indexed() {
        if (env_more && env_done > 1000)
            std::cout << "Bearing audio: the envelope of the audio recorded before it is indexed (" << env_done << " minutes in "
                      << (steady_ms() - env_from) / 1000 << " s)" << std::endl;
        env_more = false;
    }

    // the size limit: the oldest chunks (any track) until the used bytes are
    // under TRIM_TO of it; never the newest PROTECT_MS; at most TRIM_BATCHES
    // transactions a pass (the next pass goes on)
    // (W24, By time - set_time_rule: no size limit; the chunks that end before the cut go - the bearings' oldest kept
    // second, or the disk's cut second: fix round 1, ONE shortfall for both stores, decided by the bearing rotation
    // - bearing_rotate.cpp disk_cut; the disk tight: the free pages go back to the file system, a step at a time)
    void bound() {
        if (!st.db || !limit_dirty || sb) return;   // (the sandbox's limit never acts on the store)
        limit_dirty = false;
        const bool timed = g_by_time.load();
        const int64_t limit = timed ? INT64_MAX : static_cast<int64_t>(g_mb.load() * 1e6);
        int64_t used = st.used_bytes();
        const bool disk = timed && g_cut_disk.load();
        if (timed && g_tight.load()) spare_back();
        const int64_t cut = timed ? g_keep_cut_ms.load() : 0;
        const bool cut_due = cut > 0 && Store::scalar(st.db, "SELECT IFNULL(MIN(t), 0) FROM chunks") < cut;
        if (used <= limit && !cut_due) return;
        const int64_t target = used > limit ? static_cast<int64_t>(TRIM_TO * static_cast<double>(limit)) : used;
        const int64_t newest = Store::scalar(st.db, "SELECT MAX(t_end) FROM chunks WHERE t >= (SELECT MAX(t) FROM chunks) - 1000");
        // (W24 round 2) a zip being written on (BRG_REC_APPEND) takes its audio from the store at every commit, from its
        // load on: none of that goes - by the size limit, By time or the disk (the reserve's stop is the last word)
        const int64_t pin = brec::audio_pin_ms();
        const int64_t keep_from = pin > 0 ? std::min(newest - PROTECT_MS, pin - APPEND_PIN_MARGIN_MS) : newest - PROTECT_MS;
        int64_t deleted = 0;
        bool more = false;
        for (int pass = 0; pass < TRIM_BATCHES; pass++) {
            // (an estimate of what a batch frees; the used bytes are measured after it)
            std::vector<int64_t> ids, trs;
            int64_t est = 0;
            {
                sqlite3_stmt* q = nullptr;
                if (sqlite3_prepare_v2(st.db, "SELECT id, t_end, length(data), track FROM chunks ORDER BY t LIMIT ?", -1, &q, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int64(q, 1, TRIM_BATCH);
                    while (sqlite3_step(q) == SQLITE_ROW) {
                        const int64_t te = sqlite3_column_int64(q, 1);
                        if (te > keep_from) break;   // the protected newest audio (and all after it)
                        if (!(used - est > target) && !(cut > 0 && te <= cut)) break;   // (oldest first: the first one kept ends it)
                        ids.push_back(sqlite3_column_int64(q, 0));
                        est += sqlite3_column_int64(q, 2) + 64;
                        const int64_t tr = sqlite3_column_int64(q, 3);
                        if (std::find(trs.begin(), trs.end(), tr) == trs.end()) trs.push_back(tr);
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
            // (the envelope's minutes before the oldest chunk left - of any track - go in the same transaction: the size
            // measured next counts no envelope of audio already gone, so the limit trims no more audio than it must)
            if (ok && st.env_q) {
                const int64_t m0 = env_fdiv(Store::scalar(st.db, "SELECT MIN(t) FROM chunks"), 60000);
                for (int64_t tr : trs) {
                    const std::string w = " WHERE track=" + std::to_string(tr) + " AND m<" + std::to_string(m0);
                    ok = ok && st.exec(("DELETE FROM env_min" + w).c_str()) && st.exec(("DELETE FROM env_dirty" + w).c_str());
                }
            }
            if (ok) ok = st.exec("COMMIT");
            if (!ok) {
                st.exec("ROLLBACK");
                break;
            }
            deleted += static_cast<int64_t>(ids.size());
            used = st.used_bytes();
            more = pass + 1 == TRIM_BATCHES;
        }
        if (used > target || more) limit_dirty = true;   // (more next pass)
        if (deleted) {
            std::lock_guard<std::mutex> lk(s_mu);
            g_st.cut_s = wall_ms() / 1000;
            if (disk) g_st.disk_s = g_st.cut_s;
        }
        if (deleted) {
            if (timed && g_tight.load()) spare_back();
            else give_back(timed ? std::max<int64_t>(used, 1) : limit);
        }
        stats(true);
    }
    // (fix round 1) a tight disk, By time: every free page back to the file system, 256 a step with a passive
    // checkpoint between (the WAL stays small) - the bearing rotation counted them as room
    void spare_back() {
        for (int i = 0; i < 400; i++) {
            const int64_t fl = Store::scalar(st.db, "PRAGMA freelist_count");
            if (fl <= 0) break;
            st.exec("PRAGMA incremental_vacuum(256)");
            sqlite3_wal_checkpoint_v2(st.db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
            if (Store::scalar(st.db, "PRAGMA freelist_count") >= fl) break;
        }
    }
    // free pages past a tenth of the limit go back to the file system (a lowered limit, a deletion)
    void give_back(int64_t limit) {
        const int64_t ps = Store::scalar(st.db, "PRAGMA page_size"), fl = Store::scalar(st.db, "PRAGMA freelist_count");
        if (ps <= 0 || fl * ps <= limit / 10) return;
        back_to = limit / 20 / ps;
        back_step();
    }
    int64_t back_to = -1;   // free pages to keep, the rest being given back (-1: nothing to do)
    void back_step() {      // (a part of it each turn of the writer; a store being packed: its copy has none)
        if (back_to >= 0 && (!st.db || !sqspace::give_back(st.db, back_to, 300))) back_to = -1;
    }

    // a deletion: the audio before `cut` (and `and_where`) goes - a chunk across
    // the cut keeps its packets from the cut on (a run start then)
    void delete_before(const std::string& and_where, int64_t cut) {
        ensure_open(false);
        if (!st.db) return;
        commit();
        bool ok = st.exec("BEGIN IMMEDIATE") && st.exec(("DELETE FROM chunks WHERE t_end <= " + std::to_string(cut) + and_where).c_str());
        // (the envelope: the minutes wholly before the cut's have no chunk of those tracks left - their rows go now, not
        // one by one through env_dirty; the cut's own minutes stay dirty and are made again)
        if (ok) {
            const std::string m = std::to_string(std::max<int64_t>(0, (cut - FRAME_MS * CHUNK_PACKETS) / ENV_MIN_MS));
            ok = st.exec(("DELETE FROM env_min WHERE m < " + m + and_where).c_str()) && st.exec(("DELETE FROM env_dirty WHERE m < " + m + and_where).c_str());
        }
        if (ok) {
            sqlite3_stmt* q = nullptr;
            struct Across {
                int64_t id, t;
                int n, flags;
                std::string data, env, rms;
            };
            std::vector<Across> ac;
            const std::string sql = "SELECT id, t, n, flags, data, env, rms FROM chunks WHERE t < " + std::to_string(cut) + " AND t_end > " + std::to_string(cut) + and_where;
            if (sqlite3_prepare_v2(st.db, sql.c_str(), -1, &q, nullptr) == SQLITE_OK) {
                while (sqlite3_step(q) == SQLITE_ROW) {
                    Across a;
                    a.id = sqlite3_column_int64(q, 0);
                    a.t = sqlite3_column_int64(q, 1);
                    a.n = sqlite3_column_int(q, 2);
                    a.flags = sqlite3_column_int(q, 3);
                    const void* d = sqlite3_column_blob(q, 4);
                    a.data.assign(static_cast<const char*>(d), static_cast<size_t>(sqlite3_column_bytes(q, 4)));
                    a.env = Store::col_blob(q, 5);
                    a.rms = Store::col_blob(q, 6);
                    ac.push_back(std::move(a));
                }
            } else {
                ok = false;
            }
            if (q) sqlite3_finalize(q);
            for (auto& a : ac) {
                const std::vector<size_t> at = packet_offsets(a.data, a.n);
                const int n = static_cast<int>(at.size()) - 1;
                const int k = static_cast<int>(std::clamp<int64_t>((cut - a.t + FRAME_MS - 1) / FRAME_MS, 1, n));
                const std::string rest = a.data.substr(at[static_cast<size_t>(k)]);
                sqlite3_reset(st.upd);
                sqlite3_bind_int64(st.upd, 1, a.t + static_cast<int64_t>(k) * FRAME_MS);
                sqlite3_bind_int64(st.upd, 2, a.flags | FLAG_RUN_START);
                sqlite3_bind_int64(st.upd, 3, n - k);
                sqlite3_bind_blob(st.upd, 4, rest.data(), static_cast<int>(rest.size()), SQLITE_TRANSIENT);
                Store::bind_env(st.upd, 5, env_slice(a.env, a.n, k, n));
                Store::bind_env(st.upd, 6, env_slice(a.rms, a.n, k, n));
                sqlite3_bind_int64(st.upd, 7, a.id);
                ok = ok && sqlite3_step(st.upd) == SQLITE_DONE;
            }
        }
        if (ok) ok = st.exec("COMMIT");
        if (!ok) {
            st.exec("ROLLBACK");
            std::cerr << "Bearing audio: deleting audio failed: " << sqlite3_errmsg(st.db) << std::endl;
        } else {
            give_back(static_cast<int64_t>(g_mb.load() * 1e6));
        }
        stats(true);
        std::lock_guard<std::mutex> lk(s_mu);
        st_changed();
    }

    // (recordings, 2026-12-18) a recording deleted: the audio of [a, b) ms goes, of every track - a packet belongs to the
    // recording its start is in. A chunk across a keeps its packets before a (its end moves), one across b its packets
    // from b on (a run start then, as delete_before's), one across both becomes the two.
    // (round 4, 2026-12-18) In steps, each one transaction of at most DEL_STEP_MS of work: the chunks wholly inside go
    // DEL_BATCH at a time from the span's start, the writer's own work (the live chunks, their commit) between steps;
    // the step that finds none left cuts the chunks across the edges. Every step is complete when it commits and the
    // next one goes on from what the store holds: a delete cut off (a stop, a crash) is done again from its start.
    // 1: more to do, 0: done, -1: failed (*err: the cause, read before the ROLLBACK), 2: not now (no store open)
    static constexpr int64_t DEL_STEP_MS = 100;
    static constexpr int DEL_BATCH = 100;
    static std::string db_words(sqlite3* db) {
        const int rc = db ? sqlite3_errcode(db) & 0xff : SQLITE_ERROR;
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) return "the audio store is in use by another program (locked)";
        if (rc == SQLITE_FULL) return "the disk is full - free some room, then Delete";
        if (rc == SQLITE_IOERR) return "the disk could not be written (an I/O error)";
        if (rc == SQLITE_READONLY) return "the audio store cannot be written (read-only) - make it and its folder writable, then Delete";
        if (rc == SQLITE_CORRUPT || rc == SQLITE_NOTADB) return "the audio store is damaged";
        return std::string("the audio store could not be changed (") + (db ? sqlite3_errmsg(db) : "not open") + ")";
    }
    int delete_span_step(int64_t a, int64_t b, std::string* err, int* pct, int64_t* longest, bool* removed) {
        ensure_open(false);
        if (!st.db) return 2;
        commit();
        const int64_t c0 = sqlite3_total_changes(st.db);   // (round 5, N1: did this step remove anything)
        // (another program's lock: waited for 100 ms at most - then the step fails and the writer goes on - not the
        // store's own 2 s; Store::open's wait set back after)
        struct Busy {
            sqlite3* db;
            explicit Busy(sqlite3* d) : db(d) { sqlite3_busy_timeout(db, 100); }
            ~Busy() { sqlite3_busy_timeout(db, 2000); }
        } busy(st.db);
        const auto t0 = std::chrono::steady_clock::now();
        auto took = [&] {
            const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (longest) *longest = std::max(*longest, ms);
        };
        // (round 4, V2: a disk too full to record - less than RESERVE_BYTES free - one batch a step, then some freed
        // pages given back and the WAL checkpointed, so the delete needs little more room than the WAL has and frees
        // room as it goes)
        const bool tight = free_bytes() < RESERVE_BYTES;
        auto breathe = [&] {
            if (!tight) return;
            st.exec("PRAGMA incremental_vacuum(256)");
            sqlite3_wal_checkpoint_v2(st.db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
        };
        if (!st.exec("BEGIN IMMEDIATE")) {
            *err = db_words(st.db);
            took();
            return -1;
        }
        bool ok = true, more = false;
        std::string why;   // (a failure's words, taken when it happens: a later finalize sets them back)
        {
            sqlite3_stmt *sel = nullptr, *del = nullptr;
            ok = sqlite3_prepare_v2(st.db, "SELECT id, t FROM chunks WHERE t >= ?1 AND t < ?2 AND t_end <= ?2 ORDER BY t LIMIT ?3", -1, &sel, nullptr) == SQLITE_OK &&
                 sqlite3_prepare_v2(st.db, "DELETE FROM chunks WHERE id = ?", -1, &del, nullptr) == SQLITE_OK;
            while (ok) {
                std::vector<std::pair<int64_t, int64_t>> ids;
                sqlite3_bind_int64(sel, 1, a);
                sqlite3_bind_int64(sel, 2, b);
                sqlite3_bind_int(sel, 3, DEL_BATCH);
                int rc;
                while ((rc = sqlite3_step(sel)) == SQLITE_ROW) ids.push_back({sqlite3_column_int64(sel, 0), sqlite3_column_int64(sel, 1)});
                sqlite3_reset(sel);
                ok = rc == SQLITE_DONE;
                if (!ok) why = db_words(st.db);
                if (!ok || ids.empty()) break;
                for (const auto& [id, t] : ids) {
                    sqlite3_reset(del);
                    sqlite3_bind_int64(del, 1, id);
                    if (sqlite3_step(del) != SQLITE_DONE) {
                        why = db_words(st.db);
                        ok = false;
                        break;
                    }
                    if (std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(DEL_STEP_MS)) break;   // (the rest: next step)
                }
                if (pct && b > a) *pct = static_cast<int>(std::clamp<int64_t>((ids.back().second - a) * 100 / (b - a), 0, 99));
                if (tight || std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(DEL_STEP_MS)) {
                    more = true;
                    break;
                }
            }
            if (sel) sqlite3_finalize(sel);
            if (del) sqlite3_finalize(del);
        }
        if (more && ok) {
            ok = st.exec("COMMIT");
            if (!ok) {
                *err = db_words(st.db);
                st.exec("ROLLBACK");
            } else {
                if (sqlite3_total_changes(st.db) != c0) *removed = true;
                breathe();
            }
            took();
            return ok ? 1 : -1;
        }
        // (none wholly inside left: the chunks across the edges, in this step's transaction)
        const std::string A = std::to_string(a), B = std::to_string(b);
        struct Across {
            int64_t id, track, t, t_end, run, hz;
            int n, flags;
            std::string data, env, rms;
        };
        std::vector<Across> ac;
        if (ok) {
            sqlite3_stmt* q = nullptr;
            // (a chunk starting in the span and ending after it; one starting before it and ending in or after it)
            const std::string sql = "SELECT id, track, t, t_end, run, hz, n, flags, data, env, rms FROM chunks WHERE t < " + B + " AND t_end > " + A +
                                    " AND NOT (t >= " + A + " AND t_end <= " + B + ")";
            if (sqlite3_prepare_v2(st.db, sql.c_str(), -1, &q, nullptr) == SQLITE_OK) {
                while (sqlite3_step(q) == SQLITE_ROW) {
                    Across x;
                    x.id = sqlite3_column_int64(q, 0);
                    x.track = sqlite3_column_int64(q, 1);
                    x.t = sqlite3_column_int64(q, 2);
                    x.t_end = sqlite3_column_int64(q, 3);
                    x.run = sqlite3_column_int64(q, 4);
                    x.hz = sqlite3_column_int64(q, 5);
                    x.n = sqlite3_column_int(q, 6);
                    x.flags = sqlite3_column_int(q, 7);
                    const void* d = sqlite3_column_blob(q, 8);
                    x.data.assign(static_cast<const char*>(d), static_cast<size_t>(sqlite3_column_bytes(q, 8)));
                    x.env = Store::col_blob(q, 9);
                    x.rms = Store::col_blob(q, 10);
                    ac.push_back(std::move(x));
                }
            } else {
                ok = false;
            }
            if (q) sqlite3_finalize(q);
        }
        for (auto& x : ac) {
            if (!ok) break;
            const std::vector<size_t> at = packet_offsets(x.data, x.n);
            const int n = static_cast<int>(at.size()) - 1;
            if (n <= 0) continue;
            // packets [0, ka) start before a; [kb, n) at or after b
            const int ka = static_cast<int>(std::clamp<int64_t>((a - x.t + FRAME_MS - 1) / FRAME_MS, 0, n));
            const int kb = static_cast<int>(std::clamp<int64_t>((b - x.t + FRAME_MS - 1) / FRAME_MS, 0, n));
            const bool head = ka > 0, tail = kb < n;
            if (!head && !tail) {
                ok = st.exec(("DELETE FROM chunks WHERE id = " + std::to_string(x.id)).c_str());
                continue;
            }
            if (head) {
                // the row keeps its packets before a (its end moves to the last one's end)
                const std::string part = x.data.substr(0, at[static_cast<size_t>(ka)]);
                sqlite3_reset(st.upd);
                sqlite3_bind_int64(st.upd, 1, x.t);
                sqlite3_bind_int64(st.upd, 2, x.flags);
                sqlite3_bind_int64(st.upd, 3, ka);
                sqlite3_bind_blob(st.upd, 4, part.data(), static_cast<int>(part.size()), SQLITE_TRANSIENT);
                Store::bind_env(st.upd, 5, env_slice(x.env, x.n, 0, ka));
                Store::bind_env(st.upd, 6, env_slice(x.rms, x.n, 0, ka));
                sqlite3_bind_int64(st.upd, 7, x.id);
                ok = sqlite3_step(st.upd) == SQLITE_DONE &&
                     st.exec(("UPDATE chunks SET t_end = " + std::to_string(std::min(x.t_end, x.t + static_cast<int64_t>(ka) * FRAME_MS)) + " WHERE id = " + std::to_string(x.id)).c_str());
            }
            if (tail && ok) {
                const std::string rest = x.data.substr(at[static_cast<size_t>(kb)]);
                const int64_t t2 = x.t + static_cast<int64_t>(kb) * FRAME_MS;
                if (!head) {
                    sqlite3_reset(st.upd);
                    sqlite3_bind_int64(st.upd, 1, t2);
                    sqlite3_bind_int64(st.upd, 2, x.flags | FLAG_RUN_START);
                    sqlite3_bind_int64(st.upd, 3, n - kb);
                    sqlite3_bind_blob(st.upd, 4, rest.data(), static_cast<int>(rest.size()), SQLITE_TRANSIENT);
                    Store::bind_env(st.upd, 5, env_slice(x.env, x.n, kb, n));
                    Store::bind_env(st.upd, 6, env_slice(x.rms, x.n, kb, n));
                    sqlite3_bind_int64(st.upd, 7, x.id);
                    ok = sqlite3_step(st.upd) == SQLITE_DONE;
                } else {
                    sqlite3_stmt* ins = st.ins;
                    sqlite3_reset(ins);
                    sqlite3_bind_int64(ins, 1, x.track);
                    sqlite3_bind_int64(ins, 2, t2);
                    sqlite3_bind_int64(ins, 3, x.t_end);
                    sqlite3_bind_int64(ins, 4, x.run);
                    sqlite3_bind_int64(ins, 5, x.flags | FLAG_RUN_START | FLAG_MOVED);
                    sqlite3_bind_int64(ins, 6, n - kb);
                    sqlite3_bind_int64(ins, 7, x.hz);
                    sqlite3_bind_blob(ins, 8, rest.data(), static_cast<int>(rest.size()), SQLITE_TRANSIENT);
                    Store::bind_env(ins, 9, env_slice(x.env, x.n, kb, n));
                    Store::bind_env(ins, 10, env_slice(x.rms, x.n, kb, n));
                    ok = sqlite3_step(ins) == SQLITE_DONE;
                }
            }
        }
        if (ok) ok = st.exec("COMMIT");
        if (!ok) {
            *err = !why.empty() ? why : db_words(st.db);   // (before the ROLLBACK: its cause, not the rollback's)
            st.exec("ROLLBACK");
            std::cerr << "Bearing audio: deleting a recording's audio failed: " << *err << std::endl;
        } else {
            if (sqlite3_total_changes(st.db) != c0) *removed = true;
            if (!tight) {
                give_back(static_cast<int64_t>(g_mb.load() * 1e6));
            } else {
                // (a tight disk: given back 256 pages a transaction, each checkpointed, for DEL_STEP_MS - what stays on
                // the free list is used again by the chunks written next)
                const auto tb = std::chrono::steady_clock::now();
                while (Store::scalar(st.db, "PRAGMA freelist_count") > 0 && std::chrono::steady_clock::now() - tb < std::chrono::milliseconds(DEL_STEP_MS)) {
                    const int64_t f0 = Store::scalar(st.db, "PRAGMA freelist_count");
                    breathe();
                    if (Store::scalar(st.db, "PRAGMA freelist_count") >= f0) break;
                }
            }
            if (pct) *pct = 100;
        }
        stats(true);
        took();
        std::lock_guard<std::mutex> lk(s_mu);
        st_changed();
        return ok ? 0 : -1;
    }

    // `final` (section 7): the dsp thread's floor when the queue was taken, and
    // what waits here (for its track, for the commit) - every chunk below it is
    // committed, so a reader that loads it before it reads sees all of them
    // A chunk's insert cuts the older audio it overlaps (the newer wins) by whole packets: the
    // packet that straddles its start goes, and the row it was in is written again without it -
    // so `final` stays a packet (STRADDLE_MS) before every chunk still to be committed (rx4: a
    // run's tail and the next run's pre-roll on the same VFO overlap by the encoder's lookahead
    // and the zero padding; with `final` at the new chunk's start, the old tail's row came back
    // with a new id and an end below that final). The dsp thread's floor keeps FINAL_MARGIN_MS
    void publish_final(double wm) {
        static_assert(FINAL_MARGIN_MS >= STRADDLE_MS, "the floor's margin covers the straddling packet");
        double f = wm;
        for (const auto& [v, p] : pending)
            for (const auto& x : p) f = std::min(f, static_cast<double>(x.c.t - STRADDLE_MS));
        for (const auto& [tr, c] : batch) f = std::min(f, static_cast<double>(c.t - STRADDLE_MS));
        for (const auto& [v, sg] : segs)
            for (const auto& [tr, c] : sg.wait) f = std::min(f, static_cast<double>(c.t - STRADDLE_MS));
        int64_t v = f < 1 ? 0 : static_cast<int64_t>(std::floor(f));
        // (the floor falls when a correction moves the anchors not final yet back - T3b, at most
        // EARLY_MS, which the floor kept in hand: nothing lands below the `final` already given.
        // It goes back only with the wall clock)
        const int64_t off = wall_ms() - steady_ms();
        const int64_t prev = g_final.load();
        if (v < prev && off >= fin_off - static_cast<int64_t>(WALL_STEP_MS)) v = prev;
        fin_off = off;
        g_final.store(v);
    }

    void run() {
        name_thread("baud-store");
        last_commit = steady_ms();
        double wm = -1e300;
        for (;;) {
            std::deque<Chunk> q;
            std::deque<std::function<void(Store&)>> jobs;
            bool stop;
            {
                std::unique_lock<std::mutex> lk(st_mu);
                st_cv.wait_for(lk, std::chrono::milliseconds(pack_state >= 2 ? PACK_WAIT_MS : 200), [] { return !st_jobs.empty() || g_dsp_done.load(); });
                q.swap(st_q);
                jobs.swap(st_jobs);
                wm = g_dsp_floor;   // (every chunk released after it starts at or after it)
                // (only once the dsp thread is done: its last release comes after g_stop)
                stop = g_dsp_done.load();
            }
            const int64_t now = wall_ms();
            {
                // (the sandbox ends at the settings replay after the playback - or at shutdown: what was
                // recorded and deleted before it is the user's)
                const bool was = sb;
                sb = sandboxed() && !stop;
                if (sb) {
                    if (!sandbox_since) sandbox_since = now;
                } else {
                    sandbox_since = 0;
                }
                if (was && !sb) {
                    for (auto& f : deferred) f();
                    deferred.clear();
                }
            }
            {
                bool have = !q.empty() || !batch.empty();
                for (auto& [v, p] : pending) have = have || !p.empty();
                ensure_open(have);
            }
            take(q, now, false);
            check_reserve(false);
            const int64_t ts = steady_ms();
            if (ts - last_commit >= COMMIT_MS || batch.size() >= COMMIT_CHUNKS || stop) {
                commit();
                last_commit = ts;
            }
            for (auto& j : jobs) j(st);
            {
                const int64_t et = steady_ms();
                env_pass();
                env_up_pass(et);   // (format 1 rows made again: what the dirty minutes left of the pass' budget)
            }
            bound();
            back_step();
            stats(false);
            rate_tick();
            segs_idle(false);
            publish_final(wm);
            pack_pass();   // (W9-PACK: a slice of an older store's copy, after the pass' own work)
            if (forced) {   // (the test hook's pass is done)
                forced = false;
                g_forced_done.fetch_add(1);
            }
            if (stop) break;
        }
        // shutdown: what still waits for its track gets a last chance (the bearing
        // history's worker still watches), then it is placed as it stands
        const int64_t until = steady_ms() + SHUTDOWN_WAIT_MS;
        for (;;) {
            std::deque<Chunk> q;
            {
                std::lock_guard<std::mutex> lk(st_mu);
                q.swap(st_q);
            }
            const bool last = steady_ms() > until;
            take(q, wall_ms(), last);
            bool waiting = false;
            for (auto& [v, p] : pending) waiting = waiting || !p.empty();
            if (!waiting || last) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        segs_idle(true);   // (what still waits ends here: short, it is not stored)
        ensure_open(!batch.empty());
        commit();
        if (pack_state == 3) rd_release();
        pk.close_old();   // (W9-PACK: its statements on the store first; the copy goes on at the next start)
        st.close();
        pk.close();
    }
};

Writer* g_writer = nullptr;

// ============================================================================
// the reader: BRG_AUD_Q and the route
// ============================================================================
std::mutex rd_mu;
std::condition_variable rd_cv;
// (W9-PACK) the last step of an older store's copy: 1 the reader is asked to close its connection, 2 it has and waits
// (its questions stay queued) until 0 again (rd_mu)
int g_rd_hold = 0;
void rd_hold() {
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (g_rd_hold == 0) g_rd_hold = 1;
    }
    rd_cv.notify_all();
}
bool rd_held() {
    std::lock_guard<std::mutex> lk(rd_mu);
    return g_rd_hold == 2;
}
void rd_release() {
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        g_rd_hold = 0;
    }
    rd_cv.notify_all();
}
std::map<uint64_t, std::function<void(sqlite3*)>> rd_questions;   // page -> its newest question
std::deque<uint64_t> rd_order;                                     // pages with a question, in order
std::deque<std::function<void(sqlite3*)>> rd_fetches;
// (fix round 1, C8) BRG_HIST_LANES' audio columns: one a page - a newer replaces the one waiting (that question has
// been replaced at the history's queue too) - taken only when no fetch and no BRG_AUD_Q waits
std::map<uint64_t, std::function<void(sqlite3*)>> rd_lanes;
std::deque<uint64_t> rd_lane_order;
// (the envelope, 2026-12-15) BRG_AUD_ENV: one a page - a newer replaces the one waiting (that one gets no answer); taken
// after the BRG_AUD_Q questions, before a download's steps
std::map<uint64_t, std::function<void(sqlite3*)>> rd_envs;
std::deque<uint64_t> rd_env_order;
// a download's steps (fmt=ogg: planned and built in pieces, section 7) - taken only
// when no question and no fetch waits, so a download never holds them up
std::deque<std::function<void(sqlite3*)>> rd_bulk;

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
    constexpr int LANE_TURN = 4;
    int lane_wait = 0;   // (fetches / BRG_AUD_Q answers taken while a lane waited)
    for (;;) {
        std::function<void(sqlite3*)> f;
        {
            std::unique_lock<std::mutex> lk(rd_mu);
            rd_cv.wait(lk, [] {
                return g_rd_hold == 1 || (g_rd_hold == 0 && (!rd_order.empty() || !rd_fetches.empty() || !rd_lane_order.empty() || !rd_env_order.empty() || !rd_bulk.empty())) ||
                       g_stop.load();
            });
            if (g_stop.load() && !g_running.load()) break;
            if (g_rd_hold != 0) {   // (W9-PACK: the store is being replaced - the connection closed, the questions wait)
                if (g_rd_hold == 1) {
                    if (r.db) sqlite3_close(r.db);
                    r.db = nullptr;
                    r.gen = 0;
                    g_rd_hold = 2;
                }
                continue;
            }
            // (fix round 2, C5: a waiting lane gets a turn after LANE_TURN fetches / BRG_AUD_Q answers - a page that
            // keeps fetches queued never starves LANES; one lane read is an index scan of a few tracks)
            const bool lane_turn = !rd_lane_order.empty() && (lane_wait >= LANE_TURN || (rd_fetches.empty() && rd_order.empty() && rd_env_order.empty()));
            if (rd_lane_order.empty()) lane_wait = 0;
            if (!lane_turn && !rd_fetches.empty()) {
                f = std::move(rd_fetches.front());
                rd_fetches.pop_front();
                if (!rd_lane_order.empty()) lane_wait++;
            } else if (lane_turn) {
                lane_wait = 0;
                const uint64_t page = rd_lane_order.front();
                rd_lane_order.pop_front();
                auto it = rd_lanes.find(page);
                if (it == rd_lanes.end()) continue;
                f = std::move(it->second);
                rd_lanes.erase(it);
            } else if (rd_order.empty() && !rd_env_order.empty()) {
                const uint64_t page = rd_env_order.front();
                rd_env_order.pop_front();
                auto it = rd_envs.find(page);
                if (it == rd_envs.end()) continue;
                f = std::move(it->second);
                rd_envs.erase(it);
                if (!rd_lane_order.empty()) lane_wait++;
            } else if (rd_order.empty()) {
                f = std::move(rd_bulk.front());
                rd_bulk.pop_front();
            } else {
                const uint64_t page = rd_order.front();
                rd_order.pop_front();
                auto it = rd_questions.find(page);
                if (it == rd_questions.end()) continue;
                f = std::move(it->second);
                rd_questions.erase(it);
                if (!rd_lane_order.empty()) lane_wait++;
            }
        }
        f(r.get());
    }
    if (r.db) sqlite3_close(r.db);
    // what is still queued gets its answer (the route's: 503)
    std::lock_guard<std::mutex> lk(rd_mu);
    for (auto& f : rd_fetches) f(nullptr);
    rd_fetches.clear();
    for (auto& f : rd_bulk) f(nullptr);
    rd_bulk.clear();
    for (auto& [pg, f] : rd_lanes) f(nullptr);
    rd_lanes.clear();
    rd_lane_order.clear();
    rd_envs.clear();
    rd_env_order.clear();
    rd_questions.clear();
    rd_order.clear();
}

// the runs of a track in [t0, t1): (contiguous stretches merged across gaps < res)
std::string runs_answer(sqlite3* db, uint32_t req, int64_t track, int64_t t0, int64_t t1, int64_t fin) {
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
    o << "{\"brg_aud\":{\"req\":" << req << ",\"track\":" << track << ",\"t0\":" << t0 << ",\"t1\":" << t1 << ",\"res\":" << res << ",\"final\":" << fin << ",\"runs\":[";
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
    gmtime_r(&s, &tmv);   // (Windows: MinGW's, win/posix_compat.h - as the rest of the tree)
    char b[40];
    strftime(b, sizeof b, file ? "%Y%m%dT%H%M%SZ" : "%Y-%m-%dT%H:%M:%SZ", &tmv);
    return b;
}
// --- fmt=ogg in pieces (section 7) ------------------------------------------------
// The chunks' packets, pauses dropped, as one logical stream (pre-skip 0: the
// stamps are the decoded audio's); a page holds whole packets. A download is
// PLANNED first - the chunks it takes (t, n, bytes) and the file's exact size
// (the HTTP length), reading OGG_PLAN_STEP chunks a step - then BUILT a piece
// at a time when the socket has taken the one before. Every step is a short
// read of its own on the reader thread, taken only when no question and no
// fetch waits. A chunk of the plan changed or gone when its piece is built:
// the download ends (the connection closes - never a file other than it said)
struct OggPager {
    uint32_t serial = 0, seq = 2;    // (after the two header pages)
    uint64_t granule = 0;            // 48 kHz samples of the packets so far
    size_t lacing = 0, body = 0;     // the page being filled
    std::vector<std::string> pk;     // ... its packets (built only)
    bool emit = false;
    uint64_t bytes = 0;              // bytes of the pages completed
    std::string out;                 // (built) the pages completed
    void flush(uint8_t flags) {
        if (emit) ogg_page(out, serial, seq, granule, flags, pk);
        bytes += 27 + lacing + body;
        seq++;
        pk.clear();
        lacing = body = 0;
    }
    void add(const char* p, size_t len) {
        const size_t lv = len / 255 + 1;
        if (lacing + lv > 255) flush(0);
        if (emit) pk.emplace_back(p, len);
        lacing += lv;
        body += len;
        granule += 960;
    }
    // a chunk's packets [from, to) (to < 0: to its end)
    void add_chunk(const char* data, size_t size, int n, int from = 0, int to = -1) {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(data);
        size_t o = 0;
        if (to < 0 || to > n) to = n;
        for (int i = 0; i < to && o + 2 <= size; i++) {
            const size_t len = get16(p + o);
            o += 2;
            if (o + len > size) break;
            if (i >= from) add(data + o, len);
            o += len;
        }
    }
};
std::string ogg_head(uint32_t serial, int64_t track, int64_t t_first, int64_t hz) {
    std::string out;
    std::string head = "OpusHead";
    head.push_back(1);
    head.push_back(1);
    put16(head, 0);       // pre-skip
    put32(head, 48000);
    put16(head, 0);
    head.push_back(0);
    ogg_page(out, serial, 0, 0, 0x02, {head});
    char mh[32];
    snprintf(mh, sizeof mh, "%.6f", static_cast<double>(hz) / 1e6);
    std::vector<std::string> tags = {"TITLE=Bearing audio " + std::string(mh) + " MHz", "KRAKEN_MHZ=" + std::string(mh),
                                     "KRAKEN_TRACK=" + std::to_string(track), "KRAKEN_START_UTC=" + utc_text(t_first, false),
                                     "DATE=" + utc_text(t_first, false)};
    std::string tg = "OpusTags";
    const std::string vendor = std::string("kraken_doa bearing audio, ") + opus_get_version_string();
    put32(tg, static_cast<uint32_t>(vendor.size()));
    tg += vendor;
    put32(tg, static_cast<uint32_t>(tags.size()));
    for (const auto& t : tags) {
        put32(tg, static_cast<uint32_t>(t.size()));
        tg += t;
    }
    ogg_page(out, serial, 1, 0, 0, {tg});
    return out;
}
constexpr int OGG_PLAN_STEP = 2000;          // chunks read per planning step (~33 min of audio)
constexpr int64_t OGG_PIECE = 256 * 1024;    // a piece is built up to about this size
}  // namespace

struct OggStream {
    Fetch f;
    struct Key {
        int64_t t;
        int n;
        int64_t len;
        int p0, p1;   // the packets taken [p0, p1) (all but for a recording saved: Fetch::by_start)
        int64_t t_first() const { return t + static_cast<int64_t>(p0) * FRAME_MS; }
    };
    std::vector<Key> keys;           // the plan: the chunks, in order
    int64_t audio_ms = 0, hz = 0, from = 0;
    uint64_t total = 0;              // the file's bytes
    OggPager plan, build;            // (plan: lengths only)
    size_t next = 0;                 // the next key to build
    bool head_sent = false, done = false;
    uint64_t sent = 0;               // bytes built so far
    std::atomic<bool> cancelled{false};
};

namespace {
// one planning step (false: a read error); *more: another step is needed
bool ogg_plan_step(sqlite3* db, OggStream& s, bool* more) {
    *more = false;
    if (!db) return false;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT t, t_end, n, data, hz FROM chunks WHERE track=? AND t>? AND t<? ORDER BY t LIMIT ?", -1, &q, nullptr) !=
        SQLITE_OK) {
        if (q) sqlite3_finalize(q);
        return false;
    }
    sqlite3_bind_int64(q, 1, s.f.track);
    sqlite3_bind_int64(q, 2, s.from);
    sqlite3_bind_int64(q, 3, s.f.t1);
    sqlite3_bind_int64(q, 4, OGG_PLAN_STEP);
    int rows = 0, rc;
    while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
        rows++;
        const int64_t t = sqlite3_column_int64(q, 0), te = sqlite3_column_int64(q, 1);
        s.from = t;
        const int n = sqlite3_column_int(q, 2);
        if (te <= s.f.t0 || n <= 0 || n > CHUNK_PACKETS) continue;   // (as read_chunks)
        // (a recording saved: each packet with the recording its start is in - as delete_span cuts a chunk)
        int p0 = 0, p1 = n;
        if (s.f.by_start) {
            if (t < s.f.t0) p0 = static_cast<int>((s.f.t0 - t + FRAME_MS - 1) / FRAME_MS);
            if (t + static_cast<int64_t>(n) * FRAME_MS > s.f.t1) p1 = static_cast<int>(std::min<int64_t>(n, (s.f.t1 - t + FRAME_MS - 1) / FRAME_MS));
            if (p1 <= p0) continue;
        }
        if (s.audio_ms + static_cast<int64_t>(p1 - p0) * FRAME_MS > OGG_MAX_MS) {
            s.audio_ms = OGG_MAX_MS + 1;   // (413)
            break;
        }
        const char* d = static_cast<const char*>(sqlite3_column_blob(q, 3));
        const int64_t len = sqlite3_column_bytes(q, 3);
        if (s.keys.empty()) s.hz = sqlite3_column_int64(q, 4);
        s.keys.push_back({t, n, len, p0, p1});
        s.audio_ms += static_cast<int64_t>(p1 - p0) * FRAME_MS;
        s.plan.add_chunk(d, static_cast<size_t>(len), n, p0, p1);
    }
    sqlite3_finalize(q);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
    *more = rows == OGG_PLAN_STEP && s.audio_ms <= OGG_MAX_MS;
    return true;
}
// the next piece (false: the store changed under the plan, or a read error)
bool ogg_build_step(sqlite3* db, OggStream& s, std::string* piece) {
    if (!db || s.done) return false;
    if (!s.head_sent) {
        *piece = ogg_head(s.build.serial, s.f.track, s.keys.front().t_first(), s.hz);
        s.head_sent = true;
    }
    // (this piece's chunks: about OGG_PIECE bytes, at most a planning step's)
    const size_t from = s.next;
    size_t to = from;
    for (int64_t est = 0; to < s.keys.size() && to - from < static_cast<size_t>(OGG_PLAN_STEP) && est < OGG_PIECE; to++) est += s.keys[to].len;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT t, n, data FROM chunks WHERE track=? AND t>=? AND t<=? ORDER BY t", -1, &q, nullptr) != SQLITE_OK) {
        if (q) sqlite3_finalize(q);
        return false;
    }
    sqlite3_bind_int64(q, 1, s.f.track);
    sqlite3_bind_int64(q, 2, s.keys[from].t);
    sqlite3_bind_int64(q, 3, s.keys[to - 1].t);
    bool ok = true;
    size_t k = from;
    while (ok && k < to && sqlite3_step(q) == SQLITE_ROW) {
        const int64_t t = sqlite3_column_int64(q, 0);
        if (t < s.keys[k].t) continue;   // (a chunk written since the plan: not in it)
        const int n = sqlite3_column_int(q, 1);
        const int64_t len = sqlite3_column_bytes(q, 2);
        if (t != s.keys[k].t || n != s.keys[k].n || len != s.keys[k].len) {   // (one of the plan's is gone or changed)
            ok = false;
            break;
        }
        s.build.add_chunk(static_cast<const char*>(sqlite3_column_blob(q, 2)), static_cast<size_t>(len), n, s.keys[k].p0, s.keys[k].p1);
        k++;
    }
    sqlite3_finalize(q);
    if (!ok || k < to) return false;
    s.next = to;
    if (s.next == s.keys.size()) {
        s.build.flush(0x04);
        s.done = true;
    }
    *piece += s.build.out;
    s.build.out.clear();
    s.sent += piece->size();
    return s.sent <= s.total && (!s.done || s.sent == s.total);
}

}  // namespace

// ============================================================================
// public
// ============================================================================
Stamp stream_stamp(uint64_t seq, uint32_t samples, std::chrono::steady_clock::time_point arrival, bool reanchor) {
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
    const double dur = samples * 1000.0 / static_cast<double>(SAMPLE_RATE);
    Stamp s;
    {
        std::lock_guard<std::mutex> lk(ck_mu);
        Clock& c = g_ck;
        // a new epoch: the first packet, heimdall calibrating (its flushes drop
        // samples), a packet number jump whose arrival is far off its count (a
        // reconnect, heimdall restarted). Packets lost after they arrived (a full
        // queue, a stale one): the count goes on by them
        bool fresh = !c.init || reanchor;
        double pos = c.next;
        if (!fresh && seq != c.seq + 1) {
            const double p2 = c.next + static_cast<double>(seq - c.seq - 1) * c.last_dur;
            if (seq > c.seq && std::fabs(a - (p2 + dur) - c.a_ref) < GAP_FAR_MS) pos = p2;
            else fresh = true;
        }
        if (fresh) {
            finalize(c, true);
            c.epoch++;
            c.fin_init = false;
            pos = 0;
            c.a_ref = a - dur;
            c.init = true;
            c.starting = true;
        } else {
            // the reference: the earliest arrivals, later ones by the creep at most (losses come by the episodes)
            c.a_ref = std::min(c.a_ref + std::max(0.0, a - c.last_a) * CREEP_PPM * 1e-6, a - (pos + dur));
        }
        PktRec p;
        p.seq = seq;
        p.pos = pos;
        p.dur = dur;
        p.a = a;
        p.obs = a - (pos + dur);
        p.off = off;
        c.win.push_back(p);
        const size_t idx = c.popped + c.win.size() - 1;
        while (!c.minq.empty() && win_at(c, c.minq.back()).obs >= p.obs) c.minq.pop_back();
        c.minq.push_back(idx);
        c.newest = pos + dur;
        c.newest_off = off;
        catchup_step(c);
        if (c.newest >= EPOCH_HOLD_MS && !c.cu) c.starting = false;   // (never again this epoch: `final` does not go back)
        episode_step(c);
        finalize(c, false);
        c.seq = seq;
        c.next = pos + dur;
        c.last_dur = dur;
        c.last_a = a;
        s.epoch = c.epoch;
        s.pos = pos;
    }
    g_stream_steady.store(std::max<int64_t>(1, steady_ms()));
    if (g_running.load(std::memory_order_relaxed) && g_on.load(std::memory_order_relaxed)) {
        // (a tick: the dsp thread ends a run by the stream's position - no VFO fed, the gates closed)
        In tk;
        tk.vfo = -1;
        tk.epoch = s.epoch;
        tk.pos = s.pos + dur;
        push_in(std::move(tk), 0, 0);
    }
    return s;
}

void start() {
    if (g_running.load()) return;
    g_stop = false;
    g_dsp_done = false;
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
    // the dsp thread ends its runs (their chunks released), then the writer
    // writes everything, then the reader goes
    g_stop = true;
    in_cv.notify_all();
    if (dsp_thr.joinable()) dsp_thr.join();
    {
        std::lock_guard<std::mutex> lk(st_mu);
        g_dsp_done = true;
    }
    st_cv.notify_all();
    if (store_thr.joinable()) store_thr.join();
    rd_cv.notify_all();
    if (read_thr.joinable()) read_thr.join();
    if (g_ckpt_n.load())
        std::cout << "Bearing audio: " << g_ckpt_n.load() << " checkpoints of the store since the start, "
                  << g_ckpt_ms.load() / g_ckpt_n.load() << " ms on average, the longest " << g_ckpt_max.load() << " ms" << std::endl;
}

void settings_restored() {
    // (a replay outside a playback ends the sandbox: the user's settings are in force again)
    if (!playback::active()) g_restore_gen.fetch_add(1);
    g_restored = true;
}

void settings_replay_begins() {
    // the test hook (KRAKEN_BAUD_TEST_WINDOW=1): one whole writer pass - with a
    // trim pass asked for - runs now, before the replay; after a playback that is
    // inside the window where the sandbox's settings are still in force
    static const bool on = [] {
        const char* e = std::getenv("KRAKEN_BAUD_TEST_WINDOW");
        return e && *e == '1';
    }();
#ifdef BAUD_TEST
    if (!on && !test::window) return;
#else
    if (!on) return;
#endif
    if (!g_running.load()) return;
    const uint64_t before = g_forced_done.load();
    {
        std::lock_guard<std::mutex> lk(st_mu);
        st_jobs.push_back([](Store&) {
            if (!g_writer) return;
            g_writer->limit_dirty = true;
            g_writer->forced = true;
        });
    }
    st_cv.notify_one();
    for (int i = 0; i < 5000 && g_forced_done.load() == before && g_running.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void set_enabled(bool on) {
    (void)sandboxed();   // (a command in a playback marks the sandbox even if nothing else looked yet)
    if (g_on.exchange(on) != on) {
        std::lock_guard<std::mutex> lk(s_mu);
        st_changed();
    }
}
bool enabled() { return g_on.load(); }

bool set_max_mb(double mb) {
    if (!is_finite_value(mb) || mb < MIN_MB || mb > MAX_MB) return false;
    (void)sandboxed();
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

void set_time_rule(bool by_time, int64_t cut_ms, bool disk, bool tight) {
    cut_ms = by_time ? std::max<int64_t>(0, cut_ms) : 0;
    g_cut_disk = by_time && disk;
    const bool c = g_tight.exchange(by_time && tight) != (by_time && tight);
    const bool a = g_by_time.exchange(by_time) != by_time;
    const bool b = g_keep_cut_ms.exchange(cut_ms) != cut_ms;
    if (!a && !b && !c && !(by_time && tight)) return;
    if (a) {
        std::lock_guard<std::mutex> lk(s_mu);
        st_changed();
    }
    std::lock_guard<std::mutex> lk(st_mu);
    st_jobs.push_back([](Store&) {
        if (g_writer) g_writer->limit_dirty = true;
    });
    st_cv.notify_one();
}

int64_t stored_bytes() {
    std::lock_guard<std::mutex> lk(s_mu);
    return g_st.bytes;
}
bool disk_items(std::vector<std::pair<int64_t, int64_t>>* per_min, int64_t* spare) {
    per_min->clear();
    *spare = 0;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_busy_timeout(db, 2000);
    auto one = [db](const char* sql) {
        sqlite3_stmt* q = nullptr;
        int64_t v = 0;
        if (sqlite3_prepare_v2(db, sql, -1, &q, nullptr) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW) v = sqlite3_column_int64(q, 0);
        if (q) sqlite3_finalize(q);
        return v;
    };
    const int64_t ps = one("PRAGMA page_size"), pc = one("PRAGMA page_count"), fl = one("PRAGMA freelist_count");
    *spare = fl * ps;
    {
        // (the pages given back but not yet cut from the file - at the next checkpoint - are room too)
        std::error_code ec;
        const auto sz = std::filesystem::file_size(DB_FILE, ec);
        if (!ec) *spare += std::max<int64_t>(0, static_cast<int64_t>(sz) - pc * ps);
        // (a WAL past its 4 MB journal_size_limit: back to it at the next checkpoint)
        const auto wz = std::filesystem::file_size(std::string(DB_FILE) + "-wal", ec);
        if (!ec) *spare += std::max<int64_t>(0, static_cast<int64_t>(wz) - 4194304);
    }
    const int64_t used = (pc - fl) * ps;
    // (the chunks' bytes scaled to the pages they use - the store's 512-byte pages, the indexes, the envelope)
    const int64_t tot = one("SELECT IFNULL(SUM(length(data) + IFNULL(length(rms), 0) + IFNULL(length(env), 0) + 64), 0) FROM chunks");
    const double f = tot > 0 && used > 0 ? std::clamp(static_cast<double>(used) / static_cast<double>(tot), 0.5, 4.0) : 1.0;
    sqlite3_stmt* q = nullptr;
    // (W24 round 2: a zip being written on - its audio from the load on stays, bound(): not offered)
    const int64_t pin = brec::audio_pin_ms();
    const std::string sql = "SELECT t / 60000, SUM(length(data) + IFNULL(length(rms), 0) + IFNULL(length(env), 0) + 64) FROM chunks WHERE t_end <= "
                            "(SELECT IFNULL(MAX(t_end), 0) FROM chunks) - " + std::to_string(PROTECT_MS) +
                            (pin > 0 ? " AND t_end <= " + std::to_string(pin - APPEND_PIN_MARGIN_MS) : std::string()) + " GROUP BY 1 ORDER BY 1";
    bool ok = sqlite3_prepare_v2(db, sql.c_str(), -1, &q, nullptr) == SQLITE_OK;
    int rc = SQLITE_DONE;
    while (ok && (rc = sqlite3_step(q)) == SQLITE_ROW)
        per_min->push_back({sqlite3_column_int64(q, 0) * 60, static_cast<int64_t>(static_cast<double>(sqlite3_column_int64(q, 1)) * f)});
    if (q) sqlite3_finalize(q);
    sqlite3_close(db);
    return ok && rc == SQLITE_DONE;
}

bool set_kbps(int kbps) {
    if (kbps < BRG_AUD_KBPS_MIN || kbps > BRG_AUD_KBPS_MAX) return false;
    (void)sandboxed();
    // (the dsp thread sees it before its next packet - enc_apply; the status says it at once)
    if (g_kbps.exchange(kbps) != kbps) {
        std::lock_guard<std::mutex> lk(s_mu);
        st_changed();
    }
    return true;
}
int kbps() { return g_kbps.load(); }

// Deletions carry a cut through every stage (section 7): the command's wall
// time; what is recorded before it is not written however late it reaches the
// writer, and the file's audio before it goes
// (a deletion made before a playback whose job the writer takes inside the
// sandbox: its cut acts at once, its file part waits for the sandbox's end)
bool delete_all() {
    if (sandboxed()) return false;
    const int64_t cut = wall_ms();
    {
        std::lock_guard<std::mutex> lk(st_mu);
        st_jobs.push_back([cut](Store&) {
            if (!g_writer) return;
            g_writer->cut_all = std::max(g_writer->cut_all, cut);
            g_writer->file_job([cut] {
                g_writer->delete_before("", cut);
                std::cout << "Bearing audio: every recording deleted" << std::endl;
            });
        });
    }
    st_cv.notify_one();
    return true;
}

int64_t oldest_s() {
    std::lock_guard<std::mutex> lk(s_mu);
    return g_st.oldest_s;
}

bool span_bytes(const std::vector<std::pair<int64_t, int64_t>>& spans, std::vector<int64_t>* bytes, const std::atomic<bool>* stop) {
    bytes->assign(spans.size(), 0);
    if (!g_store_gen.load()) return true;   // (no store: nothing held)
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_busy_timeout(db, 2000);
    if (stop)
        sqlite3_progress_handler(db, 20000, [](void* p) -> int { return static_cast<const std::atomic<bool>*>(p)->load() ? 1 : 0; },
                                 const_cast<void*>(static_cast<const void*>(stop)));
    bool ok = true;
    auto one = [&](const char* sql, int64_t a, int64_t b, bool bind) -> int64_t {
        sqlite3_stmt* q = nullptr;
        int64_t v = 0;
        if (sqlite3_prepare_v2(db, sql, -1, &q, nullptr) != SQLITE_OK) {
            ok = false;
            return 0;
        }
        if (bind) {
            sqlite3_bind_int64(q, 1, a);
            sqlite3_bind_int64(q, 2, b);
        }
        if (sqlite3_step(q) == SQLITE_ROW) v = sqlite3_column_int64(q, 0);
        else ok = false;
        sqlite3_finalize(q);
        return v;
    };
    // the store's bytes in use (its pages less the free ones) over its chunks: the bytes a chunk takes, about
    const int64_t used = (one("PRAGMA page_count", 0, 0, false) - one("PRAGMA freelist_count", 0, 0, false)) * one("PRAGMA page_size", 0, 0, false);
    const int64_t all = one("SELECT count(*) FROM chunks", 0, 0, false);
    std::vector<int64_t> n(spans.size(), 0);
    for (size_t i = 0; ok && i < spans.size() && all > 0; i++) n[i] = one("SELECT count(*) FROM chunks WHERE t >= ?1 AND t < ?2", spans[i].first, spans[i].second, true);
    sqlite3_close(db);
    if (!ok) return false;
    for (size_t i = 0; i < spans.size() && all > 0; i++) (*bytes)[i] = static_cast<int64_t>(static_cast<double>(used) * static_cast<double>(n[i]) / static_cast<double>(all) + 0.5);
    return true;
}

std::vector<std::pair<int64_t, int64_t>> ogg_runs(const std::shared_ptr<OggStream>& s, int64_t* audio_ms) {
    std::vector<std::pair<int64_t, int64_t>> v;
    if (audio_ms) *audio_ms = 0;
    if (!s) return v;
    int64_t g = 0, end = INT64_MIN, n = 0;
    for (const auto& k : s->keys) {
        if (k.t_first() != end) v.push_back({k.t_first(), g});
        g += static_cast<int64_t>(k.p1 - k.p0) * 960;
        n += k.p1 - k.p0;
        end = k.t_first() + static_cast<int64_t>(k.p1 - k.p0) * FRAME_MS;
    }
    if (audio_ms) *audio_ms = n * FRAME_MS;
    return v;
}

namespace {
// one step of a recording's delete on the store's thread; the next one queued behind the writer's own work
void delete_span_job(int64_t a_ms, int64_t b_ms, std::shared_ptr<SpanJob> j) {
    {
        std::lock_guard<std::mutex> lk(st_mu);
        st_jobs.push_back([a_ms, b_ms, j](Store&) {
            if (!g_writer || !g_running.load()) {
                if (j->done) j->done(2, "stopping");
                return;
            }
            if (sandboxed()) {   // (a playback: the audio part waits for its end - the caller asks again)
                if (j->done) j->done(2, "a playback runs");
                return;
            }
            std::string err;
            int pct = -1;
            const int r = g_writer->delete_span_step(a_ms, b_ms, &err, &pct, &j->longest_ms, &j->removed);
            if (r == 1) {
                if (j->prog && pct >= 0) j->prog(pct);
                delete_span_job(a_ms, b_ms, j);
                return;
            }
            if (j->done) j->done(r == 0 ? 0 : r == 2 ? 2 : 1, r == 2 ? std::string("the audio store is not open yet") : err);
        });
    }
    st_cv.notify_one();
}
}  // namespace

bool delete_span(int64_t a_ms, int64_t b_ms, std::shared_ptr<SpanJob> j) {
    if (!g_running.load()) return false;
    delete_span_job(a_ms, b_ms, std::move(j));
    return true;
}

int64_t write_pos() { return g_wpos.load(); }

bool store_writable(std::string* why) {
    if (!g_store_gen.load()) return true;   // (no store: nothing of it to remove)
    sqlite3* db = nullptr;
    bool ok = sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK && sqlite3_db_readonly(db, "main") == 0;
    if (!ok && why) *why = std::string("the audio store (") + DB_FILE + ") cannot be written - make it and its folder writable, then Delete";
    if (db) sqlite3_close(db);
    return ok;
}

std::vector<int64_t> held_windows(int64_t track, int64_t a_ms, int64_t b_ms, int64_t step_ms, int64_t* first_ms) {
    std::vector<int64_t> v;
    if (first_ms) *first_ms = 0;
    if (!g_store_gen.load() || step_ms <= 0 || b_ms <= a_ms) return v;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return v;
    }
    sqlite3_busy_timeout(db, 2000);
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT MIN(t) FROM chunks WHERE track = ?1 AND t >= ?2 AND t < ?3", -1, &q, nullptr) == SQLITE_OK) {
        for (int64_t cur = a_ms; cur < b_ms && v.size() < 100000;) {
            sqlite3_reset(q);
            sqlite3_bind_int64(q, 1, track);
            sqlite3_bind_int64(q, 2, cur);
            sqlite3_bind_int64(q, 3, b_ms);
            if (sqlite3_step(q) != SQLITE_ROW || sqlite3_column_type(q, 0) == SQLITE_NULL) break;
            const int64_t t = sqlite3_column_int64(q, 0);
            if (first_ms && !*first_ms) *first_ms = t;
            const int64_t w = a_ms + (t - a_ms) / step_ms * step_ms;
            v.push_back(w);
            cur = w + step_ms;
        }
    }
    if (q) sqlite3_finalize(q);
    sqlite3_close(db);
    return v;
}

int64_t first_ms_from(int64_t floor_ms) {
    if (!g_store_gen.load()) return 0;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return 0;
    }
    sqlite3_busy_timeout(db, 2000);
    const int64_t v = [&] {
        sqlite3_stmt* q = nullptr;
        int64_t r = 0;
        if (sqlite3_prepare_v2(db, "SELECT MIN(t) FROM chunks WHERE t >= ?", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, floor_ms);
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) r = sqlite3_column_int64(q, 0);
        }
        if (q) sqlite3_finalize(q);
        return r;
    }();
    sqlite3_close(db);
    return v;
}

int span_newer(int64_t a_ms, int64_t b_ms, int64_t pos) {
    if (pos < 0 || b_ms <= a_ms) return 0;
    if (!g_store_gen.load()) return 0;   // (no store: nothing held)
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }
    sqlite3_busy_timeout(db, 2000);
    sqlite3_stmt* q = nullptr;
    int r = -1;
    if (sqlite3_prepare_v2(db, ("SELECT EXISTS(SELECT 1 FROM chunks WHERE id > ?1 AND t >= ?2 AND t < ?3 AND (flags & " + std::to_string(FLAG_MOVED) + ") = 0)").c_str(), -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, pos);
        sqlite3_bind_int64(q, 2, a_ms);
        sqlite3_bind_int64(q, 3, b_ms);
        if (sqlite3_step(q) == SQLITE_ROW) r = sqlite3_column_int(q, 0) ? 1 : 0;
    }
    if (q) sqlite3_finalize(q);
    sqlite3_close(db);
    return r;
}

void delete_tracks(int vfo, const std::vector<int64_t>& tracks, const std::vector<int64_t>& kept, int64_t cut_ms, int64_t job_ms) {
    std::string in;
    for (int64_t t : tracks) in += (in.empty() ? "" : ",") + std::to_string(t);
    std::vector<int64_t> keep(kept);
    std::sort(keep.begin(), keep.end());
    {
        std::lock_guard<std::mutex> lk(st_mu);
        st_jobs.push_back([vfo, tracks, keep, in, cut_ms, job_ms](Store&) {
            if (!g_writer) return;
            Writer::Cut c;
            c.vfo = vfo;
            c.t = cut_ms;
            c.job = job_ms;
            c.deleted = tracks;
            std::sort(c.deleted.begin(), c.deleted.end());
            c.kept = keep;
            c.made = steady_ms();
            g_writer->cuts.push_back(std::move(c));
            if (!in.empty()) g_writer->file_job([in, job_ms] { g_writer->delete_before(" AND track IN (" + in + ")", job_ms); });
        });
    }
    st_cv.notify_one();
}

std::string status_json() {
    const uint64_t dropped = g_dropped_chunks.load() + (g_dropped_ms.load() + 999) / 1000;
    const int64_t over = g_over_ms.load();
    const int over_vfo = g_over_vfo.load();
    std::lock_guard<std::mutex> lk(s_mu);
    // (a fault of the store first: it loses everything; an overload loses stretches)
    std::string err = g_st.err;
    if (err.empty() && over && steady_ms() - over < OVER_SHOW_MS)
        err = "the receiver cannot keep up: audio is dropped (D" + std::to_string(over_vfo) + " and others)";
    g_st.sent = g_st.ver;
    std::ostringstream o;
    o << "{\"on\":" << (g_on.load() ? "true" : "false") << ",\"mb\":" << std::llround(g_mb.load()) << ",\"bytes\":" << g_st.bytes
      << ",\"oldest\":" << g_st.oldest_s << ",\"newest\":" << g_st.newest_s << ",\"rec\":[";
    bool first = true;
    for (int v : g_st.rec) {
        o << (first ? "" : ",") << v;
        first = false;
    }
    // (the envelope, 2026-12-15: BRG_AUD_ENV - its presence tells a page; the members before it are as they were.
    // 2: BRG_AUD_ENV also with a segment list - a segmented time axis; 3 (2026-12-16): its answers carry "avg", the
    // columns' mean level, beside "lvl"; 4 (2026-12-17): it takes several lanes in one question - M<lane>.<lane>...)
    o << "],\"dropped\":" << dropped << ",\"err\":\"" << json_escape(err) << "\",\"final\":" << g_final.load() << ",\"env\":4";
    // (the counters, 2026-12-17 - section 4: what the writes take an hour, the disk's free bytes, the limit's last
    // deletion; added after the members before, which are unchanged)
    o << ",\"rate\":" << g_st.rate << ",\"rate_s\":" << g_st.rate_s << ",\"wrote\":" << g_st.wrote << ",\"wrote_s\":" << g_st.wrote_s
      << ",\"last_w\":" << g_st.last_w_s << ",\"free\":" << g_st.free << ",\"reserve\":" << RESERVE_BYTES << ",\"cut\":" << g_st.cut_s;
    // (2026-12-18) armed: the VFOs whose audio is recorded when their squelch opens (rec: those recorded now)
    o << ",\"armed\":[";
    first = true;
    for (int v : g_st.armed) {
        o << (first ? "" : ",") << v;
        first = false;
    }
    // ("Audio quality", 2026-12-18) the bitrate in force (kbit/s): its presence tells a page it may be set (BRG_AUD_KBPS)
    o << "],\"kbps\":" << g_kbps.load();
    // (W9-PACK, 2026-12-19) the stores packed since the start: the bytes fall then - not a deletion
    o << ",\"packed\":" << g_packed.load();
    // (W24) the rate over the last hour (bytes / h, -1 not known) and its seconds; By time: the size limit not in
    // force, the audio before keep_cut (s, 0 none) goes, the disk rule's last deletion (s)
    o << ",\"rate_h\":" << g_st.rate_h << ",\"rate_hs\":" << g_st.rate_hs << ",\"by_time\":" << (g_by_time.load() ? "true" : "false")
      << ",\"keep_cut\":" << g_keep_cut_ms.load() / 1000 << ",\"disk_s\":" << g_st.disk_s << "}";
    return o.str();
}

bool status_changed() {
    std::lock_guard<std::mutex> lk(s_mu);
    return g_st.ver != g_st.sent;
}

int64_t final_ms() { return g_final.load(); }

bool wants(int vfo, bool music_on) {
    (void)vfo;
    return music_on && gates_global();
}

void feed_iq(int vfo, const std::complex<float>* x, size_t n, float rate_hz, double rf_hz, DemodulatorMode mode, bool squelch_on,
             bool squelch_open, bool digital_voice, uint64_t seq, uint64_t epoch, double pos, double delay_ms) {
    if (!g_running.load(std::memory_order_relaxed) || !(rate_hz > 0)) return;
    // (`final`: a block is this far before its packet - the largest seen)
    for (double d = g_delay_max.load(); is_finite_value(delay_ms) && delay_ms > d && !g_delay_max.compare_exchange_weak(d, delay_ms);) {
    }
    pos -= delay_ms;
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
    in.epoch = epoch;
    in.pos = pos;
    const size_t bytes = in.x.size() * sizeof(cf);
    push_in(std::move(in), bytes, n / static_cast<double>(rate_hz));
}

void feed_voice(int vfo, const float* x8k, size_t n) {
    if (!g_running.load(std::memory_order_relaxed) || n == 0 || !gates_global()) return;
    double rf;
#ifdef BAUD_TEST
    if (test::voice_rf > 0) {
        rf = test::voice_rf;
    } else
#endif
    {
        auto inst = decimator_manager.getDecimator(vfo);
        if (!inst || inst->being_deleted.load() || !inst->music_processor || !inst->music_processor->isEnabled() ||
            inst->demod_mode.load() != DemodulatorMode::DIGITAL)
            return;
        rf = static_cast<double>(coherent_tuner_hz()) + inst->frequency_offset_hz.load();
    }
    In in;
    in.vfo = vfo;
    in.voice = true;
    in.v.reserve(n);
    for (size_t i = 0; i < n; i++) in.v.push_back(is_finite_value(x8k[i]) ? x8k[i] : 0.0f);
    in.rate = 8000;
    in.rf = rf;
    in.mode = DemodulatorMode::DIGITAL;
    // where the stream is now (the decoder's input reached it - a block is late, never early)
    {
        std::lock_guard<std::mutex> lk(ck_mu);
        if (!g_ck.init) return;
        in.epoch = g_ck.epoch;
        in.pos = g_ck.next;
    }
    push_in(std::move(in), n * sizeof(float), n / 8000.0);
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
        rd_questions[page] = [reply, req, track, t0, t1](sqlite3* db) {
            const int64_t fin = g_final.load();   // (before the read: every chunk below it is committed)
            reply(runs_answer(db, req, track, t0, t1, fin));
        };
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

bool lane_audio(int64_t t0, int64_t t1, int cols, int64_t from, std::vector<std::vector<LanePiece>> groups, LaneAudioDone done, uint64_t page) {
    if (cols < 1 || t1 <= t0) return false;
    {
        // (one a page waits: a newer replaces it - its question was replaced; after the fetches and BRG_AUD_Q - C8)
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!g_running.load()) return false;
        if (!rd_lanes.count(page)) rd_lane_order.push_back(page);
        rd_lanes[page] = [t0, t1, cols, from, groups = std::move(groups), done = std::move(done)](sqlite3* db) {
            if (!db) {
                // (fix round 2, C4; round 3, C7) no store to read: a store that could not be opened (the writer's
                // fault, or the reader's own open - with the recording on or off) - every column "--"; no audio
                // store at all - no "aud"
                bool unk = g_running.load() && g_store_gen.load() != 0;
                if (!unk && g_running.load()) {
                    std::lock_guard<std::mutex> lk(s_mu);
                    unk = !g_st.err.empty();
                }
                if (!unk) return done(false, {});
                return done(true, std::vector<std::string>(groups.size(), std::string(static_cast<size_t>(cols) * 2, '-')));
            }
            // (column i: [t0 + i w, t0 + (i + 1) w) s; a chunk's ms clipped to its piece, spread over the columns it meets)
            const double W = 1000.0 * static_cast<double>(t1 - t0) / cols, T0 = 1000.0 * static_cast<double>(t0);
            std::vector<std::string> out;
            sqlite3_stmt* q = nullptr;
            const bool ok = sqlite3_prepare_v2(db, "SELECT t, t_end FROM chunks WHERE track=? AND t>? AND t<? ORDER BY t", -1, &q, nullptr) == SQLITE_OK;
            for (const auto& g : groups) {
                std::vector<double> cov(static_cast<size_t>(cols), 0.0);
                std::vector<uint8_t> unr(static_cast<size_t>(cols), 0);   // (C9: a piece the store could not read: "--")
                for (const auto& pc : g) {
                    if (!ok) break;
                    const int64_t a = pc[1] * 1000, b = pc[2] * 1000;
                    sqlite3_bind_int64(q, 1, pc[0]);
                    sqlite3_bind_int64(q, 2, a - FRAME_MS * CHUNK_PACKETS);
                    sqlite3_bind_int64(q, 3, b);
                    int rc;
                    while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
                        const double x = static_cast<double>(std::max<int64_t>(sqlite3_column_int64(q, 0), a)), y = static_cast<double>(std::min<int64_t>(sqlite3_column_int64(q, 1), b));
                        if (!(y > x)) continue;
                        const int i0 = std::max(0, static_cast<int>(std::floor((x - T0) / W))), i1 = std::min(cols - 1, static_cast<int>(std::floor((y - T0) / W)));
                        for (int i = i0; i <= i1; i++) {
                            const double ov = std::min(y, T0 + (i + 1) * W) - std::max(x, T0 + i * W);
                            if (ov > 0) cov[static_cast<size_t>(i)] += ov;
                        }
                    }
                    if (rc != SQLITE_DONE) {
                        const int i0 = std::max(0, static_cast<int>(std::floor((static_cast<double>(a) - T0) / W)));
                        const int i1 = std::min(cols - 1, static_cast<int>(std::floor((static_cast<double>(b) - 1 - T0) / W)));
                        for (int i = i0; i <= i1; i++) unr[static_cast<size_t>(i)] = 1;
                    }
                    sqlite3_reset(q);
                }
                std::string h;
                h.reserve(static_cast<size_t>(cols) * 2);
                static const char* X = "0123456789abcdef";
                for (int i = 0; i < cols; i++) {
                    if (!ok || unr[static_cast<size_t>(i)] || T0 + i * W < 1000.0 * static_cast<double>(from)) {
                        h += "--";
                        continue;
                    }
                    const int v = static_cast<int>(std::lround(255.0 * std::clamp(cov[static_cast<size_t>(i)] / W, 0.0, 1.0)));
                    h += X[v >> 4];
                    h += X[v & 15];
                }
                out.push_back(std::move(h));
            }
            if (q) sqlite3_finalize(q);
            done(true, std::move(out));
        };
    }
    rd_cv.notify_one();
    return true;
}

// ---- the envelope's answer (BRG_AUD_ENV, 2026-12-15; docs "The envelope") -------------------------------------
bool parse_env(const std::string& cmd, EnvAsk* a) {
    // BRG_AUD_ENV:<req>:<track | L<vfo>>:<t0_ms>:<t1_ms>:<cols>
    if (cmd.rfind("BRG_AUD_ENV:", 0) != 0) return false;
    std::vector<std::string> f;
    size_t p = 12;
    for (int i = 0; i < 5; i++) {
        const size_t e = i < 4 ? cmd.find(':', p) : cmd.size();
        if (e == std::string::npos) return false;
        f.push_back(cmd.substr(p, e - p));
        p = e + 1;
    }
    auto num = [](const std::string& s, int64_t lo, int64_t hi, int64_t* out) {
        return s.find_first_not_of("0123456789") == std::string::npos && parse_count(s, lo, hi, out);
    };
    int64_t req = 0, t0 = 0, t1 = 0, cols = 0, subj = 0;
    std::vector<std::array<int64_t, 3>> segs;
    if (!f[2].empty() && f[2][0] == 'S') {
        // (a segmented time axis, 2026-12-15) S<a_ms>_<b_ms>_<n>,... in place of t0, S in place of t1: at most
        // ENV_SEG_MAX segments, ascending and not overlapping (touching is fine), each as the uniform form's [t0, t1),
        // n 1..2000 columns, their sum the cols field
        if (f[3] != "S" || cmd.size() > 64 * 1024 || !num(f[0], 0, 0xFFFFFFFFLL, &req) || !num(f[4], 1, 2000, &cols)) return false;
        const std::string& v = f[2];
        size_t p2 = 1;
        int64_t sum = 0;
        for (;;) {
            if (static_cast<int64_t>(segs.size()) >= ENV_SEG_MAX) return false;
            std::array<int64_t, 3> x{};
            for (int k = 0; k < 3; k++) {
                const size_t e = k < 2 ? v.find('_', p2) : std::min(v.find(',', p2), v.size());
                if (e == std::string::npos || e == p2 || e - p2 > (k < 2 ? 16u : 4u)) return false;
                if (!num(v.substr(p2, e - p2), k < 2 ? 0 : 1, k < 2 ? INT64_MAX : 2000, &x[static_cast<size_t>(k)])) return false;
                p2 = e + 1;
            }
            if (x[1] <= x[0] || x[1] - x[0] > 400LL * 86400 * 1000 || x[1] > (int64_t{1} << 53) || (!segs.empty() && x[0] < segs.back()[1])) return false;
            segs.push_back(x);
            sum += x[2];
            if (p2 >= v.size() + 1) break;   // (the last segment ended at the end of the list)
            if (p2 == v.size()) return false;   // (a trailing comma)
        }
        if (sum != cols) return false;
        t0 = segs.front()[0];
        t1 = segs.back()[1];
    } else {
        if (!num(f[0], 0, 0xFFFFFFFFLL, &req) || !num(f[2], 0, INT64_MAX, &t0) || !num(f[3], 0, INT64_MAX, &t1) || !num(f[4], 1, 2000, &cols)) return false;
        if (t1 <= t0 || t1 - t0 > 400LL * 86400 * 1000 || t1 > (int64_t{1} << 53)) return false;
    }
    a->vfo = -1;
    a->track = 0;
    a->many.clear();
    if (!f[1].empty() && f[1][0] == 'M') {
        // (2026-12-17) M<lane>.<lane>...: each 0..15 or E, 1..17 of them, none twice
        const std::string& v = f[1];
        if (v.size() < 2 || v.size() > 64) return false;
        size_t p2 = 1;
        std::vector<int> ls;
        for (;;) {
            const size_t e = std::min(v.find('.', p2), v.size());
            const std::string it = v.substr(p2, e - p2);
            int64_t x = 0;
            if (it == "E") x = -1;
            else if (it.empty() || it.size() > 2 || !num(it, 0, 15, &x)) return false;
            if (std::find(ls.begin(), ls.end(), static_cast<int>(x)) != ls.end() || ls.size() >= 17) return false;
            ls.push_back(static_cast<int>(x));
            if (e >= v.size()) break;
            p2 = e + 1;
            if (p2 >= v.size()) return false;   // (a trailing dot)
        }
        a->many = std::move(ls);
    } else if (!f[1].empty() && f[1][0] == 'L') {
        if (f[1].size() < 2 || f[1].size() > 4 || !num(f[1].substr(1), 0, 999, &subj)) return false;
        a->vfo = static_cast<int>(subj);
    } else {
        if (!num(f[1], 1, 0xFFFFFFFFLL, &subj)) return false;
        a->track = subj;
    }
    a->req = static_cast<uint32_t>(req);
    a->h = f[1];
    a->t0 = t0;
    a->t1 = t1;
    a->cols = static_cast<int>(cols);
    a->segs = std::move(segs);
    return true;
}

std::string env_head(const EnvAsk& a) {
    std::ostringstream o;
    o << "{\"brg_aud_env\":{\"req\":" << a.req << ",\"h\":\"" << json_escape(a.h) << "\"";
    if (a.segs.empty()) {
        o << ",\"t0\":" << a.t0 << ",\"t1\":" << a.t1;
    } else {
        // (a segmented time axis) the segments as asked: [a ms, b ms, n], in their order - in place of t0 / t1
        o << ",\"seg\":[";
        for (size_t k = 0; k < a.segs.size(); k++)
            o << (k ? "," : "") << "[" << a.segs[k][0] << "," << a.segs[k][1] << "," << a.segs[k][2] << "]";
        o << "]";
    }
    o << ",\"cols\":" << a.cols;
    return o.str();
}
std::string env_refused(const EnvAsk& a, const std::string& why) { return env_head(a) + ",\"err\":\"" + json_escape(why) + "\"}}"; }

// the columns of [t0, t1) (ms) at a column width w: the first and the last a stretch [x, y) meets (x < y)
struct EnvCols {
    int64_t t0;
    double w;
    int n;
    bool range(double x, double y, int* i0, int* i1) const {
        if (!(y > x)) return false;
        *i0 = std::max(0, static_cast<int>(std::floor((x - static_cast<double>(t0)) / w)));
        *i1 = std::min(n - 1, static_cast<int>(std::ceil((y - static_cast<double>(t0)) / w)) - 1);
        return *i1 >= *i0;
    }
};
bool in_secs(const std::vector<std::pair<int64_t, int64_t>>& iv, int64_t s) {
    auto it = std::upper_bound(iv.begin(), iv.end(), std::make_pair(s, INT64_MAX));
    return it != iv.begin() && s < std::prev(it)->second;
}

// per column the largest code of the subject's audio in it. Two levels: a column under a second wide - every packet
// of the chunks in the view (its own code; a span <= 2000 s at 2000 columns); wider - the minutes' rows (a code a
// second: at most 60 x the minutes of the view read, whatever the span), the dirty ones made from their chunks here
// (at most ENV_LIVE_MAX an answer: the rest "--", ok false - the writer is still indexing them)
// (a segmented time axis, 2026-12-15: the columns of one question of [a.t0, a.t1) with a.cols columns - a uniform
// question's, or one segment's: *okp cleared when a column is not known, *livep the dirty minutes made so far (the
// bound over a whole question), *res the columns' resolution)
// (2026-12-16, the mean: *avg the second string - per column its mean level, coded as lvl: "--" where lvl is, or where
// the mean is not known - a format-1 minute the reader could not make; "00" none; "01" no packet with a level; else
// env_code_amp of the mean level - the power mean (sqrt of the mean square) of its packets' RMS where one of them has
// its RMS (a packet without: its peak), else - audio recorded before the RMS was kept - the mean of their peak
// amplitudes. A packet - fine - or a second - coarse: its packets, EnvMin - counts in every column it meets, as for
// the largest code. *pk (may be null): per column 1 where its mean level is the peaks' - the answers' "pk")
std::string env_cols(sqlite3* db, const EnvAsk& a, const std::vector<LanePiece>& pieces, const std::vector<std::pair<int64_t, int64_t>>& unknown_s, bool* okp,
                     bool unreadable, int64_t* livep, int* res, std::string* avg, std::vector<uint8_t>* pk) {
    bool ok = *okp;
    const EnvCols C{a.t0, static_cast<double>(a.t1 - a.t0) / a.cols, a.cols};
    std::vector<uint8_t> val(static_cast<size_t>(a.cols), 0), unk(static_cast<size_t>(a.cols), 0), aunk(static_cast<size_t>(a.cols), 0),
        apw(static_cast<size_t>(a.cols), 0);
    std::vector<double> asum(static_cast<size_t>(a.cols), 0.0), asq(static_cast<size_t>(a.cols), 0.0);
    std::vector<int64_t> acnt(static_cast<size_t>(a.cols), 0);
    // (the mean's share: n packets in [x, y) - their peak amplitudes summing to sm, their levels squared (RMS or peak)
    // to sq, pw: one has its RMS; n < 0: the mean there not known)
    auto put_mean = [&](double x, double y, int64_t n, double sm, double sq, bool pw) {
        int i0, i1;
        if (C.range(std::max(x, static_cast<double>(a.t0)), std::min(y, static_cast<double>(a.t1)), &i0, &i1))
            for (int i = i0; i <= i1; i++) {
                if (n < 0) aunk[static_cast<size_t>(i)] = 1;
                else {
                    acnt[static_cast<size_t>(i)] += n;
                    asum[static_cast<size_t>(i)] += sm;
                    asq[static_cast<size_t>(i)] += sq;
                    if (pw) apw[static_cast<size_t>(i)] = 1;
                }
            }
    };
    auto mark_unk = [&](double x, double y) {
        int i0, i1;
        if (C.range(std::max(x, static_cast<double>(a.t0)), std::min(y, static_cast<double>(a.t1)), &i0, &i1))
            for (int i = i0; i <= i1; i++) unk[static_cast<size_t>(i)] = 1;
    };
    auto put = [&](double x, double y, uint8_t v) {
        int i0, i1;
        if (C.range(std::max(x, static_cast<double>(a.t0)), std::min(y, static_cast<double>(a.t1)), &i0, &i1))
            for (int i = i0; i <= i1; i++) val[static_cast<size_t>(i)] = std::max(val[static_cast<size_t>(i)], v);
    };
    for (const auto& [x, y] : unknown_s) mark_unk(1000.0 * static_cast<double>(x), 1000.0 * static_cast<double>(y));
    // the pieces per track: seconds, disjoint, ascending
    std::map<int64_t, std::vector<std::pair<int64_t, int64_t>>> by;
    for (const auto& pc : pieces)
        if (pc[2] > pc[1] && pc[0] > 0) by[pc[0]].push_back({pc[1], pc[2]});
    for (auto& [tr, iv] : by) {
        std::sort(iv.begin(), iv.end());
        std::vector<std::pair<int64_t, int64_t>> o;
        for (const auto& x : iv)
            if (!o.empty() && x.first <= o.back().second) o.back().second = std::max(o.back().second, x.second);
            else o.push_back(x);
        iv.swap(o);
    }
    const bool fine = C.w < 1000.0;
    if (!db) {
        // (no store to read: one that could not be opened - not known; none at all - nothing was recorded)
        if (unreadable) {
            ok = false;
            for (const auto& [tr, iv] : by)
                for (const auto& [x, y] : iv) mark_unk(1000.0 * static_cast<double>(x), 1000.0 * static_cast<double>(y));
        }
    } else if (fine) {
        sqlite3_stmt* q = nullptr;
        const bool pr = sqlite3_prepare_v2(db, "SELECT t, n, env, rms FROM chunks WHERE track=? AND t>? AND t<? ORDER BY t", -1, &q, nullptr) == SQLITE_OK;
        for (const auto& [tr, iv] : by) {
            const int64_t lo = std::max(a.t0, iv.front().first * 1000), hi = std::min(a.t1, iv.back().second * 1000);
            int rc = SQLITE_ERROR;
            if (pr && hi > lo) {
                sqlite3_reset(q);
                sqlite3_bind_int64(q, 1, tr);
                sqlite3_bind_int64(q, 2, lo - FRAME_MS * CHUNK_PACKETS);
                sqlite3_bind_int64(q, 3, hi);
                while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
                    const int64_t t = sqlite3_column_int64(q, 0);
                    const int n = sqlite3_column_int(q, 1);
                    const void* e = sqlite3_column_blob(q, 2);
                    const bool kept = e && sqlite3_column_bytes(q, 2) == n;
                    const auto* ev = static_cast<const uint8_t*>(e);
                    const void* r = sqlite3_column_blob(q, 3);
                    const auto* rv = kept && r && sqlite3_column_bytes(q, 3) == n ? static_cast<const uint8_t*>(r) : nullptr;
                    for (int i = 0; i < n && i < CHUNK_PACKETS; i++) {
                        const int64_t pt = t + static_cast<int64_t>(i) * FRAME_MS;
                        if (pt + FRAME_MS <= lo || pt >= hi || !in_secs(iv, env_fdiv(pt, 1000))) continue;
                        put(static_cast<double>(pt), static_cast<double>(pt + FRAME_MS), kept ? std::max<uint8_t>(2, ev[i]) : 1);
                        if (kept) {
                            const double pa = env_amp(std::max<uint8_t>(2, ev[i])), ra = rv ? env_amp(std::max<uint8_t>(2, rv[i])) : pa;
                            put_mean(static_cast<double>(pt), static_cast<double>(pt + FRAME_MS), 1, pa, ra * ra, rv != nullptr);
                        }
                    }
                }
            } else if (hi <= lo) {
                rc = SQLITE_DONE;
            }
            if (rc != SQLITE_DONE) {
                ok = false;
                for (const auto& [x, y] : iv) mark_unk(1000.0 * static_cast<double>(x), 1000.0 * static_cast<double>(y));
            }
        }
        if (q) sqlite3_finalize(q);
    } else {
        sqlite3_stmt *qm = nullptr, *qd = nullptr, *qc = nullptr;
        const bool pr = sqlite3_prepare_v2(db, "SELECT m, lv FROM env_min WHERE track=? AND m>=? AND m<=?", -1, &qm, nullptr) == SQLITE_OK &&
                        sqlite3_prepare_v2(db, "SELECT m FROM env_dirty WHERE track=? AND m>=? AND m<=?", -1, &qd, nullptr) == SQLITE_OK &&
                        sqlite3_prepare_v2(db, ENV_MINUTE_SQL, -1, &qc, nullptr) == SQLITE_OK;
        int64_t& live = *livep;   // dirty minutes made here (over the whole question)
        // a minute's codes into the columns (the seconds of the subject's pieces only); em null: not known. A format-1
        // row (em->mean false): its largest codes, the mean of a second with a level not known
        auto minute = [&](const std::vector<std::pair<int64_t, int64_t>>& iv, int64_t m, const EnvMin* em) {
            for (int s = 0; s < ENV_SECS; s++) {
                const int64_t sec = m * ENV_SECS + s;
                if (em && !em->mx[s]) continue;
                if (!in_secs(iv, sec)) continue;
                const double x = 1000.0 * static_cast<double>(sec), y = 1000.0 * static_cast<double>(sec + 1);
                if (!em) mark_unk(x, y);
                else {
                    put(x, y, em->mx[s]);
                    if (em->mx[s] >= 2) put_mean(x, y, em->mean ? em->cnt[s] : -1, em->mean ? em->sum[s] : 0.0, em->mean ? em->sq[s] : 0.0, em->mean && em->pw[s]);
                }
            }
        };
        for (const auto& [tr, iv] : by) {
            const int64_t lo = std::max(a.t0, iv.front().first * 1000), hi = std::min(a.t1, iv.back().second * 1000);
            if (hi <= lo) continue;
            const int64_t mlo = env_fdiv(lo, ENV_MIN_MS), mhi = env_fdiv(hi - 1, ENV_MIN_MS);
            bool rd = pr;
            std::set<int64_t> dirty;
            std::map<int64_t, EnvMin> old;   // (format-1 minutes met: their rows as read)
            if (rd) {
                sqlite3_reset(qd);
                sqlite3_bind_int64(qd, 1, tr);
                sqlite3_bind_int64(qd, 2, mlo);
                sqlite3_bind_int64(qd, 3, mhi);
                int rc;
                while ((rc = sqlite3_step(qd)) == SQLITE_ROW) dirty.insert(sqlite3_column_int64(qd, 0));
                rd = rc == SQLITE_DONE;
            }
            if (rd) {
                sqlite3_reset(qm);
                sqlite3_bind_int64(qm, 1, tr);
                sqlite3_bind_int64(qm, 2, mlo);
                sqlite3_bind_int64(qm, 3, mhi);
                int rc;
                EnvMin em;
                while ((rc = sqlite3_step(qm)) == SQLITE_ROW) {
                    const int64_t m = sqlite3_column_int64(qm, 0);
                    if (dirty.count(m)) continue;
                    em.read(static_cast<const uint8_t*>(sqlite3_column_blob(qm, 1)), sqlite3_column_bytes(qm, 1));
                    if (!em.mean) old[m] = em;   // (format 1: its means made below, within the bound)
                    else minute(iv, m, &em);
                }
                rd = rc == SQLITE_DONE;
            }
            if (!rd) {
                ok = false;
                for (const auto& [x, y] : iv) mark_unk(1000.0 * static_cast<double>(x), 1000.0 * static_cast<double>(y));
                continue;
            }
            EnvMin lv;
            // (the newest first, as the writer works: the minutes still being recorded are always dirty - 2026-12-15 -
            // and come before a backlog's older ones)
            for (auto it = dirty.rbegin(); it != dirty.rend(); ++it) {
                const int64_t m = *it;
                if (live < ENV_LIVE_MAX && env_minute(qc, tr, m, &lv)) {
                    live++;
                    minute(iv, m, &lv);
                } else {
                    ok = false;
                    minute(iv, m, nullptr);
                }
            }
            // (2026-12-16) the format-1 rows (a store being upgraded): made from their chunks within the same bound -
            // exactly what the writer will write -, else their largest codes as they stand and the means "--" (ok false)
            for (auto it = old.rbegin(); it != old.rend(); ++it) {
                const int64_t m = it->first;
                if (live < ENV_LIVE_MAX && env_minute(qc, tr, m, &lv)) live++;
                else {
                    ok = false;
                    lv = it->second;
                }
                minute(iv, m, &lv);
            }
        }
        for (auto* x : {qm, qd, qc})
            if (x) sqlite3_finalize(x);
    }
    static const char* X = "0123456789abcdef";
    std::string h;
    h.reserve(static_cast<size_t>(a.cols) * 2);
    for (int i = 0; i < a.cols; i++) {
        if (unk[static_cast<size_t>(i)]) {
            h += "--";
            continue;
        }
        const uint8_t v = val[static_cast<size_t>(i)];
        h += X[v >> 4];
        h += X[v & 15];
    }
    if (pk) pk->assign(static_cast<size_t>(a.cols), 0);
    if (avg) {
        avg->clear();
        avg->reserve(static_cast<size_t>(a.cols) * 2);
        for (size_t i = 0; i < static_cast<size_t>(a.cols); i++) {
            if (unk[i] || aunk[i]) {
                *avg += "--";
                if (aunk[i]) ok = false;
                continue;
            }
            const double nc = static_cast<double>(acnt[i]);
            const uint8_t v = acnt[i] <= 0 ? std::min<uint8_t>(val[i], 1) : apw[i] ? env_code_amp(std::sqrt(asq[i] / nc)) : env_code_amp(asum[i] / nc);
            if (pk && acnt[i] > 0 && !apw[i]) (*pk)[i] = 1;
            *avg += X[v >> 4];
            *avg += X[v & 15];
        }
    }
    *okp = ok;
    *res = static_cast<int>(fine ? FRAME_MS : 1000);
    return h;
}

// (2026-12-16) the answers' "pk": the runs of columns whose mean level is the peaks' (recorded before the RMS was kept),
// [first, last] column indices - c0 their offset (a segment's first column); first: no run written before. Returns
// whether still none is
bool env_pk_runs(std::ostringstream& o, const std::vector<uint8_t>& pk, int c0, bool first) {
    const int n = static_cast<int>(pk.size());
    for (int i = 0; i < n;) {
        if (!pk[static_cast<size_t>(i)]) {
            i++;
            continue;
        }
        int j = i;
        while (j + 1 < n && pk[static_cast<size_t>(j + 1)]) j++;
        o << (first ? "" : ",") << '[' << c0 + i << ',' << c0 + j << ']';
        first = false;
        i = j + 1;
    }
    return first;
}

std::string env_answer(sqlite3* db, const EnvAsk& a, const std::vector<LanePiece>& pieces, const std::vector<std::pair<int64_t, int64_t>>& unknown_s, bool ok,
                       bool unreadable, int64_t fin) {
    const int64_t st0 = steady_ms();
    int64_t live = 0;
    int res = 0;
    std::string av;
    std::vector<uint8_t> pk;
    const std::string h = env_cols(db, a, pieces, unknown_s, &ok, unreadable, &live, &res, &av, &pk);
    std::ostringstream o;
    o << env_head(a) << ",\"res\":" << res << ",\"final\":" << fin << ",\"lvl\":\"" << h << "\",\"avg\":\"" << av << "\",\"pk\":[";
    env_pk_runs(o, pk, 0, true);
    o << "],\"ok\":" << (ok ? "true" : "false")
      << ",\"ms\":" << steady_ms() - st0 << "}}";
    return o.str();
}

// (a segmented time axis, 2026-12-15) a segmented question's answer: each segment's columns as env_cols makes the
// uniform question's of it, the newest segment first (the dirty minutes' bound goes to the newest), joined in the
// segments' order; per segment its resolution and whether all its columns are known
std::string env_answer_seg(sqlite3* db, const EnvAsk& a, const std::vector<EnvPart>& parts, bool unreadable, int64_t fin) {
    const int64_t st0 = steady_ms();
    const size_t ns = a.segs.size();
    std::vector<std::string> h(ns), av(ns);
    std::vector<std::vector<uint8_t>> pk(ns);
    std::vector<int> res(ns, 0);
    std::vector<char> okv(ns, 0);
    int64_t live = 0;
    for (size_t k = ns; k-- > 0;) {
        EnvAsk s = a;
        s.segs.clear();
        s.t0 = a.segs[k][0];
        s.t1 = a.segs[k][1];
        s.cols = static_cast<int>(a.segs[k][2]);
        bool ok = parts[k].ok;
        h[k] = env_cols(db, s, parts[k].pieces, parts[k].unknown_s, &ok, unreadable, &live, &res[k], &av[k], &pk[k]);
        okv[k] = ok ? 1 : 0;
    }
    std::ostringstream o;
    bool all = true;
    o << env_head(a) << ",\"res\":[";
    for (size_t k = 0; k < ns; k++) o << (k ? "," : "") << res[k];
    o << "],\"final\":" << fin << ",\"lvl\":\"";
    for (size_t k = 0; k < ns; k++) o << h[k];
    o << "\",\"avg\":\"";
    for (size_t k = 0; k < ns; k++) o << av[k];
    o << "\",\"pk\":[";
    {
        int c0 = 0;
        bool first = true;
        for (size_t k = 0; k < ns; k++) {
            first = env_pk_runs(o, pk[k], c0, first);
            c0 += static_cast<int>(a.segs[k][2]);
        }
    }
    o << "],\"sok\":[";
    for (size_t k = 0; k < ns; k++) {
        o << (k ? "," : "") << (okv[k] ? "true" : "false");
        all = all && okv[k];
    }
    o << "],\"ok\":" << (all ? "true" : "false") << ",\"ms\":" << steady_ms() - st0 << "}}";
    return o.str();
}

// (2026-12-17) a question of several lanes (M<lane>.<lane>...): each lane's columns as the one-lane question's - the
// uniform form, or segment by segment (the newest first) -, one dirty-minute bound over the whole question (the lanes
// in the order asked). The head and res / final as the one-lane answer's; per lane {"l", "lvl", "avg", "pk", "ok"(,
// "sok")}; ok: all of them
std::string env_answer_many(sqlite3* db, const EnvAsk& a, const std::vector<std::vector<EnvPart>>& lanes, bool unreadable, int64_t fin) {
    const int64_t st0 = steady_ms();
    const bool sg = !a.segs.empty();
    const size_t ns = sg ? a.segs.size() : 1;
    std::vector<int> res(ns, 0);
    int64_t live = 0;
    bool all = true;
    std::ostringstream body;
    static const auto lane_name = [](int v) { return v < 0 ? std::string("E") : "L" + std::to_string(v); };
    for (size_t li = 0; li < a.many.size() && li < lanes.size(); li++) {
        const auto& parts = lanes[li];
        std::vector<std::string> h(ns), av(ns);
        std::vector<std::vector<uint8_t>> pk(ns);
        std::vector<char> okv(ns, 0);
        for (size_t k = ns; k-- > 0;) {
            EnvAsk s = a;
            s.segs.clear();
            s.many.clear();
            if (sg) {
                s.t0 = a.segs[k][0];
                s.t1 = a.segs[k][1];
                s.cols = static_cast<int>(a.segs[k][2]);
            }
            const EnvPart& P = k < parts.size() ? parts[k] : EnvPart{{}, {{s.t0 / 1000, (s.t1 - 1) / 1000 + 1}}, false};
            bool ok = P.ok;
            h[k] = env_cols(db, s, P.pieces, P.unknown_s, &ok, unreadable, &live, &res[k], &av[k], &pk[k]);
            okv[k] = ok ? 1 : 0;
        }
        bool lok = true;
        body << (li ? "," : "") << "{\"l\":\"" << lane_name(a.many[li]) << "\",\"lvl\":\"";
        for (size_t k = 0; k < ns; k++) body << h[k];
        body << "\",\"avg\":\"";
        for (size_t k = 0; k < ns; k++) body << av[k];
        body << "\",\"pk\":[";
        {
            int c0 = 0;
            bool first = true;
            for (size_t k = 0; k < ns; k++) {
                first = env_pk_runs(body, pk[k], c0, first);
                c0 += sg ? static_cast<int>(a.segs[k][2]) : a.cols;
            }
        }
        body << "]";
        if (sg) {
            body << ",\"sok\":[";
            for (size_t k = 0; k < ns; k++) body << (k ? "," : "") << (okv[k] ? "true" : "false");
            body << "]";
        }
        for (size_t k = 0; k < ns; k++) lok = lok && okv[k];
        body << ",\"ok\":" << (lok ? "true" : "false") << "}";
        all = all && lok;
    }
    std::ostringstream o;
    o << env_head(a) << ",\"res\":";
    if (sg) {
        o << "[";
        for (size_t k = 0; k < ns; k++) o << (k ? "," : "") << res[k];
        o << "]";
    } else {
        o << res[0];
    }
    o << ",\"final\":" << fin << ",\"lanes\":[" << body.str() << "],\"ok\":" << (all ? "true" : "false") << ",\"ms\":" << steady_ms() - st0 << "}}";
    return o.str();
}

bool envelope_many(const EnvAsk& a, std::vector<std::vector<EnvPart>> lanes, std::function<void(std::string)> reply, uint64_t page) {
    if (lanes.size() != a.many.size()) return false;
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!g_running.load()) return false;
        // (the same queue as the one-lane forms': one envelope question a page - a newer replaces the one waiting)
        if (!rd_envs.count(page)) rd_env_order.push_back(page);
        rd_envs[page] = [a, lanes = std::move(lanes), reply = std::move(reply)](sqlite3* db) {
            const int64_t fin = g_final.load();
            bool unreadable = false;
            if (!db) {
                unreadable = g_running.load() && g_store_gen.load() != 0;
                if (!unreadable && g_running.load()) {
                    std::lock_guard<std::mutex> lk2(s_mu);
                    unreadable = !g_st.err.empty();
                }
            }
            reply(env_answer_many(db, a, lanes, unreadable, fin));
        };
    }
    rd_cv.notify_one();
    return true;
}

bool envelope(const EnvAsk& a, std::vector<LanePiece> pieces, std::vector<std::pair<int64_t, int64_t>> unknown_s, bool ok,
              std::function<void(std::string)> reply, uint64_t page) {
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!g_running.load()) return false;
        if (!rd_envs.count(page)) rd_env_order.push_back(page);
        rd_envs[page] = [a, pieces = std::move(pieces), unknown_s = std::move(unknown_s), ok, reply = std::move(reply)](sqlite3* db) {
            const int64_t fin = g_final.load();   // (before the read: every chunk below it is committed)
            bool unreadable = false;
            if (!db) {
                // (as lane_audio: a store that should be there and could not be opened - not known; none - no audio)
                unreadable = g_running.load() && g_store_gen.load() != 0;
                if (!unreadable && g_running.load()) {
                    std::lock_guard<std::mutex> lk2(s_mu);
                    unreadable = !g_st.err.empty();
                }
            }
            reply(env_answer(db, a, pieces, unknown_s, ok, unreadable, fin));
        };
    }
    rd_cv.notify_one();
    return true;
}

bool envelope_seg(const EnvAsk& a, std::vector<EnvPart> parts, std::function<void(std::string)> reply, uint64_t page) {
    if (parts.size() != a.segs.size()) return false;
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!g_running.load()) return false;
        // (the same queue as the uniform form's: one a page - a segmented question replaces a uniform one and back)
        if (!rd_envs.count(page)) rd_env_order.push_back(page);
        rd_envs[page] = [a, parts = std::move(parts), reply = std::move(reply)](sqlite3* db) {
            const int64_t fin = g_final.load();
            bool unreadable = false;
            if (!db) {
                unreadable = g_running.load() && g_store_gen.load() != 0;
                if (!unreadable && g_running.load()) {
                    std::lock_guard<std::mutex> lk2(s_mu);
                    unreadable = !g_st.err.empty();
                }
            }
            reply(env_answer_seg(db, a, parts, unreadable, fin));
        };
    }
    rd_cv.notify_one();
    return true;
}

bool fetch(const Fetch& f, FetchDone done) {
    if (f.ogg) return false;   // (ogg_open)
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!g_running.load() || static_cast<int64_t>(rd_fetches.size()) >= READ_Q_MAX) return false;
        rd_fetches.push_back([f, done](sqlite3* db) {
            if (!g_running.load() && g_stop.load()) return done(503, "shutting down", "");
            std::vector<RChunk> ch;
            int64_t next = 0, total = 0;
            if (!read_chunks(db, f.track, f.t0, f.t1, RESPONSE_MS, &ch, &next, &total)) return done(500, "cannot read the audio store", "");
            done(200, kba1(f, ch, next), "");
        });
    }
    rd_cv.notify_one();
    return true;
}

namespace {
// a download's planning, a step at a time (the first step in the fetch queue, the rest in bulk)
void ogg_plan_job(const std::shared_ptr<OggStream>& s, const OggStart& start, sqlite3* db) {
    if (s->cancelled.load()) return;
    if (g_stop.load()) return start(503, "shutting down", "", 0, nullptr);
    bool more = false;
    if (db && !ogg_plan_step(db, *s, &more)) return start(500, "cannot read the audio store", "", 0, nullptr);
    if (more) {
        {
            std::lock_guard<std::mutex> lk(rd_mu);
            rd_bulk.push_back([s, start](sqlite3* d) { ogg_plan_job(s, start, d); });
        }
        rd_cv.notify_one();
        return;
    }
    if (s->audio_ms > OGG_MAX_MS) return start(413, "more than 6 h of audio: choose a shorter span", "", 0, nullptr);
    if (s->keys.empty()) return start(404, "no audio of this track in this range", "", 0, nullptr);
    s->plan.flush(0x04);
    s->total = ogg_head(s->build.serial, s->f.track, s->keys.front().t_first(), s->hz).size() + s->plan.bytes;
    char mhz[32];
    snprintf(mhz, sizeof mhz, "%.4f", static_cast<double>(s->hz) / 1e6);
    const std::string name = "bearing_audio_" + std::string(mhz) + "_" + utc_text(s->keys.front().t_first(), true) + ".opus";
    start(200, "", name, s->total, s);
}
}  // namespace

bool ogg_open(const Fetch& f, OggStart start) {
    auto s = std::make_shared<OggStream>();
    s->f = f;
    s->from = f.t0 - FRAME_MS * CHUNK_PACKETS;
    s->build.emit = true;
    s->build.serial = s->plan.serial = static_cast<uint32_t>(std::random_device{}());
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!g_running.load() || static_cast<int64_t>(rd_fetches.size()) >= READ_Q_MAX) return false;
        rd_fetches.push_back([s, start](sqlite3* db) { ogg_plan_job(s, start, db); });
    }
    rd_cv.notify_one();
    return true;
}

bool ogg_next(const std::shared_ptr<OggStream>& s, std::function<void(std::string, bool)> piece) {
    {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!g_running.load()) return false;
        rd_bulk.push_back([s, piece](sqlite3* db) {
            if (s->cancelled.load()) return;
            std::string p;
            const bool ok = !g_stop.load() && ogg_build_step(db, *s, &p);
            piece(std::move(p), ok);
        });
    }
    rd_cv.notify_one();
    return true;
}

void ogg_cancel(const std::shared_ptr<OggStream>& s) {
    if (s) s->cancelled = true;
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
}
// the final wall ms of a stream position (nan: not final yet)
double clock_wall(uint64_t epoch, double pos) {
    std::lock_guard<std::mutex> lk(ck_mu);
    if (!is_final(epoch, pos)) return std::nan("");
    if (is_unsure(epoch, pos)) return -1;   // (not stored: near a large loss)
    uint64_t p = 0;
    return wall_of(epoch, pos, &p);
}
// losses the clock took (count, ms) and its pieces so far
void clock_stats(uint64_t* losses, double* lost_ms, uint64_t* pieces) {
    std::lock_guard<std::mutex> lk(ck_mu);
    *losses = g_ck.losses;
    *lost_ms = g_ck.lost_ms;
    *pieces = g_ck.piece_ids;
}
size_t held() { return g_hold.size(); }   // (the dsp thread's: read only when it is idle)
}  // namespace test
#endif

}  // namespace baud
