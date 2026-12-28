// Bearing history: the always-on, bounded store behind the page's bearing
// waterfall and long-term bearing histogram, and the DoA recording - the
// legacy rows, their exports and the LOG_* session (bearing_history.hpp,
// docs/dev/bearing-history.md).
#include "bearing_history.hpp"
#include "bearing_archive.hpp"
#include "bearing_audio.hpp"
#include "timeline_spectrum.hpp"
#include "bearing_rotate.hpp"
#include "bearing_ids.hpp"
#include "bearing_recs.hpp"

#include "channel_manager.hpp"
#include "decimator_manager.hpp"
#include "doa_logger.hpp"
#include "globals.hpp"
#include "networking/gpsd_client.hpp"
#include "playback.hpp"
#include "rdf_engine.hpp"
#include "rdf_mapper.hpp"
#include "signal_processing/music_processor.hpp"
#include "station_info.hpp"
#include "utils/fs_compat.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"
#include "vfo_level.hpp"

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_set>
#ifdef __linux__
#include <pthread.h>
#ifdef __linux__
#include <csignal>
#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>
#endif
#endif

namespace bhist {

namespace {

// The randomized test of the store (the job's t/bh_fuzz.cpp) compiles this
// file with BHIST_TEST: it drives the clocks and a few sizes, and calls the
// worker's, the archive thread's and the export's steps itself (one thread,
// interleaved at the rotation's named points). Nothing changes otherwise.
#ifdef BHIST_TEST
#define BH_TESTABLE
#else
#define BH_TESTABLE constexpr
#endif

const char* const DB_FILE = "bearing_history.sqlite";
const char* const STORE_ID_FILE = ".store";   // in bearing_archive/: the id of the store that writes there (a new store continues it)
constexpr int64_t FLUSH_MS = 5000;          // rows are written in one transaction this often
constexpr int64_t BOUND_MS = 60000;         // the size limit is checked this often

int64_t floor_div(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
constexpr int64_t CLOSE_LAG_MS = 1500;      // a second is closed this long after its end (frames come late)
constexpr int64_t RETUNE_GRACE_MS = 6000;   // after a VFO moved: not watched while its DoA is stale
constexpr int64_t LANE_CLIP_S = 10;         // (BRG_HIST_LANES) blocks of a lane overlapping less: the newer one starts where the older ends
constexpr int64_t GONE_MS = 3000;           // a VFO not seen this long lets go of its track
// IDs (bearing_ids.hpp): an open piece leaves memory this long after its minute's end once written (its late results
// - a frame waits FRAME_WAIT_S 6 s for its talker, a packet is reported 1-2 s after the air - come before; a later one
// starts a new row of that minute); at most ID_OPEN_MAX open pieces holding at most ID_PTS_MAX points, at most
// ID_RES_MAX results waiting for a write (beyond: a result is given up, counted in the status' ids.dropped; a write
// that fails gives up what waited for it, as the VFO's seconds - the memory and a write's work stay bounded while the
// store can't be written)
constexpr int64_t ID_HOLD_S = 30;
constexpr int64_t ID_MOVED_MS = 30000;      // a result of samples this long before its VFO moved: the old frequency's
constexpr size_t ID_OPEN_MAX = 4000;
constexpr size_t ID_PTS_MAX = 120000;
constexpr size_t ID_RES_MAX = 100000;
// (the lobe per ID, 2026-12-20; the doc's "The lobe per ID") a piece's lobes go into its row (idp.lb) once its minute is
// over and its late results are in - at the first write from LB_SETTLE_S after its end (and at a stop, a playback's
// start, the history switched off): a minute's lobes are written about once, not at every flush (the rows of the open
// minute are rewritten every FLUSH_MS - their lobes would be ~6x the store's growth in writes). Until then an ID's
// moment takes them from the open piece. A lobe stays a float sum for LB_HOT_S after its second (results of it may
// come), then its stored form (360 bytes); the lobes held in memory at most ID_LB_MAX_BYTES - beyond, a result's
// lobe is not kept (its point is), counted in the status' ids.lobes_lost
constexpr int64_t LB_SETTLE_S = 10;
constexpr int64_t LB_HOT_S = 8;
BH_TESTABLE size_t ID_LB_MAX_BYTES = size_t{96} << 20;
std::atomic<uint64_t> g_lb_lost{0};
// (fix round 1, F3) once in this many seconds at most a repeatable fault is said again (a damaged file, a job that threw)
constexpr int64_t SAY_GAP_S = 600;
bool say_now(std::atomic<int64_t>* said) {
    const int64_t t = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t s = said->load();
    if (s != INT64_MIN && t - s < SAY_GAP_S) return false;
    return said->compare_exchange_strong(s, t);
}
// an ID's lobes whose blob does not decode (a damaged store row or archive block): no lobe - the page draws its line -,
// counted, said at most once in SAY_GAP_S
std::atomic<uint64_t> g_lb_bad{0};
void lb_bad(const char* where) {
    static std::atomic<int64_t> said{INT64_MIN};
    const uint64_t n = ++g_lb_bad;
    if (say_now(&said)) std::cerr << "Bearing history: an ID's lobes in " << where << " could not be read (damaged): drawn as its line (" << n << " so far)" << std::endl;
}
// one job of a thread's queue: an exception it throws is said (at most once in SAY_GAP_S a thread) and the thread goes on
// with the next - one bad answer never ends the worker. (fix round 2, G2) The store after it as before the job: a
// transaction the job left open on db (the thread's connection) rolled back before any other job runs - never committed
// half by the next job's COMMIT
void run_job(const char* thr, const std::function<void()>& j, sqlite3* db = nullptr) {
    static std::atomic<int64_t> said_w{INT64_MIN}, said_a{INT64_MIN}, said_c{INT64_MIN};
    static std::atomic<uint64_t> n{0};
    std::string what;
    try {
        j();
        return;
    } catch (const std::exception& e) {
        what = e.what();
    } catch (...) {
        what = "unknown exception";
    }
    if (db && !sqlite3_get_autocommit(db)) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    const uint64_t k = ++n;
    std::atomic<int64_t>* s = thr[0] == 'w' ? &said_w : thr[0] == 'a' ? &said_a : &said_c;
    if (say_now(s)) std::cerr << "Bearing history: a " << thr << " job failed (" << what << ") - skipped (" << k << " so far)" << std::endl;
}
// (fix round 2, G2) a job's answer when it threw before it gave one: the caller's failure words; the exception goes on to
// run_job (said, the transaction rolled back)
std::string internal_words(const std::exception_ptr& e) {
    try {
        std::rethrow_exception(e);
    } catch (const std::exception& x) {
        return std::string("an internal error (") + x.what() + ") - try again";
    } catch (...) {
    }
    return "an internal error - try again";
}
// a minute's piece in ONE row (flush, fix round 3): a row of its key in an earlier chunk joins the open chunk's row
// while fewer than this many seconds are recorded after that chunk - the rotation never takes it then (its
// PROTECT_S; a test may lower it: 0 = never, the layout of the writer before)
BH_TESTABLE int64_t ID_JOIN_S = rot::PROTECT_S;
// the IDs' questions: spans read piece by piece at most this long (a list of a longer span - or of the whole
// recording - comes from the directory; traces, an ID's own history: refused); an ID's moment and the moment's
// IDs (BRG_HIST_AT: one graph row) at most ID_MOMENT_MAX_S; and every question reads at most ID_READ_MAX bytes of
// pieces (heads, and points where it needs them) - beyond, its answer is cut there and says so
BH_TESTABLE int64_t ID_SPAN_MAX_S = 7 * 86400;
BH_TESTABLE int64_t ID_MOMENT_MAX_S = 3600;
BH_TESTABLE int64_t ID_READ_MAX = int64_t{64} << 20;
BH_TESTABLE size_t ID_KEEP_MAX = size_t{96} << 20;   // (a trace answer's pieces kept between its two passes)
// an ID on every frequency (2026-12-06): an X handle's questions read at most this many of its tracks (the directory's
// entries nearest the span's end; more: said - the trailer's / ACT's flag 64, IDT's flag 4, "cut_cap")
constexpr size_t X_TRACKS_MAX = 64;
// jumping to activity (fix round 2, G2): what a question reads is charged by its measured time, in a unit of the
// time of one byte of an ID piece's head - ID_READ_MAX's byte, ~15 ns on the dev machine (t_nav cost: 15.3 ns a byte
// of a busy track's heads in the store, 12.1 ns archived; docs/dev/bearing-history.md has the table):
// a store query of ten minutes' seconds: ~7.8 us however few rows (a damaged store's empty reads too - G4), ~75 ns a
// row it passes, ~165 ns more a heard one
constexpr int64_t sec_query_cost(int64_t rows, int64_t heard) { return 520 + rows * 5 + heard * 11; }
constexpr int64_t MIN_ROW_COST = 9;   // a store row of a minute (~140 ns: a year of them, 76 ms)
// an archive block of minutes: its bytes read (its integer columns: a few hundred bytes a day - not measurable apart)
constexpr int64_t ar_min_cost(int64_t bytes) { return bytes; }
// an archive block of seconds: ~270 ns a row decoded and up to ~8 ns a byte inflated (noisy lobes; smoother ones
// deflate better, and cost less a row; incompressible ones are stored by deflate, ~2.8 ns a byte: charged 3x their
// time). A steady signal's rows pack to under a byte each: by its bytes alone 2 MiB of them held 30 days, 1.4 s (fix
// round 1) - by its rows too, never under its time
constexpr int64_t ar_sec_cost(int64_t bytes, int64_t rows) { return rows * 18 + bytes * 17 / 32; }
// BRG_HIST_NEXT and BRG_HIST_ACT read at most this much, counted before each unit is read (a bound on the work, not
// on time: the same store gives the same answer, cut at the same place, whatever the machine's load); a step's first
// unit is read whatever it costs (rd_take's force) - beyond, the answer is what was read, cut there and saying so,
// with NEXT's "to" to walk on. NEXT: ~100-125 ms here of the costliest readings (heads of 100 IDs a minute ~20 ns a
// unit, archived noisy seconds ~16)
BH_TESTABLE int64_t NAV_READ_MAX = int64_t{6} << 20;
BH_TESTABLE int64_t ACT_READ_MAX = int64_t{10} << 20;   // (BRG_HIST_ACT of a VFO / track under a minute: ~150 ms here - one question a view)
// lanes by decimator (2026-12-15): a decimator's run on a track goes on across a break of at most RUN_GAP_S without a
// second of it (and without another decimator's second on that track); a run is at most RUN_MAX_S long (then the next
// one starts where it ends: a reader of [a, b) looks for runs starting in [a - RUN_MAX_S, b) only)
constexpr int64_t RUN_GAP_S = 30;
constexpr int64_t RUN_MAX_S = 3600;
constexpr size_t LANE_BLOCKS_MAX = 4000;   // BRG_HIST_LANES: blocks in one answer
// (fix round 1, A2) a lane's BRG_HIST_Q / _AT: the bytes of rows read (a second's row: its lobe + 48, a minute's: its
// histograms + 48 - counted as read, every row of the tracks' hulls, the other decimators' too)
BH_TESTABLE int64_t LANE_READ_MAX = int64_t{12} << 20;   // (~240 ms here at load 5: as an X handle's step)
// BRG_HIST_LANES' bearings (P<frame>): ONE bound for the question's lanes together - a lane's own Q's (review fix 4);
// each lane-segment also counts PK_CALL_COST against it - its fixed cost (~0.2 ms here, what ~12 KB of reading costs):
// 16 lanes x 256 segments were 4096 histograms, 0.9 s here, whatever they read
BH_TESTABLE int64_t PK_READ_MAX = int64_t{12} << 20;
BH_TESTABLE int64_t PK_CALL_COST = int64_t{16} << 10;
constexpr int64_t ATS_MAX_S = 120;         // BRG_HIST_ATS: seconds a question
// a segmented time axis, heard runs, the lanes' bearings (2026-12-15): BRG_HIST_RUNS reads the subject's heard minutes
// within RUNS_MIN_MAX and then the seconds of those not heard throughout within RUNS_SEC_MAX (NEXT's charges) - beyond
// it the answer is the minutes' (res 60); at most RUNS_MAX runs an answer; a segmented question at most SEG_MAX segments
BH_TESTABLE int64_t RUNS_MIN_MAX = int64_t{2} << 20;
BH_TESTABLE int64_t RUNS_SEC_MAX = int64_t{5} << 19;
// (and not tried at all past RUNS_PART_MAX minutes not heard throughout: ~40 us each on the test machine - a cut exact pass
// would cost the whole bound for nothing; a day of them is exact)
BH_TESTABLE size_t RUNS_PART_MAX = 1500;
constexpr int RUNS_MAX = 400;
constexpr size_t SEG_MAX = 256;
// (review fix: a segmented BRG_HIST_Q / _IDT answer's bytes, the container whole - about twice the largest uniform Q
// (2000 rows: ~0.75 MB). Q never reaches it (256 segments and 2000 rows: 1.13 MB at most); IDT with 64 handles of
// ordinary length ~0.7 MB; 64 handles of 600 characters did (14.8 MB). Past it the remaining - older - segments are not
// answered, flag 1, as past the read bound)
BH_TESTABLE size_t SEG_BYTES_MAX = size_t{2} << 20;
std::atomic<bool> g_lanes_ready{false};    // the lanes are kept and the old part rebuilt (the status' lanes / play)
// (a segmented time axis, 2026-12-15) per page the number of its newest BRG_HIST_LANES: a segmented answer whose audio
// columns come in after a newer LANES question of the page is not sent (stale - as a replaced question, no answer)
std::mutex g_lgen_mu;
std::map<uint64_t, uint64_t> g_lgen;
uint64_t lane_gen_bump(uint64_t page) {
    std::lock_guard<std::mutex> lk(g_lgen_mu);
    if (g_lgen.size() > 4096 && !g_lgen.count(page)) g_lgen.clear();   // (pages come and go: bounded - numbers only grow)
    static uint64_t next = 0;
    return g_lgen[page] = ++next;
}
uint64_t lane_gen_now(uint64_t page) {
    std::lock_guard<std::mutex> lk(g_lgen_mu);
    auto it = g_lgen.find(page);
    return it == g_lgen.end() ? 0 : it->second;
}
constexpr size_t QUEUE_MAX = 20000;         // frames waiting for the thread
constexpr size_t RQUEUE_MAX = 20000;        // legacy rows waiting for the thread
constexpr int64_t SYNC_MS = 30000;          // a session's file is made durable this often (as the logger did)
BH_TESTABLE int EXPORT_CHUNK = 500;
BH_TESTABLE int64_t CHUNK_MAX_BYTES = rot::CHUNK_BYTES;   // a chunk ends when it holds about this much (bearing_rotate.hpp)
constexpr size_t HANDOFF_MAX = 10000;       // rows waiting for a session's file at most (~3 KB each: ~30 MB)           // rows read + written per step of an export
constexpr double CSV_ROW_BYTES = 2400, SQL_ROW_BYTES = 460;   // an exported row's size (estimates for the free-space check)
constexpr int64_t FREE_RESERVE = sqspace::RESERVE; // an export leaves this much of the disk free
constexpr double BASE_SIGMA_DEG = 2.0;      // as rdf_mapper: MUSIC / site spread of one frame
// hist encoding (mins): u = 20 log2(1 + 16 v), v = confidence-weighted frames in the bin
constexpr double HIST_K = 20.0, HIST_S = 16.0;

#ifdef BHIST_TEST
int64_t bhist_test_now_ms();
int64_t bhist_test_steady_ms();
int64_t now_ms() { return bhist_test_now_ms(); }
int64_t steady_ms() { return bhist_test_steady_ms(); }
std::function<void(rot::Params&)> g_test_params;
std::function<void()> g_test_after_recover;   // (a test: after a pass's recovery, before the rotation)
std::function<int64_t()> g_test_avail;   // (the test's disk: the free bytes a copy sees)
std::function<std::vector<std::pair<int, double>>()> g_test_vfos;   // (the test's VFOs for watch(): id, frequency)
std::function<void()> g_test_mid_scan;   // (the test: between the store scan's read and its merge)
#else
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}
// intervals (flush, size check, a session's sync): not the wall clock, which can jump
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif

double wrap360(double a) {
    a = std::fmod(a, 360.0);
    return a < 0 ? a + 360 : a;
}

std::string num(double v, int prec) {
    if (!is_finite_value(v)) return "null";
    char b[40];
    snprintf(b, sizeof b, "%.*f", prec, v);
    return b;
}

std::string b64(const uint8_t* d, size_t n) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (d[i] << 16) | ((i + 1 < n ? d[i + 1] : 0) << 8) | (i + 2 < n ? d[i + 2] : 0);
        o += T[(v >> 18) & 63];
        o += T[(v >> 12) & 63];
        o += i + 1 < n ? T[(v >> 6) & 63] : '=';
        o += i + 2 < n ? T[v & 63] : '=';
    }
    return o;
}

using rot::deflate_bytes;
using rot::inflate_bytes;
std::string pack_spec(const std::vector<uint8_t>& u) { return rot::pack_spec(u.data(), u.size()); }
using rot::unpack_spec;
template <typename T> void put(std::string& s, T v) { s.append(reinterpret_cast<const char*>(&v), sizeof v); }

int ant_code(const std::string& a) { return a == "UCA" ? 0 : a == "ULA" ? 1 : 2; }
const char* ant_name(int c) { return c == 0 ? "UCA" : c == 1 ? "ULA" : "Custom"; }

// sub-bin peak of a 360 x 1 deg lobe (parabola)
double lobe_peak(const float* v) {
    int m = 0;
    for (int k = 1; k < BINS; k++)
        if (v[k] > v[m]) m = k;
    const double a = v[(m + BINS - 1) % BINS], b = v[m], c = v[(m + 1) % BINS];
    const double den = a - 2 * b + c;
    const double d = den < 0 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
    return wrap360(m + d);
}

// --- state shared with the other threads (mu) -------------------------------

struct Track {
    int64_t id = 0;
    double freq = 0;
    std::string tid;
    int64_t first_s = 0, last_s = 0;
    int vfo = -1;             // the VFO feeding it now (-1: none)
};
// an entry of the earlier frequencies' list (BRG_HIST_TRACKS - the doc's "Earlier frequencies")
struct TkEntry {
    int64_t id = 0;
    double freq = 0;
    int64_t first_s = 0, last_s = 0;
    int vfo = -1;
};
struct Shared {
    std::mutex mu;
    std::map<int64_t, Track> tracks;
    std::map<int, int64_t> vfo_track;      // a VFO's current (or last) track
    std::map<int, int64_t> vfo_seen_ms;    // when a VFO was last watched (steady ms)
    int64_t bytes = 0, file_bytes = 0, oldest_s = 0, rows_s = 0;
    // (W24) the store's seconds recorded (its chunks'), the disk's free bytes (the last pass: -1 unknown); By time: the
    // seconds kept (store + archives, the last pass; -1 not known), the oldest kept second (0: all kept), the disk
    // rule deleted and less than asked is kept
    int64_t rec_s = 0, free = -1, keep_kept = -1, keep_cut = 0;
    bool keep_short = false, disk_cut_seen = false;   // (disk_cut_seen: the disk cut by-time data - also in a grace)
    int64_t recs_since_s = 0;              // the legacy rows are stored from then on (format 2; older seconds: rebuilt from secs)
    int64_t trimmed_s = 0;                 // after the size limit deleted: nothing before this is stored (0: no claim)
    std::string err;                       // the database could not be opened
    std::string write_err;                 // the last write failed (cleared by the next good one)
    bool sandbox = false;
    uint64_t ver = 1, sent_ver = 0;
    int64_t sent_ms = 0;
    // the archives (the arch thread keeps them; readers take a copy)
    std::string store;                     // this store's id (its archives say it)
    std::vector<arch::FileInfo> files;     // every archive file, seq order
    uint64_t arch_ver = 1, arch_sent_ver = 0;
    uint64_t pub_seq = 0;   // publish_files() runs (a file written before one began is in the list after it)
    std::string arch_busy, arch_err;
    double arch_pct = 0;
    int64_t grace_until_ms = 0;            // (unused since round 5)
    std::string arch_notice;               // said once a run: an older copy of the recording was found (new 2)
    bool lost = false;                     // something recorded was ever deleted (trimmed is a claim then)
    // the earlier frequencies (the doc's "Earlier frequencies"): the tracks with rows in the store - the
    // archive thread's scan of the minutes' keys (st_scan) + the tracks the worker wrote since (st_add) - those
    // deleted meanwhile (st_del); ready after the first scan. The list as last given out and its version
    // (tk_ver: changes whenever the list does - the status' tracks_ver)
    std::set<int64_t> st_has, st_add, st_del;
    bool st_scanning = false, st_ready = false;
    std::vector<TkEntry> tk_list;
    bool tk_ready = false;
    uint32_t tk_ver = 0;
    // the bearing audio's pairing (audio_track): per VFO and second, the tracks
    // its rows went under (frames at their time, watches at theirs) and the
    // span of those moments in the second
    struct RowNote {
        int64_t track = 0;
        int64_t lo = 0, hi = 0;            // wall ms
    };
    std::map<int, std::map<int64_t, std::vector<RowNote>>> rows;
    struct Last {
        uint64_t id = 0;
        std::string cmd, msg;
        bool ok = true;
    } last;
};
Shared& SH() {
    // never destroyed: threads may run while the process exits. The list's version starts anywhere: a page that
    // kept a list of the run before is not told "the same" by a number that only happens to match
    static Shared* s = [] {
        auto* p = new Shared;
        p->tk_ver = static_cast<uint32_t>(std::random_device{}());
        return p;
    }();
    return *s;
}

std::atomic<bool> g_on{true};               // (W20: never off - no BRG_HIST:0; kept for the readers' gates)
std::atomic<double> g_mb{DEFAULT_MB};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_running{false};
std::atomic<int> g_interval_ms{1000};       // the recording gate's period (LOG_INTERVAL:; status interval_ms)
std::atomic<bool> g_mb_known{false};
std::atomic<bool> g_restored{false};        // the settings replay ran: the tuning is known (before it the
                                            // receiver takes heimdall's data for its default 100 MHz)        // the persisted size limit is set: nothing is trimmed before
std::atomic<uint64_t> g_delivered{0};       // legacy rows numbered up to this are written (or dropped) by the worker
std::atomic<bool> g_sess_any{false};        // a session wants the rows the worker writes
std::atomic<bool> g_files_changed{false};
// (recordings, round 4) the newest chunk number issued (k_next - 1): a mark keeps it - rows of a later chunk inside an
// older recording's span were written after its mark (the clock set back over it)
std::atomic<int64_t> g_kpos{0};
std::atomic<int64_t> g_krenum{0};   // (meta k_renum: the recovery's renumberings - a mark of another count has no position)
std::atomic<bool> g_db_ready{false};
std::atomic<double> g_arch_mb{ARCH_DEFAULT_MB};
std::atomic<int> g_arch_days{0};
std::atomic<int64_t> g_keep_h{0};
// (2026-12-28) By size: ONE limit for the store, its archives, the audio and the spectrum (BRG_TOTAL_MB). Always one -
// 0 only in a text of limits from before it
std::atomic<double> g_total_mb{TOTAL_DEFAULT_MB};
std::atomic<bool> g_disk_tight{false};
const auto g_t_start = std::chrono::steady_clock::now();   // (the disk's log line: seconds since the start - the real clock)        // (fix round 1) By time, the disk under its margin: free pages go back            // (W24) By time: keep the newest this many hours recorded (0: By size)
std::atomic<int64_t> g_grace_steady{0};     // (unused since round 5: the grace is g_gr's running time)
// the grace after a page's limit change: 10 min of the receiver RUNNING since the change - counted by the
// worker at each write (every FLUSH_MS) and kept in the store's meta (lim_pending, grace_run_ms) across
// starts, not the wall clock (a Pi without a clock battery starts with a wrong time) nor one process's
// steady clock (a receiver that never runs 10 minutes in one go would never apply them). Until it has
// passed the limits applied before (meta lim_applied) stay in force: the store and the archives are
// bounded all along. A start credits FLUSH_MS (the count since the last write may be lost with the power).
struct GraceState {
    bool on = false;
    std::string applied;    // the limits in force (limits_text())
    std::string pending;    // the page's limits, waiting for the grace
    int64_t run_ms = 0;     // running time since the change
    int64_t last = 0;       // steady ms of the last count
    bool dirty = false;     // to be written into the store's meta
};
std::mutex g_gr_mu;
GraceState g_gr;
// (W24) the store's write rate: what its writes take in its pages (the used bytes after a write less before it) an
// hour, over the last hour - or since recording began (-1: the first minute, or not recording); sampled every write
struct WriteRate {
    std::mutex mu;
    std::deque<std::pair<int64_t, int64_t>> q;   // (steady ms, wrote)
    int64_t wrote = 0, rate = -1, rate_s = 0;
    bool on = false;
};
WriteRate g_wrate;
constexpr int64_t WRATE_WIN_MS = 3600000, WRATE_MIN_MS = 60000;
void wrate_tick(int64_t add, bool on) {
    std::lock_guard<std::mutex> lk(g_wrate.mu);
    WriteRate& w = g_wrate;
    const int64_t ts = steady_ms();
    w.wrote += std::max<int64_t>(0, add);
    if (on != w.on) w.q.clear();
    w.on = on;
    if (!on) {
        w.rate = -1;
        w.rate_s = 0;
        return;
    }
    w.q.push_back({ts, w.wrote});
    while (w.q.size() > 1 && ts - w.q[1].first >= WRATE_WIN_MS) w.q.pop_front();
    const int64_t span = ts - w.q.front().first;
    w.rate_s = span / 1000;
    w.rate = span >= WRATE_MIN_MS ? std::llround(static_cast<double>(w.wrote - w.q.front().second) * 3600000.0 / static_cast<double>(span)) : -1;
}
int64_t grace_ms();
// wall s when the grace ends (0: none) - for the status
int64_t grace_end_s() {
    std::lock_guard<std::mutex> lk(g_gr_mu);
    if (!g_gr.on) return 0;
    return now_ms() / 1000 + std::max<int64_t>(0, grace_ms() - g_gr.run_ms) / 1000;
}
int g_arch_fail_run = 0;                    // (the archive thread) passes in a row whose archive write failed
std::atomic<bool> g_need_recover{false};    // (the archive thread; the start) a copy a failed delete left, or a recovery that could not complete: recover() before the next pass
std::string g_recover_why;                  // why the last recovery did not complete (under SH().mu)
constexpr int RECOVER_WAIT = 3;             // passes a failing recovery holds the rotation back at most (round 7)
// the limits as a string (meta 'lim_applied': the limits the last pass that could delete applied): "mb,arch_mb,days" -
// and By time (W24) ",keep_h" after them (an older build reads the first three). By size since 2026-12-28 the total
// limit after that, "0,0,days,0,total_mb": the first two act no more
struct Lims {
    double mb = 0, amb = 0;   // (amb -1: archives on with no size bound - a looser text only)
    int days = 0;
    long long keep_h = 0;     // By time: hours recorded kept (0: By size)
    double tot = 0;           // By size: the limit of everything (0: a text from before it, By time, a looser text)
};
bool lims_parse(const std::string& t, Lims* l) {
    *l = Lims{};
    const int n = std::sscanf(t.c_str(), "%lf,%lf,%d,%lld,%lf", &l->mb, &l->amb, &l->days, &l->keep_h, &l->tot);
    if (n < 3) return false;
    if (n < 4 || l->keep_h < 0) l->keep_h = 0;
    if (n < 5 || l->keep_h > 0 || !(l->tot > 0)) l->tot = 0;
    return true;
}
std::string lims_text(const Lims& l) {
    char b[128];
    if (l.keep_h > 0) snprintf(b, sizeof b, "%.6f,%.6f,%d,%lld", l.mb, l.amb, l.days, l.keep_h);
    else if (l.tot > 0) snprintf(b, sizeof b, "0,0,%d,0,%.6f", l.days, l.tot);
    else snprintf(b, sizeof b, "%.6f,%.6f,%d", l.mb, l.amb, l.days);
    return b;
}
std::string limits_text() {
    Lims l;
    l.mb = g_mb.load();
    l.amb = g_arch_mb.load();
    l.days = g_arch_days.load();
    l.keep_h = g_keep_h.load();
    if (l.keep_h == 0) l.tot = g_total_mb.load();
    return lims_text(l);
}
// per limit the one that deletes less (the grace holds back only what a stricter limit would delete): the store's and
// the archives' the larger - archives on over off -, the age limit off or the longer; a text that does not parse: the
// other one. (W24) By time against By size: archives on with no size bound, no age limit, no time limit - nothing
// deleted that either keeps; both By time: the longer time. The total limit against another kind - the separate limits
// of before it, By time -: the same; two totals: the larger
std::string looser_text(const std::string& a, const std::string& b) {
    Lims x, y;
    if (!lims_parse(a, &x)) return b;
    if (!lims_parse(b, &y)) return a;
    Lims o;
    o.mb = std::max(x.mb, y.mb);
    if (x.keep_h > 0 && y.keep_h > 0) {
        o.keep_h = std::max(x.keep_h, y.keep_h);
        o.amb = std::max(x.amb, y.amb);
    } else if (x.keep_h > 0 || y.keep_h > 0 || (x.tot > 0) != (y.tot > 0)) {
        o.amb = -1;
    } else {
        o.amb = std::max(x.amb, y.amb);
        o.tot = std::max(x.tot, y.tot);
        o.days = x.days == 0 || y.days == 0 ? 0 : std::max(x.days, y.days);
    }
    return lims_text(o);
}
// a change that deletes less in every respect (applies at once): the store's limit not lower, the age limit off or
// not shorter, and the archives' limit not lower - archives switched on is NOT that (round 7: with archives off the
// existing files had no size bound; a size limit is a tightening for them). (W24) By size -> By time and back are
// not that (each deletes what the other keeps); By time to a longer time is
bool deletes_less(const std::string& applied, const std::string& now) {
    Lims a, n;
    if (!lims_parse(applied, &a) || !lims_parse(now, &n)) return false;
    if ((n.tot > 0) != (a.tot > 0)) return false;
    if (!(n.mb >= a.mb) || !(n.tot >= a.tot)) return false;
    if (n.keep_h > 0 || a.keep_h > 0) return n.keep_h > 0 && a.keep_h > 0 && n.keep_h >= a.keep_h;
    const bool arch_ok = a.amb > 0 ? n.amb >= a.amb : n.amb == 0;
    return arch_ok && (n.days == 0 || (a.days != 0 && n.days >= a.days));
}
int64_t grace_ms() {
    // the deletion grace after a limit change (as the decoder log's: KRAKEN_LOGRET_GRACE_S shortens it for tests)
    static const int64_t g = [] {
        const char* e = std::getenv("KRAKEN_LOGRET_GRACE_S");
        return e && *e ? std::max<int64_t>(0, std::atoll(e)) * 1000 : int64_t{600000};
    }();
    return g;
}

// --- the live waterfall's rings (live_mu) -------------------------------------
struct LiveRing {
    double freq = 0;
    std::deque<std::pair<uint64_t, std::string>> rows;
};
std::mutex live_mu;
std::map<int, LiveRing> live;
uint64_t live_seq = 0;

// --- frames + jobs for the thread (q_mu) ----------------------------------------
struct QF {
    int vfo;
    double freq;
    int64_t t_ms;
    std::array<uint8_t, BINS> lobe;        // as recorded (north by the heading used; relative without one)
    std::array<uint8_t, BINS> raw;         // relative (the array's front, clockwise)
    float conf, sig;
    uint32_t flags;
    double lat, lon, hdg, spd;
    double hg, hc, hf;                     // the GPS course / compass / fixed heading (NaN: none)
    int hb;                                // arch::HB_* bits
};
// an ID's result (id_frame; bearing_ids.hpp): its bearing as recorded and the headings of its moment
struct QI {
    int vfo;
    double freq;
    int64_t t_ms;
    std::string tid, label, plugin;
    bool packet;
    int n;
    double rec;
    float conf;
    bids::Hd hd;
    bool has_lobe = false;                 // (the lobe per ID, 2026-12-20) its lobe as recorded: 360 x 1 deg, min..max
    std::array<uint8_t, BINS> lobe;
    size_t bytes() const { return sizeof(QI) + tid.capacity() + label.capacity() + plugin.capacity(); }
};
constexpr size_t IQUEUE_MAX = 50000;      // ID results waiting for the thread (500 talkers x 10 frames x 10 s)
// ... and their bytes at most (each carries its lobe since 2026-12-20: ~0.5 kB - 50,000 results ~25 MB; beyond either
// bound the oldest is given up, counted in ids.dropped)
constexpr size_t IQUEUE_MAX_BYTES = size_t{32} << 20;
size_t g_qi_bytes = 0;                     // (q_mu) the queue's bytes
std::atomic<bool> g_ids_on{true};          // BRG_HIST_IDS
std::mutex q_mu;
std::condition_variable q_cv;
std::deque<QF> qf;
std::deque<QI> qi;                         // ID results (q_mu)
std::atomic<uint64_t> g_qi_lost{0};        // dropped from a full queue (the status's ids.dropped)
std::deque<std::pair<uint64_t, DoaRecord>> qr;   // the data points' rows (point), numbered in queue order
uint64_t g_rec_seq = 0;                    // (q_mu) the number of the last row queued
std::deque<std::function<void()>> jobs;
std::thread worker_thr, export_thr;

void post(std::function<void()> j) {
    {
        std::lock_guard<std::mutex> lk(q_mu);
        jobs.push_back(std::move(j));
    }
    q_cv.notify_one();
}

void mark_changed() { SH().ver++; }   // caller holds SH().mu

// ---- the earlier frequencies (BRG_HIST_TRACKS; the doc's "Earlier frequencies") ------
// (SH().mu held) the list now: every track of the store in use with tid "" that has rows the graph can show -
// per-second or per-minute rows in the store (st_has) or in one of this store's readable archive files (as the
// readers take them: rot::store_files) -, ordered by frequency, then by id
std::vector<TkEntry> tk_build_locked() {
    Shared& S = SH();
    std::set<int64_t> in_arch;
    if (!S.store.empty())
        for (const auto& f : S.files)
            if (f.ok && !f.missing && f.store == S.store)
                for (const auto& t : f.tracks)
                    if (t.secs > 0 || t.mins > 0) in_arch.insert(t.id);
    std::vector<TkEntry> out;
    for (const auto& [id, t] : S.tracks)
        if (t.tid.empty() && (S.st_has.count(id) || in_arch.count(id))) out.push_back(TkEntry{id, t.freq, t.first_s, t.last_s, t.vfo});
    std::sort(out.begin(), out.end(), [](const TkEntry& a, const TkEntry& b) { return a.freq != b.freq ? a.freq < b.freq : a.id < b.id; });
    return out;
}
// (SH().mu held) the list as given out (the status' tracks_ver, BRG_HIST_TRACKS) made again; its version moves when
// it changed: an entry added or gone, its frequency or VFO, the first / last second of one no VFO is on (a watched
// one's last moves at every write - not a change: the status' vfos[] carry it), or the list became ready (until
// then it is empty)
void tk_refresh_locked() {
    Shared& S = SH();
    // (before the first scan of the store the list is not known: none, ready false)
    std::vector<TkEntry> now = S.st_ready ? tk_build_locked() : std::vector<TkEntry>{};
    auto same = [](const TkEntry& a, const TkEntry& b) {
        return a.id == b.id && a.freq == b.freq && a.vfo == b.vfo && (a.vfo >= 0 || (a.first_s == b.first_s && a.last_s == b.last_s));
    };
    if (S.st_ready != S.tk_ready || now.size() != S.tk_list.size() || !std::equal(now.begin(), now.end(), S.tk_list.begin(), same)) S.tk_ver++;
    S.tk_list = std::move(now);
    S.tk_ready = S.st_ready;
}
// {"brg_hist_tracks":{req, ver, ready, tracks:[{track, mhz, first, last, vfo}]}} - to the page that asked
std::string tracks_message(uint32_t req) {
    std::ostringstream o;
    std::lock_guard<std::mutex> lk(SH().mu);
    tk_refresh_locked();
    const Shared& S = SH();
    o << "{\"brg_hist_tracks\":{\"req\":" << req << ",\"ver\":" << S.tk_ver << ",\"ready\":" << (S.tk_ready ? "true" : "false") << ",\"tracks\":[";
    bool first = true;
    for (const auto& e : S.tk_list) {
        o << (first ? "" : ",") << "{\"track\":" << e.id << ",\"mhz\":" << num(e.freq / 1e6, 6) << ",\"first\":" << e.first_s << ",\"last\":" << e.last_s
          << ",\"vfo\":" << e.vfo << "}";
        first = false;
    }
    o << "]}}";
    return o.str();
}

// --- the bearing audio's pairing (audio_track; bearing_audio.hpp) ---------------
// Where a row is made (take: a frame, watch: a watched VFO) its VFO, track and
// moment are noted. A moment of audio pairs with the rows of its VFO in its
// second (the one nearest in time if there are several tracks); a second
// without a row of that VFO takes the nearest row within AUD_NEAR_MS (T4: the
// rows' moments and the audio's agree that well); none: no row - not kept
constexpr int64_t AUD_NEAR_MS = 500;
constexpr int64_t AUD_KEEP_S = 600;        // seconds of notes kept per VFO
std::atomic<int64_t> g_aud_progress{INT64_MIN};   // wall ms the worker's last pass watched (its rows up to it are made)
void note_row(int vfo, int64_t track, int64_t t) {   // caller holds SH().mu
    auto& m = SH().rows[vfo];
    const int64_t s = floor_div(t, 1000);
    auto& v = m[s];
    bool found = false;
    for (auto& n : v)
        if (n.track == track) {
            n.lo = std::min(n.lo, t);
            n.hi = std::max(n.hi, t);
            found = true;
        }
    if (!found) v.push_back({track, t, t});
    while (!m.empty() && m.begin()->first < s - AUD_KEEP_S) m.erase(m.begin());
}

// ============================================================================
// The store's checkpoints (2026-12-20; the doc's "Checkpoints on their own thread")
// ============================================================================
// SQLite's automatic checkpoint ran inside the worker's COMMIT: on a Pi's SD card its fsync of the store's scattered
// pages held a 5-s flush up to 20 s (and every Bearings answer behind it). Now a commit only looks at the WAL's size
// (Db::on_wal): past CKPT_WAL_BYTES a thread of its own checkpoints it on its own connection, PASSIVE - it never
// waits for the writer or a reader, and they never wait for it. Past CKPT_CEIL_BYTES (the checkpointer stalled) the
// worker checkpoints in its commit as before, after the checkpointer's: the WAL stays bounded (a reader holding an
// old snapshot pins it, as before). The other checkpoints (a tight disk's delete steps, the close) wait for the
// checkpointer's too - one at a time (SQLite answers BUSY to a second)
#define BHIST_CKPT 1   // (the store harness: the counters exist)
BH_TESTABLE int64_t CKPT_WAL_BYTES = 4096 * 1000;   // (bearing_audio.cpp's WAL_CHECKPOINT_BYTES: SQLite's 1000 pages)
BH_TESTABLE int64_t CKPT_CEIL_BYTES = int64_t{64} << 20;
std::mutex g_ck_run;                      // held through every checkpoint of the store
std::mutex g_ck_mu;                       // (the checkpointer's wake-up)
std::condition_variable g_ck_cv;
bool g_ck_kick = false, g_ck_quit = false;
std::atomic<bool> g_ck_up{false};         // the checkpointer runs (else the worker checkpoints at CKPT_WAL_BYTES itself)
std::atomic<bool> g_ck_in{false};         // (a test: a checkpoint is running)
// the status' ckpt: the checkpointer's checkpoints since the start (count, their ms, the longest), the worker's own
// at the ceiling
std::atomic<int64_t> g_ck_n{0}, g_ck_ms{0}, g_ck_max{0}, g_ck_own{0};
int64_t mono_ms() {   // (a checkpoint's time: the real clock, also in a test)
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// a checkpoint of the store on connection d, after any other one has ended; who: 0 the checkpointer, 1 the worker
// at the ceiling, 2 another (not counted)
int ck_run(sqlite3* d, int mode, int who) {
    // (the test: a kill before / inside / after a checkpoint; a hook that throws is not followed here - another
    // thread, or inside SQLite's commit)
    auto point = [](const char* w) {
        try {
            arch::crash_point(w);
        } catch (...) {
        }
    };
    std::lock_guard<std::mutex> lk(g_ck_run);
    const int64_t s0 = mono_ms();
    g_ck_in = true;
    point("ckpt:begin");
    const int rc = sqlite3_wal_checkpoint_v2(d, nullptr, mode, nullptr, nullptr);
    point("ckpt:end");
    g_ck_in = false;
    const int64_t t = mono_ms() - s0;
    if (who == 1) g_ck_own.fetch_add(1);
    if (who != 0) return rc;
    g_ck_n.fetch_add(1);
    g_ck_ms.fetch_add(t);
    if (t > g_ck_max.load()) g_ck_max.store(t);   // (the checkpointer only: one thread)
    static int64_t said = 0;
    if (t >= 1000 && (said == 0 || s0 - said >= 60000)) {
        said = s0;
        std::cout << "Bearing history: a checkpoint of the store took " << t << " ms (the disk is slow; recording goes on)" << std::endl;
    }
    return rc;
}
void ck_kick() {
    {
        std::lock_guard<std::mutex> lk(g_ck_mu);
        g_ck_kick = true;
    }
    g_ck_cv.notify_one();
}
void ck_main() {
    sqlite3* c = nullptr;
    if (sqlite3_open_v2(DB_FILE, &c, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        std::cerr << "Bearing history: the checkpointer cannot open " << DB_FILE << " (" << (c ? sqlite3_errmsg(c) : "?")
                  << "): the worker checkpoints itself" << std::endl;
        if (c) sqlite3_close(c);
        return;
    }
    sqlite3_busy_timeout(c, 2000);
    // (synced as the worker's: the WAL before, the store after a checkpoint; a first read opens the WAL - a connection
    // that has read nothing checkpoints nothing)
    sqlite3_exec(c, "PRAGMA synchronous=NORMAL; SELECT COUNT(*) FROM sqlite_master;", nullptr, nullptr, nullptr);
    g_ck_up = true;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_ck_mu);
            g_ck_cv.wait(lk, [] { return g_ck_kick || g_ck_quit; });
            if (g_ck_quit) break;
            g_ck_kick = false;
        }
        ck_run(c, SQLITE_CHECKPOINT_PASSIVE, 0);
    }
    g_ck_up = false;
    sqlite3_close(c);
}
// the checkpointer's thread: started when the worker's store opened, stopped before it closes (a process that ends
// without the stop: here)
struct CkThread {
    std::thread t;
    void start() {
        stop();
        {
            std::lock_guard<std::mutex> lk(g_ck_mu);
            g_ck_kick = g_ck_quit = false;
        }
        t = std::thread([] {
#ifdef __linux__
            pthread_setname_np(pthread_self(), "bhist-ckpt");
#endif
            ck_main();
        });
    }
    void stop() {
        if (!t.joinable()) return;
        {
            std::lock_guard<std::mutex> lk(g_ck_mu);
            g_ck_quit = true;
        }
        g_ck_cv.notify_one();
        t.join();
        g_ck_up = false;
    }
    ~CkThread() { stop(); }
};
CkThread g_ck_thr;
std::string ck_status_json() {
    return "{\"n\":" + std::to_string(g_ck_n.load()) + ",\"max_ms\":" + std::to_string(g_ck_max.load()) + ",\"own\":" + std::to_string(g_ck_own.load()) + "}";
}

// ============================================================================
// The database (the worker thread only)
// ============================================================================
struct Db {
    sqlite3* db = nullptr;
    bool lanes_ok = false;   // (the lanes table exists)
    sqlite3_stmt *ins_sec = nullptr, *ins_min = nullptr, *get_min = nullptr, *ins_rec = nullptr, *up_chunk = nullptr;
    sqlite3_stmt *ins_idp = nullptr, *get_idp = nullptr, *ins_ids = nullptr, *get_ids = nullptr;   // (IDs)
    sqlite3_stmt* upd_idp = nullptr;   // (fix round 3, H1: a row's points rewritten, its stored lobes left as they are)
    std::string why;   // open() failed: the reason (the status' err)
    int fails = 0;      // ... how often in a row (the worker tries again: a reason is logged once)
    std::string said_;
    void say_why() {
        if (why != said_) std::cerr << "Bearing history: " << why << std::endl;
        said_ = why;
    }
    bool open() {
        why.clear();
        if (open_()) return true;
        fails++;
        return false;
    }
    bool open_() {
        if (sqlite3_open(DB_FILE, &db) != SQLITE_OK) {
            why = std::string("cannot open ") + DB_FILE + ": " + (db ? sqlite3_errmsg(db) : "?");
            say_why();
            if (db) sqlite3_close(db);
            db = nullptr;
            return false;
        }
        sqlite3_busy_timeout(db, 2000);
        // a store of a NEWER format (a newer program wrote it, this one is older):
        // not touched - nothing is written into it, nothing is deleted
        {
            const std::string f0 = text("SELECT value FROM meta WHERE key='format'");
            if (!f0.empty() && std::atoi(f0.c_str()) > 3) {
                why = std::string(DB_FILE) + " is from a newer kraken_doa (format " + f0 + "): move it away to record";
                say_why();
                sqlite3_close(db);
                db = nullptr;
                return false;
            }
        }
        // incremental auto-vacuum (takes effect on a new file only): the worker
        // can give space back after the limit was lowered or a delete
        const char* schema =
            "PRAGMA auto_vacuum=INCREMENTAL;"
            "PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=NORMAL;"
            "PRAGMA secure_delete=FAST;"           // (deleted pages not written over with zeros: SD cards)
            "PRAGMA journal_size_limit=4194304;"   // the WAL back to <= 4 MB after a checkpoint
            "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);"
            "CREATE TABLE IF NOT EXISTS tracks(id INTEGER PRIMARY KEY, freq_hz INTEGER, tid TEXT, first_s INTEGER, last_s INTEGER);"
            // format 3: k (the chunk a row was written in: recording order -
            // bearing_rotate.hpp), the headings of every source (hg, hc, hf, hb)
            // and the minutes' histograms per bearing frame
            "CREATE TABLE IF NOT EXISTS secs(t INTEGER NOT NULL, track INTEGER NOT NULL, nf INTEGER NOT NULL, snr INTEGER,"
            " sq INTEGER, conf INTEGER, pk INTEGER, flags INTEGER, lat INTEGER, lon INTEGER, hdg INTEGER, spd INTEGER,"
            " sig INTEGER, lobe BLOB, k INTEGER, hg INTEGER, hc INTEGER, hf INTEGER, hb INTEGER, PRIMARY KEY(t, track)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS mins(t INTEGER NOT NULL, track INTEGER NOT NULL, nsec INTEGER, non INTEGER,"
            " nfr INTEGER, snr INTEGER, hist BLOB, k INTEGER, hraw BLOB, hgps BLOB, hcmp BLOB, hfix BLOB, ngps INTEGER,"
            " ncmp INTEGER, nfix INTEGER, PRIMARY KEY(t, track)) WITHOUT ROWID;"
            // format 2: the legacy DoA rows (a format-1 file - the bearing
            // history before it was the DoA recording - gets them from now on;
            // its sel table, of the first round's regions, is left alone)
            "CREATE TABLE IF NOT EXISTS recs(t INTEGER NOT NULL, track INTEGER NOT NULL, vfo INTEGER, dt INTEGER,"
            " brg REAL, conf REAL, pw REAL, lp REAL, freq INTEGER, ant INTEGER, sid INTEGER, lat REAL, lon REAL,"
            " hdg REAL, hs INTEGER, smax REAL, spec BLOB, k INTEGER, PRIMARY KEY(t, track)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS strs(id INTEGER PRIMARY KEY, s TEXT UNIQUE);"
            "CREATE TABLE IF NOT EXISTS chunks(k INTEGER PRIMARY KEY, t_lo INTEGER, t_hi INTEGER, nsec INTEGER, bytes INTEGER, day INTEGER);"
            // IDs in the history (2026-12-05, bearing_ids.hpp; additive - an older program never looks at them):
            // idp = a piece per track, minute and chunk (its row moves with its chunk: rotation, archives); ids = the
            // directory (an entry per track and ID text: its latest label, first / last second, points recorded)
            // (lb, 2026-12-20: the lobe per ID - its seconds' lobes, bids::enc_lobes; NULL: none. An older program names
            // its columns: it reads and writes the others, and a row it writes has no lobes)
            "CREATE TABLE IF NOT EXISTS idp(t INTEGER NOT NULL, track INTEGER NOT NULL, k INTEGER NOT NULL, n INTEGER, hd BLOB, pts BLOB, lb BLOB);"
            "CREATE UNIQUE INDEX IF NOT EXISTS idp_key ON idp(t, track, k);"
            "CREATE INDEX IF NOT EXISTS idp_tr ON idp(track, t);"
            "CREATE INDEX IF NOT EXISTS idp_k ON idp(k);"
            // (recordings, round 4) the points a recording's delete took from each (track, ID) and its span, until the
            // directory step has counted them off (a delete cut off goes on from here; additive)
            "CREATE TABLE IF NOT EXISTS del_ids(track INTEGER NOT NULL, tid TEXT NOT NULL, a INTEGER NOT NULL, b INTEGER NOT NULL, n INTEGER NOT NULL,"
            " PRIMARY KEY(track, tid, a, b)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS ids(track INTEGER NOT NULL, tid TEXT NOT NULL, label TEXT, plugin TEXT, packet INTEGER, first_s INTEGER,"
            " last_s INTEGER, npts INTEGER, PRIMARY KEY(track, tid)) WITHOUT ROWID;"
            "CREATE INDEX IF NOT EXISTS ids_last ON ids(last_s);";
        const std::string fmt0 = text("SELECT value FROM meta WHERE key='format'");
        char* e = nullptr;
        if (sqlite3_exec(db, schema, nullptr, nullptr, &e) != SQLITE_OK ||
            !add_cols("secs", {"k INTEGER", "hg INTEGER", "hc INTEGER", "hf INTEGER", "hb INTEGER"}) || !add_cols("recs", {"k INTEGER"}) ||
            !add_cols("mins", {"k INTEGER", "hraw BLOB", "hgps BLOB", "hcmp BLOB", "hfix BLOB", "ngps INTEGER", "ncmp INTEGER", "nfix INTEGER"}) ||
            !add_cols("idp", {"lb BLOB"})) {
            why = std::string("cannot open ") + DB_FILE + ": " + (e ? e : sqlite3_errmsg(db));
            say_why();
            sqlite3_free(e);
            sqlite3_close(db);
            db = nullptr;
            return false;
        }
        // an ID on every frequency, jumping to activity (2026-12-06; additive, built at the first open): where an ID
        // text of a plugin was heard (BRG_HIST_IDW, the X handle's tracks), and a track's heard minutes without reading
        // the minutes' histograms (BRG_HIST_NEXT / BRG_HIST_ACT of a VFO or track). Each on its own: one that cannot be
        // built (a full disk, an object of its name) is said once and the store opens and records - the questions
        // that use it answer from the tables, slower
        for (const char* ix : {"CREATE INDEX IF NOT EXISTS ids_tp ON ids(tid, plugin);", "CREATE INDEX IF NOT EXISTS mins_on ON mins(track, t, non) WHERE non > 0;"}) {
            char* ie = nullptr;
            if (sqlite3_exec(db, ix, nullptr, nullptr, &ie) != SQLITE_OK)
                std::cerr << "Bearing history: an index of " << DB_FILE << " could not be built (" << (ie ? ie : sqlite3_errmsg(db))
                          << "): the ID / activity questions answer slower" << std::endl;
            sqlite3_free(ie);
        }
        // lanes by decimator (2026-12-15; additive - an older program ignores the table): a run = decimator vfo fed track
        // from second t0 to t1 (exclusive); src 0 written as it happened, 1 rebuilt from the legacy rows, vfo -1: not
        // known (rebuilt). Not chunked: kept in the store whatever the rotation moves (pruned below the recording's
        // oldest second). A table that cannot be made: said once, the store records without lanes
        {
            char* le = nullptr;
            lanes_ok = sqlite3_exec(db,
                                    "CREATE TABLE IF NOT EXISTS lanes(id INTEGER PRIMARY KEY, vfo INTEGER NOT NULL, track INTEGER NOT NULL, t0 INTEGER NOT NULL,"
                                    " t1 INTEGER NOT NULL, src INTEGER NOT NULL DEFAULT 0);"
                                    "CREATE INDEX IF NOT EXISTS lanes_t0 ON lanes(t0);"
                                    "CREATE INDEX IF NOT EXISTS lanes_vt ON lanes(vfo, t0);",
                                    nullptr, nullptr, &le) == SQLITE_OK;
            if (!lanes_ok)
                std::cerr << "Bearing history: the lanes table of " << DB_FILE << " could not be made (" << (le ? le : sqlite3_errmsg(db))
                          << "): no lanes by decimator" << std::endl;
            sqlite3_free(le);
        }
        if (fmt0 == "1")
            std::cout << "Bearing history: " << DB_FILE << " now keeps the DoA rows too (format 1 -> 3): "
                         "an export of the time before gives rows rebuilt from the stored seconds" << std::endl;
        if (fmt0 != "3" && !migrate3(fmt0.empty())) {
            why = std::string("cannot convert ") + DB_FILE + " to format 3: " + sqlite3_errmsg(db);
            say_why();
            sqlite3_close(db);
            db = nullptr;
            return false;
        }
        // an OLDER program must not use a format-3 store: its open() sets the
        // format it knows (INSERT OR IGNORE '2', or UPDATE to '2' from '1') - this
        // trigger fails that statement, its whole schema step fails and it closes
        // the file before it reads, writes or trims anything (its status: "cannot
        // open bearing_history.sqlite"). A later format drops the trigger.
        exec("CREATE TRIGGER IF NOT EXISTS format3_only_i BEFORE INSERT ON meta WHEN NEW.key = 'format' AND NEW.value <> '3'"
             " BEGIN SELECT RAISE(ABORT, 'bearing_history.sqlite is of format 3: a newer kraken_doa made it'); END;"
             "CREATE TRIGGER IF NOT EXISTS format3_only_u BEFORE UPDATE ON meta WHEN NEW.key = 'format' AND NEW.value <> '3'"
             " BEGIN SELECT RAISE(ABORT, 'bearing_history.sqlite is of format 3: a newer kraken_doa made it'); END;");
        const std::string since = "INSERT OR IGNORE INTO meta(key, value) VALUES('recs_since', '" + std::to_string(now_ms() / 1000) + "')";
        exec(since.c_str());
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO secs(t, track, nf, snr, sq, conf, pk, flags, lat, lon, hdg, spd, sig, lobe, k, hg, hc, hf, hb)"
                               " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &ins_sec, nullptr);
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO mins(t, track, nsec, non, nfr, snr, hist, k, hraw, hgps, hcmp, hfix, ngps, ncmp, nfix)"
                               " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &ins_min, nullptr);
        sqlite3_prepare_v2(db, "SELECT nsec, non, nfr, snr, hist, hraw, hgps, hcmp, hfix, ngps, ncmp, nfix, k FROM mins WHERE t=? AND track=?", -1, &get_min, nullptr);
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO recs(t, track, vfo, dt, brg, conf, pw, lp, freq, ant, sid, lat, lon, hdg, hs, smax, spec, k)"
                               " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &ins_rec, nullptr);
        sqlite3_prepare_v2(db, "INSERT INTO chunks(k, t_lo, t_hi, nsec, bytes, day) VALUES(?,?,?,?,?,?) ON CONFLICT(k) DO UPDATE SET"
                               " t_lo=MIN(t_lo, excluded.t_lo), t_hi=MAX(t_hi, excluded.t_hi), nsec=nsec+excluded.nsec, bytes=bytes+excluded.bytes",
                           -1, &up_chunk, nullptr);
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO idp(t, track, k, n, hd, pts, lb) VALUES(?,?,?,?,?,?,?)", -1, &ins_idp, nullptr);
        sqlite3_prepare_v2(db, "SELECT k, hd, pts, lb FROM idp WHERE t=? AND track=?", -1, &get_idp, nullptr);
        sqlite3_prepare_v2(db, "UPDATE idp SET n=?4, hd=?5, pts=?6 WHERE t=?1 AND track=?2 AND k=?3", -1, &upd_idp, nullptr);
        sqlite3_prepare_v2(db, "INSERT INTO ids(track, tid, label, plugin, packet, first_s, last_s, npts) VALUES(?,?,?,?,?,?,?,?) ON CONFLICT(track, tid) DO UPDATE SET"
                               " label=CASE WHEN excluded.label <> '' THEN excluded.label ELSE label END, plugin=CASE WHEN excluded.plugin <> '' THEN excluded.plugin ELSE plugin END,"
                               " packet=MAX(packet, excluded.packet), first_s=MIN(first_s, excluded.first_s), last_s=MAX(last_s, excluded.last_s), npts=npts+excluded.npts",
                           -1, &ins_ids, nullptr);
        sqlite3_prepare_v2(db, "SELECT label, plugin, packet, first_s, last_s, npts FROM ids WHERE track=? AND tid=?", -1, &get_ids, nullptr);
        const bool ok = ins_sec && ins_min && get_min && ins_rec && up_chunk && ins_idp && get_idp && ins_ids && get_ids && upd_idp;
        if (!ok) why = std::string("cannot prepare ") + DB_FILE + ": " + sqlite3_errmsg(db);
        if (ok) {
            // the checkpoints off the worker's commits (the section above): this hook replaces SQLite's automatic one
            frame_bytes_ = std::max<int64_t>(512, scalar("PRAGMA page_size")) + 24;
            sqlite3_wal_hook(db, on_wal, this);
            g_ck_thr.start();
        }
        return ok;
    }
    int64_t frame_bytes_ = 4096 + 24;   // (a WAL frame: a page and its header)
    // after each commit of the worker: the WAL's size decides who checkpoints it
    static int on_wal(void* p, sqlite3* d, const char*, int frames) {
        const int64_t b = int64_t{frames} * static_cast<const Db*>(p)->frame_bytes_;
        if (b >= CKPT_CEIL_BYTES || (b >= CKPT_WAL_BYTES && !g_ck_up.load())) ck_run(d, SQLITE_CHECKPOINT_PASSIVE, 1);
        else if (b >= CKPT_WAL_BYTES) ck_kick();
        return SQLITE_OK;
    }
    // columns a store of an older format lacks (ALTER TABLE ADD COLUMN: NULL in the old rows)
    bool add_cols(const char* tb, std::initializer_list<const char*> cols) {
        std::set<std::string> have;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, (std::string("PRAGMA table_info(") + tb + ")").c_str(), -1, &st, nullptr) == SQLITE_OK)
            while (sqlite3_step(st) == SQLITE_ROW)
                if (sqlite3_column_text(st, 1)) have.insert(reinterpret_cast<const char*>(sqlite3_column_text(st, 1)));
        if (st) sqlite3_finalize(st);
        for (const char* c : cols) {
            const std::string name = std::string(c).substr(0, std::string(c).find(' '));
            if (have.count(name)) continue;
            if (sqlite3_exec(db, (std::string("ALTER TABLE ") + tb + " ADD COLUMN " + c).c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) return false;
        }
        return true;
    }
    // to format 3 (bearing_rotate.hpp): a new store - an id (the archives'
    // store's when a store was deleted and archives of it are there: their
    // chunks and tracks continue); an older store - its rows stay as they are
    // ("legacy": k NULL, older than every chunk), except the last 600 seconds
    // recorded (meta 'recent' of the trim rule it had), which become the first
    // chunk: protected as before
    bool migrate3(bool fresh) {
        auto meta_set = [&](const char* k, const std::string& v) {
            sqlite3_stmt* st = nullptr;
            bool ok = sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(key, value) VALUES(?, ?)", -1, &st, nullptr) == SQLITE_OK;
            if (ok) {
                sqlite3_bind_text(st, 1, k, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 2, v.c_str(), -1, SQLITE_TRANSIENT);
                ok = sqlite3_step(st) == SQLITE_DONE;
            }
            if (st) sqlite3_finalize(st);
            return ok;
        };
        bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
        std::string store;
        int64_t k_done = 0, leg_step = 0, seq_next = 1;
        std::string since_adopt, rebuild_adopt;
        std::vector<arch::FileInfo> files;
        {
            // archives of a store that is gone (bearing_history.sqlite deleted): its
            // lineage continues - its chunk numbers, its tracks. The store recorded in
            // the folder (.store) when it has files there, else the newest file's.
            // An older store (format 1 / 2) continues it too: it may be an older copy
            // of this very store (a backup from before its conversion, put back) -
            // its rows the archives hold already are found as copies (below, and by
            // the recovery: its rows of the old format against the archived ones,
            // leg_step 0), never archived twice
            files = arch::list_files();
            {
                // (the recorded store is continued even with none of its files left: an
                // archive of another store copied in is never taken over)
                std::ifstream in(arch::dir_path() + "/" + STORE_ID_FILE);
                std::string rec;
                std::getline(in, rec);
                if (rec.size() >= 8 && rec.size() <= 64 && rec.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) store = rec;
            }
            for (auto it = files.rbegin(); store.empty() && it != files.rend(); ++it)
                if (it->ok && !it->store.empty()) { store = it->store; break; }
            for (const auto& f : files) {
                seq_next = std::max(seq_next, f.seq + 1);
                if (store.empty() || f.store != store) continue;
                k_done = std::max(k_done, f.k1);
                arch::File af;
                if (!af.open(arch::dir_path() + "/" + f.name, true, nullptr)) continue;
                if (!fresh) {
                    // (an older store: its tracks are its own; its old rows are compared with the archived ones -
                    // leg_step stays 0; the chunk numbers the archives name are not used again)
                    const std::string b = af.meta("rebuild_k");
                    if (!b.empty() && (rebuild_adopt.empty() || std::atoll(b.c_str()) > std::atoll(rebuild_adopt.c_str()))) rebuild_adopt = b;
                    continue;
                }
                sqlite3_stmt* q = nullptr;
                if (sqlite3_prepare_v2(af.db(), "SELECT MAX(leg) FROM segs", -1, &q, nullptr) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW)
                    leg_step = std::max<int64_t>(leg_step, sqlite3_column_int64(q, 0));
                if (q) sqlite3_finalize(q);
                // the old store's rule for rebuilt seconds (an export of its old-format history)
                const std::string a = af.meta("recs_since"), b = af.meta("rebuild_k");
                if (!a.empty() && (since_adopt.empty() || std::atoll(a.c_str()) < std::atoll(since_adopt.c_str()))) since_adopt = a;
                if (!b.empty() && (rebuild_adopt.empty() || std::atoll(b.c_str()) > std::atoll(rebuild_adopt.c_str()))) rebuild_adopt = b;
                for (const auto& [id, ft] : af.tracks()) {
                    sqlite3_stmt* st = nullptr;
                    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO tracks(id, freq_hz, tid, first_s, last_s) VALUES(?,?,?,?,?)", -1, &st, nullptr) == SQLITE_OK) {
                        sqlite3_bind_int64(st, 1, id);
                        sqlite3_bind_int64(st, 2, ft.first);
                        sqlite3_bind_text(st, 3, ft.second.c_str(), -1, SQLITE_TRANSIENT);
                        sqlite3_bind_int64(st, 4, f.t0);
                        sqlite3_bind_int64(st, 5, f.t1);
                        ok = ok && sqlite3_step(st) == SQLITE_DONE;
                    }
                    if (st) sqlite3_finalize(st);
                }
            }
            // (the old store's chunk numbers its archives still name - and the one its conversion gave the
            // rows of the old format: rebuild_k - are not used again: a new chunk of that number would be
            // taken for old rows)
            if (!rebuild_adopt.empty()) k_done = std::max<int64_t>(k_done, std::atoll(rebuild_adopt.c_str()));
            if (!store.empty())
                std::cout << "Bearing history: " << (fresh ? "a new " : "") << DB_FILE << " continues the archives of store " << store << " (chunk " << k_done + 1 << " on)"
                          << std::endl;
        }
        const bool adopted = !store.empty();   // (a lineage of archives continued)
        if (store.empty()) {
            std::random_device rd;
            char b[40];
            snprintf(b, sizeof b, "%08x%08x", static_cast<unsigned>(rd()), static_cast<unsigned>(rd()));
            store = b;
        }
        int64_t k_next = k_done + 1;
        int64_t rebuild_k = 0;
        if (!fresh) {
            // the last 600 seconds recorded (the trim rule's 'recent': runs "a:b,a:b"
            // in recording order; a store without it: the 10 minutes up to its
            // newest second the clock can place) -> the first chunk
            std::vector<std::pair<int64_t, int64_t>> runs;
            const std::string rc = text("SELECT value FROM meta WHERE key='recent'");
            for (const char* p = rc.c_str(); *p;) {
                char* e1 = nullptr;
                const long long a = std::strtoll(p, &e1, 10);
                if (e1 == p || *e1 != ':') break;
                p = e1 + 1;
                const long long b = std::strtoll(p, &e1, 10);
                if (e1 == p || b < a || b - a >= 600) break;
                runs.push_back({a, b});
                p = e1;
                if (*p != ',') break;
                p++;
            }
            if (runs.empty()) {
                const int64_t lim = floor_div(now_ms(), 1000) + 600;
                char q[300];
                snprintf(q, sizeof q, "SELECT MAX(x) FROM (SELECT MAX(t) AS x FROM secs WHERE t <= %lld UNION ALL SELECT MAX(t) / 1000 FROM recs WHERE t <= %lld)",
                         static_cast<long long>(lim), static_cast<long long>(lim) * 1000);
                const int64_t ref = scalar(q);
                if (ref > 0) runs.push_back({ref - 599, ref});
            }
            int64_t nsec = 0;
            const std::string K = std::to_string(k_next);
            for (const auto& [a, b] : runs) {
                const std::string A = std::to_string(a), B = std::to_string(b);
                ok = ok && sqlite3_exec(db, ("UPDATE secs SET k=" + K + " WHERE t >= " + A + " AND t <= " + B + ";"
                                             "UPDATE recs SET k=" + K + " WHERE t >= " + A + "000 AND t <= " + B + "999;"
                                             "UPDATE mins SET k=" + K + " WHERE t >= " + std::to_string(floor_div(a, 60) * 60) + " AND t <= " + B + ";").c_str(),
                                        nullptr, nullptr, nullptr) == SQLITE_OK;
                nsec += b - a + 1;
            }
            // an older copy of a store whose archives are here: the rows of that chunk the archives hold already
            // (its first conversion made them a chunk, archived since) are copies - they go, the archives keep them
            // (its rows of the old format: the recovery, legacy step by legacy step)
            if (ok && adopted && !runs.empty()) {
                int64_t lo = INT64_MAX, hi = INT64_MIN;
                for (const auto& [a, b] : runs) lo = std::min<int64_t>(lo, a), hi = std::max<int64_t>(hi, b);
                sqlite3_stmt* del[3] = {nullptr, nullptr, nullptr};
                const char* dsql[3] = {"DELETE FROM secs WHERE k = ? AND t = ? AND track = ?", "DELETE FROM recs WHERE k = ? AND t = ? AND track = ?",
                                       "DELETE FROM mins WHERE k = ? AND t = ? AND track = ?"};
                for (int i = 0; i < 3; i++) ok = ok && sqlite3_prepare_v2(db, dsql[i], -1, &del[i], nullptr) == SQLITE_OK;
                auto drop = [&](int i, int64_t t, int64_t tr) {
                    sqlite3_reset(del[i]);
                    sqlite3_bind_int64(del[i], 1, k_next);
                    sqlite3_bind_int64(del[i], 2, t);
                    sqlite3_bind_int64(del[i], 3, tr);
                    ok = ok && sqlite3_step(del[i]) == SQLITE_DONE;
                };
                for (const auto& f : files) {
                    if (!ok) break;
                    if (!f.ok || f.store != store || f.t1 < lo - 60 || f.t0 > hi + 60) continue;
                    arch::File af;
                    if (!af.open(arch::dir_path() + "/" + f.name, true, nullptr)) continue;   // (not readable now: not proven - kept)
                    sqlite3_stmt* q = nullptr;
                    if (sqlite3_prepare_v2(af.db(), "SELECT b.tbl, b.track, b.data FROM blocks b JOIN segs s ON s.seg = b.seg WHERE s.leg = 0", -1, &q, nullptr) == SQLITE_OK)
                        while (ok && sqlite3_step(q) == SQLITE_ROW) {
                            const int tbl = sqlite3_column_int(q, 0);
                            const int64_t tr = sqlite3_column_int64(q, 1);
                            const void* d = sqlite3_column_blob(q, 2);
                            const size_t n = static_cast<size_t>(sqlite3_column_bytes(q, 2));
                            if (tbl == arch::T_SECS) {
                                std::vector<arch::SecRow> v;
                                if (arch::decode_secs(d, n, tr, &v))
                                    for (const auto& r : v)
                                        if (r.t >= lo && r.t <= hi) drop(0, r.t, tr);
                            } else if (tbl == arch::T_RECS) {
                                std::vector<arch::RecRow> v;
                                if (arch::decode_recs(d, n, tr, &v))
                                    for (const auto& r : v)
                                        if (r.t >= lo * 1000 && r.t <= hi * 1000 + 999) drop(1, r.t, tr);
                            } else {
                                std::vector<arch::MinRow> v;
                                if (arch::decode_mins(d, n, tr, &v, 0))
                                    for (const auto& r : v)
                                        if (r.t >= floor_div(lo, 60) * 60 && r.t <= hi) drop(2, r.t, tr);
                            }
                        }
                    if (q) sqlite3_finalize(q);
                }
                for (auto* s : del)
                    if (s) sqlite3_finalize(s);
            }
            const int64_t rows = scalar(("SELECT (SELECT COUNT(*) FROM secs WHERE k=" + K + ") + (SELECT COUNT(*) FROM recs WHERE k=" + K +
                                         ") + (SELECT COUNT(*) FROM mins WHERE k=" + K + ")").c_str());
            if (rows > 0) {
                const int64_t lo = scalar(("SELECT MIN(x) FROM (SELECT MIN(t) AS x FROM secs WHERE k=" + K + " UNION ALL SELECT MIN(t) / 1000 FROM recs WHERE k=" + K +
                                           " UNION ALL SELECT MIN(t) FROM mins WHERE k=" + K + ")").c_str());
                const int64_t hi = scalar(("SELECT MAX(x) FROM (SELECT MAX(t) AS x FROM secs WHERE k=" + K + " UNION ALL SELECT MAX(t) / 1000 FROM recs WHERE k=" + K +
                                           " UNION ALL SELECT MAX(t) FROM mins WHERE k=" + K + ")").c_str());
                ok = ok && sqlite3_exec(db, ("INSERT OR REPLACE INTO chunks(k, t_lo, t_hi, nsec, bytes, day) VALUES(" + K + "," + std::to_string(lo) + "," +
                                             std::to_string(hi) + "," + std::to_string(nsec) + "," + std::to_string(rows * 150) + "," +
                                             std::to_string(floor_div(lo, 86400)) + ")").c_str(),
                                        nullptr, nullptr, nullptr) == SQLITE_OK;
                rebuild_k = k_next;   // (its seconds of the old format are rebuilt by an export, as the legacy ones)
                k_next++;
            }
            ok = ok && meta_set("leg", "1");   // (rows before chunks: the rotation looks for them until none is left)
            std::cout << "Bearing history: " << DB_FILE << " converted to format 3 (recording order by chunks; the rows before it keep their "
                         "place, older than every chunk)" << std::endl;
        }
        if (fresh && !rebuild_adopt.empty()) rebuild_k = std::atoll(rebuild_adopt.c_str());
        if (fresh && !since_adopt.empty()) ok = ok && meta_set("recs_since", since_adopt);
        ok = ok && meta_set("rebuild_k", std::to_string(rebuild_k));
        ok = ok && meta_set("format", "3") && meta_set("store", store) && meta_set("k_next", std::to_string(k_next)) &&
             meta_set("k_done", std::to_string(k_done)) && meta_set("leg_step", std::to_string(leg_step)) && meta_set("seq_next", std::to_string(seq_next));
        if (ok) ok = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
        if (!ok) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return ok;
    }
    std::string text(const char* sql) {
        std::string v;
        sqlite3_stmt* st = nullptr;
        if (db && sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            if (c) v = reinterpret_cast<const char*>(c);
        }
        if (st) sqlite3_finalize(st);
        return v;
    }
    void close() {
        for (auto* s : {ins_sec, ins_min, get_min, ins_rec, up_chunk, ins_idp, get_idp, ins_ids, get_ids, upd_idp})
            if (s) sqlite3_finalize(s);
        ins_sec = ins_min = get_min = ins_rec = up_chunk = ins_idp = get_idp = ins_ids = get_ids = upd_idp = nullptr;
        g_ck_thr.stop();   // (its checkpoint in the middle: ended first)
        if (db) {
            sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
            sqlite3_close(db);
        }
        db = nullptr;
    }
    void exec(const char* sql) {
        if (db) sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
    }
    int64_t scalar(const char* sql) {
        int64_t v = 0;
        sqlite3_stmt* st = nullptr;
        if (db && sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            v = sqlite3_column_int64(st, 0);
        if (st) sqlite3_finalize(st);
        return v;
    }
};

// --- the open seconds / minutes (worker thread) ---------------------------------
struct Sec {
    int vfo = -1;
    std::array<float, BINS> sum{};
    int nf = 0;
    double csum = 0;
    uint32_t fand = ~0u, flast = 0;
    double lat = 0, lon = 0, hdg = NAN, spd = 0;
    float sig = 0;
    int snr = -128;       // dB over the floor (vlvl::snr_db), max over the second; -128 = none
    int sq = 0;           // 1 squelch on, 2 open
    bool mon = false;     // watched
    double hg = NAN, hc = NAN, hf = NAN;   // the last frame's GPS course / compass / fixed heading
    int hb = 0;           // their arch::HB_* bits
};
struct Min {
    std::array<float, BINS> hist{};
    int nsec = 0, non = 0, nfr = 0, snr = -128;
    // the same histogram in the other bearing frames: relative, and from north by
    // each heading source (the frames that had it; n* = how many)
    std::array<float, BINS> hraw{}, hgps{}, hcmp{}, hfix{};
    int ngps = 0, ncmp = 0, nfix = 0;
};
// a lobe turned: out[k] = in[k + d] (linear between bins) - relative -> from
// north by a heading h is d = -h (bin k from north is the relative bearing k - h)
void turn(const uint8_t* in, double d, float* out) {
    d = wrap360(d);
    const int i0 = static_cast<int>(std::floor(d));
    const float fr = static_cast<float>(d - i0);
    for (int k = 0; k < BINS; k++) {
        const int a = (k + i0) % BINS, b = (a + 1) % BINS;
        out[k] = in[a] * (1 - fr) + in[b] * fr;
    }
}
using SK = std::pair<int64_t, int64_t>;   // (track, epoch s / minute start s)


// ---- the archives as the readers see them --------------------------------------
constexpr uint32_t TRAILER_MAGIC = 0x33544852;   // the protocol-3 trailer of a histogram ("RHT3")
constexpr uint32_t LANE_FROM_MAGIC = 0x31464c52;  // after it, a lane's BRG_HIST_Q: where reading stopped ("RLF1" + double)

bool day_files_now(const std::string& day, const std::string& store, std::vector<arch::FileInfo>* out, int* code, std::string* err,
                   std::vector<std::string>* missing = nullptr);
// the archive list into the status (after a rotation, a deletion, every pass, at the start,
// a page's BRG_ARCH_LIST): the folder rescanned - a file put there, removed or replaced
// by hand is in it as the retention sees it; arch.ver moves only when the set changed
// (true then)
bool publish_files() {
    auto f = arch::list_files();
    // (round 9, D2: every field the list shows - a file's blocks found bad, or what the record makes of it, change
    // with the file's identity unchanged)
    auto same = [](const arch::FileInfo& a, const arch::FileInfo& b) {
        return a.name == b.name && a.seq == b.seq && a.bytes == b.bytes && a.mtime == b.mtime && a.ident == b.ident && a.ok == b.ok && a.err == b.err &&
               a.store == b.store && a.day == b.day && a.t0 == b.t0 && a.t1 == b.t1 && a.damaged == b.damaged && a.later == b.later && a.newer == b.newer &&
               a.recorded == b.recorded && a.replaced == b.replaced && a.lost.size() == b.lost.size() && a.hand == b.hand && a.copy_of == b.copy_of &&
               a.copy_diff == b.copy_diff && a.bad_blocks == b.bad_blocks && a.missing == b.missing;
    };
    std::lock_guard<std::mutex> lk(SH().mu);
    SH().pub_seq++;
    if (f.size() == SH().files.size() && std::equal(f.begin(), f.end(), SH().files.begin(), same)) return false;
    SH().files = std::move(f);
    SH().arch_ver++;
    mark_changed();
    return true;
}
// a page asked for the list (BRG_ARCH_LIST): rescanned on the archive thread (between
// a rotation's units too), then every page gets it
std::atomic<bool> g_list_asked{false};
std::atomic<bool> g_arch_changed{false};
void answer_list_asked() {
    if (g_list_asked.exchange(false)) {
        publish_files();
        g_arch_changed = true;
    }
}
// this store's readable archive files NOW (a fresh listing, not the status'
// copy: a file a rotation made a moment ago - its rows already deleted from the
// store - is in it)
std::vector<arch::FileInfo> our_files() {
    std::string st;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        st = SH().store;
    }
    return rot::store_files(st);
}
// a reader's words for a file it needs and could not read (the failure noted: damage is listed): damaged for
// good - delete or replace it - or a passing error - try again
// a listed file's err: what can't be read and what to do (round 5)
std::string file_err_text(const arch::FileInfo& f) {
    // (round 8: what the record says the file is)
    if (f.missing) return "missing from the folder: put it back - it is still part of the recording";   // (round 9)
    if (!f.copy_of.empty())
        return f.copy_diff ? "a copy of " + f.copy_of + " from before it changed: not counted" : "a copy of " + f.copy_of + ": not counted";
    if (f.hand) return "holds recordings the recording's own files lack: kept, read - outside the limits";
    if (f.ok && f.replaced)
        return "replaced: " + std::to_string(f.lost.size()) + " recorded part(s) of it are not in this file - not readable: put the right file back if you have it";
    if (f.ok && f.bad_blocks > 0)
        return "partly damaged: " + std::to_string(f.bad_blocks) + " block(s) cannot be read - keep it; replace it from a backup if you have one";
    if (f.ok && !f.recorded && !f.store.empty() && f.segs.empty()) return "holds no recordings: not counted";
    if (f.ok) return "";
    if (f.newer) return "written by a newer version of this program (" + f.err + "): kept, not read";
    return f.damaged ? "cannot be read (" + f.err + "): delete or replace it" : "could not be read now (" + f.err + "): try again";
}
std::string bad_text(const arch::FileInfo& f) {
    if (f.missing) return "the archive " + f.name + " is missing from the folder: put it back - it is still part of the recording";   // (round 9)
    if (f.newer) return "the archive " + f.name + " was written by a newer version of this program (" + f.err + "): kept, not read";
    return f.damaged ? "the archive " + f.name + " cannot be read (" + f.err + "): delete or replace it"
                     : "the archive " + f.name + " could not be read now (" + f.err + "): try again";
}
// (round 8, D1: a block that does not decode is skipped and counted - the rest of the file is read)
std::string read_fail_block(const std::string& name, int64_t block_id) {
    if (arch::note_bad_block(name, block_id)) arch_list_request();   // (round 9, D2: listed now - every page told)
    return "some of the archive " + name + " could not be read (a block that does not decode)";
}
std::string read_fail(const std::string& name, int rc, const std::string& why) {
    // (damage: what the listing will say from now on; a block that did not decode once: try again)
    if (rc == arch::RC_NEWER) return "the archive " + name + " was written by a newer version of this program (" + why + "): kept, not read";
    if (arch::note_read_failure(name, rc, why)) return "the archive " + name + " cannot be read (" + why + "): delete or replace it";
    return "the archive " + name + " could not be read now (" + (why.empty() ? std::string("changed or deleted meanwhile") : why) + "): try again";
}
std::string rc_why(arch::File& af, const std::string& open_err) {
    if (!open_err.empty()) return open_err;
    return af.db() ? sqlite3_errmsg(af.db()) : std::string("cannot open");
}
// What a reader takes from the archives: only the segments that have LEFT the
// store (k_done / leg_step say so - the store's delete moves them in the same
// transaction). A segment written but not yet deleted from the store (between
// the archive's commit and the store's delete; a delete that failed; a crash
// between the two) is a copy of rows the store still holds: not read
struct Seen {
    std::string store;
    int64_t k_done = 0, leg_step = 0;
    int64_t recs_since = 0, rebuild_k = 0;   // (the exports' rule for rebuilt seconds)
    std::vector<std::pair<int64_t, int64_t>> k_extra;   // (chunk ranges only the archives hold: counted as left - rot::State)
    std::string extra_text;
    int64_t seq_next = 1;   // (round 8: the readers' plan - a part being made)
    int64_t k_next = 0;     // (round 9: chunks at or past it the store never made)
    bool ok(const arch::FileInfo& f, const arch::File::Block& b) const {
        if (f.store != store) return true;   // (another store's file - an archive opened as a log)
        if (b.leg > 0) return b.leg <= leg_step;
        if (b.k1 <= k_done) return true;
        for (const auto& [a, z] : k_extra)
            if (b.k1 >= a && b.k1 <= z) return true;
        // (round 9: a segment of chunks the store never made is not its rows - a file of its lineage back in the
        // folder before a pass counted it, a fresh store having begun meanwhile: read, never skipped silently)
        if (k_next > 0 && b.k1 >= k_next)
            for (const auto& g : f.segs)
                if (g.seg == b.seg) return g.leg == 0 && g.k0 >= k_next;
        return false;
    }
};
rot::State state_of(const Seen& s) {   // (round 8: the store's state as the readers' plan wants it)
    rot::State st;
    st.store = s.store;
    st.k_done = s.k_done;
    st.leg_step = s.leg_step;
    st.k_extra = s.k_extra;
    st.seq_next = s.seq_next;
    st.k_never = s.k_next;
    return st;
}
Seen seen_of(sqlite3* db) {
    Seen s;
    sqlite3_stmt* st = nullptr;
    if (db && sqlite3_prepare_v2(db, "SELECT key, value FROM meta WHERE key IN ('store', 'k_done', 'leg_step', 'recs_since', 'rebuild_k', 'k_extra', 'seq_next', 'k_next')", -1, &st, nullptr) == SQLITE_OK)
        while (sqlite3_step(st) == SQLITE_ROW) {
            const std::string k = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            const char* v = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
            if (!v) continue;
            if (k == "store") s.store = v;
            else if (k == "k_done") s.k_done = std::atoll(v);
            else if (k == "leg_step") s.leg_step = std::atoll(v);
            else if (k == "recs_since") s.recs_since = std::atoll(v);
            else if (k == "rebuild_k") s.rebuild_k = std::atoll(v);
            else if (k == "seq_next") s.seq_next = std::max<int64_t>(1, std::atoll(v));
            else if (k == "k_next") s.k_next = std::max<int64_t>(0, std::atoll(v));
            else if (k == "k_extra") {
                s.extra_text = v;
                s.k_extra = rot::parse_ranges(v);
            }
        }
    if (st) sqlite3_finalize(st);
    return s;
}
// each row of a table of one track (-1: every track) with t in [lo, hi] (native
// units: recs ms) from this store's archives, to f (false: stop). A file is
// opened for the call only (never held: an archive can be deleted - on Windows
// not while open). false: an archive could not be read (its rows are missing)
// (a segmented time axis, 2026-12-15) a segmented question's segments read the same archive blocks again and again
// (a segment of a few seconds: a block of an hour decoded for each): while one is answered - on the worker thread only
// - the store's file list, the files opened and the blocks read are kept for it (at most ARCH_MEMO_MAX bytes of block
// data: past it the oldest are let go - the segments go newest first, a block is wanted by its neighbours only), and
// let go with the question. Every other reading as before: a file opened for the call only
constexpr size_t ARCH_MEMO_MAX = size_t{48} << 20;
// (review fix: ONE set of a question's open archive files - its NavFiles' readers and the memo's reading share it, each
// file opened once whatever its readers - and at most QFILES_MAX of them held open by the set: past it the one used
// longest ago is let go (a reader still in it keeps its own reference until it is done with that file). Before, the
// memo opened a second handle beside NavFiles', and a question held every file it reached: 400 daily archives = 400
// handles (macOS' soft limit is 256; a failed open was "not readable")
constexpr size_t QFILES_MAX = 24;
struct QFiles {
    std::map<std::string, std::shared_ptr<arch::File>> m;
    std::deque<std::string> lru;   // (front: used longest ago)
    std::set<std::string> bad;     // (not readable: said once a question)
    // fi opened (its skip set) - nullptr: not readable (said once)
    std::shared_ptr<arch::File> get(const arch::FileInfo& fi) {
        if (bad.count(fi.name)) return nullptr;
        if (auto it = m.find(fi.name); it != m.end()) {
            lru.erase(std::find(lru.begin(), lru.end(), fi.name));
            lru.push_back(fi.name);
            return it->second;
        }
        auto f = std::make_shared<arch::File>();
        std::string oe;
        if (!f->open(arch::dir_path() + "/" + fi.name, true, &oe)) {
            read_fail(fi.name, f->last_rc(), oe);
            bad.insert(fi.name);
            return nullptr;
        }
        f->set_skip(fi.skip);
        m[fi.name] = f;
        lru.push_back(fi.name);
        while (m.size() > QFILES_MAX) {
            m.erase(lru.front());
            lru.pop_front();
        }
        return f;
    }
};
thread_local QFiles* t_qf = nullptr;
// the question's set: the first of NavFiles / ArchMemoOn to begin makes it, the others use it
struct QFilesOn {
    QFiles own;
    bool mine;
    QFilesOn() : mine(t_qf == nullptr) {
        if (mine) t_qf = &own;
    }
    ~QFilesOn() {
        if (mine) t_qf = nullptr;
    }
    QFilesOn(const QFilesOn&) = delete;
    QFilesOn& operator=(const QFilesOn&) = delete;
};
struct ArchMemo {
    bool listed = false;
    std::string store;
    std::vector<arch::FileInfo> files, miss;
    bool complete = true;
    std::map<std::pair<std::string, int64_t>, std::string> data;   // (file, block id) -> its bytes
    std::deque<std::pair<std::string, int64_t>> order;
    size_t bytes = 0;
    // (the blocks decoded - a reading that names its decoder (dkey >= 0): (file, block id, table, dkey) -> its rows; the
    // last ARCH_MEMO_ROWS kept - a day's seconds block decoded is tens of MB)
    std::map<std::tuple<std::string, int64_t, int, int64_t>, std::shared_ptr<void>> rows;
    std::deque<std::tuple<std::string, int64_t, int, int64_t>> rorder;
};
constexpr size_t ARCH_MEMO_ROWS = 8;
thread_local ArchMemo* t_memo = nullptr;
struct ArchMemoOn {
    QFilesOn qf;   // (the question's open files: shared with its NavFiles)
    ArchMemo m;
    ArchMemo* prev;
    ArchMemoOn() : prev(t_memo) { t_memo = &m; }
    ~ArchMemoOn() { t_memo = prev; }
    ArchMemoOn(const ArchMemoOn&) = delete;
    ArchMemoOn& operator=(const ArchMemoOn&) = delete;
};
// the store's archive files as the readers take them (rot::store_files with the store's state) - while a segmented
// question is answered (t_memo), listed once for it
std::vector<arch::FileInfo> store_files_q(const Seen& seen, std::vector<arch::FileInfo>* miss, bool* complete) {
    ArchMemo* mm = t_memo && (!t_memo->listed || t_memo->store == seen.store) ? t_memo : nullptr;
    if (mm && mm->listed) {
        *miss = mm->miss;
        *complete = mm->complete;
        return mm->files;
    }
    const rot::State pst = state_of(seen);
    std::vector<arch::FileInfo> files = rot::store_files(seen.store, miss, complete, nullptr, &pst);
    if (mm) {
        mm->listed = true;
        mm->store = seen.store;
        mm->files = files;
        mm->miss = *miss;
        mm->complete = *complete;
    }
    return files;
}
template <typename Row, typename Dec, typename F>
bool arch_each(int tbl, int64_t track, int64_t lo, int64_t hi, Dec dec, F f, const Seen& seen, int64_t dkey = -1) {
    const int64_t k = tbl == arch::T_RECS ? 1000 : 1;
    bool ok = true;
    bool complete = true;
    std::vector<arch::FileInfo> miss;
    const std::vector<arch::FileInfo> files = store_files_q(seen, &miss, &complete);
    ArchMemo* mm = t_memo && t_memo->store == seen.store ? t_memo : nullptr;
    // (the store's state not readable, or the folder not listed to its end: its archives are not "none")
    if (!complete || seen.store.empty()) ok = false;
    // a file of this store that was readable and is not now, in the span: its rows may be missing - said, not
    // "nothing there" (a file never readable - junk in the folder - is needed by no span)
    for (const auto& m : miss)
        if (!(m.t1 * k + (k - 1) < lo || (m.t0 - 60) * k > hi)) ok = false;
    const std::string dir = arch::dir_path();
    std::string data;
    std::vector<Row> rows;
    for (const auto& fi : files) {
        // (the minutes' rows start up to 59 s before the file's first second)
        if (!(fi.t1 * k + (k - 1) < lo || (fi.t0 - 60) * k > hi)) {
            arch::File own;
            arch::File* af = nullptr;
            std::shared_ptr<arch::File> held;   // (the question's set: held while this file is read)
            if (t_qf) {
                held = t_qf->get(fi);   // (not readable: said once a question)
                if (!held) {
                    ok = false;
                    continue;
                }
                af = held.get();
            } else {
                std::string oe;
                if (!own.open(dir + "/" + fi.name, true, &oe)) {
                    read_fail(fi.name, own.last_rc(), oe);
                    ok = false;
                    continue;
                }
                own.set_skip(fi.skip);   // (round 8, K4: a segment is read once)
                af = &own;
            }
            std::vector<arch::File::Block> bl;
            if (!af->blocks(tbl, track, lo, hi, &bl)) {
                read_fail(fi.name, af->last_rc(), rc_why(*af, ""));
                ok = false;
            }
            for (const auto& b : bl) {
                if (!seen.ok(fi, b)) continue;   // (the store still holds these rows)
                if (mm && dkey >= 0) {
                    const auto key = std::make_tuple(fi.name, b.id, tbl, dkey);
                    std::shared_ptr<std::vector<Row>> rp;
                    if (auto it = mm->rows.find(key); it != mm->rows.end()) rp = std::static_pointer_cast<std::vector<Row>>(it->second);
                    if (!rp) {
                        rp = std::make_shared<std::vector<Row>>();
                        if (!af->block_data(b.id, &data)) {
                            read_fail(fi.name, af->last_rc(), rc_why(*af, ""));
                            ok = false;
                            continue;
                        }
                        if (!dec(data.data(), data.size(), b.track, rp.get())) {
                            read_fail_block(fi.name, b.id);   // (D1: this block - the rest is read)
                            ok = false;
                            continue;
                        }
                        while (mm->rorder.size() >= ARCH_MEMO_ROWS) {
                            mm->rows.erase(mm->rorder.front());
                            mm->rorder.pop_front();
                        }
                        mm->rows[key] = rp;
                        mm->rorder.push_back(key);
                    }
                    for (const auto& r : *rp)
                        if (r.t >= lo && r.t <= hi && !f(r)) return ok;
                    continue;
                }
                rows.clear();
                const std::string* dp = &data;
                bool got = false;
                if (mm) {
                    auto it = mm->data.find({fi.name, b.id});
                    if (it != mm->data.end()) dp = &it->second, got = true;
                }
                if (!got) {
                    if (!af->block_data(b.id, &data)) {
                        read_fail(fi.name, af->last_rc(), rc_why(*af, ""));
                        ok = false;
                        continue;
                    }
                    if (mm && data.size() <= ARCH_MEMO_MAX) {
                        while (mm->bytes + data.size() > ARCH_MEMO_MAX && !mm->order.empty()) {
                            auto it = mm->data.find(mm->order.front());
                            if (it != mm->data.end()) {
                                mm->bytes -= it->second.size();
                                mm->data.erase(it);
                            }
                            mm->order.pop_front();
                        }
                        mm->bytes += data.size();
                        mm->order.push_back({fi.name, b.id});
                        dp = &(mm->data[{fi.name, b.id}] = data);
                    }
                }
                if (!dec(dp->data(), dp->size(), b.track, &rows)) {
                    read_fail_block(fi.name, b.id);   // (D1: this block - the rest is read)
                    ok = false;
                    continue;
                }
                for (const auto& r : rows)
                    if (r.t >= lo && r.t <= hi && !f(r)) return ok;
            }
        }
    }
    return ok;
}

// a second's lobe in a bearing frame (0 as recorded, 1 relative, 2 GPS course,
// 3 compass, 4 fixed); false: that heading is unknown for it. The lobe is
// stored from north by the heading used (relative when it had none): from
// north by source s is the relative lobe turned by s's heading
int used_hdg_kind(const arch::SecRow& x) {   // 0 none, 2 gps, 3 compass, 4 fixed
    const int fl = x.flags == arch::NONE ? 0 : x.flags;
    if (!(fl & F_NORTH) || x.hdg == arch::NONE) return 0;
    return (fl & (F_STATIC | F_MANUAL)) ? 4 : (fl & F_COMPASS) ? 3 : 2;
}
// the heading of source kind (2-4) of a second, centideg; NONE: unknown
int src_hdg(const arch::SecRow& x, int kind) {
    const int v = kind == 2 ? x.hg : kind == 3 ? x.hc : x.hf;
    if (v != arch::NONE) return v;
    // a second from before format 3: only the heading it used is known
    if (x.hb == arch::NONE && used_hdg_kind(x) == kind) return x.hdg;
    return arch::NONE;
}
bool sec_frame(const arch::SecRow& x, int frame, float* out) {
    if (x.lobe.size() != static_cast<size_t>(BINS)) return false;
    const double hu = used_hdg_kind(x) ? x.hdg / 100.0 : 0.0;
    double hs = 0;
    if (frame == 0) {
        for (int k = 0; k < BINS; k++) out[k] = x.lobe[k];
        return true;
    }
    if (frame >= 2 && frame <= 4) {
        const int h = src_hdg(x, frame);
        if (h == arch::NONE) return false;
        hs = h / 100.0;
    }
    turn(x.lobe.data(), hu - hs, out);
    return true;
}
// {"used":..,"gps":..,"gps_ok":..,"compass":..,"fixed":..,"all":..}
std::string hdgs_json(const arch::SecRow& x) {
    static const char* const names[] = {"none", "", "gps", "compass", "fixed"};
    const int u = used_hdg_kind(x);
    auto h = [&](int kind) {
        const int v = src_hdg(x, kind);
        return v == arch::NONE ? std::string("null") : num(v / 100.0, 2);
    };
    const int fl = x.flags == arch::NONE ? 0 : x.flags;
    const bool gps_ok = x.hb != arch::NONE ? (x.hb & arch::HB_GPS_OK) != 0 : (u == 2 && (fl & F_HDG_OK));
    return std::string("{\"used\":\"") + names[u] + "\",\"gps\":" + h(2) + ",\"gps_ok\":" + (gps_ok ? "true" : "false") + ",\"compass\":" + h(3) +
           ",\"fixed\":" + h(4) + ",\"all\":" + (x.hb != arch::NONE ? "true" : "false") + "}";
}

struct Worker {
    Db db;
    std::map<SK, Sec> secs;                // open seconds
    std::map<SK, Min> mins;                // open minutes
    std::vector<std::pair<SK, Sec>> ready; // closed, not written yet
    std::vector<std::pair<SK, Min>> ready_min;
    struct RR {
        int64_t track;
        uint64_t seq;
        DoaRecord r;
    };
    std::vector<RR> ready_rec;             // the legacy rows, not written yet
    std::map<std::string, int64_t> sids;   // station IDs (strs)
    std::map<int, double> vfo_freq;        // the frequency each VFO was last seen on
    std::map<int, int64_t> vfo_moved_ms;
    int64_t flushed_ms = 0, bounded_ms = 0;   // steady clock
    uint64_t swapped_seq = 0;              // the last row number of the queue taken last
    int64_t werr_logged_ms = 0;
    bool sandbox = false, was_on = true;

    // ---- tracks (only this thread changes them; the INSERT runs without mu:
    // the loop thread's status takes mu)
    int64_t new_track(double freq, const std::string& tid, int vfo) {
        sqlite3_stmt* st = nullptr;
        int64_t id = 0;
        const int64_t s = now_ms() / 1000;
        if (db.db && sqlite3_prepare_v2(db.db, "INSERT INTO tracks(freq_hz, tid, first_s, last_s) VALUES(?,?,?,?)", -1, &st,
                                        nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, std::llround(freq));
            sqlite3_bind_text(st, 2, tid.data(), static_cast<int>(tid.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, s);
            sqlite3_bind_int64(st, 4, s);
            if (sqlite3_step(st) == SQLITE_DONE) id = sqlite3_last_insert_rowid(db.db);
        }
        if (st) sqlite3_finalize(st);
        if (!id) return 0;
        Track t;
        t.id = id;
        t.freq = freq;
        t.tid = tid;
        t.first_s = t.last_s = s;
        t.vfo = vfo;
        std::lock_guard<std::mutex> lk(SH().mu);
        SH().tracks[id] = t;
        SH().vfo_track[vfo] = id;
        mark_changed();
        return id;
    }
    // the track a VFO on freq feeds: its current one while within RETUNE_HZ,
    // else the nearest free track within CLAIM_HZ, else a new one
    int64_t track_for(int vfo, double freq) {
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            const int64_t tr = track_find(vfo, freq);
            if (tr) return tr;
        }
        return new_track(freq, "", vfo);
    }
    // (mu held) 0: a new track is needed
    int64_t track_find(int vfo, double freq) {
        Shared& S = SH();
        auto it = S.vfo_track.find(vfo);
        if (it != S.vfo_track.end()) {
            auto t = S.tracks.find(it->second);
            if (t != S.tracks.end() && t->second.vfo == vfo && std::fabs(t->second.freq - freq) <= RETUNE_HZ) return t->first;
            if (t != S.tracks.end() && t->second.vfo == vfo) t->second.vfo = -1;
        }
        int64_t best = 0;
        double bd = CLAIM_HZ + 1;
        for (auto& [id, t] : S.tracks) {
            if (t.vfo >= 0 || !t.tid.empty()) continue;
            const double d = std::fabs(t.freq - freq);
            if (d <= CLAIM_HZ && (d < bd || (d == bd && id > best))) {
                bd = d;
                best = id;
            }
        }
        if (best) {
            S.tracks[best].vfo = vfo;
            S.vfo_track[vfo] = best;
            mark_changed();
        }
        return best;
    }

    void load() {
        Shared& S = SH();
        std::lock_guard<std::mutex> lk(S.mu);
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db.db, "SELECT id, freq_hz, tid, first_s, last_s FROM tracks", -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                Track t;
                t.id = sqlite3_column_int64(st, 0);
                t.freq = static_cast<double>(sqlite3_column_int64(st, 1));
                const unsigned char* tid = sqlite3_column_text(st, 2);
                t.tid = tid ? reinterpret_cast<const char*>(tid) : "";
                t.first_s = sqlite3_column_int64(st, 3);
                t.last_s = sqlite3_column_int64(st, 4);
                S.tracks[t.id] = t;
            }
        }
        if (st) sqlite3_finalize(st);
        S.recs_since_s = std::atoll(db.text("SELECT value FROM meta WHERE key='recs_since'").c_str());
        S.trimmed_s = std::atoll(db.text("SELECT value FROM meta WHERE key='trimmed_s'").c_str());
        S.store = db.text("SELECT value FROM meta WHERE key='store'");
        // (a store whose trim rule deleted before format 3: trimmed_s set - a claim already)
        S.lost = db.text("SELECT value FROM meta WHERE key='lost'") == "1" || S.trimmed_s > 0;
        if (!S.tracks.empty())
            std::cout << "Bearing history: " << S.tracks.size() << " frequencies" << std::endl;
    }

    // ---- frames -> the open seconds / minutes
    void take(const QF& f) {
        const int64_t tr = track_for(f.vfo, f.freq);
        if (!tr) return;
        const int64_t s = floor_div(f.t_ms, 1000);   // (a clock before 1970: the second it is in, not the next one)
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            note_row(f.vfo, tr, f.t_ms);   // (the bearing audio's pairing: audio_track)
        }
        Sec& x = secs[{tr, s}];
        x.vfo = f.vfo;
        x.mon = true;
        float tot = 0;
        for (int k = 0; k < BINS; k++) {
            x.sum[k] += f.lobe[k] / 255.0f;
            tot += f.lobe[k];
        }
        x.nf++;
        x.csum += f.conf;
        x.fand &= f.flags;
        x.flast = f.flags;
        x.lat = f.lat;
        x.lon = f.lon;
        x.hdg = f.hdg;
        x.spd = f.spd;
        x.sig = std::max(x.sig, f.sig);
        x.hg = f.hg;
        x.hc = f.hc;
        x.hf = f.hf;
        x.hb = f.hb;
        Min& m = mins[{tr, s - (s % 60 + 60) % 60}];
        if (tot > 0)
            for (int k = 0; k < BINS; k++) m.hist[k] += f.conf * f.lobe[k] / tot;
        m.nfr++;
        // the other frames: relative, and turned by each heading the frame had
        float rtot = 0;
        for (int k = 0; k < BINS; k++) rtot += f.raw[k];
        if (rtot > 0) {
            for (int k = 0; k < BINS; k++) m.hraw[k] += f.conf * f.raw[k] / rtot;
            float tmp[BINS];
            auto add = [&](double h, std::array<float, BINS>& acc, int& n) {
                turn(f.raw.data(), -h, tmp);
                float t2 = 0;
                for (float v : tmp) t2 += v;
                if (t2 > 0)
                    for (int k = 0; k < BINS; k++) acc[k] += f.conf * tmp[k] / t2;
                n++;
            };
            if (f.hb & arch::HB_GPS) add(f.hg, m.hgps, m.ngps);
            if (f.hb & arch::HB_CMP) add(f.hc, m.hcmp, m.ncmp);
            if (f.hb & arch::HB_FIX) add(f.hf, m.hfix, m.nfix);
        }
    }

    // ---- IDs in the history (bearing_ids.hpp) -------------------------------------------
    struct IdOpen {
        bids::Piece p;       // the piece as its row holds it, with what came since
        bids::Piece delta;   // what came since the last write (the row of a new chunk when the chunk changed)
        bool dirty = false;
        bool fresh = true;   // not written by this run: its key's row may be there (a restart, a retired piece) - added to
        int64_t row_bytes = 0;   // its row's bytes (chunk p.k) as last written: a rewrite adds only the difference
        int64_t nres = 0;        // results since the last write (given up - counted - when a write fails)
        int64_t npt = 0;         // points held (p + delta: the memory bound)
        std::map<std::string, uint64_t> counted;   // per ID the seconds the directory's points count (once each)
        bool lb_due = false;     // (the lobe per ID) its row was written without its lobes: written again with them when due
        int64_t lb_disk = 0;     // (fix round 2, G1) the bytes of the lobes its row (chunk p.k) holds: never taken off by a rewrite
    };
    std::map<std::pair<int64_t, int64_t>, IdOpen> pieces;   // (track, minute) -> its open piece
    struct DirD {                                          // the directory's change since the last write
        std::string label, plugin;
        bool packet = false;
        int64_t first = INT64_MAX, last = INT64_MIN, npts = 0;   // (of the points written: flush)
    };
    std::map<std::pair<int64_t, std::string>, DirD> dird;
    std::map<std::pair<int64_t, std::string>, DirD> dird_wait;   // (flush: the labels of pieces waiting for a new chunk - S4)
    std::map<int, double> id_vfo_freq;
    std::map<int, int64_t> id_vfo_moved;   // wall ms a VFO was seen moved: an ID result of samples before it is the old frequency's
    // the retune hold (decision 4, as the VFO's seconds): wall ms [from, until) a VFO's DoA was still the old
    // frequency's after it moved (watch: until = the first watch that saw it current, or the grace's end) - an ID
    // result of samples then is not stored
    std::map<int, std::pair<int64_t, int64_t>> id_vfo_hold;
    int64_t ids_res_ = 0, ids_pts_ = 0;   // results waiting for a write, points held (ID_RES_MAX, ID_PTS_MAX)
    size_t ids_lb_bytes_ = 0;             // (the lobe per ID) the lobes held: raised a result, counted again past half the bound
    // (fix round 3, H2) a flag set for one call - cleared however the call ends (a throw: run_job's)
    struct Set1 {
        bool* f;
        explicit Set1(bool* x) : f(x) { *f = true; }
        ~Set1() { *f = false; }
        Set1(const Set1&) = delete;
        Set1& operator=(const Set1&) = delete;
    };
    bool lb_all_ = false;                 // (flush: every piece's lobes now - a stop, a playback's start, the history off)
    bool lb_early_ = false;               // (flush: the lobes of every minute that is over now - a piece about to leave memory)
    bool ids_shed_ok_ = true;             // (take_id: the written pieces may leave at the bound - again after a write)
    void ids_lost(int64_t n) {
        if (n > 0) g_qi_lost += static_cast<uint64_t>(n);
    }
    static int64_t count_pts(const bids::Piece& p) {
        int64_t n = 0;
        for (const auto& [tid, id] : p.ids) n += static_cast<int64_t>(id.pts.size());
        return n;
    }
    // an open piece leaves memory: what it held unwritten is given up (counted) - unless it is deleted on purpose (a
    // delete of its track: nothing lost)
    std::map<std::pair<int64_t, int64_t>, IdOpen>::iterator ids_erase(std::map<std::pair<int64_t, int64_t>, IdOpen>::iterator it, bool deleted = false) {
        if (it->second.dirty && !deleted) ids_lost(it->second.nres);
        if ((it->second.lb_due || it->second.dirty) && !deleted) {   // (its lobes not written: given up - counted)
            uint64_t n = 0;
            for (const auto& [tid, x] : it->second.p.ids) n += x.lobes.size();
            g_lb_lost += n;
        }
        ids_res_ -= it->second.nres;
        ids_pts_ -= it->second.npt;
        return pieces.erase(it);
    }

    // a VFO's frequency now (watch): moved?
    void id_vfo_at(int id, double freq, int64_t t) {
        auto f = id_vfo_freq.find(id);
        if (f != id_vfo_freq.end() && std::fabs(f->second - freq) > RETUNE_HZ) {
            id_vfo_moved[id] = t;
            id_vfo_hold[id] = {t, INT64_MAX};
        }
        id_vfo_freq[id] = freq;
    }
    // watch(): a VFO's DoA is current (not stale, or the grace over) at wall ms t: its hold ends
    void id_vfo_current(int id, int64_t t) {
        auto h = id_vfo_hold.find(id);
        if (h != id_vfo_hold.end() && h->second.second == INT64_MAX) h->second.second = t;
    }
    void take_id(const QI& q) {
        // (a result of samples from before its VFO moved: the old frequency's, not this track's)
        // (within ID_MOVED_MS of it: a result is at most ~10 s late - one further before it is a clock that jumped;
        // the sampler's frequency is the VFO's when it took the result: a move watch() has not seen yet counts now)
        id_vfo_at(q.vfo, q.freq, now_ms());
        auto mv = id_vfo_moved.find(q.vfo);
        if (mv != id_vfo_moved.end() && q.t_ms < mv->second && mv->second - q.t_ms < ID_MOVED_MS) return;
        // (samples of the retune hold: the VFO's seconds are not stored then either)
        auto hv = id_vfo_hold.find(q.vfo);
        if (hv != id_vfo_hold.end() && q.t_ms >= hv->second.first && q.t_ms < hv->second.second) return;
        const int64_t tr = track_for(q.vfo, q.freq);
        if (!tr) return;
        // (bounded whatever is heard and whether the store can be written: at most ID_RES_MAX results waiting for a
        // write, ID_PTS_MAX points open - beyond, a result is given up and counted, as a full queue's)
        // (fix round 3: at the points' bound the written pieces leave memory first - their points are in the store, a
        // later result of theirs reads its row again - once a write; then a result is given up)
        // (fix round 1, F2: a written piece whose lobes are not written yet - its minute's late results' time not over -
        // gets them written now, before it leaves: a minute that is over is written early; a piece of the open minute
        // stays - a later result would read its row back in, past the bound - and results beyond are given up, counted;
        // never its lobes given up because the points' bound was reached)
        if (ids_pts_ >= static_cast<int64_t>(ID_PTS_MAX) && ids_shed_ok_) {
            const int64_t ns = floor_div(now_ms(), 1000);
            bool early = false;
            for (const auto& [k, o] : pieces) early = early || (o.lb_due && k.second + bids::PIECE_S <= ns);
            if (early) {
                const Set1 g(&lb_early_);
                flush();
            }
            ids_shed_ok_ = false;
            for (auto it = pieces.begin(); it != pieces.end();)
                it = it->second.dirty || it->second.lb_due || it->first.second + bids::PIECE_S > ns ? std::next(it) : ids_erase(it);
        }
        if (ids_res_ >= static_cast<int64_t>(ID_RES_MAX) || ids_pts_ >= static_cast<int64_t>(ID_PTS_MAX)) {
            ids_lost(1);
            return;
        }
        const int64_t s = floor_div(q.t_ms, 1000), t0 = s - (s % 60 + 60) % 60;
        IdOpen& o = pieces[{tr, t0}];
        o.p.track = o.delta.track = tr;
        o.p.t0 = o.delta.t0 = t0;
        const int sec = static_cast<int>(s - t0);
        // (its lobe: held while the lobes in memory stay within ID_LB_MAX_BYTES - else its point alone, counted)
        const uint8_t* lobe = q.has_lobe ? q.lobe.data() : nullptr;
        if (lobe && ids_lb_bytes_ > ID_LB_MAX_BYTES) {
            lobe = nullptr;
            g_lb_lost++;
        }
        if (lobe) ids_lb_bytes_ += bids::LOBE_BINS * sizeof(float) + 48;   // (its sum - counted again at the write)
        // (the delta - a sealed row's new points, written beside it - keeps no lobes: a result that late is rare, and
        // a lobe is written once its minute is over, long before its chunk is sealed)
        // (fix round 1, F2: the points' bound counts o.p's points - the delta holds copies of the newest of them, at most
        // the results since the last write, bounded by ID_RES_MAX - so the bound is the points it says, not half)
        const int np = o.p.add(sec, q.tid, q.plugin, q.packet, q.rec, q.conf, q.n, q.hd, lobe) ? 1 : 0;
        o.delta.add(sec, q.tid, q.plugin, q.packet, q.rec, q.conf, q.n, q.hd, nullptr);
        o.npt += np;
        ids_pts_ += np;
        o.nres++;
        ids_res_++;
        o.dirty = true;
        DirD& d = dird[{tr, q.tid}];
        if (!q.label.empty()) d.label = q.label;
        if (!q.plugin.empty()) d.plugin = q.plugin;
        d.packet = d.packet || q.packet;
    }
    // (the lobe per ID) a piece's lobes go into its row now: its minute over and its late results in (or every
    // piece's now: lb_all_)
    bool lb_now(int64_t t0) const {
        const int64_t ns = floor_div(now_ms(), 1000);
        return lb_all_ || t0 + bids::PIECE_S + LB_SETTLE_S <= ns || (lb_early_ && t0 + bids::PIECE_S <= ns);
    }
    // a piece the next write writes: new results, or its lobes due
    bool id_due(const IdOpen& o, int64_t t0) const { return o.dirty || (o.lb_due && lb_now(t0)); }
    bool ids_pending() const {
        if (!dird.empty()) return true;
        for (const auto& [k, o] : pieces)
            if (id_due(o, k.second)) return true;
        return false;
    }
    // written pieces leave memory after their late results' time; bounded
    void ids_retire(int64_t now_s) {
        // (fix round 1, F6: a piece that leaves with its lobes not written - one of the clock's future, past ID_OPEN_MAX -
        // gets them written first)
        bool first = false;
        for (const auto& [k, o] : pieces) first = first || ((o.lb_due || o.dirty) && (k.second > now_s + 600 || pieces.size() > ID_OPEN_MAX));
        if (first && db.db) flush_all_lobes();
        for (auto it = pieces.begin(); it != pieces.end();) {
            const int64_t t0 = it->first.second;
            if (!it->second.dirty && ((!it->second.lb_due && t0 + bids::PIECE_S + ID_HOLD_S < now_s) || t0 > now_s + 600)) it = ids_erase(it);
            else ++it;
        }
        while (pieces.size() > ID_OPEN_MAX) {
            auto old = pieces.begin();
            for (auto it = pieces.begin(); it != pieces.end(); ++it)
                if (it->first.second < old->first.second) old = it;
            ids_erase(old);
        }
    }
    // the start: pieces whose chunk the store does not hold (an older program rotated or recovered the chunk and
    // left them - it does not know the table): the ones an archive holds are copies (deleted); the others get new
    // chunks of their own (archived with the next rotation as any chunk)
    void ids_stranded() {
        std::vector<std::tuple<int64_t, int64_t, int64_t, int64_t>> rows;   // t, track, k, bytes
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db.db, "SELECT t, track, k, IFNULL(LENGTH(hd), 0) + IFNULL(LENGTH(pts), 0) + IFNULL(LENGTH(lb), 0) FROM idp WHERE k NOT IN (SELECT k FROM chunks)", -1,
                               &q, nullptr) == SQLITE_OK)
            while (sqlite3_step(q) == SQLITE_ROW)
                rows.push_back({sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2), sqlite3_column_int64(q, 3)});
        if (q) sqlite3_finalize(q);
        if (rows.empty()) return;
        std::set<std::tuple<int64_t, int64_t, int64_t>> akeys;   // (track, t0, k) of the archives' pieces
        for (const auto& fi : our_files()) {
            arch::File af;
            if (!af.open(arch::dir_path() + "/" + fi.name, true, nullptr)) continue;
            for (const auto& g : fi.segs) {
                std::set<std::tuple<int64_t, int64_t, int64_t>> k;
                af.id_keys(g.seg, &k);
                akeys.insert(k.begin(), k.end());
            }
        }
        std::map<int64_t, int64_t> knew;   // old chunk -> its new one
        struct C {
            int64_t lo = INT64_MAX, hi = INT64_MIN, bytes = 0;
        };
        std::map<int64_t, C> cs;
        int copies = 0, moved = 0;
        std::string sql = "BEGIN; ";
        for (const auto& [t, tr, k, b] : rows) {
            const std::string w = " WHERE t = " + std::to_string(t) + " AND track = " + std::to_string(tr) + " AND k = " + std::to_string(k) + "; ";
            if (akeys.count({tr, t, k})) {
                sql += "DELETE FROM idp" + w;
                copies++;
                continue;
            }
            auto it = knew.find(k);
            if (it == knew.end()) {
                it = knew.emplace(k, k_next_++).first;
                g_kpos.store(k_next_ - 1);
            }
            sql += "UPDATE idp SET k = " + std::to_string(it->second) + w;
            C& c = cs[it->second];
            c.lo = std::min(c.lo, t);
            c.hi = std::max(c.hi, t);
            c.bytes += b;
            moved++;
        }
        for (const auto& [k, c] : cs)
            sql += "INSERT INTO chunks(k, t_lo, t_hi, nsec, bytes, day) VALUES(" + std::to_string(k) + ", " + std::to_string(c.lo) + ", " + std::to_string(c.hi) + ", 0, " +
                   std::to_string(c.bytes) + ", " + std::to_string(floor_div(c.lo, 86400)) + "); ";
        sql += "INSERT OR REPLACE INTO meta(key, value) VALUES('k_next', '" + std::to_string(k_next_) + "'); ";
        // (round 5, N3: old pieces under new chunk numbers - a renumbering, as recover()'s: a recording's mark of the
        // count before has no position, so its delete does not take them for data written after the mark)
        if (moved) sql += "INSERT OR REPLACE INTO meta(key, value) VALUES('k_renum', CAST(IFNULL((SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'k_renum'), 0) + 1 AS TEXT)); ";
        sql += "COMMIT;";
        if (sqlite3_exec(db.db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
            sqlite3_exec(db.db, "ROLLBACK", nullptr, nullptr, nullptr);
            std::cerr << "Bearing history: cannot settle the ID pieces an older program left: " << sqlite3_errmsg(db.db) << std::endl;
            return;
        }
        g_krenum.store(std::atoll(db.text("SELECT value FROM meta WHERE key='k_renum'").c_str()));
        std::cout << "Bearing history: ID pieces an older program left: " << copies << " archived copies removed, " << moved << " kept in " << cs.size()
                  << " new chunk(s)" << std::endl;
    }
    // the directory: an entry whose last point is older than all that is held (the store, this store's archives)
    // has no point left - it goes (heard again: a new entry of the same key - the history goes on, decision 3)
    void ids_prune() {
        int64_t lo = INT64_MAX;
        for (const char* tb : {"secs", "mins", "idp"}) {
            const int64_t v = db.scalar((std::string("SELECT IFNULL(MIN(t), ") + std::to_string(INT64_MAX) + ") FROM " + tb).c_str());
            lo = std::min(lo, v);
        }
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            // (a unit archived whose file the list does not show yet: what it held counts as held)
            if (drop_pend_ && (SH().pub_seq != drop_ver_ || steady_ms() - drop_ms_ > 600000)) drop_pend_ = false;
            if (drop_pend_) lo = std::min(lo, drop_lo_);
            for (const auto& f : SH().files) {
                if (f.store != SH().store) continue;
                if (!f.ok || f.missing) return;   // (a file of this store not readable now: its IDs' last points unknown)
                if (f.recs + f.secs + f.mins > 0) lo = std::min(lo, f.t0 - 2 * bids::PIECE_S);
                if (f.idblks > 0) lo = std::min(lo, f.id_t0);   // (a file holding only ID pieces holds points too)
            }
        }
        if (lo == INT64_MAX) {
            db.exec("DELETE FROM ids");
            return;
        }
        db.exec(("DELETE FROM ids WHERE last_s < " + std::to_string(lo)).c_str());
    }

    // ---- a data point's row (point) -> written with the next flush
    void take_rec(uint64_t seq, DoaRecord&& r) {
        const int64_t tr = track_for(r.decimator_id, static_cast<double>(r.freq_hz));
        if (tr) ready_rec.push_back(RR{tr, seq, std::move(r)});
    }
    int64_t sid_of(const std::string& s) {
        auto it = sids.find(s);
        if (it != sids.end()) return it->second;
        int64_t id = 0;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db.db, "SELECT id FROM strs WHERE s=?", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, s.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) id = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        if (!id && sqlite3_prepare_v2(db.db, "INSERT INTO strs(s) VALUES(?)", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, s.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_DONE) id = sqlite3_last_insert_rowid(db.db);
            sqlite3_finalize(st);
        }
        if (id) sids[s] = id;
        return id;
    }

    // ---- who is watched now: a row per VFO and second, frames or not
    void watch(int64_t t) {
        const int64_t s = t / 1000;
        const int64_t ts = steady_ms();   // (the retune grace and "gone": not the wall clock, which can jump)
#ifdef BHIST_TEST
        // (the test's VFOs: id -> frequency, watched as a VFO whose DoA is current)
        if (g_test_vfos) {
            for (const auto& [id, freq] : g_test_vfos()) {
                const int64_t tr = track_for(id, freq);
                id_vfo_at(id, freq, t);
                id_vfo_current(id, t);
                {
                    std::lock_guard<std::mutex> lk(SH().mu);
                    SH().vfo_seen_ms[id] = ts;
                }
                if (!tr) continue;
                Sec& x = secs[{tr, s}];
                x.vfo = id;
                x.mon = true;
            }
        } else
#endif
        {
        if (multi_tuner_mode() || !doa_enabled.load() || doa_is_calibrating()) return;
        const double centre = ChannelManager::get_frequency(active_channel.load());
        for (const auto& dec : decimator_manager.getAllDecimators()) {
            if (!dec || !dec->music_processor || dec->being_deleted.load()) continue;
            auto& mp = *dec->music_processor;
            if (!mp.isEnabled()) continue;
            const int id = dec->id;
            const double freq = centre + dec->frequency_offset_hz.load();
            auto vf = vfo_freq.find(id);
            if (vf == vfo_freq.end() || std::fabs(vf->second - freq) > RETUNE_HZ) vfo_moved_ms[id] = ts;
            vfo_freq[id] = freq;
            id_vfo_at(id, freq, t);
            // just moved and its DoA still the old frequency's (the retune hold): not watched yet
            if (mp.isResultStale() && ts - vfo_moved_ms[id] < RETUNE_GRACE_MS) continue;
            id_vfo_current(id, t);
            const int64_t tr = track_for(id, freq);
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                SH().vfo_seen_ms[id] = ts;
                if (tr) note_row(id, tr, t);   // (the bearing audio's pairing: audio_track)
            }
            if (!tr) continue;
            Sec& x = secs[{tr, s}];
            x.vfo = id;
            x.mon = true;
            float snr;
            if (vlvl::snr_db(id, &snr) && is_finite_value(snr)) x.snr = std::max(x.snr, static_cast<int>(std::clamp(std::lround(snr), -127L, 127L)));
            x.sq = (dec->squelch_enabled.load() ? 1 : 0) | (dec->squelch_open.load() ? 2 : 0);
        }
        }
        // VFOs gone (removed, DoA off for them): their tracks are free again
        std::lock_guard<std::mutex> lk(SH().mu);
        for (auto& [id, tr] : SH().tracks)
            if (tr.vfo >= 0) {
                auto it = SH().vfo_seen_ms.find(tr.vfo);
                if (it == SH().vfo_seen_ms.end() || ts - it->second > GONE_MS) {
                    tr.vfo = -1;
                    mark_changed();
                }
            }
    }

    // ---- seconds / minutes that are complete
    void close(int64_t t, bool all) {
        for (auto it = secs.begin(); it != secs.end();) {
            // (one in the clock's future - it went back - is closed now, not when it catches up)
            if (!all && (it->first.second + 1) * 1000 + CLOSE_LAG_MS > t && it->first.second * 1000 < t + 5000) {
                ++it;
                continue;
            }
            const Sec& x = it->second;
            if (x.mon) {
                const int64_t s = it->first.second;
                Min& m = mins[{it->first.first, s - (s % 60 + 60) % 60}];
                m.nsec++;
                if (x.nf) m.non++;
                m.snr = std::max(m.snr, x.snr);
                ready.emplace_back(it->first, x);
            }
            it = secs.erase(it);
        }
        const int64_t open_s = (t - CLOSE_LAG_MS) / 1000 - 1;
        for (auto it = mins.begin(); it != mins.end();) {
            if (!all && it->first.second + 60 > open_s && it->first.second < open_s + 120) {
                ++it;
                continue;
            }
            ready_min.emplace_back(it->first, it->second);
            it = mins.erase(it);
        }
    }

    // the grace's running time, counted at every write (FLUSH_MS) and kept in the meta
    void grace_count() {
        // the archives' last known state (kept for a file that becomes unreadable: a reader of its span says so)
        {
            bool kd = false;
            const std::string kt = arch::known_text(&kd);
            if (kd && db.db) {
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2(db.db, "INSERT OR REPLACE INTO meta(key, value) VALUES('arch_known', ?)", -1, &st, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(st, 1, kt.c_str(), -1, SQLITE_TRANSIENT);
                    if (sqlite3_step(st) != SQLITE_DONE) {
                        sqlite3_finalize(st);
                        st = nullptr;
                        arch::known_mark_dirty();   // (not written: again at the next write)
                    }
                }
                if (st) sqlite3_finalize(st);
            }
            // (round 8: the record's changes the listing and the recovery made - the drop's own are in its transaction)
            bool rd = false;
            const std::string rt = arch::rec_text(&rd);
            if (rd && db.db) {
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2(db.db, "INSERT OR REPLACE INTO meta(key, value) VALUES('arch_files', ?)", -1, &st, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(st, 1, rt.c_str(), -1, SQLITE_TRANSIENT);
                    if (sqlite3_step(st) != SQLITE_DONE) {
                        sqlite3_finalize(st);
                        st = nullptr;
                        arch::rec_put(arch::rec_copy());   // (not written: again at the next write)
                    }
                }
                if (st) sqlite3_finalize(st);
            }
        }
        std::string ap, pe;
        int64_t run = 0;
        bool on = false;
        {
            std::lock_guard<std::mutex> lk(g_gr_mu);
            const int64_t ts = steady_ms();
            if (g_gr.on) {
                g_gr.run_ms += std::clamp<int64_t>(ts - g_gr.last, 0, 2 * FLUSH_MS);
                g_gr.dirty = true;
            }
            g_gr.last = ts;
            if (!g_gr.dirty || !db.db) return;
            ap = g_gr.applied;
            pe = g_gr.pending;
            run = g_gr.run_ms;
            on = g_gr.on;
            g_gr.dirty = false;
        }
        std::string sql = "BEGIN; INSERT OR REPLACE INTO meta(key, value) VALUES('lim_applied', '" + ap + "');";
        if (on)
            sql += "INSERT OR REPLACE INTO meta(key, value) VALUES('lim_pending', '" + pe + "'); INSERT OR REPLACE INTO meta(key, value) VALUES('grace_run_ms', '" +
                   std::to_string(run) + "');";
        else
            sql += "DELETE FROM meta WHERE key IN ('lim_pending', 'grace_run_ms');";
        if (sqlite3_exec(db.db, (sql + "COMMIT;").c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
            sqlite3_exec(db.db, "ROLLBACK", nullptr, nullptr, nullptr);
            std::lock_guard<std::mutex> lk(g_gr_mu);
            g_gr.dirty = true;   // (written at the next one)
        }
    }
    void flush() {
        grace_count();
        if (!db.db || (ready.empty() && ready_min.empty() && ready_rec.empty() && !ids_pending())) {
            wrate_tick(0, g_on.load() && !SH().sandbox);   // (W24: nothing to write - the rate's sample all the same)
            mark_flushed();
            return;
        }
        // (fix round 3, H2) the directory's counts are this write's alone (a write that threw left its counts: never
        // counted twice) - the labels take_id gave stay
        for (auto& [k, d] : dird) {
            d.first = INT64_MAX;
            d.last = INT64_MIN;
            d.npts = 0;
        }
        // every statement's result counts (a full disk, a read-only medium):
        // the first failure is the status' error, the transaction rolled back
        disk_look();
        int rc_bad = disk_low_ ? SQLITE_FULL : SQLITE_OK;   // (the disk under its reserve: given up as a write that failed)
        auto chk = [&](int rc) {
            if (rc != SQLITE_DONE && rc != SQLITE_OK && rc != SQLITE_ROW && rc_bad == SQLITE_OK) rc_bad = rc;
        };
        // the chunk these rows join (recording order, bearing_rotate.hpp): a new
        // one every CHUNK_MS of writing (steady clock) and when the rows reach a
        // new UTC day
        std::set<int64_t> wr;   // the seconds written now
        int64_t tlo = INT64_MAX, thi = INT64_MIN;
        for (const auto& [tr, seq, r] : ready_rec) wr.insert(floor_div(r.source_stamp_ms > 0 ? r.source_stamp_ms : r.timestamp_ms, 1000));
        for (const auto& e : ready) wr.insert(e.first.second);
        for (int64_t x : wr) tlo = std::min(tlo, x), thi = std::max(thi, x);
        for (const auto& e : ready_min) tlo = std::min(tlo, e.first.second), thi = std::max(thi, e.first.second);
        // (the IDs' pieces: their minutes - the chunk's span holds them, as the minutes')
        for (const auto& [key, o] : pieces)
            if (id_due(o, key.second)) tlo = std::min(tlo, key.second), thi = std::max(thi, key.second);
        const int64_t ts = steady_ms();
        if (cur_k_ == 0 || ts - k_start_ms_ >= rot::CHUNK_MS || floor_div(thi, 86400) > cur_day_ || k_bytes_ >= CHUNK_MAX_BYTES) {
            cur_k_ = k_next_++;
            g_kpos.store(k_next_ - 1);
            k_start_ms_ = ts;
            cur_day_ = floor_div(thi, 86400);
            k_secs_.clear();
            k_bytes_ = 0;
        }
        // the distinct seconds the chunk holds (a second's legacy rows and its
        // per-second row often come in two flushes: counted once)
        // (fix round 3, H2: noted in k_secs_ once the write is committed)
        int64_t nsec_new = 0;
        for (int64_t x : wr) nsec_new += k_secs_.count(x) ? 0 : 1;
        int64_t bytes = 0;   // about what these rows take (the chunk's share of the store - the rotation's estimate)
        const double used_w0 = rot::used_bytes(db.db);   // (W24: the write rate's measure)
        chk(sqlite3_exec(db.db, "BEGIN", nullptr, nullptr, nullptr));
        for (const auto& [tr, seq, r] : ready_rec) {
            // every field of the row as the legacy formats hold it: the spectrum
            // as the SQLite format's u8 blob (+ its max), the rest exactly
            std::vector<uint8_t> u;
            double smax = 0;
            doa_spectrum_u8(r.spectrum, &u, &smax);
            const std::string z = pack_spec(u);
            const int64_t t = r.source_stamp_ms > 0 ? r.source_stamp_ms : r.timestamp_ms;
            const bool compass = r.heading_sensor == "Compass";
            sqlite3_stmt* st = db.ins_rec;
            sqlite3_bind_int64(st, 1, t);
            sqlite3_bind_int64(st, 2, tr);
            sqlite3_bind_int(st, 3, r.decimator_id);
            sqlite3_bind_int64(st, 4, r.timestamp_ms - t);
            sqlite3_bind_double(st, 5, static_cast<double>(r.app_bearing));
            sqlite3_bind_double(st, 6, r.confidence);
            sqlite3_bind_double(st, 7, r.power_db);
            sqlite3_bind_double(st, 8, r.legacy_power_db);
            sqlite3_bind_int64(st, 9, static_cast<sqlite3_int64>(r.freq_hz));
            sqlite3_bind_int(st, 10, ant_code(r.antenna));
            sqlite3_bind_int64(st, 11, sid_of(r.station_id_csv));
            sqlite3_bind_double(st, 12, r.lat);
            sqlite3_bind_double(st, 13, r.lon);
            sqlite3_bind_double(st, 14, compass ? r.compass_heading : r.gps_heading);
            sqlite3_bind_int64(st, 15, r.row_flags ? r.row_flags : (compass ? PT_COMPASS : 0));
            sqlite3_bind_double(st, 16, smax);
            sqlite3_bind_blob(st, 17, z.data(), static_cast<int>(z.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 18, cur_k_);
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            bytes += static_cast<int64_t>(z.size()) + 110;
        }
        std::map<int64_t, int64_t> last;   // track -> its newest second
        // (fix round 2, G3: a second's row already there - written before a restart - is replaced: what it was counted
        // in its chunk given back, as this write counts it anew; no row: nothing)
        sqlite3_stmt* sec_back = nullptr;
        if (!ready.empty() &&
            sqlite3_prepare_v2(db.db, "UPDATE chunks SET bytes = MAX(0, bytes - (SELECT 45 + IFNULL(LENGTH(lobe), 0) FROM secs WHERE t = ?1 AND track = ?2))"
                                      " WHERE k = (SELECT k FROM secs WHERE t = ?1 AND track = ?2)", -1, &sec_back, nullptr) != SQLITE_OK)
            chk(SQLITE_ERROR);
        for (const auto& [k, x] : ready) {
            if (sec_back) {
                sqlite3_bind_int64(sec_back, 1, k.second);
                sqlite3_bind_int64(sec_back, 2, k.first);
                chk(sqlite3_step(sec_back));
                sqlite3_reset(sec_back);
            }
            sqlite3_stmt* st = db.ins_sec;
            sqlite3_bind_int64(st, 1, k.second);
            sqlite3_bind_int64(st, 2, k.first);
            sqlite3_bind_int(st, 3, x.nf);
            if (x.snr > -128) sqlite3_bind_int(st, 4, x.snr);
            else sqlite3_bind_null(st, 4);
            sqlite3_bind_int(st, 5, x.sq);
            if (x.nf) {
                // the frames' mean lobe, min..max again -> u8
                std::array<float, BINS> v;
                float mx = 0, mn = 1e30f;
                for (int i = 0; i < BINS; i++) {
                    v[i] = x.sum[i] / x.nf;
                    mx = std::max(mx, v[i]);
                    mn = std::min(mn, v[i]);
                }
                std::array<uint8_t, BINS> u{};
                for (int i = 0; i < BINS; i++)
                    u[i] = static_cast<uint8_t>(std::lround(mx > mn ? 255.0 * (v[i] - mn) / (mx - mn) : 0.0));
                const uint32_t flags = (x.fand & (F_POS | F_NORTH | F_HDG_OK)) | (x.flast & (F_STATIC | F_COMPASS | F_MANUAL));
                sqlite3_bind_int(st, 6, static_cast<int>(std::lround(255.0 * std::clamp(x.csum / x.nf, 0.0, 1.0))));
                sqlite3_bind_int(st, 7, static_cast<int>(std::lround(lobe_peak(v.data()) * 100)) % 36000);
                sqlite3_bind_int(st, 8, static_cast<int>(flags));
                if (flags & F_POS) {
                    sqlite3_bind_int64(st, 9, std::llround(x.lat * 1e7));
                    sqlite3_bind_int64(st, 10, std::llround(x.lon * 1e7));
                } else {
                    sqlite3_bind_null(st, 9);
                    sqlite3_bind_null(st, 10);
                }
                if (flags & F_NORTH) sqlite3_bind_int(st, 11, static_cast<int>(std::lround(wrap360(x.hdg) * 100)) % 36000);
                else sqlite3_bind_null(st, 11);
                sqlite3_bind_int(st, 12, static_cast<int>(std::lround(std::clamp(x.spd, 0.0, 6000.0) * 10)));
                sqlite3_bind_int(st, 13, static_cast<int>(std::lround(std::clamp<double>(x.sig, 0, 90) * 10)));
                // every second's lobe at the full 8 bits, whatever its confidence (until
                // 2026-11-28 a noise-like second - conf < 0.5 - was cut to 16 levels to save
                // space; the history graph showed the steps; rows written then stay so);
                // a lobe deflate doesn't shrink is stored as it is (inflate_bytes)
                std::string z = deflate_bytes(u.data(), BINS);
                if (z.empty() || z.size() >= static_cast<size_t>(BINS)) z.assign(reinterpret_cast<const char*>(u.data()), BINS);
                sqlite3_bind_blob(st, 14, z.data(), static_cast<int>(z.size()), SQLITE_TRANSIENT);
                bytes += static_cast<int64_t>(z.size());
                // every heading source of the second (its last frame's; format 3)
                auto cd = [&](int c, double h) {
                    if (is_finite_value(h)) sqlite3_bind_int(st, c, static_cast<int>(std::lround(wrap360(h) * 100)) % 36000);
                    else sqlite3_bind_null(st, c);
                };
                cd(16, x.hg);
                cd(17, x.hc);
                cd(18, x.hf);
                sqlite3_bind_int(st, 19, x.hb);
            } else {
                for (int c = 6; c <= 14; c++) sqlite3_bind_null(st, c);
                for (int c = 16; c <= 19; c++) sqlite3_bind_null(st, c);
            }
            sqlite3_bind_int64(st, 15, cur_k_);
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            bytes += 45;
            int64_t& l = last[k.first];
            l = std::max(l, k.second);
        }
        if (sec_back) sqlite3_finalize(sec_back);
        // a frame's histogram as u8 (u = 20 log2(1 + 16 v)), deflated
        auto enc_hist = [](const std::array<float, BINS>& h) {
            uint8_t u[BINS];
            for (int i = 0; i < BINS; i++) u[i] = static_cast<uint8_t>(std::clamp(std::lround(HIST_K * std::log2(1 + HIST_S * std::max(0.0f, h[i]))), 0L, 255L));
            std::string z = deflate_bytes(u, BINS);
            if (z.empty() || z.size() >= static_cast<size_t>(BINS)) z.assign(reinterpret_cast<const char*>(u), BINS);
            return z;
        };
        auto dec_hist = [](sqlite3_stmt* g, int c, std::array<float, BINS>& h) {
            uint8_t u[BINS];
            if (sqlite3_column_type(g, c) == SQLITE_NULL || !inflate_bytes(sqlite3_column_blob(g, c), sqlite3_column_bytes(g, c), u, BINS)) return;
            for (int i = 0; i < BINS; i++) h[i] += static_cast<float>((std::exp2(u[i] / HIST_K) - 1) / HIST_S);
        };
        for (auto& [k, m] : ready_min) {
            // a minute already there (restarted within it): add to it
            sqlite3_stmt* g = db.get_min;
            sqlite3_bind_int64(g, 1, k.second);
            sqlite3_bind_int64(g, 2, k.first);
            if (sqlite3_step(g) == SQLITE_ROW) {
                m.nsec += sqlite3_column_int(g, 0);
                m.non += sqlite3_column_int(g, 1);
                m.nfr += sqlite3_column_int(g, 2);
                if (sqlite3_column_type(g, 3) != SQLITE_NULL) m.snr = std::max(m.snr, sqlite3_column_int(g, 3));
                dec_hist(g, 4, m.hist);
                dec_hist(g, 5, m.hraw);
                dec_hist(g, 6, m.hgps);
                dec_hist(g, 7, m.hcmp);
                dec_hist(g, 8, m.hfix);
                m.ngps += sqlite3_column_int(g, 9);
                m.ncmp += sqlite3_column_int(g, 10);
                m.nfix += sqlite3_column_int(g, 11);
                // (fix round 1, F4: the row is replaced - what it was counted in its chunk given back, as this write counts it anew)
                int64_t ob = 40;
                for (int c = 4; c <= 8; c++) ob += sqlite3_column_bytes(g, c);
                snprintf(sql_, sizeof sql_, "UPDATE chunks SET bytes = MAX(0, bytes - %lld) WHERE k = %lld", static_cast<long long>(ob),
                         static_cast<long long>(sqlite3_column_int64(g, 12)));
                sqlite3_reset(g);
                chk(sqlite3_exec(db.db, sql_, nullptr, nullptr, nullptr));
            }
            sqlite3_reset(g);
            sqlite3_stmt* st = db.ins_min;
            sqlite3_bind_int64(st, 1, k.second);
            sqlite3_bind_int64(st, 2, k.first);
            sqlite3_bind_int(st, 3, m.nsec);
            sqlite3_bind_int(st, 4, m.non);
            sqlite3_bind_int(st, 5, m.nfr);
            if (m.snr > -128) sqlite3_bind_int(st, 6, m.snr);
            else sqlite3_bind_null(st, 6);
            std::string z = enc_hist(m.hist);
            sqlite3_bind_blob(st, 7, z.data(), static_cast<int>(z.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 8, cur_k_);
            bytes += static_cast<int64_t>(z.size()) + 40;
            // the other frames: relative whenever it had frames, by a source only when some frame had it
            std::string zr, zg, zc, zf;
            if (m.nfr > 0) zr = enc_hist(m.hraw);
            if (m.ngps > 0) zg = enc_hist(m.hgps);
            if (m.ncmp > 0) zc = enc_hist(m.hcmp);
            if (m.nfix > 0) zf = enc_hist(m.hfix);
            int c = 9;
            for (const std::string* zz : {&zr, &zg, &zc, &zf}) {
                if (zz->empty()) sqlite3_bind_null(st, c);
                else sqlite3_bind_blob(st, c, zz->data(), static_cast<int>(zz->size()), SQLITE_TRANSIENT);
                bytes += static_cast<int64_t>(zz->size());
                c++;
            }
            sqlite3_bind_int(st, 13, m.ngps);
            sqlite3_bind_int(st, 14, m.ncmp);
            sqlite3_bind_int(st, 15, m.nfix);
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
        }
        // the IDs' pieces (bearing_ids.hpp): each open piece written whole into its row (minute, track, chunk) - only
        // ever a row of the open chunk (a chunk before it may be archived meanwhile: a row of it written after the
        // archive's copy would be lost by the drop). A minute's piece is ONE row (fix round 3: a question reads its
        // head only): a row of the key in an earlier chunk the rotation cannot take now JOINS the open chunk's row -
        // its points written there, the row deleted (movable: the store holds the chunk and fewer than ID_JOIN_S <=
        // PROTECT_S seconds are recorded after it - protected now and in every state the archive thread may have
        // read: the seconds after a chunk only grow, chunks leave oldest first; recover() moving numbers mid-run
        // drops the pieces first). A row of a chunk that may be leaving keeps its points; what came since goes into a
        // row of this chunk (a second's results in two rows: the readers combine them). A row of the key already in
        // the open chunk (a restart within the minute, a piece retired and come again): added to
        // (the directory's points: each (ID, second) with a stored point counted once - the seconds the key's rows
        // hold already, of this run or before it, are not counted again; first / last of the points written)
        struct IdW {
            std::pair<int64_t, int64_t> key;
            bool sealed, merged;
            int64_t k, rb;
            bids::Piece mp;
            std::map<std::string, uint64_t> cnt;
            bool lb_due = false;
            int64_t lb_disk = 0;
        };
        std::vector<IdW> idw;
        std::map<int64_t, bool> mvk;
        auto movable = [&](int64_t k) {
            if (k <= 0 || k == cur_k_ || ID_JOIN_S <= 0) return false;
            auto it = mvk.find(k);
            if (it != mvk.end()) return it->second;
            bool r = false;
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db.db, "SELECT EXISTS(SELECT 1 FROM chunks WHERE k=?1), (SELECT IFNULL(SUM(nsec), 0) FROM chunks WHERE k>?1)", -1, &q, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(q, 1, k);
                if (sqlite3_step(q) == SQLITE_ROW) r = sqlite3_column_int(q, 0) == 1 && sqlite3_column_int64(q, 1) < std::min<int64_t>(ID_JOIN_S, rot::PROTECT_S);
            }
            if (q) sqlite3_finalize(q);
            mvk[k] = r;
            return r;
        };
        struct Joined {
            int64_t t, track, k, bytes;
        };
        std::vector<Joined> joined;   // (rows of earlier chunks joined into the open chunk's: deleted with this write)
        // (the lobe per ID: a lobe whose second is LB_HOT_S past keeps its stored form - its results are in)
        const int64_t lb_s = floor_div(now_ms(), 1000);
        for (auto& [key, o] : pieces) {
            const int before = static_cast<int>(std::clamp<int64_t>(lb_s - LB_HOT_S - key.second + 1, 0, bids::PIECE_S));
            if (before > 0) o.p.settle_lobes(before);
        }
        for (auto& [key, o] : pieces) {
            if (!id_due(o, key.second)) continue;
            const bool lbw = lb_now(key.second);   // (its lobes into the row with this write)
            const int64_t kw = cur_k_;
            const int64_t own = o.p.k;   // (the chunk of the row o.p holds - 0: not written by this run)
            // the key's rows already there - read unless the piece's own row is the open chunk's (its rows are o.p then)
            struct Row {
                int64_t k, bytes;
                bool good;
                int64_t lb;   // (its lobes' bytes)
                bids::DPiece d;
            };
            std::vector<Row> rows;
            if (own != kw) {
                sqlite3_stmt* g = db.get_idp;
                sqlite3_bind_int64(g, 1, key.second);
                sqlite3_bind_int64(g, 2, key.first);
                while (sqlite3_step(g) == SQLITE_ROW) {
                    Row r;
                    r.k = sqlite3_column_int64(g, 0);
                    r.bytes = sqlite3_column_bytes(g, 1) + sqlite3_column_bytes(g, 2) + sqlite3_column_bytes(g, 3) + 60;   // (its lobes too: F4)
                    r.lb = sqlite3_column_type(g, 3) == SQLITE_BLOB ? sqlite3_column_bytes(g, 3) : 0;
                    r.good = bids::dec_head(sqlite3_column_blob(g, 1), static_cast<size_t>(sqlite3_column_bytes(g, 1)), &r.d) &&
                             bids::dec_pts(sqlite3_column_blob(g, 2), static_cast<size_t>(sqlite3_column_bytes(g, 2)), &r.d);
                    // (its lobes, for a row merged into this one: a lobe blob that does not decode - none of it)
                    if (r.good && r.k != own && sqlite3_column_type(g, 3) == SQLITE_BLOB &&
                        !bids::dec_lobes(sqlite3_column_blob(g, 3), static_cast<size_t>(sqlite3_column_bytes(g, 3)), &r.d))
                        for (auto& x : r.d.ids) x.lobes.clear();
                    rows.push_back(std::move(r));
                }
                sqlite3_reset(g);
            }
            // (S4: the open chunk's row of the key does not decode - a later head version, damage: it stays as it is, and
            // the piece is written in a new chunk, beside it; the piece's own row of an earlier chunk that does not
            // decode now, or is gone, is never deleted: what came since goes beside it)
            bool foreign = false, own_ok = false;
            for (const auto& r : rows) {
                if (!r.good && r.k == kw) foreign = true;
                if (r.good && r.k == own) own_ok = true;
            }
            const bool join_own = own != 0 && own != kw && own_ok && movable(own);
            const bool sealed = own != 0 && own != kw && !join_own;
            // (its lobes not written yet, and its row in a chunk that may be leaving: never written there - they are
            // given up, counted; its new points go beside it without lobes)
            if (sealed && o.lb_due) {
                uint64_t n = 0;
                for (const auto& [tid, x] : o.p.ids) n += x.lobes.size();
                g_lb_lost += n;
                o.lb_due = false;
            }
            if (sealed && !o.dirty) continue;
            IdW w{key, sealed, false, kw, 0, {}, o.counted};
            const bids::Piece* wp = sealed ? &o.delta : &o.p;
            int64_t old_b = own == kw ? o.row_bytes : 0;   // (the row rewritten: its bytes counted already)
            // (fix round 2, G1) lobes on disk are never taken off by a write before the minute's lobes are due (a crash
            // between would lose them). (Round 3, H1) The open chunk's row keeps its stored lobes as they are - its
            // points rewritten alone, no lobe encoded (del_lb false); a row this write DELETES (joined into the open
            // chunk's) that holds lobes: this write holds the piece's lobes as they are now (o.p's or merged from the
            // rows: all a row had) - once a chunk at most
            int64_t kw_lb = own == kw ? o.lb_disk : 0;   // (the open chunk's row: its stored lobes' bytes)
            bool del_lb = false;
            if (!foreign) {
                for (auto& r : rows) {
                    if (!r.good) continue;
                    for (const auto& x : r.d.ids)
                        for (const auto& q : x.pts) w.cnt[x.tid] |= uint64_t{1} << q.sec;
                    if (r.k == own) {
                        if (join_own) {
                            joined.push_back({key.second, key.first, r.k, r.bytes});   // (its points: o.p's)
                            del_lb = del_lb || r.lb > 0;
                        }
                        continue;
                    }
                    if (r.k != kw && !movable(r.k)) continue;   // (a chunk that may be leaving: the row stays)
                    if (r.k == kw) kw_lb = r.lb;
                    else del_lb = del_lb || r.lb > 0;
                    w.mp = *wp;
                    bids::merge_into(r.d, &w.mp);
                    w.merged = true;
                    wp = &w.mp;
                    if (r.k == kw) old_b = r.bytes;
                    else joined.push_back({key.second, key.first, r.k, r.bytes});
                }
            }
            std::vector<Row>().swap(rows);   // (H1: the rows' decoded copies freed - merged into w.mp - before encoding)
            if (foreign) {
                id_k_new_ = true;   // (the piece stays open and dirty: written at the next flush, in a new chunk)
                for (const auto& [tid, x] : o.p.ids) {
                    auto d = dird.find({key.first, tid});
                    if (d == dird.end()) continue;
                    DirD& k = dird_wait[d->first];   // (its IDs' labels: written with it - the points' counts then)
                    k.label = d->second.label;
                    k.plugin = d->second.plugin;
                    k.packet = d->second.packet;
                }
                continue;
            }
            if (lbw) const_cast<bids::Piece*>(wp)->settle_lobes();
            const bids::DPiece dp = bids::stored(*wp, lbw);
            const std::string zh = bids::enc_head(dp), zp = bids::enc_pts(dp);
            const bool snap = !lbw && del_lb;          // (the piece's lobes now: a deleted row's are in them)
            const bool keep = !lbw && !snap && kw_lb > 0;   // (the open chunk's row: its stored lobes left as they are)
            const std::string zl = lbw ? bids::enc_lobes(dp) : snap ? bids::enc_lobes(bids::stored(*wp, true)) : std::string();
            bool has_lb = false;
            if (lbw) {
                for (const auto& x : dp.ids) has_lb = has_lb || !x.lobes.empty();
            } else {
                has_lb = wp->has_lobes();
            }
            int np = 0;
            for (const auto& x : dp.ids) {
                np += static_cast<int>(x.pts.size());
                DirD& d = dird[{key.first, x.tid}];
                uint64_t& m = w.cnt[x.tid];
                for (const auto& q : x.pts) {
                    if (!(m >> q.sec & 1)) {
                        m |= uint64_t{1} << q.sec;
                        d.npts++;
                    }
                    d.first = std::min(d.first, key.second + q.sec);
                    d.last = std::max(d.last, key.second + q.sec);
                }
            }
            bool kept = false;
            if (keep) {
                sqlite3_stmt* st = db.upd_idp;
                sqlite3_bind_int64(st, 1, key.second);
                sqlite3_bind_int64(st, 2, key.first);
                sqlite3_bind_int64(st, 3, kw);
                sqlite3_bind_int(st, 4, np);
                sqlite3_bind_blob(st, 5, zh.data(), static_cast<int>(zh.size()), SQLITE_TRANSIENT);
                sqlite3_bind_blob(st, 6, zp.data(), static_cast<int>(zp.size()), SQLITE_TRANSIENT);
                const int rc = sqlite3_step(st);
                chk(rc);
                kept = rc == SQLITE_DONE && sqlite3_changes(db.db) == 1;   // (its row gone - a delete: written whole below)
                sqlite3_reset(st);
                sqlite3_clear_bindings(st);
            }
            if (!kept) {
                sqlite3_stmt* st = db.ins_idp;
                sqlite3_bind_int64(st, 1, key.second);
                sqlite3_bind_int64(st, 2, key.first);
                sqlite3_bind_int64(st, 3, kw);
                sqlite3_bind_int(st, 4, np);
                sqlite3_bind_blob(st, 5, zh.data(), static_cast<int>(zh.size()), SQLITE_TRANSIENT);
                sqlite3_bind_blob(st, 6, zp.data(), static_cast<int>(zp.size()), SQLITE_TRANSIENT);
                if (zl.empty()) sqlite3_bind_null(st, 7);
                else sqlite3_bind_blob(st, 7, zl.data(), static_cast<int>(zl.size()), SQLITE_TRANSIENT);
                chk(sqlite3_step(st));
                sqlite3_reset(st);
                sqlite3_clear_bindings(st);
            }
            // (its lobes due again unless this row holds every one of them now - H1)
            w.lb_due = !lbw && !snap && has_lb;
            w.lb_disk = kept ? kw_lb : static_cast<int64_t>(zl.size());
            // (the chunk's bytes: what its rows hold - a rewritten row its growth only)
            w.rb = static_cast<int64_t>(zh.size() + zp.size()) + w.lb_disk + 60;
            bytes += w.rb - old_b;
            idw.push_back(std::move(w));
        }
        // (the rows joined into the open chunk's: deleted - their chunk's bytes without them)
        for (const auto& j : joined) {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db.db, "DELETE FROM idp WHERE t=? AND track=? AND k=?", -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, j.t);
                sqlite3_bind_int64(st, 2, j.track);
                sqlite3_bind_int64(st, 3, j.k);
                chk(sqlite3_step(st));
            } else {
                chk(SQLITE_ERROR);
            }
            if (st) sqlite3_finalize(st);
            st = db.up_chunk;
            sqlite3_bind_int64(st, 1, j.k);
            sqlite3_bind_int64(st, 2, j.t);
            sqlite3_bind_int64(st, 3, j.t);
            sqlite3_bind_int64(st, 4, 0);
            sqlite3_bind_int64(st, 5, -j.bytes);
            sqlite3_bind_int64(st, 6, floor_div(j.t, 86400));
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
        }
        for (const auto& [key, d] : dird) {
            if (d.first == INT64_MAX) continue;   // (no point stored: its results cancelled)
            sqlite3_stmt* st = db.ins_ids;
            sqlite3_bind_int64(st, 1, key.first);
            sqlite3_bind_text(st, 2, key.second.data(), static_cast<int>(key.second.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, d.label.data(), static_cast<int>(d.label.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 4, d.plugin.data(), static_cast<int>(d.plugin.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 5, d.packet ? 1 : 0);
            sqlite3_bind_int64(st, 6, d.first);
            sqlite3_bind_int64(st, 7, d.last);
            sqlite3_bind_int64(st, 8, d.npts);
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
        }
        // the chunk: its rows' span, the seconds written (the rotation protects the
        // newest chunks that hold the last 600), its bytes; the next chunk's number
        {
            sqlite3_stmt* st = db.up_chunk;
            sqlite3_bind_int64(st, 1, cur_k_);
            sqlite3_bind_int64(st, 2, tlo);
            sqlite3_bind_int64(st, 3, thi);
            sqlite3_bind_int64(st, 4, nsec_new);
            sqlite3_bind_int64(st, 5, bytes);
            sqlite3_bind_int64(st, 6, cur_day_);
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            snprintf(sql_, sizeof sql_, "INSERT OR REPLACE INTO meta(key, value) VALUES('k_next', '%lld')", static_cast<long long>(k_next_));
            chk(sqlite3_exec(db.db, sql_, nullptr, nullptr, nullptr));
        }
        // lanes by decimator: the seconds written extend their decimators' runs (in time order), the runs changed are
        // written in this transaction - a run is where its seconds are (a write that fails writes neither)
        if (db.lanes_ok) {
            std::vector<std::tuple<int64_t, int, int64_t>> ls;
            ls.reserve(ready.size());
            for (const auto& [k, s] : ready)
                if (s.vfo >= 0) ls.emplace_back(k.second, s.vfo, k.first);
            std::sort(ls.begin(), ls.end());
            for (const auto& [t, v, tr] : ls) lane_sec(v, tr, t);
            if (!lane_dirty_.empty()) {
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2(db.db, "INSERT OR REPLACE INTO lanes(id, vfo, track, t0, t1, src) VALUES(?,?,?,?,?,0)", -1, &st, nullptr) == SQLITE_OK) {
                    for (const auto& [id, r] : lane_dirty_) {
                        sqlite3_bind_int64(st, 1, id);
                        sqlite3_bind_int(st, 2, r.vfo);
                        sqlite3_bind_int64(st, 3, r.track);
                        sqlite3_bind_int64(st, 4, r.t0);
                        sqlite3_bind_int64(st, 5, r.t1);
                        chk(sqlite3_step(st));
                        sqlite3_reset(st);
                    }
                    sqlite3_finalize(st);
                } else {
                    chk(SQLITE_ERROR);
                }
            }
            // (the chunk the lanes are kept up to: chunks above it at the next start were written by an older program -
            // their runs rebuilt)
            if (cur_k_ > 0 && cur_k_ != lanes_k_) {
                snprintf(sql_, sizeof sql_, "INSERT OR REPLACE INTO meta(key, value) VALUES('lanes_k', '%lld')", static_cast<long long>(cur_k_));
                chk(sqlite3_exec(db.db, sql_, nullptr, nullptr, nullptr));
            }
        }
        sqlite3_stmt* up = nullptr;
        if (sqlite3_prepare_v2(db.db, "UPDATE tracks SET last_s=MAX(last_s, ?) WHERE id=?", -1, &up, nullptr) == SQLITE_OK) {
            for (const auto& [tr, s] : last) {
                sqlite3_bind_int64(up, 1, s);
                sqlite3_bind_int64(up, 2, tr);
                chk(sqlite3_step(up));
                sqlite3_reset(up);
            }
            sqlite3_finalize(up);
        }
        arch::crash_point("bhist:flush");   // (the test: a throw inside the transaction - G2)
        if (rc_bad == SQLITE_OK) chk(sqlite3_exec(db.db, "COMMIT", nullptr, nullptr, nullptr));
        if (rc_bad == SQLITE_OK) {
            k_bytes_ += bytes;
            k_secs_.insert(wr.begin(), wr.end());
            const double used_w1 = rot::used_bytes(db.db);
            wrate_tick(used_w0 >= 0 && used_w1 >= 0 ? static_cast<int64_t>(used_w1 - used_w0) : 0, g_on.load() && !SH().sandbox);
        }
        if (rc_bad == SQLITE_OK && db.lanes_ok) {
            lane_dirty_.clear();
            if (cur_k_ > 0) lanes_k_ = cur_k_;
        }
        const bool again = id_k_new_ && rc_bad == SQLITE_OK;
        if (id_k_new_) {
            cur_k_ = 0;   // (S4: a row this program can't read in the open chunk - the next write starts a new one)
            id_k_new_ = false;
        }
        // (the IDs' pieces as written; not written - the write failed: given up, below)
        if (rc_bad == SQLITE_OK) {
            for (auto& w : idw) {
                IdOpen& o = pieces[w.key];
                if (w.merged) o.p = std::move(w.mp);
                else if (w.sealed) o.p = o.delta;
                o.p.k = w.k;
                o.delta = bids::Piece();
                o.delta.track = w.key.first;
                o.delta.t0 = w.key.second;
                o.dirty = false;
                o.fresh = false;
                o.row_bytes = w.rb;
                o.counted = std::move(w.cnt);
                o.lb_due = w.lb_due;
                o.lb_disk = w.lb_disk;
                ids_res_ -= o.nres;
                o.nres = 0;
                ids_pts_ -= o.npt;
                o.npt = count_pts(o.p);
                ids_pts_ += o.npt;
            }
            ids_shed_ok_ = true;
        } else {
            // (not written: given up - counted -, as the VFO's seconds; the pieces go: a later result of their minute
            // starts a fresh one, added to the rows that are there - nothing twice)
            for (auto it = pieces.begin(); it != pieces.end();) it = it->second.dirty ? ids_erase(it) : std::next(it);
            dird_wait.clear();
        }
        dird.clear();
        dird.swap(dird_wait);
        // (the lobes held, counted again - only when the count, which take_id raises by a whole sum a result, is past
        // half the bound: walking every lobe a flush costs ms at 500 talkers)
        if (ids_lb_bytes_ > ID_LB_MAX_BYTES / 2) {
            ids_lb_bytes_ = 0;
            for (const auto& [key, o] : pieces) ids_lb_bytes_ += o.p.lobe_bytes();
        }
        std::string werr;
        if (rc_bad != SQLITE_OK) {
            werr = disk_low_ ? std::string("the disk is full: bearings are not recorded - free some room")
                             : std::string("cannot write ") + DB_FILE + ": " + sqlite3_errstr(rc_bad);
            sqlite3_exec(db.db, "ROLLBACK", nullptr, nullptr, nullptr);
            const int64_t t = steady_ms();
            if (t - werr_logged_ms > 60000) {
                werr_logged_ms = t;
                std::cerr << "Bearing history: " << werr << " (" << ready_rec.size() << " rows, " << ready.size() << " seconds lost)" << std::endl;
            }
        }
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            if (werr.empty())
                for (const auto& [tr, s] : last) {
                    auto it = SH().tracks.find(tr);
                    if (it != SH().tracks.end()) it->second.last_s = std::max(it->second.last_s, s);
                }
            if (werr.empty()) SH().rows_s += static_cast<int64_t>(ready.size());
            // (the earlier frequencies: these tracks have rows in the store now - kept aside too while a scan runs)
            if (werr.empty()) {
                Shared& S = SH();
                auto has = [&S](int64_t tr) {
                    S.st_has.insert(tr);
                    if (S.st_scanning) S.st_add.insert(tr);
                };
                for (const auto& [tr, s] : last) has(tr);
                for (const auto& e : ready_min) has(e.first.first);
            }
            if (SH().write_err != werr) {
                SH().write_err = werr;
            }
            mark_changed();
        }
        // a running session gets the rows (also when the store could not keep
        // them: its own file may still take them; the store's error is shown)
        hand_to_session();
        ready.clear();
        ready_min.clear();
        ready_rec.clear();
        mark_flushed();
        // (T3: the pieces that waited for a new chunk are written now - one more write, in it: a stop's last write
        // leaves nothing taken unwritten or uncounted)
        if (again && !reflush_) {
            const Set1 g(&reflush_);
            flush();
        }
    }
    bool reflush_ = false;
    // the disk's reserve (2026-12-26), as the audio's and the spectrum's (check_reserve): under rot::RESERVE free nothing
    // more is written, in both limit modes - the store never takes a card's last room; it goes on by itself once there is
    // room. Looked at before every write
    bool disk_low_ = false;
    void disk_look() {
        std::error_code ec;
        const auto sp = std::filesystem::space(".", ec);
        int64_t fr = static_cast<int64_t>(sp.available);
#ifdef BHIST_TEST
        if (g_test_avail) fr = g_test_avail();
#endif
        disk_low_ = !ec && brec::test_free(fr) < rot::RESERVE;
    }
    void hand_to_session();
    // rows numbered up to the last swap are written (or dropped): a session
    // ending at a number below it is complete
    void mark_flushed();

    // ---- the store's size and oldest data (the status), every 60 s and after
    // the rotation deleted (bearing_rotate.hpp - the archive thread decides,
    // this thread deletes: drop()). Far more free pages than the rolling
    // deletes need (the limit was lowered, a delete): given back (a file made
    // with auto_vacuum INCREMENTAL - the ones this code creates; older ones keep the size)
    int64_t back_to_ = -1;   // free pages to keep, the rest being given back (-1: nothing to do)
    void back_step() {       // (a part of it each turn of the worker)
        if (back_to_ >= 0 && (!db.db || !sqspace::give_back(db.db, back_to_, 300))) back_to_ = -1;
    }
    void stats() {
        if (!db.db) return;
        const double mb = g_mb.load();
        const int64_t ps = db.scalar("PRAGMA page_size"), freep = db.scalar("PRAGMA freelist_count");
        if (g_disk_tight.load() && freep > 0) {
            // (fix round 1: By time, the disk under its margin - the rotation counted the free pages as room: all back,
            // 256 a step with a passive checkpoint between, so the WAL stays small)
            for (int i = 0; i < 400; i++) {
                const int64_t fl = db.scalar("PRAGMA freelist_count");
                if (fl <= 0) break;
                db.exec("PRAGMA incremental_vacuum(256)");
                sqlite3_wal_checkpoint_v2(db.db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
                if (db.scalar("PRAGMA freelist_count") >= fl) break;
            }
        } else if (ps > 0 && freep * ps > std::max(5e6, 0.1 * mb * 1e6)) {
            back_to_ = static_cast<int64_t>(0.05 * mb * 1e6 / ps);
            back_step();
        }
        const double u = rot::used_bytes(db.db);
        const int64_t fb = db.scalar("PRAGMA page_count") * ps;
        const int64_t o1 = db.scalar("SELECT IFNULL(MIN(t), 0) FROM mins"), o2 = db.scalar("SELECT IFNULL(MIN(t), 0) FROM secs");
        const int64_t rs = db.scalar("SELECT IFNULL(SUM(nsec), 0) FROM chunks");   // (W24: the seconds recorded it holds)
        std::lock_guard<std::mutex> lk(SH().mu);
        SH().rec_s = rs;
        SH().bytes = u >= 0 ? static_cast<int64_t>(u) : SH().bytes;
        SH().file_bytes = fb;
        SH().oldest_s = o1 && o2 ? std::min(o1, o2) : std::max(o1, o2);
        mark_changed();
    }
    // stats() and the directory's pruning (every BOUND_MS, after a rotation's delete)
    void stats_all() {
        stats();
        ids_prune();
        lanes_prune();
    }
    // a unit of the rotation leaves the store (the archive thread's request)
    bool drop(const rot::Unit& u, int64_t seq, bool lost, std::string* err) {
        if (!db.db) {
            *err = "the store is not open";
            return false;
        }
        flush();   // (rows of these chunks waiting: none - they are older; the open chunk is never a unit)
        // (archived: its IDs' entries stay until the archive list shows its file - the list is published after this)
        int64_t ulo = u.lo;
        if (!lost && !u.legacy)
            ulo = std::min(ulo, db.scalar(("SELECT IFNULL(MIN(t), " + std::to_string(u.lo) + ") FROM idp WHERE k >= " + std::to_string(u.k0) + " AND k <= " +
                                           std::to_string(u.k1)).c_str()));
        const bool ok = rot::drop_unit(db.db, u, seq, err);
        if (ok && !lost) {
            std::lock_guard<std::mutex> lk(SH().mu);
            if (!drop_pend_ || SH().pub_seq != drop_ver_) drop_lo_ = INT64_MAX;
            drop_lo_ = std::min(drop_lo_, ulo - 2 * bids::PIECE_S);
            drop_ver_ = SH().pub_seq;
            drop_ms_ = steady_ms();
            drop_pend_ = true;
        }
        if (ok && lost) set_lost();
        stats_all();
        return ok;
    }
    // something recorded was deleted (the size limit with archives off, an archive
    // deleted): from now on trimmed is a claim
    void set_lost() {
        db.exec("INSERT OR REPLACE INTO meta(key, value) VALUES('lost', '1')");
        std::lock_guard<std::mutex> lk(SH().mu);
        SH().lost = true;
        mark_changed();
    }

    // ---- lanes by decimator (2026-12-15, docs "Lanes by decimator, a moments window"): which decimator fed which
    // track when - runs, written with the seconds they hold (flush), kept across restarts, pruned with the recording
    struct LRun {
        int64_t id = 0;
        int vfo = -1;
        int64_t track = 0, t0 = 0, t1 = 0;   // seconds [t0, t1)
        bool open = true;                    // (false: another decimator's second on its track since - it ended)
    };
    std::map<int, LRun> lane_open_;          // decimator -> its newest run
    std::map<int64_t, LRun> lane_dirty_;     // runs changed, not written yet
    int64_t lane_next_ = 1, lanes_k_ = 0;
    // a second of decimator vfo on track tr written (in time order)
    void lane_sec(int vfo, int64_t tr, int64_t t) {
        for (auto& [v, r] : lane_open_)
            if (v != vfo && r.open && r.track == tr && t >= r.t0) r.open = false;
        auto it = lane_open_.find(vfo);
        bool cont = false;   // (the run reached RUN_MAX_S: the next starts where it ends)
        if (it != lane_open_.end()) {
            LRun& r = it->second;
            if (r.open && r.track == tr && t >= r.t0 && t < r.t1) return;
            if (r.open && r.track == tr && t >= r.t1 && t - (r.t1 - 1) <= RUN_GAP_S) {
                if (t < r.t0 + RUN_MAX_S) {
                    r.t1 = t + 1;
                    lane_dirty_[r.id] = r;
                    return;
                }
                cont = true;
            }
        }
        LRun n;
        n.id = lane_next_++;
        n.vfo = vfo;
        n.track = tr;
        n.t0 = cont ? it->second.t1 : t;
        n.t1 = t + 1;
        lane_open_[vfo] = n;
        lane_dirty_[n.id] = n;
    }
    void lane_load() {
        lane_open_.clear();
        lane_dirty_.clear();
        if (!db.lanes_ok) return;
        lane_next_ = std::max<int64_t>(1, db.scalar("SELECT IFNULL(MAX(id), 0) + 1 FROM lanes"));
        lanes_k_ = std::atoll(db.text("SELECT value FROM meta WHERE key='lanes_k'").c_str());
        // each decimator's newest run written as it happened: continued by its next second within RUN_GAP_S (a restart)
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db.db, "SELECT id, vfo, track, t0, t1 FROM lanes WHERE id IN (SELECT MAX(id) FROM lanes WHERE src=0 AND vfo>=0 GROUP BY vfo)", -1,
                               &q, nullptr) == SQLITE_OK)
            while (sqlite3_step(q) == SQLITE_ROW) {
                LRun r;
                r.id = sqlite3_column_int64(q, 0);
                r.vfo = sqlite3_column_int(q, 1);
                r.track = sqlite3_column_int64(q, 2);
                r.t0 = sqlite3_column_int64(q, 3);
                r.t1 = sqlite3_column_int64(q, 4);
                lane_open_[r.vfo] = r;
            }
        if (q) sqlite3_finalize(q);
    }
    // the runs below the recording's oldest second go (the size limit, the rotation's deletes, an archive deleted -
    // the oldest one: one in the middle leaves its runs, which find nothing). With stats()
    void lanes_prune() {
        if (!db.lanes_ok) return;
        int64_t lo = INT64_MAX;
        for (const char* tb : {"secs", "mins"}) lo = std::min(lo, db.scalar((std::string("SELECT IFNULL(MIN(t), ") + std::to_string(INT64_MAX) + ") FROM " + tb).c_str()));
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            // (as ids_prune: a unit archived whose file the list does not show yet counts as held; a file of this store
            // not readable now - its span unknown: nothing pruned)
            if (drop_pend_) lo = std::min(lo, drop_lo_);
            for (const auto& f : SH().files) {
                if (f.store != SH().store) continue;
                if (!f.ok || f.missing) return;
                if (f.recs + f.secs + f.mins > 0) lo = std::min(lo, f.t0);
            }
        }
        if (lo == INT64_MAX) {
            db.exec("DELETE FROM lanes");
            lane_open_.clear();
            if (!rb_gaps_.empty() && !rb_on_) {
                rb_gaps_.clear();
                rb_gaps_save();
            }
            return;
        }
        if (!rb_on_ && !rb_gaps_.empty() && rb_gaps_.front().first < lo) {
            std::vector<std::pair<int64_t, int64_t>> o;
            for (auto [a, b] : rb_gaps_)
                if (b > lo) o.push_back({std::max(a, lo), b});
            rb_gaps_.swap(o);
            rb_gaps_save();
        }
        snprintf(sql_, sizeof sql_, "DELETE FROM lanes WHERE t1 <= %lld", static_cast<long long>(lo));
        db.exec(sql_);
        for (auto it = lane_open_.begin(); it != lane_open_.end();) it = it->second.t1 <= lo ? lane_open_.erase(it) : std::next(it);
    }
    // the deleted tracks' runs (the delete's transaction)
    void lanes_drop(const std::vector<int64_t>& trs) {
        for (auto it = lane_open_.begin(); it != lane_open_.end();)
            it = std::find(trs.begin(), trs.end(), it->second.track) != trs.end() ? lane_open_.erase(it) : std::next(it);
        for (auto it = lane_dirty_.begin(); it != lane_dirty_.end();)
            it = std::find(trs.begin(), trs.end(), it->second.track) != trs.end() ? lane_dirty_.erase(it) : std::next(it);
        for (int64_t tr : trs) rb_open_.erase(tr);
        if (!db.lanes_ok) return;
        for (int64_t tr : trs) db.exec(("DELETE FROM lanes WHERE track=" + std::to_string(tr)).c_str());
    }
    // a decimator's runs (vfo -1: those whose decimator is not known) meeting [lo, hi): (track, a, b), a ascending
    struct LaneIv {
        int64_t track, a, b;
    };
    using TrackIvs = std::map<int64_t, std::vector<std::pair<int64_t, int64_t>>>;   // track -> disjoint [a, b), ascending
    std::vector<LaneIv> lane_runs(int vfo, int64_t lo, int64_t hi) {
        std::vector<LaneIv> v;
        if (!db.lanes_ok || hi <= lo) return v;
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db.db, "SELECT track, t0, t1 FROM lanes WHERE vfo=? AND t0>=? AND t0<? AND t1>? ORDER BY t0, id", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(q, 1, vfo);
            sqlite3_bind_int64(q, 2, lo - RUN_MAX_S);
            sqlite3_bind_int64(q, 3, hi);
            sqlite3_bind_int64(q, 4, lo);
            while (sqlite3_step(q) == SQLITE_ROW) v.push_back({sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2)});
        }
        if (q) sqlite3_finalize(q);
        return v;
    }
    // per track the runs' union clipped to [lo, hi): disjoint, ascending
    static std::map<int64_t, std::vector<std::pair<int64_t, int64_t>>> lane_by_track(const std::vector<LaneIv>& v, int64_t lo, int64_t hi) {
        std::map<int64_t, std::vector<std::pair<int64_t, int64_t>>> m;
        for (const auto& x : v) {
            const int64_t a = std::max(x.a, lo), b = std::min(x.b, hi);
            if (b > a) m[x.track].push_back({a, b});
        }
        for (auto& [tr, iv] : m) {
            std::sort(iv.begin(), iv.end());
            std::vector<std::pair<int64_t, int64_t>> o;
            for (const auto& p : iv)
                if (!o.empty() && p.first <= o.back().second) o.back().second = std::max(o.back().second, p.second);
                else o.push_back(p);
            iv.swap(o);
        }
        return m;
    }
    static bool in_ivs(const std::vector<std::pair<int64_t, int64_t>>& iv, int64_t t) {
        auto it = std::upper_bound(iv.begin(), iv.end(), std::make_pair(t, INT64_MAX));
        return it != iv.begin() && t < std::prev(it)->second;
    }
    static bool meets_ivs(const std::vector<std::pair<int64_t, int64_t>>& iv, int64_t a, int64_t b) {   // [a, b) meets one
        auto it = std::lower_bound(iv.begin(), iv.end(), std::make_pair(b, INT64_MIN));
        return it != iv.begin() && std::prev(it)->second > a;
    }
    // ---- the lanes' rebuild (docs "Lanes by decimator, a moments window"): a store written before the lanes (no
    // lanes_k) - everything before this start; chunks of an older program (above lanes_k) - their span. From the legacy
    // rows' decimator (recs.vfo) per minute of a track, the minutes it was recorded (mins, the archives' too): a minute
    // with frames of one decimator is its; a minute without frames between two of the same decimator, the track recorded
    // without a break, too; the rest (several decimators, no frames on one side) not known - vfo -1, the "earlier" lane.
    // An hour of the span a step on this thread (a few ms - ~100 ms an hour of four busy decimators' rows); a stop cuts
    // it short: done again at the next start (its runs src 1 replaced)
    bool rb_on_ = false;
    int64_t rb_lo_ = 0, rb_hi_ = 0, rb_k_ = 0, rb_at_ = 0, rb_n_ = 0;
    struct RbM {
        int64_t m;
        int attr;   // a decimator; -1 several; -2 no frames
    };
    std::map<int64_t, std::vector<RbM>> rb_open_;   // track -> its stretch of recorded minutes still open
    // (fix round 1, A3) the spans the rebuild could not read (an archive not readable then: its hour's rows not all
    // read) - meta lanes_gap "lo hi;lo hi..."; UNKNOWN in every lane answer ("--", ok false) until a rebuild of them
    // succeeds: tried again at every start and, while the receiver runs, when this store's files all read again
    // (at most every RB_RETRY_MS). While a rebuild runs, the part of its span not done yet is unknown too
    std::vector<std::pair<int64_t, int64_t>> rb_gaps_;
    bool rb_retry_ = false;          // (the rebuild running is a gaps' retry: the status' lanes stays)
    int64_t rb_try_ms_ = 0;
    // (fix round 3, C5) a retry that fails again waits twice as long, up to a day; the files' listing changed: from
    // RB_RETRY_MS again. Logged once per change of state (rb_quiet_: a failure already said)
    int64_t rb_wait_ms_ = 600000;
    uint64_t rb_sig_ = 0;
    bool rb_quiet_ = false;
    uint64_t rb_files_sig() {
        uint64_t h = 1469598103934665603ull;
        std::lock_guard<std::mutex> lk(SH().mu);
        for (const auto& f : SH().files) {
            if (f.store != SH().store) continue;
            for (const char c : f.name) h = (h ^ static_cast<uint8_t>(c)) * 1099511628211ull;
            h = (h ^ static_cast<uint64_t>((f.ok ? 1 : 0) | (f.missing ? 2 : 0))) * 1099511628211ull;
            h = (h ^ static_cast<uint64_t>(f.bytes)) * 1099511628211ull;   // (a file replaced)
        }
        return h;
    }
    static constexpr int64_t RB_RETRY_MS = 600000;
    void rb_gaps_save() {
        std::string g;
        for (const auto& [a, b] : rb_gaps_) g += (g.empty() ? "" : ";") + std::to_string(a) + " " + std::to_string(b);
        if (g.empty()) {
            db.exec("DELETE FROM meta WHERE key='lanes_gap'");
            return;
        }
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db.db, "INSERT OR REPLACE INTO meta(key, value) VALUES('lanes_gap', ?)", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, g.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(st);
        }
        if (st) sqlite3_finalize(st);
    }
    void rb_gaps_load() {
        rb_gaps_.clear();
        const std::string g = db.text("SELECT value FROM meta WHERE key='lanes_gap'");
        size_t p = 0;
        while (p < g.size()) {
            long long a = 0, b = 0;
            if (std::sscanf(g.c_str() + p, "%lld %lld", &a, &b) == 2 && b > a) rb_gaps_.push_back({a, b});
            const size_t q = g.find(';', p);
            if (q == std::string::npos) break;
            p = q + 1;
        }
        std::sort(rb_gaps_.begin(), rb_gaps_.end());
        // (fix round 3, C4) where the live writer recorded runs the lanes are known: a gap ends at its first live run
        // (none left: dropped) - such a span is never rebuilt or answered unknown
        std::vector<std::pair<int64_t, int64_t>> o;
        for (const auto& [a, b] : rb_gaps_) {
            snprintf(sql_, sizeof sql_, "SELECT MIN(t0) FROM lanes WHERE src=0 AND t0<%lld AND t1>%lld", static_cast<long long>(b), static_cast<long long>(a));
            const std::string m = db.text(sql_);
            const int64_t e = m.empty() ? b : std::min<int64_t>(b, std::strtoll(m.c_str(), nullptr, 10));
            if (e > a) o.push_back({a, e});
        }
        rb_gaps_.swap(o);
    }
    void rb_gap_add(int64_t a, int64_t b) {
        rb_gaps_.push_back({a, b});
        std::sort(rb_gaps_.begin(), rb_gaps_.end());
        std::vector<std::pair<int64_t, int64_t>> o;
        for (const auto& x : rb_gaps_)
            if (!o.empty() && x.first <= o.back().second) o.back().second = std::max(o.back().second, x.second);
            else o.push_back(x);
        rb_gaps_.swap(o);
    }
    // the gaps tried again while running: at most every RB_RETRY_MS, once every file of this store reads (the run loop)
    void rb_retry_tick() {
        if (rb_on_ || rb_gaps_.empty() || !db.db) return;
        if (const uint64_t sig = rb_files_sig(); sig != rb_sig_) {
            rb_sig_ = sig;
            rb_wait_ms_ = RB_RETRY_MS;
            rb_quiet_ = false;
        }
        if (steady_ms() - rb_try_ms_ >= rb_wait_ms_) {
            rb_try_ms_ = steady_ms();
            rb_plan_gaps(true);
        }
    }
    // where the rebuild's part not done yet starts: an hour before its position, or the oldest stretch still open (fix
    // round 2, B1: a decimator recording without a break keeps its stretch open - no run written for it yet - from
    // the stretch's first minute on)
    int64_t rb_unknown_lo() const {
        int64_t lo = floor_div(rb_at_, 3600) * 3600 - 3600;
        for (const auto& [tr, v] : rb_open_)
            if (!v.empty()) lo = std::min(lo, v.front().m);
        return std::max(rb_lo_, lo);
    }
    // [a, b) meets a span whose lanes are not known: a gap, or the rebuild's part not done yet
    bool lane_unknown(int64_t a, int64_t b) const {
        for (const auto& [x, y] : rb_gaps_)
            if (x < b && a < y) return true;
        if (rb_on_ && (rb_at_ < rb_hi_ || !rb_open_.empty())) {   // (fix round 3, B2: also after the last data step)
            const int64_t lo = rb_unknown_lo();
            if (lo < b && a < rb_hi_) return true;
        }
        return false;
    }
    // each unknown part of [a, b) to f(x, y)
    template <typename F> void lane_unknown_each(int64_t a, int64_t b, F f) const {
        for (const auto& [x, y] : rb_gaps_)
            if (x < b && a < y) f(std::max(a, x), std::min(b, y));
        if (rb_on_ && (rb_at_ < rb_hi_ || !rb_open_.empty())) {   // (fix round 3, B2: also after the last data step)
            const int64_t lo = rb_unknown_lo();
            if (lo < b && a < rb_hi_) f(std::max(a, lo), std::min(b, rb_hi_));
        }
    }
    // the gaps tried again (rb_plan's part): their hull rebuilt - false: none, or a file of this store not readable now
    bool rb_plan_gaps(bool need_files) {
        if (rb_gaps_.empty()) return false;
        if (need_files) {
            std::lock_guard<std::mutex> lk(SH().mu);
            for (const auto& f : SH().files)
                if (f.store == SH().store && (!f.ok || f.missing)) return false;
        }
        // (fix round 3, C4: each gap on its own, the oldest first - a hull over two would rebuild the live runs
        // between them)
        rb_lo_ = rb_gaps_.front().first;
        rb_hi_ = rb_gaps_.front().second;
        rb_k_ = lanes_k_;
        rb_at_ = floor_div(rb_lo_, 3600) * 3600;
        rb_gaps_.erase(rb_gaps_.begin());   // (what fails again comes back)
        rb_sig_ = rb_files_sig();
        snprintf(sql_, sizeof sql_, "DELETE FROM lanes WHERE src=1 AND t0>=%lld AND t0<%lld", static_cast<long long>(rb_lo_), static_cast<long long>(rb_hi_));
        db.exec("BEGIN");
        db.exec(sql_);
        // (" g": a gaps' retry - one cut short by a stop is resumed with the status' lanes kept: fix round 2, C6)
        snprintf(sql_, sizeof sql_, "INSERT OR REPLACE INTO meta(key, value) VALUES('lanes_rb', '%lld %lld %lld g')", static_cast<long long>(rb_lo_),
                 static_cast<long long>(rb_hi_), static_cast<long long>(rb_k_));
        db.exec(sql_);
        db.exec("COMMIT");
        rb_open_.clear();
        rb_n_ = 0;
        rb_on_ = true;
        rb_retry_ = true;
        rb_try_ms_ = steady_ms();
        if (!rb_quiet_) std::cout << "Bearing history: lanes by decimator - rebuilding the part not readable before" << std::endl;
        return true;
    }
    void rb_plan() {
        g_lanes_ready = false;   // (rb_plan_gaps: a retry keeps it)
        rb_on_ = false;
        rb_retry_ = false;
        if (!db.lanes_ok || !db.db) return;
        rb_gaps_load();
        const std::string lk = db.text("SELECT value FROM meta WHERE key='lanes_k'");
        const std::string rb = db.text("SELECT value FROM meta WHERE key='lanes_rb'");
        int64_t maxk = db.scalar("SELECT IFNULL(MAX(k), 0) FROM chunks");
        const arch::Record rec = arch::rec_copy();
        for (const auto& [seq, f] : rec.files)
            for (const auto& sg : f.segs) maxk = std::max(maxk, sg.k1);
        long long lo = 0, hi = 0, k = 0;
        bool retry = false;
        if (!rb.empty() && std::sscanf(rb.c_str(), "%lld %lld %lld", &lo, &hi, &k) == 3) {
            // (a rebuild cut short by a stop: done again - a gaps' retry as a retry: the lanes stay shown, the part
            // not done yet unknown in the answers)
            retry = rb.back() == 'g';
        } else if (lk.empty()) {
            lo = 0;
            hi = now_ms() / 1000;
            k = maxk;
        } else {
            const int64_t lkv = std::atoll(lk.c_str());
            if (maxk <= lkv) {
                g_lanes_ready = true;
                rb_plan_gaps(false);   // (a span not readable before: tried again at every start)
                return;
            }
            int64_t a = INT64_MAX, b = INT64_MIN;
            snprintf(sql_, sizeof sql_, "SELECT IFNULL(MIN(t_lo), %lld) FROM chunks WHERE k > %lld", static_cast<long long>(INT64_MAX), static_cast<long long>(lkv));
            a = std::min(a, db.scalar(sql_));
            snprintf(sql_, sizeof sql_, "SELECT IFNULL(MAX(t_hi), 0) FROM chunks WHERE k > %lld", static_cast<long long>(lkv));
            b = std::max(b, db.scalar(sql_));
            for (const auto& [seq, f] : rec.files)
                for (const auto& sg : f.segs)
                    if (!sg.leg && sg.k1 > lkv) a = std::min(a, sg.t0), b = std::max(b, sg.t1);
            if (a > b) {
                g_lanes_ready = true;
                rb_plan_gaps(false);
                return;
            }
            lo = a;
            hi = b + 1;
            k = maxk;
        }
        rb_lo_ = lo;
        rb_hi_ = hi;
        rb_k_ = k;
        {
            // (gaps inside the span rebuilt now: done with it - what fails again comes back)
            std::vector<std::pair<int64_t, int64_t>> o;
            for (const auto& [a, b] : rb_gaps_) {
                if (a < lo) o.push_back({a, std::min(b, static_cast<int64_t>(lo))});
                if (b > hi) o.push_back({std::max(a, static_cast<int64_t>(hi)), b});
            }
            rb_gaps_.swap(o);
        }
        // (from the oldest minute held - store or archives - in the range)
        int64_t oldest = db.scalar(("SELECT IFNULL(MIN(t), " + std::to_string(INT64_MAX) + ") FROM mins").c_str());
        {
            std::lock_guard<std::mutex> lkm(SH().mu);
            for (const auto& f : SH().files)
                if (f.store == SH().store && f.t0 > 0) oldest = std::min(oldest, f.t0);
        }
        rb_at_ = oldest == INT64_MAX ? hi : floor_div(std::max<int64_t>(lo, oldest), 3600) * 3600;   // (nothing held: nothing to read)
        snprintf(sql_, sizeof sql_, "DELETE FROM lanes WHERE src=1 AND t0>=%lld AND t0<%lld", lo, hi);
        db.exec("BEGIN");
        db.exec(sql_);
        snprintf(sql_, sizeof sql_, "INSERT OR REPLACE INTO meta(key, value) VALUES('lanes_rb', '%lld %lld %lld%s')", lo, hi, k, retry ? " g" : "");
        db.exec(sql_);
        db.exec("COMMIT");
        rb_open_.clear();
        rb_n_ = 0;
        rb_on_ = true;
        if (retry) {
            rb_retry_ = true;
            g_lanes_ready = true;
        }
        if (oldest != INT64_MAX && rb_at_ < rb_hi_) std::cout << "Bearing history: rebuilding which decimator recorded what (lanes) from the stored rows" << std::endl;
    }
    // a stretch's runs (attr filled) into out
    void rb_close(int64_t tr, std::vector<RbM>& v, std::vector<LaneIv>* out, std::vector<int>* vfos) {
        // (a minute without frames between two of the same decimator in the stretch: that one's)
        for (size_t i = 0; i < v.size(); i++) {
            if (v[i].attr != -2) continue;
            size_t j = i;
            while (j < v.size() && v[j].attr == -2) j++;
            const int a = i > 0 ? v[i - 1].attr : -1, b = j < v.size() ? v[j].attr : -1;
            for (size_t x = i; x < j; x++) v[x].attr = a >= 0 && a == b ? a : -1;
            i = j - 1;
        }
        for (size_t i = 0; i < v.size();) {
            size_t j = i;
            while (j + 1 < v.size() && v[j + 1].attr == v[i].attr) j++;
            int64_t a = std::max(v[i].m, rb_lo_);
            const int64_t b = std::min(v[j].m + 60, rb_hi_);
            while (a < b) {
                const int64_t e = std::min(b, a + RUN_MAX_S);
                out->push_back({tr, a, e});
                vfos->push_back(v[i].attr);
                a = e;
            }
            i = j + 1;
        }
        v.clear();
    }
    void rb_write(const std::vector<LaneIv>& out, const std::vector<int>& vfos) {
        if (out.empty()) return;
        sqlite3_stmt* st = nullptr;
        db.exec("BEGIN");
        // (fix round 1, A1: the ids from the one counter the live runs take theirs from - lane_next_; SQLite's own
        // would be ones the live writer gives out next, and its INSERT OR REPLACE would replace these)
        if (sqlite3_prepare_v2(db.db, "INSERT INTO lanes(id, vfo, track, t0, t1, src) VALUES(?,?,?,?,?,1)", -1, &st, nullptr) == SQLITE_OK) {
            for (size_t i = 0; i < out.size(); i++) {
                sqlite3_bind_int64(st, 1, lane_next_++);
                sqlite3_bind_int(st, 2, vfos[i]);
                sqlite3_bind_int64(st, 3, out[i].track);
                sqlite3_bind_int64(st, 4, out[i].a);
                sqlite3_bind_int64(st, 5, out[i].b);
                sqlite3_step(st);
                sqlite3_reset(st);
            }
            sqlite3_finalize(st);
        }
        db.exec("COMMIT");
        rb_n_ += static_cast<int64_t>(out.size());
    }
    void rb_step() {
        std::vector<LaneIv> out;
        std::vector<int> vfos;
        if (rb_at_ >= rb_hi_) {
            for (auto& [tr, v] : rb_open_) rb_close(tr, v, &out, &vfos);
            rb_open_.clear();
            rb_write(out, vfos);
            snprintf(sql_, sizeof sql_, "INSERT OR REPLACE INTO meta(key, value) VALUES('lanes_k', '%lld')", static_cast<long long>(std::max(rb_k_, lanes_k_)));
            db.exec("BEGIN");
            db.exec(sql_);
            db.exec("DELETE FROM meta WHERE key='lanes_rb'");
            rb_gaps_save();
            db.exec("COMMIT");
            lanes_k_ = std::max(rb_k_, lanes_k_);
            rb_on_ = false;
            g_lanes_ready = true;
            bool say = true;
            if (rb_retry_) {
                bool failed = false;
                for (const auto& [a, b] : rb_gaps_) failed = failed || (a < rb_hi_ && rb_lo_ < b);
                say = !(failed && rb_quiet_);
                if (failed) {
                    rb_wait_ms_ = std::min<int64_t>(2 * rb_wait_ms_, 86400000);
                    rb_quiet_ = true;
                } else {
                    rb_try_ms_ = steady_ms() - rb_wait_ms_;   // (the next gap at the next turn)
                    rb_wait_ms_ = RB_RETRY_MS;
                    rb_quiet_ = false;
                }
            }
            rb_retry_ = false;
            if (say)
                std::cout << "Bearing history: lanes by decimator rebuilt (" << rb_n_ << " runs" << (rb_gaps_.empty() ? "" : "; a part not readable: tried again later")
                          << ")" << std::endl;
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                mark_changed();
            }
            return;
        }
        const int64_t lo = floor_div(std::max(rb_at_, rb_lo_), 60) * 60, hi = std::min(rb_at_ + 3600, rb_hi_);
        rb_at_ += 3600;
        std::map<int64_t, std::map<int64_t, int>> mm;   // track -> minute -> attr
        auto put_m = [&](int64_t tr, int64_t m) { mm[tr].emplace(m, -2); };
        auto put_v = [&](int64_t tr, int64_t t_ms, int vfo) {
            const int64_t m = floor_div(floor_div(t_ms, 1000), 60) * 60;
            if (m < lo || m >= hi) return;
            auto [it, fresh] = mm[tr].emplace(m, vfo < 0 ? -1 : vfo);
            if (!fresh && it->second != vfo) it->second = it->second == -2 && vfo >= 0 ? vfo : -1;
        };
        const Seen seen = seen_of(db.db);
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db.db, "SELECT t, track FROM mins WHERE t>=? AND t<? AND nsec>0", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, lo);
            sqlite3_bind_int64(q, 2, hi);
            while (sqlite3_step(q) == SQLITE_ROW) put_m(sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 0));
        }
        if (q) sqlite3_finalize(q);
        q = nullptr;
        const bool okm = arch_each<arch::MinRow>(arch::T_MINS, -1, lo, hi - 1, [](const void* d, size_t n, int64_t t, std::vector<arch::MinRow>* o) { return arch::decode_mins(d, n, t, o, 0); },
                                                 [&](const arch::MinRow& x) {
                                                     if (x.nsec > 0 && x.t >= lo && x.t < hi) put_m(x.track, x.t);
                                                     return true;
                                                 }, seen);
        // (the legacy rows - frames: their minute recorded whatever its minute row says)
        if (sqlite3_prepare_v2(db.db, "SELECT t, track, vfo FROM recs WHERE t>=? AND t<?", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, lo * 1000);
            sqlite3_bind_int64(q, 2, hi * 1000);
            while (sqlite3_step(q) == SQLITE_ROW)
                put_v(sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 0), sqlite3_column_type(q, 2) == SQLITE_NULL ? -1 : sqlite3_column_int(q, 2));
        }
        if (q) sqlite3_finalize(q);
        const bool okr = arch_each<arch::RecRow>(arch::T_RECS, -1, lo * 1000, hi * 1000 - 1, arch::decode_recs, [&](const arch::RecRow& x) {
            put_v(x.track, x.t, x.vfo);
            return true;
        }, seen);
        if (!okm || !okr) {
            // (fix round 1, A3: an archive of this hour not readable - its minutes not all known: none of the hour is
            // taken; the stretches end before it; the hour kept to be rebuilt later, unknown until then)
            for (auto& [tr, v] : rb_open_) rb_close(tr, v, &out, &vfos);
            rb_open_.clear();
            rb_gap_add(lo, hi);
            rb_write(out, vfos);
            return;
        }
        // the minutes into their tracks' stretches; a stretch that does not reach this hour's end is complete
        for (auto& [tr, ms] : mm) {
            std::vector<RbM>& v = rb_open_[tr];
            for (const auto& [m, at] : ms) {
                if (!v.empty() && m != v.back().m + 60) rb_close(tr, v, &out, &vfos);
                v.push_back({m, at});
            }
        }
        for (auto it = rb_open_.begin(); it != rb_open_.end();) {
            if (it->second.empty() || it->second.back().m + 60 < hi) {
                rb_close(it->first, it->second, &out, &vfos);
                it = rb_open_.erase(it);
            } else {
                ++it;
            }
        }
        rb_write(out, vfos);
    }

    int64_t cur_k_ = 0, k_next_ = 1, k_start_ms_ = 0, cur_day_ = INT64_MIN;   // the chunk rows join (flush)
    bool drop_pend_ = false;                                                     // units archived, the list not read since (ids_prune)
    int64_t drop_lo_ = INT64_MAX, drop_ms_ = 0;
    uint64_t drop_ver_ = 0;
    std::set<int64_t> k_secs_;                                                  // its seconds so far
    int64_t k_bytes_ = 0;                                                       // its bytes so far (about)
    char sql_[400];

    bool id_k_new_ = false;   // (flush: a new chunk at the next write - S4)

    void drop_open() {
        // (the IDs' open pieces: written first with their lobes - F6 -, what still could not be written given up, counted)
        if (db.db && !sandbox && !pieces.empty()) flush_all_lobes();
        for (auto it = pieces.begin(); it != pieces.end();) it = ids_erase(it);
        ids_res_ = ids_pts_ = 0;
        dird.clear();
        secs.clear();
        mins.clear();
        ready.clear();
        ready_min.clear();
        ready_rec.clear();
    }

    // the start: the store opened (converted), the archives made to agree with it
    static constexpr int64_t OPEN_RETRY_MS = 10000;
    int64_t open_at_ = 0;
    bool begin() {
        open_at_ = steady_ms();
        if (!db.open()) {
            db.close();
            std::lock_guard<std::mutex> lk(SH().mu);
            SH().err = db.why.empty() ? std::string("cannot open ") + DB_FILE : db.why;
            mark_changed();
            return false;
        } else {
            if (db.fails > 0) {
                std::cout << "Bearing history: " << DB_FILE << " is open now" << std::endl;
                db.fails = 0;
                std::lock_guard<std::mutex> lk(SH().mu);
                SH().err.clear();
            }
            load();
            lane_load();
            k_next_ = std::max<int64_t>(1, std::atoll(db.text("SELECT value FROM meta WHERE key='k_next'").c_str()));
            // the archives agree with the store before anything reads them: a crash
            // between an archive's commit and the store's left a copy of rows the
            // store still holds - removed (bearing_rotate.hpp)
            std::string e;
            arch::listing_reset();   // (a start: the listing's memory is this store's meta, as in a new process)
            arch::known_load(db.text("SELECT value FROM meta WHERE key='arch_known'"));
            arch::rec_load(db.text("SELECT value FROM meta WHERE key='store'"), db.text("SELECT value FROM meta WHERE key='arch_files'"));   // (round 8: the record)
            std::string notice;
            const int rec = rot::recover(db.db, arch::dir_path(), &e, &notice);
            // (k_next: the store continues after the archives' chunks - recover() may have moved it)
            k_next_ = std::max<int64_t>(k_next_, std::atoll(db.text("SELECT value FROM meta WHERE key='k_next'").c_str()));
            // (2026-11-28: never a number the store's own chunks hold - a k_next read that failed is no 1)
            k_next_ = std::max<int64_t>(k_next_, std::atoll(db.text("SELECT IFNULL(MAX(k), 0) + 1 FROM chunks").c_str()));
            k_next_ = std::max<int64_t>(k_next_, std::atoll(db.text("SELECT IFNULL(MAX(k), 0) + 1 FROM idp").c_str()));
            g_kpos.store(k_next_ - 1);
            g_krenum.store(std::atoll(db.text("SELECT value FROM meta WHERE key='k_renum'").c_str()));
            if (rec >= 0) ids_stranded();
            if (!notice.empty()) {
                std::cout << "Bearing history: " << notice << std::endl;
                std::lock_guard<std::mutex> lk(SH().mu);
                SH().arch_notice = notice;
                mark_changed();
            } else if (rec > 0) {
                std::cout << "Bearing history: an interrupted rotation completed (the store's copy of " << rec << " archived part(s) removed)" << std::endl;
            }
            if (rec < 0) {
                // (incomplete - a file that may hold a cut rotation's segment can't be read now - or failed: nothing
                // is archived or deleted until a pass's recovery completes)
                std::cerr << "Bearing history: the archives could not be checked: " << e << " - the rotation waits" << std::endl;
                g_need_recover = true;
                std::lock_guard<std::mutex> lk(SH().mu);
                g_recover_why = e.empty() ? std::string("the store could not be read") : e;
            }
            publish_files();
            stats();
            rb_plan();   // (lanes by decimator: what is not known yet rebuilt - after the archives agree with the store)
            // the grace: limits other than those in force (lim_applied) - a page's change the grace
            // has not passed for (its running time so far counted on, plus FLUSH_MS the power may have
            // taken), or limits changed while the receiver was off (a new grace)
            bool aud_by_time = false;
            {
                // (as limits_text writes them now: a value kept with fewer decimals compares equal)
                auto norm = [](const std::string& t) {
                    Lims l;
                    return lims_parse(t, &l) ? lims_text(l) : t;
                };
                const std::string la = norm(db.text("SELECT value FROM meta WHERE key='lim_applied'")), lp = norm(db.text("SELECT value FROM meta WHERE key='lim_pending'"));
                const int64_t run = std::atoll(db.text("SELECT value FROM meta WHERE key='grace_run_ms'").c_str());
                const std::string now = limits_text();
                std::lock_guard<std::mutex> lk(g_gr_mu);
                g_gr = GraceState{};
                g_gr.last = steady_ms();
                g_gr.applied = la.empty() ? now : la;   // (a new store: in force at once)
                if (deletes_less(g_gr.applied, now)) g_gr.applied = now;   // (limits that delete less: at once)
                if (g_gr.applied != now) {
                    g_gr.on = true;
                    g_gr.pending = now;
                    g_gr.run_ms = lp == now ? run + FLUSH_MS : 0;
                }
                g_gr.dirty = true;
                // (W24: the audio's size limit not in force while By time is, or a grace between it and By size - known
                // before the audio store opens; its time cut comes with the first pass)
                Lims l;
                aud_by_time = lims_parse(g_gr.on ? looser_text(g_gr.applied, now) : now, &l) && (l.keep_h > 0 || l.amb < 0 || l.tot > 0);
            }
            baud::set_time_rule(aud_by_time, 0);
            tspec::set_time_rule(aud_by_time, 0);
            grace_count();
            // the store whose archives these are (a new store continues them - migrate3)
            {
                const std::string sid = db.text("SELECT value FROM meta WHERE key='store'");
                const std::string f = arch::dir_path() + "/" + STORE_ID_FILE;
                std::ifstream in(f);
                std::string have;
                std::getline(in, have);
                in.close();
                if (have != sid && !sid.empty()) {
                    std::ofstream o(f + ".tmp", std::ios::trunc);
                    o << sid << "\n";
                    o.close();
                    if (fs_replace(f + ".tmp", f) != 0) {
                        std::error_code ec;
                        std::filesystem::remove(f + ".tmp", ec);
                    }
                }
            }
            g_db_ready = true;
        }
        return true;
    }
    void run() {
        begin();
        flushed_ms = bounded_ms = steady_ms();
        while (!g_stop.load()) {
            std::deque<QF> fr;
            std::deque<QI> ir;
            std::deque<std::pair<uint64_t, DoaRecord>> rr;
            std::deque<std::function<void()>> js;
            int64_t t;
            {
                std::unique_lock<std::mutex> lk(q_mu);
                q_cv.wait_for(lk, std::chrono::milliseconds(200), [] { return !jobs.empty() || g_stop.load(); });
                fr.swap(qf);
                ir.swap(qi);
                g_qi_bytes = 0;
                rr.swap(qr);
                js.swap(jobs);
                swapped_seq = g_rec_seq;   // every row numbered up to this is taken below (or dropped)
                t = now_ms();
            }
            const int64_t ts = steady_ms();
            const bool sb = playback::active(), on = g_on.load();
            if (sb != sandbox) {
                // a debug playback / recording: nothing it brings is stored; its
                // frames leave the live rings when it ends
                if (sb) {
                    close(t, true);
                    flush_all_lobes();
                } else {
                    std::lock_guard<std::mutex> lk(live_mu);
                    live.clear();
                }
                drop_open();
                sandbox = sb;
                std::lock_guard<std::mutex> lk(SH().mu);
                SH().sandbox = sb;
                mark_changed();
            }
            if (on != was_on) {
                if (!on) {
                    close(t, true);
                    flush_all_lobes();
                    std::lock_guard<std::mutex> lk(live_mu);
                    live.clear();
                }
                was_on = on;
            }
            if (on && !sandbox && db.db && g_restored.load()) {
                for (const auto& f : fr)
                    if (!(f.flags & F_SANDBOX)) take(f);
                for (const auto& q : ir) take_id(q);
                for (auto& [q, r] : rr) take_rec(q, std::move(r));
                watch(t);
                close(t, false);
            }
            g_aud_progress.store(t);   // (the bearing audio's pairing: every row up to t is made - frames come CLOSE_LAG_MS late)
            if (ts - flushed_ms >= FLUSH_MS) {
                flush();
                flushed_ms = ts;
            }
            ids_retire(floor_div(t, 1000));
            if (ts - bounded_ms >= BOUND_MS) {
                stats_all();
                bounded_ms = ts;
            }
            back_step();
            // (a store that could not be opened - no room at the start, a file held: again, as the audio's and spectrum's)
            if (!db.db && !sandbox && ts - open_at_ >= OPEN_RETRY_MS) begin();
            // (lanes by decimator: the rebuild - steps of an hour of the span, ~100 ms of them a turn; not in a playback)
            if (!sandbox) rb_retry_tick();
            if (rb_on_ && !sandbox && db.db) {
                const int64_t s0 = steady_ms();
                while (rb_on_ && steady_ms() - s0 < 100) rb_step();
            }
            for (auto& j : js) run_job("worker", j, db.db);
        }
        close(now_ms(), true);
        if (!sandbox) flush_all_lobes();
        db.close();
    }
    // a write with every open piece's lobes in its row (a stop, a playback's start, the history switched off)
    void flush_all_lobes() {
        const Set1 g(&lb_all_);
        flush();
    }

    // ---- per-page queries --------------------------------------------------------
    int64_t track_of(int vfo) {
        std::lock_guard<std::mutex> lk(SH().mu);
        auto it = SH().vfo_track.find(vfo);
        return it == SH().vfo_track.end() ? 0 : it->second;
    }

    // (a segmented time axis, 2026-12-15) a segment of a segmented question: [a, b) s in n rows / columns
    struct Seg {
        int64_t a, b;
        int n;
    };
    // (the lanes' bearings) a histogram's cells taken instead of its message (hist_msg)
    struct CapQ {
        std::vector<float> cell;
        std::vector<double> onn;
        int64_t from = 0;
        uint32_t flags = 0;
        bool got = false;
    };
    CapQ* capq_ = nullptr;
    // the type 12 sub 1 message of a histogram (BRG_HIST_Q: a VFO's / a track's, an ID's own)
    std::string hist_msg(uint32_t req, int vfo, int64_t tr, int64_t t0, int64_t t1, int rows, int frame, bool from_secs, double bin, int north, int arr,
                         uint32_t hflags, std::vector<float>& cell, std::vector<float>& marg, const std::vector<double>& mon, const std::vector<double>& onn,
                         const std::vector<int>& snr, const std::vector<double>& covn, const std::vector<double>& covd,
                         const std::vector<uint8_t>* keep = nullptr, const int64_t* lane_from = nullptr) {
        // (the lanes' bearings, 2026-12-15: LANES' pk takes a lane's cells as computed - before the log scale - and no
        // message)
        if (capq_) {
            capq_->cell.swap(cell);
            capq_->onn = onn;
            capq_->from = lane_from ? *lane_from : t0;
            capq_->flags = hflags;
            capq_->got = true;
            return std::string();
        }
        float vmax = 0;
        for (int r = 0; r < rows; r++)
            for (int k = 0; k < BINS; k++) {
                const float v = cell[static_cast<size_t>(r) * BINS + k];
                vmax = std::max(vmax, v);
                marg[k] += v;
            }
        std::string m;
        m.reserve(64 + static_cast<size_t>(rows) * (BINS + 4) + BINS * 4 + 32);
        put<uint32_t>(m, BRG_HIST_BIN_TYPE);
        put<uint32_t>(m, 1);
        put<uint32_t>(m, req);
        put<int32_t>(m, vfo);
        put<int64_t>(m, tr);
        put<double>(m, static_cast<double>(t0));
        put<double>(m, static_cast<double>(t1));
        put<uint32_t>(m, static_cast<uint32_t>(rows));
        put<uint32_t>(m, BINS);
        put<float>(m, vmax);
        put<uint32_t>(m, from_secs ? 1 : 60);
        // north: the cells are bearings from north (as recorded: when most of the
        // span's seconds had a heading; relative: never; by a source: always)
        put<uint32_t>(m, frame == 1 ? 0 : frame >= 2 ? 1 : (north >= arr ? 1 : 0));
        // cells: 255 * log(1 + 4 v) / log(1 + 4 vmax), row 0 = the newest
        const double lmax = std::log1p(4.0 * vmax);
        // (keep: cells that stay visible - an ID's points: at least 1)
        for (size_t i = 0; i < cell.size(); i++) {
            long v = lmax > 0 ? std::lround(255.0 * std::log1p(4.0 * cell[i]) / lmax) : 0;
            if (keep && (*keep)[i] && v < 1) v = 1;
            m += static_cast<char>(v);
        }
        const double bs = from_secs ? bin : std::max(bin, 60.0);
        for (int r = 0; r < rows; r++) m += static_cast<char>(std::lround(255.0 * std::clamp(mon[r] / bs, 0.0, 1.0)));
        for (int r = 0; r < rows; r++) m += static_cast<char>(std::lround(255.0 * (mon[r] > 0 ? std::clamp(onn[r] / mon[r], 0.0, 1.0) : 0.0)));
        for (int r = 0; r < rows; r++) m += static_cast<char>(static_cast<int8_t>(std::clamp(snr[r], -128, 127)));
        for (int k = 0; k < BINS; k++) put<float>(m, marg[k]);
        // protocol 3: the trailer (an older page stops reading at the marginal)
        for (int r = 0; r < rows; r++)
            if (covd[r] > 0 && covn[r] < covd[r]) hflags |= 4;
        int64_t at1 = 0, trimmed = 0;
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            for (const auto& f : SH().files)
                if (f.ok && f.store == SH().store) at1 = std::max(at1, f.t1);
            trimmed = std::max<int64_t>(0, std::min(SH().trimmed_s, now_ms() / 1000));
        }
        put<uint32_t>(m, TRAILER_MAGIC);
        put<uint32_t>(m, static_cast<uint32_t>(frame));
        put<uint32_t>(m, hflags);
        put<double>(m, static_cast<double>(at1));
        put<double>(m, static_cast<double>(trimmed));
        for (int r = 0; r < rows; r++) m += static_cast<char>(covd[r] > 0 ? std::lround(255.0 * std::clamp(covn[r] / covd[r], 0.0, 1.0)) : 0);
        // (a lane's: where reading stopped - fix round 2, C3; after the trailer, which a page reads from the start
        // and checks with >=: an older page never sees it)
        if (lane_from) {
            put<uint32_t>(m, LANE_FROM_MAGIC);
            put<double>(m, static_cast<double>(*lane_from));
        }
        return m;
    }

    // BRG_HIST_Q: the time x bearing histogram (binary type 12 sub 1) in a bearing
    // frame (0 as recorded, 1 relative, 2 GPS course, 3 compass, 4 fixed), from
    // the store and this store's archives (protocol 3 trailer: docs)
    // (track_q > 0: a question by track - an earlier frequency; vfo -1 in the answer)
    // (lane >= 0, lanes by decimator: L<lane> - each second from the track the decimator was on then; the header's vfo
    // -1, track 0)
    std::string histogram(uint32_t req, int vfo, int64_t t0, int64_t t1, int rows, int frame, int64_t track_q = 0, int lane = -1) {
        if (lane >= 0) return lane_histogram(req, lane, t0, t1, rows, frame);
        flush();
        const int64_t tr = lane >= 0 ? 0 : track_q > 0 ? track_q : track_of(vfo);
        // the parts read: (track, a, b) - the track's [t0, t1), or the lane's runs
        std::vector<LaneIv> parts;
        if (lane >= 0) {
            for (const auto& [ptr, iv] : lane_by_track(lane_runs(lane, t0, t1), t0, t1))
                for (const auto& [a, b] : iv) parts.push_back({ptr, a, b});
        } else if (tr) {
            parts.push_back({tr, t0, t1});
        }
        std::set<std::pair<int64_t, int64_t>> mins_seen;   // (a lane: a minute meeting two runs on its track read once)
        int64_t cur_tr = 0;
        const double bin = static_cast<double>(t1 - t0) / rows;
        std::vector<float> cell(static_cast<size_t>(rows) * BINS, 0.f), marg(BINS, 0.f);
        std::vector<double> mon(rows, 0), onn(rows, 0), covn(rows, 0), covd(rows, 0);
        std::vector<int> snr(rows, -128);
        int north = 0, arr = 0;
        uint32_t hflags = 0;
        const bool from_secs = bin < 60;
        auto row_of = [&](double tc) { return static_cast<int>(std::floor((t1 - tc) / bin)); };
        float L[BINS];
        if (!parts.empty() && db.db) {
            if (from_secs) {
                auto take = [&](const arch::SecRow& x) {
                    if (x.arch) hflags |= 1;
                    const int r = row_of(x.t + 0.5);
                    if (r < 0 || r >= rows) return true;
                    snr[r] = std::max(snr[r], x.snr == arch::NONE ? -128 : x.snr);
                    mon[r] += 1;
                    if (!x.nf) return true;
                    onn[r] += 1;
                    (x.flags != arch::NONE && (x.flags & F_NORTH)) ? north++ : arr++;
                    if (x.lobe.size() != static_cast<size_t>(BINS)) return true;
                    covd[r] += x.nf;
                    if (!sec_frame(x, frame, L)) return true;
                    covn[r] += x.nf;
                    double tot = 0;
                    for (int k = 0; k < BINS; k++) tot += L[k];
                    if (!(tot > 0)) return true;
                    const double w = x.nf * (x.conf == arch::NONE ? 0 : x.conf) / 255.0 / tot;
                    float* c = &cell[static_cast<size_t>(r) * BINS];
                    for (int k = 0; k < BINS; k++) c[k] += static_cast<float>(w * L[k]);
                    return true;
                };
                for (const auto& pt : parts)
                    if (!each_sec(pt.track, pt.a, pt.b - 1, false, take)) hflags |= 2;
            } else {
                auto take = [&](const arch::MinRow& m) {
                    if (lane >= 0 && !mins_seen.insert({cur_tr, m.t}).second) return true;
                    if (m.arch) hflags |= 1;
                    const int r = row_of(m.t + 30.0);
                    if (r < 0 || r >= rows) return true;
                    snr[r] = std::max(snr[r], m.snr == arch::NONE ? -128 : m.snr);
                    mon[r] += m.nsec;
                    onn[r] += m.non;
                    const std::vector<uint8_t>& h = frame == 1 ? m.hraw : frame == 2 ? m.hgps : frame == 3 ? m.hcmp : frame == 4 ? m.hfix : m.hist;
                    const int nsrc = frame == 2 ? m.ngps : frame == 3 ? m.ncmp : frame == 4 ? m.nfix : m.nfr;
                    covd[r] += m.nfr;
                    if (h.size() != static_cast<size_t>(BINS)) return true;
                    covn[r] += std::clamp(nsrc == arch::NONE ? 0 : nsrc, 0, m.nfr);
                    float* c = &cell[static_cast<size_t>(r) * BINS];
                    for (int k = 0; k < BINS; k++)
                        if (h[k]) c[k] += static_cast<float>((std::exp2(h[k] / HIST_K) - 1) / HIST_S);
                    return true;
                };
                for (const auto& pt : parts) {
                    cur_tr = pt.track;
                    if (!each_min(pt.track, pt.a - 59, pt.b - 1, take, 1u << std::clamp(frame, 0, 4))) hflags |= 2;
                }
                // is the track's history north-referenced? (a look at its newest seconds)
                sqlite3_stmt* q = nullptr;
                if (sqlite3_prepare_v2(db.db, "SELECT flags FROM secs WHERE t>=? AND t<? AND track=? AND nf>0 LIMIT 200", -1, &q,
                                       nullptr) == SQLITE_OK) {
                    for (const auto& pt : parts) {
                        if (north + arr >= 200) break;
                        sqlite3_bind_int64(q, 1, pt.a);
                        sqlite3_bind_int64(q, 2, pt.b);
                        sqlite3_bind_int64(q, 3, pt.track);
                        while (sqlite3_step(q) == SQLITE_ROW) (sqlite3_column_int(q, 0) & F_NORTH) ? north++ : arr++;
                        sqlite3_reset(q);
                    }
                    sqlite3_finalize(q);
                }
                // none of the span in the store (it is archived): the vote from the archives' seconds
                if (north + arr == 0) {
                    int n = 0;
                    for (const auto& pt : parts) {
                        if (n >= 200) break;
                        each_sec(pt.track, pt.a, pt.b - 1, true, [&](const arch::SecRow& x) {
                            (x.flags != arch::NONE && (x.flags & F_NORTH)) ? north++ : arr++;
                            return ++n < 200;
                        }, true);
                    }
                }
            }
        }
        return hist_msg(req, vfo, tr, t0, t1, rows, frame, from_secs, bin, north, arr, hflags, cell, marg, mon, onn, snr, covn, covd);
    }

    // ---- (fix round 1, A2) a lane's BRG_HIST_Q / _AT: every track of the lane read ONCE a slab over the hull of the
    // lane's runs on it (filtered by the runs), newest slab first, within LANE_READ_MAX (each row counted as read; a
    // slab's first row read whatever it costs - the first slab always whole). A slab not read whole is not used: the
    // answer is the newest part of the span, whole, and nothing older (from: where it is complete). Before, every run was
    // a reading of its own (a listing, the files opened, the same archive block decoded again a run)
    // f(track, row): the lane's rows (seconds: the runs' seconds of each track); commit(): the slab was read whole.
    // Returns the second from which everything was given (t0: all); *bad: something not readable
    template <typename FR, typename FC>
    int64_t lane_rows_secs(const TrackIvs& bt, int64_t t0, int64_t t1, bool frames_only, int64_t slab, FR f, FC commit, bool* bad) {
        bool first = true;
        for (int64_t hi = t1; hi > t0; hi -= slab) {
            const int64_t lo = std::max(t0, hi - slab);
            bool lim = false;
            for (const auto& [tr, iv] : bt) {
                if (!meets_ivs(iv, lo, hi)) continue;
                const int64_t a = std::max(lo, iv.front().first), b = std::min(hi, iv.back().second);
                if (b <= a) continue;
                const bool ok = each_sec(tr, a, b - 1, frames_only, [&, trk = tr, ivp = &iv](const arch::SecRow& x) {
                    if (!rd_take(static_cast<int64_t>(x.lobe.size()) + 48, first)) {
                        lim = true;
                        return false;
                    }
                    if (in_ivs(*ivp, x.t)) f(trk, x);
                    return true;
                });
                if (!ok) *bad = true;
                if (lim) break;
            }
            if (lim) return hi;
            commit();
            first = false;   // (the first slab read whole whatever it costs)
        }
        return t0;
    }
    // the minutes (start in [t0 - 59, t1)) meeting a run of the lane on their track - each once
    template <typename FR, typename FC>
    int64_t lane_rows_mins(const TrackIvs& bt, int64_t t0, int64_t t1, unsigned frames, int64_t slab, FR f, FC commit, bool* bad) {
        bool first = true;
        const int64_t m0 = t0 - 59;
        // (fix round 2, C2: the first slab - read whatever it costs - at most a day; the others slab long)
        for (int64_t hi = t1, lo = 0; hi > m0; hi = lo) {
            lo = std::max(m0, hi - (first ? std::min<int64_t>(slab, 86400) : slab));
            if (lo - m0 < 60) lo = m0;   // (the minutes started before t0 with the slab before them: the oldest row whole)
            bool lim = false;
            for (const auto& [tr, iv] : bt) {
                if (!meets_ivs(iv, lo, hi + 60)) continue;
                const int64_t a = std::max(lo, iv.front().first - 59), b = std::min(hi, iv.back().second);
                if (b <= a) continue;
                const bool ok = each_min(tr, a, b - 1, [&, trk = tr, ivp = &iv](const arch::MinRow& x) {
                    const int64_t n = static_cast<int64_t>(x.hist.size() + x.hraw.size() + x.hgps.size() + x.hcmp.size() + x.hfix.size()) + 48;
                    if (!rd_take(n, first)) {
                        lim = true;
                        return false;
                    }
                    if (x.t >= lo && x.t < hi && meets_ivs(*ivp, x.t, x.t + 60)) f(trk, x);
                    return true;
                }, frames);
                if (!ok) *bad = true;
                if (lim) break;
            }
            // (fix round 3, C3: a minute is in the row of its middle - a minute started in [hi - 30, hi), not read,
            // lies in rows newer than hi: from = hi + 30)
            if (lim) return std::min(t1, std::max(t0, hi + 30));
            commit();
            first = false;
        }
        return t0;
    }
    // BRG_HIST_Q of a lane (L<lane>): as a track's (vfo -1, track 0), each second from the track the decimator was on
    // then. Cut by LANE_READ_MAX: flag 16, rows from the newest down to `from` whole, older rows empty (as an ID's);
    // flag 2 also when a part of the span has lanes not known (fix round 1, A3)
    std::string lane_histogram(uint32_t req, int lane, int64_t t0, int64_t t1, int rows, int frame) {
        flush();
        const TrackIvs bt = lane_by_track(lane_runs(lane, t0 - 60, t1), t0 - 60, t1);
        const double bin = static_cast<double>(t1 - t0) / rows;
        const bool from_secs = bin < 60;
        std::vector<float> cell(static_cast<size_t>(rows) * BINS, 0.f), marg(BINS, 0.f);
        std::vector<double> mon(rows, 0), onn(rows, 0), covn(rows, 0), covd(rows, 0);
        std::vector<int> snr(rows, -128);
        // (a slab's part, added once the slab was read whole)
        std::vector<float> tcell(cell.size(), 0.f);
        std::vector<double> tmon(rows, 0), tonn(rows, 0), tcovn(rows, 0), tcovd(rows, 0);
        std::vector<int> tsnr(rows, -128);
        std::set<int> touched;
        int north = 0, arr = 0, tnorth = 0, tarr = 0;
        uint32_t hflags = 0, thflags = 0;
        bool bad = false;
        auto row_of = [&](double tc) { return static_cast<int>(std::floor((t1 - tc) / bin)); };
        auto commit = [&] {
            for (int r : touched) {
                for (int k = 0; k < BINS; k++) {
                    cell[static_cast<size_t>(r) * BINS + k] += tcell[static_cast<size_t>(r) * BINS + k];
                    tcell[static_cast<size_t>(r) * BINS + k] = 0;
                }
                mon[r] += tmon[r];
                onn[r] += tonn[r];
                covn[r] += tcovn[r];
                covd[r] += tcovd[r];
                snr[r] = std::max(snr[r], tsnr[r]);
                tmon[r] = tonn[r] = tcovn[r] = tcovd[r] = 0;
                tsnr[r] = -128;
            }
            touched.clear();
            north += tnorth;
            arr += tarr;
            tnorth = tarr = 0;
            hflags |= thflags;
            thflags = 0;
        };
        float L[BINS];
        int64_t from = t0;
        rd_begin(LANE_READ_MAX);
        if (!bt.empty() && db.db) {
            if (from_secs) {
                from = lane_rows_secs(bt, t0, t1, false, 3600, [&](int64_t, const arch::SecRow& x) {
                    if (x.t < t0 || x.t >= t1) return;
                    if (x.arch) thflags |= 1;
                    const int r = row_of(x.t + 0.5);
                    if (r < 0 || r >= rows) return;
                    touched.insert(r);
                    tsnr[r] = std::max(tsnr[r], x.snr == arch::NONE ? -128 : x.snr);
                    tmon[r] += 1;
                    if (!x.nf) return;
                    tonn[r] += 1;
                    (x.flags != arch::NONE && (x.flags & F_NORTH)) ? tnorth++ : tarr++;
                    if (x.lobe.size() != static_cast<size_t>(BINS)) return;
                    tcovd[r] += x.nf;
                    if (!sec_frame(x, frame, L)) return;
                    tcovn[r] += x.nf;
                    double tot = 0;
                    for (int k = 0; k < BINS; k++) tot += L[k];
                    if (!(tot > 0)) return;
                    const double w = x.nf * (x.conf == arch::NONE ? 0 : x.conf) / 255.0 / tot;
                    float* c = &tcell[static_cast<size_t>(r) * BINS];
                    for (int k = 0; k < BINS; k++) c[k] += static_cast<float>(w * L[k]);
                }, commit, &bad);
            } else {
                from = lane_rows_mins(bt, t0, t1, 1u << std::clamp(frame, 0, 4), std::max<int64_t>(86400, (t1 - t0 + 7) / 8), [&](int64_t, const arch::MinRow& m) {
                    if (m.arch) thflags |= 1;
                    const int r = row_of(m.t + 30.0);
                    if (r < 0 || r >= rows) return;
                    touched.insert(r);
                    tsnr[r] = std::max(tsnr[r], m.snr == arch::NONE ? -128 : m.snr);
                    tmon[r] += m.nsec;
                    tonn[r] += m.non;
                    const std::vector<uint8_t>& h = frame == 1 ? m.hraw : frame == 2 ? m.hgps : frame == 3 ? m.hcmp : frame == 4 ? m.hfix : m.hist;
                    const int nsrc = frame == 2 ? m.ngps : frame == 3 ? m.ncmp : frame == 4 ? m.nfix : m.nfr;
                    tcovd[r] += m.nfr;
                    if (h.size() != static_cast<size_t>(BINS)) return;
                    tcovn[r] += std::clamp(nsrc == arch::NONE ? 0 : nsrc, 0, m.nfr);
                    float* c = &tcell[static_cast<size_t>(r) * BINS];
                    for (int k = 0; k < BINS; k++)
                        if (h[k]) c[k] += static_cast<float>((std::exp2(h[k] / HIST_K) - 1) / HIST_S);
                }, commit, &bad);
                // is the history north-referenced? (a look at the newest seconds of its tracks in the store)
                sqlite3_stmt* q = nullptr;
                if (sqlite3_prepare_v2(db.db, "SELECT t, flags FROM secs WHERE t>=? AND t<? AND track=? AND nf>0 ORDER BY t DESC LIMIT 200", -1, &q, nullptr) == SQLITE_OK) {
                    for (const auto& [tr, iv] : bt) {
                        if (north + arr >= 200) break;
                        sqlite3_bind_int64(q, 1, std::max(from, iv.front().first));
                        sqlite3_bind_int64(q, 2, std::min(t1, iv.back().second));
                        sqlite3_bind_int64(q, 3, tr);
                        while (sqlite3_step(q) == SQLITE_ROW)
                            if (in_ivs(iv, sqlite3_column_int64(q, 0))) (sqlite3_column_int(q, 1) & F_NORTH) ? north++ : arr++;
                        sqlite3_reset(q);
                    }
                    sqlite3_finalize(q);
                }
                // (none in the store - archived: the archives' minutes said nothing of it; as recorded = from north when
                // most of what was read is - unknown: relative, as a track's with no seconds)
            }
        }
        const bool cut = rd_end() || from > t0;
        if (cut) {
            hflags |= 16;
            // (rows older than `from` empty: what a cut slab left is not used - the commit never ran for it)
        }
        if (bad || lane_unknown(t0, t1)) hflags |= 2;
        return hist_msg(req, -1, 0, t0, t1, rows, frame, from_secs, bin, north, arr, hflags, cell, marg, mon, onn, snr, covn, covd, nullptr, &from);
    }
    // BRG_HIST_AT of a lane: the second whose lobe is strongest at b (b < 0: the one nearest the middle) among the lane's
    // seconds in [t0, t1], read newest slab first within LANE_READ_MAX (and 50,000 seconds looked at): "cut" true =
    // the best of the newest part read; "ok" false = something not readable / lanes not known there (fix round 1, A2)
    std::string lane_at(uint32_t req, int lane, int64_t t0, int64_t t1, double b, int frame, bool with_ids) {
        flush();
        const TrackIvs bt = lane_by_track(lane_runs(lane, t0, t1 + 1), t0, t1 + 1);
        const double mid = 0.5 * (t0 + t1);
        double best = -1, sbest = -1;
        arch::SecRow bx, sbx;
        int64_t ftr = 0, sftr = 0;
        bool found = false, sfound = false, bad = false, capped = false;
        size_t seen = 0;
        float L[BINS];
        rd_begin(LANE_READ_MAX);
        int64_t from = t0;
        if (!bt.empty() && db.db)
            from = lane_rows_secs(bt, t0, t1 + 1, true, 3600, [&](int64_t trk, const arch::SecRow& x) {
                if (capped || !x.nf || x.lobe.size() != static_cast<size_t>(BINS) || x.t < t0 || x.t > t1) return;
                if (++seen > 50000) {
                    capped = true;
                    return;
                }
                double score;
                if (b >= 0) {
                    if (!sec_frame(x, frame, L)) return;
                    float mx = 0;
                    for (int d = -2; d <= 2; d++) mx = std::max(mx, L[(static_cast<int>(std::lround(b)) + d + 720) % BINS]);
                    score = std::lround(mx) * ((x.conf == arch::NONE ? 0 : x.conf) + 1) - 1e-6 * std::fabs(x.t - mid);
                } else {
                    score = 1e9 - std::fabs(x.t - mid);
                }
                if (score < sbest || (score == sbest && sfound && x.t >= sbx.t)) return;   // (a tie: the older, as a track's)
                sbest = score;
                sbx = x;
                sftr = trk;
                sfound = true;
            }, [&] {
                if (sfound && (sbest > best || (sbest == best && found && sbx.t < bx.t))) {
                    best = sbest;
                    bx = sbx;
                    ftr = sftr;
                    found = true;
                }
                sfound = false;
                sbest = -1;
            }, &bad);
        const bool cut = rd_end() || from > t0 || capped;
        const bool ok = !bad && !lane_unknown(t0, t1 + 1);
        std::ostringstream o;
        o << "{\"brg_hist_at\":{\"req\":" << req << ",\"vfo\":-1,\"h\":\"L" << lane << "\",\"track\":" << (found ? ftr : 0);
        if (found) at_json(o, bx, ftr);
        else o << ",\"found\":false";
        o << ",\"cut\":" << (cut ? "true" : "false") << ",\"ok\":" << (ok ? "true" : "false");
        if (with_ids) o << moment_ids(found ? ftr : 0, t0, t1, frame);
        o << "}}";
        return o.str();
    }
    // BRG_HIST_AT: the stored second in [t0, t1] whose lobe - in the frame - is
    // strongest at the bearing b (b < 0: the one nearest the middle); the lobe
    // sent as recorded + every heading of that second (the page turns it)
    // a moment answer's second (BRG_HIST_AT, _ATS): from "found" to "hdgs", and where the station was ("pos": the
    // second's own position - lat / lon as before, in an object - null when not known)
    void at_json(std::ostream& o, const arch::SecRow& x, int64_t tr) {
        double mhz = 0;
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            auto it = SH().tracks.find(tr);
            if (it != SH().tracks.end()) mhz = it->second.freq / 1e6;
        }
        const int fl = x.flags == arch::NONE ? 0 : x.flags;
        const bool pos = x.lat != arch::NONE && x.lon != arch::NONE;
        const bool hdgv = x.hdg != arch::NONE;
        o << ",\"found\":true,\"t\":" << x.t << ",\"mhz\":" << num(mhz, 4) << ",\"nf\":" << x.nf
          << ",\"conf\":" << num((x.conf == arch::NONE ? 0 : x.conf) / 255.0, 2) << ",\"peak\":" << num((x.pk == arch::NONE ? 0 : x.pk) / 100.0, 2)
          << ",\"north\":" << ((fl & F_NORTH) ? "true" : "false") << ",\"static\":" << ((fl & F_STATIC) ? "true" : "false")
          << ",\"hdg_ok\":" << ((fl & F_HDG_OK) ? "true" : "false") << ",\"hdg\":" << (hdgv ? num(x.hdg / 100.0, 2) : "null")
          << ",\"lat\":" << (pos ? num(x.lat / 1e7, 7) : "null") << ",\"lon\":" << (pos ? num(x.lon / 1e7, 7) : "null")
          << ",\"snr\":" << (x.snr != arch::NONE && x.snr > -128 ? std::to_string(x.snr) : "null") << ",\"lobe\":\"" << b64(x.lobe.data(), BINS) << "\""
          << ",\"arch\":" << (x.arch ? "true" : "false") << ",\"hdgs\":" << hdgs_json(x) << ",\"pos\":";
        if (pos) o << "{\"lat\":" << num(x.lat / 1e7, 7) << ",\"lon\":" << num(x.lon / 1e7, 7) << "}";
        else o << "null";
    }
    // (lane >= 0, lanes by decimator: L<lane> - the seconds of its runs; vfo -1, "h", track / mhz those of the second
    // found - 0 when none)
    std::string lobe_at(uint32_t req, int vfo, int64_t t0, int64_t t1, double b, int frame, int64_t track_q = 0, bool with_ids = false, int lane = -1) {
        if (lane >= 0) return lane_at(req, lane, t0, t1, b, frame, with_ids);
        flush();
        int64_t tr = lane >= 0 ? 0 : track_q > 0 ? track_q : track_of(vfo);
        std::vector<LaneIv> parts;
        if (lane >= 0) {
            for (const auto& [ptr, iv] : lane_by_track(lane_runs(lane, t0, t1 + 1), t0, t1 + 1))
                for (const auto& [a, bb] : iv) parts.push_back({ptr, a, bb});
        } else if (tr) {
            parts.push_back({tr, t0, t1 + 1});
        }
        std::ostringstream o;
        bool found = false;
        int64_t ftr = tr;
        std::ostringstream body;
        if (!parts.empty() && db.db) {
            const double mid = 0.5 * (t0 + t1);
            double best = -1;
            arch::SecRow bxr;
            const arch::SecRow* bx = nullptr;
            float L[BINS];
            size_t seen = 0;
            int64_t cur = 0;
            auto take = [&](const arch::SecRow& x) {
                if (!x.nf || x.lobe.size() != static_cast<size_t>(BINS)) return true;
                if (++seen > 50000) return false;   // (as before: at most 50,000 seconds looked at)
                double score;
                if (b >= 0) {
                    if (!sec_frame(x, frame, L)) return true;   // (that heading unknown then: not a candidate)
                    float mx = 0;
                    for (int d = -2; d <= 2; d++) mx = std::max(mx, L[(static_cast<int>(std::lround(b)) + d + 720) % BINS]);
                    score = std::lround(mx) * ((x.conf == arch::NONE ? 0 : x.conf) + 1) - 1e-6 * std::fabs(x.t - mid);
                } else {
                    score = 1e9 - std::fabs(x.t - mid);
                }
                if (score <= best) return true;
                best = score;
                bxr = x;
                bx = &bxr;
                ftr = cur;
                return true;
            };
            // in time order as far as it goes: the archives (older) first, then the
            // store - the 50,000 seconds looked at are the oldest of the row, as before
            for (const auto& pt : parts) {
                if (seen > 50000) break;
                cur = pt.track;
                each_sec(pt.track, pt.a, pt.b - 1, true, take);
            }
            if (bx) {
                found = true;
                at_json(body, *bx, ftr);
            }
        }
        // (track: the history asked about - the VFO's track then, or the one named; a lane's: the second found's)
        if (lane >= 0) o << "{\"brg_hist_at\":{\"req\":" << req << ",\"vfo\":-1,\"h\":\"L" << lane << "\",\"track\":" << (found ? ftr : 0);
        else o << "{\"brg_hist_at\":{\"req\":" << req << ",\"vfo\":" << vfo << ",\"track\":" << tr;
        if (found) o << body.str();
        else o << ",\"found\":false";
        if (with_ids) o << moment_ids(lane >= 0 ? (found ? ftr : 0) : tr, t0, t1, frame);
        o << "}}";
        return o.str();
    }
    // ---- IDs in the history: the pages' questions (docs "IDs in the history") -----------------
    // every ID piece of track tr with its minute in [lo, hi] to f (false: stop), the NEWEST minute first (fix round
    // 2, S3: under the read limit the newest part of the span is answered - a live view keeps its newest rows):
    // heads decoded; the points of the IDs in want (nullptr: every ID) when need(piece) says so, else with keep the
    // points' blob as it is (DPiece::blob). false: an archive could not be read (its pieces are missing)
    // A key's rows (track, minute: a second can be in two - the chunk changed within the minute, a restart, a
    // write that failed) reach f as ONE piece, as one row would hold them (bids::combine: every ID's points decoded):
    // the store's rows and the archives' blocks are read as one stream, newest first (the store's rows by t
    // descending, the blocks by their newest minute descending); a minute goes to f once no source left unread can
    // hold it. A question reads at most ID_READ_MAX bytes (rd_begin; each row / block counted BEFORE it is read):
    // where the next one would pass it, reading stops (rd_cut_) - f has had every minute newer than what was not
    // read, complete, and nothing older (from: the oldest minute it may hold, lo when nothing was cut)
    int64_t rd_left_ = INT64_MAX, rd_bytes_ = 0;   // (rd_bytes_: what the last question read - its tests)
    bool rd_cut_ = false;
    // (fix round 2, G2) what the last question read, by kind - its tests and the doc's costs
    enum RdKind { RD_SEC_ROWS, RD_SEC_QUERIES, RD_MIN_ROWS, RD_AR_MIN_BYTES, RD_AR_SEC_BYTES, RD_AR_SEC_ROWS, RD_HEAD_BYTES, RD_PTS_BYTES, RD_AR_ID_BYTES, RD_KINDS };
    int64_t rd_n_[RD_KINDS] = {};
    // (a segmented time axis, 2026-12-15) a segmented question's segments share ONE read bound: each segment's reading
    // begins with at most what is left of it (rd_cap_; INT64_MAX otherwise - every other question as before), and
    // rd_total_ counts what every reading took (never reset by rd_begin)
    int64_t rd_cap_ = INT64_MAX, rd_total_ = 0;
    void rd_begin(int64_t limit = ID_READ_MAX) {
        rd_left_ = std::min(limit, rd_cap_);
        rd_cut_ = false;
        rd_bytes_ = 0;
        for (auto& x : rd_n_) x = 0;
    }
    // (fix round 1, F1) a question's archive files: each opened once whatever its readers (each_heard_min, sec_mask,
    // each_piece_x) while a NavFiles of the question lives; without one each reader opens its own
    // (review fix: the files themselves in the question's QFiles - shared with the memo's reading, at most QFILES_MAX
    // held open; a reader keeps its reference to a file while it reads it)
    struct NavFiles {
        QFilesOn qf;
        explicit NavFiles(Worker*) {}
    };
    // fi's file opened (with its skip set): from the question's set, or a new one. nullptr: not readable - said here
    // (once a question)
    std::shared_ptr<arch::File> qfile(const arch::FileInfo& fi) {
        if (t_qf) return t_qf->get(fi);
        auto af = std::make_shared<arch::File>();
        std::string oe;
        if (!af->open(arch::dir_path() + "/" + fi.name, true, &oe)) {
            read_fail(fi.name, af->last_rc(), oe);
            return nullptr;
        }
        af->set_skip(fi.skip);
        return af;
    }
    bool rd_end() {
        rd_left_ = INT64_MAX;
        return rd_cut_;
    }
    // n bytes to read: within the limit (counted), or not (the question is cut there). force (fix round 2, G1): read
    // whatever it costs - a step's first unit (the reading's first key, the first minute given): counted, and the
    // limit then passed cuts the reading at the next unit - so a step always gets past where it started
    bool rd_take(int64_t n, bool force = false) {
        if (n > rd_left_ && !force) {
            rd_cut_ = true;
            return false;
        }
        rd_left_ -= n;
        rd_bytes_ += n;
        rd_total_ += n;
        return true;
    }
    // (an ID on every frequency, 2026-12-06) the minute hook: every piece of one minute - of all the tracks read -
    // before any of them goes to f, heads decoded; it may set want_pts on the pieces whose points the reader wants
    // (its need() then says so). With a hook a store row's points are read only for the pieces need() names (a
    // point query each, counted then) - a reader that decides from a minute's heads of several tracks
    using MinHook = std::function<void(std::vector<bids::DPiece*>&)>;
    // (an X handle's reading: an ID is its text AND its plugin - the pieces carry each ID's plugin; while an X question
    // runs, each_piece_x hides the entries of the text under another plugin from its readers: their tid emptied, so
    // no reader matches them and their points are not decoded. An I handle stays the text on its track)
    std::string xpl_;
    bool xpl_on_ = false;
    struct XPlugin {
        Worker* w;
        XPlugin(Worker* w_, const std::string& p, bool on = true) : w(w_) {
            w->xpl_ = p;
            w->xpl_on_ = on;
        }
        ~XPlugin() { w->xpl_on_ = false; }
    };
    template <typename N, typename F>
    bool each_piece(int64_t tr, int64_t lo, int64_t hi, const std::set<std::string>* want, N need, F f, bool keep = false, int64_t* from = nullptr) {
        return each_piece_x(std::vector<int64_t>{tr}, lo, hi, want, need, f, keep, from, false, nullptr);
    }
    // each_piece of several tracks at once (the X handle: an ID on every frequency) and in either direction: the
    // pieces of the tracks trs with their minute in [lo, hi], a minute at a time - every track's piece of a minute
    // before any of the next - the newest minute first, or (asc) the oldest first. The read limit counts what all the
    // tracks read together; under it the answer is the part of the span from its start in reading order (the newest
    // end, or with asc the oldest) up to the stop, complete, nothing beyond: from = the last minute it may hold (desc:
    // the oldest - lo when nothing was cut; asc: the newest - hi). One track, desc, no hook: each_piece as before
    template <typename N, typename F>
    bool each_piece_x(const std::vector<int64_t>& trs, int64_t lo, int64_t hi, const std::set<std::string>* want, N need, F f, bool keep, int64_t* from, bool asc,
                      const MinHook* hook) {
        const Seen seen = seen_of(db.db);
        bool ok = true, stop = false;
        const int64_t NONE_T = asc ? INT64_MAX : INT64_MIN;
        auto first_of = [asc](int64_t a, int64_t b) { return asc ? a < b : a > b; };   // a is read before b
        if (from) *from = asc ? hi : lo;
        if (trs.empty()) return true;
        const std::set<int64_t> trset(trs.begin(), trs.end());
        // the store's keys (track, minute) with several rows
        std::set<std::pair<int64_t, int64_t>> sev;
        {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db.db, "SELECT t FROM idp WHERE track=? AND t>=? AND t<=? GROUP BY t HAVING COUNT(*) > 1", -1, &q, nullptr) != SQLITE_OK) return false;
            for (int64_t tr : trset) {
                sqlite3_bind_int64(q, 1, tr);
                sqlite3_bind_int64(q, 2, lo);
                sqlite3_bind_int64(q, 3, hi);
                while (sqlite3_step(q) == SQLITE_ROW) sev.insert({tr, sqlite3_column_int64(q, 0)});
                sqlite3_reset(q);
            }
            sqlite3_finalize(q);
        }
        struct Held {
            bids::DPiece d;
            std::string pts;
            int kind = 0;       // 0: its points' blob in pts (an archive piece, a store row of several); 1: final (a store row
                                // read as need() / keep asked); 2: a store row whose points are not read yet (a hook)
            int64_t pn = 0;     // (kind 2: its points' bytes)
        };
        // a store row's points (kind 2, and the rows of several with a hook)
        sqlite3_stmt* getp = nullptr;
        auto get_pts = [&](const Held& h, std::string* out) {
            if (!getp && sqlite3_prepare_v2(db.db, "SELECT pts FROM idp WHERE t=? AND track=? AND k=?", -1, &getp, nullptr) != SQLITE_OK) return false;
            sqlite3_bind_int64(getp, 1, h.d.t0);
            sqlite3_bind_int64(getp, 2, h.d.track);
            sqlite3_bind_int64(getp, 3, h.d.k);
            bool got = false;
            if (sqlite3_step(getp) == SQLITE_ROW) {
                const void* pb = sqlite3_column_blob(getp, 0);
                out->assign(pb ? static_cast<const char*>(pb) : "", pb ? static_cast<size_t>(sqlite3_column_bytes(getp, 0)) : 0);
                got = true;
            }
            sqlite3_reset(getp);
            return got;
        };
        // a key's held pieces (kind 0) as one: its only one as need() / keep ask, or several combined (every ID's
        // points: bids::combine) - into out (false: nothing readable)
        auto group = [&](std::vector<Held>& v, Held* out) {
            if (v.size() == 1) {
                *out = std::move(v[0]);
                return true;
            }
            std::sort(v.begin(), v.end(), [](const Held& a, const Held& b) { return a.d.k < b.d.k; });
            bool first = true;
            for (auto& h : v) {
                if (!bids::dec_pts(h.pts.data(), h.pts.size(), &h.d, nullptr)) {
                    ok = false;
                    continue;
                }
                if (first) {
                    out->d = std::move(h.d);
                    first = false;
                } else {
                    out->d.arch = out->d.arch || h.d.arch;
                    out->d.k = h.d.k;
                    bids::combine(&out->d, h.d);
                }
            }
            out->kind = 1;
            return !first;
        };
        int64_t cut_min = NONE_T;   // (a minute whose points passed the read limit when it was given: not given)
        // (fix round 2, G1: a step's first unit read whatever it costs - every source's rows / blocks of the first key
        // read, the points of the first minute given: the reading always gets past where it started)
        int64_t w_first = NONE_T;
        bool given_any = false;
        // a minute complete (no source left unread may hold it): its pieces to f, track by track
        auto give = [&](int64_t t, std::map<int64_t, std::vector<Held>>& m) {
            std::vector<Held> hs;
            hs.reserve(m.size());
            for (auto& [tr, v] : m) {
                Held h;
                if (v.size() == 1 && v[0].kind != 0) h = std::move(v[0]);
                else if (!group(v, &h)) continue;
                hs.push_back(std::move(h));
            }
            if (xpl_on_)
                for (auto& h : hs)
                    for (auto& x : h.d.ids)
                        if (x.plugin != xpl_) x.tid.clear();
            if (hook) {
                std::vector<bids::DPiece*> ps;
                for (auto& h : hs) ps.push_back(&h.d);
                (*hook)(ps);
            }
            // (the points the hook's need() names: counted together before any is read - the minute whole, or not at all)
            int64_t lazy = 0;
            std::vector<char> nd(hs.size(), 0);
            for (size_t i = 0; i < hs.size(); i++) {
                if (hs[i].kind == 1) continue;
                nd[i] = need(hs[i].d) ? 1 : 0;
                if (hs[i].kind == 2 && nd[i]) lazy += hs[i].pn;
            }
            const bool first_given = !given_any;
            given_any = true;
            if (lazy > 0 && !rd_take(lazy, first_given)) {
                cut_min = t;
                return false;
            }
            rd_n_[RD_PTS_BYTES] += lazy;
            for (size_t i = 0; i < hs.size(); i++) {
                Held& h = hs[i];
                if (h.kind == 0) {
                    if (nd[i]) {
                        if (!bids::dec_pts(h.pts.data(), h.pts.size(), &h.d, want)) {
                            ok = false;
                            continue;
                        }
                    } else if (keep) {
                        h.d.blob = std::move(h.pts);
                    }
                } else if (h.kind == 2 && nd[i]) {
                    std::string p;
                    if (!get_pts(h, &p) || !bids::dec_pts(p.data(), p.size(), &h.d, want)) {
                        ok = false;   // (T4: a row that does not decode is said)
                        continue;
                    }
                }
                if (!f(h.d)) return false;
            }
            return true;
        };
        // the archives' blocks of the span (their lists: nothing of their data read yet) - only from the files whose
        // ID blocks' minutes meet it (S2: a question's cost does not grow with the files it does not need); each file
        // opened once a question, whatever the number of tracks - and only when the reading reaches it (fix round 1,
        // F2: the files in reading order by the newest minute their ID blocks hold - asc: the oldest -, a file opened
        // when no source still unread holds a minute before it; a reader that stops opens no file beyond). A file
        // that cannot be read (listed so, or failing to open) is said - ok false - only when the reading reaches it
        // (F8: what the answer needed)
        std::vector<arch::FileInfo> files, miss;
        std::vector<arch::File*> open;
        std::vector<std::shared_ptr<arch::File>> own;   // (a file let go once its last block is read - review fix)
        std::vector<int> pend;
        struct FB {
            size_t fi;
            arch::File::Block b;
        };
        std::vector<FB> todo;
        struct FQ {
            int64_t key;
            size_t i;
            bool miss;
        };
        std::vector<FQ> fq;
        size_t fqi = 0;
        {
            bool complete = true;
            files = store_files_q(seen, &miss, &complete);
            if (!complete || seen.store.empty()) ok = false;
            for (size_t i = 0; i < miss.size(); i++) {
                const auto& m = miss[i];
                if (!(m.t1 < lo || m.t0 - 2 * bids::PIECE_S > hi)) fq.push_back({asc ? std::max(m.t0 - 2 * bids::PIECE_S, lo) : std::min(m.t1, hi), i, true});
            }
            open.resize(files.size(), nullptr);
            own.resize(files.size());
            pend.assign(files.size(), 0);
            for (size_t i = 0; i < files.size(); i++) {
                const auto& fi = files[i];
                if (fi.idblks > 0 && fi.id_t0 <= hi && fi.id_t1 >= lo) fq.push_back({asc ? std::max(fi.id_t0, lo) : std::min(fi.id_t1, hi), i, false});
            }
            std::sort(fq.begin(), fq.end(), [&](const FQ& a, const FQ& b) { return a.key != b.key ? first_of(a.key, b.key) : a.miss != b.miss ? a.miss : a.i < b.i; });
        }
        // a block's place in the reading: the newest minute it may hold (asc: the oldest)
        auto bkey = [&](const FB& x) { return asc ? std::max(x.b.t0, lo) : std::min(x.b.t1, hi); };
        auto border = [&](const FB& a, const FB& b) {
            const int64_t x = bkey(a), y = bkey(b);
            return x != y ? first_of(x, y) : a.fi != b.fi ? a.fi < b.fi : a.b.id < b.b.id;
        };
        // per track its blocks in reading order (a store row is alone in its key only when no block of ITS track left
        // unread may hold the minute - a file not opened yet holds none: it is opened before the reading reaches a
        // minute it may hold)
        std::map<int64_t, std::vector<int64_t>> tkeys;
        std::map<int64_t, size_t> tnext;
        size_t bi = 0;
        auto open_next = [&]() {
            const FQ q = fq[fqi++];
            if (q.miss) {
                ok = false;
                return;
            }
            const auto& fi = files[q.i];
            own[q.i] = qfile(fi);
            arch::File* af = own[q.i].get();
            if (!af) {
                ok = false;
                return;
            }
            std::vector<arch::File::Block> bl;
            if (!af->id_blocks(trset.size() == 1 ? *trset.begin() : -1, lo, hi, &bl)) {
                read_fail(fi.name, af->last_rc(), rc_why(*af, ""));
                ok = false;
            }
            bool any = false;
            for (const auto& b : bl)
                if (trset.count(b.track) && seen.ok(fi, b)) {   // (else the store still holds these pieces)
                    todo.push_back({q.i, b});
                    pend[q.i]++;
                    any = true;
                }
            if (!any) {
                own[q.i].reset();
                return;
            }
            open[q.i] = af;
            std::sort(todo.begin() + static_cast<std::ptrdiff_t>(bi), todo.end(), border);
            tkeys.clear();
            tnext.clear();
            for (size_t j = bi; j < todo.size(); j++) tkeys[todo[j].b.track].push_back(bkey(todo[j]));
        };
        auto may_hold = [&](int64_t tr, int64_t t) {
            auto it = tkeys.find(tr);
            if (it == tkeys.end()) return false;
            const size_t i = tnext[tr];
            return i < it->second.size() && (asc ? it->second[i] <= t : it->second[i] >= t);
        };
        // the store: a statement per track, newest (asc: oldest) first; with a hook the points are not selected
        struct SS {
            int64_t tr = 0;
            sqlite3_stmt* st = nullptr;
            bool row = false;
        };
        std::vector<SS> ss;
        {
            const std::string sql = std::string("SELECT t, k, LENGTH(hd), LENGTH(pts), hd") + (hook ? "" : ", pts") +
                                    " FROM idp WHERE track=? AND t>=? AND t<=? ORDER BY t " + (asc ? "ASC" : "DESC");
            for (int64_t tr : trset) {
                SS s;
                s.tr = tr;
                if (sqlite3_prepare_v2(db.db, sql.c_str(), -1, &s.st, nullptr) != SQLITE_OK) {
                    for (auto& x : ss) sqlite3_finalize(x.st);
                    if (getp) sqlite3_finalize(getp);
                    return false;
                }
                sqlite3_bind_int64(s.st, 1, tr);
                sqlite3_bind_int64(s.st, 2, lo);
                sqlite3_bind_int64(s.st, 3, hi);
                s.row = sqlite3_step(s.st) == SQLITE_ROW;
                ss.push_back(s);
            }
        }
        std::map<int64_t, std::map<int64_t, std::vector<Held>>> buf;   // minute -> track -> its pieces read (not given yet)
        std::string data;
        std::vector<bids::ArchPiece> v;
        int64_t w = NONE_T;   // the first minute (in reading order) a source not read yet may hold
        for (;;) {
            if (stop) break;
            const int64_t nb = bi < todo.size() ? bkey(todo[bi]) : NONE_T;
            SS* sb = nullptr;
            int64_t ns = NONE_T;
            for (auto& s : ss)
                if (s.row) {
                    const int64_t t = sqlite3_column_int64(s.st, 0);
                    if (!sb || first_of(t, ns)) {
                        sb = &s;
                        ns = t;
                    }
                }
            w = first_of(nb, ns) ? nb : ns;
            // (a file not opened yet that may hold a minute at w or before it in reading order: opened first - after
            // the minutes complete before its first: a reader that stops there does not open it)
            const bool opn = fqi < fq.size() && !first_of(w, fq[fqi].key);
            const int64_t wk = opn ? fq[fqi].key : w;
            // every minute before that in reading order: complete - to f
            while (!stop && !buf.empty()) {
                auto it = asc ? buf.begin() : std::prev(buf.end());
                if (!first_of(it->first, wk)) break;
                if (!give(it->first, it->second)) stop = true;
                buf.erase(it);
            }
            if (stop) break;
            if (opn) {
                open_next();
                continue;
            }
            if (w == NONE_T) break;
            if (w_first == NONE_T) w_first = w;
            const bool frc = w == w_first;
            if (sb && !first_of(nb, ns)) {
                // the store's rows of minute ns of one track: held with the others of the minute (several rows of its
                // key, or an archive piece read or to read may hold it: its points read now, to be combined)
                const int64_t t = ns, tr = sb->tr;
                auto bt = buf.find(t);
                const bool several = sev.count({tr, t}) || (bt != buf.end() && bt->second.count(tr)) || may_hold(tr, t);
                while (sb->row && sqlite3_column_int64(sb->st, 0) == t) {
                    const int64_t hb = sqlite3_column_int64(sb->st, 2), pn = sqlite3_column_int64(sb->st, 3);
                    if (!rd_take(several ? hb + pn : hb, frc)) {
                        stop = true;
                        break;
                    }
                    rd_n_[RD_HEAD_BYTES] += hb;
                    if (several) rd_n_[RD_PTS_BYTES] += pn;
                    Held h;
                    h.d.track = tr;
                    h.d.t0 = t;
                    h.d.k = sqlite3_column_int64(sb->st, 1);
                    if (bids::dec_head(sqlite3_column_blob(sb->st, 4), static_cast<size_t>(hb), &h.d)) {
                        if (several) {
                            bool got = true;
                            if (hook) got = get_pts(h, &h.pts);
                            else if (const void* pb = sqlite3_column_blob(sb->st, 5)) h.pts.assign(static_cast<const char*>(pb), static_cast<size_t>(pn));
                            if (got) buf[t][tr].push_back(std::move(h));
                            else ok = false;
                        } else if (hook) {
                            h.kind = 2;
                            h.pn = pn;
                            buf[t][tr].push_back(std::move(h));
                        } else {
                            const bool nd = need(h.d);
                            if ((nd || keep) && !rd_take(pn, frc)) {
                                stop = true;
                                break;
                            }
                            if (nd || keep) rd_n_[RD_PTS_BYTES] += pn;
                            bool good = true;
                            if (nd) good = bids::dec_pts(sqlite3_column_blob(sb->st, 5), static_cast<size_t>(pn), &h.d, want);
                            else if (keep) {
                                const void* pb = sqlite3_column_blob(sb->st, 5);
                                if (pb) h.d.blob.assign(static_cast<const char*>(pb), static_cast<size_t>(pn));
                            }
                            if (!good) ok = false;   // (T4: a row that does not decode is said - as an archive's)
                            else {
                                h.kind = 1;
                                buf[t][tr].push_back(std::move(h));
                            }
                        }
                    } else {
                        ok = false;   // (T4: a head this program cannot read - a later version, damage: said, as an archive's)
                    }
                    sb->row = sqlite3_step(sb->st) == SQLITE_ROW;
                }
                if (stop) break;
            } else {
                // the next block: its pieces held until no source left may hold their minutes
                const FB& x = todo[bi++];
                tnext[x.b.track]++;
                const auto& fi = files[x.fi];
                const std::shared_ptr<arch::File> cur = own[x.fi];   // (its last block: the file let go after it)
                arch::File* af = open[x.fi];
                if (--pend[x.fi] == 0) {
                    open[x.fi] = nullptr;
                    own[x.fi].reset();
                }
                if (!af) continue;
                if (!rd_take(x.b.bytes, frc)) {
                    stop = true;
                    break;
                }
                rd_n_[RD_AR_ID_BYTES] += x.b.bytes;
                if (!af->id_block_data(x.b.id, &data)) {
                    read_fail(fi.name, af->last_rc(), rc_why(*af, ""));
                    ok = false;
                    continue;
                }
                v.clear();
                if (!bids::dec_block(data.data(), data.size(), &v)) {
                    ok = false;
                    continue;
                }
                for (auto& a : v) {
                    if (a.t0 < lo || a.t0 > hi) continue;
                    Held h;
                    h.d.track = x.b.track;
                    h.d.t0 = a.t0;
                    h.d.k = a.k;
                    h.d.arch = true;
                    if (!bids::dec_head(a.head.data(), a.head.size(), &h.d)) {
                        ok = false;
                        continue;
                    }
                    h.pts = std::move(a.pts);
                    buf[a.t0][x.b.track].push_back(std::move(h));
                }
            }
        }
        for (auto& s : ss) sqlite3_finalize(s.st);
        if (getp) sqlite3_finalize(getp);
        // (cut: the minutes a source not read may still hold are not answered - the answer is the first part, whole)
        if (stop && from) {
            const int64_t e = cut_min != NONE_T ? cut_min : w;
            *from = e == NONE_T ? (asc ? hi : lo) : asc ? std::min(hi, e - 1) : std::max(lo, e + 1);
        }
        return ok;
    }
    // the directory's entry of an ID (found false: none - it was pruned, or the store lost)
    struct DirE {
        std::string label, plugin;
        bool packet = false, found = false;
        int64_t first = 0, last = 0, npts = 0;
    };
    // a text column as its bytes (an ID text with a 00 byte stays whole)
    static std::string col_bytes(sqlite3_stmt* st, int i) {
        const unsigned char* c = sqlite3_column_text(st, i);
        return c ? std::string(reinterpret_cast<const char*>(c), static_cast<size_t>(sqlite3_column_bytes(st, i))) : std::string();
    }
    DirE dir_of(int64_t tr, const std::string& tid) {
        DirE e;
        sqlite3_stmt* g = db.get_ids;
        if (!g) return e;
        sqlite3_bind_int64(g, 1, tr);
        sqlite3_bind_text(g, 2, tid.data(), static_cast<int>(tid.size()), SQLITE_TRANSIENT);   // (by length: a text with a 00 byte is its bytes)
        if (sqlite3_step(g) == SQLITE_ROW) {
            e.found = true;
            e.label = col_bytes(g, 0);
            e.plugin = col_bytes(g, 1);
            e.packet = sqlite3_column_int(g, 2) != 0;
            e.first = sqlite3_column_int64(g, 3);
            e.last = sqlite3_column_int64(g, 4);
            e.npts = sqlite3_column_int64(g, 5);
        }
        sqlite3_reset(g);
        return e;
    }
    static std::string lower(std::string v) {
        for (char& c : v)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return v;
    }
    static std::string jnum(double v, int prec) { return is_finite_value(v) ? num(v, prec) : std::string("null"); }
    static std::string hdgs_of(const bids::Hd& h) {
        const char* used = !(h.flags & bids::FL_NORTH) || h.hdg == bids::NONE_H ? "none" : (h.flags & bids::FL_STATIC) ? "fixed" : (h.flags & bids::FL_COMPASS) ? "compass" : "gps";
        auto v = [](bool have, int x) { return have && x != bids::NONE_H ? num(x / 100.0, 2) : std::string("null"); };
        return std::string("{\"used\":\"") + used + "\",\"gps\":" + v(h.hb & arch::HB_GPS, h.hg) + ",\"gps_ok\":" + ((h.hb & arch::HB_GPS_OK) ? "true" : "false") +
               ",\"compass\":" + v(h.hb & arch::HB_CMP, h.hc) + ",\"fixed\":" + v(h.hb & arch::HB_FIX, h.hf) + ",\"all\":true}";
    }

    // BRG_HIST_IDQ: the IDs of a track heard in [t0, t1) - the most points in the span first (then the latest point,
    // then the ID text); a span longer than ID_SPAN_MAX_S, or 0:0 (the whole recording): the directory's entries
    // (their points / first / last: the whole recording's; no bearing). filt: ID or label contains it (ASCII case ignored)
    std::string ids_list(uint32_t req, int vfo, int64_t track_q, int64_t t0, int64_t t1, int mx, int frame, const std::string& filt) {
        const int64_t st0 = steady_ms();
        flush();
        const int64_t tr = track_q > 0 ? track_q : track_of(vfo);
        const bool whole = (t0 == 0 && t1 == 0) || t1 - t0 > ID_SPAN_MAX_S;
        struct E {
            std::string tid, plugin;
            bool packet = false;
            int64_t pts = 0, f = INT64_MAX, l = INT64_MIN, lk = INT64_MIN;
            double brg = NAN;
            int conf = -1;
            DirE d;
        };
        std::map<std::string, E> m;
        bool ok = true, arch_ = false;
        const std::string fl = lower(filt);
        rd_begin();
        if (tr && db.db && !whole) {
            ok = each_piece(tr, t0 - (bids::PIECE_S - 1), t1 - 1, nullptr,
                            [&](const bids::DPiece& p) { return p.t0 < t0 || p.t0 + bids::PIECE_S > t1; },   // (a minute across the span's edge: its points)
                            [&](const bids::DPiece& p) {
                                arch_ = arch_ || p.arch;
                                for (const auto& x : p.ids) {
                                    E& e = m[x.tid];
                                    e.tid = x.tid;
                                    if (e.plugin.empty()) e.plugin = x.plugin;
                                    e.packet = e.packet || x.packet;
                                    auto last = [&](int64_t t, int brg, int conf, int sec) {
                                        if (t < e.l || (t == e.l && p.k < e.lk)) return;
                                        e.l = t;
                                        e.lk = p.k;
                                        e.brg = bids::frame_brg(brg / 10.0, p.hd[sec], frame);
                                        e.conf = conf;
                                    };
                                    if (x.have_pts) {
                                        for (const auto& q : x.pts) {
                                            const int64_t t = p.t0 + q.sec;
                                            if (t < t0 || t >= t1) continue;
                                            e.pts++;
                                            e.f = std::min(e.f, t);
                                            last(t, q.brg, q.conf, q.sec);
                                        }
                                    } else {
                                        e.pts += x.npts;
                                        e.f = std::min(e.f, p.t0 + x.f);
                                        last(p.t0 + x.l, x.lbrg, x.lconf, x.l);
                                    }
                                }
                                return true;
                            });
        }
        const bool cut = rd_end();
        std::vector<E> v;
        int64_t total = 0;
        if (tr && db.db && whole) {
            sqlite3_stmt* q = nullptr;
            const bool all = t0 == 0 && t1 == 0;
            if (sqlite3_prepare_v2(db.db, all ? "SELECT tid, label, plugin, packet, first_s, last_s, npts FROM ids WHERE track=?"
                                              : "SELECT tid, label, plugin, packet, first_s, last_s, npts FROM ids WHERE track=? AND last_s >= ? AND first_s < ?",
                                   -1, &q, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(q, 1, tr);
                if (!all) {
                    sqlite3_bind_int64(q, 2, t0);
                    sqlite3_bind_int64(q, 3, t1);
                }
                while (sqlite3_step(q) == SQLITE_ROW) {
                    E e;
                    e.tid = col_bytes(q, 0);
                    e.d.found = true;
                    e.d.label = col_bytes(q, 1);
                    e.plugin = e.d.plugin = col_bytes(q, 2);
                    e.packet = e.d.packet = sqlite3_column_int(q, 3) != 0;
                    e.f = e.d.first = sqlite3_column_int64(q, 4);
                    e.l = e.d.last = sqlite3_column_int64(q, 5);
                    e.pts = e.d.npts = sqlite3_column_int64(q, 6);
                    if (!fl.empty() && lower(e.tid).find(fl) == std::string::npos && lower(e.d.label).find(fl) == std::string::npos) continue;
                    v.push_back(std::move(e));
                }
                sqlite3_finalize(q);
            }
        } else {
            for (auto& [tid, e] : m) {
                if (e.pts <= 0) continue;
                e.d = dir_of(tr, tid);
                if (!fl.empty() && lower(tid).find(fl) == std::string::npos && lower(e.d.label).find(fl) == std::string::npos) continue;
                v.push_back(std::move(e));
            }
        }
        total = static_cast<int64_t>(v.size());
        std::sort(v.begin(), v.end(), [](const E& a, const E& b) { return a.pts != b.pts ? a.pts > b.pts : a.l != b.l ? a.l > b.l : a.tid < b.tid; });
        if (static_cast<int64_t>(v.size()) > mx) v.resize(static_cast<size_t>(mx));
        std::ostringstream o;
        o << "{\"brg_hist_ids\":{\"req\":" << req << ",\"vfo\":" << vfo << ",\"track\":" << tr << ",\"t0\":" << t0 << ",\"t1\":" << t1 << ",\"frame\":" << frame
          << ",\"mode\":\"" << (whole ? "dir" : "span") << "\",\"total\":" << total << ",\"n\":" << v.size() << ",\"arch\":" << (arch_ ? "true" : "false")
          << ",\"ok\":" << (ok ? "true" : "false") << ",\"cut\":" << (cut ? "true" : "false") << ",\"ids\":[";
        bool first = true;
        for (const auto& e : v) {
            o << (first ? "" : ",") << "{\"h\":\"" << bids::handle(tr, e.tid) << "\",\"id\":\"" << json_escape(e.tid) << "\",\"label\":\"" << json_escape(e.d.label)
              << "\",\"plugin\":\"" << json_escape(e.d.found && !e.d.plugin.empty() ? e.d.plugin : e.plugin) << "\",\"packet\":" << (e.packet || e.d.packet ? "true" : "false")
              << ",\"first\":" << (e.d.found ? e.d.first : e.f) << ",\"last\":" << (e.d.found ? e.d.last : e.l) << ",\"recorded\":" << (e.d.found ? e.d.npts : e.pts)
              << ",\"pts\":" << e.pts << ",\"f\":" << e.f << ",\"l\":" << e.l << ",\"brg\":" << jnum(e.brg, 1) << ",\"conf\":" << (e.conf >= 0 ? num(e.conf / 255.0, 2) : "null")
              << "}";
            first = false;
        }
        o << "],\"ms\":" << steady_ms() - st0 << "}}";
        return o.str();
    }

    // BRG_HIST_IDT: per ID and row of BRG_HIST_Q's grid the circular mean of its bearings in the frame (rows of less
    // than a minute: of its points; else of each piece's mean at the minute's middle) and how many points (binary
    // type 12 sub 3). hs: the handles asked for (else the IDs with the most points in the span)
    static const std::vector<float>& cs_table() {   // cos, sin per centidegree (the traces' rows)
        static const std::vector<float> v = [] {
            std::vector<float> t(72000);
            for (int i = 0; i < 36000; i++) {
                t[2 * i] = static_cast<float>(std::cos(i * M_PI / 18000.0));
                t[2 * i + 1] = static_cast<float>(std::sin(i * M_PI / 18000.0));
            }
            return t;
        }();
        return v;
    }
    std::string ids_traces(uint32_t req, int vfo, int64_t track_q, int64_t t0, int64_t t1, int rows, int frame, int mx, const std::vector<std::string>& hs) {
        const int64_t st0 = steady_ms();
        flush();
        const int64_t tr = track_q > 0 ? track_q : track_of(vfo);
        const double bin = static_cast<double>(t1 - t0) / rows;
        const bool fine = bin < 60;
        const int cap = std::max(1, std::min({mx, 64, static_cast<int>(290000 / (static_cast<int64_t>(rows) * 3 + 96))}));
        uint32_t flags = 0;
        std::vector<std::string> ids;
        int64_t total = 0;
        std::vector<bids::DPiece> kept;   // (the IDs not given: the pieces read once)
        int64_t from1 = t0 - (bids::PIECE_S - 1);   // (the oldest minute the first pass answered)
        bool kept_all = false;
        auto row_of = [&](double tc) { return static_cast<int>(std::floor((t1 - tc) / bin)); };
        // (rows of a minute or more: the heads' frame sums - a head 1 has none: its points)
        auto need_c = [&](const bids::DPiece& p) {
            if (fine) return true;
            for (const auto& x : p.ids)
                if (!x.fsum) return true;
            return false;
        };
        rd_begin();
        if (tr && db.db) {
            if (!hs.empty()) {
                std::set<std::string> seen_h;
                for (const auto& h : hs) {
                    int64_t ht = 0;
                    std::string tid;
                    if (!bids::parse_handle(h, &ht, &tid) || ht != tr || !seen_h.insert(tid).second) continue;
                    ids.push_back(tid);
                }
                total = static_cast<int64_t>(ids.size());
            } else {
                // (points / last in the span: a minute wholly inside by its head, an edge minute's decoded - as IDQ).
                // The pieces are read once: kept with their points' blobs (a day of 100 aircraft ~30 MB) for the
                // traces below, unless they pass KEEP_MAX - then read again (a second pass: the same part - the
                // minutes the first pass answered, from from1 -, so that it answers as the one pass would)
                const size_t KEEP_MAX = ID_KEEP_MAX;
                size_t kb = 0;
                kept_all = true;
                std::map<std::string, std::pair<int64_t, int64_t>> cnt;   // points, last
                if (!each_piece(tr, t0 - (bids::PIECE_S - 1), t1 - 1, nullptr,
                                [&](const bids::DPiece& p) { return p.t0 < t0 || p.t0 + bids::PIECE_S > t1 || (!fine && need_c(p)); },
                                [&](bids::DPiece& p) {
                        for (const auto& x : p.ids) {
                            int64_t n = 0, l = 0;
                            if (x.have_pts) {
                                for (const auto& q : x.pts) {
                                    const int64_t t = p.t0 + q.sec;
                                    if (t < t0 || t >= t1) continue;
                                    n++;
                                    l = std::max(l, t);
                                }
                            } else {
                                n = x.npts;
                                l = p.t0 + x.l;
                            }
                            if (!n) continue;
                            auto& c = cnt[x.tid];
                            c.first += n;
                            c.second = std::max(c.second, l);
                        }
                        if (kept_all) {
                            kb += sizeof(bids::DPiece) + p.blob.size() + p.ids.size() * (sizeof(bids::DId) + 32);
                            for (const auto& x : p.ids) kb += x.pts.size() * sizeof(bids::DPt);
                            if (kb > KEEP_MAX) {
                                kept_all = false;
                                std::vector<bids::DPiece>().swap(kept);
                            } else {
                                kept.push_back(std::move(p));
                            }
                        }
                        return true;
                    }, fine, &from1))
                    flags |= 2;
                std::vector<std::pair<std::string, std::pair<int64_t, int64_t>>> v(cnt.begin(), cnt.end());
                std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
                    return a.second.first != b.second.first ? a.second.first > b.second.first : a.second.second != b.second.second ? a.second.second > b.second.second : a.first < b.first;
                });
                total = static_cast<int64_t>(v.size());
                for (const auto& e : v) ids.push_back(e.first);
            }
            if (static_cast<int>(ids.size()) > cap) {
                ids.resize(static_cast<size_t>(cap));
                flags |= 4;
            }
        }
        const std::set<std::string> want(ids.begin(), ids.end());
        std::map<std::string, size_t> at;
        for (size_t i = 0; i < ids.size(); i++) at[ids[i]] = i;
        std::vector<double> C(ids.size() * static_cast<size_t>(rows), 0.0), S(C.size(), 0.0);
        std::vector<int> W(C.size(), 0);
        const std::vector<float>& cs = cs_table();
        // a piece into the rows: rows < 60 s its points, else its mean at the minute's middle (by its points)
        auto acc = [&](const bids::DPiece& p) {
            if (p.arch) flags |= 1;
            for (const auto& x : p.ids) {
                auto it = at.find(x.tid);
                if (it == at.end()) continue;
                if (fine) {
                    if (!x.have_pts) continue;
                    // (every point of a day: integers and a table - sin / cos per point were 2/3 of the answer's time)
                    for (const auto& q : x.pts) {
                        const int64_t t = p.t0 + q.sec;
                        if (t < t0 || t >= t1) continue;
                        const int cd = bids::frame_cd(q.brg, p.hd[q.sec], frame);
                        const int r = row_of(t + 0.5);
                        if (cd < 0 || r < 0 || r >= rows) continue;
                        const size_t i = it->second * static_cast<size_t>(rows) + static_cast<size_t>(r);
                        C[i] += cs[2 * cd];
                        S[i] += cs[2 * cd + 1];
                        W[i]++;
                    }
                } else {
                    // (the row of the minute's middle - BRG_HIST_Q's per-minute rule, ends included: a middle at t1
                    // is row 0, one at t0 none; the circular mean of the row's points in the frame, each turned by
                    // its own second's heading: the head's frame sums, or the points of a head 1)
                    const int r = row_of(p.t0 + 30.0);
                    if (r < 0 || r >= rows) continue;
                    const size_t i = it->second * static_cast<size_t>(rows) + static_cast<size_t>(r);
                    if (x.fsum) {
                        const int c = x.fc[static_cast<size_t>(frame)];
                        if (c <= 0) continue;
                        W[i] += c;
                        const int mn = x.fmn[static_cast<size_t>(frame)];
                        if (mn < 0) continue;
                        const double m = c * x.fr[static_cast<size_t>(frame)] / 255.0;
                        C[i] += m * cs[2 * static_cast<size_t>(mn) * 10];
                        S[i] += m * cs[2 * static_cast<size_t>(mn) * 10 + 1];
                    } else if (x.have_pts) {
                        for (const auto& q : x.pts) {
                            const int cd = bids::frame_cd(q.brg, p.hd[q.sec], frame);
                            if (cd < 0) continue;
                            C[i] += cs[2 * cd];
                            S[i] += cs[2 * cd + 1];
                            W[i]++;
                        }
                    }
                }
            }
        };
        if (!ids.empty()) {
            if (kept_all) {
                for (auto& p : kept) {
                    // (a minute inside the span: the points of the IDs drawn; an edge minute's are decoded already)
                    if (fine && !p.blob.empty() && !bids::dec_pts(p.blob.data(), p.blob.size(), &p, &want)) {
                        flags |= 2;
                        continue;
                    }
                    acc(p);
                }
            } else {
                // (S1: the second pass reads the part the first one answered - never more bytes than it read: the
                // two together at most twice ID_READ_MAX - and answers it whole, as the one pass under the same limit)
                rd_left_ = ID_READ_MAX;
                if (!each_piece(tr, from1, t1 - 1, &want, need_c, [&](const bids::DPiece& p) {
                        acc(p);
                        return true;
                    }))
                    flags |= 2;
            }
        }
        if (rd_end()) flags |= 16;
        std::string m;
        put<uint32_t>(m, BRG_HIST_BIN_TYPE);
        put<uint32_t>(m, 3);
        put<uint32_t>(m, req);
        put<int32_t>(m, vfo);
        put<int64_t>(m, tr);
        put<double>(m, static_cast<double>(t0));
        put<double>(m, static_cast<double>(t1));
        put<uint32_t>(m, static_cast<uint32_t>(rows));
        put<uint32_t>(m, static_cast<uint32_t>(frame));
        put<uint32_t>(m, static_cast<uint32_t>(ids.size()));
        put<uint32_t>(m, static_cast<uint32_t>(total));
        put<uint32_t>(m, flags | (fine ? 0u : 8u));
        put<uint32_t>(m, static_cast<uint32_t>(std::min<int64_t>(steady_ms() - st0, 0xffffffff)));
        for (size_t i = 0; i < ids.size(); i++) {
            const std::string h = bids::handle(tr, ids[i]);
            put<uint16_t>(m, static_cast<uint16_t>(h.size()));
            m += h;
            put<uint16_t>(m, static_cast<uint16_t>(std::min<size_t>(ids[i].size(), 1000)));
            m += ids[i].substr(0, 1000);
            for (int r = 0; r < rows; r++) {
                const size_t j = i * static_cast<size_t>(rows) + static_cast<size_t>(r);
                const double b = W[j] > 0 ? bids::mean_deg(C[j], S[j], W[j]) : NAN;
                put<uint16_t>(m, is_finite_value(b) ? static_cast<uint16_t>(static_cast<int>(std::lround(b * 10)) % 3600) : uint16_t{0xffff});
            }
            for (int r = 0; r < rows; r++) m += static_cast<char>(std::min(W[i * static_cast<size_t>(rows) + static_cast<size_t>(r)], 255));
        }
        return m;
    }

    // BRG_HIST_Q for an ID (I<track>.<hex>): its own history in the histogram's layout - watched / snr as the
    // frequency's, heard = the share of the watched seconds the ID has a point in, the cells = its points, each a
    // Gaussian of ID_SIGMA_DEG around its bearing in the frame weighted (conf + 1) / 256 (a point ~ 1 in the row's
    // sum over the bearings)
    std::string id_hist(uint32_t req, int64_t tr, const std::string& tid, int64_t t0, int64_t t1, int rows, int frame) {
        return id_hist_x(req, std::vector<int64_t>{tr}, tid, t0, t1, rows, frame, tr, false);
    }
    // (an ID on every frequency: the tracks trs together - the header's track htr (0 for an X handle); capped: the
    // directory had more tracks than X_TRACKS_MAX - the trailer's flag 64. Watched: per-second rows the seconds any
    // of the tracks was watched (each once), per-minute rows the sum of the tracks' (at most the row); heard: every
    // point - a second heard on two tracks counts both; snr the highest of the tracks')
    std::string id_hist_x(uint32_t req, const std::vector<int64_t>& trs, const std::string& tid, int64_t t0, int64_t t1, int rows, int frame, int64_t htr,
                          bool capped) {
        flush();
        const int64_t tr = htr;
        const double bin = static_cast<double>(t1 - t0) / rows;
        std::vector<float> cell(static_cast<size_t>(rows) * BINS, 0.f), marg(BINS, 0.f);
        std::vector<uint8_t> keep(cell.size(), 0);   // (each point's own cell: never drawn empty)
        std::vector<double> mon(rows, 0), onn(rows, 0), covn(rows, 0), covd(rows, 0), heard(rows, 0);
        std::vector<int> snr(rows, -128);
        int north = 0, arr = 0;
        uint32_t hflags = 0;
        const bool from_secs = bin < 60;
        auto row_of = [&](double tc) { return static_cast<int>(std::floor((t1 - tc) / bin)); };
        constexpr double SIG = 2.0;   // ID_SIGMA_DEG (as BASE_SIGMA_DEG: MUSIC / the site)
        float K[13];
        {
            double ks = 0;
            for (int d = -6; d <= 6; d++) ks += std::exp(-0.5 * d * d / (SIG * SIG));
            for (int d = -6; d <= 6; d++) K[d + 6] = static_cast<float>(std::exp(-0.5 * d * d / (SIG * SIG)) / ks);
        }
        if (!trs.empty() && db.db) {
            const bool many = trs.size() > 1;
            std::unordered_set<int64_t> wsec;   // (several tracks, per-second rows: a second watched on two counts once)
            for (const int64_t xt : trs) {
                if (from_secs) {
                    if (!each_sec(xt, t0, t1 - 1, false, [&](const arch::SecRow& x) {
                            if (x.arch) hflags |= 1;
                            const int r = row_of(x.t + 0.5);
                            if (r < 0 || r >= rows) return true;
                            snr[r] = std::max(snr[r], x.snr == arch::NONE ? -128 : x.snr);
                            if (!many || wsec.insert(x.t).second) mon[r] += 1;
                            return true;
                        }))
                        hflags |= 2;
                } else {
                    if (!each_min(xt, t0 - 59, t1 - 1, [&](const arch::MinRow& x) {
                            if (x.arch) hflags |= 1;
                            const int r = row_of(x.t + 30.0);
                            if (r < 0 || r >= rows) return true;
                            snr[r] = std::max(snr[r], x.snr == arch::NONE ? -128 : x.snr);
                            mon[r] += x.nsec;
                            return true;
                        }, 0u))
                        hflags |= 2;
                }
            }
            const std::set<std::string> want{tid};
            rd_begin();
            if (!each_piece_x(trs, t0 - (bids::PIECE_S - 1), t1 - 1, &want, [&](const bids::DPiece& p) {
                    for (const auto& x : p.ids)
                        if (x.tid == tid) return true;
                    return false;
                }, [&](const bids::DPiece& p) {
                    for (const auto& x : p.ids) {
                        if (x.tid != tid || !x.have_pts) continue;
                        if (p.arch) hflags |= 1;
                        for (const auto& q : x.pts) {
                            const int64_t t = p.t0 + q.sec;
                            if (t < t0 || t >= t1) continue;
                            const int r = row_of(t + 0.5);
                            if (r < 0 || r >= rows) continue;
                            heard[r] += 1;
                            covd[r] += 1;
                            const bids::Hd& h = p.hd[q.sec];
                            (h.flags & bids::FL_NORTH) ? north++ : arr++;
                            const double b = bids::frame_brg(q.brg / 10.0, h, frame);
                            if (!is_finite_value(b)) continue;
                            covn[r] += 1;
                            const float w = static_cast<float>((q.conf + 1) / 256.0);
                            float* c = &cell[static_cast<size_t>(r) * BINS];
                            const int b0 = static_cast<int>(std::lround(b));
                            for (int d = -6; d <= 6; d++) c[((b0 + d) % BINS + BINS) % BINS] += w * K[d + 6];
                            keep[static_cast<size_t>(r) * BINS + static_cast<size_t>((b0 % BINS + BINS) % BINS)] = 1;
                        }
                    }
                    return true;
                }, false, nullptr, false, nullptr))
                hflags |= 2;
            if (rd_end()) hflags |= 16;
        }
        if (capped) hflags |= 64;
        const double bs = from_secs ? bin : std::max(bin, 60.0);
        for (int r = 0; r < rows; r++) {
            if (trs.size() > 1 && mon[r] > bs) mon[r] = bs;   // (several tracks' minutes: at most the row)
            // (heard while the frequency was not counted watched - a late point at a row's edge: as watched then)
            if (heard[r] > mon[r]) mon[r] = std::min(bs, heard[r]);
            onn[r] = heard[r];
        }
        return hist_msg(req, -1, tr, t0, t1, rows, frame, from_secs, bin, north, arr, hflags, cell, marg, mon, onn, snr, covn, covd, &keep);
    }
    // (the lobe per ID, 2026-12-20) ID tid's lobes of the minute t0 of track tr: every row of the key - the open piece
    // (in memory: its lobes are written once its minute is over), the store's rows, the archives' blocks; one row of a
    // chunk once (a copy in an archive of a row the store holds, the store's row the open piece holds) - a second in
    // two rows by their weights (bids::mean_lobe), as its points combine. false: a row's lobes or an archive could not
    // be read (*out has the rest)
    bool id_lobes_min(int64_t tr, const std::string& tid, int64_t t0, std::map<int, bids::DLobe>* out) {
        std::map<int64_t, std::map<int, bids::DLobe>> m;
        const bool ok = id_lobes_mins(tr, tid, std::set<int64_t>{t0}, &m);
        out->clear();
        auto it = m.find(t0);
        if (it != m.end()) out->swap(it->second);
        return ok;
    }
    // (an ID's heat map, 2026-12-20) the same for several minutes of track tr at once (minute -> second -> lobe): the
    // store's question prepared once, the archive files listed once and each one's blocks over the minutes read once
    bool id_lobes_mins(int64_t tr, const std::string& tid, const std::set<int64_t>& mins, std::map<int64_t, std::map<int, bids::DLobe>>* out) {
        out->clear();
        if (mins.empty()) return true;
        bool ok = true;
        std::map<int64_t, std::set<int64_t>> ks;   // (per minute the chunks of the rows taken)
        auto take = [&](int64_t t0, std::vector<bids::DLobe>&& ls) {
            auto& o = (*out)[t0];
            for (auto& l : ls) {
                auto it = o.find(l.sec);
                if (it == o.end()) o[l.sec] = std::move(l);
                else bids::mean_lobe(&it->second, l);
            }
        };
        for (const int64_t t0 : mins) {
            auto pit = pieces.find({tr, t0});
            if (pit == pieces.end()) continue;
            const bids::Piece& p = pit->second.p;
            if (p.k > 0) ks[t0].insert(p.k);
            auto id = p.ids.find(tid);
            if (id != p.ids.end()) {
                bids::Piece pp;   // (its stored form: the hot sums as their mean)
                pp.ids[tid] = id->second;
                const bids::DPiece d = bids::stored(pp, true);
                if (!d.ids.empty()) take(t0, std::vector<bids::DLobe>(d.ids.front().lobes));
            }
        }
        if (!db.db) return ok;
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db.db, "SELECT k, lb FROM idp WHERE t=? AND track=? AND lb IS NOT NULL", -1, &q, nullptr) == SQLITE_OK) {
            for (const int64_t t0 : mins) {
                sqlite3_bind_int64(q, 1, t0);
                sqlite3_bind_int64(q, 2, tr);
                while (sqlite3_step(q) == SQLITE_ROW) {
                    const int64_t k = sqlite3_column_int64(q, 0);
                    if (!ks[t0].insert(k).second) continue;
                    std::vector<bids::DLobe> ls;
                    bool bad = false;
                    if (bids::lobes_of(sqlite3_column_blob(q, 1), static_cast<size_t>(sqlite3_column_bytes(q, 1)), tid, &ls, &bad)) take(t0, std::move(ls));
                    if (bad) {
                        ok = false;
                        lb_bad("the store");
                    }
                }
                sqlite3_reset(q);
            }
        }
        if (q) sqlite3_finalize(q);
        // the archives' blocks of the minutes (a copy of a chunk the store still holds: skipped by its chunk)
        const int64_t lo = *mins.begin(), hi = *mins.rbegin();
        const Seen seen = seen_of(db.db);
        std::vector<arch::FileInfo> miss;
        bool complete = true;
        const auto files = store_files_q(seen, &miss, &complete);
        for (const auto& fi : files) {
            if (fi.idblks <= 0 || fi.id_t0 > hi || fi.id_t1 < lo) continue;
            auto af = qfile(fi);
            if (!af) {
                ok = false;
                continue;
            }
            std::vector<arch::File::Block> bl;
            if (!af->id_blocks(tr, lo, hi, &bl)) {
                ok = false;
                continue;
            }
            for (const auto& b : bl) {
                if (b.track != tr || !seen.ok(fi, b)) continue;
                std::string data;
                std::vector<bids::ArchPiece> v;
                if (!af->id_block_data(b.id, &data) || !bids::dec_block(data.data(), data.size(), &v)) {
                    ok = false;
                    continue;
                }
                for (size_t i = 0; i < v.size(); i++) {
                    if (!mins.count(v[i].t0) || !ks[v[i].t0].insert(v[i].k).second) continue;
                    std::string lb;
                    if (!af->id_block_lobe(b.id, i, &lb)) {
                        ok = false;
                        lb_bad("an archive");
                        continue;
                    }
                    std::vector<bids::DLobe> ls;
                    bool bad = false;
                    if (bids::lobes_of(lb.data(), lb.size(), tid, &ls, &bad)) take(v[i].t0, std::move(ls));
                    if (bad) {
                        ok = false;
                        lb_bad("an archive");
                    }
                }
            }
        }
        return ok;
    }
    // (an ID's heat map, 2026-12-20; the doc's "An ID's heat map") the points of ID tid on the tracks trs with their
    // second in [t0, t1) - and, spans (ms, [a, b), sorted, apart) not empty, the middle of their second in one of them -
    // each with its second's headings and its lobe where the recording has one (id_lobes_mins; none: an older row).
    // Read as BRG_HIST_ATS reads them (each_piece_x: under the read limit the newest part, complete - *cut). More than
    // max_rows (> 0) points: one of each k (the highest confidence of k in time order; a group also ends at a gap of
    // THIN_GAP_MIN_MS - *every = k), the lobes read for those only. More than lim points: *over, nothing returned.
    // false: something could not be read (*out has the rest)
    struct IdRow {
        int64_t t = 0, track = 0;
        bids::DPt p;
        bids::Hd h;
        std::vector<uint8_t> lobe;   // (360 or empty)
    };
    bool id_heat_rows(const std::vector<int64_t>& trs, const std::string& tid, int64_t t0, int64_t t1, const std::vector<std::pair<int64_t, int64_t>>& spans,
                      int64_t max_rows, int64_t lim, std::vector<IdRow>* out, int64_t* every, bool* cut, bool* over) {
        flush();
        out->clear();
        *every = 1;
        *cut = *over = false;
        auto in_spans = [&](int64_t t) {
            if (spans.empty()) return true;
            const int64_t ms = t * 1000 + 500;
            auto it = std::upper_bound(spans.begin(), spans.end(), std::make_pair(ms, INT64_MAX));
            return it != spans.begin() && ms < std::prev(it)->second;
        };
        const std::set<std::string> want{tid};
        bool ok = true;
        rd_begin();
        if (db.db && !trs.empty())
            ok = each_piece_x(trs, t0 - (bids::PIECE_S - 1), t1 - 1, &want, [&](const bids::DPiece& p) {
                for (const auto& x : p.ids)
                    if (x.tid == tid) return true;
                return false;
            }, [&](const bids::DPiece& p) {
                for (const auto& x : p.ids) {
                    if (x.tid != tid || !x.have_pts) continue;
                    for (const auto& q : x.pts) {
                        const int64_t t = p.t0 + q.sec;
                        if (t < t0 || t >= t1 || !in_spans(t)) continue;
                        if (static_cast<int64_t>(out->size()) >= lim) {
                            *over = true;
                            return false;
                        }
                        IdRow r;
                        r.t = t;
                        r.track = p.track;
                        r.p = q;
                        r.h = p.hd[q.sec];
                        out->push_back(std::move(r));
                    }
                }
                return true;
            }, false, nullptr, false, nullptr);
        *cut = rd_end();
        if (*over) {
            out->clear();
            return ok;
        }
        std::sort(out->begin(), out->end(), [](const IdRow& a, const IdRow& b) { return a.t != b.t ? a.t < b.t : a.track < b.track; });
        const int64_t n = static_cast<int64_t>(out->size());
        if (max_rows > 0 && n > max_rows) {
            *every = (n + max_rows - 1) / max_rows;
            std::vector<IdRow> kept;
            kept.reserve(static_cast<size_t>(n / *every + 1));
            size_t best = 0;
            int64_t g = 0;
            for (size_t i = 0; i < out->size(); i++) {
                if (g > 0 && ((*out)[i].t - (*out)[i - 1].t) * 1000 > THIN_GAP_MIN_MS) {
                    kept.push_back(std::move((*out)[best]));
                    g = 0;
                }
                if (g == 0 || (*out)[i].p.conf > (*out)[best].p.conf) best = i;
                if (++g >= *every) {
                    kept.push_back(std::move((*out)[best]));
                    g = 0;
                }
            }
            if (g > 0) kept.push_back(std::move((*out)[best]));
            out->swap(kept);
        }
        // the lobes of the minutes the rows are in, a track at a time
        std::map<int64_t, std::set<int64_t>> mins;
        for (const auto& r : *out) mins[r.track].insert(r.t - ((r.t % bids::PIECE_S) + bids::PIECE_S) % bids::PIECE_S);
        for (const auto& [tr, ms] : mins) {
            std::map<int64_t, std::map<int, bids::DLobe>> lb;
            if (!id_lobes_mins(tr, tid, ms, &lb)) ok = false;
            for (auto& r : *out) {
                if (r.track != tr) continue;
                const int64_t m0 = r.t - ((r.t % bids::PIECE_S) + bids::PIECE_S) % bids::PIECE_S;
                auto a = lb.find(m0);
                if (a == lb.end()) continue;
                auto l = a->second.find(static_cast<int>(r.t - m0));
                if (l != a->second.end() && l->second.v.size() == static_cast<size_t>(BINS)) r.lobe = l->second.v;
            }
        }
        return ok;
    }
    // the same for a handle (I<track>.<hex> or X<plugin>.<hex>); false + *err: not one
    bool id_heat_rows_h(const std::string& h, int64_t t0, int64_t t1, const std::vector<std::pair<int64_t, int64_t>>& spans, int64_t max_rows, int64_t lim,
                        std::vector<IdRow>* out, int64_t* every, bool* cut, bool* over, bool* ok, std::string* err) {
        int64_t tr = 0;
        std::string tid, plugin;
        if (!h.empty() && h[0] == 'X' && bids::parse_xhandle(h, &plugin, &tid)) {
            const XPlugin xp(this, plugin);
            bool capped = false;
            const std::vector<int64_t> trs = db.db ? x_tracks(plugin, tid, t0, t1 - 1, false, &capped) : std::vector<int64_t>{};
            *ok = id_heat_rows(trs, tid, t0, t1, spans, max_rows, lim, out, every, cut, over);
            if (capped) *cut = true;
            return true;
        }
        if (!h.empty() && h[0] == 'I' && bids::parse_handle(h, &tr, &tid) && tr > 0) {
            *ok = id_heat_rows(std::vector<int64_t>{tr}, tid, t0, t1, spans, max_rows, lim, out, every, cut, over);
            return true;
        }
        *err = "not an ID's handle: " + h;
        return false;
    }
    // BRG_HIST_AT for an ID: its point in [t0, t1] nearest the bearing b in the frame (b < 0: the one nearest the
    // middle) - its bearing, confidence and the headings of its second, and (since 2026-12-20) its lobe of that
    // second when the recording has one (an older row: none - the page draws a line)
    std::string id_at(uint32_t req, int64_t tr, const std::string& tid, int64_t t0, int64_t t1, double b, int frame) {
        return id_at_x(req, std::vector<int64_t>{tr}, tid, t0, t1, b, frame, "", "", false);
    }
    // (an ID on every frequency: xh the X handle asked - "" for an I handle -, the ID's point among the tracks trs;
    // "track" / "mhz" the point's (no point: track 0), "plugin" echoed, "cut_cap" the directory had more tracks)
    // (a moments window, BRG_HIST_ATS: per_sec - every second in [t0, t1] with a point of the ID: what this answers for
    // that second alone (b -1), without its "req" - the object's members after it; *cut: the read limit)
    std::string id_at_x(uint32_t req, const std::vector<int64_t>& trs, const std::string& tid, int64_t t0, int64_t t1, double b, int frame, const std::string& xh,
                        const std::string& plugin, bool capped, std::map<int64_t, std::string>* per_sec = nullptr, bool* cut_out = nullptr,
                        bool* ok_out = nullptr) {
        flush();
        const double mid = 0.5 * (t0 + t1);
        double best = -1e18;
        bool found = false, arch_ = false;
        bids::DPt bp;
        bids::Hd bh;
        int64_t bt = 0, btr = 0;
        struct Pick {
            bids::DPt p;
            bids::Hd h;
            int64_t tr;
            bool arch;
        };
        std::map<int64_t, Pick> picks;   // (per_sec: second -> the first point read - BRG_HIST_AT's tie rule for one second)
        const std::set<std::string> want{tid};
        rd_begin();
        bool rok = true;   // (fix round 1, B4: an archive of the points not readable - "ok" false)
        if (db.db && !trs.empty())
            rok = each_piece_x(trs, t0 - (bids::PIECE_S - 1), t1, &want, [&](const bids::DPiece& p) {
                for (const auto& x : p.ids)
                    if (x.tid == tid) return true;
                return false;
            }, [&](const bids::DPiece& p) {
                for (const auto& x : p.ids) {
                    if (x.tid != tid || !x.have_pts) continue;
                    for (const auto& q : x.pts) {
                        const int64_t t = p.t0 + q.sec;
                        if (t < t0 || t > t1) continue;
                        if (per_sec) {
                            picks.insert({t, Pick{q, p.hd[q.sec], p.track, p.arch}});
                            continue;
                        }
                        double score;
                        if (b >= 0) {
                            const double fb = bids::frame_brg(q.brg / 10.0, p.hd[q.sec], frame);
                            if (!is_finite_value(fb)) continue;
                            const double dd = std::fabs(std::remainder(fb - b, 360.0));
                            score = -dd - 1e-6 * std::fabs(t - mid);
                        } else {
                            score = -std::fabs(t - mid);
                        }
                        if (score < best || (score == best && t >= bt)) continue;   // (a tie: the older - read newest first; the same second on two tracks: the first track)
                        best = score;
                        found = true;
                        bp = q;
                        bh = p.hd[q.sec];
                        bt = t;
                        btr = p.track;
                        arch_ = p.arch;
                    }
                }
                return true;
            }, false, nullptr, false, nullptr);
        // (the lobe per ID) the point's lobe: its minute's lobes read once a question
        std::map<std::pair<int64_t, int64_t>, std::map<int, bids::DLobe>> lobes;
        auto lobe_json = [&](std::ostream& o, int64_t t, int64_t ptr) {
            const int64_t m0 = t - ((t % bids::PIECE_S) + bids::PIECE_S) % bids::PIECE_S;
            auto it = lobes.find({ptr, m0});
            if (it == lobes.end()) {
                it = lobes.emplace(std::make_pair(ptr, m0), std::map<int, bids::DLobe>()).first;
                id_lobes_min(ptr, tid, m0, &it->second);
            }
            auto l = it->second.find(static_cast<int>(t - m0));
            if (l != it->second.end() && l->second.v.size() == static_cast<size_t>(BINS)) o << ",\"lobe\":\"" << b64(l->second.v.data(), BINS) << "\"";
        };
        // the object's members after "req"
        auto members = [&](std::ostream& o, bool fnd, const bids::DPt& qp, const bids::Hd& hd, int64_t t, int64_t ptr, bool ar) {
            const int64_t otr = xh.empty() ? trs.front() : fnd ? ptr : 0;
            o << "\"vfo\":-1,\"track\":" << otr << ",\"id\":\"" << (xh.empty() ? bids::handle(otr, tid) : xh) << "\",\"tid\":\"" << json_escape(tid) << "\"";
            if (!xh.empty()) {
                double mhz = 0;
                if (fnd) {
                    std::lock_guard<std::mutex> lk(SH().mu);
                    auto it = SH().tracks.find(ptr);
                    if (it != SH().tracks.end()) mhz = it->second.freq / 1e6;
                }
                o << ",\"plugin\":\"" << plugin << "\",\"mhz\":" << (fnd ? num(mhz, 6) : std::string("null")) << ",\"cut_cap\":" << (capped ? "true" : "false");
            }
            if (fnd) {
                const bool pos = (hd.flags & bids::FL_POS) && hd.has_pos;
                o << ",\"found\":true,\"t\":" << t << ",\"brg\":" << jnum(bids::frame_brg(qp.brg / 10.0, hd, frame), 1) << ",\"rec\":" << num(qp.brg / 10.0, 1)
                  << ",\"conf\":" << num(qp.conf / 255.0, 2) << ",\"n\":" << qp.n << ",\"north\":" << ((hd.flags & bids::FL_NORTH) ? "true" : "false")
                  << ",\"static\":" << ((hd.flags & bids::FL_STATIC) ? "true" : "false") << ",\"hdg_ok\":" << ((hd.flags & bids::FL_HDG_OK) ? "true" : "false")
                  << ",\"hdg\":" << ((hd.flags & bids::FL_NORTH) && hd.hdg != bids::NONE_H ? num(hd.hdg / 100.0, 2) : "null")
                  << ",\"lat\":" << (pos ? num(hd.lat / 1e7, 7) : "null") << ",\"lon\":" << (pos ? num(hd.lon / 1e7, 7) : "null") << ",\"arch\":" << (ar ? "true" : "false")
                  << ",\"hdgs\":" << hdgs_of(hd) << ",\"pos\":";
                if (pos) o << "{\"lat\":" << num(hd.lat / 1e7, 7) << ",\"lon\":" << num(hd.lon / 1e7, 7) << "}";
                else o << "null";
                lobe_json(o, t, ptr);
            } else {
                o << ",\"found\":false";
            }
        };
        const bool cut = rd_end();
        if (cut_out) *cut_out = cut;
        if (ok_out) *ok_out = rok;
        if (per_sec) {
            for (const auto& [t, pk] : picks) {
                std::ostringstream e;
                members(e, true, pk.p, pk.h, t, pk.tr, pk.arch);
                e << ",\"cut\":false";
                (*per_sec)[t] = e.str();
            }
            return std::string();
        }
        std::ostringstream o;
        o << "{\"brg_hist_at\":{\"req\":" << req << ",";
        members(o, found, bp, bh, bt, btr, arch_);
        o << ",\"cut\":" << (cut ? "true" : "false") << ",\"ok\":" << (rok ? "true" : "false") << "}}";
        return o.str();
    }

    // BRG_HIST_AT's ":1": the IDs heard in [t0, t1], each with its latest point there (the newest first, then the ID
    // text; at most MOMENT_IDS) - ",\"ids\":[..],\"ids_total\":N"
    std::string moment_ids(int64_t tr, int64_t t0, int64_t t1, int frame) {
        struct E {
            int64_t t = INT64_MIN, k = INT64_MIN;
            double brg = NAN;
            int conf = 0, n = 0;
            std::string plugin;
            bool packet = false;
        };
        std::map<std::string, E> m;
        bool ok = true;
        rd_begin();
        if (tr && db.db)
            ok = each_piece(tr, t0 - (bids::PIECE_S - 1), t1, nullptr, [&](const bids::DPiece& p) { return p.t0 + bids::PIECE_S - 1 > t1 || p.t0 < t0; },
                            [&](const bids::DPiece& p) {
                                for (const auto& x : p.ids) {
                                    auto take = [&](int64_t t, int brg, int conf, int n, int sec) {
                                        if (t < t0 || t > t1) return;
                                        E& e = m[x.tid];
                                        if (t < e.t || (t == e.t && p.k < e.k)) return;
                                        e.t = t;
                                        e.k = p.k;
                                        e.brg = bids::frame_brg(brg / 10.0, p.hd[sec], frame);
                                        e.conf = conf;
                                        e.n = n;
                                        e.plugin = x.plugin;
                                        e.packet = x.packet;
                                    };
                                    if (x.have_pts)
                                        for (const auto& q : x.pts) take(p.t0 + q.sec, q.brg, q.conf, q.n, q.sec);
                                    else
                                        take(p.t0 + x.l, x.lbrg, x.lconf, x.ln, x.l);
                                }
                                return true;
                            });
        const bool cut = rd_end();
        std::vector<std::pair<std::string, E>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.t != b.second.t ? a.second.t > b.second.t : a.first < b.first; });
        const size_t total = v.size();
        constexpr size_t MOMENT_IDS = 200;
        if (v.size() > MOMENT_IDS) v.resize(MOMENT_IDS);
        std::ostringstream o;
        o << ",\"ids\":[";
        bool first = true;
        for (const auto& [tid, e] : v) {
            const DirE d = dir_of(tr, tid);
            o << (first ? "" : ",") << "{\"h\":\"" << bids::handle(tr, tid) << "\",\"id\":\"" << json_escape(tid) << "\",\"label\":\"" << json_escape(d.label)
              << "\",\"plugin\":\"" << json_escape(e.plugin) << "\",\"packet\":" << (e.packet ? "true" : "false") << ",\"t\":" << e.t << ",\"brg\":" << jnum(e.brg, 1)
              << ",\"conf\":" << num(e.conf / 255.0, 2) << ",\"n\":" << e.n << "}";
            first = false;
        }
        o << "],\"ids_total\":" << total << ",\"ids_ok\":" << (ok ? "true" : "false") << ",\"ids_cut\":" << (cut ? "true" : "false");
        return o.str();
    }

    // ---- an ID on every frequency, jumping to activity (2026-12-06; docs "An ID on every frequency, jumping to
    // activity") ----------------------------------------------------------------------------------------------
    // a question's subject: a VFO, a track, one ID on one track (I handle) or one ID on every track (X handle)
    struct Subj {
        int kind = 0;   // 0 VFO, 1 track, 2 I<track>.<hex>, 3 X<plugin>.<hex>, 4 L<vfo> (a lane: vfo)
        int vfo = -1;
        int64_t track = 0;
        std::string tid, plugin, text;   // (text: as sent)
    };
    // the directory's entries of an ID text under a plugin: every track it was heard on (the index ids_tp; an empty
    // plugin matches only entries without one)
    struct XE {
        int64_t track = 0;
        std::string label;
        bool packet = false;
        int64_t first = 0, last = 0, npts = 0;
    };
    std::vector<XE> x_dir(const std::string& plugin, const std::string& tid) {
        std::vector<XE> v;
        sqlite3_stmt* q = nullptr;
        if (!db.db || sqlite3_prepare_v2(db.db, "SELECT track, label, packet, first_s, last_s, npts FROM ids WHERE tid=?1 AND IFNULL(plugin, '')=?2", -1, &q, nullptr) != SQLITE_OK)
            return v;
        sqlite3_bind_text(q, 1, tid.data(), static_cast<int>(tid.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(q, 2, plugin.data(), static_cast<int>(plugin.size()), SQLITE_TRANSIENT);
        while (sqlite3_step(q) == SQLITE_ROW) {
            XE e;
            e.track = sqlite3_column_int64(q, 0);
            e.label = col_bytes(q, 1);
            e.packet = sqlite3_column_int(q, 2) != 0;
            e.first = sqlite3_column_int64(q, 3);
            e.last = sqlite3_column_int64(q, 4);
            e.npts = sqlite3_column_int64(q, 5);
            v.push_back(std::move(e));
        }
        sqlite3_finalize(q);
        return v;
    }
    // the X forms' tracks: the directory's entries whose first..last meets [lo, hi] - at most X_TRACKS_MAX, those
    // nearest the reading's start first (desc: the newest last clipped to hi; asc: the oldest first clipped to lo);
    // among those alike (heard on both sides of the span's end - the directory says no more), the ones with the most
    // points recorded, then by track. *capped: there were more
    std::vector<int64_t> x_tracks(const std::string& plugin, const std::string& tid, int64_t lo, int64_t hi, bool asc, bool* capped) {
        std::vector<XE> v = x_dir(plugin, tid);
        v.erase(std::remove_if(v.begin(), v.end(), [&](const XE& e) { return e.last < lo || e.first > hi; }), v.end());
        std::sort(v.begin(), v.end(), [&](const XE& a, const XE& b) {
            const int64_t x = asc ? std::max(a.first, lo) : std::min(a.last, hi), y = asc ? std::max(b.first, lo) : std::min(b.last, hi);
            if (x != y) return asc ? x < y : x > y;
            return a.npts != b.npts ? a.npts > b.npts : a.track < b.track;
        });
        *capped = v.size() > X_TRACKS_MAX;
        std::vector<int64_t> trs;
        for (size_t i = 0; i < v.size() && i < X_TRACKS_MAX; i++) trs.push_back(v[i].track);
        return trs;
    }
    double track_mhz(int64_t tr, int* vfo = nullptr) {
        std::lock_guard<std::mutex> lk(SH().mu);
        auto it = SH().tracks.find(tr);
        if (vfo) *vfo = it == SH().tracks.end() ? -1 : it->second.vfo;
        return it == SH().tracks.end() ? 0.0 : it->second.freq / 1e6;
    }

    // BRG_HIST_Q / BRG_HIST_AT of an X handle: its tracks in the span (the directory), then an I handle's answer over
    // all of them together (the header's track 0; the moment's track / mhz those of its point)
    std::string x_hist(uint32_t req, const std::string& plugin, const std::string& tid, int64_t t0, int64_t t1, int rows, int frame) {
        flush();
        const XPlugin xp(this, plugin);
        bool capped = false;
        const std::vector<int64_t> trs = db.db ? x_tracks(plugin, tid, t0, t1 - 1, false, &capped) : std::vector<int64_t>{};
        return id_hist_x(req, trs, tid, t0, t1, rows, frame, 0, capped);
    }
    std::string x_at(uint32_t req, const std::string& plugin, const std::string& tid, int64_t t0, int64_t t1, double b, int frame) {
        flush();
        const XPlugin xp(this, plugin);
        bool capped = false;
        const std::vector<int64_t> trs = db.db ? x_tracks(plugin, tid, t0, t1, false, &capped) : std::vector<int64_t>{};
        return id_at_x(req, trs, tid, t0, t1, b, frame, bids::xhandle(plugin, tid), plugin, capped);
    }
    // BRG_HIST_IDW: where an ID (text + plugin) was heard - the directory only, the whole recording: per track its
    // frequency, the VFO on it now, the handle, the latest label, first / last heard, the points recorded. Newest
    // last first (then the track), at most 64
    std::string ids_where(uint32_t req, const std::string& plugin, const std::string& tid) {
        const int64_t st0 = steady_ms();
        flush();
        std::vector<XE> v = x_dir(plugin, tid);
        std::sort(v.begin(), v.end(), [](const XE& a, const XE& b) { return a.last != b.last ? a.last > b.last : a.track < b.track; });
        const size_t total = v.size();
        if (v.size() > X_TRACKS_MAX) v.resize(X_TRACKS_MAX);
        std::ostringstream o;
        o << "{\"brg_hist_idw\":{\"req\":" << req << ",\"id\":\"" << json_escape(tid) << "\",\"plugin\":\"" << plugin << "\",\"total\":" << total << ",\"n\":" << v.size()
          << ",\"tracks\":[";
        bool first = true;
        for (const auto& e : v) {
            int vfo = -1;
            const double mhz = track_mhz(e.track, &vfo);
            o << (first ? "" : ",") << "{\"track\":" << e.track << ",\"mhz\":" << num(mhz, 6) << ",\"vfo\":" << vfo << ",\"h\":\"" << bids::handle(e.track, tid)
              << "\",\"label\":\"" << json_escape(e.label) << "\",\"packet\":" << (e.packet ? "true" : "false") << ",\"first\":" << e.first << ",\"last\":" << e.last
              << ",\"recorded\":" << e.npts << "}";
            first = false;
        }
        o << "],\"ms\":" << steady_ms() - st0 << "}}";
        return o.str();
    }

    // BRG_HIST_IDT of an X handle: per TRACK of the ID its trace on BRG_HIST_Q's grid (ids_traces' rows: the circular
    // mean of its points in the frame per row - rows of a minute or more from the heads' frame sums), the newest
    // heard in the span first; total = its tracks with a point in the span (of what was read)
    std::string ids_traces_x(uint32_t req, const std::string& plugin, const std::string& tid, int64_t t0, int64_t t1, int rows, int frame, int mx) {
        const int64_t st0 = steady_ms();
        flush();
        const XPlugin xp(this, plugin);
        const double bin = static_cast<double>(t1 - t0) / rows;
        const bool fine = bin < 60;
        const int cap = std::max(1, std::min({mx, 64, static_cast<int>(290000 / (static_cast<int64_t>(rows) * 3 + 96))}));
        bool capped = false;
        const std::vector<int64_t> trs = db.db ? x_tracks(plugin, tid, t0, t1 - 1, false, &capped) : std::vector<int64_t>{};
        uint32_t flags = capped ? 4u : 0u;
        std::map<int64_t, size_t> at;
        for (size_t i = 0; i < trs.size(); i++) at[trs[i]] = i;
        std::vector<double> C(trs.size() * static_cast<size_t>(rows), 0.0), S(C.size(), 0.0);
        std::vector<int> W(C.size(), 0);
        std::vector<int64_t> last(trs.size(), INT64_MIN);
        const std::vector<float>& cs = cs_table();
        auto row_of = [&](double tc) { return static_cast<int>(std::floor((t1 - tc) / bin)); };
        const std::set<std::string> want{tid};
        rd_begin();
        if (!trs.empty() &&
            !each_piece_x(trs, t0 - (bids::PIECE_S - 1), t1 - 1, &want, [&](const bids::DPiece& p) {
                for (const auto& x : p.ids)
                    if (x.tid == tid) return fine || p.t0 < t0 || p.t0 + bids::PIECE_S > t1 || !x.fsum;
                return false;
            }, [&](const bids::DPiece& p) {
                auto it = at.find(p.track);
                if (it == at.end()) return true;
                if (p.arch) flags |= 1;
                for (const auto& x : p.ids) {
                    if (x.tid != tid) continue;
                    const size_t base = it->second * static_cast<size_t>(rows);
                    if (x.have_pts) {
                        for (const auto& q : x.pts) {
                            const int64_t t = p.t0 + q.sec;
                            if (t < t0 || t >= t1) continue;
                            last[it->second] = std::max(last[it->second], t);
                        }
                    } else {
                        last[it->second] = std::max(last[it->second], p.t0 + x.l);
                    }
                    if (fine) {
                        if (!x.have_pts) continue;
                        for (const auto& q : x.pts) {
                            const int64_t t = p.t0 + q.sec;
                            if (t < t0 || t >= t1) continue;
                            const int cd = bids::frame_cd(q.brg, p.hd[q.sec], frame);
                            const int r = row_of(t + 0.5);
                            if (cd < 0 || r < 0 || r >= rows) continue;
                            C[base + static_cast<size_t>(r)] += cs[2 * cd];
                            S[base + static_cast<size_t>(r)] += cs[2 * cd + 1];
                            W[base + static_cast<size_t>(r)]++;
                        }
                    } else {
                        // (ids_traces' per-minute rule: the minute in the row of its middle, its frame sums; the same
                        // table - each track's rows are its own trace's)
                        const int r = row_of(p.t0 + 30.0);
                        if (r < 0 || r >= rows) continue;
                        const size_t i = base + static_cast<size_t>(r);
                        if (x.fsum) {
                            const int c = x.fc[static_cast<size_t>(frame)];
                            if (c <= 0) continue;
                            W[i] += c;
                            const int mn = x.fmn[static_cast<size_t>(frame)];
                            if (mn < 0) continue;
                            const double m = c * x.fr[static_cast<size_t>(frame)] / 255.0;
                            C[i] += m * cs[2 * static_cast<size_t>(mn) * 10];
                            S[i] += m * cs[2 * static_cast<size_t>(mn) * 10 + 1];
                        } else if (x.have_pts) {
                            for (const auto& q : x.pts) {
                                const int cd = bids::frame_cd(q.brg, p.hd[q.sec], frame);
                                if (cd < 0) continue;
                                C[i] += cs[2 * cd];
                                S[i] += cs[2 * cd + 1];
                                W[i]++;
                            }
                        }
                    }
                }
                return true;
            }, false, nullptr, false, nullptr))
            flags |= 2;
        if (rd_end()) flags |= 16;
        std::vector<size_t> ord;
        for (size_t i = 0; i < trs.size(); i++)
            if (last[i] != INT64_MIN) ord.push_back(i);
        std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return last[a] != last[b] ? last[a] > last[b] : trs[a] < trs[b]; });
        const size_t total = ord.size();
        if (ord.size() > static_cast<size_t>(cap)) {
            ord.resize(static_cast<size_t>(cap));
            flags |= 4;
        }
        std::string m;
        put<uint32_t>(m, BRG_HIST_BIN_TYPE);
        put<uint32_t>(m, 3);
        put<uint32_t>(m, req);
        put<int32_t>(m, -1);
        put<int64_t>(m, 0);
        put<double>(m, static_cast<double>(t0));
        put<double>(m, static_cast<double>(t1));
        put<uint32_t>(m, static_cast<uint32_t>(rows));
        put<uint32_t>(m, static_cast<uint32_t>(frame));
        put<uint32_t>(m, static_cast<uint32_t>(ord.size()));
        put<uint32_t>(m, static_cast<uint32_t>(total));
        put<uint32_t>(m, flags | (fine ? 0u : 8u));
        put<uint32_t>(m, static_cast<uint32_t>(std::min<int64_t>(steady_ms() - st0, 0xffffffff)));
        for (size_t i : ord) {
            const std::string h = bids::handle(trs[i], tid), hz = std::to_string(std::llround(track_mhz(trs[i]) * 1e6));
            put<uint16_t>(m, static_cast<uint16_t>(h.size()));
            m += h;
            put<uint16_t>(m, static_cast<uint16_t>(hz.size()));
            m += hz;
            for (int r = 0; r < rows; r++) {
                const size_t j = i * static_cast<size_t>(rows) + static_cast<size_t>(r);
                const double b = W[j] > 0 ? bids::mean_deg(C[j], S[j], W[j]) : NAN;
                put<uint16_t>(m, is_finite_value(b) ? static_cast<uint16_t>(static_cast<int>(std::lround(b * 10)) % 3600) : uint16_t{0xffff});
            }
            for (int r = 0; r < rows; r++) m += static_cast<char>(std::min(W[i * static_cast<size_t>(rows) + static_cast<size_t>(r)], 255));
        }
        return m;
    }

    // ---- a track's heard minutes: the seconds with a MUSIC frame (nf > 0 - BRG_HIST_Q's "on") per minute, from the
    // store's minutes (the partial index mins_on: no histogram read), the worker's open minute and the archives'
    // minute blocks (their integer columns only: File::block_cols). f(minute, heard seconds, arch) - one call a
    // minute, its rows summed - in reading order (desc: the newest first; asc: the oldest), minutes in [lo, hi]; false
    // from f: stop. Counted against the read limit (a store row 16 bytes, an archive block what is read of it); under
    // it the first part in reading order, whole: *from = the last minute it may hold (as each_piece_x). false: an
    // archive could not be read. open_too: also the worker's open minutes (BRG_HIST_NEXT - their closed seconds are in
    // the store; BRG_HIST_Q's minute rows, and so BRG_HIST_ACT's, have only closed minutes)
    template <typename F> bool each_heard_min(int64_t tr, int64_t lo, int64_t hi, bool asc, F f, int64_t* from, bool open_too) {
        const Seen seen = seen_of(db.db);
        bool ok = true, stop = false;
        const int64_t NONE_T = asc ? INT64_MAX : INT64_MIN;
        auto first_of = [asc](int64_t a, int64_t b) { return asc ? a < b : a > b; };
        if (from) *from = asc ? hi : lo;
        // the archives' minute blocks of the track (only the files that hold its minutes and meet the span, each opened
        // when the reading reaches it)
        std::vector<arch::FileInfo> files, miss;
        std::vector<arch::File*> open;
        std::vector<std::shared_ptr<arch::File>> own;   // (a file let go once its last block is read - review fix)
        std::vector<int> pend;
        struct FB {
            size_t fi;
            arch::File::Block b;
        };
        std::vector<FB> todo;
        // (the files holding the track's minutes and meeting the span, in reading order by the first minute they may
        // hold - each opened only when the reading reaches it: a search that ends near its start opens one or two. A
        // file not readable - listed so - is in that order too: said (false) only when the reading reaches it - fix
        // round 1, F8: what the answer needed)
        struct FQ {
            int64_t key;
            size_t i;
            bool miss;
        };
        std::vector<FQ> fq;
        size_t fqi = 0;
        {
            bool complete = true;
            files = store_files_q(seen, &miss, &complete);
            if (!complete || seen.store.empty()) ok = false;
            auto key = [&](const arch::FileInfo& f) { return asc ? std::max(f.t0 - 60, lo) : std::min(f.t1, hi); };
            for (size_t i = 0; i < miss.size(); i++)
                if (!(miss[i].t1 < lo || miss[i].t0 - 60 > hi)) fq.push_back({key(miss[i]), i, true});
            open.resize(files.size(), nullptr);
            own.resize(files.size());
            pend.assign(files.size(), 0);
            for (size_t i = 0; i < files.size(); i++) {
                const auto& fi = files[i];
                if (fi.t1 < lo || fi.t0 - 60 > hi) continue;
                bool has = false;
                for (const auto& t : fi.tracks) has = has || (t.id == tr && t.mins > 0);
                if (has) fq.push_back({key(fi), i, false});
            }
            std::sort(fq.begin(), fq.end(), [&](const FQ& a, const FQ& b) { return a.key != b.key ? first_of(a.key, b.key) : a.miss != b.miss ? a.miss : a.i < b.i; });
        }
        auto bkey = [&](const FB& x) { return asc ? std::max(x.b.t0, lo) : std::min(x.b.t1, hi); };
        auto border = [&](const FB& a, const FB& b) {
            const int64_t x = bkey(a), y = bkey(b);
            return x != y ? first_of(x, y) : a.fi != b.fi ? a.fi < b.fi : a.b.id < b.b.id;
        };
        size_t bpos = 0;   // (the next block of todo to read)
        // the next file in reading order: its minute blocks into the blocks still to read (in order)
        auto open_next = [&]() {
            const FQ q = fq[fqi++];
            if (q.miss) {
                ok = false;
                return;
            }
            const size_t i = q.i;
            const auto& fi = files[i];
            own[i] = qfile(fi);
            arch::File* af = own[i].get();
            if (!af) {
                ok = false;
                return;
            }
            std::vector<arch::File::Block> bl;
            if (!af->blocks(arch::T_MINS, tr, lo, hi, &bl)) {
                read_fail(fi.name, af->last_rc(), rc_why(*af, ""));
                ok = false;
            }
            bool any = false;
            for (const auto& b : bl)
                if (seen.ok(fi, b)) {
                    todo.push_back({i, b});
                    pend[i]++;
                    any = true;
                }
            if (!any) own[i].reset();
            if (any) {
                open[i] = af;
                std::sort(todo.begin() + static_cast<std::ptrdiff_t>(bpos), todo.end(), border);
            }
        };
        // the open minutes of the worker (their closed seconds are in the store's seconds already)
        std::vector<std::pair<int64_t, int>> om;
        for (const auto& [k, m] : mins)
            if (open_too && k.first == tr && m.non > 0 && k.second >= lo && k.second <= hi) om.push_back({k.second, m.non});
        if (!asc) std::reverse(om.begin(), om.end());
        size_t oi = 0;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db.db, asc ? "SELECT t, non FROM mins WHERE track=? AND non>0 AND t>=? AND t<=? ORDER BY t ASC"
                                          : "SELECT t, non FROM mins WHERE track=? AND non>0 AND t>=? AND t<=? ORDER BY t DESC",
                               -1, &st, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(st, 1, tr);
        sqlite3_bind_int64(st, 2, lo);
        sqlite3_bind_int64(st, 3, hi);
        bool srow = sqlite3_step(st) == SQLITE_ROW;
        std::map<int64_t, std::pair<int, bool>> buf;   // minute -> heard seconds, from an archive
        std::string data;
        std::vector<arch::MinRow> rowsv;
        int64_t w = NONE_T, w_first = NONE_T;   // (fix round 2, G1: the first key's rows / blocks read whatever they cost)
        for (;;) {
            const int64_t nb = bpos < todo.size() ? bkey(todo[bpos]) : NONE_T;
            const int64_t ns = srow ? sqlite3_column_int64(st, 0) : NONE_T;
            const int64_t no = oi < om.size() ? om[oi].first : NONE_T;
            w = nb;
            if (first_of(ns, w)) w = ns;
            if (first_of(no, w)) w = no;
            // (a file not opened yet that may hold a minute at w or before it in reading order: opened first - after
            // the minutes complete before its first: a reader that stops there does not open it)
            const bool opn = fqi < fq.size() && !first_of(w, fq[fqi].key);
            const int64_t wk = opn ? fq[fqi].key : w;
            while (!stop && !buf.empty()) {
                auto it = asc ? buf.begin() : std::prev(buf.end());
                if (!first_of(it->first, wk)) break;
                if (!f(it->first, it->second.first, it->second.second)) stop = true;
                buf.erase(it);
            }
            if (stop) break;
            if (opn) {
                open_next();
                continue;
            }
            if (w == NONE_T) break;
            if (w_first == NONE_T) w_first = w;
            const bool frc = w == w_first;
            if (w == ns && srow) {
                if (!rd_take(MIN_ROW_COST, frc)) {
                    stop = true;
                    break;
                }
                rd_n_[RD_MIN_ROWS]++;
                buf[ns].first += sqlite3_column_int(st, 1);
                srow = sqlite3_step(st) == SQLITE_ROW;
            } else if (w == no && oi < om.size()) {
                buf[no].first += om[oi].second;
                oi++;
            } else {
                const FB& x = todo[bpos++];
                const auto& fi = files[x.fi];
                const std::shared_ptr<arch::File> cur = own[x.fi];   // (its last block: the file let go after it)
                arch::File* af = open[x.fi];
                if (--pend[x.fi] == 0) {
                    open[x.fi] = nullptr;
                    own[x.fi].reset();
                }
                if (!af) continue;
                rowsv.clear();
                bool good;
                if (x.b.codec == arch::CODEC_MINS) {
                    good = af->block_cols(x.b.id, &data);
                    if (good && !rd_take(ar_min_cost(static_cast<int64_t>(data.size())), frc)) {
                        stop = true;
                        break;
                    }
                    if (good) rd_n_[RD_AR_MIN_BYTES] += static_cast<int64_t>(data.size());
                    good = good && arch::decode_mins_cols(data.data(), data.size(), tr, &rowsv);
                } else {
                    good = af->block_data(x.b.id, &data);
                    if (good && !rd_take(ar_min_cost(static_cast<int64_t>(data.size())), frc)) {
                        stop = true;
                        break;
                    }
                    if (good) rd_n_[RD_AR_MIN_BYTES] += static_cast<int64_t>(data.size());
                    good = good && arch::decode_mins(data.data(), data.size(), tr, &rowsv, 0);
                }
                if (!good) {
                    read_fail_block(fi.name, x.b.id);
                    ok = false;
                    continue;
                }
                for (const auto& r : rowsv)
                    if (r.non > 0 && r.t >= lo && r.t <= hi) {
                        auto& e = buf[r.t];
                        e.first += r.non;
                        e.second = true;
                    }
            }
        }
        sqlite3_finalize(st);
        if (stop && from) *from = w == NONE_T ? (asc ? hi : lo) : asc ? std::min(hi, w - 1) : std::max(lo, w + 1);
        return ok;
    }
    // the heard seconds (nf > 0) of minute m of track tr as a 60-bit mask: from the store's seconds (ten minutes
    // read at once, the reading's way) and the archives' blocks of seconds holding the minute (a minute's seconds may
    // be in two chunks - one archived, one still in the store - whatever holds its minute row: every archive file
    // whose span meets the minute and holds seconds of the track; its block list read once a question, a block
    // decoded once) - every source's seconds together. Counted (sec_query_cost, ar_sec_cost); false:
    // the read limit; *bad: something not readable
    struct SecMasks {
        std::map<int64_t, uint64_t> st, ar;   // minute -> mask: read from the store / the archives
        std::set<int64_t> st_done;            // minutes the store's reading covered
        bool listed = false;
        Seen seen;
        std::vector<arch::FileInfo> files, miss;
        std::map<size_t, std::vector<arch::File::Block>> fblocks;   // file -> its blocks of seconds of the track
        std::set<std::pair<size_t, int64_t>> blocks_done;
        std::map<size_t, std::shared_ptr<arch::File>> own;          // (without the question's NavFiles)
    };
    bool sec_mask(int64_t tr, int64_t m, bool asc, SecMasks& c, uint64_t* out, bool* bad, bool force = false) {
        if (!c.st_done.count(m)) {
            const int64_t a = asc ? m : m - 540, b = asc ? m + 599 : m + 59;
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db.db, "SELECT t, nf FROM secs WHERE t>=? AND t<=? AND track=?", -1, &q, nullptr) != SQLITE_OK) {
                *bad = true;
                *out = 0;
                return true;
            }
            sqlite3_bind_int64(q, 1, a);
            sqlite3_bind_int64(q, 2, b);
            sqlite3_bind_int64(q, 3, tr);
            std::vector<int64_t> ts;
            int64_t nrows = 0;   // (every row the query passes - its cost - and the heard ones)
            while (sqlite3_step(q) == SQLITE_ROW) {
                nrows++;
                if (sqlite3_column_int64(q, 1) > 0) ts.push_back(sqlite3_column_int64(q, 0));
            }
            sqlite3_finalize(q);
            // (fix round 2, G4: the query counted even when it finds nothing - a damaged store's empty reads are bounded too)
            if (!rd_take(sec_query_cost(nrows, static_cast<int64_t>(ts.size())), force)) return false;
            rd_n_[RD_SEC_QUERIES]++;
            rd_n_[RD_SEC_ROWS] += nrows;
            for (int64_t x = a - (a % 60 + 60) % 60; x <= b; x += 60) c.st_done.insert(x);
            for (int64_t t : ts) c.st[t - (t % 60 + 60) % 60] |= uint64_t{1} << ((t % 60 + 60) % 60);
        }
        if (!c.listed) {
            c.listed = true;
            c.seen = seen_of(db.db);
            bool complete = true;
            c.files = store_files_q(c.seen, &c.miss, &complete);
        }
        // (a file not readable whose span meets the minute: its seconds may be there)
        for (const auto& f : c.miss)
            if (!(f.t1 < m || f.t0 > m + 59)) *bad = true;
        for (size_t i = 0; i < c.files.size(); i++) {
            const auto& fi = c.files[i];
            if (fi.t1 < m || fi.t0 > m + 59) continue;
            bool has = false;
            for (const auto& t : fi.tracks) has = has || (t.id == tr && t.secs > 0);
            if (!has) continue;
            arch::File* af = nullptr;
            std::shared_ptr<arch::File> held;   // (the question's set: held for this minute only - review fix)
            auto open = [&] {
                if (!af) {
                    if (c.own[i]) {
                        af = c.own[i].get();
                    } else {
                        held = qfile(fi);
                        if (!t_qf) c.own[i] = held;
                        af = held.get();
                    }
                }
                return af != nullptr;
            };
            auto fb = c.fblocks.find(i);
            if (fb == c.fblocks.end()) {
                std::vector<arch::File::Block> bl;
                if (!open()) {
                    *bad = true;
                    c.fblocks[i] = {};
                    continue;
                }
                if (!af->blocks(arch::T_SECS, tr, INT64_MIN / 4, INT64_MAX / 4, &bl)) *bad = true;
                fb = c.fblocks.emplace(i, std::move(bl)).first;
            }
            std::string data;
            std::vector<arch::SecRow> v;
            for (const auto& blk : fb->second) {
                if (blk.t1 < m || blk.t0 > m + 59 || !c.seen.ok(fi, blk) || c.blocks_done.count({i, blk.id})) continue;
                if (!open() || !af->block_data(blk.id, &data)) {
                    c.blocks_done.insert({i, blk.id});
                    *bad = true;
                    continue;
                }
                if (!rd_take(ar_sec_cost(static_cast<int64_t>(data.size()), blk.n), force)) return false;   // (not read: a later call reads it again)
                rd_n_[RD_AR_SEC_BYTES] += static_cast<int64_t>(data.size());
                rd_n_[RD_AR_SEC_ROWS] += blk.n;
                c.blocks_done.insert({i, blk.id});
                v.clear();
                if (!arch::decode_secs_head(data.data(), data.size(), tr, &v)) {   // (t and nf only: the lobes checked, not decoded)
                    read_fail_block(fi.name, blk.id);
                    *bad = true;
                    continue;
                }
                for (const auto& r : v)
                    if (r.nf > 0) c.ar[r.t - (r.t % 60 + 60) % 60] |= uint64_t{1} << ((r.t % 60 + 60) % 60);
            }
        }
        uint64_t x = 0;
        if (auto it = c.st.find(m); it != c.st.end()) x |= it->second;
        if (auto it = c.ar.find(m); it != c.ar.end()) x |= it->second;
        *out = x;
        return true;
    }
    // ---- the run search: heard seconds offered in reading order as segments (a..b, n seconds heard, none of them
    // more than the gap apart: a second alone, or a part of a minute known contiguous enough); the run grows while
    // the next segment is within the gap of the run's far end
    struct Run {
        int dir = -1;
        int64_t gap = 1;
        bool started = false, done = false;
        int64_t t0 = 0, t1 = 0, n = 0, cur = 0;   // cur: the run's far end (dir -1: its oldest second; 1: its newest)
        // (a VFO / track: the far end not known to the second - exact false - while the last minute taken was taken by
        // its count alone: cur is a heard second of minute pa..pa + 59, read from its seconds only when needed)
        bool exact = true;
        int64_t pa = 0;
        // (fix round 1, F3: the run as it was before the minutes taken by their count since it was last known to the
        // second - what is answered when the reading stops before their seconds are read)
        int64_t ex_cur = 0, ex_n = 0;
        void keep_exact() {
            if (exact) ex_cur = cur, ex_n = n;
        }
        void back_to_exact() {
            if (exact) return;
            cur = ex_cur;
            n = ex_n;
            exact = true;
        }
        // a segment [a, b] with n seconds (in reading order: dir -1 the newest segment first)
        void seg(int64_t a, int64_t b, int64_t k) {
            if (done || k <= 0) return;
            if (!started) {
                started = true;
                if (dir < 0) t1 = b, cur = a;
                else t0 = a, cur = b;
                n = k;
                return;
            }
            if (dir < 0 ? cur - b > gap : a - cur > gap) {
                finish();
                return;
            }
            n += k;
            cur = dir < 0 ? a : b;
        }
        // nothing heard before second x (in reading order: dir -1 nothing newer than x is left... x the newest second
        // still to come): the run ends when x is beyond the gap
        void until(int64_t x) {
            if (started && !done && (dir < 0 ? cur - x > gap : x - cur > gap)) finish();
        }
        void finish() {
            if (done) return;
            done = true;
            if (dir < 0) t0 = cur;
            else t1 = cur;
        }
        // the seconds of a 60-bit mask of minute m as segments, in reading order, only those beyond t
        void mask(int64_t m, uint64_t x, int64_t t) {
            for (int i = 0; i < 60 && !done; i++) {
                const int s = dir < 0 ? 59 - i : i;
                if (!(x >> s & 1)) continue;
                const int64_t sec = m + s;
                if (dir < 0 ? sec >= t : sec <= t) continue;
                seg(sec, sec, 1);
            }
        }
    };
    std::string next_json(uint32_t req, const Subj& s, int vfo, int64_t tr, int64_t t, int dir, int64_t gap, const Run& r, bool arch_, bool ok, bool cut,
                          int64_t st0, bool capped, int64_t to) {
        std::ostringstream o;
        const bool found = r.started;
        o << "{\"brg_hist_next\":{\"req\":" << req << ",\"vfo\":" << vfo << ",\"track\":" << tr << ",\"h\":\"" << json_escape(s.text) << "\",\"t\":" << t
          << ",\"dir\":" << dir << ",\"gap\":" << gap << ",\"found\":" << (found ? "true" : "false");
        if (found) o << ",\"t0\":" << r.t0 << ",\"t1\":" << r.t1 << ",\"n\":" << r.n;
        o << ",\"to\":" << to << ",\"arch\":" << (arch_ ? "true" : "false") << ",\"ok\":" << (ok ? "true" : "false") << ",\"cut\":" << (cut ? "true" : "false");
        if (s.kind == 3) o << ",\"cut_cap\":" << (capped ? "true" : "false");
        o << ",\"ms\":" << steady_ms() - st0 << "}}";
        return o.str();
    }
    // BRG_HIST_NEXT: the nearest run of heard seconds beyond t (dir -1: the newest heard second before t and the
    // seconds before it while two neighbours are at most gap apart; 1: the oldest after t, forwards) - searched over the
    // subject's whole recording away from t, within the read limit
    std::string next_run(uint32_t req, const Subj& s, int64_t t, int dir, int64_t gap) {
        if (s.kind == 4) return lane_next(req, s, t, dir, gap);
        const int64_t st0 = steady_ms();
        flush();
        const bool asc = dir > 0;
        Run r;
        r.dir = dir;
        r.gap = gap;
        bool ok = true, arch_ = false, capped = false;
        int64_t from = 0;
        const int64_t BIG = int64_t{1} << 40;
        // the minutes searched: dir -1 up to the one holding t - 1, dir 1 from the one holding t + 1
        const int64_t lo = asc ? floor_div(t + 1, 60) * 60 : -BIG, hi = asc ? BIG : floor_div(t - 1, 60) * 60;
        int vfo = s.kind == 0 ? s.vfo : -1;
        int64_t tr = s.kind == 0 ? track_of(s.vfo) : s.kind == 3 ? 0 : s.track;
        const NavFiles nfq(this);
        const XPlugin xp(this, s.plugin, s.kind == 3);
        rd_begin(std::min(ID_READ_MAX, NAV_READ_MAX));
        if (db.db && (s.kind <= 1)) {
            if (tr) {
                SecMasks c;
                bool bad = false, first_min = true;
                int64_t lim_m = INT64_MIN;
                // (the far end to the second: the seconds of the minute taken by its count. false: the read limit)
                auto resolve = [&]() {
                    if (r.exact) return true;
                    uint64_t x = 0;
                    if (!sec_mask(tr, r.pa, asc, c, &x, &bad)) return false;
                    // (dir 1: its newest heard second; -1: its oldest. None - its seconds not found (not readable): the
                    // run as last known to the second, the minutes taken by their count since not counted)
                    for (int i = 0; i < 60; i++) {
                        const int sc = asc ? 59 - i : i;
                        if (x >> sc & 1) {
                            r.cur = r.pa + sc;
                            r.exact = true;
                            r.keep_exact();
                            return true;
                        }
                    }
                    bad = true;
                    r.back_to_exact();
                    return true;
                };
                ok = each_heard_min(tr, lo, hi, asc, [&](int64_t m, int non, bool ar) {
                    arch_ = arch_ || ar;
                    const bool straddle = asc ? m <= t : m + 59 >= t;
                    // (fix round 2, G1: the first minute given read to the second whatever it costs - a step gets past it)
                    const bool frc = first_min;
                    first_min = false;
                    // a minute's heard seconds are in m..m + 59; the run's far end in cur (or in pa..pa + 59): the
                    // distance between them at best / at worst
                    if (r.started) {
                        const int64_t clo = r.exact ? r.cur : r.pa, chi = r.exact ? r.cur : r.pa + 59;
                        const int64_t best = asc ? m - chi : clo - (m + 59), worst = asc ? (m + 59) - clo : chi - m;
                        if (best > gap) {
                            if (!resolve()) {
                                lim_m = r.pa;
                                return false;
                            }
                            r.finish();
                            return false;
                        }
                        // (no break inside the minute either: every second heard, or its unheard ones fewer than the gap)
                        const bool whole = !straddle && (non == 60 || gap >= 61 - non);
                        if (whole && worst <= gap) {
                            r.keep_exact();
                            r.n += non;
                            if (non == 60) {
                                r.exact = true;
                                r.cur = asc ? m + 59 : m;
                                r.keep_exact();
                            } else {
                                r.exact = false;
                                r.pa = m;
                            }
                            return true;
                        }
                        if (!resolve()) {
                            lim_m = r.pa;
                            return false;
                        }
                    }
                    if (non == 60 && !straddle) {
                        r.seg(m, m + 59, 60);
                    } else {
                        uint64_t x = 0;
                        if (!sec_mask(tr, m, asc, c, &x, &bad, frc)) {
                            lim_m = m;
                            return false;
                        }
                        // (G4: a heard minute whose seconds are nowhere - a damaged store: not readable, said)
                        if (x == 0) bad = true;
                        r.mask(m, x, t);
                    }
                    return !r.done;
                }, &from, true);
                if (r.started && !r.done && !r.exact && lim_m == INT64_MIN && !resolve()) lim_m = r.pa;
                // (not read to the second - the read limit: the run as last known to the second; the reading goes on
                // from its far end)
                const bool dropped = !r.exact;
                r.back_to_exact();
                if (bad) ok = false;
                if (lim_m != INT64_MIN) {
                    // (the read limit reached while a minute's seconds were read: nothing from that minute on - or, the
                    // minutes taken by their count dropped, nothing beyond the run's far end)
                    rd_cut_ = true;
                    from = asc ? lim_m - 1 : lim_m + 60;
                    if (dropped) from = asc ? r.cur - 60 : r.cur;
                }
            }
        } else if (db.db) {
            std::vector<int64_t> trs;
            if (s.kind == 2) trs.push_back(s.track);
            else trs = x_tracks(s.plugin, s.tid, asc ? t + 1 : -BIG, asc ? BIG : t - 1, asc, &capped);
            const std::set<std::string> want{s.tid};
            // per minute: which pieces' points are needed - the minute holding t (its seconds on both sides), two tracks
            // whose first..last overlap (a second heard on both is one second), a piece whose seconds may be more than
            // the gap apart inside it (l - f > gap and not every second between heard)
            const MinHook hook = [&](std::vector<bids::DPiece*>& ps) {
                std::vector<std::pair<bids::DPiece*, const bids::DId*>> hit;
                for (auto* p : ps)
                    for (const auto& x : p->ids)
                        if (x.tid == s.tid) hit.push_back({p, &x});
                for (auto& [p, x] : hit) {
                    if (x->have_pts) continue;
                    const int64_t f = p->t0 + x->f, l = p->t0 + x->l;
                    bool w = asc ? (f <= t && l > t) : (f < t && l >= t);
                    w = w || (x->l - x->f > gap && x->npts < x->l - x->f + 1);
                    for (auto& [p2, x2] : hit)
                        if (p2 != p && !(p2->t0 + x2->l < f || p2->t0 + x2->f > l)) w = true;
                    p->want_pts = p->want_pts || w;
                }
            };
            int64_t cm = asc ? INT64_MIN : INT64_MAX;   // the minute being gathered
            struct Sg {
                int64_t a, b, n;
            };
            std::vector<Sg> sgs;
            std::set<int64_t> secs1;   // (its seconds known one by one: a second on two tracks once)
            auto close_min = [&] {
                for (int64_t x : secs1) sgs.push_back({x, x, 1});
                secs1.clear();
                std::sort(sgs.begin(), sgs.end(), [&](const Sg& a, const Sg& b) { return asc ? a.a < b.a : a.b > b.b; });
                for (const auto& g : sgs) r.seg(g.a, g.b, g.n);
                sgs.clear();
            };
            if (!trs.empty())
                ok = each_piece_x(trs, lo, hi, &want, [&](const bids::DPiece& p) { return p.want_pts; }, [&](const bids::DPiece& p) {
                    if (p.t0 != cm) {
                        if (cm != (asc ? INT64_MIN : INT64_MAX)) close_min();
                        cm = p.t0;
                        r.until(asc ? cm : cm + 59);
                        if (r.done) return false;
                    }
                    if (p.arch) arch_ = true;
                    for (const auto& x : p.ids) {
                        if (x.tid != s.tid) continue;
                        if (x.have_pts) {
                            for (const auto& q : x.pts) {
                                const int64_t sec = p.t0 + q.sec;
                                if (asc ? sec > t : sec < t) secs1.insert(sec);
                            }
                        } else {
                            // (the head: no second beyond t's side lost - hook - and no gap inside)
                            const int64_t f = p.t0 + x.f, l = p.t0 + x.l;
                            if (asc ? f > t : l < t) sgs.push_back({f, l, x.npts});
                        }
                    }
                    return true;
                }, false, &from, asc, &hook);
            if (cm != (asc ? INT64_MIN : INT64_MAX) && !r.done) close_min();
        }
        bool cut = rd_end();
        // (fix round 2, G1) to: the second the search reached - dir -1: [to, t) searched; 1: (t, to]
        const int64_t reach = asc ? floor_div(from, 60) * 60 + 59 : floor_div(from + 59, 60) * 60;
        if (!r.done && r.started) {
            // the end of what was read: complete when nothing unread can join (all of it beyond the gap). Under a cut the
            // minutes complete are those past from (a minute key or a bound): unread seconds dir -1 before the minute
            // at or after from, dir 1 from the minute after the one holding from
            const int64_t edge = asc ? floor_div(from, 60) * 60 + 60 : floor_div(from + 59, 60) * 60 - 1;
            if (!cut) r.finish();
            else if (asc ? edge - r.cur > gap : r.cur - edge > gap) {
                r.finish();
                cut = false;
            } else {
                r.finish();
            }
        } else if (r.done) {
            cut = false;
        }
        int64_t to = t;
        if (r.started) {
            to = asc ? r.t1 : r.t0;   // (the run's far end)
        } else if (cut) {
            to = reach;               // (where to ask again)
        } else if (db.db) {
            // (nothing beyond t: the subject's recording searched to its edge)
            const auto [ra, rb] = subj_span(s, tr, nullptr);
            if (rb > ra) to = asc ? std::max(t, rb - 1) : std::min(t, ra);
        }
        return next_json(req, s, vfo, tr, t, dir, gap, r, arch_, ok, cut, st0, capped, to);
    }

    // the subject's recording [a, b) (0, 0: none): a VFO / track - its recording (the oldest held, the track's last
    // second); an ID - its directory's (an X: of the tracks in only, nullptr: every track). BRG_HIST_ACT's 0:0,
    // BRG_HIST_NEXT's "to" when nothing was found and nothing cut (fix round 2, G1)
    std::pair<int64_t, int64_t> subj_span(const Subj& s, int64_t tr, const std::vector<int64_t>* only) {
        int64_t a = INT64_MAX, b = INT64_MIN;
        if (s.kind <= 1) {
            if (!tr) return {0, 0};
            // (fix round 1: F8 - a file of the store not readable now is in the span with its days (said by flag 2,
            // not covered): its tracks as last known, or - not known - from the track's first second; F5 - the
            // worker's open minutes too: their closed seconds are counted)
            int64_t first = 0, last = 0;
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                auto it = SH().tracks.find(tr);
                if (it != SH().tracks.end()) first = it->second.first_s, last = it->second.last_s;
                for (const auto& f : SH().files) {
                    if (f.store != SH().store) continue;
                    bool has = false;
                    for (const auto& x : f.tracks) has = has || (x.id == tr && x.mins > 0);
                    if (has || (!f.ok && f.tracks.empty() && f.t1 >= first)) a = std::min(a, f.t0);
                }
            }
            const int64_t sm = db.scalar(("SELECT IFNULL(MIN(t), " + std::to_string(INT64_MAX) + ") FROM mins").c_str());
            a = std::max(first, std::min(a, sm));
            b = last + 1;
            for (const auto& [k, m] : mins)
                if (k.first == tr && m.non > 0) a = std::min(a, k.second), b = std::max(b, k.second + 60);
            if (a == INT64_MAX || a >= b) a = b = 0;
        } else {
            for (const auto& e : s.kind == 2 ? std::vector<XE>{} : x_dir(s.plugin, s.tid))
                if (!only || std::find(only->begin(), only->end(), e.track) != only->end()) a = std::min(a, e.first), b = std::max(b, e.last + 1);
            if (s.kind == 2) {
                const DirE d = dir_of(s.track, s.tid);
                if (d.found) a = d.first, b = d.last + 1;
            }
            if (a == INT64_MAX) a = b = 0;
        }
        return {a, b};
    }
    // BRG_HIST_ACT: heard seconds per row (BRG_HIST_Q's grid; 0:0 the subject's whole recording) - binary type 12 sub 4
    std::string activity(uint32_t req, const Subj& s, int64_t t0, int64_t t1, int rows) {
        if (s.kind == 4) return lane_activity(req, s, t0, t1, rows);
        flush();
        const NavFiles nfq(this);
        const XPlugin xp(this, s.plugin, s.kind == 3);
        int vfo = s.kind == 0 ? s.vfo : -1;
        int64_t tr = s.kind == 0 ? track_of(s.vfo) : s.kind == 3 ? 0 : s.track;
        uint32_t flags = 0;
        const bool whole = t0 == 0 && t1 == 0;
        std::vector<int64_t> trs;
        bool capped = false;
        const int64_t BIG = int64_t{1} << 40;
        if (db.db) {
            if (s.kind <= 1) {
                if (tr) trs.push_back(tr);
            } else if (s.kind == 2) {
                trs.push_back(s.track);
            } else {
                // (the minutes holding the part counted, whole: a minute or more per row puts a whole minute in the row of
                // its middle - a track heard only in its seconds before t0 / from t1 on counts there too)
                trs = whole ? x_tracks(s.plugin, s.tid, -BIG, BIG, false, &capped)
                            : x_tracks(s.plugin, s.tid, floor_div(std::max(t0, t1 - ID_SPAN_MAX_S), 60) * 60, floor_div(t1 - 1, 60) * 60 + 59, false, &capped);
            }
        }
        if (whole && !trs.empty()) {
            auto [a, b] = subj_span(s, tr, &trs);
            // (whole minutes: a minute's row is the one of its middle - the first and the last minute inside the span)
            if (b > a) {
                a = floor_div(a, 60) * 60;
                b = floor_div(b - 1, 60) * 60 + 60;
            }
            t0 = a;
            t1 = b;
        }
        std::vector<double> cnt(static_cast<size_t>(rows), 0.0);
        double c0 = t0, c1 = t1;
        if (t1 > t0) {
            // (the rows' kind whatever is found: per-minute rows; a VFO's / track's rows under a minute coarse)
            const double bin = static_cast<double>(t1 - t0) / rows;
            if (bin >= 60) flags |= 8;
            if (s.kind >= 2) c0 = static_cast<double>(std::max(t0, t1 - ID_SPAN_MAX_S));
        }
        if (t1 > t0 && !trs.empty()) {
            const double bin = static_cast<double>(t1 - t0) / rows;
            const bool fine = bin < 60;
            // (a second's row - its middle, sec + 0.5 - and a minute's - its middle, m + 30 - in integer arithmetic: a point
            // on a row's edge goes to the same row on every machine and build; the spans' <= 12 digits keep it in range)
            const int64_t span2 = 2 * (t1 - t0);
            auto row_sec = [&](int64_t sec) { return static_cast<int>(std::clamp<int64_t>(floor_div((2 * (t1 - sec) - 1) * rows, span2), -1, rows)); };
            auto row_min = [&](int64_t m) { return static_cast<int>(std::clamp<int64_t>(floor_div((2 * (t1 - m) - 60) * rows, span2), -1, rows)); };
            // (a VFO's / track's rows under a minute read seconds: ACT_READ_MAX, ~150 ms here - fix round 2, G2; an ID's /
            // X's read heads within span_max, as Q / IDT do)
            rd_begin(fine && s.kind <= 1 ? std::min(ID_READ_MAX, ACT_READ_MAX) : ID_READ_MAX);
            if (s.kind <= 1) {
                // (a VFO / track: its heard minutes, the open ones too (their closed seconds, as BRG_HIST_NEXT reads them)
                // - rows of a minute or more: the minute in the row of its middle; shorter rows (fix round 1, F4): every
                // heard second in its own row, as BRG_HIST_Q's - a minute heard throughout from its count, the others
                // from their seconds, within the read bound: beyond, cut - the rows older than c0 not covered)
                int64_t from = 0, lim_m = INT64_MIN;
                bool ar = false, bad = false;
                SecMasks sm;
                if (!each_heard_min(tr, t0 - 59, t1 - 1, false, [&](int64_t m, int non, bool a) {
                        ar = ar || a;
                        if (!fine) {
                            const int r = row_min(m);
                            if (r >= 0 && r < rows) cnt[static_cast<size_t>(r)] += non;
                            return true;
                        }
                        uint64_t x = ~uint64_t{0};
                        if (non < 60 && !sec_mask(tr, m, false, sm, &x, &bad)) {
                            lim_m = m;
                            return false;
                        }
                        if (x == 0) bad = true;   // (fix round 2, G4: a heard minute whose seconds are nowhere - said, flag 2)
                        for (int i = 0; i < 60; i++) {
                            const int64_t sec = m + i;
                            if (sec < t0 || sec >= t1 || !(x >> i & 1)) continue;
                            const int r = row_sec(sec);
                            if (r >= 0 && r < rows) cnt[static_cast<size_t>(r)] += 1;
                        }
                        return true;
                    }, &from, true))
                    flags |= 2;
                if (bad) flags |= 2;
                if (ar) flags |= 1;
                const bool cut = rd_end();
                if (lim_m != INT64_MIN) from = lim_m + 60;
                if (cut || lim_m != INT64_MIN) {
                    flags |= 16;
                    c0 = std::min<double>(c1, std::max<double>(t0, static_cast<double>(floor_div(from + 59, 60) * 60)));
                }
            } else {
                // (an ID / X: its points, covering at most the newest span_max - rows of a minute or more from the pieces'
                // heads (a minute in the row of its middle; a minute heard on two tracks whose first..last overlap: their
                // points, a second on both once), shorter rows from the points)
                const int64_t cs = std::max(t0, t1 - ID_SPAN_MAX_S);
                const int64_t lo = floor_div(cs, 60) * 60;   // (the minute holding the span's start: its seconds before cs not counted in rows under a minute)
                c0 = static_cast<double>(cs);
                const std::set<std::string> want{s.tid};
                const MinHook hook = [&](std::vector<bids::DPiece*>& ps) {
                    std::vector<std::pair<bids::DPiece*, const bids::DId*>> hit;
                    for (auto* p : ps)
                        for (const auto& x : p->ids)
                            if (x.tid == s.tid) hit.push_back({p, &x});
                    for (auto& [p, x] : hit) {
                        if (fine) {
                            p->want_pts = true;
                            continue;
                        }
                        for (auto& [p2, x2] : hit)
                            if (p2 != p && !(x2->l < x->f || x2->f > x->l)) p->want_pts = true;
                    }
                };
                int64_t cm = INT64_MAX, from = lo;
                std::set<int64_t> secs1;
                int64_t heads = 0;
                auto close_min = [&] {
                    if (cm == INT64_MAX) return;
                    if (!fine) {
                        const int r = row_min(cm);
                        if (r >= 0 && r < rows) cnt[static_cast<size_t>(r)] += static_cast<double>(heads + static_cast<int64_t>(secs1.size()));
                    } else {
                        for (int64_t sec : secs1) {
                            if (sec < c0 || sec >= t1) continue;
                            const int r = row_sec(sec);
                            if (r >= 0 && r < rows) cnt[static_cast<size_t>(r)] += 1;
                        }
                    }
                    secs1.clear();
                    heads = 0;
                };
                if (!each_piece_x(trs, lo, t1 - 1, &want, [&](const bids::DPiece& p) { return p.want_pts; }, [&](const bids::DPiece& p) {
                        if (p.t0 != cm) {
                            close_min();
                            cm = p.t0;
                        }
                        if (p.arch) flags |= 1;
                        for (const auto& x : p.ids) {
                            if (x.tid != s.tid) continue;
                            if (x.have_pts)
                                for (const auto& q : x.pts) secs1.insert(p.t0 + q.sec);
                            else
                                heads += x.npts;
                        }
                        return true;
                    }, false, &from, false, &hook))
                    flags |= 2;
                close_min();
                if (rd_end()) {
                    flags |= 16;
                    c0 = std::min<double>(c1, std::max<double>(c0, static_cast<double>(floor_div(from + 59, 60) * 60)));
                }
            }
        } else if (!(t1 > t0)) {
            c0 = c1 = 0;
        }
        if (capped) flags |= 64;
        // (rows older than the part covered: unknown - 0)
        std::string m;
        put<uint32_t>(m, BRG_HIST_BIN_TYPE);
        put<uint32_t>(m, 4);
        put<uint32_t>(m, req);
        put<int32_t>(m, vfo);
        put<int64_t>(m, s.kind == 3 ? 0 : tr);
        put<double>(m, static_cast<double>(t0));
        put<double>(m, static_cast<double>(t1));
        put<uint32_t>(m, static_cast<uint32_t>(rows));
        put<uint32_t>(m, flags);
        put<double>(m, c0);
        put<double>(m, c1);
        for (int r = 0; r < rows; r++) put<uint16_t>(m, static_cast<uint16_t>(std::clamp<int64_t>(std::llround(cnt[static_cast<size_t>(r)]), 0, 65535)));
        return m;
    }

    // ---- lanes by decimator, a moments window (2026-12-15; docs "Lanes by decimator, a moments window") ---------------
    // [a, b) inside one of the disjoint intervals
    static bool iv_cover(const std::vector<std::pair<int64_t, int64_t>>& iv, int64_t a, int64_t b) {
        auto it = std::upper_bound(iv.begin(), iv.end(), std::make_pair(a, INT64_MAX));
        return it != iv.begin() && b <= std::prev(it)->second;
    }
    // the heard seconds (BRG_HIST_ACT's "heard": nf > 0) of lanes - each its runs per track - in [t0, t1). fine (cells
    // under a minute): each heard second inside a run to sec(lane, second); else each heard minute that meets a run of
    // the lane on its track, its middle in [t0, t1), to min(lane, minute, heard seconds) - whole: a minute shared by two
    // decimators counts for both. Read the newest first in slabs (every lane's part of a slab before the next older
    // one) within the read limit begun (rd_begin): returns the second from which the counts are complete (t0: all - the
    // slab being read when the limit was reached is not). *flags |= 1 something archived, 2 something not readable
    // (unread: the parts not readable - an archive of the track that failed: the lane's runs on it in the slab; a heard
    // minute whose seconds were not found: its part - to unread(lane, a, b) when given)
    template <typename FS, typename FM>
    int64_t lane_heard(const std::vector<const TrackIvs*>& lanes, int64_t t0, int64_t t1, bool fine, FS sec, FM min, uint32_t* flags,
                       const std::function<void(size_t, int64_t, int64_t)>& unread = nullptr) {
        const int64_t slab = fine ? 3 * 3600 : std::max<int64_t>(86400, (t1 - t0 + 7) / 8);
        std::map<int64_t, SecMasks> sms;   // (per track: its seconds' reading)
        bool first = true;
        for (int64_t hi = t1; hi > t0; hi -= slab) {
            const int64_t lo = std::max(t0, hi - slab);
            for (size_t li = 0; li < lanes.size(); li++)
                for (const auto& tiv : *lanes[li]) {
                    // (named variables, not structured bindings: the lambda below captures them - Apple clang 14 refuses
                    // a capture of a structured binding)
                    const int64_t tr = tiv.first;
                    const std::vector<std::pair<int64_t, int64_t>>& iv = tiv.second;
                    if (!meets_ivs(iv, lo - 60, hi + 60)) continue;
                    bool ar = false, bad = false, lim = false;
                    int64_t from = 0;
                    const bool ok = each_heard_min(tr, lo - 59, hi - 1, false, [&](int64_t m, int non, bool a) {
                        ar = ar || a;
                        if (!fine) {
                            if (m + 30 < lo || m + 30 >= hi || !meets_ivs(iv, m, m + 60)) return true;
                            min(li, m, non);
                            return true;
                        }
                        const int64_t sa = std::max(m, lo), sb = std::min(m + 60, hi);
                        if (sb <= sa || !meets_ivs(iv, sa, sb)) return true;
                        uint64_t x = ~uint64_t{0};
                        // (a minute heard throughout inside one run: by its count; else its seconds - the first read whatever
                        // it costs: a question always gets past where it starts)
                        if (!(non == 60 && iv_cover(iv, sa, sb))) {
                            const bool frc = first;
                            first = false;
                            bool mbad = false;
                            if (!sec_mask(tr, m, false, sms[tr], &x, &mbad, frc)) {
                                lim = true;
                                return false;
                            }
                            if (x == 0) mbad = true;
                            if (mbad) {
                                bad = true;
                                if (unread) unread(li, sa, sb);
                            }
                        }
                        for (int i = 0; i < 60; i++) {
                            const int64_t t = m + i;
                            if (t < sa || t >= sb || !(x >> i & 1) || !in_ivs(iv, t)) continue;
                            sec(li, t);
                        }
                        return true;
                    }, &from, true);
                    if (!ok || bad) *flags |= 2;
                    if (!ok && unread)
                        for (const auto& [a, b] : iv)
                            if (b > lo && a < hi) unread(li, std::max(a, lo), std::min(b, hi));
                    if (ar) *flags |= 1;
                    if (lim || rd_cut_) return hi;
                }
        }
        return t0;
    }
    // BRG_HIST_LANES: which decimator recorded which frequency when, per column what was heard and what has audio.
    // Answered on this thread, its audio columns then on the audio store's reader (baud::lane_audio) - reply from there
    // (pkf >= 0, the lanes' bearings: also each lane's dominant bearing per column in frame pkf - pkl >= 0: that lane's
    // only)
    void lanes_q(uint32_t req, int64_t t0, int64_t t1, int cols, Reply reply, uint64_t page = 0, int pkf = -1, int pkl = -1) {
        lanes_qs(req, std::vector<Seg>{{t0, t1, cols}}, false, pkf, pkl, std::move(reply), page);
    }
    // (a segmented time axis, 2026-12-15) the same over segments: the blocks over the segments' hull (time-based), the
    // column arrays segment by segment - each segment's columns as the uniform question of [a, b) with n columns answers
    // them, read newest segment first within one ACT_READ_MAX (and the bearings within one LANE_READ_MAX)
    void lanes_qs(uint32_t req, const std::vector<Seg>& segs, bool segmented, int pkf, int pkl, Reply reply, uint64_t page) {
        const int64_t st0 = steady_ms();
        const int64_t t0 = segs.front().a, t1 = segs.back().b;
        int cols = 0;
        for (const auto& sg : segs) cols += sg.n;
        const uint64_t gen = lane_gen_bump(page);
        // (segmented, or the lanes' bearings - a lane's histogram after its act: the archive's blocks read once)
        std::unique_ptr<ArchMemoOn> memo;
        if (segmented || pkf >= 0) memo = std::make_unique<ArchMemoOn>();
        flush();
        const NavFiles nfq(this);
        const int64_t now = now_ms() / 1000;
        std::map<int, std::vector<LaneIv>> runs;   // vfo (-1: not known) -> its runs meeting the span, by t0
        bool ok = true;
        if (db.db && db.lanes_ok) {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db.db, "SELECT vfo, track, t0, t1 FROM lanes WHERE t0>=? AND t0<? AND t1>? ORDER BY t0, id", -1, &q, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(q, 1, t0 - RUN_MAX_S);
                sqlite3_bind_int64(q, 2, t1);
                sqlite3_bind_int64(q, 3, t0);
                int rc;
                while ((rc = sqlite3_step(q)) == SQLITE_ROW)
                    runs[std::max(-1, sqlite3_column_int(q, 0))].push_back({sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2), sqlite3_column_int64(q, 3)});
                ok = rc == SQLITE_DONE;
            } else {
                ok = false;
            }
            if (q) sqlite3_finalize(q);
        }
        // the decimators now, what each feeds now (recording: its track's live VFO), the frequencies
        std::set<int> exist;
        for (const auto& d : decimator_manager.getAllDecimators())
            if (d && d->id >= 0) exist.insert(d->id);
        std::map<int, int64_t> feeds;
        std::map<int64_t, double> mhz;
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            // (fix round 1, B5: only while it records - the recording on, not a playback, the decimator seen within
            // GONE_MS: the tracks are let go only in watch(), which does not run while the recording is off)
            const int64_t ts = steady_ms();
            const bool rec = g_on.load(std::memory_order_relaxed) && !SH().sandbox;
            for (const auto& [v, tr] : SH().vfo_track) {
                if (!rec) break;
                auto sn = SH().vfo_seen_ms.find(v);
                if (sn == SH().vfo_seen_ms.end() || ts - sn->second > GONE_MS) continue;
                auto it = SH().tracks.find(tr);
                if (it != SH().tracks.end() && it->second.vfo == v) feeds[v] = tr;
            }
            for (const auto& [id, t] : SH().tracks) mhz[id] = t.freq / 1e6;
        }
        // a column's width at t: the segment's holding t (in a hidden stretch the next segment's; after the last, the
        // last one's) - uniform: the one width
        auto wat = [&](int64_t t) {
            for (const auto& sg : segs)
                if (t < sg.b) return static_cast<double>(sg.b - sg.a) / sg.n;
            return static_cast<double>(segs.back().b - segs.back().a) / segs.back().n;
        };
        struct B {
            int64_t a, b, track;
            int k;
            bool narrow;
        };
        std::map<int, std::vector<B>> blocks;
        for (const auto& [v, rs] : runs) {
            std::vector<B>& out = blocks[v];
            std::map<int64_t, size_t> last;   // track -> its newest block
            for (const auto& r : rs) {
                int64_t b = r.b;
                // (still being recorded: to the receiver's present)
                if (v >= 0 && feeds.count(v) && feeds[v] == r.track && b >= now - RUN_GAP_S && b <= now + 1) b = std::max(b, now);
                const int64_t ca = std::max(r.a, t0), cb = std::min(b, t1);
                if (cb <= ca) continue;
                auto it = last.find(r.track);
                if (it != last.end() && ca <= out[it->second].b) {
                    out[it->second].b = std::max(out[it->second].b, cb);
                    continue;
                }
                last[r.track] = out.size();
                out.push_back({ca, cb, r.track, 1, false});
            }
            std::sort(out.begin(), out.end(), [](const B& x, const B& y) { return x.a != y.a ? x.a < y.a : x.track < y.track; });
            if (v < 0) continue;   // (the earlier lane: one block per track and stretch)
            // neighbouring blocks each narrower than a column: one block, track 0, k of them
            std::vector<B> o;
            // (fix round 1, C6; round 2, B2) blocks of one lane never overlap - a lane is one frequency at a time. A live
            // retune overlaps by a few seconds (the old frequency's frames still on their way): under LANE_CLIP_S the
            // newer block starts where the older ends - the divider at the old frequency's last second -, both keep
            // their tracks. A longer overlap (rebuilt runs, at minute resolution, of a decimator that changed frequency
            // within a minute; a clock step back) is not known in its order: ONLY the overlap is a block of track 0,
            // k 2; before and after it each block keeps its track
            std::vector<B> nv;
            for (B x : out) {
                if (!nv.empty() && x.a < nv.back().b && nv.back().b - x.a < LANE_CLIP_S && x.b > nv.back().b) x.a = nv.back().b;
                if (nv.empty() || x.a >= nv.back().b) {
                    nv.push_back(x);
                    continue;
                }
                // (three at once: the part of x over the pieces before the last is in an overlap block already)
                if (x.a < nv.back().a) x.a = nv.back().a;
                if (x.b <= x.a) continue;
                B A = nv.back();   // (x.a < A.b, A.a <= x.a)
                nv.pop_back();
                if (x.a > A.a) nv.push_back({A.a, x.a, A.track, A.k, false});
                const int64_t e = std::min(A.b, x.b);
                nv.push_back({x.a, e, 0, std::max(2, A.k + x.k), false});
                if (x.b > e) nv.push_back({e, x.b, x.track, x.k, false});
                else if (A.b > e) nv.push_back({e, A.b, A.track, A.k, false});
            }
            // neighbouring blocks each narrower than a column: one block, track 0, k of them (segmented: the column of
            // the segment the block starts in)
            for (const auto& x : nv) {
                const double w = wat(x.a);
                const bool nar = static_cast<double>(x.b - x.a) < w;
                if (nar && !o.empty() && o.back().narrow && static_cast<double>(x.a - o.back().b) < w) {
                    o.back().b = std::max(o.back().b, x.b);
                    o.back().k += x.k;
                    continue;
                }
                o.push_back(x);
                o.back().narrow = nar;
            }
            out.swap(o);
        }
        // at most LANE_BLOCKS_MAX: the newest kept, complete from `from`
        int64_t from = t0;
        bool cut = false;
        {
            std::vector<int64_t> ends;
            for (const auto& [v, bs] : blocks)
                for (const auto& x : bs) ends.push_back(x.b);
            if (ends.size() > LANE_BLOCKS_MAX) {
                std::nth_element(ends.begin(), ends.begin() + LANE_BLOCKS_MAX, ends.end(), std::greater<int64_t>());
                from = ends[LANE_BLOCKS_MAX];
                cut = true;
                for (auto& [v, bs] : blocks) {
                    std::vector<B> o;
                    for (auto x : bs)
                        if (x.b > from) {
                            x.a = std::max(x.a, from);
                            o.push_back(x);
                        }
                    bs.swap(o);
                }
            }
        }
        // the lanes: every decimator now, then every other one with a run in the span (by index); the earlier one apart
        std::set<int> lv(exist.begin(), exist.end());
        for (const auto& [v, rs] : runs)
            if (v >= 0) lv.insert(v);
        std::vector<int> order(lv.begin(), lv.end());
        // (also when a part of the span has lanes not known - fix round 1, A3: its columns "--" there, even with no run)
        const bool earlier = (blocks.count(-1) && !blocks[-1].empty()) || lane_unknown(t0, t1);
        if (earlier) order.push_back(-1);
        const size_t NL = order.size(), NS = segs.size();
        const bool ok_runs = ok;
        // per segment: each lane's act (hex), its columns not known, the segment's `from`, the lanes' pieces (audio)
        std::vector<std::vector<std::string>> acts(NS, std::vector<std::string>(NL)), pks(NS, std::vector<std::string>(NL));
        std::vector<std::vector<std::vector<uint8_t>>> unrs(NS);
        std::vector<int64_t> sfrom(NS);
        std::vector<std::vector<std::vector<baud::LanePiece>>> sgroups(NS);
        static const char* HX = "0123456789abcdef";
        // the columns computed for a segment: n, or (segmented, a segment finer than the second) one a second - repeated
        // to n afterwards (seg_expand_cols: never interpolated)
        auto cn = [&](size_t k) { return segmented ? static_cast<int>(std::min<int64_t>(segs[k].n, segs[k].b - segs[k].a)) : segs[k].n; };
        auto seg_act = [&](size_t k) {
            const int64_t a = segs[k].a, b = segs[k].b;
            const int n = cn(k);
            const double w = static_cast<double>(b - a) / n;
            int64_t fr = std::max(a, from);
            // heard per column (the same "heard" as BRG_HIST_ACT): from `from` on, within ACT_READ_MAX
            std::vector<TrackIvs> ivs;
            for (int v : order) ivs.push_back(lane_by_track(runs[v], fr, b));
            std::vector<const TrackIvs*> ptrs;
            for (const auto& x : ivs) ptrs.push_back(&x);
            std::vector<std::vector<double>> cnt(NL, std::vector<double>(static_cast<size_t>(n), 0.0));
            uint32_t fl = 0;
            const bool fine = w < 60;
            const int64_t span2 = 2 * (b - a);
            auto col_sec = [&](int64_t s) { return floor_div((2 * (s - a) + 1) * n, span2); };
            auto col_min = [&](int64_t m) { return floor_div((2 * (m - a) + 60) * n, span2); };
            // (columns meeting a part that could not be read: "--" as those before `from` - never drawn as silence; the
            // runs themselves not read: every column)
            std::vector<std::vector<uint8_t>> unr(NL, std::vector<uint8_t>(static_cast<size_t>(n), ok_runs ? 0 : 1));
            auto unread = [&](size_t li, int64_t x, int64_t y) {
                const int64_t c0 = std::max<int64_t>(0, floor_div((x - a) * n, b - a)), c1 = std::min<int64_t>(n - 1, floor_div((y - 1 - a) * n, b - a));
                for (int64_t c = c0; c <= c1; c++) unr[li][static_cast<size_t>(c)] = 1;
            };
            // (fix round 1, A3: a span whose lanes are not known - the rebuild could not read it, or has not got there
            // yet - is unknown in every lane)
            lane_unknown_each(a, b, [&](int64_t x, int64_t y) {
                ok = false;
                for (size_t li = 0; li < NL; li++) unread(li, x, y);
            });
            rd_begin(ACT_READ_MAX);
            const int64_t afrom = fr < b ? lane_heard(ptrs, fr, b, fine, [&](size_t li, int64_t s) {
                const int64_t c = col_sec(s);
                if (c >= 0 && c < n) cnt[li][static_cast<size_t>(c)] += 1;
            }, [&](size_t li, int64_t m, int non) {
                const int64_t c = col_min(m);
                if (c >= 0 && c < n) cnt[li][static_cast<size_t>(c)] += non;
            }, &fl, unread) : fr;
            if (rd_end() || afrom > fr) cut = true;
            fr = std::max(fr, afrom);
            if (fl & 2) ok = false;
            for (size_t li = 0; li < NL; li++) {
                std::string& h = acts[k][li];
                h.reserve(static_cast<size_t>(n) * 2);
                for (int i = 0; i < n; i++) {
                    if (a + i * w < static_cast<double>(fr) || unr[li][static_cast<size_t>(i)]) {
                        h += "--";
                        continue;
                    }
                    const int v = static_cast<int>(std::lround(255.0 * std::clamp(cnt[li][static_cast<size_t>(i)] / w, 0.0, 1.0)));
                    h += HX[v >> 4];
                    h += HX[v & 15];
                }
            }
            unrs[k] = std::move(unr);
            sfrom[k] = fr;
            for (const auto& t : ivs) {
                sgroups[k].emplace_back();
                for (const auto& [tr, iv] : t)
                    for (const auto& [x, y] : iv) sgroups[k].back().push_back({tr, x, y});
            }
        };
        std::vector<uint8_t> done;
        seg_each(segs, ACT_READ_MAX, seg_act, &done);
        for (size_t k = 0; k < NS; k++)
            if (!done[k]) {
                // (not reached within the bound: not known)
                cut = true;
                for (size_t li = 0; li < NL; li++) acts[k][li].assign(static_cast<size_t>(cn(k)) * 2, '-');
                unrs[k].assign(NL, std::vector<uint8_t>(static_cast<size_t>(cn(k)), 1));
                sfrom[k] = segs[k].b;
                sgroups[k].assign(NL, {});
            }
        // (the lanes' bearings) per lane and column the dominant bearing: the peak of the lane's BRG_HIST_Q of the
        // segment with a row a column (in frame pkf), from its cells; "---" where nothing was heard or it is not known
        // (before the histogram's `from`, a column "--" in act) - newest segment first, each lane within one
        // LANE_READ_MAX (its own BRG_HIST_Q's bound: the same answer as its segmented BRG_HIST_Q)
        if (pkf >= 0) {
            struct Reset {
                Worker* w;
                ~Reset() {
                    w->rd_cap_ = INT64_MAX;
                    w->capq_ = nullptr;
                }
            } reset{this};
            // (lane by lane, each lane's segments newest first: a lane's archive blocks decoded once - the memo's)
            // (review fix: ONE bound for the question's bearings, PK_READ_MAX = a lane's own Q's, shared by its lanes -
            // before, each lane had its own LANE_READ_MAX: 16 decimators and `earlier` were 17 bounds in one question.
            // Each lane in order (`earlier` last) gets an equal share of what is left - what one does not spend goes to
            // the next; a lane's first slab is read whatever it costs, as its own Q's, so the question reads at most
            // the bound and one slab more - a lane that finds nothing left gets "---" and the answer cut. A segment's
            // histogram counts PK_CALL_COST besides its reading: many segments are bounded in time too)
            int64_t spent = 0;
            size_t left = 0;
            for (size_t li = 0; li < NL; li++) left += pkl < 0 || order[li] == pkl;
            for (size_t li = 0; li < NL; li++) {
                if (pkl >= 0 && order[li] != pkl) continue;   // (one lane's asked: the others carry no "pk")
                const int64_t share = std::max<int64_t>(0, PK_READ_MAX - spent) / static_cast<int64_t>(std::max<size_t>(1, left));
                left--;
                int64_t lspent = 0;
                for (size_t k = NS; k-- > 0;) {
                    const int64_t a = segs[k].a, b = segs[k].b;
                    const int n = cn(k);
                    const double w = static_cast<double>(b - a) / n;
                    std::string& h = pks[k][li];
                    CapQ cq;
                    if (done[k] && lspent < share) {
                        rd_cap_ = share - lspent;
                        const int64_t r0 = rd_total_;
                        capq_ = &cq;
                        lane_histogram(req, order[li], a, b, n, pkf);
                        capq_ = nullptr;
                        lspent += rd_total_ - r0 + PK_CALL_COST;
                    }
                    if (!cq.got || (cq.flags & 16)) cut = true;
                    h.reserve(static_cast<size_t>(n) * 3);
                    for (int i = 0; i < n; i++) {
                        const size_t r = static_cast<size_t>(n - 1 - i);
                        int best = -1;
                        float bv = 0;
                        if (cq.got && cq.cell.size() == static_cast<size_t>(n) * BINS && !(a + i * w < static_cast<double>(cq.from)) && !unrs[k][li][static_cast<size_t>(i)])
                            for (int x = 0; x < BINS; x++) {
                                const float v = cq.cell[r * BINS + static_cast<size_t>(x)];
                                if (v > bv) bv = v, best = x;
                            }
                        if (best < 0) {
                            h += "---";
                            continue;
                        }
                        h += HX[(best >> 8) & 15];
                        h += HX[(best >> 4) & 15];
                        h += HX[best & 15];
                    }
                }
                spent += lspent;
            }
        }
        // (a segment computed a column a second: its columns repeated to n)
        for (size_t k = 0; k < NS; k++) {
            const size_t m = static_cast<size_t>(cn(k)), n = static_cast<size_t>(segs[k].n);
            if (m == n) continue;
            for (size_t li = 0; li < NL; li++) {
                acts[k][li] = seg_expand_cols(acts[k][li], m, n, 2);
                if (pkf >= 0) pks[k][li] = seg_expand_cols(pks[k][li], m, n, 3);
                std::vector<uint8_t> e(n);
                for (size_t i = 0; i < n && unrs[k][li].size() == m; i++) e[i] = unrs[k][li][src_row(i, m, n)];
                unrs[k][li].swap(e);
            }
        }
        // each lane's object up to its "aud"
        std::vector<std::string> parts;
        std::vector<std::vector<uint8_t>> unr_all(NL);
        size_t nb = 0;
        for (size_t i = 0; i < NL; i++) {
            const int v = order[i];
            std::ostringstream o;
            if (v >= 0) {
                o << "{\"vfo\":" << v << ",\"now\":" << (exist.count(v) ? "true" : "false");
                if (exist.count(v) && feeds.count(v)) o << ",\"track\":" << feeds[v] << ",\"mhz\":" << num(mhz[feeds[v]], 4);
                o << ",";
            } else {
                o << "{";
            }
            o << "\"blocks\":[";
            bool fb = true;
            for (const auto& x : blocks[v]) {
                o << (fb ? "" : ",") << "{\"t0\":" << x.a << ",\"t1\":" << x.b;
                if (x.k > 1) o << ",\"track\":0,\"mhz\":null,\"k\":" << x.k;
                else o << ",\"track\":" << x.track << ",\"mhz\":" << (mhz.count(x.track) ? num(mhz[x.track], 4) : std::string("null"));
                o << "}";
                fb = false;
                nb++;
            }
            o << "],\"act\":\"";
            for (size_t k = 0; k < NS; k++) o << acts[k][i];
            o << "\"";
            if (pkf >= 0 && (pkl < 0 || v == pkl)) {
                o << ",\"pk\":\"";
                for (size_t k = 0; k < NS; k++) o << pks[k][i];
                o << "\"";
            }
            parts.push_back(o.str());
            for (size_t k = 0; k < NS; k++) unr_all[i].insert(unr_all[i].end(), unrs[k][i].begin(), unrs[k][i].end());
        }
        // the answer's head: uniform as before; segmented with its segments ([a, b, n, from])
        std::ostringstream hd;
        hd << "{\"brg_hist_lanes\":{\"req\":" << req << ",\"t0\":" << t0 << ",\"t1\":" << t1 << ",\"cols\":" << cols;
        if (pkf >= 0) hd << ",\"pkf\":" << pkf;
        if (pkf >= 0 && pkl >= 0) hd << ",\"pkl\":" << pkl;
        if (segmented) {
            hd << ",\"seg\":[";
            for (size_t k = 0; k < NS; k++) hd << (k ? "," : "") << "[" << segs[k].a << "," << segs[k].b << "," << segs[k].n << "," << sfrom[k] << "]";
            hd << "],\"from\":" << from;
        } else {
            hd << ",\"from\":" << sfrom[0];
        }
        // the audio's columns (the reader of the audio store), then the answer
        auto finish = [head = hd.str(), cut, ok, nb, st0, earlier, parts, reply, unr = std::move(unr_all)](bool have, std::vector<std::string> aud) {
            // (the columns not known in a lane - not read, not rebuilt - are not known in its audio either)
            for (size_t i = 0; i < aud.size() && i < unr.size(); i++)
                for (size_t c = 0; c < unr[i].size() && 2 * c + 1 < aud[i].size(); c++)
                    if (unr[i][c]) aud[i][2 * c] = aud[i][2 * c + 1] = '-';
            std::ostringstream o;
            o << head << ",\"lanes\":[";
            const size_t nl = parts.size() - (earlier ? 1 : 0);
            for (size_t i = 0; i < nl; i++) {
                o << (i ? "," : "") << parts[i];
                if (have && i < aud.size()) o << ",\"aud\":\"" << aud[i] << "\"";
                o << "}";
            }
            o << "]";
            if (earlier) {
                o << ",\"earlier\":" << parts.back();
                if (have && nl < aud.size()) o << ",\"aud\":\"" << aud[nl] << "\"";
                o << "}";
            }
            o << ",\"blocks\":" << nb << ",\"cut\":" << (cut ? "true" : "false") << ",\"ok\":" << (ok ? "true" : "false") << ",\"ms\":" << steady_ms() - st0 << "}}";
            reply(o.str(), false);
        };
        if (!segmented) {
            if (!baud::lane_audio(t0, t1, cols, sfrom[0], std::move(sgroups[0]), finish, page)) finish(false, {});
            return;
        }
        // segmented: one audio question per segment (each its own place in the audio reader's queue: the page's serial
        // with the segment's index - a newer question of the page replaces the waiting ones of the same index); the answer
        // when the last is in, and only if no newer BRG_HIST_LANES of the page came meanwhile (its answer would be stale)
        struct Join {
            std::mutex mu;
            size_t left = 0;
            bool have = false;
            std::vector<std::vector<std::string>> per;   // segment -> lane -> hex
        };
        auto J = std::make_shared<Join>();
        J->left = NS;
        J->per.resize(NS);
        std::vector<int> ns(NS), ms(NS);
        for (size_t k = 0; k < NS; k++) ns[k] = segs[k].n, ms[k] = cn(k);
        auto fin = std::make_shared<decltype(finish)>(std::move(finish));
        auto seg_done = [J, fin, ns, ms, NL, gen, page](size_t k, bool have, std::vector<std::string> aud) {
            bool last = false;
            {
                std::lock_guard<std::mutex> lk(J->mu);
                if (have) J->have = true;
                if (!have || aud.size() != NL) aud.assign(NL, std::string(static_cast<size_t>(ns[k]) * 2, '-'));
                else
                    for (auto& x : aud) x = seg_expand_cols(x, static_cast<size_t>(ms[k]), static_cast<size_t>(ns[k]), 2);
                J->per[k] = std::move(aud);
                last = --J->left == 0;
            }
            if (!last || lane_gen_now(page) != gen) return;
            std::vector<std::string> all(NL);
            for (size_t k2 = 0; k2 < J->per.size(); k2++)
                for (size_t li = 0; li < NL; li++) all[li] += J->per[k2][li];
            (*fin)(J->have, std::move(all));
        };
        for (size_t k = 0; k < NS; k++) {
            if (!done[k]) {
                seg_done(k, false, {});
                continue;
            }
            const uint64_t key = (uint64_t{1} << 63) | (page << 9) | k;
            if (!baud::lane_audio(segs[k].a, segs[k].b, cn(k), sfrom[k], std::move(sgroups[k]), [seg_done, k](bool have, std::vector<std::string> aud) { seg_done(k, have, std::move(aud)); },
                                  key))
                seg_done(k, false, {});
        }
    }
    // (the envelope, 2026-12-15) BRG_AUD_ENV of a lane: the pieces of [t0, t1) ms - per track the seconds decimator
    // a.vfo recorded it (its runs, as BRG_HIST_LANES' audio columns take them; the run of the track it records NOW reaches
    // the present) - and the spans whose lanes are not known; then the audio store's reader answers
    void lane_env_q(const baud::EnvAsk& a, std::function<void(std::string)> reply, uint64_t page) {
        flush();
        const int64_t now = now_ms() / 1000;
        // the track decimator v records NOW (0: none) - its run reaches the present
        auto feed_of = [&](int v) -> int64_t {
            if (v < 0 || !db.db || !db.lanes_ok) return 0;
            std::lock_guard<std::mutex> lk(SH().mu);
            const bool rec = g_on.load(std::memory_order_relaxed) && !SH().sandbox;
            auto vt = SH().vfo_track.find(v);
            auto sn = SH().vfo_seen_ms.find(v);
            if (rec && vt != SH().vfo_track.end() && sn != SH().vfo_seen_ms.end() && steady_ms() - sn->second <= GONE_MS) {
                auto it = SH().tracks.find(vt->second);
                if (it != SH().tracks.end() && it->second.vfo == v) return vt->second;
            }
            return 0;
        };
        int lane = a.vfo;
        int64_t feed = feed_of(a.vfo);
        // the pieces of [t0, t1) ms (a uniform question's, or one segment's - a segmented time axis, 2026-12-15) of
        // decimator `lane` (-1: the Earlier lane - its runs' decimator not known; 2026-12-17, several lanes)
        auto part = [&](int64_t t0, int64_t t1, baud::EnvPart* out) {
            const int64_t lo = floor_div(t0, 1000), hi = floor_div(t1 - 1, 1000) + 1;
            if (!db.db || !db.lanes_ok) {
                out->unknown_s.push_back({lo, hi});
                out->ok = false;
                return;
            }
            std::vector<LaneIv> runs = lane_runs(lane, lo, hi);
            for (auto& r : runs)
                if (feed && r.track == feed && r.b >= now - RUN_GAP_S && r.b <= now + 1) r.b = std::max(r.b, now + 1);
            for (const auto& [tr, iv] : lane_by_track(runs, lo, hi))
                for (const auto& [x, y] : iv) out->pieces.push_back({tr, x, y});
            lane_unknown_each(lo, hi, [out](int64_t x, int64_t y) {
                out->unknown_s.push_back({x, y});
                out->ok = false;
            });
        };
        if (!a.many.empty()) {
            // (2026-12-17) several lanes in one question: each lane's parts as its own question's, one answer
            std::vector<std::vector<baud::EnvPart>> all(a.many.size());
            for (size_t li = 0; li < a.many.size(); li++) {
                lane = a.many[li];
                feed = feed_of(lane);
                if (a.segs.empty()) {
                    all[li].resize(1);
                    part(a.t0, a.t1, &all[li][0]);
                } else {
                    all[li].resize(a.segs.size());
                    for (size_t k = 0; k < a.segs.size(); k++) part(a.segs[k][0], a.segs[k][1], &all[li][k]);
                }
            }
            if (!baud::envelope_many(a, std::move(all), reply, page)) reply(baud::env_refused(a, "the receiver keeps no audio"));
            return;
        }
        if (!a.segs.empty()) {
            std::vector<baud::EnvPart> parts(a.segs.size());
            for (size_t k = 0; k < a.segs.size(); k++) part(a.segs[k][0], a.segs[k][1], &parts[k]);
            if (!baud::envelope_seg(a, std::move(parts), reply, page)) reply(baud::env_refused(a, "the receiver keeps no audio"));
            return;
        }
        baud::EnvPart p;
        part(a.t0, a.t1, &p);
        if (!baud::envelope(a, std::move(p.pieces), std::move(p.unknown_s), p.ok, reply, page)) reply(baud::env_refused(a, "the receiver keeps no audio"));
    }
    // BRG_HIST_ACT of a lane (L<vfo>): BRG_HIST_ACT's answer (binary type 12 sub 4) - vfo -1, track 0; 0:0 its runs' span
    std::string lane_activity(uint32_t req, const Subj& s, int64_t t0, int64_t t1, int rows) {
        flush();
        const NavFiles nfq(this);
        uint32_t flags = 0;
        if (t0 == 0 && t1 == 0 && db.db && db.lanes_ok) {
            snprintf(sql_, sizeof sql_, "SELECT IFNULL(MIN(t0), 0) FROM lanes WHERE vfo=%d", s.vfo);
            int64_t a = db.scalar(sql_);
            snprintf(sql_, sizeof sql_, "SELECT IFNULL(MAX(t1), 0) FROM lanes WHERE vfo=%d", s.vfo);
            int64_t b = db.scalar(sql_);
            if (b > a) {
                a = floor_div(a, 60) * 60;
                b = floor_div(b - 1, 60) * 60 + 60;
            } else {
                a = b = 0;
            }
            t0 = a;
            t1 = b;
        }
        std::vector<double> cnt(static_cast<size_t>(rows), 0.0);
        double c0 = t0, c1 = t1;
        if (t1 > t0) {
            const double bin = static_cast<double>(t1 - t0) / rows;
            const bool fine = bin < 60;
            if (!fine) flags |= 8;
            const TrackIvs bt = lane_by_track(lane_runs(s.vfo, t0 - 60, t1 + 60), t0 - 60, t1 + 60);
            const int64_t span2 = 2 * (t1 - t0);
            auto row_sec = [&](int64_t sec) { return static_cast<int>(std::clamp<int64_t>(floor_div((2 * (t1 - sec) - 1) * rows, span2), -1, rows)); };
            auto row_min = [&](int64_t m) { return static_cast<int>(std::clamp<int64_t>(floor_div((2 * (t1 - m) - 60) * rows, span2), -1, rows)); };
            rd_begin(fine ? std::min(ID_READ_MAX, ACT_READ_MAX) : ID_READ_MAX);
            const int64_t from = lane_heard({&bt}, t0, t1, fine, [&](size_t, int64_t sec) {
                if (sec < t0 || sec >= t1) return;
                const int r = row_sec(sec);
                if (r >= 0 && r < rows) cnt[static_cast<size_t>(r)] += 1;
            }, [&](size_t, int64_t m, int non) {
                const int r = row_min(m);
                if (r >= 0 && r < rows) cnt[static_cast<size_t>(r)] += non;
            }, &flags);
            if (rd_end() || from > t0) {
                flags |= 16;
                c0 = std::min<double>(c1, std::max<double>(t0, static_cast<double>(from)));
            }
            if (lane_unknown(t0, t1)) flags |= 2;   // (fix round 1, A3: a part whose lanes are not known)
        } else {
            c0 = c1 = 0;
        }
        std::string m;
        put<uint32_t>(m, BRG_HIST_BIN_TYPE);
        put<uint32_t>(m, 4);
        put<uint32_t>(m, req);
        put<int32_t>(m, -1);
        put<int64_t>(m, 0);
        put<double>(m, static_cast<double>(t0));
        put<double>(m, static_cast<double>(t1));
        put<uint32_t>(m, static_cast<uint32_t>(rows));
        put<uint32_t>(m, flags);
        put<double>(m, c0);
        put<double>(m, c1);
        for (int r = 0; r < rows; r++) put<uint16_t>(m, static_cast<uint16_t>(std::clamp<int64_t>(std::llround(cnt[static_cast<size_t>(r)]), 0, 65535)));
        return m;
    }
    // BRG_HIST_NEXT of a lane (L<vfo>): the nearest run of heard seconds beyond t on the tracks the decimator was on
    // then. (fix round 1, C7) Walked away from t in slabs of an hour: in each, every track of the lane read ONCE over
    // the slab (its heard minutes, the seconds of those its runs cover only in part), the lane's heard seconds of the
    // slab put together per minute and offered in reading order; stretches without a run skipped. Within NAV_READ_MAX
    // as BRG_HIST_NEXT (the first slab read whatever it costs; a slab not read whole is not used: "to" = the edge of
    // the last one read). "to" as BRG_HIST_NEXT's
    std::string lane_next(uint32_t req, const Subj& s, int64_t t, int dir, int64_t gap) {
        const int64_t st0 = steady_ms();
        flush();
        const bool asc = dir > 0;
        Run r;
        r.dir = dir;
        r.gap = gap;
        bool ok = true, arch_ = false, bad = false, lim = false;
        const NavFiles nfq(this);
        rd_begin(std::min(ID_READ_MAX, NAV_READ_MAX));
        int64_t reached = t;   // (the search's far edge: dir 1 every second in (t, reached] searched, -1 [reached, t))
        int64_t edge = t;      // (the lane's last / first second that way)
        std::map<int64_t, SecMasks> sms;
        constexpr int64_t SL = 3600;
        if (db.db && db.lanes_ok) {
            snprintf(sql_, sizeof sql_, asc ? "SELECT IFNULL(MAX(t1), 0) FROM lanes WHERE vfo=%d" : "SELECT IFNULL(MIN(t0), 0) FROM lanes WHERE vfo=%d", s.vfo);
            const int64_t ext = db.scalar(sql_);   // (asc: the lane's end; desc: its start - 0: no run)
            if (ext != 0) edge = asc ? std::max(t, ext - 1) : std::min(t, ext);
            int64_t cur = t;       // (the slabs: asc (cur, cur + SL], desc [cur - SL, cur))
            bool first = true;
            while (ext != 0 && !r.done && !lim) {
                int64_t lo = asc ? cur + 1 : cur - SL, hi = asc ? cur + 1 + SL : cur;
                if (asc ? lo >= ext : hi <= ext) break;
                std::vector<LaneIv> rs = lane_runs(s.vfo, lo, hi);
                if (rs.empty()) {
                    // (no run here: to the next one that way)
                    snprintf(sql_, sizeof sql_,
                             asc ? "SELECT IFNULL(MIN(t0), 0) FROM lanes WHERE vfo=%d AND t1>%lld" : "SELECT IFNULL(MAX(t1), 0) FROM lanes WHERE vfo=%d AND t0<%lld", s.vfo,
                             static_cast<long long>(asc ? hi : lo));
                    const int64_t nx = db.scalar(sql_);
                    if (nx == 0) {
                        reached = asc ? std::max(reached, hi - 1) : std::min(reached, lo);
                        break;
                    }
                    cur = asc ? std::max(hi - 1, nx - 1) : std::min(lo, nx);
                    reached = asc ? std::max(reached, cur) : std::min(reached, cur);
                    r.until(asc ? cur + 1 : cur - 1);
                    continue;
                }
                const TrackIvs bt = lane_by_track(rs, lo, hi);
                std::map<int64_t, uint64_t> mk;   // minute -> the lane's heard seconds of the slab
                bool slab_lim = false;
                // (the first slab read whatever it costs - counted: a question always gets past an hour of the lane)
                const int64_t left0 = rd_left_, read0 = rd_bytes_;
                if (first) rd_left_ = INT64_MAX;
                for (const auto& [tr, iv] : bt) {
                    const int64_t a = iv.front().first, b = iv.back().second;
                    int64_t from = 0;
                    const bool okr = each_heard_min(tr, floor_div(a, 60) * 60, floor_div(b - 1, 60) * 60, asc, [&, trk = tr, ivp = &iv](int64_t m, int non, bool ar) {
                        arch_ = arch_ || ar;
                        const int64_t sa = std::max(m, lo), sb = std::min(m + 60, hi);
                        if (sb <= sa || !meets_ivs(*ivp, sa, sb)) return true;
                        uint64_t x = ~uint64_t{0};
                        if (!(non == 60 && iv_cover(*ivp, sa, sb))) {
                            if (!sec_mask(trk, m, asc, sms[trk], &x, &bad, first)) {
                                slab_lim = true;
                                return false;
                            }
                            if (x == 0) bad = true;
                        }
                        uint64_t keep = 0;
                        for (int k = 0; k < 60; k++)
                            if (m + k >= sa && m + k < sb && in_ivs(*ivp, m + k)) keep |= uint64_t{1} << k;
                        mk[m] |= x & keep;
                        return true;
                    }, &from, true);
                    if (!okr) ok = false;
                    if (slab_lim || rd_cut_) {
                        slab_lim = true;
                        break;
                    }
                }
                if (first) {
                    rd_left_ = std::max<int64_t>(0, left0 - (rd_bytes_ - read0));
                    rd_cut_ = false;
                }
                if (slab_lim) {
                    lim = true;
                    break;
                }
                first = false;
                if (asc)
                    for (auto it = mk.begin(); it != mk.end() && !r.done; ++it) r.mask(it->first, it->second, t);
                else
                    for (auto it = mk.rbegin(); it != mk.rend() && !r.done; ++it) r.mask(it->first, it->second, t);
                r.until(asc ? hi : lo - 1);
                reached = asc ? std::max(reached, hi - 1) : std::min(reached, lo);
                cur = asc ? hi - 1 : lo;
            }
        }
        const bool cut = lim || rd_end();
        if (bad) ok = false;
        if (r.started && !r.done) r.finish();
        // (fix round 1, A3: the part searched meets a span whose lanes are not known - round 2, C1: only the part
        // searched, up to the run found; nothing found: to where the search stopped, or the lane's far end)
        {
            // (fix round 3, B1: a run's far end is known only with gap + 1 seconds beyond it read - where the lanes
            // beyond are not known the lane's edge is not its end; nothing found and nothing cut: everything beyond t)
            constexpr int64_t BEYOND_S = int64_t{1} << 50;
            const int64_t edge = r.started ? (asc ? r.t1 + gap + 1 : r.t0 - gap - 1) : cut ? reached : (asc ? BEYOND_S : -BEYOND_S);
            if (asc ? lane_unknown(t + 1, std::max(t + 1, edge) + 1) : lane_unknown(std::min(edge, t), t)) ok = false;
        }
        int64_t to;
        if (r.started) to = asc ? r.t1 : r.t0;
        else if (cut) to = reached != t ? reached : (asc ? t + 1 : t - 1);
        else to = edge;
        if (!r.started && !cut && (asc ? to < t : to > t)) to = t;
        return next_json(req, s, -1, 0, t, dir, gap, r, arch_, ok, cut, st0, false, to);
    }

    // ---- a segmented time axis, heard runs, the lanes' bearings (2026-12-15; docs "A segmented time axis, heard runs,
    // the lanes' bearings") ----------------------------------------------------------------------------------------
    // the spans of this store's archive files not readable now (listed so, or failing to open in this question) that
    // meet [t0, t1) - a part whose rows may be missing; *all: the folder / the store's state not readable (every part)
    void unread_spans(int64_t t0, int64_t t1, std::vector<std::pair<int64_t, int64_t>>* out, bool* all) {
        const Seen seen = seen_of(db.db);
        bool complete = true;
        std::vector<arch::FileInfo> miss;
        const std::vector<arch::FileInfo> files = store_files_q(seen, &miss, &complete);
        if (!complete || seen.store.empty()) *all = true;
        auto add = [&](const arch::FileInfo& f) {
            const int64_t a = std::max(t0, f.t0 - 59), b = std::min(t1, f.t1 + 1);
            if (b > a) out->push_back({a, b});
        };
        for (const auto& f : miss) add(f);
        if (t_qf)
            for (const auto& f : files)
                if (t_qf->bad.count(f.name)) add(f);
    }
    // BRG_HIST_RUNS: the stretches of [t0, t1) in which the subject was heard - BRG_HIST_NEXT's "heard" and its joining
    // rule (two neighbouring heard seconds at most gap apart are one run) - oldest first, [a, b) with n heard seconds.
    // Read newest first: the subject's heard minutes (as NEXT / ACT read them, the worker's open minute too) within
    // RUNS_MIN_MAX, then the seconds of the minutes not heard throughout within RUNS_SEC_MAX - res 1. Not within it: the
    // minutes alone, every second of a heard minute counted heard (res 60). More than mx runs: joined across the
    // shortest silences - the answer is exactly the one of gap = gap_used. What could not be read: "unk" stretches
    std::string runs_q(uint32_t req, const Subj& s, int64_t t0, int64_t t1, int64_t gap, int mx) {
        const int64_t st0 = steady_ms();
        flush();
        const NavFiles nfq(this);
        const XPlugin xp(this, s.plugin, s.kind == 3);
        constexpr uint64_t ALL60 = (uint64_t{1} << 60) - 1;
        int vfo = s.kind == 0 ? s.vfo : -1;
        const int64_t tr = s.kind == 0 ? track_of(s.vfo) : s.kind == 1 || s.kind == 2 ? s.track : 0;
        bool ok = true, arch_ = false, capped = false, cut = false, all_bad = false;
        std::vector<std::pair<int64_t, int64_t>> unk;
        // (the minutes read: track, minute, heard seconds by its rows, the seconds that count - a lane's runs on the
        // track, a VFO's / track's every second)
        struct Hm {
            int64_t tr, m;
            int non;
            uint64_t keep;
        };
        std::vector<Hm> hm;
        std::map<int64_t, std::pair<uint64_t, int64_t>> mk;   // minute -> (heard seconds mask, heard count by the rows)
        int64_t known = t0;   // (from here on the reading is complete; before it: not known - cut)
        bool exact = false;
        const int64_t mlo = floor_div(t0, 60) * 60;   // (the minute holding t0)
        if (db.db && s.kind <= 1 && tr) {
            int64_t from = 0;
            rd_begin(RUNS_MIN_MAX);
            if (!each_heard_min(tr, mlo, t1 - 1, false, [&](int64_t m, int non, bool a) {
                    arch_ = arch_ || a;
                    hm.push_back({tr, m, non, ALL60});
                    return true;
                }, &from, true))
                ok = false;
            if (rd_end()) {
                cut = true;
                known = std::min(t1, std::max(t0, floor_div(from + 59, 60) * 60));
            }
        } else if (db.db && s.kind == 4) {
            // (a lane: its runs per track; read newest first in slabs of a day, every track's part of a slab before the
            // next older one - a cut leaves the newest part whole)
            const TrackIvs bt = lane_by_track(lane_runs(s.vfo, t0, t1), t0, t1);
            rd_begin(RUNS_MIN_MAX);
            constexpr int64_t SL = 86400;
            // (review fix: the slab edges below t1 on whole minutes - a minute lies whole in one slab. An edge inside a
            // minute left the minute to the older slab, which reads only the tracks whose runs meet IT: a track whose
            // first run starts between the edge and the minute's end was never read - its seconds lost, ok true)
            for (int64_t hi = t1, lo = 0; hi > t0 && !cut; hi = lo) {
                lo = std::max(t0, floor_div(hi - SL, 60) * 60);
                const size_t n0 = hm.size();
                for (const auto& [ltr, iv] : bt) {
                    if (!meets_ivs(iv, lo, hi)) continue;
                    const int64_t a = std::max(lo, iv.front().first), b = std::min(hi, iv.back().second);
                    if (b <= a) continue;
                    int64_t from = 0;
                    if (!each_heard_min(ltr, floor_div(a, 60) * 60, floor_div(b - 1, 60) * 60, false, [&, trk = ltr, ivp = &iv](int64_t m, int non, bool ar) {
                            arch_ = arch_ || ar;
                            // (each minute once: in the slab holding its start - every slab edge but t0 is a minute's
                            // start; the minute holding t0 in the oldest slab)
                            if (m < lo && lo > t0) return true;
                            uint64_t keep = 0;
                            for (int k = 0; k < 60; k++)
                                if (m + k >= t0 && m + k < t1 && in_ivs(*ivp, m + k)) keep |= uint64_t{1} << k;
                            if (keep) hm.push_back({trk, m, non, keep});
                            return true;
                        }, &from, true))
                        ok = false;
                    if (rd_cut_) break;
                }
                if (rd_cut_) {
                    hm.resize(n0);   // (the slab not read whole: not used)
                    cut = true;
                    known = std::min(t1, floor_div(hi + 59, 60) * 60);
                }
            }
            rd_end();
            lane_unknown_each(t0, t1, [&](int64_t a, int64_t b) {
                ok = false;
                unk.push_back({a, b});
            });
        }
        if (db.db && (s.kind <= 1 ? tr != 0 : s.kind == 4)) {
            // the seconds of the minutes not heard throughout inside the counted part (sec_mask: NEXT's reading)
            rd_begin(RUNS_SEC_MAX);
            std::map<int64_t, SecMasks> sms;
            std::map<int64_t, uint64_t> ex;
            size_t part = 0;
            for (const auto& h : hm) part += h.non < 60;
            bool lim = part > RUNS_PART_MAX;
            std::vector<int64_t> badm;
            for (const auto& h : hm) {
                if (lim) break;
                uint64_t x = h.keep;
                if (h.non < 60) {   // (heard throughout: by its count)
                    bool b = false;
                    if (!sec_mask(h.tr, h.m, false, sms[h.tr], &x, &b)) {
                        lim = true;
                        break;
                    }
                    if (b) ok = false;
                    if (x == 0) badm.push_back(h.m);   // (a heard minute whose seconds are nowhere: not known)
                    x &= h.keep;
                }
                ex[h.m] |= x;
            }
            rd_end();
            exact = !lim;
            for (const auto& h : hm) {
                auto& e = mk[h.m];
                e.first |= exact ? ex[h.m] : h.keep;
                e.second += h.non;
            }
            if (exact)
                for (int64_t m : badm) {
                    ok = false;
                    unk.push_back({m, m + 60});
                }
        } else if (db.db && (s.kind == 2 || s.kind == 3)) {
            // an ID: the seconds with a point of it (any of an X handle's tracks: a second on two tracks once) - first the
            // pieces' heads (which minutes), then the points within RUNS_SEC_MAX
            std::vector<int64_t> trs;
            if (s.kind == 2) trs.push_back(s.track);
            else trs = x_tracks(s.plugin, s.tid, mlo, t1 - 1, false, &capped);
            const std::set<std::string> want{s.tid};
            int64_t from = 0;
            rd_begin(RUNS_MIN_MAX);
            std::map<int64_t, int64_t> hc;   // minute -> points by the heads
            if (!trs.empty() && !each_piece_x(trs, mlo, t1 - 1, &want, [](const bids::DPiece&) { return false; }, [&](const bids::DPiece& p) {
                    if (p.arch) arch_ = true;
                    for (const auto& x : p.ids)
                        if (x.tid == s.tid && x.npts > 0) hc[p.t0] += x.npts;
                    return true;
                }, false, &from, false, nullptr))
                ok = false;
            if (rd_end()) {
                cut = true;
                known = std::min(t1, std::max(t0, floor_div(from + 59, 60) * 60));
            }
            std::map<int64_t, uint64_t> ex;
            bool lim = false;
            if (!hc.empty()) {
                rd_begin(RUNS_SEC_MAX);
                if (!each_piece_x(trs, std::max(mlo, floor_div(known, 60) * 60), t1 - 1, &want, [](const bids::DPiece&) { return true; }, [&](const bids::DPiece& p) {
                        for (const auto& x : p.ids)
                            if (x.tid == s.tid)
                                for (const auto& q : x.pts) ex[p.t0] |= uint64_t{1} << std::clamp(q.sec, 0, 59);
                        return true;
                    }, false, nullptr, false, nullptr))
                    ok = false;
                lim = rd_end();
            }
            exact = !lim;
            for (const auto& [m, n] : hc) {
                auto& e = mk[m];
                e.first = exact ? ex[m] : ALL60;
                e.second = n;
            }
        } else {
            exact = true;
        }
        if (!ok) {
            unread_spans(t0, t1, &unk, &all_bad);
            if (all_bad) unk.push_back({t0, t1});
        }
        if (cut && known > t0) unk.push_back({t0, known});
        // the runs at gap (oldest first), the silences between them
        struct R {
            int64_t a, last, n;
        };
        std::vector<R> rs;
        for (const auto& [m, e] : mk) {
            const uint64_t x = e.first;
            if (!x) continue;
            for (int k = 0; k < 60; k++) {
                if (!(x >> k & 1)) continue;
                const int64_t sec = m + k;
                if (sec < known || sec >= t1) continue;
                if (!rs.empty() && sec - rs.back().last <= gap) {
                    rs.back().last = sec;
                    rs.back().n++;
                } else {
                    rs.push_back({sec, sec, 1});
                }
            }
        }
        // (res 60: n of a run = its minutes' heard seconds by their rows / heads - not the seconds counted)
        if (!exact)
            for (auto& r : rs) {
                r.n = 0;
                for (auto it = mk.lower_bound(floor_div(r.a, 60) * 60); it != mk.end() && it->first <= r.last; ++it) r.n += it->second.second;
            }
        const size_t total = rs.size();
        int64_t gap_used = gap;
        if (rs.size() > static_cast<size_t>(mx)) {
            std::vector<int64_t> sil;
            sil.reserve(rs.size());
            for (size_t i = 1; i < rs.size(); i++) sil.push_back(rs[i].a - rs[i - 1].last);
            std::nth_element(sil.begin(), sil.begin() + (mx - 1), sil.end(), std::greater<int64_t>());
            gap_used = std::max(gap, sil[static_cast<size_t>(mx - 1)]);
            std::vector<R> o;
            for (const auto& r : rs) {
                if (!o.empty() && r.a - o.back().last <= gap_used) {
                    o.back().last = r.last;
                    o.back().n += r.n;
                } else {
                    o.push_back(r);
                }
            }
            rs.swap(o);
        }
        // the unknown stretches merged, oldest first
        std::sort(unk.begin(), unk.end());
        std::vector<std::pair<int64_t, int64_t>> um;
        for (const auto& [a, b] : unk) {
            const int64_t x = std::max(a, t0), y = std::min(b, t1);
            if (y <= x) continue;
            if (!um.empty() && x <= um.back().second) um.back().second = std::max(um.back().second, y);
            else um.push_back({x, y});
        }
        std::ostringstream o;
        o << "{\"brg_hist_runs\":{\"req\":" << req << ",\"h\":\"" << json_escape(s.text) << "\",\"vfo\":" << vfo << ",\"track\":" << tr << ",\"t0\":" << t0
          << ",\"t1\":" << t1 << ",\"gap\":" << gap << ",\"gap_used\":" << gap_used << ",\"res\":" << (exact ? 1 : 60) << ",\"n\":" << rs.size()
          << ",\"total\":" << total << ",\"runs\":[";
        for (size_t i = 0; i < rs.size(); i++) o << (i ? "," : "") << "[" << rs[i].a << "," << rs[i].last + 1 << "," << rs[i].n << "]";
        o << "],\"unk\":[";
        for (size_t i = 0; i < um.size(); i++) o << (i ? "," : "") << "[" << um[i].first << "," << um[i].second << "]";
        o << "],\"ok\":" << (ok ? "true" : "false") << ",\"cut\":" << (cut ? "true" : "false");
        if (s.kind == 3) o << ",\"cut_cap\":" << (capped ? "true" : "false");
        o << ",\"arch\":" << (arch_ ? "true" : "false") << ",\"ms\":" << steady_ms() - st0 << "}}";
        return o.str();
    }
    // a segmented question's segments read newest first within ONE read bound (bound: the form's own per-question
    // limit; INT64_MAX - a form without one - none): f(segment index) answers a segment as its uniform question would.
    // (*done)[k] 0: the bound was spent before segment k (not answered)
    template <typename F> void seg_each(const std::vector<Seg>& segs, int64_t bound, F f, std::vector<uint8_t>* done) {
        struct Reset {
            Worker* w;
            ~Reset() { w->rd_cap_ = INT64_MAX; }
        } reset{this};
        done->assign(segs.size(), 0);
        int64_t spent = 0;
        for (size_t k = segs.size(); k-- > 0;) {
            if (bound != INT64_MAX && spent >= bound) continue;
            rd_cap_ = bound == INT64_MAX ? INT64_MAX : bound - spent;
            const int64_t r0 = rd_total_;
            f(k);
            spent += rd_total_ - r0;
            (*done)[k] = 1;
        }
    }
    // a segmented BRG_HIST_Q / _IDT (binary type 12 sub 5): u32 12, u32 5, u32 req, u32 form (1 Q, 3 IDT), u32 segments,
    // u32 rows (all segments'), u32 flags (1: a segment not answered - the bound spent), u32 0; then per segment, oldest
    // first: f64 a, f64 b, u32 n, u32 len, then len bytes - the uniform answer of [a, b) with n rows, byte for byte
    // (len 0: not answered - not known)
    // (a segment finer than the stored second - n > b - a rows: the rows repeat the second's value, never
    // interpolated) row r of n (0 the newest) shows the second of row src_row(r) of the b - a rows of a second each:
    // the one holding the row's middle
    static size_t src_row(size_t r, size_t m, size_t n) { return std::min(m - 1, static_cast<size_t>((2 * r + 1) * m / (2 * n))); }
    // a uniform answer of m rows (one a second) as n rows: BRG_HIST_Q (sub 1) - the cells, watched, heard, snr and the
    // trailer's coverage row by row; the header's rows n; the marginal and the scale as computed (the seconds' own) -
    // and BRG_HIST_IDT (sub 3) - each trace's bearings and weights. Anything else (a refusal) as it is
    static std::string seg_expand(const std::string& u, size_t m, size_t n) {
        auto u32 = [&](size_t o) {
            uint32_t v = 0;
            if (o + 4 <= u.size()) memcpy(&v, u.data() + o, 4);
            return v;
        };
        if (m == 0 || n <= m || u.size() < 64 || u32(0) != BRG_HIST_BIN_TYPE || u32(40) != m) return u;
        std::string o;
        auto rows_of = [&](size_t at, size_t w) {   // m rows of w bytes at u[at] -> n rows
            for (size_t r = 0; r < n; r++) o.append(u, at + src_row(r, m, n) * w, w);
        };
        auto set_rows = [&] {
            const uint32_t nn = static_cast<uint32_t>(n);
            memcpy(&o[40], &nn, 4);
        };
        if (u32(4) == 1) {
            // 60 header, m x BINS cells, m watched, m heard, m snr, BINS f32 marginal, trailer 28 + m coverage [+ 12]
            const size_t cells = 60, mon = cells + m * BINS, onn = mon + m, snr = onn + m, marg = snr + m, tr = marg + BINS * 4, cov = tr + 28, end = cov + m;
            if (u.size() != end && u.size() != end + 12) return u;
            o.assign(u, 0, 60);
            set_rows();
            rows_of(cells, BINS);
            rows_of(mon, 1);
            rows_of(onn, 1);
            rows_of(snr, 1);
            o.append(u, marg, cov - marg);
            rows_of(cov, 1);
            o.append(u, end, std::string::npos);
            return o;
        }
        if (u32(4) == 3) {
            // 64 header; per trace: u16 + its handle, u16 + its text (or frequency), m u16 bearings, m u8 weights
            o.assign(u, 0, 64);
            set_rows();
            size_t p = 64;
            for (uint32_t i = 0; i < u32(48); i++) {
                for (int k = 0; k < 2; k++) {
                    if (p + 2 > u.size()) return u;
                    uint16_t l = 0;
                    memcpy(&l, u.data() + p, 2);
                    if (p + 2 + l > u.size()) return u;
                    o.append(u, p, 2 + static_cast<size_t>(l));
                    p += 2 + static_cast<size_t>(l);
                }
                if (p + m * 3 > u.size()) return u;
                rows_of(p, 2);
                rows_of(p + m * 2, 1);
                p += m * 3;
            }
            return p == u.size() ? o : u;
        }
        return u;
    }
    // a column array (oldest first, w characters a column) of m columns as n (LANES: one column a second -> n)
    static std::string seg_expand_cols(const std::string& h, size_t m, size_t n, size_t w) {
        if (n <= m || h.size() != m * w) return h;
        std::string o;
        o.reserve(n * w);
        for (size_t i = 0; i < n; i++) o.append(h, src_row(i, m, n) * w, w);
        return o;
    }
    template <typename F> std::string seg_bin(uint32_t req, uint32_t form, const std::vector<Seg>& segs, int64_t bound, F f) {
        const ArchMemoOn memo;   // (the archive's blocks read once over the segments)
        std::vector<std::string> ans(segs.size());
        std::vector<uint8_t> done, over(segs.size(), 0);
        // (review fix: the container's bytes bounded - SEG_BYTES_MAX - newest segment first: a segment whose answer would
        // pass it, and every older one, is not answered - not even computed)
        size_t used = 32 + 24 * segs.size();
        bool full = false;
        seg_each(segs, bound, [&](size_t k) {
            if (full) {
                over[k] = 1;
                return;
            }
            const Seg& g = segs[k];
            const int64_t secs = g.b - g.a;
            if (g.n > secs) ans[k] = seg_expand(f(g.a, g.b, static_cast<int>(secs)), static_cast<size_t>(secs), static_cast<size_t>(g.n));
            else ans[k] = f(g.a, g.b, g.n);
            if (used + ans[k].size() > SEG_BYTES_MAX) {
                std::string().swap(ans[k]);
                over[k] = 1;
                full = true;
                return;
            }
            used += ans[k].size();
        }, &done);
        uint32_t flags = 0, rows = 0;
        size_t bytes = 32;
        for (size_t k = 0; k < segs.size(); k++) {
            if (!done[k] || over[k]) flags |= 1;
            rows += static_cast<uint32_t>(segs[k].n);
            bytes += 24 + ans[k].size();
        }
        std::string m;
        m.reserve(bytes);
        put<uint32_t>(m, BRG_HIST_BIN_TYPE);
        put<uint32_t>(m, 5);
        put<uint32_t>(m, req);
        put<uint32_t>(m, form);
        put<uint32_t>(m, static_cast<uint32_t>(segs.size()));
        put<uint32_t>(m, rows);
        put<uint32_t>(m, flags);
        put<uint32_t>(m, 0);
        for (size_t k = 0; k < segs.size(); k++) {
            put<double>(m, static_cast<double>(segs[k].a));
            put<double>(m, static_cast<double>(segs[k].b));
            put<uint32_t>(m, static_cast<uint32_t>(segs[k].n));
            put<uint32_t>(m, static_cast<uint32_t>(ans[k].size()));
            m += ans[k];
        }
        return m;
    }
    // BRG_HIST_IDQ / _IDT of a lane (L<vfo>): the IDs whose points lie inside the lane's runs in [t0, t1), one entry per
    // (plugin, ID text) - "h" its X handle (a pick follows it everywhere), "hs" its handles on the lane's tracks. Every
    // point read (no head counts: a minute's points can be on either side of a run's edge), the newest minute first
    // within ID_READ_MAX (cut: the newest part)
    std::string lane_ids(uint32_t req, int vfo, int64_t t0, int64_t t1, int frame, bool traces, int rows, int mx, const std::string& filt,
                         const std::vector<std::string>& hs) {
        const int64_t st0 = steady_ms();
        flush();
        const NavFiles nfq(this);
        const TrackIvs bt = lane_by_track(lane_runs(vfo, t0, t1), t0, t1);
        std::vector<int64_t> trs;
        for (const auto& [tr, iv] : bt) trs.push_back(tr);
        struct Acc {
            double c = 0, s = 0;
            int w = 0;
        };
        struct E {
            std::string tid, plugin;
            bool packet = false;
            int64_t pts = 0, f = INT64_MAX, l = INT64_MIN, lk = INT64_MIN;
            double brg = NAN;
            int conf = -1;
            std::set<int64_t> trs;
            std::map<int, Acc> rows;
        };
        std::map<std::pair<std::string, std::string>, E> m;   // (plugin, text)
        std::set<std::pair<std::string, std::string>> want_k;
        std::set<std::string> want_t;
        for (const auto& h : hs) {
            std::string pl, tid;
            if (bids::parse_xhandle(h, &pl, &tid) && want_k.insert({pl, tid}).second) want_t.insert(tid);
        }
        const double bin = traces ? static_cast<double>(t1 - t0) / rows : 1.0;
        const bool fine = bin < 60;
        auto row_of = [&](double tc) { return static_cast<int>(std::floor((t1 - tc) / bin)); };
        const std::vector<float>& cs = cs_table();
        const std::string fl = lower(filt);
        bool ok = true, arch_ = false;
        uint32_t flags = 0;
        rd_begin();
        if (db.db && !trs.empty() && (hs.empty() || !want_t.empty()))
            ok = each_piece_x(trs, t0 - (bids::PIECE_S - 1), t1 - 1, hs.empty() ? nullptr : &want_t, [](const bids::DPiece&) { return true; }, [&](const bids::DPiece& p) {
                auto ivit = bt.find(p.track);
                if (ivit == bt.end()) return true;
                arch_ = arch_ || p.arch;
                for (const auto& x : p.ids) {
                    if (x.tid.empty() || !x.have_pts) continue;
                    if (!want_k.empty() && !want_k.count({x.plugin, x.tid})) continue;
                    E* e = nullptr;
                    for (const auto& q : x.pts) {
                        const int64_t t = p.t0 + q.sec;
                        if (t < t0 || t >= t1 || !in_ivs(ivit->second, t)) continue;
                        if (!e) {
                            e = &m[{x.plugin, x.tid}];
                            e->tid = x.tid;
                            e->plugin = x.plugin;
                            e->packet = e->packet || x.packet;
                            e->trs.insert(p.track);
                        }
                        e->pts++;
                        e->f = std::min(e->f, t);
                        if (t > e->l || (t == e->l && p.k > e->lk)) {
                            e->l = t;
                            e->lk = p.k;
                            e->brg = bids::frame_brg(q.brg / 10.0, p.hd[q.sec], frame);
                            e->conf = q.conf;
                        }
                        if (traces) {
                            const int cd = bids::frame_cd(q.brg, p.hd[q.sec], frame);
                            const int r = row_of(fine ? t + 0.5 : p.t0 + 30.0);
                            if (cd < 0 || r < 0 || r >= rows) continue;
                            Acc& a = e->rows[r];
                            a.c += cs[2 * static_cast<size_t>(cd)];
                            a.s += cs[2 * static_cast<size_t>(cd) + 1];
                            a.w++;
                        }
                    }
                }
                return true;
            }, false, nullptr, false, nullptr);
        const bool cut = rd_end();
        if (lane_unknown(t0, t1)) ok = false;   // (fix round 1, A3)
        // the directory's word on each (its tracks of the lane): label, first / last heard, points recorded
        std::vector<E*> v;
        std::map<E*, DirE> dir;
        for (auto& [k, e] : m) {
            DirE d;
            int64_t newest = INT64_MIN;
            for (int64_t tr : e.trs) {
                const DirE x = dir_of(tr, e.tid);
                if (!x.found) continue;
                if (!d.found) {
                    d = x;
                } else {
                    d.first = std::min(d.first, x.first);
                    d.npts += x.npts;
                    d.packet = d.packet || x.packet;
                    if (x.last > newest) d.label = x.label;
                    d.last = std::max(d.last, x.last);
                }
                newest = std::max(newest, x.last);
            }
            if (!fl.empty() && lower(e.tid).find(fl) == std::string::npos && lower(d.label).find(fl) == std::string::npos) continue;
            dir[&e] = d;
            v.push_back(&e);
        }
        const int64_t total = static_cast<int64_t>(v.size());
        std::sort(v.begin(), v.end(), [](const E* a, const E* b) {
            return a->pts != b->pts ? a->pts > b->pts : a->l != b->l ? a->l > b->l : a->tid != b->tid ? a->tid < b->tid : a->plugin < b->plugin;
        });
        auto handles = [&](const E& e) {
            std::string o = "[";
            bool f1 = true;
            for (int64_t tr : e.trs) {
                o += std::string(f1 ? "" : ",") + "\"" + bids::handle(tr, e.tid) + "\"";
                f1 = false;
            }
            return o + "]";
        };
        if (!traces) {
            if (static_cast<int64_t>(v.size()) > mx) v.resize(static_cast<size_t>(mx));
            std::ostringstream o;
            o << "{\"brg_hist_ids\":{\"req\":" << req << ",\"vfo\":-1,\"track\":0,\"h\":\"L" << vfo << "\",\"t0\":" << t0 << ",\"t1\":" << t1 << ",\"frame\":" << frame
              << ",\"mode\":\"span\",\"total\":" << total << ",\"n\":" << v.size() << ",\"arch\":" << (arch_ ? "true" : "false") << ",\"ok\":" << (ok ? "true" : "false")
              << ",\"cut\":" << (cut ? "true" : "false") << ",\"ids\":[";
            bool f1 = true;
            for (E* ep : v) {
                const E& e = *ep;
                const DirE& d = dir[ep];
                const std::string xh = bids::xhandle(e.plugin, e.tid);
                o << (f1 ? "" : ",") << "{\"h\":\"" << xh << "\",\"x\":\"" << xh << "\",\"hs\":" << handles(e) << ",\"id\":\"" << json_escape(e.tid) << "\",\"label\":\""
                  << json_escape(d.label) << "\",\"plugin\":\"" << json_escape(e.plugin) << "\",\"packet\":" << (e.packet || d.packet ? "true" : "false")
                  << ",\"first\":" << (d.found ? d.first : e.f) << ",\"last\":" << (d.found ? d.last : e.l) << ",\"recorded\":" << (d.found ? d.npts : e.pts)
                  << ",\"pts\":" << e.pts << ",\"f\":" << e.f << ",\"l\":" << e.l << ",\"brg\":" << jnum(e.brg, 1) << ",\"conf\":" << (e.conf >= 0 ? num(e.conf / 255.0, 2) : "null")
                  << "}";
                f1 = false;
            }
            o << "],\"ms\":" << steady_ms() - st0 << "}}";
            return o.str();
        }
        // the traces (BRG_HIST_IDT's binary type 12 sub 3): the handle field is the X handle, then the ID text
        const int cap = std::max(1, std::min({mx, 64, static_cast<int>(290000 / (static_cast<int64_t>(rows) * 3 + 96))}));
        if (static_cast<int>(v.size()) > cap) {
            v.resize(static_cast<size_t>(cap));
            flags |= 4;
        }
        if (arch_) flags |= 1;
        if (!ok) flags |= 2;
        if (cut) flags |= 16;
        std::string o;
        put<uint32_t>(o, BRG_HIST_BIN_TYPE);
        put<uint32_t>(o, 3);
        put<uint32_t>(o, req);
        put<int32_t>(o, -1);
        put<int64_t>(o, 0);
        put<double>(o, static_cast<double>(t0));
        put<double>(o, static_cast<double>(t1));
        put<uint32_t>(o, static_cast<uint32_t>(rows));
        put<uint32_t>(o, static_cast<uint32_t>(frame));
        put<uint32_t>(o, static_cast<uint32_t>(v.size()));
        put<uint32_t>(o, static_cast<uint32_t>(total));
        put<uint32_t>(o, flags | (fine ? 0u : 8u));
        put<uint32_t>(o, static_cast<uint32_t>(std::min<int64_t>(steady_ms() - st0, 0xffffffff)));
        for (E* ep : v) {
            const std::string h = bids::xhandle(ep->plugin, ep->tid);
            put<uint16_t>(o, static_cast<uint16_t>(h.size()));
            o += h;
            put<uint16_t>(o, static_cast<uint16_t>(std::min<size_t>(ep->tid.size(), 1000)));
            o += ep->tid.substr(0, 1000);
            for (int r = 0; r < rows; r++) {
                auto it = ep->rows.find(r);
                const double b = it != ep->rows.end() && it->second.w > 0 ? bids::mean_deg(it->second.c, it->second.s, it->second.w) : NAN;
                put<uint16_t>(o, is_finite_value(b) ? static_cast<uint16_t>(static_cast<int>(std::lround(b * 10)) % 3600) : uint16_t{0xffff});
            }
            for (int r = 0; r < rows; r++) {
                auto it = ep->rows.find(r);
                o += static_cast<char>(it != ep->rows.end() ? std::min(it->second.w, 255) : 0);
            }
        }
        return o;
    }
    // BRG_HIST_ATS: every stored second of the subject in [t0, t1) - what BRG_HIST_AT answers for it alone with bearing
    // -1, without "req" (a VFO / track / lane: the seconds with a lobe; an ID: the seconds with a point of it)
    std::string moments(uint32_t req, const Subj& s, int64_t t0, int64_t t1, int frame) {
        const int64_t st0 = steady_ms();
        flush();
        const NavFiles nfq(this);
        std::map<int64_t, std::string> at;
        bool cut = false, ok = true;
        if (db.db && s.kind <= 1) {
            const int64_t tr = s.kind == 0 ? track_of(s.vfo) : s.track;
            if (tr) {
                const std::string head = "{\"vfo\":" + std::to_string(s.kind == 0 ? s.vfo : -1) + ",\"track\":" + std::to_string(tr);
                if (!each_sec(tr, t0, t1 - 1, true, [&](const arch::SecRow& x) {
                        if (!x.nf || x.lobe.size() != static_cast<size_t>(BINS) || at.count(x.t)) return true;
                        std::ostringstream o;
                        o << head;
                        at_json(o, x, tr);
                        o << "}";
                        at[x.t] = o.str();
                        return true;
                    }))
                    ok = false;
            }
        } else if (db.db && s.kind == 4) {
            if (lane_unknown(t0, t1)) ok = false;   // (fix round 1, A3)
            // (each track read once over its runs' hull, filtered by them - fix round 1, A2)
            for (const auto& [tr, iv] : lane_by_track(lane_runs(s.vfo, t0, t1), t0, t1))
                    if (!each_sec(tr, iv.front().first, iv.back().second - 1, true, [&, trk = tr, ivp = &iv](const arch::SecRow& x) {
                            if (!x.nf || x.lobe.size() != static_cast<size_t>(BINS) || at.count(x.t) || !in_ivs(*ivp, x.t)) return true;
                            std::ostringstream o;
                            o << "{\"vfo\":-1,\"h\":\"L" << s.vfo << "\",\"track\":" << trk;
                            at_json(o, x, trk);
                            o << "}";
                            at[x.t] = o.str();
                            return true;
                        }))
                        ok = false;
        } else if (db.db) {
            std::map<int64_t, std::string> ps;
            if (s.kind == 2) {
                id_at_x(req, std::vector<int64_t>{s.track}, s.tid, t0, t1 - 1, -1.0, frame, "", "", false, &ps, &cut, &ok);
            } else {
                const XPlugin xp(this, s.plugin);
                bool capped = false;
                const std::vector<int64_t> trs = x_tracks(s.plugin, s.tid, t0, t1 - 1, false, &capped);
                id_at_x(req, trs, s.tid, t0, t1 - 1, -1.0, frame, bids::xhandle(s.plugin, s.tid), s.plugin, capped, &ps, &cut, &ok);
            }
            for (auto& [t, m] : ps) at[t] = "{" + m + "}";
        }
        std::ostringstream o;
        o << "{\"brg_hist_ats\":{\"req\":" << req << ",\"h\":\"" << json_escape(s.text) << "\",\"t0\":" << t0 << ",\"t1\":" << t1 << ",\"at\":[";
        bool f1 = true;
        for (const auto& [t, x] : at) {
            o << (f1 ? "" : ",") << x;
            f1 = false;
        }
        o << "],\"n\":" << at.size() << ",\"cut\":" << (cut ? "true" : "false") << ",\"ok\":" << (ok ? "true" : "false") << ",\"ms\":" << steady_ms() - st0 << "}}";
        return o.str();
    }
    // every stored second of a track with t in [lo, hi] - the archives' (older)
    // first, then the store's - each to f (false: stop). The histogram's and the
    // lobe's reading. false: an archive could not be read (its rows are missing)
    // (this thread is the store's only deleter: the state read here holds for the whole reading)
    // (head, 2026-12-15: the archives' rows without their lobes - arch::decode_secs_head: the same rows, the same blocks
    // read or refused; the store's rows as ever)
    template <typename F> bool each_sec(int64_t tr, int64_t lo, int64_t hi, bool frames_only, F f, bool head = false) {
        bool stopped = false;
        const Seen seen = seen_of(db.db);
        const bool ok = arch_each<arch::SecRow>(arch::T_SECS, tr, lo, hi, head ? arch::decode_secs_head : arch::decode_secs, [&](const arch::SecRow& x) {
            if (frames_only && !x.nf) return true;
            if (f(x)) return true;
            stopped = true;
            return false;
        }, seen, head ? 1 : 0);
        if (!stopped) live_secs(tr, lo, hi, frames_only, f);
        return ok;
    }
    // (frames: the histograms to decode - arch::decode_mins' bits; the others stay empty)
    template <typename F> bool each_min(int64_t tr, int64_t lo, int64_t hi, F f, unsigned frames = 31) {
        bool stopped = false;
        const Seen seen = seen_of(db.db);
        auto dec = [frames](const void* d, size_t n, int64_t t, std::vector<arch::MinRow>* out) { return arch::decode_mins(d, n, t, out, frames); };
        const bool ok = arch_each<arch::MinRow>(arch::T_MINS, tr, lo, hi, dec, [&](const arch::MinRow& x) {
            if (f(x)) return true;
            stopped = true;
            return false;
        }, seen, frames);
        if (!stopped) live_mins(tr, lo, hi, f, frames);
        return ok;
    }
    // the store's rows of a track, t in [lo, hi], each to f (false: stop)
    template <typename F> void live_secs(int64_t tr, int64_t lo, int64_t hi, bool frames_only, F f) {
        sqlite3_stmt* st = nullptr;
        const std::string sql = std::string("SELECT ") + rot::SECS_COLS + " FROM secs WHERE t>=? AND t<=? AND track=?" + (frames_only ? " AND nf>0" : "");
        if (sqlite3_prepare_v2(db.db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return;
        sqlite3_bind_int64(st, 1, lo);
        sqlite3_bind_int64(st, 2, hi);
        sqlite3_bind_int64(st, 3, tr);
        arch::SecRow x;
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (!rot::read_sec(st, &x)) x.lobe.clear();
            if (!f(x)) break;
        }
        sqlite3_finalize(st);
    }
    template <typename F> void live_mins(int64_t tr, int64_t lo, int64_t hi, F f, unsigned frames = 31) {
        sqlite3_stmt* st = nullptr;
        const std::string sql = std::string("SELECT ") + rot::MINS_COLS + " FROM mins WHERE t>=? AND t<=? AND track=?";
        if (sqlite3_prepare_v2(db.db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return;
        sqlite3_bind_int64(st, 1, lo);
        sqlite3_bind_int64(st, 2, hi);
        sqlite3_bind_int64(st, 3, tr);
        arch::MinRow x;
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (!rot::read_min(st, &x, frames)) x.hist.clear();
            if (!f(x)) break;
        }
        sqlite3_finalize(st);
    }
};

Worker* g_worker = nullptr;   // the worker thread's (jobs run on it)

// ============================================================================
// Exports and the legacy session: the export thread, its own read-only
// connection (WAL: it reads while the worker writes; each chunk is its own
// short read, so checkpoints go on)
// ============================================================================
// The rows of a span in (t, track) order from the store AND the archives: the
// store's in pages after a cursor (short reads - the worker's checkpoints go
// on), the archives' block by block - a block is decoded when the merge
// reaches its first row (blocks of one track follow each other; at most one
// per track is open at a time). Rows outside [lo, hi] and the spans are skipped.
template <typename Row>
struct Merge {
    struct B {
        int src;                    // index into files
        int64_t id, t0, track;
        int64_t seg = 0, k1 = 0, leg = 0;
        int64_t at = INT64_MIN, atr = INT64_MIN;   // only rows after (at, atr): a segment that left the store
                                                   // during the export - its rows up to there were read from the store
    };
    // the next page of the store (and its state, read in the same transaction): -1 error, else its rows (0: done)
    std::function<int(int64_t*, int64_t*, std::vector<Row>*, Seen*)> live;
    std::function<bool(const B&, const std::string&, std::vector<Row>*)> decode;   // (the block, its data)
    // segments that left the store since `from` (k_done / leg_step moved): their blocks into pend, rows after (ct, ctr)
    std::function<void(const Seen& from, const Seen& to, int64_t ct, int64_t ctr)> adopt;
    const std::vector<std::string>* files = nullptr;   // the archive files (names in DIR)
    const std::vector<int64_t>* fseq = nullptr;        // ... their seq: a file of that name made again is another file
    std::vector<B> pend;
    size_t ppos = 0;
    std::vector<Row> lbuf;
    size_t lpos = 0;
    bool ldone = false;
    int64_t ct = 0, ctr = 0;
    Seen seen;                        // the store's state the pend list follows
    struct Run {
        std::vector<Row> rows;
        size_t pos = 0;
    };
    std::vector<Run> runs;
    int64_t lo = 0, hi = 0;           // native units, inclusive
    const std::vector<std::pair<int64_t, int64_t>>* spans = nullptr;   // [a, b) native
    bool err = false;
    std::string errmsg;
    std::string partial;   // (round 8, D1: a block that did not decode - skipped, the export goes on; said at its end)

    bool in_spans(int64_t t) const {
        if (!spans || spans->empty()) return true;
        auto it = std::upper_bound(spans->begin(), spans->end(), std::make_pair(t, INT64_MAX));
        return it != spans->begin() && t < std::prev(it)->second;
    }
    void add(std::vector<B> bs) {   // more blocks, in t0 order with those not opened yet
        pend.insert(pend.end(), bs.begin(), bs.end());
        std::stable_sort(pend.begin() + static_cast<std::ptrdiff_t>(ppos), pend.end(), [](const B& a, const B& b) { return a.t0 < b.t0; });
    }
    // the next row; false: none left (or an error: err)
    bool next(Row* out) {
        for (;;) {
            if (lpos >= lbuf.size() && !ldone && live) {
                lbuf.clear();
                lpos = 0;
                const int64_t ct0 = ct, ctr0 = ctr;
                Seen s;
                const int n = live(&ct, &ctr, &lbuf, &s);
                if (n < 0) {
                    err = true;
                    return false;
                }
                // rows that left the store since the last page: from their archive now (those up
                // to the last page's end came from the store; every row emitted so far is <= it)
                if (adopt && (s.k_done != seen.k_done || s.leg_step != seen.leg_step || s.extra_text != seen.extra_text)) {
                    adopt(seen, s, ct0, ctr0);
                    seen = s;
                    if (err) return false;   // (an archive could not be read: not "no rows")
                }
                if (n == 0) ldone = true;
            }
            const Row* best = nullptr;
            int bi = -2;   // -1 the store, else a run
            if (lpos < lbuf.size()) {
                best = &lbuf[lpos];
                bi = -1;
            }
            for (size_t i = 0; i < runs.size(); i++) {
                const Row& r = runs[i].rows[runs[i].pos];
                if (!best || r.t < best->t || (r.t == best->t && r.track < best->track)) {
                    best = &r;
                    bi = static_cast<int>(i);
                }
            }
            // a block whose first row comes before: open it first
            if (ppos < pend.size() && (!best || pend[ppos].t0 <= best->t)) {
                const B b = pend[ppos++];
                Run run;
                std::string data;
                arch::File af;
                const std::string& fn = (*files)[static_cast<size_t>(b.src)];
                std::string oe;
                if (!af.open(arch::dir_path() + "/" + fn, true, &oe)) {
                    err = true;
                    errmsg = read_fail(fn, af.last_rc(), oe);
                    return false;
                }
                if (std::atoll(af.meta("seq").c_str()) != (*fseq)[static_cast<size_t>(b.src)] || !af.block_data(b.id, &data)) {
                    err = true;
                    errmsg = read_fail(fn, af.last_rc(), af.last_rc() ? rc_why(af, "") : "");
                    return false;
                }
                if (!decode(b, data, &run.rows)) {
                    if (partial.empty()) partial = read_fail_block(fn, b.id);
                    else read_fail_block(fn, b.id);
                    continue;   // (D1: one bad block costs one block)
                }
                std::vector<Row> keep;
                keep.reserve(run.rows.size());
                for (auto& r : run.rows)
                    if (r.t >= lo && r.t <= hi && in_spans(r.t) && (r.t > b.at || (r.t == b.at && r.track > b.atr))) {
                        r.src = b.src;
                        keep.push_back(std::move(r));
                    }
                run.rows.swap(keep);
                if (!run.rows.empty()) runs.push_back(std::move(run));
                continue;
            }
            if (!best) return false;
            if (bi == -1) {
                if (!in_spans(lbuf[lpos].t)) {
                    lpos++;
                    continue;
                }
                *out = std::move(lbuf[lpos++]);
            } else {
                Run& r = runs[static_cast<size_t>(bi)];
                *out = std::move(r.rows[r.pos++]);
                if (r.pos >= r.rows.size()) runs.erase(runs.begin() + bi);
            }
            return true;
        }
    }
};

// the archive files the running exports read (a day's Delete refuses while one of its parts is among them)
std::mutex g_exp_use_mu;
std::map<std::string, int> g_exp_use;
bool exp_using(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_exp_use_mu);
    return g_exp_use.count(name) > 0;
}
// an archive file's rows may be in an export's span [t0, t1) ms (its seconds: a DoA row of second s is in
// [s * 1000, s * 1000 + 999], an old-format second rebuilt at s * 1000 + 500)
bool export_touches(const arch::FileInfo& f, const Span& sp) { return !(f.t1 * 1000 + 999 < sp.t0_ms || f.t0 * 1000 > sp.t1_ms - 1); }
struct Job {
    uint64_t id = 0;
    Span sp;
    bool stream = false;
    std::string name, path, tmp;    // file: doa_recordings/<name>, written as <name>.tmp and renamed at the end
    StreamDoneNote done;
    std::shared_ptr<std::atomic<bool>> gone;   // a stream's client went away (the route's onAborted)
    bool started = false;
    int phase = 0;                  // 0: seconds before recs_since (rebuilt from secs), 1: recs
    std::unique_ptr<Merge<arch::SecRow>> ms;   // phase 0's rows (the store's + the archives')
    std::unique_ptr<Merge<arch::RecRow>> mr;   // phase 1's
    std::vector<std::string> files;            // the archive files it reads
    std::vector<arch::FileInfo> finfo;
    std::vector<std::map<int64_t, std::string>> fstrs;                      // their station IDs
    std::vector<std::map<int64_t, std::pair<int64_t, std::string>>> ftracks;   // their tracks
    std::vector<int64_t> fsince, frebuild;     // their store's recs_since / rebuild_k (the rule for rebuilt seconds; the store's when they say none)
    std::vector<int64_t> fseq;                 // their seq (a name can come again for another file)
    bool has_file(const arch::FileInfo& f) const {
        for (size_t i = 0; i < files.size(); i++)
            if (files[i] == f.name && fseq[i] == f.seq) return true;
        return false;
    }
    Job() = default;
    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;
    ~Job() {
        std::lock_guard<std::mutex> lk(g_exp_use_mu);
        for (const auto& n : files) {
            auto it = g_exp_use.find(n);
            if (it != g_exp_use.end() && --it->second <= 0) g_exp_use.erase(it);
        }
    }
    void add_file(const arch::FileInfo& f, const Seen& s) {
        {
            std::lock_guard<std::mutex> lk(g_exp_use_mu);
            g_exp_use[f.name]++;
        }
        files.push_back(f.name);
        fseq.push_back(f.seq);
        finfo.push_back(f);
        arch::File af;
        std::map<int64_t, std::string> ss;
        std::map<int64_t, std::pair<int64_t, std::string>> tt;
        int64_t since = s.recs_since, rb = s.rebuild_k;
        if (af.open(arch::dir_path() + "/" + f.name, true, nullptr)) {
            ss = af.strs();
            tt = af.tracks();
            const std::string a = af.meta("recs_since"), b = af.meta("rebuild_k");
            if (!a.empty()) since = std::atoll(a.c_str());
            if (!b.empty()) rb = std::atoll(b.c_str());
        }
        fstrs.push_back(std::move(ss));
        ftracks.push_back(std::move(tt));
        fsince.push_back(since);
        frebuild.push_back(rb);
    }
    // a segment whose seconds may be rebuilt (rows from before format 3, or of the
    // chunk the conversion gave the last 600 s of an older store)
    bool rebuildable(size_t i, int64_t leg, int64_t k1) const { return leg > 0 || k1 <= frebuild[i]; }
    std::vector<std::pair<int64_t, int64_t>> spans_ms, spans_s;          // the timeframes (spans=), [a, b)
    int64_t rows = 0, total = 0, first_s = 0;
    // A stream thinned to Span::max_rows: one row of each k of a VFO's rows
    // (per VFO and frequency, so every track keeps the same share), the one
    // with the highest confidence (a burst wins over MUSIC frames on noise);
    // the kept rows go out in time order (held until no open group can still
    // give an earlier one)
    // A group also closes at a gap in its rows longer than gap_ms (thin_rows), so
    // rows far apart in time - two bursts hours apart - never compete; at most
    // max_rows / 10 groups close early that way (each adds a row past max_rows)
    struct ThinGroup {
        int64_t n = 0, t0 = 0, tl = 0;   // rows in it, the first one's time, the last one's
        DoaRecord best;
    };
    int64_t every = 1, gap_ms = 0, gap_left = 0;
    std::map<int64_t, ThinGroup> thin;
    std::vector<DoaRecord> held;     // kept, not yet written
    std::string ant, sid;           // phase 0's antenna / station (as now)
    DoaFileWriter w;
    // (an ID's heat map, &id=: Span::idh) the worker's answer (id_heat_rows), then written EXPORT_CHUNK rows a step
    struct IdAns {
        std::atomic<bool> ready{false};
        std::vector<Worker::IdRow> rows;
        std::map<int64_t, double> freq;   // its tracks' frequencies (Hz)
        int64_t every = 1;
        bool cut = false, over = false, ok = true;
        std::string err;
    };
    std::shared_ptr<IdAns> ida;
    size_t idpos = 0;
    double idfreq = 0;              // (its rows' frequency, Hz)
};
struct ExpState {                   // the status' "export" (SH().mu)
    uint64_t id = 0;
    std::string state, name, fmt, err;   // state: "" never, running, done, error, cancelled
    int64_t t0 = 0, t1 = 0, track = -1, rows = 0, total = 0, bytes = 0, first_s = 0;
    double pct = -1;                     // (W17: a zip export's own progress; -1: rows of total)
};
// A LOG_START .. LOG_STOP session. Its rows are the store's, handed over by
// the worker after each write in row-number order (g_rec_seq: given when a
// row is queued), so the wall clock never decides what goes in: the rows
// numbered after LOG_START up to LOG_STOP. Sessions are written in order on
// the export thread; a new one can start while the last one is being
// finished (its rows wait in `pend`). Only the export thread touches a
// session's writer; e_mu guards the fields, never held across file I/O.
struct Sess {
    uint64_t id = 0;
    DoaFormat fmt = DoaFormat::SQLITE;
    std::string name, path;
    uint64_t start_seq = 0, stop_seq = UINT64_MAX;   // rows numbered (start, stop]
    int64_t t0 = 0, t1 = 0;                          // epoch ms (status only)
    bool opened = false, failed = false;
    uint64_t entries = 0, bytes = 0;
    std::string err;
    int64_t synced = 0;                              // steady ms
    int64_t said = 0;                                // steady ms: a failure logged last (at most one a minute)
    bool dirty = false;
    std::vector<DoaRecord> pend;                     // its rows not written yet (export thread)
    std::atomic<uint64_t> dropped{0};                // rows that found the hand-off full (HANDOFF_MAX)
    DoaFileWriter w;                                 // (export thread)
    // (W21, 2026-12-21) an append session (append_start: a loaded file written on) - not the DoA Recording's
    // (session_info skips it); syncs: how often its rows were made durable in the file (a page reads it again then)
    bool app = false;
    uint64_t syncs = 0;
    std::atomic<bool> hold{false};                   // (an append session) its file not opened yet: its rows wait in pend
};
std::mutex e_mu;
std::condition_variable e_cv, sess_cv;
std::deque<std::unique_ptr<Job>> e_jobs;
std::deque<std::shared_ptr<Sess>> g_sessions;       // e_mu: oldest first; done ones leave
std::shared_ptr<Sess> g_last_sess;                  // e_mu: the newest, kept for the status after it ended
std::shared_ptr<Sess> g_last_app;                   // e_mu: (W21) the newest append session, kept after it ended
std::vector<std::pair<uint64_t, DoaRecord>> g_inbox; // e_mu: rows from the worker for the sessions
uint64_t g_sess_seq = 0;
ExpState g_exp;
std::atomic<bool> g_exp_cancel{false};
std::atomic<bool> g_exp_stop{false};
uint64_t g_job_seq = 0;
// (an ID's heat map) set under e_mu with e_cv's notify by an answer the export thread waits for: it then does not
// wait (a notify before its wait began is not lost)
bool g_e_kick = false;

void Worker::hand_to_session() {
    if (!g_sess_any.load() || ready_rec.empty()) return;
    std::lock_guard<std::mutex> lk(e_mu);
    for (auto& x : ready_rec) {
        if (g_inbox.size() < HANDOFF_MAX) {
            g_inbox.emplace_back(x.seq, x.r);
            continue;
        }
        // the session's file can't keep up (its medium stalls while the store's
        // doesn't): the row is dropped and counted, memory stays bounded
        for (auto& o : g_sessions)
            if (x.seq > o->start_seq && x.seq <= o->stop_seq) {
                o->dropped++;
                break;
            }
    }
}

void Worker::mark_flushed() {
    g_delivered = swapped_seq;
    e_cv.notify_all();
}

void remove_with_sidecars(const std::string& f) {
    std::error_code ec;
    std::filesystem::remove(f, ec);
    std::filesystem::remove(f + "-wal", ec);
    std::filesystem::remove(f + "-shm", ec);
    std::filesystem::remove(f + "-journal", ec);
}

std::string utc_text(int64_t s) {
    std::time_t t = static_cast<std::time_t>(s);
    std::tm tmv{};
    gmtime_r(&t, &tmv);
    char b[40];
    std::strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S UTC", &tmv);
    return b;
}

struct Reader {
    sqlite3* db = nullptr;
    std::map<int64_t, std::string> sids;
    std::map<int64_t, double> freqs;
    bool open() {
        if (db) return true;
        if (!g_db_ready.load()) return false;
        if (sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            db = nullptr;
            return false;
        }
        sqlite3_busy_timeout(db, 5000);
        return true;
    }
    void close() {
        if (db) sqlite3_close(db);
        db = nullptr;
    }
    std::string sid(int64_t id) {
        auto it = sids.find(id);
        if (it != sids.end()) return it->second;
        std::string v;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT s FROM strs WHERE id=?", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, id);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) v = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            sqlite3_finalize(st);
        }
        return sids[id] = v;
    }
    double freq(int64_t track) {
        auto it = freqs.find(track);
        if (it != freqs.end()) return it->second;
        double v = 0;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT freq_hz FROM tracks WHERE id=?", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, track);
            if (sqlite3_step(st) == SQLITE_ROW) v = static_cast<double>(sqlite3_column_int64(st, 0));
            sqlite3_finalize(st);
        }
        return freqs[track] = v;
    }
    // -1: an error
    int64_t scalar(const char* sql, std::initializer_list<int64_t> args) {
        int64_t v = -1;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
            int i = 1;
            for (int64_t a : args) sqlite3_bind_int64(st, i++, a);
            if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        return v;
    }
    // a page of the store's legacy rows after (*ct, *ctr) with t <= hi (ms), in time order
    // (one read transaction: the page and the store's state - which segments have left it - agree)
    int recs_page(int64_t track, int64_t hi, int64_t* ct, int64_t* ctr, std::vector<arch::RecRow>* out, Seen* s) {
        if (sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) return -1;
        *s = seen_of(db);
        const int n = recs_page_(track, hi, ct, ctr, out);
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
        return s->store.empty() ? -1 : n;
    }
    int recs_page_(int64_t track, int64_t hi, int64_t* ct, int64_t* ctr, std::vector<arch::RecRow>* out) {
        sqlite3_stmt* st = nullptr;
        const std::string sql = std::string("SELECT ") + rot::RECS_COLS +
                                " FROM recs WHERE (t, track) > (?1, ?2) AND t <= ?3 AND (?4 < 0 OR track = ?4) ORDER BY t, track LIMIT ?5";
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return -1;
        sqlite3_bind_int64(st, 1, *ct);
        sqlite3_bind_int64(st, 2, *ctr);
        sqlite3_bind_int64(st, 3, hi);
        sqlite3_bind_int64(st, 4, track);
        sqlite3_bind_int(st, 5, EXPORT_CHUNK);
        int got = 0, rc;
        arch::RecRow r;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            got++;
            *ct = sqlite3_column_int64(st, 0);
            *ctr = sqlite3_column_int64(st, 1);
            if (!rot::read_rec(st, &r)) continue;   // (a damaged spectrum: the row is left out)
            out->push_back(std::move(r));
        }
        sqlite3_finalize(st);
        return rc == SQLITE_DONE ? got : -1;   // BUSY / IOERR / CORRUPT: not the end of the span
    }
    // a format-1 history (before recs_since): a page of seconds with frames
    // (those that have legacy rows - recorded with the clock behind recs_since -
    // left out: not rebuilt as well)
    int secs_page(int64_t track, int64_t hi_s, int64_t* ct, int64_t* ctr, std::vector<arch::SecRow>* out, Seen* s) {
        if (sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) return -1;
        *s = seen_of(db);
        const int n = secs_page_(track, hi_s, ct, ctr, out, s->rebuild_k);
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
        return s->store.empty() ? -1 : n;
    }
    // (only seconds of rows from before format 3 - or of the chunk the conversion gave the
    // last 600 s of an older store: rebuild_k - with no DoA row in their second)
    int secs_page_(int64_t track, int64_t hi_s, int64_t* ct, int64_t* ctr, std::vector<arch::SecRow>* out, int64_t rebuild_k) {
        sqlite3_stmt* st = nullptr;
        const std::string sql = std::string("SELECT ") + rot::SECS_COLS +
                                " FROM secs WHERE (t, track) > (?1, ?2) AND t <= ?3 AND nf > 0 AND (?4 < 0 OR track = ?4) AND (k IS NULL OR k <= ?6)"
                                " AND NOT EXISTS (SELECT 1 FROM recs r WHERE r.t >= secs.t * 1000 AND r.t < secs.t * 1000 + 1000 AND r.track = secs.track)"
                                " ORDER BY t, track LIMIT ?5";
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return -1;
        sqlite3_bind_int64(st, 6, rebuild_k);
        sqlite3_bind_int64(st, 1, *ct);
        sqlite3_bind_int64(st, 2, *ctr);
        sqlite3_bind_int64(st, 3, hi_s);
        sqlite3_bind_int64(st, 4, track);
        sqlite3_bind_int(st, 5, EXPORT_CHUNK);
        int got = 0, rc;
        arch::SecRow r;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            got++;
            *ct = sqlite3_column_int64(st, 0);
            *ctr = sqlite3_column_int64(st, 1);
            if (!rot::read_sec(st, &r) || r.lobe.size() != static_cast<size_t>(BINS)) continue;
            out->push_back(std::move(r));
        }
        sqlite3_finalize(st);
        return rc == SQLITE_DONE ? got : -1;
    }
    // a legacy row as the formats write it (every value the capture's; the
    // spectrum the SQLite format's to the bit - fast-math rounds u / 255 * max,
    // so the top bin is the stored max exactly)
    void to_record(const arch::RecRow& x, const std::string& sidv, DoaRecord* r) {
        r->source_stamp_ms = x.t;
        r->timestamp_ms = x.t + x.dt;
        r->decimator_id = x.vfo;
        r->app_bearing = static_cast<float>(x.brg);
        r->confidence = x.conf;
        r->power_db = x.pw;
        r->legacy_power_db = x.lp;
        r->freq_hz = static_cast<uint64_t>(x.freq);
        r->antenna = ant_name(x.ant);
        r->station_id_csv = sidv;
        r->lat = x.lat;
        r->lon = x.lon;
        const bool compass = x.hs & 1;
        // (a data point: its facts in the exports - the CSV's P<flags>, the SQLite row_flags)
        r->row_flags = (x.hs & PT_POINT) ? static_cast<uint32_t>(x.hs) : 0;
        r->gps_heading = compass ? 0.0 : x.hdg;
        r->compass_heading = compass ? x.hdg : 0.0;
        r->heading_sensor = compass ? "Compass" : "GPS";
        r->spectrum.resize(BINS);
        for (int i = 0; i < BINS; i++) r->spectrum[i] = x.spec[i] == 255 ? x.smax : x.spec[i] / 255.0 * x.smax;
    }
    // a second of a format-1 history as a row: t = the second + 500 ms, the
    // bearing = the stored peak - heading (the array frame), the spectrum from
    // the mean lobe turned back to the array frame, 10 log10 of the linear u8
    // (its dynamic range ends at -27 dB)
    void sec_record(const arch::SecRow& x, double freq_hz, const std::string& ant, const std::string& sidv, DoaRecord* r) {
        const int fl = x.flags == arch::NONE ? 0 : x.flags;
        const bool north = (fl & F_NORTH) && x.hdg != arch::NONE;
        const double hdg = north ? x.hdg / 100.0 : 0.0;
        r->source_stamp_ms = r->timestamp_ms = x.t * 1000 + 500;
        r->decimator_id = 0;
        r->app_bearing = static_cast<float>(wrap360((x.pk == arch::NONE ? 0 : x.pk) / 100.0 - hdg));
        r->confidence = (x.conf == arch::NONE ? 0 : x.conf) / 255.0;
        r->power_db = 0;
        r->legacy_power_db = -100.0;
        r->freq_hz = static_cast<uint64_t>(std::llround(freq_hz));
        r->antenna = ant;
        r->station_id_csv = sidv;
        const bool pos = (fl & F_POS) && x.lat != arch::NONE && x.lon != arch::NONE;
        r->lat = pos ? x.lat / 1e7 : 0.0;
        r->lon = pos ? x.lon / 1e7 : 0.0;
        const bool compass = north && (fl & F_COMPASS);
        r->gps_heading = north && !compass ? hdg : 0.0;
        r->compass_heading = compass ? hdg : 0.0;
        r->heading_sensor = compass ? "Compass" : "GPS";
        std::vector<double> db(BINS);
        double mn = 1e9;
        const uint8_t* u = x.lobe.data();
        for (int i = 0; i < BINS; i++) {
            const double xx = wrap360(hdg - i);
            const int k0 = static_cast<int>(xx) % BINS;
            const double fr = xx - std::floor(xx);
            const double v = (u[k0] * (1 - fr) + u[(k0 + 1) % BINS] * fr) / 255.0;
            db[i] = 10.0 * std::log10(std::max(v, 0.5 / 255.0));
            mn = std::min(mn, db[i]);
        }
        r->spectrum.resize(BINS);
        for (int i = 0; i < BINS; i++) r->spectrum[i] = db[i] - mn;
    }
};
Reader g_rd;   // the export thread's
// the store could not be read (the export's reader): the store is not damaged by a passing error - try again
std::string store_read_fail(const std::string& what = "") {
    return "read error: " + (what.empty() ? std::string("the store could not be read now (") + sqlite3_errmsg(g_rd.db) + ")" : what) + ": try again";
}

void set_exp(const Job& j, const char* state, const std::string& err) {
    std::lock_guard<std::mutex> lk(SH().mu);
    if (j.stream || g_exp.id != j.id) return;
    g_exp.state = state;
    g_exp.err = err;
    g_exp.rows = j.rows;
    g_exp.total = j.total;
    g_exp.first_s = j.first_s;
    mark_changed();
}

bool name_in_session(const std::string& base);

void finish_job(Job& j, int code0, const std::string& msg0) {
    int code = code0;
    std::string msg = msg0;
    std::string cerr_;
    // the file is complete only if its last write reached the medium
    if (!j.w.close(&cerr_) && code == 200) {
        code = 500;
        msg = cerr_;
    }
    std::error_code ec;
    if (code == 200 && !j.stream) {
        // created meanwhile (a LOG_START session of that name, a copy): not replaced
        if (std::filesystem::exists(j.path, ec) || name_in_session(j.name)) {
            code = 409;
            msg = "'" + j.name + "' already exists - not replaced";
        }
    }
    const bool ok = code == 200;
    if (!ok && !j.tmp.empty()) remove_with_sidecars(j.tmp);
    if (j.stream) {
        // a stream that went wrong (the client went away, a read or write
        // error; not the answers it gets - 404, 410, 413): one line, at most
        // one a minute (a client retrying in a loop), the rest counted
        if (code == 499 || code >= 500) {
            static int64_t logged_ms = -1000000;
            static int quiet = 0;
            const int64_t t = steady_ms();
            if (t - logged_ms >= 60000) {
                std::cerr << "Bearing history: a stream export ended (" << code << ") after " << j.rows << " rows: " << msg;
                if (quiet) std::cerr << " (and " << quiet << " more not logged since the last such line)";
                std::cerr << std::endl;
                logged_ms = t;
                quiet = 0;
            } else {
                quiet++;
            }
        }
        if (j.done) j.done(code, ok ? j.tmp : msg, j.rows, j.first_s, j.every, ok ? msg : std::string());   // (D2: at 200 msg is the note)
        return;
    }
    if (ok) {
        if (fs_replace(j.tmp, j.path) != 0) {
            remove_with_sidecars(j.tmp);
            set_exp(j, "error", "cannot rename the file");
            return;
        }
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            if (g_exp.id == j.id) g_exp.bytes = static_cast<int64_t>(std::filesystem::file_size(j.path, ec));
        }
        std::cout << "Bearing history: exported " << j.rows << " rows to " << j.path << std::endl;
        g_files_changed = true;
        set_exp(j, "done", msg);   // (round 8: "" - or what could not be read, D1)
    } else {
        std::cerr << "Bearing history: export " << (j.name.empty() ? "(stream)" : j.name) << ": " << msg << std::endl;
        set_exp(j, code == 499 ? "cancelled" : "error", msg);
    }
}

// A stream's temporary file - the page asks one at every step into the past - is made in memory where there is room: on
// the disk it cost the SD card about twice its size (the writer's WAL, then the file) and a sync each time. A folder of
// this process alone (0700) in /dev/shm; a big one, little memory, Windows and macOS: doa_recordings, as before
constexpr double SHM_MAX = 64e6;     // bytes: the most one of them may be
constexpr double SHM_SPARE = 128e6;  // bytes: the memory left to everything else
#ifdef __linux__
std::string g_shm_dir;   // (the export thread's only)
void shm_sweep() {       // (the folders of runs that ended without their end: a crash)
    std::error_code ec;
    std::vector<std::filesystem::path> old;
    const std::string pre = "kraken_doa_bhx_";
    for (std::filesystem::directory_iterator it("/dev/shm", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = it->path().filename().string();
        struct stat st {};
        if (n.rfind(pre, 0) != 0 || ::lstat(it->path().c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) continue;
        const long pid = std::strtol(n.c_str() + pre.size(), nullptr, 10);
        if (pid > 0 && (pid == static_cast<long>(::getpid()) || (::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH))) old.push_back(it->path());
    }
    for (const auto& f : old) std::filesystem::remove_all(f, ec);
}
void shm_end() {
    std::error_code ec;
    if (!g_shm_dir.empty()) std::filesystem::remove_all(g_shm_dir, ec);
    g_shm_dir.clear();
}
int64_t mem_available() {
    std::ifstream f("/proc/meminfo");
    std::string k, u;
    int64_t kb = 0;
    while (f >> k >> kb && std::getline(f, u))
        if (k == "MemAvailable:") return kb * 1024;
    return 0;
}
// the job's file in memory: true = j.tmp is there
bool stream_in_memory(Job& j, double need) {
    if (!j.stream || need > SHM_MAX || static_cast<double>(mem_available()) < 2 * need + SHM_SPARE) return false;
    std::error_code ec;
    const auto sp = std::filesystem::space("/dev/shm", ec);
    if (ec || static_cast<double>(sp.available) < 2 * need + 4e6) return false;
    if (g_shm_dir.empty() || !std::filesystem::is_directory(g_shm_dir, ec)) {
        std::string d = "/dev/shm/kraken_doa_bhx_" + std::to_string(::getpid()) + "_XXXXXX";
        if (!::mkdtemp(d.data())) return false;
        g_shm_dir = d;
    }
    j.tmp = g_shm_dir + "/" + std::filesystem::path(j.tmp).filename().string();
    return true;
}
#else
void shm_sweep() {}
void shm_end() {}
bool stream_in_memory(Job&, double) { return false; }
#endif

// the streams' temporary files but keep's: left over by an earlier run, or
// sent already on Windows (it can't remove a file being sent; POSIX removes
// each once its download has it open)
void sweep_streams(const std::string& keep, bool all) {
    std::error_code ec;
    std::vector<std::filesystem::path> old;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (std::filesystem::directory_iterator it(doa_recordings_dir(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = it->path().filename().string();
        if (n.rfind("bhx-", 0) != 0 || n.size() < 8 || n.compare(n.size() - 4, 4, ".tmp") != 0 || it->path().string() == keep) continue;
        // (a finished one younger than this may not be open for its download yet)
        std::error_code tec;
        const auto mt = std::filesystem::last_write_time(it->path(), tec);
        if (all || (!tec && now - mt > std::chrono::minutes(10))) old.push_back(it->path());
    }
    for (const auto& f : old) std::filesystem::remove(f, ec);
}

void thin_rows(Job& j, std::vector<DoaRecord>* rows, bool last);

// (an ID's heat map, 2026-12-20; the doc's "An ID's heat map") one second of an ID as a DATA POINT (PT_*: the page's
// replay feeds its heat map with it as it is, no gate): its lobe - or, a second without one (a recording from before
// the lobes per ID), its point as a lobe - blurred by the bearing sigma of its second's heading (the store's rule, sig:
// hypot(2, a static location / a typed heading 1 | a compass 4 | a GPS course 1.5 + 8 / 2 m/s - an ID's second keeps
// no speed: the slowest usable)), written as the recorder writes a point's row (rdf::lobe_to_row at its heading). On
// the map (PT_MAP) with a position, a heading from north and one good enough for the heat map (FL_HDG_OK) then; a
// second without a heading: the array frame, no frame in its lobe (as a point without a usable heading)
void id_record(const Worker::IdRow& x, double freq_hz, const std::string& ant, const std::string& sidv, DoaRecord* r) {
    const bids::Hd& h = x.h;
    const bool north = (h.flags & bids::FL_NORTH) && h.hdg != bids::NONE_H;
    const bool pos = (h.flags & bids::FL_POS) && h.has_pos;
    const bool stat = (h.flags & bids::FL_STATIC) != 0, compass = !stat && (h.flags & bids::FL_COMPASS);
    const bool typed = !stat && !compass && (h.hb & arch::HB_FIX) && h.hf == h.hdg;
    const uint32_t kind = !north ? 0 : stat ? PT_KIND_STATIC : typed ? PT_KIND_TYPED : compass ? PT_KIND_COMPASS : PT_KIND_GPS;
    const double hs = stat || typed ? 1.0 : compass ? 4.0 : 1.5 + 8.0 / rdfmap::MIN_SPEED_MPS;
    double H = north ? rdf::row_round(h.hdg / 100.0, rdf::ROW_HDG_INV) : 0.0;
    if (H >= 360) H -= 360;
    // the lobe as recorded (bin k = k deg from north; without a heading the array frame, k = 360 - the DoA angle)
    std::array<float, BINS> L{};
    const bool own = x.lobe.size() == static_cast<size_t>(BINS);
    if (own) {
        for (int k = 0; k < BINS; k++) L[k] = x.lobe[k] / 255.0f;
    } else {
        const double b = wrap360(x.p.brg / 10.0);
        const int k0 = static_cast<int>(b) % BINS;
        const float f = static_cast<float>(b - std::floor(b));
        L[k0] = 1.0f - f;
        L[(k0 + 1) % BINS] += f;
    }
    // north_lobe at heading 0 over spec[a] = L[360 - a]: its bin k is L[k] - only blurred and normalised
    std::array<float, BINS> spec;
    for (int a = 0; a < BINS; a++) spec[a] = L[(BINS - a) % BINS];
    rdf::Lobe p;
    const bool lobe = rdf::north_lobe(spec.data(), BINS, 1.0, 0.0, std::hypot(BASE_SIGMA_DEG, hs), &p);
    std::vector<double> db(BINS, 0.0);
    if (lobe) rdf::lobe_to_row(p, H, db.data());
    int m = 0;
    for (int d = 1; d < BINS; d++)
        if (db[d] > db[m]) m = d;
    const double pa = db[(m + BINS - 1) % BINS], pb = db[m], pc = db[(m + 1) % BINS], den = pa - 2 * pb + pc;
    const double pk = wrap360(m + (den < 0 ? std::clamp(0.5 * (pa - pc) / den, -0.5, 0.5) : 0.0));
    float brg = static_cast<float>(360.0 - pk);
    if (brg >= 360.0f) brg -= 360.0f;
    if (brg < 0.0f) brg = 0.0f;
    r->timestamp_ms = r->source_stamp_ms = x.t * 1000 + 500;
    r->decimator_id = 0;
    r->app_bearing = brg;
    r->confidence = rdf::row_round(x.p.conf / 255.0, rdf::ROW_CONF_INV);
    r->power_db = 0;
    r->legacy_power_db = -100.0;
    r->freq_hz = static_cast<uint64_t>(std::llround(freq_hz));
    r->antenna = ant;
    r->station_id_csv = sidv;
    r->lat = pos ? rdf::row_round(h.lat / 1e7, rdf::ROW_POS_INV) : 0.0;
    r->lon = pos ? rdf::row_round(h.lon / 1e7, rdf::ROW_POS_INV) : 0.0;
    const bool cmp = kind == PT_KIND_COMPASS;
    r->gps_heading = north && !cmp ? H : 0.0;
    r->compass_heading = north && cmp ? H : 0.0;
    r->heading_sensor = cmp ? "Compass" : "GPS";
    r->spectrum = std::move(db);
    const uint32_t nl = north && lobe ? static_cast<uint32_t>(std::clamp(x.p.n, 1, static_cast<int>(PT_COUNT_MAX))) : 0;
    const uint32_t na = static_cast<uint32_t>(std::clamp(x.p.n, 1, static_cast<int>(PT_COUNT_MAX)));
    const bool map = pos && north && lobe && (h.flags & bids::FL_HDG_OK);
    r->row_flags = PT_POINT | (cmp ? PT_COMPASS : 0) | (map ? PT_MAP : 0) | (kind << PT_KIND_SHIFT) | PT_TIME | (nl << PT_FRAMES_SHIFT) |
                   (na << PT_ALL_SHIFT);
}

// (an ID's heat map) a step of a stream of an ID (Span::idh): the worker reads its rows (id_heat_rows - asked once; the
// job waits for the answer, the thread goes on with the sessions), then they are written EXPORT_CHUNK a step. Every
// row has one frequency - the one of most of them (the page's replay draws one signal's heat map; an X handle's ID
// is one transmitter on every frequency)
bool id_job_step(Job* j, const std::function<bool(int, const std::string&)>& done) {
    if (!j->started) {
        j->started = true;
        std::vector<std::pair<int64_t, int64_t>> sv;
        for (auto [a, b] : j->sp.spans) {
            a = std::max(a, j->sp.t0_ms);
            b = std::min(b, j->sp.t1_ms);
            if (b > a) sv.push_back({a, b});
        }
        std::sort(sv.begin(), sv.end());
        {
            std::vector<std::pair<int64_t, int64_t>> m;
            for (const auto& x : sv) {
                if (!m.empty() && x.first <= m.back().second) m.back().second = std::max(m.back().second, x.second);
                else m.push_back(x);
            }
            sv.swap(m);
        }
        if (!j->sp.spans.empty() && sv.empty()) return done(404, "no DoA rows in this span");
        // (its seconds: the middle of the second in [t0, t1))
        const int64_t s0 = floor_div(j->sp.t0_ms - 500 + 999, 1000), s1 = floor_div(j->sp.t1_ms - 500 + 999, 1000);
        if (s1 - s0 > ID_SPAN_MAX_S) return done(413, "an ID's history: at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days at a time");
        if (s1 <= s0) return done(404, "no DoA rows in this span");
        auto a = std::make_shared<Job::IdAns>();
        j->ida = a;
        j->sid = station_info.resolve().id;
        for (char& c : j->sid)
            if (c == ',' || c == '\n' || c == '\r') c = ' ';
        j->ant = "UCA";
        for (const auto& d : decimator_manager.getAllDecimators())
            if (d && d->music_processor) {
                const ArrayTopology tp = d->music_processor->getArrayTopology();
                j->ant = tp == ArrayTopology::UCA ? "UCA" : tp == ArrayTopology::ULA ? "ULA" : "Custom";
                break;
            }
        const std::string h = j->sp.idh;
        const int64_t mx = j->sp.max_rows > 0 ? j->sp.max_rows : (j->sp.whole ? 0 : STREAM_MAX_ROWS);
        post([a, h, s0, s1, sv, mx] {
            if (!g_worker) {
                a->err = "the bearing history is not running";
            } else if (g_worker->id_heat_rows_h(h, s0, s1, sv, mx, STREAM_MAX_READ, &a->rows, &a->every, &a->cut, &a->over, &a->ok, &a->err)) {
                for (const auto& r : a->rows)
                    if (!a->freq.count(r.track)) a->freq[r.track] = g_worker->track_mhz(r.track) * 1e6;
            }
            {
                std::lock_guard<std::mutex> lk(e_mu);
                a->ready = true;
                g_e_kick = true;
            }
            e_cv.notify_all();
        });
        set_exp(*j, "running", "");
        return true;
    }
    Job::IdAns& a = *j->ida;
    if (!a.ready.load()) return false;   // (the worker's answer: e_cv)
    if (j->idpos == 0 && !j->w.is_open()) {
        if (!a.err.empty()) return done(a.err.rfind("not an ID", 0) == 0 ? 404 : 503, a.err);
        if (a.over) return done(413, "more than " + std::to_string(STREAM_MAX_READ) + " points of this ID - choose a shorter span");
        if (a.rows.empty()) return done(a.ok ? 404 : 500, a.ok ? "no DoA rows in this span" : "read error: some of the ID's points could not be read - try again");
        j->every = a.every;
        j->total = static_cast<int64_t>(a.rows.size());
        // the frequency of most of its rows
        std::map<int64_t, int64_t> cnt;
        for (const auto& r : a.rows) cnt[r.track]++;
        int64_t best = 0, bn = -1;
        for (const auto& [tr, c] : cnt)
            if (c > bn) { bn = c; best = tr; }
        j->first_s = 0;
        j->idfreq = a.freq.count(best) ? a.freq[best] : 0.0;
        std::error_code ec;
        const auto sp = std::filesystem::space(doa_recordings_dir(), ec);
        const double need = static_cast<double>(a.rows.size()) * (j->sp.fmt == DoaFormat::CSV ? CSV_ROW_BYTES : SQL_ROW_BYTES);
        if (!stream_in_memory(*j, need) && !ec && need + FREE_RESERVE > static_cast<double>(sp.available))
            return done(507, "not enough disk space: " + std::to_string(static_cast<int64_t>(need / 1e6)) + " MB needed");
        std::string err;
        sweep_streams(j->tmp, false);
        remove_with_sidecars(j->tmp);
        if (!j->w.open(j->sp.fmt, j->tmp, &err)) return done(500, err);
    }
    std::vector<DoaRecord> rows;
    const size_t end = std::min(a.rows.size(), j->idpos + static_cast<size_t>(std::max(1, EXPORT_CHUNK)));
    rows.resize(end - j->idpos);
    for (size_t i = j->idpos; i < end; i++) id_record(a.rows[i], j->idfreq, j->ant, j->sid, &rows[i - j->idpos]);
    j->idpos = end;
    if (!rows.empty()) {
        if (!j->first_s) j->first_s = rows.front().source_stamp_ms / 1000;
        std::string err;
        if (!j->w.write(rows, &err)) return done(500, err.empty() ? "write error" : err);
        j->rows += static_cast<int64_t>(rows.size());
    }
    if (j->idpos >= a.rows.size()) {
        std::vector<Worker::IdRow>().swap(a.rows);
        return done(200, a.cut ? "the receiver's read limit: the newest part of this ID's span only" : !a.ok ? "some of this ID's points could not be read" : "");
    }
    set_exp(*j, "running", "");
    return true;
}

// one step of the front job: true = more to do
bool job_step() {
    Job* j = nullptr;
    {
        std::lock_guard<std::mutex> lk(e_mu);
        // a page waiting for a replay goes before a long file export
        for (auto& p : e_jobs)
            if (p->stream) { j = p.get(); break; }
        if (!j && !e_jobs.empty()) j = e_jobs.front().get();
    }
    if (!j) return false;
    auto done = [&](int code, const std::string& msg) {
        finish_job(*j, code, msg);
        std::lock_guard<std::mutex> lk(e_mu);
        for (auto it = e_jobs.begin(); it != e_jobs.end(); ++it)
            if (it->get() == j) { e_jobs.erase(it); break; }
        return !e_jobs.empty();
    };
    if (!j->stream && g_exp_cancel.exchange(false)) return done(499, "cancelled");
    if (j->gone && j->gone->load()) return done(499, "the client went away");   // (waiting or halfway: its place is free)
    if (g_exp_stop.load()) return done(503, "the receiver is stopping");
    if (!g_rd.open()) return done(503, "the bearing history is not open");
    if (!j->sp.idh.empty()) return id_job_step(j, done);   // (an ID's heat map: its own rows)
    int64_t since_s, trimmed_s;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        since_s = SH().recs_since_s;
        trimmed_s = std::min(SH().trimmed_s, now_ms() / 1000);   // (the clock went back since the last check)
    }
    // the seconds of the old format: s * 1000 + 500 in [t0, t1), before recs_since
    const int64_t s_lo = floor_div(j->sp.t0_ms - 500 + 999, 1000);
    const int64_t s_hi = std::min(floor_div(j->sp.t1_ms - 500 + 999, 1000), since_s);
    if (!j->started) {
        j->started = true;
        const bool store = j->sp.arch.empty();
        // the store's state as the rows are counted and the blocks listed (each page of the
        // store reads it again: rows a rotation moves meanwhile come from their archive -
        // Merge::adopt - and a segment the store still holds is never read twice)
        Seen seen;
        if (sqlite3_exec(g_rd.db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) return done(500, store_read_fail());
        seen = seen_of(g_rd.db);
        sqlite3_exec(g_rd.db, "COMMIT", nullptr, nullptr, nullptr);
        if (seen.store.empty()) return done(500, store_read_fail("the store's state could not be read"));
        // where the rows are: the store and this store's archives (a fresh listing), or one archive (arch=)
        std::vector<arch::FileInfo> files;
        if (store) {
            // (a file of this store not readable now whose span the export's touches: it fails, naming it;
            // junk in the folder - never readable - touches no span)
            bool complete = true;
            std::vector<arch::FileInfo> miss;
            const rot::State pst = state_of(seen);
            files = rot::store_files(seen.store, &miss, &complete, nullptr, &pst);
            if (!complete) return done(500, "the archive folder could not be listed - try again");
            for (const auto& m : miss)
                if (!(m.t1 * 1000 + 999 < j->sp.t0_ms || m.t0 * 1000 > j->sp.t1_ms - 1)) return done(500, "read error: " + bad_text(m));
            // (only the files the span touches are read - one outside it that fails now fails nothing; rows that
            // leave the store meanwhile come with the store's state: the listing then is read again - adopt)
            std::vector<arch::FileInfo> in;
            for (auto& f : files)
                if (export_touches(f, j->sp)) in.push_back(std::move(f));
            files.swap(in);
        } else if (std::string dd, ds; parse_day_ref(j->sp.arch, &dd, &ds)) {
            // a day of one store: every part, read together (rows once, in recording order)
            int code = 0;
            std::string e;
            if (!day_files_now(dd, ds, &files, &code, &e)) return done(code, e);
        } else {
            for (auto& f : arch::list_files())
                if (f.name == j->sp.arch) files.push_back(f);
            if (files.empty() || !files[0].ok) {
                const bool bad = !files.empty();
                return done(bad ? 500 : 404, bad ? "read error: " + bad_text(files[0]) : "no such archive: " + j->sp.arch);
            }
        }
        for (const auto& f : files) j->add_file(f, seen);
        // the timeframes (spans=): clipped to [t0, t1), sorted, joined; the seconds'
        // (phase 0: a second's row is at s * 1000 + 500)
        for (auto [a, b] : j->sp.spans) {
            a = std::max(a, j->sp.t0_ms);
            b = std::min(b, j->sp.t1_ms);
            if (b > a) j->spans_ms.push_back({a, b});
        }
        std::sort(j->spans_ms.begin(), j->spans_ms.end());
        {
            std::vector<std::pair<int64_t, int64_t>> m;
            for (const auto& x : j->spans_ms) {
                if (!m.empty() && x.first <= m.back().second) m.back().second = std::max(m.back().second, x.second);
                else m.push_back(x);
            }
            j->spans_ms.swap(m);
        }
        for (const auto& [a, b] : j->spans_ms) j->spans_s.push_back({floor_div(a - 500 + 999, 1000), floor_div(b - 500 + 999, 1000)});
        const bool spans = !j->sp.spans.empty();
        if (spans && j->spans_ms.empty()) return done(404, "no DoA rows in this span");
        // the rows there, counted (the archives' blocks wholly inside a timeframe by
        // their row count, the others read)
        auto inside = [&](const std::vector<std::pair<int64_t, int64_t>>& sv, int64_t lo, int64_t hi, int64_t a, int64_t b) {
            if (!spans) return a >= lo && b <= hi;
            for (const auto& [x, y] : sv)
                if (a >= x && b < y) return true;
            return false;
        };
        auto in_sp = [&](const std::vector<std::pair<int64_t, int64_t>>& sv, int64_t t) {
            if (!spans) return true;
            for (const auto& [x, y] : sv)
                if (t >= x && t < y) return true;
            return false;
        };
        int64_t n0 = 0, n = 0;
        bool rerr = false;
        std::string rwhy;   // (the first: which file, why)
        auto live_count = [&](const char* sql, int64_t lo, int64_t hi, const std::vector<std::pair<int64_t, int64_t>>& sv) {
            if (!store) return int64_t{0};
            int64_t c = 0;
            if (!spans) {
                c = g_rd.scalar(sql, {lo, hi, j->sp.track, seen.rebuild_k});
            } else {
                for (const auto& [a, b] : sv) {
                    const int64_t v = g_rd.scalar(sql, {std::max(a, lo), std::min(b, hi), j->sp.track, seen.rebuild_k});
                    if (v < 0) return int64_t{-1};
                    c += v;
                }
            }
            return c;
        };
        auto arch_count = [&](int tbl, int64_t lo, int64_t hi, const std::vector<std::pair<int64_t, int64_t>>& sv) {
            int64_t c = 0;
            for (size_t i = 0; i < files.size(); i++) {
                const int64_t k = tbl == arch::T_RECS ? 1000 : 1;
                if (store && (files[i].t1 * k + (k - 1) < lo || files[i].t0 * k > hi - 1)) continue;
                arch::File af;
                std::string oe;
                if (!af.open(arch::dir_path() + "/" + files[i].name, true, &oe)) {
                    if (rwhy.empty()) rwhy = read_fail(files[i].name, af.last_rc(), oe);
                    rerr = true;
                    continue;
                }
                af.set_skip(files[i].skip);
                std::vector<arch::File::Block> bl;
                if (!af.blocks(tbl, j->sp.track, lo, hi - 1, &bl)) {
                    if (rwhy.empty()) rwhy = read_fail(files[i].name, af.last_rc(), rc_why(af, ""));
                    rerr = true;
                }
                for (const auto& b : bl) {
                    if (!seen.ok(files[i], b)) continue;   // (the store still holds them)
                    if (tbl == arch::T_RECS && inside(sv, lo, hi, b.t0, b.t1) && j->sp.lane < 0) {
                        c += b.n;
                        continue;
                    }
                    if (tbl == arch::T_SECS && !j->rebuildable(i, b.leg, b.k1)) continue;
                    std::string d;
                    if (!af.block_data(b.id, &d)) {
                        if (rwhy.empty()) rwhy = read_fail(files[i].name, af.last_rc(), af.last_rc() ? rc_why(af, "") : "");
                        rerr = true;
                        continue;
                    }
                    if (tbl == arch::T_RECS) {
                        std::vector<arch::RecRow> v;
                        if (!arch::decode_recs(d.data(), d.size(), b.track, &v)) {
                            read_fail_block(files[i].name, b.id);   // (D1: counted - the count leaves it out, as the export will)
                            continue;
                        }
                        for (const auto& r : v) c += r.t >= lo && r.t < hi && in_sp(sv, r.t) && (j->sp.lane < 0 || r.vfo == j->sp.lane);
                    } else {
                        std::vector<arch::SecRow> v;
                        if (!arch::decode_secs(d.data(), d.size(), b.track, &v)) {
                            read_fail_block(files[i].name, b.id);   // (D1: counted - the count leaves it out, as the export will)
                            continue;
                        }
                        for (const auto& r : v) c += r.nf > 0 && r.t >= lo && r.t < hi && r.t < j->fsince[i] && in_sp(sv, r.t);
                    }
                }
            }
            return c;
        };
        // the seconds of a history from before the DoA rows existed (format 1): rebuilt,
        // ONLY these - before recs_since, rows from before format 3 (legacy) or of its
        // first chunk (rebuild_k), with no DoA row in their second
        // (a lane's export - L<vfo>: only the legacy rows, which name their decimator; the rows rebuilt from seconds
        // name none - the seconds of a time before the DoA rows were kept, before any lane - and are not counted or read)
        const int64_t s_hi2 = std::min(s_hi, seen.recs_since);
        if (s_hi2 > s_lo && j->sp.lane < 0) {
            const int64_t a = live_count("SELECT COUNT(*) FROM secs WHERE t >= ?1 AND t < ?2 AND nf > 0 AND (?3 < 0 OR track = ?3) AND (k IS NULL OR k <= ?4)"
                                         " AND NOT EXISTS (SELECT 1 FROM recs r WHERE r.t >= secs.t * 1000 AND r.t < secs.t * 1000 + 1000 AND r.track = secs.track)",
                                         s_lo, s_hi2, j->spans_s);
            if (a < 0) return done(500, store_read_fail());
            n0 = a + arch_count(arch::T_SECS, s_lo, s_hi2, j->spans_s);
        }
        const std::string lane_sql = "SELECT COUNT(*) FROM recs WHERE t >= ?1 AND t < ?2 AND ?3 = ?3 AND ?4 = ?4 AND vfo = " + std::to_string(j->sp.lane);
        n = live_count(j->sp.lane >= 0 ? lane_sql.c_str() : "SELECT COUNT(*) FROM recs WHERE t >= ?1 AND t < ?2 AND (?3 < 0 OR track = ?3) AND ?4 = ?4", j->sp.t0_ms,
                       j->sp.t1_ms, j->spans_ms);
        if (n < 0) return done(500, store_read_fail());
        n += arch_count(arch::T_RECS, j->sp.t0_ms, j->sp.t1_ms, j->spans_ms);
        if (rerr) return done(500, "read error: " + rwhy);
        n += n0;
        j->total = n;
        if (!n) {
            if (store && trimmed_s && j->sp.t1_ms <= trimmed_s * 1000)
                return done(410, "no longer stored: the size limits deleted everything before " + utc_text(trimmed_s));
            return done(404, "no DoA rows in this span");
        }
        if (j->stream && j->sp.max_rows > 0 && n > STREAM_MAX_READ)
            return done(413, std::to_string(n) + " rows: more than " + std::to_string(STREAM_MAX_READ) +
                             " - choose a shorter span");
        // a replay that asked for at most max_rows: one row of each k (thin_rows)
        if (j->stream && j->sp.max_rows > 0 && n > j->sp.max_rows) {
            // the gap that closes a group: what a group spans when the rows come at the
            // span's mean spacing (every x that - data points come by distance or by
            // time, an older recording's at its row interval), at least THIN_GAP_MIN_MS
            const int64_t mean_ms = std::max<int64_t>(1, (j->sp.t1_ms - j->sp.t0_ms) / std::max<int64_t>(1, n));
            j->every = (n + j->sp.max_rows - 1) / j->sp.max_rows;
            n = (n + j->every - 1) / j->every;
            j->total = n;
            j->gap_ms = std::max<int64_t>(THIN_GAP_MIN_MS, j->every * mean_ms);
            j->gap_left = j->sp.max_rows / 10;
        }
        if (j->stream && !j->sp.whole && n > STREAM_MAX_ROWS)
            return done(413, std::to_string(n) + " rows: more than " + std::to_string(STREAM_MAX_ROWS) + " - choose a shorter span or one VFO");
        std::error_code ec;
        const auto sp = std::filesystem::space(doa_recordings_dir(), ec);
        const double need = n * (j->sp.fmt == DoaFormat::CSV ? CSV_ROW_BYTES : SQL_ROW_BYTES);
        if (!stream_in_memory(*j, need) && !ec && need + FREE_RESERVE > static_cast<double>(sp.available))
            return done(507, "not enough disk space: " + std::to_string(static_cast<int64_t>(need / 1e6)) + " MB needed");
        std::string err;
        if (j->stream) sweep_streams(j->tmp, false);
        // a temp file left by an export that was cut off (a crash, power loss):
        // never written onto (the writer adds to an existing file)
        remove_with_sidecars(j->tmp);
        if (!j->w.open(j->sp.fmt, j->tmp, &err)) return done(500, err);
        // the merges: phase 0 the old format's seconds (rebuilt), phase 1 the rows. The
        // blocks of the segments that left the store by `seen` (each page of the store
        // reads the state again: a segment that leaves meanwhile is added - adopt)
        auto blocks_of = [jj = j](int tbl, int64_t lo, int64_t hi, const Seen& from, const Seen* to, int64_t at, int64_t atr, auto* m) {
            std::vector<typename std::remove_pointer_t<decltype(m)>::B> bs;
            for (size_t i = 0; i < jj->finfo.size(); i++) {
                // a file that can't be read now, or was deleted meanwhile (another of that name
                // since): the export fails - its rows are not "none"
                arch::File af;
                std::vector<arch::File::Block> bl;
                std::string oe;
                if (!af.open(arch::dir_path() + "/" + jj->files[i], true, &oe)) {
                    m->err = true;
                    m->errmsg = read_fail(jj->files[i], af.last_rc(), oe);
                    return;
                }
                af.set_skip(jj->finfo[i].skip);   // (round 8, K4)
                if (std::atoll(af.meta("seq").c_str()) != jj->fseq[i] || !af.blocks(tbl, jj->sp.track, lo, hi, &bl)) {
                    m->err = true;
                    m->errmsg = read_fail(jj->files[i], af.last_rc(), af.last_rc() ? rc_why(af, "") : "");
                    return;
                }
                for (const auto& b : bl) {
                    const bool now = to ? to->ok(jj->finfo[i], b) : from.ok(jj->finfo[i], b);
                    if (!now || (to && from.ok(jj->finfo[i], b))) continue;
                    typename std::remove_pointer_t<decltype(m)>::B x{static_cast<int>(i), b.id, b.t0, b.track};
                    x.seg = b.seg;
                    x.k1 = b.k1;
                    x.leg = b.leg;
                    x.at = at;
                    x.atr = atr;
                    bs.push_back(x);
                }
            }
            m->add(std::move(bs));
        };
        j->ms = std::make_unique<Merge<arch::SecRow>>();
        j->ms->lo = s_lo;
        j->ms->hi = s_hi2 - 1;
        j->ms->spans = spans ? &j->spans_s : nullptr;
        j->ms->ct = s_lo - 1;
        j->ms->ctr = INT64_MAX;
        j->ms->files = &j->files;
        j->ms->fseq = &j->fseq;
        j->ms->seen = seen;
        if (store) j->ms->live = [jj = j, hi = s_hi2 - 1](int64_t* ct, int64_t* ctr, std::vector<arch::SecRow>* out, Seen* s) { return g_rd.secs_page(jj->sp.track, hi, ct, ctr, out, s); };
        j->ms->decode = [jj = j](const Merge<arch::SecRow>::B& b, const std::string& d, std::vector<arch::SecRow>* out) {
            if (!arch::decode_secs(d.data(), d.size(), b.track, out)) return false;
            const size_t i = static_cast<size_t>(b.src);
            // only seconds of a format-1 history, none with a DoA row (those are in the same segment: a unit moves a
            // second's rows of every table together)
            std::set<int64_t> with_rec;
            if (jj->rebuildable(i, b.leg, b.k1) && !out->empty()) {
                arch::File af;
                if (!af.open(arch::dir_path() + "/" + jj->files[i], true, nullptr)) return false;
                std::vector<arch::File::Block> rb;
                if (!af.blocks(arch::T_RECS, b.track, out->front().t * 1000, out->back().t * 1000 + 999, &rb)) return false;
                std::string rd;
                std::vector<arch::RecRow> rr;
                for (const auto& x : rb) {
                    if (x.seg != b.seg) continue;
                    rr.clear();
                    if (!af.block_data(x.id, &rd) || !arch::decode_recs(rd.data(), rd.size(), x.track, &rr)) return false;
                    for (const auto& r : rr) with_rec.insert(floor_div(r.t, 1000));
                }
            }
            const bool rb = jj->rebuildable(i, b.leg, b.k1);
            out->erase(std::remove_if(out->begin(), out->end(),
                                      [&](const arch::SecRow& x) {
                                          return !rb || x.nf <= 0 || x.lobe.size() != static_cast<size_t>(BINS) || x.t >= jj->fsince[i] || with_rec.count(x.t);
                                      }),
                       out->end());
            return true;
        };
        if (s_hi2 > s_lo) blocks_of(arch::T_SECS, s_lo, s_hi2 - 1, seen, nullptr, INT64_MIN, INT64_MIN, j->ms.get());
        if (j->ms->err) return done(500, "read error: " + j->ms->errmsg);
        j->mr = std::make_unique<Merge<arch::RecRow>>();
        j->mr->lo = j->sp.t0_ms;
        j->mr->hi = j->sp.t1_ms - 1;
        j->mr->spans = spans ? &j->spans_ms : nullptr;
        j->mr->ct = j->sp.t0_ms - 1;
        j->mr->ctr = INT64_MAX;
        j->mr->files = &j->files;
        j->mr->fseq = &j->fseq;
        j->mr->seen = seen;
        if (store) j->mr->live = [jj = j](int64_t* ct, int64_t* ctr, std::vector<arch::RecRow>* out, Seen* s) { return g_rd.recs_page(jj->sp.track, jj->sp.t1_ms - 1, ct, ctr, out, s); };
        j->mr->decode = [](const Merge<arch::RecRow>::B& b, const std::string& d, std::vector<arch::RecRow>* out) { return arch::decode_recs(d.data(), d.size(), b.track, out); };
        blocks_of(arch::T_RECS, j->sp.t0_ms, j->sp.t1_ms - 1, seen, nullptr, INT64_MIN, INT64_MIN, j->mr.get());
        if (j->mr->err) return done(500, "read error: " + j->mr->errmsg);
        if (store) {
            // a rotation step during the export: the segments that left the store since the
            // last page - from their archive (a new file of this store joins the list)
            auto refresh = [jj = j](const Seen& s, std::string* why) {
                bool complete = true;
                std::vector<arch::FileInfo> miss;
                const rot::State pst = state_of(s);
                // (round 9: the files it has take the new plan too - a segment skipped at the start, the store holding its
                // rows then, is read from the file the plan picks now that the rows left; a file no longer in the plan
                // gives nothing more. Before, only new files were added: rows that left the store into a segment the
                // job's files held were read from none of them - an export of 200 without them)
                std::vector<bool> planned(jj->files.size(), false);
                for (const auto& f : rot::store_files(s.store, &miss, &complete, nullptr, &pst)) {
                    bool had = false;
                    for (size_t i = 0; i < jj->files.size(); i++)
                        if (jj->files[i] == f.name && jj->fseq[i] == f.seq) {
                            jj->finfo[i].skip = f.skip;
                            planned[i] = true;
                            had = true;
                        }
                    if (!had && export_touches(f, jj->sp)) jj->add_file(f, s);
                }
                if (complete)
                    for (size_t i = 0; i < planned.size(); i++)
                        if (!planned[i])
                            for (const auto& g : jj->finfo[i].segs) jj->finfo[i].skip.insert(g.seg);
                if (!complete) *why = "the archive folder could not be listed - try again";
                for (const auto& m : miss)
                    if (why->empty() && !(m.t1 * 1000 + 999 < jj->sp.t0_ms || m.t0 * 1000 > jj->sp.t1_ms - 1)) *why = bad_text(m);
                return why->empty();
            };
            j->ms->adopt = [jj = j, blocks_of, refresh, s_lo, s_hi2](const Seen& from, const Seen& to, int64_t ct, int64_t ctr) {
                std::string why;
                if (!refresh(to, &why)) {
                    jj->ms->err = true;
                    jj->ms->errmsg = why;
                    return;
                }
                if (s_hi2 > s_lo) blocks_of(arch::T_SECS, s_lo, s_hi2 - 1, from, &to, ct, ctr, jj->ms.get());
            };
            j->mr->adopt = [jj = j, blocks_of, refresh](const Seen& from, const Seen& to, int64_t ct, int64_t ctr) {
                std::string why;
                if (!refresh(to, &why)) {
                    jj->mr->err = true;
                    jj->mr->errmsg = why;
                    return;
                }
                blocks_of(arch::T_RECS, jj->sp.t0_ms, jj->sp.t1_ms - 1, from, &to, ct, ctr, jj->mr.get());
            };
        }
        j->phase = s_hi2 > s_lo ? 0 : 1;
        // what the rebuilt old rows name (not stored then): the array and station as now
        j->ant = "UCA";
        for (const auto& d : decimator_manager.getAllDecimators())
            if (d && d->music_processor) {
                const ArrayTopology tp = d->music_processor->getArrayTopology();
                j->ant = tp == ArrayTopology::UCA ? "UCA" : tp == ArrayTopology::ULA ? "ULA" : "Custom";
                break;
            }
        j->sid = station_info.resolve().id;
        for (char& c : j->sid)
            if (c == ',' || c == '\n' || c == '\r') c = ' ';
        set_exp(*j, "running", "");
        return true;
    }
    std::vector<DoaRecord> rows;
    rows.reserve(EXPORT_CHUNK);
    bool end = false;
    // a row's station ID / frequency: an archive keeps its own (another store's ids mean other things)
    auto sid_of = [&](int src, int64_t id) {
        if (src >= 0 && static_cast<size_t>(src) < j->fstrs.size()) {
            auto it = j->fstrs[static_cast<size_t>(src)].find(id);
            if (it != j->fstrs[static_cast<size_t>(src)].end()) return it->second;
        }
        return g_rd.sid(id);
    };
    auto freq_of = [&](int src, int64_t track) {
        if (src >= 0 && static_cast<size_t>(src) < j->ftracks.size()) {
            auto it = j->ftracks[static_cast<size_t>(src)].find(track);
            if (it != j->ftracks[static_cast<size_t>(src)].end()) return static_cast<double>(it->second.first);
        }
        return g_rd.freq(track);
    };
    // (lanes by decimator, L<vfo>: the legacy rows of that decimator - counted so (the total true); a step reads at
    // most LANE_READ x a chunk: the others' rows are passed over)
    const bool lane = j->sp.lane >= 0;
    const int LANE_READ = 8;
    if (lane && j->phase == 0) j->phase = 1;   // (no rows rebuilt from seconds: they name no decimator - counted none)
    if (j->phase == 0) {
        arch::SecRow x;
        bool more = true;
        int got = 0;
        while (static_cast<int>(rows.size()) < EXPORT_CHUNK && got < LANE_READ * EXPORT_CHUNK && (more = j->ms->next(&x))) {
            rows.emplace_back();
            g_rd.sec_record(x, freq_of(x.src, x.track), j->ant, j->sid, &rows.back());
        }
        if (j->ms->err) return done(500, j->ms->errmsg.empty() ? store_read_fail() : "read error: " + j->ms->errmsg);
        if (!more) j->phase = 1;
    } else {
        arch::RecRow x;
        bool more = true;
        int got = 0;
        while (static_cast<int>(rows.size()) < EXPORT_CHUNK && got < LANE_READ * EXPORT_CHUNK && (more = j->mr->next(&x))) {
            if (lane) {
                got++;
                if (x.vfo != j->sp.lane) continue;
            }
            rows.emplace_back();
            g_rd.to_record(x, sid_of(x.src, x.sid), &rows.back());
        }
        if (j->mr->err) return done(500, j->mr->errmsg.empty() ? store_read_fail() : "read error: " + j->mr->errmsg);
        end = !more;
    }
    if (j->every > 1) thin_rows(*j, &rows, end);
    if (!rows.empty()) {
        if (!j->first_s) j->first_s = rows.front().source_stamp_ms / 1000;
        std::string err;
        if (!j->w.write(rows, &err)) return done(500, err.empty() ? "write error" : err);
        j->rows += static_cast<int64_t>(rows.size());
    }
    if (end) {
        // (D1: blocks that did not decode were skipped - the file is done, the note says what is missing)
        const std::string part = j->ms && !j->ms->partial.empty() ? j->ms->partial : j->mr && !j->mr->partial.empty() ? j->mr->partial : std::string();
        return done(200, part);
    }
    set_exp(*j, "running", "");
    return true;
}

// the thinning of a stream (Job::every > 1): rows in, the rows to write now out
void thin_rows(Job& j, std::vector<DoaRecord>* rows, bool last) {
    for (auto& r : *rows) {
        // a track: the VFO and its frequency (5 kHz steps; the rebuilt rows of
        // the old format are all "VFO 0" with their track's frequency)
        const int64_t key = (static_cast<int64_t>(r.decimator_id) << 40) ^ static_cast<int64_t>(r.freq_hz / 5000);
        auto& g = j.thin[key];
        const int64_t t = r.source_stamp_ms;
        // a gap since the group's last row: the group ends there (its best row kept)
        if (g.n > 0 && t - g.tl > j.gap_ms && j.gap_left > 0) {
            j.gap_left--;
            j.held.push_back(std::move(g.best));
            g = Job::ThinGroup{};
        }
        if (g.n == 0 || r.confidence > g.best.confidence) {
            if (g.n == 0) g.t0 = t;
            g.best = std::move(r);
        }
        g.tl = std::max(g.tl, t);
        if (++g.n >= j.every) {
            j.held.push_back(std::move(g.best));
            g = Job::ThinGroup{};
        }
    }
    rows->clear();
    int64_t mark = INT64_MAX;   // no open group can give a row before this
    for (auto it = j.thin.begin(); it != j.thin.end();) {
        if (it->second.n == 0) { it = j.thin.erase(it); continue; }
        if (last) j.held.push_back(std::move(it->second.best));
        else mark = std::min(mark, it->second.t0);
        ++it;
    }
    if (last) j.thin.clear();
    std::stable_sort(j.held.begin(), j.held.end(),
                     [](const DoaRecord& a, const DoaRecord& b) { return a.source_stamp_ms < b.source_stamp_ms; });
    size_t k = 0;
    while (k < j.held.size() && (last || j.held[k].source_stamp_ms < mark)) k++;
    rows->assign(std::make_move_iterator(j.held.begin()), std::make_move_iterator(j.held.begin() + static_cast<std::ptrdiff_t>(k)));
    j.held.erase(j.held.begin(), j.held.begin() + static_cast<std::ptrdiff_t>(k));
}

// the sessions: the worker's rows into their files, in order; true = more to do
bool session_step() {
    std::vector<std::pair<uint64_t, DoaRecord>> in;
    std::deque<std::shared_ptr<Sess>> ss;
    // (read before the inbox: the worker hands rows over before it moves this,
    // so every row up to it is in the inbox taken below)
    const uint64_t dl = g_delivered.load();
    {
        std::lock_guard<std::mutex> lk(e_mu);
        in.swap(g_inbox);
        ss = g_sessions;
    }
    if (ss.empty()) return false;
    // the rows to their sessions (a row belongs to at most one: the ranges follow each other)
    {
        std::lock_guard<std::mutex> lk(e_mu);
        for (auto& [q, r] : in)
            for (auto& x : ss)
                if (q > x->start_seq && q <= x->stop_seq) {
                    if (x->pend.size() < HANDOFF_MAX) x->pend.push_back(std::move(r));
                    else x->dropped++;
                    break;
                }

    }
    bool more = false;
    for (size_t k = 0; k < ss.size(); k++) {
        Sess& x = *ss[k];
        if (k > 0) break;   // one at a time, in order: the next waits for this one's end
        std::vector<DoaRecord> rows;
        uint64_t stop;
        {
            std::lock_guard<std::mutex> lk(e_mu);
            if (!x.hold.load()) rows.swap(x.pend);
            stop = x.stop_seq;
        }
        std::string err;
        if (!x.opened && !x.failed && !x.hold.load()) {
            // the file is opened here, not on the uWS loop (LOG_START only queues)
            if (x.w.open(x.fmt, x.path, &err)) {
                x.opened = true;
            } else {
                std::lock_guard<std::mutex> lk(e_mu);
                x.failed = true;
                x.err = err;
                std::cerr << "DoaLogger: " << err << std::endl;
            }
            g_files_changed = true;
        }
        bool wrote = false, ok = true;
        if (x.opened && !rows.empty()) {
            // (the disk's reserve, as the stores': nothing more is added while there is less)
            std::error_code ec;
            const std::string dir = std::filesystem::path(x.path).parent_path().string();
            const auto sp = std::filesystem::space(dir.empty() ? "." : dir, ec);
            if (!ec && brec::test_free(static_cast<int64_t>(sp.available)) < FREE_RESERVE) {
                ok = false;
                err = "the disk is full: nothing is added - free some room";
            } else {
                ok = x.w.write(rows, &err);
                wrote = ok;
            }
        }
        const int64_t ts = steady_ms();
        bool synced = false, sync_ok = true;
        std::string serr;
        if (x.opened && (x.dirty || wrote) && ts - x.synced >= SYNC_MS) {
            sync_ok = x.w.sync(&serr);
            synced = true;
        }
        // complete: every row up to its stop is through the worker
        const bool end = x.failed || (stop != UINT64_MAX && dl >= stop);
        bool close_ok = true;
        std::string cerr2;
        if (end && x.opened) close_ok = x.w.close(&cerr2);
        const uint64_t b = x.opened || end ? x.w.bytes() : 0;
        {
            std::lock_guard<std::mutex> lk(e_mu);
            if (wrote) {
                x.entries += rows.size();
                x.dirty = true;
            }
            if (!ok) x.err = err.empty() ? "write error" : err;
            if (synced) {
                x.synced = ts;
                x.dirty = false;
                if (!sync_ok) x.err = serr;
                else x.syncs++;
            }
            if (!close_ok) x.err = cerr2;
            else if (end && x.opened) x.syncs++;
            if (x.opened || end) x.bytes = b;
            if (end) {
                g_sessions.pop_front();
                if (x.app) g_last_app = ss[k];
                else g_last_sess = ss[k];
                g_sess_any = !g_sessions.empty();
            }
        }
        if (end) {
            g_files_changed = true;
            std::cout << "DoaLogger: " << x.name << " finished (" << x.entries << " entries" << (x.dropped ? ", " + std::to_string(x.dropped) + " rows dropped" : std::string())
                      << (x.err.empty() ? "" : ", " + x.err) << ")" << std::endl;
            sess_cv.notify_all();
            more = true;   // (the next one)
        }
        if (!ok && (!x.said || ts - x.said >= 60000)) {
            x.said = ts;
            std::cerr << "DoaLogger: " << x.name << ": " << err << std::endl;
        }
    }
    return more;
}

void export_main() {
    sweep_streams("", true);
    shm_sweep();
    bool more = false;
    while (true) {
        if (!more) {
            std::unique_lock<std::mutex> lk(e_mu);
            if (!g_e_kick) e_cv.wait_for(lk, std::chrono::milliseconds(500));
            g_e_kick = false;
        }
        more = session_step();
        more = job_step() || more;
        if (g_exp_stop.load()) {
            std::lock_guard<std::mutex> lk(e_mu);
            if (g_sessions.empty() && e_jobs.empty()) break;
        }
    }
    g_rd.close();
    shm_end();
}

bool name_in_session(const std::string& base) {
    std::lock_guard<std::mutex> lk(e_mu);
    for (const auto& x : g_sessions)
        if (fs_same_name(x->name, base)) return true;
    return false;
}

bool name_in_export(const std::string& base) {
    std::lock_guard<std::mutex> lk(e_mu);
    for (const auto& q : e_jobs)
        if (!q->stream && fs_same_name(q->name, base)) return true;
    return false;
}

// ============================================================================
// The archive thread: the rotation, the archives' retention, the archive
// commands (bearing_rotate.hpp). It reads the store through its own read-only
// connection; what the store deletes, the worker deletes (on_worker) - the
// store has one writer.
// ============================================================================
std::thread arch_thr;
std::mutex a_mu;
std::condition_variable a_cv;
std::deque<std::function<void()>> a_jobs;
std::deque<std::function<void()>> a_snaps;   // downloads waiting for their copy (also served between a rotation's units)
bool a_wake = false;
void run_snaps() {}   // (round 5: the copies have their own thread)
// the downloads' copies: their own thread (c_mu), the bytes they hold until sent
std::thread copy_thr;
std::mutex c_mu;
std::condition_variable c_cv;
std::deque<std::function<void()>> c_jobs;
std::map<std::string, int64_t> c_held;   // copy -> bytes (taken from the start of its copy until it is sent)
std::map<std::string, std::function<void()>> c_cancel;   // copy being sent -> ends its download (the route's)
constexpr int64_t COPY_HELD_MAX = 1LL << 30;   // the copies' bytes at one time
int64_t copies_held() {
    std::lock_guard<std::mutex> lk(c_mu);
    int64_t n = 0;
    for (const auto& [p, b] : c_held) n += b;
    return n;
}
void copy_main() {
    while (true) {
        std::function<void()> j;
        {
            std::unique_lock<std::mutex> lk(c_mu);
            c_cv.wait(lk, [] { return !c_jobs.empty() || g_stop.load(); });
            if (c_jobs.empty()) break;
            j = std::move(c_jobs.front());
            c_jobs.pop_front();
        }
        run_job("copy", j);
    }
}
void arch_post(std::function<void()> f) {
    {
        std::lock_guard<std::mutex> lk(a_mu);
        a_jobs.push_back(std::move(f));
    }
    a_cv.notify_all();
}
void arch_wake() {
    {
        std::lock_guard<std::mutex> lk(a_mu);
        a_wake = true;
    }
    a_cv.notify_all();
}
// run f on the worker thread and wait for it (false: the worker is stopping)
bool on_worker(std::function<void()> f) {
    auto done = std::make_shared<std::promise<void>>();
    auto fut = done->get_future();
    post([f = std::move(f), done] {
        run_job("worker", f, g_worker ? g_worker->db.db : nullptr);   // (what it threw is said; the waiting caller goes on)
        done->set_value();
    });
    while (fut.wait_for(std::chrono::milliseconds(200)) != std::future_status::ready)
        if (g_stop.load()) return false;
    return true;
}
void set_last(const std::string& cmd, bool ok, const std::string& msg) {
    static uint64_t id = 0;
    std::lock_guard<std::mutex> lk(SH().mu);
    SH().last = Shared::Last{++id, cmd, msg, ok};
    mark_changed();
}
// (fix round 2, G2) a command's job that throws: the command answered failed (its words), the exception on to run_job
std::function<void()> or_fail(const char* cmd, std::function<void()> f) {
    return [cmd, f = std::move(f)] {
        try {
            f();
        } catch (...) {
            set_last(cmd, false, internal_words(std::current_exception()));
            throw;
        }
    };
}
void arch_status(const std::string& busy, double pct) {
    std::lock_guard<std::mutex> lk(SH().mu);
    if (SH().arch_busy != busy || std::fabs(SH().arch_pct - pct) >= 1) {
        SH().arch_busy = busy;
        SH().arch_pct = pct;
        mark_changed();
    }
}
// trimmed = nothing before it is stored anywhere (the store, this store's
// archives) - a claim only once something was deleted; never later than the clock
void update_trimmed(sqlite3* ro) {
    bool lost;
    std::string store;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        lost = SH().lost;
        store = SH().store;
    }
    int64_t o = INT64_MAX;
    if (lost) {
        for (const char* q : {"SELECT MIN(t) FROM secs", "SELECT MIN(t) / 1000 FROM recs"}) {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(ro, q, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
                o = std::min<int64_t>(o, sqlite3_column_int64(st, 0));
            if (st) sqlite3_finalize(st);
        }
    }
    std::lock_guard<std::mutex> lk(SH().mu);
    if (lost)
        for (const auto& f : SH().files)
            if (f.ok && f.store == store && f.recs + f.secs + f.mins > 0) o = std::min(o, f.t0);
    const int64_t v = lost && o != INT64_MAX ? std::min(o, now_ms() / 1000) : 0;
    const int64_t nv = v > 0 ? v : 0;
    if (nv != SH().trimmed_s) {
        SH().trimmed_s = nv;
        mark_changed();
    }
}

// One pass of the rotation and the archives' retention (bearing_rotate.hpp) as the
// archive thread runs it: ro = its read-only connection to the store; call runs
// a function on the worker thread and waits for it (false: the worker stops)
// (By size) the store's own part of the total limit, bytes: past it the oldest moves into the archives
double live_share(double total_mb) { return static_cast<double>(std::llround(std::min(g_mb.load(), total_mb / 2) * 1e6)); }
rot::Result arch_pass(sqlite3* ro, const std::string& dir, const std::function<bool(std::function<void()>)>& call) {
    rot::Params p;
    // the limits in force: within the grace after a page's change the ones applied before; when the
    // grace has passed (10 min of running) the page's; limits set otherwise (a start's settings) at once
    std::string in_force;
    bool save = false;
    {
        std::lock_guard<std::mutex> lk(g_gr_mu);
        const std::string now = limits_text();
        if (g_gr.on && g_gr.run_ms >= grace_ms()) {
            g_gr.on = false;
            g_gr.pending.clear();
        }
        if (!g_gr.on && g_gr.applied != now) g_gr.applied = now;
        save = g_gr.dirty = g_gr.dirty || !g_gr.on;
        // (within the grace, per limit the looser of the applied and the page's: a change that deletes less acts at
        // once, a stricter one waits)
        in_force = g_gr.on ? looser_text(g_gr.applied, now) : now;
        // (the existing archive files: no size bound within a grace after archives were switched on - the store's
        // rotation archives at once, the retention waits for the grace: round 7)
        if (g_gr.on) {
            Lims a, n;
            // (W24: By time on either side - no size bound for the files there are)
            if (lims_parse(g_gr.applied, &a) && lims_parse(now, &n))
                p.retain_limit = a.amb == 0 || a.keep_h > 0 || n.keep_h > 0 ? 0 : static_cast<double>(std::llround(std::max(a.amb, n.amb) * 1e6));
        }
    }
    Lims L;
    {
        if (!lims_parse(in_force, &L)) lims_parse(limits_text(), &L);
        // (whole bytes: 0.12288 MB is 122880 bytes, not 122879.99999 - a store or a folder at exactly the limit is
        // within it)
        p.live_limit = static_cast<double>(std::llround(L.mb * 1e6));
        if (L.keep_h > 0 || L.amb < 0) {
            // (W24) By time - or the grace between By size and By time: archives on, no size or age bound; the time
            // rule only when By time is in force; the disk rule for the store (it may be under its limit)
            p.arch_limit = rot::ARCH_NO_BOUND;
            p.retain_limit = 0;
            p.arch_days = 0;
            p.keep_s = static_cast<int64_t>(L.keep_h) * 3600;
            p.disk_bound = true;
        } else if (L.tot > 0) {
            // (2026-12-28) one limit for everything: the store moves its oldest into archives past BRG_HIST_MB, or half
            // the limit when that is less; the archives have no bound of their own (their parts sized by the limit);
            // over the limit the oldest of all goes - the disk short: the same (rot::disk_cut)
            p.live_limit = live_share(L.tot);
            p.arch_limit = static_cast<double>(std::llround(L.tot * 1e6));
            p.retain_limit = 0;
            p.arch_days = L.days;
            p.disk_bound = true;
        } else {
            p.arch_limit = static_cast<double>(std::llround(L.amb * 1e6));
            p.arch_days = L.days;
        }
    }
    p.now_s = now_ms() / 1000;
    p.free_bytes = [dir]() -> int64_t {
        std::error_code ec;
        const auto sp = std::filesystem::space(dir, ec);
        int64_t avail = static_cast<int64_t>(sp.available);
#ifdef BHIST_TEST
        if (g_test_avail) avail = g_test_avail();
#endif
        // (the real free space: the copies held are taken back before anything is deleted - release_copies)
        return ec ? -1 : brec::test_free(avail);
    };
    p.release_copies = [] { return release_copies(); };
    p.fallback = g_arch_fail_run >= rot::ARCH_FAIL_MAX;
    p.drop = [&call](const rot::Unit& u, int64_t seq, std::string* e) {
        // (the result in a shared state: a job still queued when the receiver stops may run after this returned)
        struct R {
            bool ok = false;
            std::string err;
        };
        auto r = std::make_shared<R>();
        if (!call([r, u, seq] { r->ok = g_worker && g_worker->drop(u, seq, false, &r->err); })) {
            *e = "the receiver is stopping";
            return -1;   // (it may still run: the next start's recover() decides by the store's state)
        }
        *e = r->err;
        return r->ok ? 1 : 0;
    };
    p.remove_file = [dir](const std::string& name) {
        std::error_code ec;
        const bool ok = std::filesystem::remove(dir + "/" + name, ec);
        if (ok) std::cout << "Bearing history: archive " << name << " deleted (the archive limits)" << std::endl;
        return ok;
    };
    p.progress = [](const char* what, double pct) { arch_status(what, pct); };
    p.stop = &g_stop;
    p.between = [] {
        // (the list the pages download from: a file made in this rotation is in it - and the pages get it: a
        // change seen here is not seen again by the pass's own publish at its end)
        if (publish_files()) g_arch_changed = true;
        answer_list_asked();
        run_snaps();
    };
#ifdef BHIST_TEST
    if (g_test_params) g_test_params(p);   // (the test's disk)
#endif
    // the limits this pass applies, written first (the store's size the pass sees includes it)
    if (save)
        call([] {
            if (g_worker) g_worker->grace_count();
        });
    // a file of this store readable again (put back, replaced, a passing error over) or copied in, that no pass saw
    // readable before and the rotation did not make (its seq is older than the newest seen): its segments are
    // counted - recover() - before the readers' state says what has left (else a reader would take them for
    // rows the store still holds and skip them). And one the store never made (its seq at or past the store's
    // seq_next - a rotation of this store sets seq_next past every file it makes, the start's recovery past every
    // file it could read): another copy of the store made it - this one is an older copy put back while that file
    // could not be read at the start; its chunks count before a new chunk takes one of their numbers
    {
        static std::set<std::string> seen_ok;   // name/seq of this store's files readable at a pass
        static int64_t seen_max = -1;
        std::string store;
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            store = SH().store;
        }
        int64_t seq_next = 0;
        call([&seq_next] {
            if (g_worker && g_worker->db.db) seq_next = std::atoll(g_worker->db.text("SELECT value FROM meta WHERE key='seq_next'").c_str());
        });
        std::set<std::string> now_ok;
        int64_t now_max = seen_max;
        bool back = false;
        bool listed = true;   // (round 9: a listing cut short keeps what the last complete one saw)
        for (const auto& f : arch::list_files(&listed)) {
            if (!f.ok || f.store != store || store.empty()) continue;
            const std::string key = f.name + "/" + std::to_string(f.seq);
            now_ok.insert(key);
            now_max = std::max(now_max, f.seq);
            if (seen_max >= 0 && !seen_ok.count(key) && f.seq <= seen_max) back = true;
            if (seq_next > 0 && f.seq >= seq_next) back = true;
        }
        if (back) g_need_recover = true;
        if (listed) {
            seen_ok.swap(now_ok);
            seen_max = now_max;
        }
    }
    // a copy of rows the store still holds (a delete that failed after the archive's
    // commit, and its removal failed too): removed before anything is archived again
    if (g_need_recover) {
        std::string e;
        int rec = -1;
        std::string notice;
        call([&rec, dir, &e, &notice] {
            if (!g_worker || !g_worker->db.db) return;
            // (the open pieces know the chunk of their rows - recover() may renumber chunks: they are written first
            // and leave memory, a later result of theirs reads its rows again)
            g_worker->flush_all_lobes();   // (F6: their lobes too - the pieces leave memory below)
            rec = rot::recover(g_worker->db.db, dir, &e, &notice);
            for (auto it = g_worker->pieces.begin(); it != g_worker->pieces.end();) it = it->second.dirty ? std::next(it) : g_worker->ids_erase(it);
            if (rec >= 0) {
                g_worker->k_next_ = std::max<int64_t>(g_worker->k_next_, std::atoll(g_worker->db.text("SELECT value FROM meta WHERE key='k_next'").c_str()));
                g_kpos.store(g_worker->k_next_ - 1);
                g_krenum.store(std::atoll(g_worker->db.text("SELECT value FROM meta WHERE key='k_renum'").c_str()));
                g_worker->cur_k_ = 0;   // (a new chunk at the next write)
            }
        });
        if (rec >= 0) {
            g_need_recover = false;
        } else {
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                g_recover_why = e.empty() ? std::string("the store could not be read") : e;
            }
            // (the passing-error count goes on while the rotation waits: a file failing DAMAGED_PASSES passes is
            // damage, and the recovery completes without it - the wait is bounded)
            arch::pass_started();
        }
        if (!notice.empty()) {
            std::cout << "Bearing history: " << notice << std::endl;
            std::lock_guard<std::mutex> lk(SH().mu);
            SH().arch_notice = notice;
            mark_changed();
        }
    }
    // (round 7: a recovery that keeps failing - a block that does not decode, a write error, a full disk, a store
    // read error - stops nothing for long: after RECOVER_WAIT passes in a row the rotation, the retention and the disk
    // rule run again, the recovery tried at every pass before them; a segment it then archives again is settled when
    // the recovery completes - rows stay in the file of the earlier seq)
    // (round 8, finding 2: counted in the record - kept across starts, as a passing error's first pass is)
    static int mem_fails = 0;   // (a store without a record yet - its state could not be read: this run's count)
    int recover_fails = 0;
    {
        arch::Record rc = arch::rec_copy();
        mem_fails = g_need_recover ? mem_fails + 1 : 0;
        const int nf = g_need_recover ? std::max(rc.rfails + 1, mem_fails) : 0;
        if (rc.loaded && nf != rc.rfails) {
            rc.rfails = nf;
            arch::rec_put(rc);
        }
        recover_fails = nf;
    }
    const bool waits = g_need_recover && recover_fails <= RECOVER_WAIT;
#ifdef BHIST_TEST
    if (g_test_after_recover) g_test_after_recover();
#endif
    if (g_need_recover || recover_fails == 0)
        call([] {
            if (g_worker) g_worker->grace_count();   // (the count kept now: a start before the next write would lose it)
        });
    // (fix round 1) the disk under its margin, By time: the audio's oldest minutes for the one shortfall
    // - and By size everything together over the one limit: the same list (read only then: it walks both files)
    bool tight = false, over = false;
    if (p.disk_bound && !waits) {
        const int64_t fr = p.free_bytes();
        tight = fr >= 0 && fr < rot::RESERVE + rot::DISK_SLACK;
        if (L.tot > 0) {
            p.other_bytes = baud::stored_bytes() + tspec::stored_bytes();
            double sum = std::max(0.0, rot::used_bytes(ro)) + static_cast<double>(p.other_bytes);
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                for (const auto& f : SH().files)
                    if (f.ok && f.recorded && !f.missing && f.copy_of.empty() && f.store == SH().store) sum += static_cast<double>(f.bytes);
            }
            const double lim = static_cast<double>(std::llround(L.tot * 1e6));
            over = sum > lim;
            if (over) p.total_limit = lim;
        }
        const bool want = tight || over;
        if (want && !baud::disk_items(&p.aud_min, &p.aud_spare)) p.aud_min.clear();
        // (the Timeline's spectrum with it: its minutes added to the audio's - the same cut goes for both)
        std::vector<std::pair<int64_t, int64_t>> sm;
        int64_t ss = 0;
        if (want && tspec::disk_items(&sm, &ss) && !sm.empty()) {
            std::map<int64_t, int64_t> all(p.aud_min.begin(), p.aud_min.end());
            for (const auto& [t, b] : sm) all[t] += b;
            p.aud_min.assign(all.begin(), all.end());
        }
        p.aud_spare += ss;
    }
    g_disk_tight = tight;
    static int64_t disk_at_ms = 0, disk_t = 0;   // (the last disk cut: when, its second - this thread only)
    p.disk_prev_t = tight || over ? disk_t : 0;
    p.disk_hold = (tight || over) && disk_at_ms > 0 && steady_ms() - disk_at_ms < rot::DISK_SETTLE_MS;
    rot::Result r = waits ? rot::Result{} : rot::pass(ro, dir, p);
    if (r.disk_t > 0) disk_at_ms = steady_ms(), disk_t = std::max(disk_t, r.disk_t);
    // (the total limit's cut holds 10 min: the audio's and the spectrum's deletions, some at a time, end within it)
    if (!tight && !(L.tot > 0 && disk_at_ms > 0 && steady_ms() - disk_at_ms < 600000)) disk_t = 0;
    if (r.disk_t > 0 && over)
        std::cout << "Bearing history: " << r.total / 1000000 << " MB recorded, the limit is " << std::llround(L.tot) << " MB: the oldest before " << utc_text(r.disk_t)
                  << " go (store " << r.disk_b / 1000000 << " MB, archives " << r.disk_a / 1000000 << " MB, audio and spectrum " << r.disk_au / 1000000 << " MB)" << std::endl;
    else if (r.disk_t > 0) {
        auto mb = [](int64_t b) {
            char t[32];
            snprintf(t, sizeof t, "%.1f MB", static_cast<double>(b) / 1e6);
            return std::string(t);
        };
        std::cout << "Bearing history: " << std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - g_t_start).count() << " s: " << mb(r.disk_free) << " free, " << mb(r.disk_spare)
                  << " to come back; the disk is short by " << mb(r.disk_need) << " past them: the oldest before " << utc_text(r.disk_t)
                  << " go (store " << mb(r.disk_b) << ", archives " << mb(r.disk_a) << ", audio " << mb(r.disk_au) << ")" << std::endl;
    }
    if (tight) call([] {
        if (g_worker) g_worker->stats();   // (the free pages back to the file system now - stats, tight)
    });
    // (W24) By time: what is kept, whether the disk cut it short; the audio follows the rule in force (no size limit
    // while By time is - or the grace between - in force; the audio before the oldest kept second goes)
    {
        const int64_t fr = p.free_bytes();
        std::lock_guard<std::mutex> lk(SH().mu);
        Shared& S = SH();
        S.free = fr;
        if (!p.disk_bound) S.disk_cut_seen = false;   // (by size in force: its own disk rule, its own words)
        else if (r.disk_cut) S.disk_cut_seen = true;
        if (p.keep_s > 0 && r.kept_s >= 0) {
            if (r.kept_s >= p.keep_s) S.disk_cut_seen = false;
            S.keep_short = S.disk_cut_seen;
            S.keep_kept = r.kept_s;
            S.keep_cut = r.cut_s;
        } else if (p.keep_s == 0) {
            S.keep_short = false;
            S.keep_kept = -1;
            S.keep_cut = 0;
        }
        mark_changed();
    }
    {
        // (the audio: the bearings' oldest kept second, or the disk's cut when later - never older than the bearings)
        const int64_t tc = p.keep_s > 0 && r.kept_s >= 0 ? r.cut_s : 0;
        const int64_t dc = std::max(r.disk_t, disk_t);   // (the last disk cut holds while the disk is tight)
        const bool ruled = L.keep_h > 0 || L.amb < 0 || L.tot > 0;   // (their own size limits act no more)
        baud::set_time_rule(ruled, std::max(tc, dc) * 1000, dc > tc && tight, tight);
        tspec::set_time_rule(ruled, std::max(tc, dc) * 1000, tight, L.keep_h);
    }
    if (g_need_recover) {
        std::lock_guard<std::mutex> lk(SH().mu);
        const std::string why = waits ? "recovery incomplete (" + g_recover_why + "): the rotation waits"
                                      : "recovery incomplete (" + g_recover_why + "): the rotation goes on without it";
        if (waits || r.err.empty()) r.err = why;
    }
    if (r.needs_recover) g_need_recover = true;
    g_arch_fail_run = r.arch_failed ? g_arch_fail_run + 1 : (r.archived > 0 ? 0 : g_arch_fail_run);
    arch_status("", 0);
    if (r.archived || r.deleted)
        std::cout << "Bearing history: " << (p.keep_s > 0 ? "the time limit or the disk" : "the size limit") << " - " << r.archived
                  << " part(s) archived, " << r.deleted << " deleted" << std::endl;
    if (r.lost) call([] { if (g_worker) g_worker->set_lost(); });
    // (every pass: the list as the retention saw the folder - a file put there or removed by hand too)
    if (publish_files() || r.archived || r.deleted || r.files_deleted) g_arch_changed = true;
    update_trimmed(ro);
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        std::string e = r.err;
        if (e.empty() && r.held) e = "";
        if (SH().arch_err != e) {
            SH().arch_err = e;
            mark_changed();
        }
    }
    static int64_t err_logged = -1000000;
    if (!r.err.empty() && steady_ms() - err_logged > 60000) {
        err_logged = steady_ms();
        std::cerr << "Bearing history: " << r.err << std::endl;
    }
    return r;
}

// The earlier frequencies: which tracks have rows in the store (SH().st_has) - the keys of the minutes' table:
// every watched second makes its minute, written with or after it (the same flush or a later one, so its chunk is
// not older), and the rotation takes the oldest chunks first - a track with seconds in the store has its minute
// there, or still waiting in the worker (open, or closed and not written yet: asked of the worker after the read).
// Read on this thread's own connection (ro): the worker and the uWS loop never wait for it (measured: the doc's
// "Earlier frequencies"). What the worker writes or deletes meanwhile (st_add / st_del) is applied after: the
// read's snapshot starts after they were cleared. At the start and after a rotation pass that moved rows out
// (call: runs a function on the worker - on_worker). false: the read failed (the set stays as it was)
bool store_scan(sqlite3* ro, const std::function<bool(std::function<void()>)>& call) {
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        SH().st_scanning = true;
        SH().st_add.clear();
        SH().st_del.clear();
    }
    std::set<int64_t> got;
    int rc = SQLITE_ERROR;
    sqlite3_stmt* st = nullptr;
    if (ro && sqlite3_prepare_v2(ro, "SELECT DISTINCT track FROM mins", -1, &st, nullptr) == SQLITE_OK)
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) got.insert(sqlite3_column_int64(st, 0));
    if (st) sqlite3_finalize(st);
#ifdef BHIST_TEST
    if (g_test_mid_scan) g_test_mid_scan();   // (the test: the worker writes / deletes while the scan runs)
#endif
    std::set<int64_t> open;
    const bool asked = call([&open] {
        if (!g_worker) return;
        for (const auto& e : g_worker->mins) open.insert(e.first.first);
        for (const auto& e : g_worker->ready_min) open.insert(e.first.first);
    });
    std::lock_guard<std::mutex> lk(SH().mu);
    Shared& S = SH();
    S.st_scanning = false;
    if (rc != SQLITE_DONE || !asked) {
        // (the next one tries again; the tracks written meanwhile are in st_has already. A stop - the worker no
        // longer answers - is no fault: nothing said)
        static int64_t logged = -1000000;
        if (!g_stop.load() && steady_ms() - logged > 600000) {
            logged = steady_ms();
            std::cerr << "Bearing history: cannot list the store's frequencies: "
                      << (!ro ? "no read connection to the store" : rc != SQLITE_DONE ? sqlite3_errstr(rc) : "the store's writer did not answer") << std::endl;
        }
        return false;
    }
    for (int64_t d : S.st_del) got.erase(d);
    got.insert(S.st_add.begin(), S.st_add.end());
    got.insert(open.begin(), open.end());
    S.st_has.swap(got);
    S.st_add.clear();
    S.st_del.clear();
    S.st_ready = true;
    mark_changed();
    return true;
}

void arch_main() {
    while (!g_db_ready.load() && !g_stop.load()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    sqlite3* ro = nullptr;
    if (!g_stop.load() && sqlite3_open_v2(DB_FILE, &ro, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (ro) sqlite3_close(ro);
        ro = nullptr;
    }
    if (ro) sqlite3_busy_timeout(ro, 5000);
    const std::string dir = arch::dir_path();
    int64_t next_ms = steady_ms() + 2000;   // the first pass soon after the start (the limits are known: main set them)
    // (fix round 1, a test switch: KRAKEN_REC_TEST_ARCH_DELAY_S=<s> - the first pass that much later: the audio's writer
    // runs first)
    int64_t hold_ms = 0;   // (and no pass before then, woken or not)
    if (const char* t = std::getenv("KRAKEN_REC_TEST_ARCH_DELAY_S"); t && *t) hold_ms = next_ms += std::max<int64_t>(0, std::atoll(t)) * 1000;
    // the earlier frequencies: the store's tracks read at the start, again after a pass moved rows out (a failed
    // read: tried again a pass later)
    bool scan_due = true;
    int64_t scan_ms = 0;
    while (!g_stop.load()) {
        std::deque<std::function<void()>> js;
        bool wake;
        {
            std::unique_lock<std::mutex> lk(a_mu);
            a_cv.wait_for(lk, std::chrono::milliseconds(1000), [] { return !a_jobs.empty() || !a_snaps.empty() || a_wake || g_stop.load(); });
            js.swap(a_jobs);
            wake = a_wake;
            a_wake = false;
        }
        if (g_stop.load()) break;
        for (auto& j : js) run_job("archive", j);
        run_snaps();
        const int64_t ts = steady_ms();
        // (without the read connection the scan cannot run: it says so - once in 10 min - and the list stays not
        // ready; a page shows its VFOs then)
        if (scan_due && ts >= scan_ms) {
            scan_due = !store_scan(ro, on_worker);
            scan_ms = ts + BOUND_MS;
        }
        // the grace has passed: a pass with the page's limits
        {
            std::lock_guard<std::mutex> lk(g_gr_mu);
            if (g_gr.on && g_gr.run_ms >= grace_ms()) wake = true;
        }
        if (!ro || !(wake || ts >= next_ms) || !g_mb_known.load() || ts < hold_ms) continue;
        next_ms = ts + BOUND_MS;
        if (playback::active()) continue;   // (its settings are a sandbox: no pass on them)
        const rot::Result r = arch_pass(ro, dir, on_worker);
        if (r.archived || r.deleted) {
            scan_due = !store_scan(ro, on_worker);
            scan_ms = steady_ms() + BOUND_MS;
        }
    }
    if (ro) sqlite3_close(ro);
}

}  // namespace

// ============================================================================
// Public
// ============================================================================
void start() {
    g_stop = false;
    g_running = true;
    static Worker w;
    g_worker = &w;
    worker_thr = std::thread([] {
#ifdef __linux__
        pthread_setname_np(pthread_self(), "bhist-store");   // (top -H, the CPU measurements)
#endif
        g_worker->run();
    });
    g_exp_stop = false;
    export_thr = std::thread([] {
#ifdef __linux__
        pthread_setname_np(pthread_self(), "bhist-export");
#endif
        export_main();
    });
    arch_thr = std::thread([] {
#ifdef __linux__
        pthread_setname_np(pthread_self(), "bhist-arch");
#endif
        arch_main();
    });
    copy_thr = std::thread([] {
#ifdef __linux__
        pthread_setname_np(pthread_self(), "bhist-copy");
#endif
        copy_main();
    });
}

void stop() {
    if (!g_running.exchange(false)) return;
    g_stop = true;
    q_cv.notify_all();
    a_cv.notify_all();
    c_cv.notify_all();
    arch::copies_cancel();   // (a copy waiting for a lock another program holds: it stops)
    if (copy_thr.joinable()) copy_thr.join();       // (a copy in the middle: finished or cancelled by a writer; its download answered)
    if (arch_thr.joinable()) arch_thr.join();       // (a rotation in the middle: its archive's transaction rolled back - the store keeps the rows)
    if (worker_thr.joinable()) worker_thr.join();   // its last rows written and handed over
    if (g_ck_n.load())
        std::cout << "Bearing history: " << g_ck_n.load() << " checkpoints of the store since the start, " << g_ck_ms.load() / g_ck_n.load()
                  << " ms on average, the longest " << g_ck_max.load() << " ms; the worker's own " << g_ck_own.load() << std::endl;
    {
        // a session still open: its file gets everything the worker wrote
        std::lock_guard<std::mutex> lk(e_mu);
        const uint64_t dl = g_delivered.load();
        for (auto& x : g_sessions) {
            if (x->stop_seq == UINT64_MAX) x->t1 = now_ms();
            x->stop_seq = std::min(x->stop_seq, dl);
        }
    }
    g_exp_stop = true;
    e_cv.notify_all();
    if (export_thr.joinable()) export_thr.join();
}

void point(DoaRecord&& r) {
    if (!g_on.load(std::memory_order_relaxed) || !g_running.load(std::memory_order_relaxed) || !g_db_ready.load() ||
        !g_restored.load(std::memory_order_relaxed))
        return;
    // (a debug playback / recording: nothing it brings is stored)
    if (playback::active()) return;
    std::lock_guard<std::mutex> lk(q_mu);
    if (qr.size() >= RQUEUE_MAX) qr.pop_front();
    qr.emplace_back(++g_rec_seq, std::move(r));
}

void settings_restored() { g_restored = true; }

void gate_changed() {
    std::lock_guard<std::mutex> lk(SH().mu);
    mark_changed();
}

void set_interval_ms(int ms) {
    ms = std::clamp(ms, 100, 3600000);
    if (g_interval_ms.exchange(ms) != ms) {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
}
int interval_ms() { return g_interval_ms.load(); }

bool take_files_changed() { return g_files_changed.exchange(false); }
void mark_files_changed() { g_files_changed = true; }

bool parse_span(const std::string& s, Span* out, std::string* err) {
    // <t0>:<t1>:<track|-1|L<vfo>>:<csv|sqlite>
    double t0, t1;
    long long tr;
    char fmt[16] = {};
    char tail;
    // (lanes by decimator: L<vfo> - the rows of that decimator, every track)
    int lane = -1;
    std::string sl = s;
    {
        const size_t c1 = s.find(':'), c2 = c1 == std::string::npos ? c1 : s.find(':', c1 + 1);
        if (c2 != std::string::npos && c2 + 1 < s.size() && s[c2 + 1] == 'L') {
            const size_t c3 = s.find(':', c2 + 1);
            const std::string v = s.substr(c2 + 2, c3 == std::string::npos ? std::string::npos : c3 - c2 - 2);
            if (v.empty() || v.size() > 3 || v.find_first_not_of("0123456789") != std::string::npos) {
                if (err) *err = "span format: <t0>:<t1>:<track|-1|L<vfo>>:<csv|sqlite> (epoch s, t1 > t0)";
                return false;
            }
            lane = std::stoi(v);
            sl = s.substr(0, c2 + 1) + "-1" + (c3 == std::string::npos ? std::string() : s.substr(c3));
        }
    }
    if (std::sscanf(sl.c_str(), "%lf:%lf:%lld:%15[a-z]%c", &t0, &t1, &tr, fmt, &tail) != 4 || !is_finite_value(t0) ||
        !is_finite_value(t1) || t0 < 0 || t1 > 4102444800.0 || !(t1 > t0)) {
        if (err) *err = "span format: <t0>:<t1>:<track|-1|L<vfo>>:<csv|sqlite> (epoch s, t1 > t0)";
        return false;
    }
    const std::string f = fmt;
    if (f != "csv" && f != "sqlite") {
        if (err) *err = "format must be csv or sqlite";
        return false;
    }
    out->t0_ms = std::llround(t0 * 1000);
    out->t1_ms = std::llround(t1 * 1000);
    out->track = tr < 0 || lane >= 0 ? -1 : tr;
    out->lane = lane;
    out->fmt = f == "csv" ? DoaFormat::CSV : DoaFormat::SQLITE;
    return true;
}

bool export_file(const Span& sp, const std::string& name, std::string* err) {
    const std::string base = doa_sanitize_filename(name);
    if (base.empty()) {
        if (err) *err = "invalid file name";
        return false;
    }
    const std::string path = doa_recordings_dir() + "/" + base;
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        if (err) *err = "'" + base + "' exists - pick another name";
        return false;
    }
    if (!g_running.load()) {
        if (err) *err = "the bearing history is not running";
        return false;
    }
    if (name_in_session(base)) {
        if (err) *err = "'" + base + "' is being recorded";
        return false;
    }
    if (brec::saving()) {
        if (err) *err = brec::exporting() ? "an export is running - wait for it or cancel it" : "a recording is being saved - wait for it or cancel it";
        return false;
    }
    auto j = std::make_unique<Job>();
    {
        std::lock_guard<std::mutex> lk(e_mu);
        for (const auto& q : e_jobs)
            if (!q->stream) {
                if (err) *err = "an export is running - wait for it or cancel it";
                return false;
            }
        j->id = ++g_job_seq;
    }
    j->sp = sp;
    j->name = base;
    j->path = path;
    j->tmp = path + ".tmp";
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        g_exp = ExpState{};
        g_exp.id = j->id;
        g_exp.state = "running";
        g_exp.name = base;
        g_exp.fmt = doa_format_name(sp.fmt);
        g_exp.t0 = sp.t0_ms;
        g_exp.t1 = sp.t1_ms;
        g_exp.track = sp.track;
        mark_changed();
    }
    g_exp_cancel = false;
    {
        std::lock_guard<std::mutex> lk(e_mu);
        e_jobs.push_back(std::move(j));
    }
    e_cv.notify_all();
    return true;
}

// (W17, 2026-12-21) format zip: the span as one zip in the layout of a saved recording (bearings.sqlite of the span
// and VFO, the audio of its tracks, manifest.json) - brec's save job, one job at a time with this export and a save.
// An older receiver refuses zip ("format must be csv or sqlite") and writes nothing
static bool export_zip(const Span& sp, const std::string& name, std::string* err) {
    if (!g_running.load()) {
        if (err) *err = "the bearing history is not running";
        return false;
    }
    std::string base;
    if (!name.empty()) {
        base = doa_sanitize_filename(name);
        if (base.empty()) {
            if (err) *err = "invalid file name";
            return false;
        }
        if (base.size() < 4 || !std::equal(base.end() - 4, base.end(), ".zip", [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; }))
            base += ".zip";
        std::error_code ec;
        if (std::filesystem::exists(doa_recordings_dir() + "/" + base, ec)) {
            if (err) *err = "'" + base + "' exists - pick another name";
            return false;
        }
        if (name_in_session(base)) {
            if (err) *err = "'" + base + "' is being recorded";
            return false;
        }
    }
    uint64_t id;
    {
        std::lock_guard<std::mutex> lk(e_mu);
        for (const auto& q : e_jobs)
            if (!q->stream) {
                if (err) *err = "an export is running - wait for it or cancel it";
                return false;
            }
        id = ++g_job_seq;
    }
    // (an empty name: brec names it by the span, bearings_<t0 UTC>.zip, _2.. when taken)
    const std::string why = brec::cmd_export(sp.t0_ms, sp.t1_ms, sp.track, sp.lane, base, id);
    if (!why.empty()) {
        if (err) *err = why;
        return false;
    }
    return true;
}

void export_zip_begin(uint64_t id, const Span& sp, const std::string& name) {
    std::lock_guard<std::mutex> lk(SH().mu);
    g_exp = ExpState{};
    g_exp.id = id;
    g_exp.state = "running";
    g_exp.name = name;
    g_exp.fmt = "zip";
    g_exp.t0 = sp.t0_ms;
    g_exp.t1 = sp.t1_ms;
    g_exp.track = sp.track;
    g_exp.pct = 0;
    mark_changed();
}

void export_zip_note(uint64_t id, const std::string& state, double pct, int64_t rows, int64_t bytes, const std::string& err) {
    std::lock_guard<std::mutex> lk(SH().mu);
    if (g_exp.id != id || g_exp.fmt != "zip") return;
    g_exp.state = state;
    g_exp.pct = std::clamp(pct, 0.0, 100.0);
    g_exp.rows = g_exp.total = rows;
    g_exp.bytes = bytes;
    g_exp.err = err;
    mark_changed();
}

bool export_command(const std::string& arg, std::string* err) {
    size_t c = std::string::npos, c3 = std::string::npos;
    for (size_t i = 0, p = 0; i < 4; i++) {
        c = arg.find(':', p);
        if (c == std::string::npos) break;
        if (i == 2) c3 = c;
        p = c + 1;
    }
    Span sp;
    const std::string name = c == std::string::npos ? std::string() : arg.substr(c + 1);
    // (W17) format zip: the span parsed as an SQLite one (parse_span's other callers never take zip)
    const bool zip = c != std::string::npos && c3 != std::string::npos && arg.compare(c3 + 1, c - c3 - 1, "zip") == 0;
    bool ok;
    if (c == std::string::npos) {
        if (err) *err = "format: BRG_HIST_EXPORT:<t0>:<t1>:<track|-1>:<csv|sqlite|zip>:<name>";
        ok = false;
    } else if (zip) {
        ok = parse_span(arg.substr(0, c3 + 1) + "sqlite", &sp, err) && export_zip(sp, name, err);
    } else {
        ok = parse_span(arg.substr(0, c), &sp, err) && export_file(sp, name, err);
    }
    if (!ok) {
        uint64_t id;
        {
            std::lock_guard<std::mutex> lk(e_mu);
            id = ++g_job_seq;
        }
        std::lock_guard<std::mutex> lk(SH().mu);
        // (a refusal while another export runs keeps that one's status)
        if (g_exp.state != "running") {
            g_exp = ExpState{};
            g_exp.id = id;
            g_exp.state = "error";
            g_exp.name = doa_sanitize_filename(name);
            g_exp.err = err ? *err : "refused";
            mark_changed();
        }
    }
    return ok;
}

void export_cancel() {
    brec::cmd_export_cancel();   // (W17: a zip export - brec's job)
    std::lock_guard<std::mutex> lk(e_mu);
    for (const auto& q : e_jobs)
        if (!q->stream) g_exp_cancel = true;
}

bool export_stream(const Span& sp, StreamDone done, std::string* err, std::shared_ptr<std::atomic<bool>> gone) {
    return export_stream(
        sp, StreamDoneNote([d = std::move(done)](int code, const std::string& path, int64_t rows, int64_t first, int64_t every, const std::string&) { if (d) d(code, path, rows, first, every); }),
        err, std::move(gone));
}
bool export_stream(const Span& sp, StreamDoneNote done, std::string* err, std::shared_ptr<std::atomic<bool>> gone) {
    if (!g_running.load()) {
        if (err) *err = "the bearing history is not running";
        return false;
    }
    auto j = std::make_unique<Job>();
    {
        std::lock_guard<std::mutex> lk(e_mu);
        int n = 0;
        for (const auto& q : e_jobs) n += q->stream && !(q->gone && q->gone->load());   // (a gone one ends at its next step)
        if (n >= 4) {
            if (err) *err = "busy preparing other replays - try again";
            return false;
        }
        j->id = ++g_job_seq;
    }
    j->sp = sp;
    j->stream = true;
    j->done = std::move(done);
    j->gone = std::move(gone);
    j->tmp = doa_recordings_dir() + "/bhx-" + std::to_string(j->id) + (sp.fmt == DoaFormat::CSV ? ".csv" : ".sqlite") + ".tmp";
    {
        std::lock_guard<std::mutex> lk(e_mu);
        e_jobs.push_back(std::move(j));
    }
    e_cv.notify_all();
    return true;
}

bool session_start(DoaFormat fmt, const std::string& name, std::string* err) {
    const std::string base = doa_sanitize_filename(name);
    if (base.empty()) {
        if (err) *err = "No recording filename set";
        return false;
    }
    // the rows come from the store: a store that can't write records nothing
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        if (!g_db_ready.load() || !SH().err.empty()) {
            if (err) *err = std::string("the bearing history is not recording (") + (SH().err.empty() ? "not open yet" : SH().err) + ")";
            return false;
        }
    }
    if (name_in_export(base)) {
        if (err) *err = "'" + base + "' is being exported - pick another name";
        return false;
    }
    {
        // (W21) one file written at a time: not while a loaded file is written on
        std::lock_guard<std::mutex> lk(e_mu);
        for (const auto& o : g_sessions)
            if (o->app && o->stop_seq == UINT64_MAX) {
                if (err) *err = "a loaded file is being written (" + o->name + "): close it first";
                return false;
            }
    }
    const std::string path = doa_recordings_dir() + "/" + base;
    // CSV text onto an SQLite file: refused at once, as the logger did (16 bytes read)
    if (fmt == DoaFormat::CSV)
        if (std::FILE* probe = std::fopen(path.c_str(), "rb")) {
            char hdr[16] = {};
            const size_t got = std::fread(hdr, 1, sizeof(hdr), probe);
            std::fclose(probe);
            if (got == sizeof(hdr) && std::memcmp(hdr, "SQLite format 3", sizeof(hdr)) == 0) {
                if (err) *err = "'" + base + "' is an SQLite file - pick another name, or SQLite to add to it";
                return false;
            }
        }
    auto x = std::make_shared<Sess>();
    x->fmt = fmt;
    x->name = base;
    x->path = path;
    x->t0 = now_ms();
    x->synced = steady_ms();
    {
        std::lock_guard<std::mutex> lk(q_mu);
        x->start_seq = g_rec_seq;   // rows queued from now on
    }
    {
        std::lock_guard<std::mutex> lk(e_mu);
        for (const auto& o : g_sessions)
            if (o->stop_seq == UINT64_MAX) return true;   // one runs already
        x->id = ++g_sess_seq;
        g_sessions.push_back(x);
        g_last_sess = x;
        g_sess_any = true;
    }
    g_files_changed = true;
    e_cv.notify_all();
    std::lock_guard<std::mutex> sl(SH().mu);
    mark_changed();
    return true;
}

void session_stop() {
    {
        std::lock_guard<std::mutex> lk(e_mu);
        bool any = false;
        for (auto& x : g_sessions)
            if (x->stop_seq == UINT64_MAX) {
                std::lock_guard<std::mutex> ql(q_mu);
                x->stop_seq = g_rec_seq;   // rows queued up to now
                x->t1 = now_ms();
                any = true;
            }
        if (!any) return;
    }
    // the worker writes what it holds now (the session ends once it did)
    if (g_running.load()) post([] { if (g_worker) g_worker->flush(); });
    e_cv.notify_all();
    std::lock_guard<std::mutex> sl(SH().mu);
    mark_changed();
}

bool session_wait(int timeout_ms) {
    std::unique_lock<std::mutex> lk(e_mu);
    return sess_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [] { return g_sessions.empty(); });
}

uint64_t append_start(DoaFormat fmt, const std::string& path, const std::string& name, std::string* err, bool hold) {
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        if (!g_db_ready.load() || !SH().err.empty()) {
            if (err) *err = "the bearing history is not recording (" + (SH().err.empty() ? std::string("not open yet") : SH().err) + ")";
            return 0;
        }
    }
    auto x = std::make_shared<Sess>();
    x->fmt = fmt;
    x->name = name;
    x->path = path;
    x->app = true;
    x->hold = hold;
    x->t0 = now_ms();
    x->synced = steady_ms();
    {
        std::lock_guard<std::mutex> lk(q_mu);
        x->start_seq = g_rec_seq;   // rows queued from now on
    }
    {
        std::lock_guard<std::mutex> lk(e_mu);
        for (const auto& o : g_sessions)
            if (o->stop_seq == UINT64_MAX) {
                if (err) *err = o->app ? "a loaded file is being written (" + o->name + "): close it first"
                                       : "a DoA Recording session runs (" + o->name + "): stop it first";
                return 0;
            }
        x->id = ++g_sess_seq;
        g_sessions.push_back(x);
        g_last_app = x;
        g_sess_any = true;
    }
    e_cv.notify_all();
    return x->id;
}

void append_release(uint64_t id) {
    {
        std::lock_guard<std::mutex> lk(e_mu);
        for (auto& x : g_sessions)
            if (x->app && x->id == id) x->hold = false;
    }
    e_cv.notify_all();
}

void append_stop(uint64_t id) {
    {
        std::lock_guard<std::mutex> lk(e_mu);
        bool any = false;
        for (auto& x : g_sessions)
            if (x->app && x->id == id && x->stop_seq == UINT64_MAX) {
                std::lock_guard<std::mutex> ql(q_mu);
                x->stop_seq = g_rec_seq;
                x->t1 = now_ms();
                any = true;
            }
        if (!any) return;
    }
    if (g_running.load()) post([] { if (g_worker) g_worker->flush(); });
    e_cv.notify_all();
}

AppendInfo append_info(uint64_t id) {
    AppendInfo i;
    std::lock_guard<std::mutex> lk(e_mu);
    std::shared_ptr<Sess> x;
    for (const auto& o : g_sessions)
        if (o->app && o->id == id) x = o;
    const bool live = !!x;
    if (!x && g_last_app && g_last_app->id == id) x = g_last_app;
    if (!x) return i;
    i.known = true;
    i.running = live && x->stop_seq == UINT64_MAX && !x->failed;
    i.done = !live;
    i.opened = x->opened;
    i.entries = x->entries;
    i.bytes = x->bytes;
    i.syncs = x->syncs;
    i.err = x->dropped ? std::to_string(x->dropped) + " rows dropped: the disk is too slow" + (x->err.empty() ? "" : "; " + x->err) : x->err;
    return i;
}

bool name_busy(const std::string& name) {
    const std::string base = doa_sanitize_filename(name);
    return !base.empty() && (name_in_session(base) || name_in_export(base));
}

std::string store_error() {
    std::lock_guard<std::mutex> lk(SH().mu);
    return !SH().err.empty() ? SH().err : SH().write_err;
}

std::string store_id() {
    if (!g_db_ready.load()) return "";
    std::lock_guard<std::mutex> lk(SH().mu);
    return SH().store;
}

int64_t audio_track(int vfo, int64_t t_ms, bool wait) {
    // every row that could pair with t_ms is made once the worker has closed
    // the seconds up to t_ms + AUD_NEAR_MS (frames come CLOSE_LAG_MS late)
    const bool known = g_aud_progress.load() >= (floor_div(t_ms + AUD_NEAR_MS, 1000) + 1) * 1000 + CLOSE_LAG_MS;
    if (wait && !known) return -1;
    std::lock_guard<std::mutex> lk(SH().mu);
    auto it = SH().rows.find(vfo);
    int64_t best = 0, bd = INT64_MAX;
    if (it != SH().rows.end()) {
        const int64_t s = floor_div(t_ms, 1000);
        auto look = [&](int64_t sec, int64_t lim) {
            auto r = it->second.find(sec);
            if (r == it->second.end()) return;
            for (const auto& n : r->second) {
                const int64_t d = t_ms < n.lo ? n.lo - t_ms : t_ms > n.hi ? t_ms - n.hi : 0;
                if (d <= lim && (d < bd || (d == bd && n.track > best))) {
                    bd = d;
                    best = n.track;
                }
            }
        };
        look(s, INT64_MAX);   // its own second's rows first
        if (!best) {
            look(s - 1, AUD_NEAR_MS);
            look(s + 1, AUD_NEAR_MS);
        }
    }
    return best ? best : known ? 0 : -1;
}

SessionInfo session_info() {
    std::lock_guard<std::mutex> lk(e_mu);
    SessionInfo i;
    // the newest session: the one LOG_START made last (running), else the one
    // being finished, else the last one that ended
    std::shared_ptr<Sess> x;
    for (const auto& o : g_sessions)
        if (o->stop_seq == UINT64_MAX && !o->app) x = o;
    if (!x)
        for (const auto& o : g_sessions)
            if (!o->app) x = o;
    if (!x) x = g_last_sess;
    if (!x) return i;
    const bool live = std::find(g_sessions.begin(), g_sessions.end(), x) != g_sessions.end();
    i.running = live && x->stop_seq == UINT64_MAX && !x->failed;
    i.finishing = live && !i.running;
    i.fmt = x->fmt;
    i.name = x->name;
    i.t0_ms = x->t0;
    i.t1_ms = x->t1;
    i.bytes = x->bytes;
    i.entries = x->entries;
    i.err = x->dropped ? std::to_string(x->dropped) + " rows dropped: the disk is too slow" + (x->err.empty() ? "" : "; " + x->err)
                       : x->err;
    return i;
}

namespace {
// a frame's spectrum: its maximum (bin, value), minimum; false: not a usable spectrum
bool spec_range(const Frame& f, int* im, float* mx, float* mn) {
    *mx = 0;
    *mn = f.spec[0];
    *im = 0;
    for (int i = 0; i < f.n; i++) {
        if (!(f.spec[i] >= 0) || f.spec[i] > 3e38f) return false;
        if (f.spec[i] > *mx) {
            *mx = f.spec[i];
            *im = i;
        }
        *mn = std::min(*mn, f.spec[i]);
    }
    return *mx > *mn;
}
// its peak as recorded (deg): from north by the heading used, the array frame in compass sense without one
// (the parabola through the maximum's neighbours)
double spec_peak(const Frame& f, int im, double hdg) {
    const double a = f.spec[(im + f.n - 1) % f.n], b = f.spec[im], c = f.spec[(im + 1) % f.n];
    const double den = a - 2 * b + c;
    const double d = den < 0 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
    return wrap360(hdg - (im + d) * f.res_deg);
}
// a frame's lobe as recorded: 360 x 1 deg, bin k = k deg from north by the heading hdg (0: the array frame in compass
// sense), the pseudospectrum linear between its minimum mn and maximum mx -> 0..255 (frame()'s and id_frame()'s)
void spec_lobe(const Frame& f, double hdg, float mn, float mx, uint8_t* out) {
    // (wrap360(hdg - k) without an fmod a bin: h - k is exact for h in [0, 360) - the same values; the sampler runs it
    // for every ID result too)
    const double h = wrap360(hdg);
    for (int k = 0; k < BINS; k++) {
        double y = h - k;
        if (y < 0) y += 360.0;
        const double x = y / f.res_deg;
        int i0 = static_cast<int>(x);
        const double fr = x - i0;
        if (i0 >= f.n) i0 %= f.n;
        const double v = (f.spec[i0] * (1 - fr) + f.spec[(i0 + 1) % f.n] * fr - mn) / (mx - mn);
        out[k] = static_cast<uint8_t>(std::lround(255 * std::clamp(v, 0.0, 1.0)));
    }
}
// every heading source of the moment (the bearing frames) and the frame's flags (F_*; not F_SANDBOX)
void frame_heads(const Frame& f, bool north, int* hb, double* hg, double* hc, double* hf, uint32_t* flags) {
    *hb = 0;
    *hg = *hc = *hf = NAN;
    if (f.gps && is_finite_value(f.gps_hdg)) {
        *hg = wrap360(f.gps_hdg);
        *hb |= arch::HB_GPS | (f.gps_ok ? arch::HB_GPS_OK : 0);
    }
    if (f.cmp && is_finite_value(f.cmp_hdg)) {
        *hc = wrap360(f.cmp_hdg);
        *hb |= arch::HB_CMP;
    }
    if (f.fix && is_finite_value(f.fix_hdg)) {
        *hf = wrap360(f.fix_hdg);
        *hb |= arch::HB_FIX;
    }
    *flags = 0;
    const bool pos = f.pos && is_finite_value(f.lat) && is_finite_value(f.lon) && !(f.lat == 0 && f.lon == 0);
    if (pos) *flags |= F_POS;
    if (north) *flags |= F_NORTH;
    if (f.fixed) *flags |= F_STATIC;
    if (f.compass) *flags |= F_COMPASS;
    if (f.manual) *flags |= F_MANUAL;
    // rdf_mapper's gates: a static location, a GPS station's typed heading
    // while it stands, a compass not turning fast, a GPS course while moving
    // and not turning
    const bool gps_course = !f.compass && !f.fixed && !f.manual;
    if (north && pos &&
        (f.fixed || (f.manual && f.manual_ok) || (f.compass && f.yaw_dps <= rdfmap::YAW_LIMIT_COMPASS_DPS) ||
         (gps_course && f.spd >= rdfmap::MIN_SPEED_MPS && f.yaw_dps <= rdfmap::YAW_LIMIT_GPS_DPS)))
        *flags |= F_HDG_OK;
}
}  // namespace

void id_frame(const Frame& f, const std::string& tid, const std::string& label, const std::string& plugin, bool packet, int n) {
    if (!g_on.load(std::memory_order_relaxed) || !g_running.load(std::memory_order_relaxed) || !g_ids_on.load(std::memory_order_relaxed) ||
        !g_db_ready.load() || !g_restored.load(std::memory_order_relaxed))
        return;
    if (tid.empty() || tid == "?" || !f.spec || f.n < 8 || !(f.res_deg > 0) || f.vfo < 0 || doa_is_calibrating() || playback::active()) return;
    int im;
    float mx, mn;
    if (!spec_range(f, &im, &mx, &mn)) return;
    const bool north = f.heading && is_finite_value(f.hdg);
    const double hdg = north ? f.hdg : 0.0;
    QI q;
    q.vfo = f.vfo;
    q.freq = f.freq_hz;
    q.t_ms = f.t_ms;
    q.tid = tid;
    q.label = label;
    q.plugin = plugin;
    q.packet = packet;
    q.n = std::max(1, n);
    q.rec = spec_peak(f, im, hdg);
    q.conf = std::clamp(is_finite_value(f.conf) ? f.conf : 0.0f, 0.0f, 1.0f);
    double hg, hc, hf;
    uint32_t flags;
    frame_heads(f, north, &q.hd.hb, &hg, &hc, &hf, &flags);
    auto cd = [](double h) { return is_finite_value(h) ? static_cast<int>(std::lround(wrap360(h) * 100)) % 36000 : bids::NONE_H; };
    q.hd.set = true;
    q.hd.flags = flags;
    q.hd.hdg = north ? cd(hdg) : bids::NONE_H;
    q.hd.hg = cd(hg);
    q.hd.hc = cd(hc);
    q.hd.hf = cd(hf);
    // (the station's position then: the VFO seconds' unit, kept with the ID's piece - its moment can go on the map
    // also when the VFO's own second has none: a packet ID heard while the VFO's MUSIC did not run)
    if (flags & F_POS) {
        q.hd.has_pos = true;
        q.hd.lat = std::llround(f.lat * 1e7);
        q.hd.lon = std::llround(f.lon * 1e7);
    }
    // (the lobe per ID, 2026-12-20) its lobe as recorded - frame()'s rule: the pseudospectrum linear, min..max,
    // turned to the north frame by the heading used (bin k = k deg from north), the array frame without one
    spec_lobe(f, hdg, mn, mx, q.lobe.data());
    q.has_lobe = true;
    const size_t qb = q.bytes();
    std::lock_guard<std::mutex> lk(q_mu);
    if (qi.empty()) g_qi_bytes = 0;   // (taken whole by the worker - or a test's drain)
    while (!qi.empty() && (qi.size() >= IQUEUE_MAX || g_qi_bytes + qb > IQUEUE_MAX_BYTES)) {
        g_qi_bytes -= std::min(g_qi_bytes, qi.front().bytes());
        qi.pop_front();
        g_qi_lost++;
    }
    g_qi_bytes += qb;
    qi.push_back(std::move(q));
}

void set_ids_enabled(bool on) {
    if (g_ids_on.exchange(on) != on) {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
}
bool ids_enabled() { return g_ids_on.load(); }

void frame(const Frame& f) {
    if (!g_on.load(std::memory_order_relaxed) || !g_running.load(std::memory_order_relaxed)) return;
    if (!f.spec || f.n < 8 || !(f.res_deg > 0) || f.vfo < 0 || doa_is_calibrating()) return;
    // the lobe: the pseudospectrum linear, min..max, turned to the north
    // frame (bin k = compass k deg: the array sees it at heading - k); no
    // heading: the array frame in compass sense (k = 360 - the DoA angle)
    float mx, mn;
    int im;
    if (!spec_range(f, &im, &mx, &mn)) return;
    const bool north = f.heading && is_finite_value(f.hdg);
    const double hdg = north ? f.hdg : 0.0;
    QF q;
    q.vfo = f.vfo;
    q.freq = f.freq_hz;
    q.t_ms = f.t_ms;
    spec_lobe(f, hdg, mn, mx, q.lobe.data());
    const double peak = spec_peak(f, im, hdg);
    // the relative lobe (the array's front, clockwise: the lobe with no heading)
    if (north) {
        for (int k = 0; k < BINS; k++) {
            const double x = wrap360(-k) / f.res_deg;
            int i0 = static_cast<int>(x);
            const double fr = x - i0;
            i0 %= f.n;
            const double v = (f.spec[i0] * (1 - fr) + f.spec[(i0 + 1) % f.n] * fr - mn) / (mx - mn);
            q.raw[k] = static_cast<uint8_t>(std::lround(255 * std::clamp(v, 0.0, 1.0)));
        }
    } else {
        q.raw = q.lobe;
    }
    // every heading source of the moment (the bearing frames)
    frame_heads(f, north, &q.hb, &q.hg, &q.hc, &q.hf, &q.flags);
    q.conf = std::clamp(is_finite_value(f.conf) ? f.conf : 0.0f, 0.0f, 1.0f);
    const bool pos = (q.flags & F_POS) != 0;
    if (playback::active()) q.flags |= F_SANDBOX;
    // the frame's bearing sigma (as rdf_mapper's heat map): MUSIC / site + the heading source
    const double hs = f.fixed || f.manual ? 1.0 : f.compass ? 4.0 : 1.5 + 8.0 / std::max(f.spd, rdfmap::MIN_SPEED_MPS);
    q.sig = static_cast<float>(std::hypot(BASE_SIGMA_DEG, hs));
    q.lat = pos ? f.lat : NAN;
    q.lon = pos ? f.lon : NAN;
    q.hdg = north ? hdg : NAN;
    q.spd = f.spd;

    // the live waterfall's row (binary type 12 sub 2)
    std::string m;
    m.reserve(64 + BINS + 16);
    put<uint32_t>(m, BRG_HIST_BIN_TYPE);
    put<uint32_t>(m, 2);
    put<int32_t>(m, f.vfo);
    {
        std::lock_guard<std::mutex> lk(live_mu);
        const uint64_t seq = ++live_seq;
        put<uint32_t>(m, static_cast<uint32_t>(seq));
        put<double>(m, static_cast<double>(f.t_ms));
        put<double>(m, f.freq_hz);
        put<float>(m, static_cast<float>(peak));
        put<float>(m, q.conf);
        put<float>(m, north ? static_cast<float>(hdg) : NAN);
        put<uint32_t>(m, q.flags);
        put<double>(m, q.lat);
        put<double>(m, q.lon);
        m.append(reinterpret_cast<const char*>(q.lobe.data()), BINS);
        // protocol 3: the headings of the moment (the page turns the lobe for a frame)
        put<float>(m, static_cast<float>(q.hg));
        put<float>(m, static_cast<float>(q.hc));
        put<float>(m, static_cast<float>(q.hf));
        put<uint32_t>(m, static_cast<uint32_t>((q.hb & arch::HB_GPS ? 1 : 0) | (q.hb & arch::HB_GPS_OK ? 2 : 0) | (q.hb & arch::HB_CMP ? 4 : 0) |
                                               (q.hb & arch::HB_FIX ? 8 : 0)));
        LiveRing& L = live[f.vfo];
        if (std::fabs(L.freq - f.freq_hz) > RETUNE_HZ) L.rows.clear();   // another frequency: its own waterfall
        L.freq = f.freq_hz;
        L.rows.emplace_back(seq, std::move(m));
        while (L.rows.size() > LIVE_ROWS) L.rows.pop_front();
    }
    {
        std::lock_guard<std::mutex> lk(q_mu);
        if (qf.size() >= QUEUE_MAX) qf.pop_front();
        qf.push_back(q);
    }
}

bool enabled() { return g_on.load(); }

bool set_max_mb(double mb) {
    if (!is_finite_value(mb) || mb < MIN_MB || mb > MAX_MB) return false;
    g_mb = mb;
    g_mb_known = true;   // (the size check may run from now on)
    arch_wake();
    return true;
}
void limit_changed_from_page() {
    // a stricter limit applies after 10 min of running since the last change; until then, per limit, the looser of
    // the applied and the page's is in force (a change that deletes less acts at once; back to the applied ends it)
    {
        std::lock_guard<std::mutex> lk(g_gr_mu);
        const std::string now = limits_text();
        if (now == g_gr.applied || deletes_less(g_gr.applied, now)) {
            // (back to the applied limits, or limits that delete less in every respect: in force at once)
            g_gr.on = false;
            g_gr.pending.clear();
            g_gr.applied = now;
        } else {
            g_gr.on = true;
            g_gr.pending = now;
            g_gr.run_ms = 0;
            g_gr.last = steady_ms();
        }
        g_gr.dirty = true;
    }
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
    arch_wake();
}
bool set_arch_mb(double mb, bool from_page) {
    if (!is_finite_value(mb) || (mb != 0 && (mb < ARCH_MIN_MB || mb > ARCH_MAX_MB))) return false;
    const bool ch = g_arch_mb.exchange(mb) != mb;
    if (ch && from_page) limit_changed_from_page();
    if (ch) {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
    arch_wake();
    return true;
}
bool set_arch_days(int days, bool from_page) {
    if (days < 0 || days > ARCH_MAX_DAYS) return false;
    const bool ch = g_arch_days.exchange(days) != days;
    if (ch && from_page) limit_changed_from_page();
    if (ch) {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
    arch_wake();
    return true;
}
bool set_keep_h(int64_t h, bool from_page) {
    if (h < 0 || h > KEEP_MAX_H) return false;
    const bool ch = g_keep_h.exchange(h) != h;
    if (ch && from_page) limit_changed_from_page();
    if (ch) {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
    arch_wake();
    return true;
}
bool set_total_mb(double mb, bool from_page) {
    if (!is_finite_value(mb) || mb < TOTAL_MIN_MB || mb > TOTAL_MAX_MB) return false;
    const bool ch = g_total_mb.exchange(mb) != mb;
    if (ch && from_page) limit_changed_from_page();
    if (ch) {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
    arch_wake();
    return true;
}
double total_mb() { return g_total_mb.load(); }
int64_t keep_h() { return g_keep_h.load(); }
double arch_mb() { return g_arch_mb.load(); }
double max_mb() { return g_mb.load(); }
int arch_days() { return g_arch_days.load(); }
bool take_arch_changed() { return g_arch_changed.exchange(false); }
bool arch_list_request() {
    if (!g_running.load()) return false;   // (no archive thread: the caller answers from the list there is)
    g_list_asked = true;
    arch_post([] { answer_list_asked(); });
    return true;
}

std::string arch_path(const std::string& name) {
    const std::string n = arch::valid_name(name);
    if (n.empty()) return "";
    std::lock_guard<std::mutex> lk(SH().mu);
    for (const auto& f : SH().files)
        if (f.name == n) return arch::dir_path() + "/" + n;
    return "";
}

bool parse_day_ref(const std::string& ref, std::string* day, std::string* store) {
    const size_t at = ref.find('@');
    if (at == std::string::npos || at == 0 || at + 1 >= ref.size() || ref.size() > 96) return false;
    const std::string d = ref.substr(0, at), s = ref.substr(at + 1);
    if (d.size() > 16 || d.find_first_not_of("0123456789-") != std::string::npos) return false;
    if (s.size() > 64 || s.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string::npos) return false;
    if (day) *day = d;
    if (store) *store = s;
    return true;
}

std::vector<std::string> arch_names(const std::string& ref) {
    std::vector<std::string> out;
    std::string d, s;
    if (parse_day_ref(ref, &d, &s)) {
        std::lock_guard<std::mutex> lk(SH().mu);
        for (const auto& f : SH().files)   // (in seq order: the parts in recording order)
            if (f.ok && f.store == s && f.day == d) out.push_back(f.name);
        return out;
    }
    if (!arch_path(ref).empty()) out.push_back(arch::valid_name(ref));
    return out;
}

namespace {
// a day's files NOW (a fresh listing; seq order = the parts' recording order): false with
// *code 404 (none) or 500 (a file named for that day can't be read - it may be a part:
// the day is not taken without it) and *err
bool day_files_now(const std::string& day, const std::string& store, std::vector<arch::FileInfo>* out, int* code, std::string* err,
                   std::vector<std::string>* missing) {
    out->clear();
    bool complete = true;
    const std::string rec_store = arch::rec_copy().store;   // (round 8: of this store only the recorded parts count)
    // (round 9: a part of the day missing from the folder whose segments another file holds - a renamed part, a copy -
    // is no reason to refuse the day: they are read from there; one whose segments no file holds is)
    std::set<std::string> unprovided;
    {
        std::vector<arch::FileInfo> miss;
        rot::store_files(store, &miss);
        for (const auto& m : miss)
            if (m.missing) unprovided.insert(m.name);
    }
    for (auto& f : arch::list_files(&complete)) {
        if (f.missing && missing && f.store == store && f.day == day) {   // (round 9: a Delete of the day forgets it)
            missing->push_back(f.name);
            continue;
        }
        if (f.missing && !unprovided.count(f.name)) continue;
        // (a file that can't be read now and was known as a part of this day of this store: the day is not taken
        // without it; one never readable - junk, whatever its name - is no part of any day)
        // (a file never read here failing with a passing error, named for this day: it may be a part - try again)
        if (!f.ok && ((f.known && f.store == store && f.day == day && (f.recorded || rec_store != store)) || (!f.known && !f.damaged && f.name.compare(0, day.size(), day) == 0))) {
            *code = 500;
            *err = "a part of the day can't be read: " + bad_text(f);
            return false;
        }
        if (f.ok && f.store == store && f.day == day) out->push_back(std::move(f));
    }
    if (!complete) {
        *code = 500;
        *err = "the archive folder could not be listed - try again";
        return false;
    }
    if (out->empty() && !(missing && !missing->empty())) {
        *code = 404;
        *err = "no such archive day: " + day + "@" + store;
        return false;
    }
    // (round 8, K4: the readers' plan - a segment of the day read once)
    std::map<std::string, std::set<int64_t>> skip;
    for (const auto& f : rot::store_files(store)) skip[f.name] = f.skip;
    for (auto& f : *out) {
        const auto it = skip.find(f.name);
        if (it != skip.end()) f.skip = it->second;
    }
    return true;
}
}  // namespace

bool arch_snapshot(const std::string& name, SnapDone done) {
    // the copy on its own thread: SQLite's backup of the file, 1 MB a step.
    // Writers and copies of one file exclude each other (arch::File's
    // registry): a copy waits for a write in progress; the rotation never
    // waits for a copy (the file being copied is not appended to - the unit
    // goes into a new part); any other write (a repair, a frequency's
    // deletion) stops the copy within one step (503, try again)
    if (!g_running.load()) return false;
    const std::string path = arch_path(name);
    if (path.empty()) {
        done(404, "no such archive");
        return true;
    }
    static std::atomic<uint64_t> n{0};
    const std::string tmp = doa_recordings_dir() + "/bhx-arch-" + std::to_string(++n) + ".bha.tmp";   // (a crash leaves it: swept at the next start)
    std::error_code ec0;
    const int64_t sz0 = static_cast<int64_t>(std::filesystem::file_size(path, ec0));
    {
        std::lock_guard<std::mutex> lk(c_mu);
        int64_t held = 0;
        for (const auto& [p, b] : c_held) held += b;
        // (bounded: 8 waiting, and the copies' bytes at one time)
        if (c_jobs.size() >= 8 || (!ec0 && held + sz0 > COPY_HELD_MAX)) return false;
        c_jobs.push_back([path, tmp, done0 = std::move(done)] {
            // (fix round 2, G2: a throw before its answer - the download answered 500, the copy's bytes given back)
            bool said = false;
            auto done = [&said, &done0](int c, const std::string& m) {
                said = true;
                done0(c, m);
            };
            try {
                arch::crash_point("copy:job");   // (the test: a throw in the job - G2)
                std::error_code ec;
                const auto sz = std::filesystem::file_size(path, ec);
                if (ec) return done(404, "no such archive");
                // the copy never takes the disk under the reserve plus a rotation unit (the next unit's archive write)
                const double unit = g_arch_mb.load() > 0 ? std::min(rot::UNIT_MAX, rot::UNIT_FRAC * g_arch_mb.load() * 1e6) : rot::UNIT_MAX;
                const auto sp = std::filesystem::space(doa_recordings_dir(), ec);
                double avail = static_cast<double>(sp.available);
#ifdef BHIST_TEST
                if (g_test_avail) avail = static_cast<double>(g_test_avail());
#endif
                if (ec || avail < static_cast<double>(sz) + static_cast<double>(rot::RESERVE) + unit)
                    return done(507, "not enough disk space to copy the archive");
                {
                    std::lock_guard<std::mutex> lk2(c_mu);
                    c_held[tmp] = static_cast<int64_t>(sz);
                }
                std::filesystem::remove(tmp, ec);
                std::string e;
                bool cancelled = false;
                if (!arch::copy_archive(path, tmp, &e, &cancelled)) {
                    copy_release(tmp);
                    if (cancelled) return done(503, "busy: the archive was being changed - try again");
                    return done(500, "cannot copy the archive: " + e);
                }
                done(200, tmp);
            } catch (...) {
                if (!said) {
                    copy_release(tmp);
                    std::error_code ec;
                    std::filesystem::remove(tmp, ec);
                    done0(500, "cannot copy the archive: " + internal_words(std::current_exception()));
                }
                throw;
            }
        });
    }
    c_cv.notify_all();
    return true;
}
void copy_release(const std::string& path) {
    std::lock_guard<std::mutex> lk(c_mu);
    c_held.erase(path);
    c_cancel.erase(path);
}
void copy_on_cancel(const std::string& path, std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(c_mu);
    if (c_held.count(path)) c_cancel[path] = std::move(fn);
}
bool release_copies() {
    // held copies are not free space: under disk pressure they go first - those being made stop (their downloads
    // answer 503), those being sent end (the connection closed before the body's end: the client sees an error, never a
    // short file taken for whole); then their bytes are given back (at most 5 s waited)
    std::vector<std::function<void()>> fns;
    {
        std::lock_guard<std::mutex> lk(c_mu);
        if (c_held.empty()) return false;
        for (auto& [p, fn] : c_cancel) fns.push_back(fn);
    }
    arch::copies_cancel();
    for (auto& fn : fns) fn();
    for (int i = 0; i < 100; i++) {
        {
            std::lock_guard<std::mutex> lk(c_mu);
            if (c_held.empty()) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::cout << "Bearing history: the disk is nearly full - the archive downloads being prepared or sent were stopped" << std::endl;
    return true;
}
std::shared_ptr<void> copy_lease(const std::string& path) {
    return std::shared_ptr<void>(nullptr, [path](void*) { copy_release(path); });
}

std::string arch_list_message() {
    std::ostringstream o;
    std::lock_guard<std::mutex> lk(SH().mu);
    SH().arch_sent_ver = SH().arch_ver;
    o << "{\"brg_arch\":{\"ver\":" << SH().arch_ver << ",\"dir\":\"" << arch::DIR << "\",\"files\":[";
    bool first = true;
    uint64_t newest_ours = 0;
    for (const auto& f : SH().files)
        if (f.ok && f.store == SH().store) newest_ours = std::max<uint64_t>(newest_ours, static_cast<uint64_t>(f.seq));
    // a day of one store = its files of that day label, in seq order (part 1, 2, ...)
    struct Day {
        std::string ref, store, day;
        std::vector<std::string> names;
        int64_t t0 = 0, t1 = 0, bytes = 0, rows = 0, secs = 0, raw = 0;
        bool span = false, open = false;
    };
    std::vector<Day> days;
    std::map<std::string, size_t> day_ix;
    std::map<std::string, std::pair<int, int>> part_of;   // name -> (part, parts)
    for (const auto& f : SH().files) {   // (seq order)
        if ((!f.ok && !f.missing) || f.store.empty()) continue;   // (round 9: a missing part is in its day, 0 bytes)
        const std::string ref = f.day + "@" + f.store;
        auto it = day_ix.find(ref);
        if (it == day_ix.end()) {
            it = day_ix.emplace(ref, days.size()).first;
            days.push_back(Day{ref, f.store, f.day, {}, 0, 0, 0, 0, 0, 0, false, false});
        }
        Day& d = days[it->second];
        d.names.push_back(f.name);
        d.bytes += f.bytes;
        d.rows += f.recs;
        d.secs += f.secs;
        d.raw += f.raw;
        if (f.recs + f.secs + f.mins > 0) {
            d.t0 = d.span ? std::min(d.t0, f.t0) : f.t0;
            d.t1 = d.span ? std::max(d.t1, f.t1) : f.t1;
            d.span = true;
        }
        if (f.store == SH().store && static_cast<uint64_t>(f.seq) == newest_ours) d.open = true;
    }
    for (const auto& d : days)
        for (size_t i = 0; i < d.names.size(); i++) part_of[d.names[i]] = {static_cast<int>(i) + 1, static_cast<int>(d.names.size())};
    for (auto it = SH().files.rbegin(); it != SH().files.rend(); ++it) {   // newest first
        const auto& f = *it;
        const auto po = part_of.find(f.name);
        o << (first ? "" : ",") << "{\"name\":\"" << json_escape(f.name) << "\",\"day\":\"" << json_escape(f.day) << "\",\"seq\":" << f.seq
          << ",\"store\":\"" << json_escape(f.store) << "\",\"dayref\":\"" << (po != part_of.end() ? json_escape(f.day + "@" + f.store) : std::string())
          << "\",\"part\":" << (po != part_of.end() ? po->second.first : 0) << ",\"parts\":" << (po != part_of.end() ? po->second.second : 0)
          << ",\"t0\":" << f.t0 << ",\"t1\":" << f.t1 << ",\"bytes\":" << f.bytes << ",\"rows\":" << f.recs << ",\"secs\":" << f.secs
          << ",\"raw\":" << f.raw << ",\"tracks\":[";
        bool tf = true;
        for (const auto& t : f.tracks) {
            if (t.recs + t.secs == 0) continue;   // (a track with only minutes there: not listed, as before they were counted)
            o << (tf ? "" : ",") << "{\"track\":" << t.id << ",\"mhz\":" << num(t.freq_hz / 1e6, 4) << ",\"tid\":\"" << json_escape(t.tid)
              << "\",\"rows\":" << t.recs << ",\"secs\":" << t.secs << "}";
            tf = false;
        }
        const bool ours = f.ok && f.store == SH().store;
        o << "],\"open\":" << (ours && static_cast<uint64_t>(f.seq) == newest_ours ? "true" : "false") << ",\"ours\":" << (ours ? "true" : "false")
          << ",\"ok\":" << (f.ok ? "true" : "false") << ",\"err\":\"" << json_escape(file_err_text(f)) << "\",\"damaged\":" << (f.damaged ? "true" : "false") << (f.newer ? ",\"newer\":true" : "")
          << (f.copy_of.empty() ? std::string() : ",\"copy_of\":\"" + json_escape(f.copy_of) + "\"") << (f.copy_diff ? ",\"copy_diff\":true" : "")
          << (f.hand ? ",\"hand\":true" : "") << (f.recorded ? ",\"recorded\":true" : "") << (f.missing ? ",\"missing\":true" : "")
          << (f.replaced ? ",\"replaced\":" + std::to_string(f.lost.size()) : std::string()) << (f.bad_blocks ? ",\"bad_blocks\":" + std::to_string(f.bad_blocks) : std::string())
          << "}";
        first = false;
    }
    // the days, newest first (a day's files: part 1 first)
    o << "],\"days\":[";
    first = true;
    for (auto it = days.rbegin(); it != days.rend(); ++it) {
        const Day& d = *it;
        o << (first ? "" : ",") << "{\"ref\":\"" << json_escape(d.ref) << "\",\"store\":\"" << json_escape(d.store) << "\",\"day\":\"" << json_escape(d.day)
          << "\",\"ours\":" << (d.store == SH().store ? "true" : "false") << ",\"open\":" << (d.open ? "true" : "false") << ",\"parts\":" << d.names.size()
          << ",\"files\":[";
        for (size_t i = 0; i < d.names.size(); i++) o << (i ? "," : "") << "\"" << json_escape(d.names[i]) << "\"";
        o << "],\"t0\":" << d.t0 << ",\"t1\":" << d.t1 << ",\"bytes\":" << d.bytes << ",\"rows\":" << d.rows << ",\"secs\":" << d.secs << ",\"raw\":" << d.raw << "}";
        first = false;
    }
    o << "]}}";
    return o.str();
}

void arch_command(const std::string& cmd) {
    if (cmd.rfind("BRG_ARCH_DELETE:", 0) == 0) {
        std::string dd, ds;
        if (parse_day_ref(cmd.substr(16), &dd, &ds)) {
            // a whole day of one store: all its parts or none (refused with the reason)
            const std::string ref = cmd.substr(16);
            if (playback::active()) return set_last("BRG_ARCH_DELETE", false, "not while a playback runs");
            {
                std::lock_guard<std::mutex> lk(a_mu);
                if (a_jobs.size() >= 32) return set_last("BRG_ARCH_DELETE", false, "busy: try again");
            }
            // on the archive thread: never while a rotation writes one of its parts (the same thread)
            arch_post(or_fail("BRG_ARCH_DELETE", [ref, dd, ds] {
                std::vector<arch::FileInfo> files;
                int code = 0;
                std::string e;
                std::vector<std::string> gone;   // (round 9: its parts missing from the folder - forgotten with the rest)
                if (!day_files_now(dd, ds, &files, &code, &e, &gone)) return set_last("BRG_ARCH_DELETE", false, e + " (nothing deleted)");
                std::error_code ec;
                for (const auto& f : files)
                    if (!std::filesystem::exists(arch::dir_path() + "/" + f.name, ec))
                        return set_last("BRG_ARCH_DELETE", false, "no such archive: " + f.name + " (nothing deleted)");
                // (all or nothing where this receiver can know: a part its own export reads or a download copies -
                // on Windows such a part could not be removed; another program's handle can still stop it there)
                for (const auto& f : files)
                    if (exp_using(f.name) || arch::copying(f.name))
                        return set_last("BRG_ARCH_DELETE", false, f.name + " is in use by an export or download - nothing deleted, try again later");
                size_t n = 0;
                std::string fail;
                for (const auto& f : files) {   // (the oldest part first: a failure leaves the newest ones)
                    // (fix round 3, H3: a throw - the parts removed before it answered and published as any failure's)
                    try {
                        if (!arch::rec_journal(f.name)) {
                            fail = "cannot delete " + f.name + ": the archive folder cannot be written";
                            break;
                        }
                        if (!std::filesystem::remove(arch::dir_path() + "/" + f.name, ec)) {
                            fail = "cannot delete " + f.name + ": " + ec.message();
                            break;
                        }
                        n++;
                        arch::crash_point("archdel:part");   // (the test: a throw after a part's removal - H3)
                        arch::rec_forget(f.name);   // (not done: the journal forgets it at the next listing)
                    } catch (...) {
                        fail = "cannot delete " + f.name + ": " + internal_words(std::current_exception());
                        break;
                    }
                }
                if (fail.empty())
                    for (const auto& g : gone)
                        if (arch::rec_journal(g) && arch::rec_forget(g)) n++;
                if (n) {
                    std::cout << "Bearing history: archive day " << ref << " deleted (" << n << " file(s), from a page)" << std::endl;
                    on_worker([] { if (g_worker) g_worker->set_lost(); });
                    publish_files();
                    g_arch_changed = true;
                    arch_wake();   // (trimmed follows)
                }
                if (!fail.empty()) return set_last("BRG_ARCH_DELETE", false, fail + " (" + std::to_string(n) + " of " + std::to_string(files.size()) + " parts deleted)");
                set_last("BRG_ARCH_DELETE", true, ref + " deleted (" + std::to_string(n) + " part" + (n == 1 ? "" : "s") + ")");
            }));
            return;
        }
        const std::string name = arch::valid_name(cmd.substr(16));
        if (name.empty()) return set_last("BRG_ARCH_DELETE", false, "not an archive's name");
        if (playback::active()) return set_last("BRG_ARCH_DELETE", false, "not while a playback runs");
        {
            std::lock_guard<std::mutex> lk(a_mu);   // (a page can't grow the archive thread's queue without bound)
            if (a_jobs.size() >= 32) return set_last("BRG_ARCH_DELETE", false, "busy: try again");
        }
        // on the archive thread: never while a rotation writes (the same thread)
        arch_post(or_fail("BRG_ARCH_DELETE", [name] {
            const std::string path = arch_path(name);
            std::error_code ec;
            if (path.empty() || !std::filesystem::exists(path, ec)) {
                // (round 9: a recorded part missing from the folder - Delete forgets it)
                bool missing = false;
                for (const auto& f : arch::list_files())
                    if (f.name == name && f.missing) missing = true;
                if (missing && !arch::rec_journal(name))
                    return set_last("BRG_ARCH_DELETE", false, "cannot remove " + name + ": the archive folder cannot be written");
                if (missing && arch::rec_forget(name)) {
                    std::cout << "Bearing history: archive " << name << " (missing from the folder) forgotten (from a page)" << std::endl;
                    on_worker([] { if (g_worker) g_worker->set_lost(); });
                    publish_files();
                    g_arch_changed = true;
                    return set_last("BRG_ARCH_DELETE", true, name + " (missing from the folder) removed from the list");
                }
                return set_last("BRG_ARCH_DELETE", false, "no such archive: " + name);
            }
            if (!arch::rec_journal(name))   // (round 9: before the removal)
                return set_last("BRG_ARCH_DELETE", false, "cannot delete " + name + ": the archive folder cannot be written");
            if (!std::filesystem::remove(path, ec)) return set_last("BRG_ARCH_DELETE", false, "cannot delete " + name + ": " + ec.message());
            // (fix round 3, H3: removed - a throw after it still answers "deleted" and publishes; the journal forgets it)
            try {
                arch::crash_point("archdel:file");   // (the test: a throw after the removal - H3)
                arch::rec_forget(name);
            } catch (...) {
                std::cerr << "Bearing history: archive " << name << " deleted, its record not updated (" << internal_words(std::current_exception())
                          << "): the next listing forgets it" << std::endl;
            }
            std::cout << "Bearing history: archive " << name << " deleted (from a page)" << std::endl;
            on_worker([] { if (g_worker) g_worker->set_lost(); });
            publish_files();
            g_arch_changed = true;
            set_last("BRG_ARCH_DELETE", true, name + " deleted");
            arch_wake();   // (trimmed follows)
        }));
        return;
    }
    if (cmd.rfind("BRG_ARCH_EXPORT:", 0) == 0) {
        // BRG_ARCH_EXPORT:<name>:<csv|sqlite>[:<file>]
        const std::string a = cmd.substr(16);
        const size_t c1 = a.find(':');
        std::string dd, ds;
        const bool day = parse_day_ref(a.substr(0, c1), &dd, &ds);
        const std::string name = day ? a.substr(0, c1) : arch::valid_name(a.substr(0, c1));
        const size_t c2 = c1 == std::string::npos ? std::string::npos : a.find(':', c1 + 1);
        const std::string fmt = c1 == std::string::npos ? "" : a.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
        std::string file = c2 == std::string::npos ? "" : a.substr(c2 + 1);
        if (name.empty() || arch_names(name).empty()) return set_last("BRG_ARCH_EXPORT", false, day ? "no such archive day" : "no such archive");
        if (fmt != "csv" && fmt != "sqlite") return set_last("BRG_ARCH_EXPORT", false, "format must be csv or sqlite");
        if (file.empty())
            file = (day ? dd + "_" + ds.substr(0, 8) : name.substr(0, name.size() - std::strlen(arch::EXT))) + (fmt == "csv" ? ".csv" : ".sqlite");
        Span sp;
        sp.t0_ms = 0;
        sp.t1_ms = 4102444800000LL;
        sp.track = -1;
        sp.fmt = fmt == "csv" ? DoaFormat::CSV : DoaFormat::SQLITE;
        sp.arch = name;
        std::string err;
        const bool ok = export_file(sp, file, &err);
        set_last("BRG_ARCH_EXPORT", ok, ok ? "exporting " + name + " to " + doa_sanitize_filename(file) : err);
        return;
    }
    set_last(cmd.substr(0, cmd.find(':')), false, "unknown command");
}

bool id_handle_ok(const std::string& h) {
    int64_t tr = 0;
    std::string tid, pl;
    if (h.empty() || h.size() > 600) return false;
    return h[0] == 'X' ? bids::parse_xhandle(h, &pl, &tid) : bids::parse_handle(h, &tr, &tid) && !tid.empty();
}

bool parse_spans(const std::string& str, Span* sp, std::string* err) {
    sp->spans.clear();
    size_t p = 0;
    while (p < str.size()) {
        const size_t c = str.find(',', p);
        const std::string one = str.substr(p, c == std::string::npos ? std::string::npos : c - p);
        double a, b;
        char tail;
        if (std::sscanf(one.c_str(), "%lf-%lf%c", &a, &b, &tail) != 2 || !is_finite_value(a) || !is_finite_value(b) || a < 0 || b > 4102444800.0 || !(b > a)) {
            if (err) *err = "spans format: <a>-<b>,<a>-<b> (epoch s, b > a)";
            return false;
        }
        sp->spans.push_back({std::llround(a * 1000), std::llround(b * 1000)});
        if (sp->spans.size() > 64) {
            if (err) *err = "at most 64 spans";
            return false;
        }
        if (c == std::string::npos) break;
        p = c + 1;
    }
    return true;
}

namespace {
// the store's part of a delete (on the worker): vfo >= 0 that VFO's track, track > 0 that track, else every track;
// the tracks deleted into *trs. false: it did not run (no store, a playback, no such track)
bool delete_store_part(int vfo, int64_t track, std::vector<int64_t>* trsp) {
    std::vector<int64_t>& trs = *trsp;
    Worker* w = g_worker;
    if (!w || !w->db.db || playback::active()) return false;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        Shared& S = SH();
        if (track > 0) {
            if (!S.tracks.count(track)) return false;
            trs.push_back(track);
        } else if (vfo < 0) {
            for (const auto& [id, t] : S.tracks) trs.push_back(id);
        } else {
            auto it = S.vfo_track.find(vfo);
            if (it == S.vfo_track.end()) return false;
            trs.push_back(it->second);
        }
    }
    for (auto it = w->secs.begin(); it != w->secs.end();)
        it = std::find(trs.begin(), trs.end(), it->first.first) != trs.end() ? w->secs.erase(it) : std::next(it);
    for (auto it = w->mins.begin(); it != w->mins.end();)
        it = std::find(trs.begin(), trs.end(), it->first.first) != trs.end() ? w->mins.erase(it) : std::next(it);
    // (the IDs heard there go with it: their open pieces, their directory entries, their stored pieces)
    for (auto it = w->pieces.begin(); it != w->pieces.end();)
        if (std::find(trs.begin(), trs.end(), it->first.first) != trs.end()) {
            it->second.dirty = false;
            it = w->ids_erase(it, true);   // (deleted on purpose: nothing lost - its lobes neither, F6)
        } else {
            ++it;
        }
    for (auto it = w->dird.begin(); it != w->dird.end();)
        it = std::find(trs.begin(), trs.end(), it->first.first) != trs.end() ? w->dird.erase(it) : std::next(it);
    w->flush();
    w->db.exec("BEGIN");
    for (int64_t tr : trs) {
        const std::string id = std::to_string(tr);
        w->db.exec(("DELETE FROM secs WHERE track=" + id + "; DELETE FROM mins WHERE track=" + id + "; DELETE FROM recs WHERE track=" + id +
                    "; DELETE FROM idp WHERE track=" + id + "; DELETE FROM ids WHERE track=" + id)
                       .c_str());
    }
    w->lanes_drop(trs);   // (lanes by decimator: the runs on those tracks)
    w->db.exec("COMMIT");
    {
        // (the earlier frequencies: none of their rows in the store any more - a scan running keeps them out. After
        // the flush above, which notes the tracks of the rows it writes - closed rows of these tracks among them)
        std::lock_guard<std::mutex> lk(SH().mu);
        Shared& S = SH();
        for (int64_t tr : trs) {
            S.st_has.erase(tr);
            S.st_add.erase(tr);
            if (S.st_scanning) S.st_del.insert(tr);
        }
        mark_changed();
    }
    w->stats();
    return true;
}
// ---- a recording deleted (bearing_recs.hpp; 2026-12-18, in steps since round 4) ------------------------------------
// The seconds [a, b) of every track. A second belongs to the recording its start is in (recordings begin on a whole
// second): its secs / recs rows go; a minute wholly inside goes, a minute across an edge is made again from the
// seconds it keeps (its histogram from their lobes - an approximation of the frames' sum: the per-frame weights are
// not stored per second; the other bearing frames' histograms scaled by the frames kept); an ID piece across an edge
// keeps the points outside; lanes' runs are cut at the edges; the IDs directory follows. The caller makes sure the
// recording ended long enough ago (brec's settle time) that nothing of it is still open in memory.
// In STEPS (round 4, the review's V1): the job runs on the archive thread and hands the worker one step at a time -
// one transaction of at most about DEL_STEP_MS of work - so the worker serves its frames, flushes and the pages'
// questions between steps, and the audio writer (which waits for the worker's tracks) never waits on a delete. The
// directory's reads (one pass over each track's pieces) are on a read-only connection of the job's own. Every step is
// complete when it commits, and a step done again does nothing twice (the points an ID lost are counted into del_ids
// in the step that takes them; the directory step consumes them): a delete cut off anywhere (a stop, a crash, a
// failure) is done again from its start and goes on from what the store holds.
constexpr int64_t DEL_STEP_MS = 100;
constexpr int DEL_BATCH = 250;
// (round 4, V2) A disk too full to record (less than the audio's 100 MiB reserve free): the delete goes in small
// steps - one batch each, and after each some freed pages given back and the WAL checkpointed (the next step writes
// over it, not after it) - so it needs little more room than the WAL already has (+ the marks' reserve) and frees room
// as it goes
constexpr int64_t DEL_TIGHT_BYTES = 100LL << 20;
std::atomic<bool> g_del_tight{false};
std::atomic<int64_t> g_del_longest{0};   // the longest worker step of the delete running (ms)
std::atomic<const char*> g_del_step{""}, g_del_longest_what{""};   // (the step running; the longest one's kind - the log line)
struct DelJob {                          // (a step posted before a stop may run after the job left: shared)
    int64_t a = 0, b = 0;
    bool first = true;
    bool changed = false;                // this run removed something (a step committed a change)
    bool begun = false;                  // (round 5, N1) a run before this one began removing (its mark in meta)
    bool marked = false;                 // this run wrote the mark
    int64_t ct = INT64_MIN, ctr = INT64_MIN, ck = INT64_MIN;   // the pieces' cursor (t, track, k)
    int pct = 0;
};
// a failure in a person's words: the cause SQLite gives (read before any ROLLBACK)
std::string db_words(sqlite3* db) {
    const int rc = db ? sqlite3_errcode(db) & 0xff : SQLITE_ERROR;
    if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) return "the bearing store is in use by another program (locked)";
    if (rc == SQLITE_FULL) return "the disk is full - free some room, then Delete";
    if (rc == SQLITE_IOERR) return "the disk could not be written (an I/O error)";
    if (rc == SQLITE_READONLY) return "the bearing store cannot be written (read-only) - make it and its folder writable, then Delete";
    if (rc == SQLITE_CORRUPT || rc == SQLITE_NOTADB) return "the bearing store is damaged";
    return std::string("the bearing store could not be changed (") + (db ? sqlite3_errmsg(db) : "not open") + ")";
}
// A failure's words are taken when it happens: a later reset / finalize of a statement that ran sets the
// connection's error back to "not an error". The first failure of a step is kept (this thread's), del_end reports it
thread_local std::string t_del_err;
bool del_cap(sqlite3* db) {
    if (t_del_err.empty()) t_del_err = db_words(db);
    return false;
}
// a statement stepped to its end; false (its words kept) if it failed
bool del_done(sqlite3_stmt* q) { return sqlite3_step(q) == SQLITE_DONE || del_cap(sqlite3_db_handle(q)); }
void del_took(std::chrono::steady_clock::time_point t0) {
    const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    int64_t m = g_del_longest.load();
    while (ms > m && !g_del_longest.compare_exchange_weak(m, ms)) {
    }
    if (ms > m) g_del_longest_what = g_del_step.load();
}
// (a step waits for another program's lock DEL_BUSY_MS at most - then it fails, the worker goes on - not the worker's
// own wait of seconds)
constexpr int DEL_BUSY_MS = 100, WORKER_BUSY_MS = 2000;   // (WORKER_BUSY_MS: Db::open's)
struct DelBusy {
    sqlite3* db;
    explicit DelBusy(sqlite3* d) : db(d) { sqlite3_busy_timeout(db, DEL_BUSY_MS); }
    ~DelBusy() { sqlite3_busy_timeout(db, WORKER_BUSY_MS); }
};
bool del_late(std::chrono::steady_clock::time_point t0) {
    return g_del_tight.load() || std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(DEL_STEP_MS);
}
// the worker if a step may run now (nullptr: not now - not open yet, a playback: the job waits)
Worker* del_worker() {
    Worker* w = g_worker;
    return w && w->db.db && g_db_ready.load() && !playback::active() ? w : nullptr;
}
// a step's end: COMMIT, or the cause and a ROLLBACK. The step's code (r) or -1
int del_end(sqlite3* db, bool ok, int r, int64_t c0, DelJob& j, std::string* err, std::chrono::steady_clock::time_point t0) {
    if (ok) ok = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK || del_cap(db);
    if (!ok) {
        *err = t_del_err.empty() ? db_words(db) : t_del_err;
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    } else if (sqlite3_total_changes(db) != c0) {
        j.changed = true;
    }
    t_del_err.clear();
    del_took(t0);
    return ok ? r : -1;
}
// The step's codes: 1 more to do, 0 done, -1 failed (*err), 2 not now.
// rows: the secs, recs and the minutes wholly inside, from the span's start, DEL_BATCH at a time
int del_rows_step(DelJob& j, std::string* err) {
    Worker* w = del_worker();
    if (!w) return 2;
    const DelBusy busy(w->db.db);
    const auto t0 = std::chrono::steady_clock::now();
    g_del_step = "rows";
    if (j.first) {
        j.first = false;
        // (defensive: an open second of the span - none once settled; the worker writes the rest itself, as always)
        for (auto it = w->secs.begin(); it != w->secs.end();)
            it = it->first.second >= j.a && it->first.second < j.b ? w->secs.erase(it) : std::next(it);
    }
    sqlite3* db = w->db.db;
    const int64_t c0 = sqlite3_total_changes(db);
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
        *err = db_words(db);
        del_took(t0);
        return -1;
    }
    struct T {
        const char *sel, *del;
        int64_t lo, hi;
    };
    const T ts[3] = {{"SELECT t, track FROM secs WHERE t >= ?1 AND t < ?2 ORDER BY t, track LIMIT ?3", "DELETE FROM secs WHERE t = ?1 AND track = ?2", j.a, j.b},
                     {"SELECT t, track FROM recs WHERE t >= ?1 AND t < ?2 ORDER BY t, track LIMIT ?3", "DELETE FROM recs WHERE t = ?1 AND track = ?2", j.a * 1000, j.b * 1000},
                     {"SELECT t, track FROM mins WHERE t >= ?1 AND t < ?2 ORDER BY t, track LIMIT ?3", "DELETE FROM mins WHERE t = ?1 AND track = ?2", j.a, j.b - 59}};
    bool ok = true, more = false;
    for (int i = 0; i < 3 && ok && !more; i++) {
        sqlite3_stmt *sel = nullptr, *del = nullptr;
        ok = sqlite3_prepare_v2(db, ts[i].sel, -1, &sel, nullptr) == SQLITE_OK && sqlite3_prepare_v2(db, ts[i].del, -1, &del, nullptr) == SQLITE_OK;
        while (ok) {
            std::vector<std::pair<int64_t, int64_t>> keys;
            sqlite3_bind_int64(sel, 1, ts[i].lo);
            sqlite3_bind_int64(sel, 2, ts[i].hi);
            sqlite3_bind_int(sel, 3, DEL_BATCH);
            int rc;
            while ((rc = sqlite3_step(sel)) == SQLITE_ROW) keys.push_back({sqlite3_column_int64(sel, 0), sqlite3_column_int64(sel, 1)});
            sqlite3_reset(sel);
            ok = rc == SQLITE_DONE || del_cap(sqlite3_db_handle(sel));
            if (!ok || keys.empty()) break;
            bool cut = false;   // (the time looked at after each row too: a slow disk or a busy CPU ends the step mid-batch)
            for (const auto& [t, tr] : keys) {
                sqlite3_reset(del);
                sqlite3_bind_int64(del, 1, t);
                sqlite3_bind_int64(del, 2, tr);
                if (!del_done(del)) {
                    ok = false;
                    break;
                }
                if (std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(DEL_STEP_MS)) {
                    cut = true;
                    break;
                }
            }
            if (cut && ok) {
                more = true;
                break;
            }
            // (the rows' share of the job: 0 - 35 %, the seconds' time through the span)
            if (i == 0 && j.b > j.a) j.pct = static_cast<int>(std::clamp<int64_t>((keys.back().first - j.a) * 33 / (j.b - j.a), 0, 33));
            if (del_late(t0)) {
                more = true;
                break;
            }
        }
        if (sel) sqlite3_finalize(sel);
        if (del) sqlite3_finalize(del);
    }
    return del_end(db, ok, more ? 1 : 0, c0, j, err, t0);
}
// edges: the minutes across an edge made again from the seconds they keep (one with none left goes). Done again it
// writes the same rows (the frames kept / the old row's frames is then 1). One transaction: a few rows per track
// (round 5, N5) the seconds the archives keep of an edge minute (outside the span; a minute the rotation split - its
// first seconds archived, the rest and its row in the store): by (track, minute)
using EdgeSecs = std::map<std::pair<int64_t, int64_t>, std::vector<arch::SecRow>>;
int del_edges_step(DelJob& j, const EdgeSecs& ext, std::string* err) {
    Worker* w = del_worker();
    if (!w) return 2;
    const DelBusy busy(w->db.db);
    const auto t0 = std::chrono::steady_clock::now();
    g_del_step = "edges";
    sqlite3* db = w->db.db;
    auto X = [db](const char* sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
    const int64_t c0 = sqlite3_total_changes(db);
    if (!X("BEGIN IMMEDIATE")) {
        *err = db_words(db);
        del_took(t0);
        return -1;
    }
    bool ok = true;
    struct EdgeMin {
        int64_t track, t;
    };
    std::vector<EdgeMin> edges;
    {
        sqlite3_stmt* q = nullptr;
        const std::string sql = "SELECT track, t FROM mins WHERE (t >= " + std::to_string(j.a - 59) + " AND t < " + std::to_string(j.a) + ") OR (t >= " +
                                std::to_string(j.b - 59) + " AND t < " + std::to_string(j.b) + ")";
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &q, nullptr) == SQLITE_OK)
            while (sqlite3_step(q) == SQLITE_ROW) edges.push_back({sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1)});
        else
            ok = false;
        if (q) sqlite3_finalize(q);
    }
    // the edge minutes made again from the seconds they keep - the store's and the archives'
    for (const auto& e : edges) {
        if (!ok) break;
        const std::string T = std::to_string(e.t), TR = std::to_string(e.track);
        const auto xi = ext.find({e.track, e.t});
        const std::vector<arch::SecRow>* xs = xi != ext.end() ? &xi->second : nullptr;
        int64_t left = xs ? static_cast<int64_t>(xs->size()) : 0;
        {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db, ("SELECT COUNT(*) FROM secs WHERE track = " + TR + " AND t >= " + T + " AND t < " + T + " + 60").c_str(), -1, &q, nullptr) == SQLITE_OK &&
                sqlite3_step(q) == SQLITE_ROW)
                left = sqlite3_column_int64(q, 0);
            if (q) sqlite3_finalize(q);
        }
        if (!left) {
            ok = X(("DELETE FROM mins WHERE track = " + TR + " AND t = " + T).c_str());
            continue;
        }
        Min m;
        auto add = [&m](const arch::SecRow& x) {
            m.nsec++;
            if (x.nf > 0) m.non++;
            m.nfr += x.nf;
            if (x.snr != arch::NONE) m.snr = std::max(m.snr, x.snr);
            if (x.nf > 0 && x.lobe.size() == static_cast<size_t>(BINS)) {
                float tot = 0;
                for (uint8_t v : x.lobe) tot += v;
                const double c = (x.conf == arch::NONE ? 255 : x.conf) / 255.0 * x.nf;
                if (tot > 0)
                    for (int k = 0; k < BINS; k++) m.hist[k] += static_cast<float>(c * x.lobe[k] / tot);
            }
        };
        if (xs)
            for (const auto& x : *xs) add(x);
        sqlite3_stmt* q = nullptr;
        const std::string sql = std::string("SELECT ") + rot::SECS_COLS + " FROM secs WHERE track = " + TR + " AND t >= " + T + " AND t < " + T + " + 60";
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &q, nullptr) == SQLITE_OK) {
            arch::SecRow x;
            while (sqlite3_step(q) == SQLITE_ROW) {
                if (!rot::read_sec(q, &x)) x.lobe.clear();
                add(x);
            }
        } else {
            ok = false;
        }
        if (q) sqlite3_finalize(q);
        if (!ok) break;
        // the old row's other frames, scaled by the frames kept
        q = nullptr;
        if (sqlite3_prepare_v2(db, ("SELECT nfr, hraw, hgps, hcmp, hfix, ngps, ncmp, nfix, k FROM mins WHERE track = " + TR + " AND t = " + T).c_str(), -1, &q, nullptr) != SQLITE_OK ||
            sqlite3_step(q) != SQLITE_ROW) {
            if (q) sqlite3_finalize(q);
            continue;
        }
        const int onfr = sqlite3_column_int(q, 0);
        const double f = onfr > 0 ? std::min(1.0, static_cast<double>(m.nfr) / onfr) : 0.0;
        auto dec = [&](int c, std::array<float, BINS>& h) {
            uint8_t u[BINS];
            if (sqlite3_column_type(q, c) == SQLITE_NULL || !inflate_bytes(sqlite3_column_blob(q, c), sqlite3_column_bytes(q, c), u, BINS)) return false;
            for (int i = 0; i < BINS; i++) h[i] = static_cast<float>((std::exp2(u[i] / HIST_K) - 1) / HIST_S * f);
            return true;
        };
        const bool hr = dec(1, m.hraw), hg = dec(2, m.hgps), hc = dec(3, m.hcmp), hf = dec(4, m.hfix);
        m.ngps = static_cast<int>(std::lround(sqlite3_column_int(q, 5) * f));
        m.ncmp = static_cast<int>(std::lround(sqlite3_column_int(q, 6) * f));
        m.nfix = static_cast<int>(std::lround(sqlite3_column_int(q, 7) * f));
        const int64_t k = sqlite3_column_int64(q, 8);
        sqlite3_finalize(q);
        auto enc = [](const std::array<float, BINS>& h) {
            uint8_t u[BINS];
            for (int i = 0; i < BINS; i++) u[i] = static_cast<uint8_t>(std::clamp(std::lround(HIST_K * std::log2(1 + HIST_S * std::max(0.0f, h[i]))), 0L, 255L));
            std::string z = deflate_bytes(u, BINS);
            if (z.empty() || z.size() >= static_cast<size_t>(BINS)) z.assign(reinterpret_cast<const char*>(u), BINS);
            return z;
        };
        q = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE mins SET nsec=?, non=?, nfr=?, snr=?, hist=?, hraw=?, hgps=?, hcmp=?, hfix=?, ngps=?, ncmp=?, nfix=?, k=? WHERE track=? AND t=?", -1, &q,
                               nullptr) == SQLITE_OK) {
            sqlite3_bind_int(q, 1, m.nsec);
            sqlite3_bind_int(q, 2, m.non);
            sqlite3_bind_int(q, 3, m.nfr);
            if (m.snr > -128) sqlite3_bind_int(q, 4, m.snr);
            else sqlite3_bind_null(q, 4);
            const std::string z = enc(m.hist), zr = hr && m.nfr > 0 ? enc(m.hraw) : "", zg = hg && m.ngps > 0 ? enc(m.hgps) : "", zc = hc && m.ncmp > 0 ? enc(m.hcmp) : "",
                              zf = hf && m.nfix > 0 ? enc(m.hfix) : "";
            sqlite3_bind_blob(q, 5, z.data(), static_cast<int>(z.size()), SQLITE_TRANSIENT);
            int c = 6;
            for (const std::string* x : {&zr, &zg, &zc, &zf}) {
                if (x->empty()) sqlite3_bind_null(q, c);
                else sqlite3_bind_blob(q, c, x->data(), static_cast<int>(x->size()), SQLITE_TRANSIENT);
                c++;
            }
            sqlite3_bind_int(q, 10, m.ngps);
            sqlite3_bind_int(q, 11, m.ncmp);
            sqlite3_bind_int(q, 12, m.nfix);
            sqlite3_bind_int64(q, 13, k);
            sqlite3_bind_int64(q, 14, e.track);
            sqlite3_bind_int64(q, 15, e.t);
            ok = del_done(q);
        } else {
            ok = false;
        }
        if (q) sqlite3_finalize(q);
    }
    return del_end(db, ok, 0, c0, j, err, t0);
}
// pieces: the IDs' pieces of the span from the cursor (t, track, k): one wholly inside goes, one across an edge keeps
// the points outside; the points each (track, ID) lost are added to del_ids in the same transaction
int del_pieces_step(DelJob& j, std::string* err) {
    Worker* w = del_worker();
    if (!w) return 2;
    const DelBusy busy(w->db.db);
    const auto t0 = std::chrono::steady_clock::now();
    g_del_step = "pieces";
    sqlite3* db = w->db.db;
    auto col_blob = [](sqlite3_stmt* q, int c) {
        const void* d = sqlite3_column_blob(q, c);
        return d ? std::string(static_cast<const char*>(d), static_cast<size_t>(sqlite3_column_bytes(q, c))) : std::string();
    };
    const int64_t c0 = sqlite3_total_changes(db);
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
        *err = db_words(db);
        del_took(t0);
        return -1;
    }
    sqlite3_stmt *sel = nullptr, *del = nullptr, *upd = nullptr, *cnt = nullptr, *cb = nullptr;
    // (the lobe per ID: a piece's lobes lose the seconds its points lose - the row's lb rewritten with it)
    bool ok = sqlite3_prepare_v2(db, "SELECT rowid, t, track, k, hd, pts, lb FROM idp WHERE (t, track, k) > (?1, ?2, ?3) AND t < ?4 ORDER BY t, track, k LIMIT 64", -1, &sel,
                                 nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "DELETE FROM idp WHERE rowid = ?", -1, &del, nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "UPDATE idp SET n = ?, hd = ?, pts = ?, lb = ? WHERE rowid = ?", -1, &upd, nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "INSERT INTO del_ids(track, tid, a, b, n) VALUES(?,?,?,?,?) ON CONFLICT(track, tid, a, b) DO UPDATE SET n = n + excluded.n", -1, &cnt,
                                 nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "UPDATE chunks SET bytes = MAX(0, bytes - ?) WHERE k = ?", -1, &cb, nullptr) == SQLITE_OK;
    // (fix round 1, F4: the chunk's bytes follow its rows - a row cut or deleted gives back what it held, its lobes too)
    auto give_back = [&](int64_t k, int64_t n) {
        if (!ok || n == 0) return;
        sqlite3_reset(cb);
        sqlite3_bind_int64(cb, 1, n);
        sqlite3_bind_int64(cb, 2, k);
        ok = del_done(cb);
    };
    if (j.ct == INT64_MIN) j.ct = j.a - 60;   // (a piece's minute [t, t + 60) - one starting from a - 59 may hold points of the span)
    bool more = false;
    struct P {
        int64_t rowid, t, track, k;
        std::string hd, pts, lb;
    };
    while (ok) {
        std::vector<P> ps;
        sqlite3_bind_int64(sel, 1, j.ct);
        sqlite3_bind_int64(sel, 2, j.ctr);
        sqlite3_bind_int64(sel, 3, j.ck);
        sqlite3_bind_int64(sel, 4, j.b);
        int rc;
        while ((rc = sqlite3_step(sel)) == SQLITE_ROW)
            ps.push_back({sqlite3_column_int64(sel, 0), sqlite3_column_int64(sel, 1), sqlite3_column_int64(sel, 2), sqlite3_column_int64(sel, 3), col_blob(sel, 4), col_blob(sel, 5),
                          col_blob(sel, 6)});
        sqlite3_reset(sel);
        ok = rc == SQLITE_DONE || del_cap(sqlite3_db_handle(sel));
        if (!ok || ps.empty()) break;
        for (auto& x : ps) {
            if (!ok) break;
            j.ct = x.t;
            j.ctr = x.track;
            j.ck = x.k;
            bids::DPiece d;
            if (!bids::dec_head(x.hd.data(), x.hd.size(), &d) || !bids::dec_pts(x.pts.data(), x.pts.size(), &d)) {
                // (a piece that does not decode: wholly inside goes, across an edge stays)
                if (x.t >= j.a && x.t + 59 < j.b) {
                    sqlite3_reset(del);
                    sqlite3_bind_int64(del, 1, x.rowid);
                    ok = del_done(del);
                    give_back(x.k, static_cast<int64_t>(x.hd.size() + x.pts.size() + x.lb.size()) + 60);
                }
                continue;
            }
            int np = 0;
            bool cut = false;
            std::vector<bids::DId> keep;
            for (auto& id : d.ids) {
                const size_t n0 = id.pts.size();
                id.pts.erase(std::remove_if(id.pts.begin(), id.pts.end(), [&](const bids::DPt& p) { return x.t + p.sec >= j.a && x.t + p.sec < j.b; }), id.pts.end());
                if (n0 != id.pts.size() && ok) {
                    cut = true;
                    sqlite3_reset(cnt);
                    sqlite3_bind_int64(cnt, 1, x.track);
                    sqlite3_bind_text(cnt, 2, id.tid.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int64(cnt, 3, j.a);
                    sqlite3_bind_int64(cnt, 4, j.b);
                    sqlite3_bind_int64(cnt, 5, static_cast<int64_t>(n0 - id.pts.size()));
                    ok = del_done(cnt);
                }
                if (!id.pts.empty()) {
                    np += static_cast<int>(id.pts.size());
                    keep.push_back(std::move(id));
                }
            }
            if (!ok || !cut) continue;   // (nothing of the span in it: as it was)
            if (keep.empty()) {
                sqlite3_reset(del);
                sqlite3_bind_int64(del, 1, x.rowid);
                ok = del_done(del);
                give_back(x.k, static_cast<int64_t>(x.hd.size() + x.pts.size() + x.lb.size()) + 60);
                continue;
            }
            d.ids = std::move(keep);
            bids::summarize(&d);
            // (its lobes: only those of the points kept - a lobe blob that does not decode goes whole)
            if (!x.lb.empty() && !bids::dec_lobes(x.lb.data(), x.lb.size(), &d))
                for (auto& id : d.ids) id.lobes.clear();
            const std::string zh = bids::enc_head(d), zp = bids::enc_pts(d), zl = bids::enc_lobes(d);
            sqlite3_reset(upd);
            sqlite3_bind_int(upd, 1, np);
            sqlite3_bind_blob(upd, 2, zh.data(), static_cast<int>(zh.size()), SQLITE_TRANSIENT);
            sqlite3_bind_blob(upd, 3, zp.data(), static_cast<int>(zp.size()), SQLITE_TRANSIENT);
            if (zl.empty()) sqlite3_bind_null(upd, 4);
            else sqlite3_bind_blob(upd, 4, zl.data(), static_cast<int>(zl.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(upd, 5, x.rowid);
            ok = del_done(upd);
            give_back(x.k, static_cast<int64_t>(x.hd.size() + x.pts.size() + x.lb.size()) - static_cast<int64_t>(zh.size() + zp.size() + zl.size()));
        }
        if (j.b > j.a) j.pct = 36 + static_cast<int>(std::clamp<int64_t>((j.ct - j.a) * 18 / (j.b - j.a), 0, 18));
        if (ok && del_late(t0)) {
            more = true;
            break;
        }
    }
    for (sqlite3_stmt* q : {sel, del, upd, cnt, cb})
        if (q) sqlite3_finalize(q);
    return del_end(db, ok, more ? 1 : 0, c0, j, err, t0);
}
// the directory (round 5, N2: counted again from what is kept): per track in del_ids - the IDs the span's pieces
// lost points of, in the store and in the archives' ID blocks it removed - in ONE read transaction on the job's
// read-only connection: their entries as they are, and their points, first and last point counted again from every
// piece the store keeps (one pass over the track's pieces) and every piece of this store's archive files the readers
// take (the same rule: an archive's copy of pieces the store still holds is not counted twice). Then on the worker
// short transactions: an entry set to the count kept - what the worker wrote since the read (a later point of an ID
// heard now) is kept on top: its count grows by what the read's entry did not have, a later last point stays - an
// entry with no point left removed, the ID's del_ids rows removed with it
struct DirFix {
    std::string tid;
    std::vector<std::pair<int64_t, int64_t>> keys;   // its del_ids rows (a, b)
    bool had = false;                                // the entry, at the read
    int64_t sf = 0, sl = 0, sn = 0;                  // ... its first, last, count then
    int64_t n = 0, f = INT64_MAX, l = INT64_MIN;     // what is kept: count, first, last point
};
bool del_dir_read(sqlite3* ro, int64_t track, std::vector<DirFix>* v, std::string* err) {
    v->clear();
    if (sqlite3_exec(ro, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) {
        *err = db_words(ro);
        return false;
    }
    std::map<std::string, size_t> at;
    sqlite3_stmt* q = nullptr;
    bool ok = sqlite3_prepare_v2(ro, "SELECT tid, a, b FROM del_ids WHERE track = ? ORDER BY tid, a", -1, &q, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(q, 1, track);
        int rc;
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            const unsigned char* s = sqlite3_column_text(q, 0);
            const std::string tid = s ? reinterpret_cast<const char*>(s) : "";
            auto it = at.find(tid);
            if (it == at.end()) {
                it = at.emplace(tid, v->size()).first;
                v->push_back(DirFix{});
                v->back().tid = tid;
            }
            (*v)[it->second].keys.push_back({sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2)});
        }
        ok = rc == SQLITE_DONE || del_cap(ro);
    }
    if (q) sqlite3_finalize(q);
    q = nullptr;
    ok = ok && sqlite3_prepare_v2(ro, "SELECT first_s, last_s, npts FROM ids WHERE track = ? AND tid = ?", -1, &q, nullptr) == SQLITE_OK;
    for (size_t i = 0; ok && i < v->size(); i++) {
        DirFix& x = (*v)[i];
        sqlite3_reset(q);
        sqlite3_bind_int64(q, 1, track);
        sqlite3_bind_text(q, 2, x.tid.c_str(), -1, SQLITE_TRANSIENT);
        const int rc = sqlite3_step(q);
        if (rc == SQLITE_ROW) {
            x.had = true;
            x.sf = sqlite3_column_int64(q, 0);
            x.sl = sqlite3_column_int64(q, 1);
            x.sn = sqlite3_column_int64(q, 2);
        } else if (rc != SQLITE_DONE) {
            ok = del_cap(ro);
        }
    }
    if (q) sqlite3_finalize(q);
    q = nullptr;
    auto count = [&](const bids::DPiece& d, int64_t t) {
        for (const auto& id : d.ids) {
            const auto it = at.find(id.tid);
            if (it == at.end() || id.npts <= 0) continue;
            DirFix& f = (*v)[it->second];
            f.n += id.npts;
            f.f = std::min(f.f, t + id.f);
            f.l = std::max(f.l, t + id.l);
        }
    };
    // the store's pieces of the track
    ok = ok && sqlite3_prepare_v2(ro, "SELECT t, hd FROM idp WHERE track = ?", -1, &q, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(q, 1, track);
        int rc;
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            bids::DPiece d;
            const void* hd = sqlite3_column_blob(q, 1);
            if (!hd || !bids::dec_head(hd, static_cast<size_t>(sqlite3_column_bytes(q, 1)), &d)) continue;
            count(d, sqlite3_column_int64(q, 0));
        }
        ok = rc == SQLITE_DONE || del_cap(ro);
    }
    if (q) sqlite3_finalize(q);
    // this store's archives: the track's ID blocks as the readers take them (the store's state of this snapshot)
    if (ok && !v->empty()) {
        const Seen seen = seen_of(ro);
        std::vector<arch::FileInfo> miss;
        bool complete = true;
        const std::vector<arch::FileInfo> files = store_files_q(seen, &miss, &complete);
        // (round 6, F1) a file of the store not readable, or the folder not listed to its end: the count would be short -
        // the directory is not written (an entry whose points are all in that file would be removed, its label lost)
        if (!complete) {
            *err = "the archive folder could not be read - make it readable, then Delete";
            ok = false;
        } else if (!miss.empty()) {
            *err = "the archive file " + miss.front().name + " cannot be read" + (miss.front().err.empty() ? std::string() : " (" + miss.front().err + ")") +
                   " - make it readable or put it back, then Delete";
            ok = false;
        }
        std::string data;
        std::vector<bids::ArchPiece> pv;
        for (const auto& fi : files) {
            if (!ok || g_stop.load()) break;
            if (fi.idblks <= 0) continue;
            arch::File af;
            std::string e;
            if (!af.open(arch::dir_path() + "/" + fi.name, true, &e)) {
                *err = "the archive file " + fi.name + " could not be read (" + e + ")";
                ok = false;
                break;
            }
            af.set_skip(fi.skip);
            std::vector<arch::File::Block> bl;
            if (!af.id_blocks(track, INT64_MIN, INT64_MAX, &bl)) {
                *err = "the archive file " + fi.name + " could not be read";
                ok = false;
                break;
            }
            for (const auto& b : bl) {
                if (b.track != track || !seen.ok(fi, b)) continue;
                // (round 6, F1: a block not readable - the count would be short: not written)
                if (!af.id_block_data(b.id, &data) || !bids::dec_block(data.data(), data.size(), &pv)) {
                    *err = "the archive file " + fi.name + " is damaged - delete it or put a good copy back, then Delete";
                    ok = false;
                    break;
                }
                for (const auto& a : pv) {
                    bids::DPiece d;
                    if (bids::dec_head(a.head.data(), a.head.size(), &d)) count(d, a.t0);
                }
            }
        }
    }
    sqlite3_exec(ro, "COMMIT", nullptr, nullptr, nullptr);
    if (!ok && err->empty()) *err = t_del_err.empty() ? db_words(ro) : t_del_err;
    t_del_err.clear();
    return ok;
}
int del_dir_write(DelJob& j, int64_t track, const std::vector<DirFix>& v, size_t from, size_t to, std::string* err) {
    Worker* w = del_worker();
    if (!w) return 2;
    const DelBusy busy(w->db.db);
    const auto t0 = std::chrono::steady_clock::now();
    g_del_step = "directory";
    sqlite3* db = w->db.db;
    const int64_t c0 = sqlite3_total_changes(db);
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
        *err = db_words(db);
        del_took(t0);
        return -1;
    }
    sqlite3_stmt *get = nullptr, *rm = nullptr, *up = nullptr, *dn = nullptr;
    bool ok = sqlite3_prepare_v2(db, "SELECT first_s, last_s, npts FROM ids WHERE track = ? AND tid = ?", -1, &get, nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "DELETE FROM ids WHERE track = ? AND tid = ?", -1, &rm, nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "UPDATE ids SET first_s = ?, last_s = ?, npts = ? WHERE track = ? AND tid = ?", -1, &up, nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "DELETE FROM del_ids WHERE track = ? AND tid = ? AND a = ? AND b = ?", -1, &dn, nullptr) == SQLITE_OK;
    auto key = [&](sqlite3_stmt* q, const std::string& tid) {
        sqlite3_reset(q);
        sqlite3_bind_int64(q, 1, track);
        sqlite3_bind_text(q, 2, tid.c_str(), -1, SQLITE_TRANSIENT);
    };
    for (size_t i = from; i < to && ok; i++) {
        const DirFix& x = v[i];
        key(get, x.tid);
        if (x.had && sqlite3_step(get) == SQLITE_ROW) {
            const int64_t lf = sqlite3_column_int64(get, 0), ll = sqlite3_column_int64(get, 1), ln = sqlite3_column_int64(get, 2);
            sqlite3_reset(get);
            // (written since the read: its points on top of the count kept; a later last point, an earlier first)
            const int64_t np = x.n + std::max<int64_t>(0, ln - x.sn);
            const int64_t f = lf < x.sf || x.f == INT64_MAX ? lf : x.f;
            const int64_t l = ll > x.sl || x.l == INT64_MIN ? ll : x.l;
            if (np <= 0) {
                key(rm, x.tid);
                ok = del_done(rm);
            } else {
                sqlite3_reset(up);
                sqlite3_bind_int64(up, 1, f);
                sqlite3_bind_int64(up, 2, std::max(f, l));
                sqlite3_bind_int64(up, 3, np);
                sqlite3_bind_int64(up, 4, track);
                sqlite3_bind_text(up, 5, x.tid.c_str(), -1, SQLITE_TRANSIENT);
                ok = del_done(up);
            }
        } else {
            sqlite3_reset(get);   // (no entry at the read, or none now: nothing to count off - an entry made since is the worker's own)
        }
        for (const auto& [a, b] : x.keys) {
            if (!ok) break;
            key(dn, x.tid);
            sqlite3_bind_int64(dn, 3, a);
            sqlite3_bind_int64(dn, 4, b);
            ok = del_done(dn);
        }
    }
    for (sqlite3_stmt* q : {get, rm, up, dn})
        if (q) sqlite3_finalize(q);
    return del_end(db, ok, 0, c0, j, err, t0);
}
// lanes: the runs inside go, one across an edge is cut there (across both: two). One transaction - a few rows a track
int del_lanes_step(DelJob& j, std::string* err) {
    Worker* w = del_worker();
    if (!w) return 2;
    if (!w->db.lanes_ok) return 0;
    const auto t0 = std::chrono::steady_clock::now();
    g_del_step = "lanes";
    sqlite3* db = w->db.db;
    auto X = [db](const char* sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
    const int64_t a = j.a, b = j.b;
    const std::string A = std::to_string(a), B = std::to_string(b);
    const int64_t c0 = sqlite3_total_changes(db);
    if (!X("BEGIN IMMEDIATE")) {
        *err = db_words(db);
        del_took(t0);
        return -1;
    }
    bool ok = true;
    // the lanes' runs: inside go, across an edge cut there (one across both: two)
    if (ok) {
        struct LR {
            int64_t id, vfo, track, t0, t1, src;
        };
        std::vector<LR> lr;
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db, ("SELECT id, vfo, track, t0, t1, src FROM lanes WHERE t0 < " + B + " AND t1 > " + A).c_str(), -1, &q, nullptr) == SQLITE_OK)
            while (sqlite3_step(q) == SQLITE_ROW)
                lr.push_back({sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2), sqlite3_column_int64(q, 3), sqlite3_column_int64(q, 4),
                              sqlite3_column_int64(q, 5)});
        if (q) sqlite3_finalize(q);
        for (const auto& x : lr) {
            if (!ok) break;
            const std::string id = std::to_string(x.id);
            if (x.t0 >= a && x.t1 <= b) ok = X(("DELETE FROM lanes WHERE id = " + id).c_str());
            else if (x.t0 < a && x.t1 > b) {
                // (the row's id keeps the part after the span - an open run goes on under it; the part before: a new id)
                ok = X(("UPDATE lanes SET t0 = " + B + " WHERE id = " + id).c_str()) &&
                     X(("INSERT INTO lanes(id, vfo, track, t0, t1, src) VALUES(" + std::to_string(w->lane_next_++) + ", " + std::to_string(x.vfo) + ", " +
                                 std::to_string(x.track) + ", " + std::to_string(x.t0) + ", " + A + ", " + std::to_string(x.src) + ")")
                                    .c_str());
            } else if (x.t0 < a) {
                ok = X(("UPDATE lanes SET t1 = " + A + " WHERE id = " + id).c_str());
            } else {
                ok = X(("UPDATE lanes SET t0 = " + B + " WHERE id = " + id).c_str());
            }
        }
        // the runs in memory as their rows now are (one inside: forgotten)
        for (const auto& x : lr)
            for (auto it = w->lane_open_.begin(); it != w->lane_open_.end();) {
                Worker::LRun& r = it->second;
                if (r.id != x.id) {
                    ++it;
                    continue;
                }
                w->lane_dirty_.erase(r.id);
                if (x.t0 >= a && x.t1 <= b) {
                    it = w->lane_open_.erase(it);
                    continue;
                }
                if (x.t0 < a && x.t1 <= b) r.t1 = a;
                else r.t0 = b;
                ++it;
            }
    }
    return del_end(db, ok, 0, c0, j, err, t0);
}
// a tight disk, after a step: some freed pages given back (the file shrinks at the checkpoint) and the WAL
// checkpointed - passive: a page's reader is not waited for (the next step then grows the WAL a little)
void del_breathe() {
    Worker* w = del_worker();
    if (!w) return;
    const DelBusy busy(w->db.db);
    sqlite3_exec(w->db.db, "PRAGMA incremental_vacuum(256);", nullptr, nullptr, nullptr);
    ck_run(w->db.db, SQLITE_CHECKPOINT_PASSIVE, 2);   // (after the checkpointer's, if one runs: not BUSY)
}
// tidy: the freed pages given back, a few thousand a step (1 more, 0 done)
int del_vacuum_step(DelJob& j) {
    Worker* w = del_worker();
    if (!w) return 2;
    const DelBusy busy(w->db.db);
    const auto t0 = std::chrono::steady_clock::now();
    g_del_step = "vacuum";
    const int64_t fl = w->db.scalar("PRAGMA freelist_count");
    bool more = false;
    const int64_t n = g_del_tight.load() ? 256 : 1000;   // (a tight disk: the WAL's growth kept small)
    if (fl > 0) {
        sqlite3_exec(w->db.db, ("PRAGMA incremental_vacuum(" + std::to_string(n) + ");").c_str(), nullptr, nullptr, nullptr);
        more = fl > n && w->db.scalar("PRAGMA freelist_count") < fl;
    }
    if (!more) w->stats();
    del_took(t0);
    (void)j;
    return more ? 1 : 0;
}
sqlite3* del_ro() {
    sqlite3* ro = nullptr;
    if (sqlite3_open_v2(DB_FILE, &ro, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (ro) sqlite3_close(ro);
        return nullptr;
    }
    sqlite3_busy_timeout(ro, 5000);
    sqlite3_progress_handler(ro, 20000, [](void*) -> int { return g_stop.load() ? 1 : 0; }, nullptr);   // (a stop: its read ends)
    return ro;
}
// (round 5, N1) the mark of a delete that began removing: meta del_begun_<a>_<b>, written once every check passed and
// before anything is removed, removed when the delete is done (or refused by the run that wrote it). A run that finds
// it knows an earlier run may have removed part of the span: a failure is then "stopped part way", never "refused"
std::string del_mark_key(const DelJob& j) { return "del_begun_" + std::to_string(j.a) + "_" + std::to_string(j.b); }
int del_mark_step(DelJob& j, bool set, std::string* err) {
    Worker* w = del_worker();
    if (!w) return 2;
    const DelBusy busy(w->db.db);
    const auto t0 = std::chrono::steady_clock::now();
    g_del_step = "mark";
    sqlite3* db = w->db.db;
    if (sqlite3_db_readonly(db, "main") == 1) {
        *err = "the bearing store (" + std::string(DB_FILE) + ") cannot be written (read-only) - make it and its folder writable, then Delete";
        return -1;
    }
    bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK || del_cap(db);
    sqlite3_stmt* q = nullptr;
    if (ok) {
        ok = sqlite3_prepare_v2(db, set ? "INSERT OR REPLACE INTO meta(key, value) VALUES(?, '1')" : "DELETE FROM meta WHERE key = ?", -1, &q, nullptr) == SQLITE_OK || del_cap(db);
        if (ok) {
            const std::string k = del_mark_key(j);
            sqlite3_bind_text(q, 1, k.c_str(), -1, SQLITE_TRANSIENT);
            ok = del_done(q);
        }
        if (q) sqlite3_finalize(q);
    }
    if (ok) ok = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK || del_cap(db);
    if (!ok) {
        *err = t_del_err.empty() ? db_words(db) : t_del_err;
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    t_del_err.clear();
    del_took(t0);
    return ok ? 0 : -1;
}
// (round 5, N2) the IDs of an archive's ID blocks the delete removes, noted in del_ids (no points: the directory step
// counts them again from what is kept) before the blocks go - a delete cut off between the two notes them again
int del_note_ids(DelJob& j, const std::set<std::pair<int64_t, std::string>>& ids, std::string* err) {
    Worker* w = del_worker();
    if (!w) return 2;
    const DelBusy busy(w->db.db);
    const auto t0 = std::chrono::steady_clock::now();
    g_del_step = "archive IDs";
    sqlite3* db = w->db.db;
    bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK || del_cap(db);
    sqlite3_stmt* q = nullptr;
    if (ok) ok = sqlite3_prepare_v2(db, "INSERT INTO del_ids(track, tid, a, b, n) VALUES(?,?,?,?,0) ON CONFLICT(track, tid, a, b) DO NOTHING", -1, &q, nullptr) == SQLITE_OK || del_cap(db);
    for (const auto& [tr, tid] : ids) {
        if (!ok) break;
        sqlite3_reset(q);
        sqlite3_bind_int64(q, 1, tr);
        sqlite3_bind_text(q, 2, tid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(q, 3, j.a);
        sqlite3_bind_int64(q, 4, j.b);
        ok = del_done(q);
    }
    if (q) sqlite3_finalize(q);
    if (ok) ok = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK || del_cap(db);
    if (!ok) {
        *err = t_del_err.empty() ? db_words(db) : t_del_err;
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    t_del_err.clear();
    del_took(t0);
    return ok ? 0 : -1;   // (not a removal: j.changed stays)
}
// an archive file's words for a person: what is wrong, what to do
// (round 6, F1) every archive file of the store can be read - the IDs' directory is counted again over all of them,
// not only those the span overlaps: "" or what to say (the file, what to do)
std::string arch_unreadable(const Seen& seen) {
    std::vector<arch::FileInfo> miss;
    bool complete = true;
    const std::vector<arch::FileInfo> files = store_files_q(seen, &miss, &complete);
    if (!complete) return "the archive folder (" + arch::dir_path() + ") could not be read - make it readable, then Delete";
    if (!miss.empty())
        return "the archive file " + miss.front().name + " cannot be read" + (miss.front().err.empty() ? std::string() : " (" + miss.front().err + ")") +
               " - make it readable or put it back, then Delete";
    for (const auto& fi : files) {
        if (g_stop.load()) return "";
        arch::File af;
        std::string e;
        std::vector<arch::File::Block> bl;
        if (!af.open(arch::dir_path() + "/" + fi.name, true, &e) || (fi.idblks > 0 && !af.id_blocks(-1, INT64_MIN, INT64_MAX, &bl)))
            return "the archive file " + fi.name + " cannot be read" + (e.empty() ? std::string() : " (" + e + ")") + " - make it readable or put it back, then Delete";
    }
    return "";
}
std::string arch_words(const std::string& name, const std::string& e) {
    if (e.rfind("busy", 0) == 0) return "the archive file " + name + " is being downloaded - Delete again when that has ended";
    if (e == "read-only" || e.find("readonly") != std::string::npos || e.find("read-only") != std::string::npos)
        return "the archive file " + name + " cannot be changed (read-only) - make it writable, then Delete";
    return "the archive file " + name + " cannot be changed (" + e + ") - make it and the archive folder writable, then Delete";
}

const char* const CLOCK_WORDS = "the clock was set back during this recording: deleting it would delete newer data too - kept";

// the job (on the archive thread, never while a rotation reads these rows).
// (round 5, N1) Everything that can say no is asked before the first removal - the clock (newer data in the span),
// every archive file the delete changes opened for writing and tried, the audio store and the bearing store writable
// (the bearing store by writing the job's mark) - so a refusal removes nothing; after it a failure is "stopped part
// way": the caller keeps the span pending and tries it again (each start, each Delete)
void span_job(const SpanDel d, const SpanDone done, const SpanProgress prog, const std::shared_ptr<DelJob>& J) {
    const auto t_start = std::chrono::steady_clock::now();
    g_del_longest = 0;
    g_del_longest_what = "";
    J->a = d.a;
    J->b = d.b;
    int shown = -1;
    auto pct = [&](int p) {
        p = std::clamp(p, 0, 99);
        if (p != shown && prog) prog(p);
        shown = p;
    };
    int64_t aud_longest = 0;
    auto finish = [&](SpanEnd e, const std::string& why, int64_t blocks) {
        const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_start).count();
        if (e == SpanEnd::done)
            std::cout << "Bearing history: a recording deleted (" << utc_text(d.a) << " .. " << utc_text(d.b) << ") in " << ms / 1000.0 << " s, its longest step "
                      << g_del_longest.load() << " ms (" << g_del_longest_what.load() << "; the audio's " << aud_longest << " ms)" << (blocks ? " - " + std::to_string(blocks) + " archive block(s)" : std::string())
                      << std::endl;
        else if (e != SpanEnd::stopped)
            std::cerr << "Bearing history: deleting a recording (" << utc_text(d.a) << " .. " << utc_text(d.b) << ") " << (e == SpanEnd::refused ? "refused" : "stopped part way")
                      << ": " << why << std::endl;
        if (done) done(e, why);
    };
    auto nap = [](int64_t ms) {
        for (int64_t t = 0; t < ms; t += 100) {
            if (g_stop.load()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return !g_stop.load();
    };
    // one worker step: its code; 3 = stopping. Not now (2): asked again each second (a playback, the store opening)
    auto step = [&](std::function<int(DelJob&, std::string*)> f, std::string* err) -> int {
        for (;;) {
            auto res = std::make_shared<std::pair<int, std::string>>(2, std::string());
            std::error_code ec;
            const auto sp = std::filesystem::space(".", ec);
            const bool tight = !ec && static_cast<int64_t>(sp.available) < DEL_TIGHT_BYTES;
            if (tight != g_del_tight.load()) {
                g_del_tight = tight;
                std::cout << "Bearing history: " << (tight ? "the disk is nearly full - the delete goes on in small steps" : "the delete goes on in its usual steps") << std::endl;
            }
            if (!on_worker([J, f, res, tight] {
                    try {   // (fix round 2, G2: a step that throws fails - never "not now" for ever)
                        arch::crash_point("span:step");   // (the test: a throw in a step - G2)
                        res->first = f(*J, &res->second);
                    } catch (...) {
                        res->first = -1;
                        res->second = internal_words(std::current_exception());
                        throw;
                    }
                    if (tight && res->first >= 0 && res->first != 2) del_breathe();
                }))
                return 3;
            if (res->first != 2) {
                *err = res->second;
                return res->first;
            }
            if (!nap(1000)) return 3;
        }
    };
    // a failure: refused while nothing of the recording was removed - by this run (a step that committed a change) or
    // by one before it (its mark) - and this run's mark taken back; else stopped part way
    auto fail = [&](const std::string& why) {
        const bool part = J->changed || J->begun;
        if (!part && J->marked) {
            std::string e;
            step([](DelJob& j, std::string* x) { return del_mark_step(j, false, x); }, &e);
        }
        finish(part ? SpanEnd::failed : SpanEnd::refused, why, 0);
    };
    std::string err;
    int r;
    const auto ext = std::make_shared<EdgeSecs>();
    // 0. the checks - before anything is removed
    {
        while (!del_worker())
            if (!nap(500)) return finish(SpanEnd::stopped, "stopping", 0);
        if (sqlite3* ro = del_ro()) {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(ro, "SELECT EXISTS(SELECT 1 FROM meta WHERE key = ?)", -1, &q, nullptr) == SQLITE_OK) {
                const std::string k = del_mark_key(*J);
                sqlite3_bind_text(q, 1, k.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int(q, 0)) J->begun = true;
            }
            if (q) sqlite3_finalize(q);
            sqlite3_close(ro);
        } else {
            return fail("the bearing store could not be read");
        }
        J->begun = J->begun || d.resumed;   // (an older program's pending delete: no mark - it may have begun)
        // newer data in the span (the clock set back over the recording, V6)
        int newer = 0;
        if (d.kpos >= 0) {
            if (sqlite3* ro = del_ro()) {
                sqlite3_stmt* q = nullptr;
                if (sqlite3_prepare_v2(ro, "SELECT EXISTS(SELECT 1 FROM chunks WHERE k > ?1 AND t_lo < ?2 AND t_hi >= ?3)", -1, &q, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int64(q, 1, d.kpos);
                    sqlite3_bind_int64(q, 2, d.b - d.late_s);
                    sqlite3_bind_int64(q, 3, d.a);
                    if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int(q, 0)) newer = 1;
                }
                if (q) sqlite3_finalize(q);
                sqlite3_close(ro);
            }
        }
        if (!newer && d.apos >= 0 && baud::span_newer(d.a * 1000, (d.b - d.late_s) * 1000, d.apos) == 1) newer = 2;
        if (g_stop.load()) return finish(SpanEnd::stopped, "stopping", 0);
        if (newer) return fail(CLOCK_WORDS);
        // every archive file the delete changes: opened for writing and tried
        for (const auto& fi : our_files()) {
            if (fi.t1 < d.a || fi.t0 >= d.b) continue;
            if (g_stop.load()) return finish(SpanEnd::stopped, "stopping", 0);
            arch::File af;
            std::string e;
            if (!af.open(arch::dir_path() + "/" + fi.name, false, &e) || af.drop_check(d.a, d.b, &e) < 0) return fail(arch_words(fi.name, e));
        }
        // the audio store
        if (!baud::store_writable(&err) || !tspec::store_writable(&err)) return fail(err);
        // (N5) the seconds the archives keep of the edge minutes (read now: a block across an edge is never removed);
        // (round 6, F1) then every archive file of the store readable - the directory's recount reads them all
        if (sqlite3* ro = del_ro()) {
            const Seen seen = seen_of(ro);
            sqlite3_close(ro);
            for (const int64_t e : {d.a, d.b}) {
                const int64_t m = floor_div(e, 60) * 60;
                if (m == e) continue;   // (an edge on a minute's start: no minute across it)
                const bool okr = arch_each<arch::SecRow>(arch::T_SECS, -1, m, m + 59, arch::decode_secs,
                                                         [&](const arch::SecRow& x) {
                                                             if (x.t < d.a || x.t >= d.b) (*ext)[{x.track, m}].push_back(x);
                                                             return true;
                                                         },
                                                         seen);
                // (round 6, F2) not read: never a minute outside the recording made again from the store's seconds alone
                if (!okr) return fail("an archive file at " + utc_text(e) + " could not be read - make the archive folder's files readable, then Delete");
            }
            if (const std::string w = arch_unreadable(seen); !w.empty()) return fail(w);
            if (g_stop.load()) return finish(SpanEnd::stopped, "stopping", 0);
        } else {
            return fail("the bearing store could not be read");
        }
        // the bearing store: the mark written (a run before this one wrote it: written again - the store's test)
        if ((r = step([](DelJob& j, std::string* e) { return del_mark_step(j, true, e); }, &err)) == 3) return finish(SpanEnd::stopped, "stopping", 0);
        if (r < 0) return fail(err);
        J->marked = !J->begun;
    }
    // 1. the rows
    pct(0);
    while ((r = step(del_rows_step, &err)) == 1) pct(J->pct);
    if (r == 3) return finish(SpanEnd::stopped, "stopping", 0);
    if (r < 0) return fail(err);
    // 2. the minutes across its edges
    pct(35);
    if ((r = step([ext](DelJob& j, std::string* e) { return del_edges_step(j, *ext, e); }, &err)) == 3) return finish(SpanEnd::stopped, "stopping", 0);
    if (r < 0) return fail(err);
    // 3. the IDs' pieces
    pct(36);
    while ((r = step(del_pieces_step, &err)) == 1) pct(J->pct);
    if (r == 3) return finish(SpanEnd::stopped, "stopping", 0);
    if (r < 0) return fail(err);
    // 4. the lanes
    if ((r = step(del_lanes_step, &err)) == 3) return finish(SpanEnd::stopped, "stopping", 0);
    if (r < 0) return fail(err);
    // 5. the audio, then the Timeline's spectrum (their own stores and threads, in their own steps) - done only when the
    // store says so
    pct(55);
    for (int store = 0, tries = 0; store < 2; tries++) {
        auto aj = std::make_shared<baud::SpanJob>();
        auto st = std::make_shared<std::atomic<int>>(-1);   // (-1 running; else the code)
        auto why = std::make_shared<std::string>();
        auto apct = std::make_shared<std::atomic<int>>(0);
        auto wm = std::make_shared<std::mutex>();
        aj->done = [st, why, wm](int c, const std::string& w) {
            {
                std::lock_guard<std::mutex> lk(*wm);
                *why = w;
            }
            st->store(c);
        };
        aj->prog = [apct](int p) { apct->store(p); };
        int code = 2;
        std::string w;
        if (store ? tspec::delete_span(d.a * 1000, d.b * 1000, aj) : baud::delete_span(d.a * 1000, d.b * 1000, aj)) {
            while (st->load() < 0) {
                if (!nap(200)) return finish(SpanEnd::stopped, "stopping", 0);
                pct(store ? 78 : 55 + apct->load() * 23 / 100);
            }
            code = st->load();
            std::lock_guard<std::mutex> lk(*wm);
            w = *why;
        } else {
            w = store ? "the spectrum store is not running" : "the audio store is not running";
        }
        if (aj->removed) J->changed = true;
        aud_longest = std::max(aud_longest, aj->longest_ms);
        if (code == 0) {
            store++;
            tries = -1;
            continue;
        }
        if (code == 1) return fail(w);
        // (not now: a playback - waited for; the audio store not open or not running - a minute at most)
        if (!playback::active() && tries >= 60) return fail(w);
        if (!nap(1000)) return finish(SpanEnd::stopped, "stopping", 0);
    }
    // 6. the archives' blocks wholly inside (a file left empty removed); the IDs of their ID blocks noted first
    pct(80);
    int64_t blocks = 0;
    for (const auto& fi : our_files()) {
        if (fi.t1 < d.a || fi.t0 >= d.b) continue;
        if (g_stop.load()) return finish(SpanEnd::stopped, "stopping", 0);
        arch::File af;
        std::string e;
        if (!af.open(arch::dir_path() + "/" + fi.name, false, &e)) return fail(arch_words(fi.name, e));
        std::set<std::pair<int64_t, std::string>> ids;
        {
            std::vector<arch::File::Block> bl;
            std::string data;
            std::vector<bids::ArchPiece> pv;
            if (af.id_blocks(-1, d.a, d.b, &bl))
                for (const auto& b : bl) {
                    if (b.t0 < d.a || b.t1 + 59 >= d.b) continue;   // (drop_span's: wholly inside)
                    if (!af.id_block_data(b.id, &data) || !bids::dec_block(data.data(), data.size(), &pv)) continue;
                    for (const auto& a : pv) {
                        bids::DPiece p;
                        if (bids::dec_head(a.head.data(), a.head.size(), &p))
                            for (const auto& x : p.ids) ids.insert({b.track, x.tid});
                    }
                }
        }
        if (!ids.empty()) {
            const auto idp = std::make_shared<std::set<std::pair<int64_t, std::string>>>(std::move(ids));
            if ((r = step([idp](DelJob& j, std::string* x) { return del_note_ids(j, *idp, x); }, &err)) == 3) return finish(SpanEnd::stopped, "stopping", 0);
            if (r < 0) return fail(err);
        }
        int64_t k = 0;
        if (af.drop_span(d.a, d.b, &k, &e)) {
            J->changed = true;
            blocks += k;
        } else if (!e.empty()) {
            return fail(arch_words(fi.name, e));
        }
        const bool empty = af.segments() == 0 || [&] {
            std::vector<arch::File::Block> bl;
            const bool ok = af.blocks(arch::T_RECS, -1, INT64_MIN, INT64_MAX, &bl) && af.blocks(arch::T_SECS, -1, INT64_MIN, INT64_MAX, &bl) &&
                            af.blocks(arch::T_MINS, -1, INT64_MIN, INT64_MAX, &bl) && af.id_blocks(-1, INT64_MIN, INT64_MAX, &bl);
            return ok && bl.empty();
        }();
        af.close();
        std::error_code ec;
        if (empty && arch::rec_journal(fi.name) && std::filesystem::remove(arch::dir_path() + "/" + fi.name, ec)) arch::rec_forget(fi.name);
    }
    publish_files();
    g_arch_changed = true;
    // 7. the directory (also what a delete cut off before left in del_ids), counted again from what is kept
    pct(85);
    {
        sqlite3* ro = del_ro();
        if (!ro) return fail("the bearing store could not be read");
        std::vector<int64_t> trs;
        {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(ro, "SELECT DISTINCT track FROM del_ids", -1, &q, nullptr) == SQLITE_OK)
                while (sqlite3_step(q) == SQLITE_ROW) trs.push_back(sqlite3_column_int64(q, 0));
            if (q) sqlite3_finalize(q);
        }
        for (size_t i = 0; i < trs.size(); i++) {
            std::vector<DirFix> v;
            err.clear();
            if (!del_dir_read(ro, trs[i], &v, &err)) {
                sqlite3_close(ro);
                if (g_stop.load()) return finish(SpanEnd::stopped, "stopping", 0);
                return fail(err);
            }
            const auto v2 = std::make_shared<std::vector<DirFix>>(std::move(v));
            const int64_t tr = trs[i];
            for (size_t from = 0, n = 500; from < v2->size(); from += n) {
                n = g_del_tight.load() ? 50 : 500;
                const size_t to = std::min(v2->size(), from + n);
                r = step([v2, tr, from, to](DelJob& j, std::string* e) { return del_dir_write(j, tr, *v2, from, to, e); }, &err);
                if (r == 3) {
                    sqlite3_close(ro);
                    return finish(SpanEnd::stopped, "stopping", 0);
                }
                if (r < 0) {
                    sqlite3_close(ro);
                    return fail(err);
                }
            }
            pct(85 + static_cast<int>(10 * (i + 1) / trs.size()));
        }
        sqlite3_close(ro);
    }
    // 8. the earlier frequencies (round 5, N4: the store's tracks read again - as at a start - not this run's memory:
    // a run cut off and done again knows every track the delete emptied)
    pct(96);
    {
        sqlite3* ro = del_ro();
        if (ro) {
            store_scan(ro, on_worker);
            sqlite3_close(ro);
        }
    }
    // 9. the mark taken back (the delete is complete: a stop before it is done again and finds nothing left)
    if ((r = step([](DelJob& j, std::string* e) { return del_mark_step(j, false, e); }, &err)) == 3) return finish(SpanEnd::stopped, "stopping", 0);
    // 10. the freed pages given back (a stop here loses nothing)
    while ((r = step([](DelJob& j, std::string*) { return del_vacuum_step(j); }, &err)) == 1) {
    }
    finish(SpanEnd::done, "", blocks);
}

// the audio's part (on the worker, after the store's): audio still on its way - held, queued - finds no row of a
// deleted track (audio_track never pairs it with one again); the deleted tracks' audio goes, and what is on its way
// from before the command (bearing_audio.hpp; queued to its writer). A delete by track (an earlier frequency) comes
// with vfo -1: of any VFO, only what is not on a track that stays
void delete_audio_part(int vfo, const std::vector<int64_t>& trs, int64_t cmd_ms) {
    std::vector<int64_t> kept;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        for (auto& [v, m] : SH().rows)
            for (auto& [s, notes] : m)
                notes.erase(std::remove_if(notes.begin(), notes.end(),
                                           [&](const Shared::RowNote& n) { return std::find(trs.begin(), trs.end(), n.track) != trs.end(); }),
                            notes.end());
        for (const auto& [id, t] : SH().tracks)
            if (std::find(trs.begin(), trs.end(), id) == trs.end()) kept.push_back(id);
    }
    baud::delete_tracks(vfo, trs, kept, cmd_ms, now_ms());
}
// the archives' part (on the archive thread): those tracks' rows out of this store's archive files; a file left
// empty removed. The number of files changed
int delete_arch_part(const std::vector<int64_t>& trs) {
    int n = 0;
    for (const auto& fi : our_files()) {
        arch::File af;
        std::string e;
        if (!af.open(arch::dir_path() + "/" + fi.name, false, &e)) continue;
        if (af.drop_tracks(trs, &e)) n++;
        const bool empty = af.segments() == 0 || [&] {
            std::vector<arch::File::Block> bl;
            const bool ok = af.blocks(arch::T_RECS, -1, INT64_MIN, INT64_MAX, &bl) && af.blocks(arch::T_SECS, -1, INT64_MIN, INT64_MAX, &bl) &&
                            af.blocks(arch::T_MINS, -1, INT64_MIN, INT64_MAX, &bl) && af.id_blocks(-1, INT64_MIN, INT64_MAX, &bl);   // (IDs' pieces too)
            return ok && bl.empty();   // (a read error is not "empty")
        }();
        af.close();
        std::error_code ec;
        if (empty && arch::rec_journal(fi.name) && std::filesystem::remove(arch::dir_path() + "/" + fi.name, ec)) arch::rec_forget(fi.name);
    }
    publish_files();
    g_arch_changed = true;
    return n;
}
void delete_job(int vfo, int64_t track) {
    // on the archive thread (never while a rotation reads these rows): the store's
    // part on the worker, then this store's archives
    const int64_t cmd_ms = now_ms();   // (the bearing audio: what it recorded before this goes - its cut)
    arch_post([vfo, track, cmd_ms] {
        auto trsp = std::make_shared<std::vector<int64_t>>();
        if (!on_worker([vfo, track, trsp, cmd_ms] {
                if (delete_store_part(vfo, track, trsp.get())) delete_audio_part(vfo, *trsp, cmd_ms);
            }))
            return;   // (stopping)
        const std::vector<int64_t> trs = *trsp;
        if (trs.empty()) return;
        const int n = delete_arch_part(trs);
        std::cout << "Bearing history: deleted "
                  << (track > 0 ? "the history of track " + std::to_string(track) : vfo < 0 ? std::string("everything") : "D" + std::to_string(vfo) + "'s frequency")
                  << (n ? " (and from " + std::to_string(n) + " archive file(s))" : std::string()) << std::endl;
    });
}
}  // namespace

void delete_history(int vfo) {
    delete_job(vfo, 0);
    if (vfo < 0) tspec::delete_all();   // (the Timeline's spectrum: with everything only - the band is no one frequency's)
}

bool delete_span(const SpanDel& d, SpanDone done, SpanProgress prog) {
    if (!g_running.load() || playback::active() || d.b <= d.a) return false;
    // (fix round 2, G2; round 3, H3) a throw before its answer: answered as span_job's own failures are - nothing of
    // the recording removed (by this run or one before it): refused, this run's mark taken back; else stopped part way
    auto said = std::make_shared<std::atomic<bool>>(false);
    SpanDone once = [done, said](SpanEnd e, const std::string& w) {
        if (!said->exchange(true) && done) done(e, w);
    };
    arch_post([d, once, prog, said] {
        auto J = std::make_shared<DelJob>();
        try {
            arch::crash_point("span:job");   // (the test: a throw in the job - G2)
            span_job(d, once, prog, J);
        } catch (...) {
            if (!said->load()) {
                const std::string w = internal_words(std::current_exception());
                const bool part = J->changed || J->begun;
                if (!part && J->marked)
                    on_worker([J] {
                        std::string e;
                        del_mark_step(*J, false, &e);
                    });
                std::cerr << "Bearing history: deleting a recording (" << utc_text(d.a) << " .. " << utc_text(d.b) << ") "
                          << (part ? "stopped part way" : "refused") << ": " << w << std::endl;
                once(part ? SpanEnd::failed : SpanEnd::refused, w);
            }
            throw;
        }
    });
    return true;
}

int64_t write_pos() { return g_db_ready.load() ? g_kpos.load() : -1; }
int64_t write_epoch() { return g_krenum.load(); }

bool span_edges(int64_t a, int64_t b, int64_t* keep_rows_s, int64_t* keep_mins_s, int64_t* arch_rows_s) {
    *keep_rows_s = 0;
    *keep_mins_s = 0;
    *arch_rows_s = 0;
    bool ok = true;
    for (const auto& fi : our_files()) {
        if (fi.t1 < a || fi.t0 >= b) continue;
        arch::File af;
        std::string e;
        if (!af.open(arch::dir_path() + "/" + fi.name, true, &e)) {
            ok = false;
            continue;
        }
        int64_t r = 0, m = 0;
        if (af.span_edges(a, b, &r, &m)) {
            *keep_rows_s += r;
            *keep_mins_s += m;
        } else {
            ok = false;
        }
        *arch_rows_s += std::max<int64_t>(0, std::min(b, fi.t1 + 1) - std::max(a, fi.t0));
    }
    return ok;
}

bool span_bytes(const std::vector<std::pair<int64_t, int64_t>>& spans, std::vector<int64_t>* bytes) {
    std::vector<double> acc(spans.size(), 0.0);
    // a piece [lo, hi] (seconds, both held) of n bytes: to each span its share
    auto add = [&](int64_t lo, int64_t hi, int64_t n) {
        if (n <= 0 || hi < lo) return;
        const double per = static_cast<double>(n) / static_cast<double>(hi - lo + 1);
        for (size_t i = 0; i < spans.size(); i++) {
            const int64_t o = std::min(spans[i].second, hi + 1) - std::max(spans[i].first, lo);
            if (o > 0) acc[i] += per * static_cast<double>(o);
        }
    };
    // the archives: the status' copy of the listing (this store's files that are read)
    std::vector<std::tuple<int64_t, int64_t, int64_t>> af;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        for (const auto& f : SH().files)
            if (f.store == SH().store && f.ok && !f.missing && f.t0 > 0) af.emplace_back(f.t0, f.t1, f.bytes);
    }
    for (const auto& [lo, hi, n] : af) add(lo, hi, n);
    sqlite3* db = nullptr;
    bool ok = sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK;
    sqlite3_stmt* q = nullptr;
    if (ok) {
        sqlite3_busy_timeout(db, 2000);
        ok = sqlite3_prepare_v2(db, "SELECT t_lo, t_hi, bytes FROM chunks", -1, &q, nullptr) == SQLITE_OK;
    }
    int rc = SQLITE_DONE;
    while (ok && (rc = sqlite3_step(q)) == SQLITE_ROW) add(sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2));
    ok = ok && rc == SQLITE_DONE;
    if (q) sqlite3_finalize(q);
    if (db) sqlite3_close(db);
    bytes->assign(spans.size(), 0);
    for (size_t i = 0; i < spans.size(); i++) (*bytes)[i] = static_cast<int64_t>(acc[i] + 0.5);
    return ok;
}

void poke_status() {
    std::lock_guard<std::mutex> lk(SH().mu);
    mark_changed();
}

std::vector<std::pair<int64_t, double>> track_freqs() {
    std::vector<std::pair<int64_t, double>> v;
    std::lock_guard<std::mutex> lk(SH().mu);
    for (const auto& [id, t] : SH().tracks) v.push_back({id, t.freq});
    return v;
}

std::vector<int> track_lanes(int64_t track, int64_t a_s, int64_t b_s) {
    std::vector<int> v;
    sqlite3* ro = nullptr;
    if (sqlite3_open_v2(DB_FILE, &ro, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(ro, 2000);
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(ro, "SELECT DISTINCT vfo FROM lanes WHERE track = ?1 AND t0 < ?3 AND t1 > ?2 AND vfo >= 0 ORDER BY vfo LIMIT 16", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, track);
            sqlite3_bind_int64(q, 2, a_s);
            sqlite3_bind_int64(q, 3, b_s);
            while (sqlite3_step(q) == SQLITE_ROW) v.push_back(sqlite3_column_int(q, 0));
        }
        if (q) sqlite3_finalize(q);
    }
    if (ro) sqlite3_close(ro);
    return v;
}

int64_t first_s_from(int64_t floor_s) {
    int64_t o = 0;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        for (const auto& f : SH().files)
            if (f.store == SH().store && f.ok && !f.missing && f.recs + f.secs + f.mins > 0 && f.t0 >= floor_s) o = o ? std::min(o, f.t0) : f.t0;
    }
    sqlite3* ro = nullptr;
    if (sqlite3_open_v2(DB_FILE, &ro, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(ro, 2000);
        for (const char* sql : {"SELECT MIN(t) FROM secs WHERE t >= ?", "SELECT MIN(t) FROM mins WHERE t >= ?"}) {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(ro, sql, -1, &q, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(q, 1, floor_s);
                if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) {
                    const int64_t t = sqlite3_column_int64(q, 0);
                    o = o ? std::min(o, t) : t;
                }
            }
            if (q) sqlite3_finalize(q);
        }
    }
    if (ro) sqlite3_close(ro);
    return o;
}

int64_t oldest_s() {
    std::lock_guard<std::mutex> lk(SH().mu);
    int64_t o = SH().oldest_s;
    for (const auto& f : SH().files)
        if (f.store == SH().store && f.ok && !f.missing && f.recs + f.secs + f.mins > 0 && f.t0 > 0) o = o ? std::min(o, f.t0) : f.t0;
    return o;
}

bool export_running() {
    std::lock_guard<std::mutex> lk(SH().mu);
    return g_exp.state == "running";
}

bool delete_track(int64_t track, std::string* err) {
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        if (track <= 0 || !SH().tracks.count(track)) {
            *err = "no such frequency's history (track " + std::to_string(track) + ")";
            return false;
        }
    }
    delete_job(-1, track);
    return true;
}

bool status_changed() {
    if (baud::status_changed() || tspec::status_changed()) return true;   // (the audio / spectrum member: on / off, a deletion)
    std::lock_guard<std::mutex> lk(SH().mu);
    return SH().ver != SH().sent_ver || now_ms() - SH().sent_ms > 5000;
}

// the headings now, every source (the status' hdg: the page offers the frames that exist)
static std::string hdg_now_json() {
    const StationLocation sl = station_info.resolve();
    const bool fixed = sl.source == LocationSource::STATIC;
    // (a GPS station's typed heading: the fixed one, the GPS's own beside it)
    const char* used = !sl.heading_valid ? "none" : fixed || sl.manual_heading ? "fixed" : sl.from_compass ? "compass" : "gps";
    double gps = NAN, cmp = NAN, fix = NAN;
    bool gps_ok = false;
    if ((fixed || sl.manual_heading) && sl.heading_valid) fix = sl.heading;
    if (source_moves(sl.source)) {   // GPS, the phone
        const GpsFix f = station_gps_fix(sl.source);
        if (f.track_valid) {
            gps = f.track;
            gps_ok = f.speed >= rdfmap::MIN_SPEED_MPS;
        }
        if (f.has_compass) cmp = f.compass_heading;
    }
    return std::string("{\"used\":\"") + used + "\",\"gps\":" + num(gps, 2) + ",\"gps_ok\":" + (gps_ok ? "true" : "false") +
           ",\"compass\":" + num(cmp, 2) + ",\"fixed\":" + num(fix, 2) + "}";
}

std::string status_message() {
    const SessionInfo si = session_info();   // (before S.mu: the export thread takes e_mu, then S.mu)
    const std::string recm = brec::status_member() + brec::append_member();   // (before S.mu: the recordings' lock comes first)
    Shared& S = SH();
    std::lock_guard<std::mutex> lk(S.mu);
    S.sent_ver = S.ver;
    S.sent_ms = now_ms();
    std::ostringstream o;
    o << "{\"brg_hist\":{\"on\":" << (g_on.load() ? "true" : "false") << ",\"mb\":" << num(g_mb.load(), 0)
      << ",\"bytes\":" << S.bytes << ",\"file\":" << S.file_bytes << ",\"oldest\":" << S.oldest_s
      << ",\"sandbox\":" << (S.sandbox ? "true" : "false") << ",\"err\":\"" << json_escape(!S.err.empty() ? S.err : S.write_err) << "\",\"now\":" << now_ms() / 1000
      << ",\"always\":true,\"interval_ms\":" << g_interval_ms.load() << ",\"gate\":" << rdfmap::gate_json() << ",\"since\":" << S.recs_since_s << ",\"trimmed\":" << std::max<int64_t>(0, std::min(S.trimmed_s, now_ms() / 1000));
    // (W24) what is kept - keep_h 0 By size, else By time (its presence tells a page BRG_KEEP_H is taken); the store's
    // write rate (bytes an hour over rate_s s, -1 measuring / not recording), its seconds recorded, the disk's free
    // bytes; By time: the seconds kept, the oldest kept second, the disk cut it short
    {
        int64_t rate = -1, rate_s = 0;
        {
            std::lock_guard<std::mutex> wl(g_wrate.mu);
            rate = g_wrate.rate;
            rate_s = g_wrate.rate_s;
        }
        o << ",\"keep_h\":" << g_keep_h.load() << ",\"rate\":" << rate << ",\"rate_s\":" << rate_s << ",\"rec_s\":" << S.rec_s << ",\"free\":" << S.free;
        // (2026-12-28) By size: the one limit of everything (its presence tells a page BRG_TOTAL_MB is taken), MB, and
        // the store's own part of it - past that its oldest moves into the archives
        o << ",\"total\":{\"mb\":" << num(g_total_mb.load(), 0) << ",\"live\":" << num(live_share(g_total_mb.load()) / 1e6, 0) << "}";
        if (g_keep_h.load() > 0)
            o << ",\"keep\":{\"s\":" << S.keep_kept << ",\"cut\":" << S.keep_cut << ",\"short\":" << (S.keep_short ? "true" : "false") << "}";
    }
    if (g_exp.id) {
        const double pct = g_exp.pct >= 0 ? g_exp.pct : g_exp.total > 0 ? 100.0 * g_exp.rows / g_exp.total : 0.0;
        o << ",\"export\":{\"id\":" << g_exp.id << ",\"state\":\"" << g_exp.state << "\",\"name\":\"" << json_escape(g_exp.name)
          << "\",\"fmt\":\"" << g_exp.fmt << "\",\"t0\":" << num(g_exp.t0 / 1000.0, 3) << ",\"t1\":" << num(g_exp.t1 / 1000.0, 3)
          << ",\"track\":" << g_exp.track << ",\"rows\":" << g_exp.rows << ",\"total\":" << g_exp.total << ",\"pct\":" << num(pct, 1)
          << ",\"bytes\":" << g_exp.bytes << ",\"first\":" << g_exp.first_s << ",\"err\":\"" << json_escape(g_exp.err) << "\"}";
    } else {
        o << ",\"export\":null";
    }
    o << ",\"log\":{\"running\":" << (si.running ? "true" : "false") << ",\"finishing\":" << (si.finishing ? "true" : "false")
      << ",\"file\":\"" << json_escape(si.name) << "\",\"fmt\":\"" << doa_format_name(si.fmt) << "\",\"t0\":" << num(si.t0_ms / 1000.0, 3)
      << ",\"t1\":" << num(si.t1_ms / 1000.0, 3) << ",\"entries\":" << si.entries << ",\"bytes\":" << si.bytes << ",\"err\":\""
      << json_escape(si.err) << "\"}";
    // protocol 3
    {
        int64_t ab = 0, ao = 0, an = 0;
        // (round 8: the folder's bytes by kind - limited + by hand + copies + other stores' + unreadable = the folder)
        int64_t lim_b = 0, hand_b = 0, copy_b = 0, other_b = 0, bad_b = 0;
        int lim_n = 0, hand_n = 0, copy_n = 0, other_n = 0, bad_n = 0, miss_n = 0, folder_n = 0;
        int64_t arch_rs = 0;   // (W24: the seconds recorded the recording's own files hold)
        for (const auto& f : S.files) {
            if (f.missing) {   // (round 9: recorded, not in the folder - no bytes, no file of the folder)
                miss_n++;
                continue;
            }
            folder_n++;
            ab += f.bytes;
            if (!f.ok) bad_b += f.bytes, bad_n++;
            else if (!f.copy_of.empty()) copy_b += f.bytes, copy_n++;
            else if (f.store != S.store) other_b += f.bytes, other_n++;
            else if (!f.recorded) hand_b += f.bytes, hand_n++;   // (round 8: this store's, not recorded - outside the limits)
            else lim_b += f.bytes, lim_n++, arch_rs += rot::file_rec_s(f);
            if (f.ok && f.store == S.store) {
                if (f.recs + f.secs + f.mins > 0) ao = ao ? std::min(ao, f.t0) : f.t0;
                an = std::max(an, f.t1);
            }
        }
        const int64_t gr = grace_end_s();
        // files that can't be read: named from the moment the listing sees them (a rescan, a pass), with what to do
        std::string bad_json, bad_err;
        int nbad = 0;
        for (const auto& f : S.files) {
            if (f.ok) continue;
            const std::string t = f.name + " " + file_err_text(f);
            bad_json += std::string(bad_json.empty() ? "" : ",") + "{\"name\":\"" + json_escape(f.name) + "\",\"text\":\"" + json_escape(t) + "\",\"damaged\":" +
                        (f.damaged ? "true" : "false") + (f.newer ? ",\"newer\":true" : "") + (f.missing ? ",\"missing\":true" : "") + "}";
            if (f.damaged && bad_err.empty()) bad_err = t;
            nbad += f.damaged;
        }
        if (nbad > 1) bad_err += " (and " + std::to_string(nbad - 1) + " more)";
        const std::string arch_err = S.arch_err.empty() ? bad_err : S.arch_err;
        o << ",\"v\":3,\"arch\":{\"mb\":" << num(g_arch_mb.load(), 0) << ",\"days\":" << g_arch_days.load() << ",\"bytes\":" << ab
          << ",\"files\":" << folder_n << ",\"missing\":{\"files\":" << miss_n << "},\"limited\":{\"bytes\":" << lim_b << ",\"files\":" << lim_n << "},\"hand\":{\"bytes\":" << hand_b
          << ",\"files\":" << hand_n << "},\"copies\":{\"bytes\":" << copy_b << ",\"files\":" << copy_n << "},\"other\":{\"bytes\":" << other_b
          << ",\"files\":" << other_n << "},\"unreadable\":{\"bytes\":" << bad_b << ",\"files\":" << bad_n << "}"
          << ",\"oldest\":" << ao << ",\"newest\":" << an << ",\"rec_s\":" << arch_rs << ",\"ver\":" << S.arch_ver << ",\"busy\":\""
          << S.arch_busy << "\",\"pct\":" << num(S.arch_pct, 0) << ",\"grace\":" << gr << ",\"err\":\"" << json_escape(arch_err) << "\",\"bad\":[" << bad_json << "]"
          << ",\"notice\":\"" << json_escape(S.arch_notice)
          << "\",\"last\":{\"id\":" << S.last.id << ",\"cmd\":\"" << json_escape(S.last.cmd) << "\",\"ok\":" << (S.last.ok ? "true" : "false")
          << ",\"msg\":\"" << json_escape(S.last.msg) << "\"}}";
        o << ",\"hdg\":" << hdg_now_json();
    }
    // IDs in the history: the capability (v: the questions of "IDs in the history (2026-12-05)") and the switch
    // (2026-12-06: across 1 - BRG_HIST_IDW and the X handle; nav 1 - BRG_HIST_NEXT / BRG_HIST_ACT)
    // (2026-12-20: lobe 1 - an ID's moment answers its lobe when the recording has one; lobes_lost - lobes not kept: the
    // memory bound, a piece given up before its lobes were written)
    o << ",\"ids\":{\"v\":1,\"on\":" << (g_ids_on.load() ? "true" : "false") << ",\"span_max\":" << ID_SPAN_MAX_S << ",\"dropped\":" << g_qi_lost.load()
      << ",\"across\":1,\"lobe\":1,\"lobes_lost\":" << g_lb_lost.load() << ",\"heat\":1}";   // (heat: the export route's &id=)
    o << ",\"nav\":1";
    // (2026-12-20) the store's checkpoints off the worker: the checkpointer's count and longest ms, the worker's own
    o << ",\"ckpt\":" << ck_status_json();
    // lanes by decimator (2026-12-15): BRG_HIST_LANES and the L<vfo> subject - once the lanes are kept and the old part
    // rebuilt; play - BRG_HIST_ATS and the moment answers' "pos" - with the store open
    if (g_lanes_ready.load() && g_db_ready.load()) o << ",\"lanes\":1";
    if (g_db_ready.load()) o << ",\"play\":1";
    // (2026-12-15) axis - BRG_HIST_RUNS, the segmented time axis of BRG_HIST_Q / _IDT / _LANES, LANES' "pk" - with the
    // store open (a lane's forms need "lanes" too)
    if (g_db_ready.load()) o << ",\"axis\":1";
    // the earlier frequencies' list: its version (BRG_HIST_TRACKS answers the list; a page asks again when this moves)
    tk_refresh_locked();
    o << ",\"tracks_ver\":" << S.tk_ver;
    o << ",\"vfos\":[";
    bool first = true;
    for (const auto& [vfo, tr] : S.vfo_track) {
        auto t = S.tracks.find(tr);
        if (t == S.tracks.end()) continue;
        o << (first ? "" : ",") << "{\"vfo\":" << vfo << ",\"track\":" << tr << ",\"mhz\":" << num(t->second.freq / 1e6, 4)
          << ",\"first\":" << t->second.first_s << ",\"last\":" << t->second.last_s << ",\"live\":" << (t->second.vfo == vfo ? "true" : "false")
          << "}";
        first = false;
    }
    // the bearing audio (bearing_audio.hpp): its presence tells a page the receiver has it
    // and the Timeline's spectrum (timeline_spectrum.hpp)
    o << "],\"audio\":" << baud::status_json() << ",\"spectrum\":" << tspec::status_json() << recm << "}}";
    return o.str();
}

// the questions of the pages (BRG_HIST_Q / _AT) wait for the worker: one queued per
// page, kind and VFO - a newer one replaces a queued older one (that one gets no
// answer), so a page that asks faster than they are answered does not grow the
// worker's queue (the page's flushes and the rotation's deletes wait behind it)
std::mutex pq_mu;
std::map<std::tuple<uint64_t, int, int>, std::function<void()>> pq;
constexpr int Q_VFOS = 16;   // VFO numbers a question may name: 0 .. 15 (the receiver's VFOs); per page <= 7 x 18 queued
constexpr int Q_ID = Q_VFOS + 1;   // the slot of a question about an ID (its handle)
constexpr int Q_LANE = Q_ID + 1;   // (lanes by decimator) the slot of a question about a lane (L<vfo>) and of BRG_HIST_LANES
// kind: 0 BRG_HIST_Q, 1 BRG_HIST_AT, 2 BRG_HIST_IDQ, 3 BRG_HIST_IDT, 4 BRG_HIST_IDW, 5 BRG_HIST_NEXT, 6 BRG_HIST_ACT
// slot: the VFO, or Q_VFOS for a question by track (an earlier frequency: one queued per page and kind, whatever track),
// Q_ID for one by an ID's handle (I or X) and BRG_HIST_IDW
// (2026-12-15) 7 BRG_HIST_LANES, 8 BRG_HIST_ATS; slot Q_LANE: a lane's (L<vfo>) - per page <= 9 x 19 queued
// (the envelope, 2026-12-15) 9 BRG_AUD_ENV of a lane (slot Q_LANE)
// (2026-12-15, a segmented time axis) 10 BRG_HIST_RUNS (the subject's slot, as NEXT / ACT); a segmented BRG_HIST_Q /
// _IDT / _LANES / BRG_AUD_ENV takes its uniform form's kind and slot - one replaces the other - per page <= 11 x 19 queued
constexpr int Q_KINDS = 11;
bool post_question(uint64_t page, int kind, int slot, std::function<void()> f) {
    if (slot < 0 || slot > Q_LANE || kind < 0 || kind >= Q_KINDS) return false;   // (no such VFO: refused - the bound per page holds whatever the numbers)
    if (!page) {
        post(std::move(f));
        return true;
    }
    const auto key = std::make_tuple(page, kind, slot);
    bool queued;
    {
        std::lock_guard<std::mutex> lk(pq_mu);
        queued = pq.count(key) > 0;
        pq[key] = std::move(f);
    }
    if (!queued)
        post([key] {
            std::function<void()> g;
            {
                std::lock_guard<std::mutex> lk(pq_mu);
                auto it = pq.find(key);
                if (it == pq.end()) return;
                g = std::move(it->second);
                pq.erase(it);
            }
            g();
        });
    return true;
}

bool lane_env(const baud::EnvAsk& a, std::function<void(std::string)> reply, uint64_t page) {
    if (a.vfo < 0 && a.many.empty()) return false;   // (several lanes, 2026-12-17: decimators 0..15 and E - parse_env)
    if (a.vfo >= Q_VFOS) {   // (as the lanes' other questions: a decimator number the receiver has no slot for)
        reply(baud::env_refused(a, "no such VFO: " + a.h));
        return true;
    }
    return post_question(page, 9, Q_LANE, [a, reply, page] {
        if (g_worker) g_worker->lane_env_q(a, reply, page);
        else reply(baud::env_refused(a, "the bearing history is not running"));
    });
}

bool query(const std::string& cmd, Reply reply, uint64_t page) {
    auto fields = [&](size_t from, int n, std::vector<std::string>* f) {
        f->clear();
        size_t p = from;
        for (int i = 0; i < n; i++) {
            const size_t e = i + 1 < n ? cmd.find(':', p) : cmd.size();
            if (e == std::string::npos) return false;
            f->push_back(cmd.substr(p, e - p));
            p = e + 1;
        }
        return true;
    };
    std::vector<std::string> f;
    // the <vfo> field: a VFO (0..15), or T<track> - a question about a track (an earlier frequency: answered with vfo
    // -1). The T makes an older receiver's stoi fail - it drops the question instead of answering it about a VFO.
    // false: neither
    auto who = [](const std::string& s, int* vfo, int64_t* track) {
        if (!s.empty() && s[0] == 'T') {
            if (s.size() < 2 || s[1] < '0' || s[1] > '9') return false;   // (digits only: no sign, no space)
            size_t n = 0;
            *track = std::stoll(s.substr(1), &n);
            *vfo = -1;
            return n + 1 == s.size() && *track > 0;
        }
        size_t n = 0;
        *vfo = std::stoi(s, &n);
        *track = 0;
        return n == s.size();
    };
    // every ':' field of the command after its name (the IDs' questions: no field holds a ':')
    auto split = [&](size_t from) {
        std::vector<std::string> v;
        size_t p = from;
        while (true) {
            const size_t e = cmd.find(':', p);
            v.push_back(cmd.substr(p, e == std::string::npos ? std::string::npos : e - p));
            if (e == std::string::npos) break;
            p = e + 1;
        }
        return v;
    };
    auto digits = [](const std::string& v, bool neg) {
        if (v.empty() || v.size() > 19) return false;
        for (size_t i = 0; i < v.size(); i++)
            if (!(v[i] >= '0' && v[i] <= '9') && !(neg && i == 0 && v[i] == '-' && v.size() > 1)) return false;
        return true;
    };
    // (2026-12-15) epoch seconds: <= 12 digits with an optional fraction of 1-9 digits, floored
    auto epoch_s = [&](const std::string& ts, int64_t* out) {
        const size_t dot = ts.find('.');
        const std::string ti = ts.substr(0, dot);
        if (!digits(ti, false) || ti.size() > 12 ||
            (dot != std::string::npos && (dot + 1 >= ts.size() || ts.size() - dot - 1 > 9 || ts.find_first_not_of("0123456789", dot + 1) != std::string::npos)))
            return false;
        *out = std::stoll(ti);
        return true;
    };
    // (the IDs' questions: the subject as digits only - a VFO number or T + digits: no space, no sign)
    auto strict_who = [&](const std::string& v) { return !v.empty() && (v[0] == 'T' ? digits(v.substr(1), false) : digits(v, false)); };
    // (times: |t| <= 2^53 - beyond it a question is malformed, every form: no arithmetic on them can overflow)
    auto sane = [](int64_t a, int64_t b) {
        constexpr int64_t TMAX = int64_t{1} << 53;
        return a >= -TMAX && a <= TMAX && b >= -TMAX && b <= TMAX;
    };
    // (an error the page can show: a question of the right form the receiver will not answer)
    auto refuse = [&](uint32_t req, const char* q, const std::string& why) {
        reply("{\"brg_hist_ids_err\":{\"req\":" + std::to_string(req) + ",\"q\":\"" + q + "\",\"err\":\"" + json_escape(why) + "\"}}", false);
        return true;
    };
    // (lanes by decimator) L<vfo>: what decimator <vfo> recorded - digits only; -1: not a lane, -2: malformed, -3: a VFO
    // number no question slot has
    auto lane_of = [&](const std::string& v) {
        if (v.empty() || v[0] != 'L') return -1;
        if (!digits(v.substr(1), false) || v.size() > 4) return -2;
        const int n = std::stoi(v.substr(1));
        return n < Q_VFOS ? n : -3;
    };
    // (a segmented time axis, 2026-12-15) S<a>_<b>_<n>,<a>_<b>_<n>,.. - in place of <t0>, with "S" in place of <t1>:
    // 1..SEG_MAX segments [a, b) s (digits, <= 12 each, a < b) of n rows (1-4 digits, >= 1), in order, not overlapping
    // (b <= the next a); *total: the rows of all. Read character by character, bounded before anything is kept
    auto seglist = [](const std::string& v, std::vector<Worker::Seg>* out, int64_t* total) {
        out->clear();
        *total = 0;
        if (v.size() < 6 || v.size() > 1 + SEG_MAX * 32 || v[0] != 'S') return false;
        size_t p = 1;
        for (;;) {
            if (out->size() >= SEG_MAX) return false;
            int64_t x[3];
            for (int k = 0; k < 3; k++) {
                const size_t q0 = p;
                int64_t val = 0;
                while (p < v.size() && v[p] >= '0' && v[p] <= '9' && p - q0 < 12) val = val * 10 + (v[p++] - '0');
                const size_t len = p - q0;
                if (len == 0 || len > (k == 2 ? 4u : 12u) || (p < v.size() && v[p] >= '0' && v[p] <= '9')) return false;
                x[k] = val;
                if (k < 2) {
                    if (p >= v.size() || v[p] != '_') return false;
                    p++;
                }
            }
            if (x[1] <= x[0] || x[2] < 1 || (!out->empty() && x[0] < out->back().b)) return false;
            out->push_back({x[0], x[1], static_cast<int>(x[2])});
            *total += x[2];
            if (p == v.size()) break;
            if (v[p] != ',' || p + 1 == v.size()) return false;
            p++;
        }
        return true;
    };
    try {
        // (a segmented time axis, 2026-12-15) BRG_HIST_Q / _IDT with a segment list: each segment answered as the
        // uniform question of [a, b) with n rows - binary type 12 sub 5 (seg_bin); every field else as the uniform form
        if ((cmd.rfind("BRG_HIST_Q:", 0) == 0 || cmd.rfind("BRG_HIST_IDT:", 0) == 0) && cmd.size() <= 64 * 1024) {
            const bool q = cmd[9] == 'Q';
            const std::vector<std::string> a = split(q ? 11 : 13);
            if (a.size() > 3 && !a[2].empty() && a[2][0] == 'S') {
                std::vector<Worker::Seg> segs;
                int64_t total = 0;
                if (!digits(a[0], false) || a[0].size() > 10 || a[3] != "S" || !seglist(a[2], &segs, &total)) return false;
                const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
                const int64_t t0 = segs.front().a, t1 = segs.back().b;
                const std::string& sj = a[1];
                const int ln = lane_of(sj);
                if (q) {
                    // BRG_HIST_Q:<req>:<subject>:S<segments>:S:<rows>[:<frame>]
                    if (a.size() < 5 || a.size() > 6 || !digits(a[4], false) || a[4].size() > 4 || (a.size() > 5 && (!digits(a[5], false) || a[5].size() > 1))) return false;
                    const int rows = std::stoi(a[4]), frame = a.size() > 5 ? std::stoi(a[5]) : 0;
                    if (rows != total || rows < 1 || rows > 2000 || frame < 0 || frame > 4 || !sane(t0, t1)) return false;
                    if (!sj.empty() && (sj[0] == 'I' || sj[0] == 'X')) {
                        int64_t tr = 0;
                        std::string tid, plugin;
                        const bool x = sj[0] == 'X';
                        if (!(x ? bids::parse_xhandle(sj, &plugin, &tid) : bids::parse_handle(sj, &tr, &tid))) return false;
                        if (t1 - t0 > ID_SPAN_MAX_S) return refuse(req, "BRG_HIST_Q", "an ID's history: at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days at a time");
                        return post_question(page, 0, Q_ID, [=] {
                            if (!g_worker) return;
                            reply(g_worker->seg_bin(req, 1, segs, ID_READ_MAX, [&](int64_t sa, int64_t sb, int n) {
                                return x ? g_worker->x_hist(req, plugin, tid, sa, sb, n, frame) : g_worker->id_hist(req, tr, tid, sa, sb, n, frame);
                            }), true);
                        });
                    }
                    if (t1 - t0 > 400LL * 86400) return false;
                    if (ln == -2) return false;
                    if (ln >= 0)
                        return post_question(page, 0, Q_LANE, [=] {
                            if (g_worker)
                                reply(g_worker->seg_bin(req, 1, segs, LANE_READ_MAX, [&](int64_t sa, int64_t sb, int n) { return g_worker->histogram(req, -1, sa, sb, n, frame, 0, ln); }), true);
                        });
                    int vfo = 0;
                    int64_t track = 0;
                    if (!strict_who(sj) || !who(sj, &vfo, &track) || (!track && (vfo < 0 || vfo >= Q_VFOS))) return false;
                    return post_question(page, 0, track ? Q_VFOS : vfo, [=] {
                        if (g_worker)
                            reply(g_worker->seg_bin(req, 1, segs, INT64_MAX, [&](int64_t sa, int64_t sb, int n) { return g_worker->histogram(req, vfo, sa, sb, n, frame, track); }), true);
                    });
                }
                // BRG_HIST_IDT:<req>:<subject>:S<segments>:S:<rows>:<frame>:<max>[:<handle>,<handle>..] (X: no handle list)
                if (a.size() < 7 || a.size() > 8 || !digits(a[4], false) || a[4].size() > 4 || !digits(a[5], false) || a[5].size() > 1 || !digits(a[6], false) || a[6].size() > 2)
                    return false;
                const int rows = std::stoi(a[4]), frame = std::stoi(a[5]), mx = std::stoi(a[6]);
                if (rows != total || rows < 1 || rows > 2000 || frame < 0 || frame > 4 || mx < 1 || mx > 64 || !sane(t0, t1)) return false;
                if (!sj.empty() && sj[0] == 'X') {
                    std::string plugin, tid;
                    if (a.size() != 7 || !bids::parse_xhandle(sj, &plugin, &tid)) return false;
                    if (t1 - t0 > ID_SPAN_MAX_S) return refuse(req, "BRG_HIST_IDT", "ID traces: at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days at a time");
                    return post_question(page, 3, Q_ID, [=] {
                        if (g_worker)
                            reply(g_worker->seg_bin(req, 3, segs, ID_READ_MAX, [&](int64_t sa, int64_t sb, int n) { return g_worker->ids_traces_x(req, plugin, tid, sa, sb, n, frame, mx); }), true);
                    });
                }
                if (ln == -2) return false;
                int vfo = 0;
                int64_t track = 0;
                if (ln == -1 && (!strict_who(sj) || !who(sj, &vfo, &track) || (!track && (vfo < 0 || vfo >= Q_VFOS)))) return false;
                std::vector<std::string> hs;
                if (a.size() > 7) {
                    if (a[7].size() > 64 * 600) return false;
                    size_t p0 = 0;
                    while (p0 <= a[7].size() && hs.size() <= 64) {
                        const size_t c = a[7].find(',', p0);
                        hs.push_back(a[7].substr(p0, c == std::string::npos ? std::string::npos : c - p0));
                        if (c == std::string::npos) break;
                        p0 = c + 1;
                    }
                    if (hs.size() > 64) return false;
                }
                if (t1 - t0 > ID_SPAN_MAX_S) return refuse(req, "BRG_HIST_IDT", "ID traces: at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days at a time");
                if (ln == -3) return refuse(req, "BRG_HIST_IDT", "no such VFO: " + sj);
                if (ln >= 0)
                    return post_question(page, 3, Q_LANE, [=] {
                        if (g_worker)
                            reply(g_worker->seg_bin(req, 3, segs, ID_READ_MAX, [&](int64_t sa, int64_t sb, int n) { return g_worker->lane_ids(req, ln, sa, sb, frame, true, n, mx, "", hs); }), true);
                    });
                return post_question(page, 3, track ? Q_VFOS : vfo, [=] {
                    if (g_worker)
                        reply(g_worker->seg_bin(req, 3, segs, ID_READ_MAX, [&](int64_t sa, int64_t sb, int n) { return g_worker->ids_traces(req, vfo, track, sa, sb, n, frame, mx, hs); }), true);
                });
            }
        }
        // IDs in the history: a question about one ID (BRG_HIST_Q / BRG_HIST_AT with its handle I<track>.<hex>)
        // (an ID on every frequency: the handle X<plugin>.<hex> - the ID on every track it was heard on)
        if ((cmd.rfind("BRG_HIST_Q:", 0) == 0 || cmd.rfind("BRG_HIST_AT:", 0) == 0) && (cmd.find(":I") != std::string::npos || cmd.find(":X") != std::string::npos)) {
            const bool q = cmd[9] == 'Q';
            const std::vector<std::string> a = split(q ? 11 : 12);
            int64_t tr = 0;
            std::string tid, plugin;
            const bool x = a.size() > 1 && !a[1].empty() && a[1][0] == 'X';
            if (a.size() < 5 || a.size() > 6 || !digits(a[0], false) || !(x ? bids::parse_xhandle(a[1], &plugin, &tid) : bids::parse_handle(a[1], &tr, &tid)) ||
                !digits(a[2], true) || !digits(a[3], true) || (a.size() > 5 && !digits(a[5], false)))
                return false;
            if (x) {
                const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
                const int64_t t0 = std::stoll(a[2]), t1 = std::stoll(a[3]);
                const int frame = a.size() > 5 ? std::stoi(a[5]) : 0;
                if (frame < 0 || frame > 4 || !sane(t0, t1)) return false;
                if (q) {
                    if (!digits(a[4], false)) return false;
                    const int rows = std::stoi(a[4]);
                    if (rows < 1 || rows > 2000 || t1 <= t0 || t0 < 0) return false;
                    if (t1 - t0 > ID_SPAN_MAX_S) return refuse(req, "BRG_HIST_Q", "an ID's history: at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days at a time");
                    return post_question(page, 0, Q_ID, [=] { if (g_worker) reply(g_worker->x_hist(req, plugin, tid, t0, t1, rows, frame), true); });
                }
                if (a[4].empty() || a[4].size() > 24 || a[4].find_first_not_of("0123456789.-+eE") != std::string::npos) return false;
                size_t bn = 0;
                const double b = std::stod(a[4], &bn);
                if (bn != a[4].size() || t1 < t0 || t0 < 0 || !is_finite_value(b)) return false;
                if (t1 - t0 > ID_MOMENT_MAX_S) return refuse(req, "BRG_HIST_AT", "an ID's moment: at most " + std::to_string(ID_MOMENT_MAX_S) + " s at a time");
                return post_question(page, 1, Q_ID, [=] { if (g_worker) reply(g_worker->x_at(req, plugin, tid, t0, t1, b < 0 ? -1.0 : wrap360(b), frame), false); });
            }
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            const int64_t t0 = std::stoll(a[2]), t1 = std::stoll(a[3]);
            const int frame = a.size() > 5 ? std::stoi(a[5]) : 0;
            if (frame < 0 || frame > 4 || !sane(t0, t1)) return false;
            if (q) {
                if (!digits(a[4], false)) return false;
                const int rows = std::stoi(a[4]);
                if (rows < 1 || rows > 2000 || t1 <= t0 || t0 < 0) return false;
                if (t1 - t0 > ID_SPAN_MAX_S) return refuse(req, "BRG_HIST_Q", "an ID's history: at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days at a time");
                return post_question(page, 0, Q_ID, [=] { if (g_worker) reply(g_worker->id_hist(req, tr, tid, t0, t1, rows, frame), true); });
            }
            // (the bearing: a decimal number, nothing before or after it)
            if (a[4].empty() || a[4].size() > 24 || a[4].find_first_not_of("0123456789.-+eE") != std::string::npos) return false;
            size_t bn = 0;
            const double b = std::stod(a[4], &bn);
            if (bn != a[4].size() || t1 < t0 || t0 < 0 || !is_finite_value(b)) return false;
            if (t1 - t0 > ID_MOMENT_MAX_S) return refuse(req, "BRG_HIST_AT", "an ID's moment: at most " + std::to_string(ID_MOMENT_MAX_S) + " s at a time");
            return post_question(page, 1, Q_ID, [=] { if (g_worker) reply(g_worker->id_at(req, tr, tid, t0, t1, b < 0 ? -1.0 : wrap360(b), frame), false); });
        }
        if (cmd.rfind("BRG_HIST_IDQ:", 0) == 0) {
            // BRG_HIST_IDQ:<req>:<vfo | T<track>>:<t0 s>:<t1 s>:<max>:<frame>[:<filter as hex>]
            const std::vector<std::string> a = split(13);
            if (a.size() < 6 || a.size() > 7 || !digits(a[0], false) || !digits(a[2], true) || !digits(a[3], true) || !digits(a[4], false) || !digits(a[5], false)) return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            if (const int ln = lane_of(a[1]); ln != -1) {
                // (a lane: its IDs in a span - not the directory's whole recording: 0:0 / beyond span_max refused)
                if (ln == -2) return false;
                const int64_t t0 = std::stoll(a[2]), t1 = std::stoll(a[3]);
                const int mx = std::stoi(a[4]), frame = std::stoi(a[5]);
                std::string filt;
                if (a.size() > 6 && (a[6].size() > 200 || !bids::unhex(a[6], &filt))) return false;
                if (mx < 1 || mx > 500 || frame < 0 || frame > 4 || t0 < 0 || !sane(t0, t1) || (t1 <= t0 && !(t0 == 0 && t1 == 0))) return false;
                if (ln == -3) return refuse(req, "BRG_HIST_IDQ", "no such VFO: " + a[1]);
                if (t1 <= t0 || t1 - t0 > ID_SPAN_MAX_S)
                    return refuse(req, "BRG_HIST_IDQ", "a lane's IDs: a span of at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days");
                return post_question(page, 2, Q_LANE, [=] { if (g_worker) reply(g_worker->lane_ids(req, ln, t0, t1, frame, false, 1, mx, filt, {}), false); });
            }
            int vfo;
            int64_t track;
            if (!strict_who(a[1]) || !who(a[1], &vfo, &track) || (!track && (vfo < 0 || vfo >= Q_VFOS))) return false;
            const int64_t t0 = std::stoll(a[2]), t1 = std::stoll(a[3]);
            const int mx = std::stoi(a[4]), frame = std::stoi(a[5]);
            std::string filt;
            if (a.size() > 6 && (a[6].size() > 200 || !bids::unhex(a[6], &filt))) return false;
            if (mx < 1 || mx > 500 || frame < 0 || frame > 4 || t0 < 0 || !sane(t0, t1) || (t1 <= t0 && !(t0 == 0 && t1 == 0))) return false;
            return post_question(page, 2, track ? Q_VFOS : vfo, [=] { if (g_worker) reply(g_worker->ids_list(req, vfo, track, t0, t1, mx, frame, filt), false); });
        }
        if (cmd.rfind("BRG_HIST_IDT:", 0) == 0) {
            // BRG_HIST_IDT:<req>:<vfo | T<track>>:<t0 s>:<t1 s>:<rows>:<frame>:<max>[:<handle>,<handle>..]
            const std::vector<std::string> a = split(13);
            if (a.size() < 7 || a.size() > 8 || !digits(a[0], false) || !digits(a[2], true) || !digits(a[3], true) || !digits(a[4], false) || !digits(a[5], false) ||
                !digits(a[6], false))
                return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            if (!a[1].empty() && a[1][0] == 'X') {
                // BRG_HIST_IDT:<req>:X<plugin>.<hex>:<t0 s>:<t1 s>:<rows>:<frame>:<max> - an entry per track of the ID
                std::string plugin, tid;
                if (a.size() != 7 || !bids::parse_xhandle(a[1], &plugin, &tid)) return false;
                const int64_t t0 = std::stoll(a[2]), t1 = std::stoll(a[3]);
                const int rows = std::stoi(a[4]), frame = std::stoi(a[5]), mx = std::stoi(a[6]);
                if (rows < 1 || rows > 2000 || t1 <= t0 || t0 < 0 || !sane(t0, t1) || frame < 0 || frame > 4 || mx < 1 || mx > 64) return false;
                if (t1 - t0 > ID_SPAN_MAX_S) return refuse(req, "BRG_HIST_IDT", "ID traces: at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days at a time");
                return post_question(page, 3, Q_ID, [=] { if (g_worker) reply(g_worker->ids_traces_x(req, plugin, tid, t0, t1, rows, frame, mx), true); });
            }
            const int ln = lane_of(a[1]);
            if (ln == -2) return false;
            int vfo = 0;
            int64_t track = 0;
            if (ln == -1 && (!strict_who(a[1]) || !who(a[1], &vfo, &track) || (!track && (vfo < 0 || vfo >= Q_VFOS)))) return false;
            const int64_t t0 = std::stoll(a[2]), t1 = std::stoll(a[3]);
            const int rows = std::stoi(a[4]), frame = std::stoi(a[5]), mx = std::stoi(a[6]);
            std::vector<std::string> hs;
            if (a.size() > 7) {
                if (a[7].size() > 64 * 600) return false;
                size_t p0 = 0;
                while (p0 <= a[7].size() && hs.size() <= 64) {
                    const size_t c = a[7].find(',', p0);
                    hs.push_back(a[7].substr(p0, c == std::string::npos ? std::string::npos : c - p0));
                    if (c == std::string::npos) break;
                    p0 = c + 1;
                }
                if (hs.size() > 64) return false;
            }
            if (rows < 1 || rows > 2000 || t1 <= t0 || t0 < 0 || !sane(t0, t1) || frame < 0 || frame > 4 || mx < 1 || mx > 64) return false;
            if (t1 - t0 > ID_SPAN_MAX_S) return refuse(req, "BRG_HIST_IDT", "ID traces: at most " + std::to_string(ID_SPAN_MAX_S / 86400) + " days at a time");
            if (ln == -3) return refuse(req, "BRG_HIST_IDT", "no such VFO: " + a[1]);
            if (ln >= 0) return post_question(page, 3, Q_LANE, [=] { if (g_worker) reply(g_worker->lane_ids(req, ln, t0, t1, frame, true, rows, mx, "", hs), true); });
            return post_question(page, 3, track ? Q_VFOS : vfo, [=] { if (g_worker) reply(g_worker->ids_traces(req, vfo, track, t0, t1, rows, frame, mx, hs), true); });
        }
        // ---- an ID on every frequency, jumping to activity (2026-12-06)
        // a subject: a VFO (0..15), T<track>, I<track>.<hex>, X<plugin>.<hex> - 0 malformed (no answer), 1 right, 2 a
        // VFO number the receiver has no question slot for (refused: an unknown subject)
        auto subject = [&](const std::string& v, Worker::Subj* s) {
            s->text = v;
            if (v.empty()) return 0;
            if (v[0] == 'I') {
                // (as the receiver writes it: lowercase hex, an ID text, the track's digits without a leading 0)
                s->kind = 2;
                return bids::parse_handle(v, &s->track, &s->tid) && !s->tid.empty() && bids::handle(s->track, s->tid) == v ? 1 : 0;
            }
            if (v[0] == 'X') {
                s->kind = 3;
                return bids::parse_xhandle(v, &s->plugin, &s->tid) ? 1 : 0;
            }
            if (v[0] == 'L') {
                s->kind = 4;
                const int l = lane_of(v);
                s->vfo = l;
                return l >= 0 ? 1 : l == -3 ? 2 : 0;
            }
            if (!strict_who(v) || !who(v, &s->vfo, &s->track)) return 0;
            if (v[0] == 'T') {
                s->kind = 1;
                return 1;
            }
            s->kind = 0;
            return s->vfo >= 0 && s->vfo < Q_VFOS ? 1 : 2;
        };
        auto slot_of = [](const Worker::Subj& s) { return s.kind == 0 ? s.vfo : s.kind == 1 ? Q_VFOS : s.kind == 4 ? Q_LANE : Q_ID; };
        if (cmd.rfind("BRG_HIST_LANES:", 0) == 0) {
            // BRG_HIST_LANES:<req>:<t0 s>:<t1 s>:<cols 16..2000> - which decimator recorded which frequency when (t0 / t1:
            // digits with an optional fraction - floored)
            const std::vector<std::string> a = split(15);
            // (the lanes' bearings, 2026-12-15) an optional 5th field P<frame 0..4>: each lane's "pk" in that frame; (a
            // segmented time axis) S<segments>:S in place of <t0>:<t1>, cols = the segments' columns (1..2000)
            if ((a.size() != 4 && a.size() != 5) || !digits(a[0], false) || !digits(a[3], false) || a[3].size() > 4) return false;
            // (P<frame>.<vfo>: that lane's only - a fourth of the cost)
            int pkf = -1, pkl = -1;
            if (a.size() == 5) {
                const std::string& pf = a[4];
                if (pf.size() < 2 || pf[0] != 'P' || pf[1] < '0' || pf[1] > '4') return false;
                pkf = pf[1] - '0';
                if (pf.size() > 2) {
                    if (pf[2] != '.' || !digits(pf.substr(3), false) || pf.size() > 5) return false;
                    pkl = std::stoi(pf.substr(3));
                    if (pkl >= Q_VFOS) return false;
                }
            }
            if (!a[1].empty() && a[1][0] == 'S') {
                std::vector<Worker::Seg> segs;
                int64_t total = 0;
                if (cmd.size() > 64 * 1024 || a[0].size() > 10 || a[2] != "S" || !seglist(a[1], &segs, &total)) return false;
                const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
                const int cols = std::stoi(a[3]);
                if (cols != total || cols < 1 || cols > 2000) return false;
                if (segs.back().b - segs.front().a > 400LL * 86400) return refuse(req, "BRG_HIST_LANES", "lanes: at most 400 days at a time");
                return post_question(page, 7, Q_LANE, [=] { if (g_worker) g_worker->lanes_qs(req, segs, true, pkf, pkl, reply, page); });
            }
            int64_t tt[2];
            for (int i = 0; i < 2; i++) {
                const std::string& ts = a[1 + i];
                const size_t dot = ts.find('.');
                const std::string ti = ts.substr(0, dot);
                if (!digits(ti, false) || ti.size() > 12 || (dot != std::string::npos && (dot + 1 >= ts.size() || ts.size() - dot - 1 > 9 ||
                                                                                         ts.find_first_not_of("0123456789", dot + 1) != std::string::npos)))
                    return false;
                tt[i] = std::stoll(ti);
            }
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            const int cols = std::stoi(a[3]);
            const int64_t t0 = tt[0], t1 = tt[1];
            if (cols < 16 || cols > 2000 || t1 <= t0) return false;
            if (t1 - t0 > 400LL * 86400) return refuse(req, "BRG_HIST_LANES", "lanes: at most 400 days at a time");
            return post_question(page, 7, Q_LANE, [=] { if (g_worker) g_worker->lanes_q(req, t0, t1, cols, reply, page, pkf, pkl); });
        }
        if (cmd.rfind("BRG_HIST_ATS:", 0) == 0) {
            // BRG_HIST_ATS:<req>:<subject>:<t0 s>:<t1 s>[:<frame>] - every stored second's moment answer (a window to play)
            const std::vector<std::string> a = split(13);
            if (a.size() < 4 || a.size() > 5 || !digits(a[0], false) || !digits(a[2], false) || !digits(a[3], false) || a[2].size() > 12 || a[3].size() > 12 ||
                (a.size() > 4 && (!digits(a[4], false) || a[4].size() > 1)))
                return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            Worker::Subj s;
            const int sk = subject(a[1], &s);
            const int64_t t0 = std::stoll(a[2]), t1 = std::stoll(a[3]);
            const int frame = a.size() > 4 ? std::stoi(a[4]) : 0;
            if (sk == 0 || t1 <= t0 || frame < 0 || frame > 4) return false;
            if (sk == 2) return refuse(req, "BRG_HIST_ATS", "no such VFO: " + a[1]);
            if (t1 - t0 > ATS_MAX_S) return refuse(req, "BRG_HIST_ATS", "moments: at most " + std::to_string(ATS_MAX_S) + " s at a time");
            return post_question(page, 8, slot_of(s), [=] { if (g_worker) reply(g_worker->moments(req, s, t0, t1, frame), false); });
        }
        if (cmd.rfind("BRG_HIST_IDW:", 0) == 0) {
            // BRG_HIST_IDW:<req>:<plugin>:<hex of the ID text> - where the ID was heard (the directory)
            const std::vector<std::string> a = split(13);
            std::string tid;
            if (a.size() != 3 || !digits(a[0], false) || !bids::plugin_ok(a[1]) || a[2].empty() || a[2].size() > 600 || !bids::unhex_lc(a[2], &tid)) return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            const std::string plugin = a[1];
            return post_question(page, 4, Q_ID, [=] { if (g_worker) reply(g_worker->ids_where(req, plugin, tid), false); });
        }
        if (cmd.rfind("BRG_HIST_NEXT:", 0) == 0) {
            // BRG_HIST_NEXT:<req>:<subject>:<t>:<dir -1 | 1>:<gap 1..86400> - the nearest run of heard seconds beyond t
            const std::vector<std::string> a = split(14);
            if (a.size() != 5 || !digits(a[0], false)) return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            Worker::Subj s;
            const int sk = subject(a[1], &s);
            // (t: epoch seconds, digits with an optional fraction - floored)
            const std::string& ts = a[2];
            const size_t dot = ts.find('.');
            const std::string ti = ts.substr(0, dot);
            if (!digits(ti, false) || ti.size() > 12 || (dot != std::string::npos && (dot + 1 >= ts.size() || ts.size() - dot - 1 > 9 ||
                                                                                     ts.find_first_not_of("0123456789", dot + 1) != std::string::npos)))
                return false;
            if ((a[3] != "-1" && a[3] != "1") || !digits(a[4], false) || a[4].size() > 5) return false;
            const int64_t t = std::stoll(ti), gap = std::stoll(a[4]);
            const int dir = a[3] == "1" ? 1 : -1;
            if (gap < 1 || gap > 86400 || sk == 0) return false;
            if (sk == 2) return refuse(req, "BRG_HIST_NEXT", "no such VFO: " + a[1]);
            return post_question(page, 5, slot_of(s), [=] { if (g_worker) reply(g_worker->next_run(req, s, t, dir, gap), false); });
        }
        if (cmd.rfind("BRG_HIST_ACT:", 0) == 0) {
            // BRG_HIST_ACT:<req>:<subject>:<t0 s>:<t1 s>:<rows 1..2000> - heard seconds per row (0:0 the whole recording)
            const std::vector<std::string> a = split(13);
            if (a.size() != 5 || !digits(a[0], false) || !digits(a[2], false) || !digits(a[3], false) || !digits(a[4], false) || a[2].size() > 12 ||
                a[3].size() > 12 || a[4].size() > 4)
                return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            Worker::Subj s;
            const int sk = subject(a[1], &s);
            const int64_t t0 = std::stoll(a[2]), t1 = std::stoll(a[3]);
            const int rows = std::stoi(a[4]);
            if (sk == 0 || rows < 1 || rows > 2000 || (t1 <= t0 && !(t0 == 0 && t1 == 0))) return false;
            if (sk == 2) return refuse(req, "BRG_HIST_ACT", "no such VFO: " + a[1]);
            return post_question(page, 6, slot_of(s), [=] { if (g_worker) reply(g_worker->activity(req, s, t0, t1, rows), true); });
        }
        if (cmd.rfind("BRG_HIST_RUNS:", 0) == 0) {
            // BRG_HIST_RUNS:<req>:<subject>:<t0 s>:<t1 s>:<gap 1..86400>:<max 1..400> - the heard runs of [t0, t1) (t0 / t1:
            // digits with an optional fraction - floored)
            const std::vector<std::string> a = split(14);
            if (a.size() != 6 || !digits(a[0], false) || a[0].size() > 10 || !digits(a[4], false) || a[4].size() > 5 || !digits(a[5], false) || a[5].size() > 3) return false;
            int64_t tt[2];
            if (!epoch_s(a[2], &tt[0]) || !epoch_s(a[3], &tt[1])) return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(a[0]));
            Worker::Subj s;
            const int sk = subject(a[1], &s);
            const int64_t t0 = tt[0], t1 = tt[1], gap = std::stoll(a[4]);
            const int mx = std::stoi(a[5]);
            if (sk == 0 || t1 <= t0 || gap < 1 || gap > 86400 || mx < 1 || mx > RUNS_MAX) return false;
            if (sk == 2) return refuse(req, "BRG_HIST_RUNS", "no such VFO: " + a[1]);
            if (t1 - t0 > 400LL * 86400) return refuse(req, "BRG_HIST_RUNS", "runs: at most 400 days at a time");
            return post_question(page, 10, slot_of(s), [=] { if (g_worker) reply(g_worker->runs_q(req, s, t0, t1, gap, mx), false); });
        }
        if (cmd.rfind("BRG_HIST_Q:", 0) == 0) {
            // BRG_HIST_Q:<req>:<vfo | T<track>>:<t0 s>:<t1 s>:<rows>
            if (!fields(11, 5, &f)) return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(f[0]));
            int vfo = 0;
            int64_t track = 0;
            const int ln = lane_of(f[1]);   // (L<vfo>: a lane)
            if (ln < -1 || (ln == -1 && (!who(f[1], &vfo, &track) || (!track && (vfo < 0 || vfo >= Q_VFOS))))) return false;
            const int64_t t0 = std::stoll(f[2]), t1 = std::stoll(f[3]);
            // <rows>[:<frame>] (protocol 3: the bearing frame, 0 as recorded)
            const size_t c = f[4].find(':');
            const int rows = std::stoi(f[4].substr(0, c));
            const int frame = c == std::string::npos ? 0 : std::stoi(f[4].substr(c + 1));
            if (rows < 1 || rows > 2000 || t1 <= t0 || t0 < 0 || !sane(t0, t1) || t1 - t0 > 400LL * 86400 || frame < 0 || frame > 4) return false;
            if (ln >= 0) return post_question(page, 0, Q_LANE, [=] { if (g_worker) reply(g_worker->histogram(req, -1, t0, t1, rows, frame, 0, ln), true); });
            return post_question(page, 0, track ? Q_VFOS : vfo, [=] { if (g_worker) reply(g_worker->histogram(req, vfo, t0, t1, rows, frame, track), true); });
        }
        if (cmd.rfind("BRG_HIST_AT:", 0) == 0) {
            // BRG_HIST_AT:<req>:<vfo | T<track>>:<t0 s>:<t1 s>:<bearing deg | -1>
            if (!fields(12, 5, &f)) return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(f[0]));
            int vfo = 0;
            int64_t track = 0;
            const int ln = lane_of(f[1]);   // (L<vfo>: a lane)
            if (ln < -1 || (ln == -1 && (!who(f[1], &vfo, &track) || (!track && (vfo < 0 || vfo >= Q_VFOS))))) return false;
            const int64_t t0 = std::stoll(f[2]), t1 = std::stoll(f[3]);
            const size_t c = f[4].find(':');
            const double b = std::stod(f[4].substr(0, c));
            const int frame = c == std::string::npos ? 0 : std::stoi(f[4].substr(c + 1));
            // [:<frame>[:1]] - 1: the IDs of the moment too (IDs in the history; an older receiver's stoi reads the frame and stops)
            const size_t c2 = c == std::string::npos ? std::string::npos : f[4].find(':', c + 1);
            const bool with_ids = c2 != std::string::npos && f[4].substr(c2 + 1) == "1";
            if (t1 < t0 || t0 < 0 || !sane(t0, t1) || t1 - t0 > 40LL * 86400 || !is_finite_value(b) || frame < 0 || frame > 4) return false;
            // (the moment's IDs: one graph row - at most ID_MOMENT_MAX_S)
            if (with_ids && t1 - t0 > ID_MOMENT_MAX_S) return refuse(req, "BRG_HIST_AT", "a moment's IDs: at most " + std::to_string(ID_MOMENT_MAX_S) + " s at a time");
            if (ln >= 0)
                return post_question(page, 1, Q_LANE, [=] { if (g_worker) reply(g_worker->lobe_at(req, -1, t0, t1, b < 0 ? -1.0 : wrap360(b), frame, 0, with_ids, ln), false); });
            return post_question(page, 1, track ? Q_VFOS : vfo,
                                 [=] { if (g_worker) reply(g_worker->lobe_at(req, vfo, t0, t1, b < 0 ? -1.0 : wrap360(b), frame, track, with_ids), false); });
        }
        if (cmd.rfind("BRG_HIST_TRACKS:", 0) == 0) {
            // BRG_HIST_TRACKS:<req> - the earlier frequencies' list, answered at once (built from the shared state)
            const std::string r = cmd.substr(16);
            size_t n = 0;
            const uint32_t req = static_cast<uint32_t>(std::stoul(r, &n));
            if (n != r.size()) return false;
            reply(tracks_message(req), false);
            return true;
        }
    } catch (const std::exception&) {
        return false;
    }
    return false;
}

std::vector<std::string> live_rows(int vfo, uint64_t* seq, size_t max) {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lk(live_mu);
    auto it = live.find(vfo);
    if (it == live.end()) return out;
    const auto& rows = it->second.rows;
    size_t i = rows.size();
    while (i > 0 && rows[i - 1].first > *seq && rows.size() - i < max) i--;
    for (; i < rows.size(); i++) out.push_back(rows[i].second);
    if (!rows.empty()) *seq = std::max(*seq, rows.back().first);
    return out;
}

}  // namespace bhist
