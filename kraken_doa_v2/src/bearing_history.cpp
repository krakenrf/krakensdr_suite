// Bearing history: the always-on, bounded store behind the page's bearing
// waterfall and long-term bearing histogram, and the DoA recording - the
// legacy rows, their exports and the LOG_* session (bearing_history.hpp,
// docs/dev/bearing-history.md).
#include "bearing_history.hpp"

#include "channel_manager.hpp"
#include "decimator_manager.hpp"
#include "doa_logger.hpp"
#include "globals.hpp"
#include "playback.hpp"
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
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#ifdef __linux__
#include <pthread.h>
#endif

namespace bhist {

namespace {

const char* const DB_FILE = "bearing_history.sqlite";
constexpr int64_t FLUSH_MS = 5000;          // rows are written in one transaction this often
constexpr int64_t BOUND_MS = 60000;         // the size limit is checked this often
constexpr int64_t CLOSE_LAG_MS = 1500;      // a second is closed this long after its end (frames come late)
constexpr int64_t RETUNE_GRACE_MS = 6000;   // after a VFO moved: not watched while its DoA is stale
constexpr int64_t GONE_MS = 3000;           // a VFO not seen this long lets go of its track
constexpr size_t QUEUE_MAX = 20000;         // frames waiting for the thread
constexpr size_t RQUEUE_MAX = 20000;        // legacy rows waiting for the thread
constexpr int64_t KEEP_S = 600;             // the size limit never deletes the last 10 minutes
constexpr int64_t SYNC_MS = 30000;          // a session's file is made durable this often (as the logger did)
constexpr int EXPORT_CHUNK = 500;
constexpr size_t HANDOFF_MAX = 10000;       // rows waiting for a session's file at most (~3 KB each: ~30 MB)           // rows read + written per step of an export
constexpr double CSV_ROW_BYTES = 2400, SQL_ROW_BYTES = 460;   // an exported row's size (estimates for the free-space check)
constexpr int64_t FREE_RESERVE = 100LL << 20; // an export leaves this much of the disk free
constexpr double BASE_SIGMA_DEG = 2.0;      // as rdf_mapper: MUSIC / site spread of one frame
// hist encoding (mins): u = 20 log2(1 + 16 v), v = confidence-weighted frames in the bin
constexpr double HIST_K = 20.0, HIST_S = 16.0;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}
// intervals (flush, size check, a session's sync): not the wall clock, which can jump
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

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

std::string deflate_bytes(const uint8_t* d, size_t n) {
    uLongf len = compressBound(static_cast<uLong>(n));
    std::string out(len, '\0');
    if (compress2(reinterpret_cast<Bytef*>(out.data()), &len, d, static_cast<uLong>(n), 6) != Z_OK) return {};
    out.resize(len);
    return out;
}

bool inflate_bytes(const void* src, int len, uint8_t* dst, size_t n) {
    if (!src || len <= 0) return false;
    if (static_cast<size_t>(len) == n) {   // stored as it is (deflate didn't make it smaller)
        std::memcpy(dst, src, n);
        return true;
    }
    uLongf out = static_cast<uLongf>(n);
    return uncompress(dst, &out, static_cast<const Bytef*>(src), static_cast<uLong>(len)) == Z_OK && out == n;
}

template <typename T> void put(std::string& s, T v) { s.append(reinterpret_cast<const char*>(&v), sizeof v); }

// a legacy row's spectrum (the SQLite format's u8 blob): byte 0 = the codec -
// 1: the differences of neighbouring bins (mod 256) deflated, 0: as it is.
// The MUSIC spectrum is smooth: its differences are small and pack ~2x better
std::string pack_spec(const std::vector<uint8_t>& u) {
    std::vector<uint8_t> d(u.size());
    for (size_t i = 0; i < u.size(); i++) d[i] = static_cast<uint8_t>(u[i] - (i ? u[i - 1] : 0));
    std::string z = deflate_bytes(d.data(), d.size());
    if (!z.empty() && z.size() < u.size()) return std::string(1, '\1') + z;
    return std::string(1, '\0') + std::string(reinterpret_cast<const char*>(u.data()), u.size());
}
bool unpack_spec(const void* src, int len, uint8_t* out, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(src);
    if (!b || len < 2) return false;
    if (b[0] == 0) {
        if (static_cast<size_t>(len - 1) != n) return false;
        std::memcpy(out, b + 1, n);
        return true;
    }
    if (b[0] != 1) return false;
    uLongf o = static_cast<uLongf>(n);
    if (uncompress(out, &o, b + 1, static_cast<uLong>(len - 1)) != Z_OK || o != n) return false;
    for (size_t i = 1; i < n; i++) out[i] = static_cast<uint8_t>(out[i] + out[i - 1]);
    return true;
}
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
struct Shared {
    std::mutex mu;
    std::map<int64_t, Track> tracks;
    std::map<int, int64_t> vfo_track;      // a VFO's current (or last) track
    std::map<int, int64_t> vfo_seen_ms;    // when a VFO was last watched (steady ms)
    int64_t bytes = 0, file_bytes = 0, oldest_s = 0, rows_s = 0;
    int64_t recs_since_s = 0;              // the legacy rows are stored from then on (format 2; older seconds: rebuilt from secs)
    int64_t trimmed_s = 0;                 // the size limit deleted everything before this
    std::string err;                       // the database could not be opened
    std::string write_err;                 // the last write failed (cleared by the next good one)
    bool sandbox = false;
    uint64_t ver = 1, sent_ver = 0;
    int64_t sent_ms = 0;
};
Shared& SH() {
    static Shared* s = new Shared;   // never destroyed: threads may run while the process exits
    return *s;
}

std::atomic<bool> g_on{true};
std::atomic<double> g_mb{DEFAULT_MB};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_running{false};
std::atomic<int> g_interval_ms{1000};       // the legacy rows' interval (LOG_INTERVAL:)
std::atomic<bool> g_mb_known{false};
std::atomic<bool> g_restored{false};        // the settings replay ran: the tuning is known (before it the
                                            // receiver takes heimdall's data for its default 100 MHz)        // the persisted size limit is set: nothing is trimmed before
std::atomic<uint64_t> g_delivered{0};       // legacy rows numbered up to this are written (or dropped) by the worker
std::atomic<bool> g_sess_any{false};        // a session wants the rows the worker writes
std::atomic<bool> g_files_changed{false};
std::atomic<bool> g_db_ready{false};

// --- the legacy rows' pacing per VFO (cap_mu): the frame stamp last taken and
// the next row's due time (a grid of the interval)
struct Pace {
    int64_t last = 0, due = 0;
};
std::mutex cap_mu;
std::map<int, Pace> cap_last;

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
    std::array<uint8_t, BINS> lobe;
    float conf, sig;
    uint32_t flags;
    double lat, lon, hdg, spd;
};
std::mutex q_mu;
std::condition_variable q_cv;
std::deque<QF> qf;
std::deque<std::pair<uint64_t, DoaRecord>> qr;   // legacy rows (music_frame), numbered in queue order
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

// ============================================================================
// The database (the worker thread only)
// ============================================================================
struct Db {
    sqlite3* db = nullptr;
    sqlite3_stmt *ins_sec = nullptr, *ins_min = nullptr, *get_min = nullptr, *ins_rec = nullptr;
    bool open() {
        if (sqlite3_open(DB_FILE, &db) != SQLITE_OK) {
            std::cerr << "Bearing history: cannot open " << DB_FILE << ": " << (db ? sqlite3_errmsg(db) : "?") << std::endl;
            if (db) sqlite3_close(db);
            db = nullptr;
            return false;
        }
        sqlite3_busy_timeout(db, 2000);
        // incremental auto-vacuum (takes effect on a new file only): bound()
        // can give space back after the limit was lowered or a delete
        const char* schema =
            "PRAGMA auto_vacuum=INCREMENTAL;"
            "PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=NORMAL;"
            "PRAGMA journal_size_limit=4194304;"   // the WAL back to <= 4 MB after a checkpoint
            "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);"
            "CREATE TABLE IF NOT EXISTS tracks(id INTEGER PRIMARY KEY, freq_hz INTEGER, tid TEXT, first_s INTEGER, last_s INTEGER);"
            "CREATE TABLE IF NOT EXISTS secs(t INTEGER NOT NULL, track INTEGER NOT NULL, nf INTEGER NOT NULL, snr INTEGER,"
            " sq INTEGER, conf INTEGER, pk INTEGER, flags INTEGER, lat INTEGER, lon INTEGER, hdg INTEGER, spd INTEGER,"
            " sig INTEGER, lobe BLOB, PRIMARY KEY(t, track)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS mins(t INTEGER NOT NULL, track INTEGER NOT NULL, nsec INTEGER, non INTEGER,"
            " nfr INTEGER, snr INTEGER, hist BLOB, PRIMARY KEY(t, track)) WITHOUT ROWID;"
            // format 2: the legacy DoA rows (a format-1 file - the bearing
            // history before it was the DoA recording - gets them from now on;
            // its sel table, of the first round's regions, is left alone)
            "CREATE TABLE IF NOT EXISTS recs(t INTEGER NOT NULL, track INTEGER NOT NULL, vfo INTEGER, dt INTEGER,"
            " brg REAL, conf REAL, pw REAL, lp REAL, freq INTEGER, ant INTEGER, sid INTEGER, lat REAL, lon REAL,"
            " hdg REAL, hs INTEGER, smax REAL, spec BLOB, PRIMARY KEY(t, track)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS strs(id INTEGER PRIMARY KEY, s TEXT UNIQUE);"
            "INSERT OR IGNORE INTO meta(key, value) VALUES('format', '2');";
        char* e = nullptr;
        if (sqlite3_exec(db, schema, nullptr, nullptr, &e) != SQLITE_OK) {
            std::cerr << "Bearing history: " << (e ? e : "schema error") << std::endl;
            sqlite3_free(e);
            sqlite3_close(db);
            db = nullptr;
            return false;
        }
        const std::string fmt = text("SELECT value FROM meta WHERE key='format'");
        if (fmt == "1") {
            exec("UPDATE meta SET value='2' WHERE key='format'");
            std::cout << "Bearing history: " << DB_FILE << " now keeps the DoA rows too (format 1 -> 2): "
                         "an export of the time before gives rows rebuilt from the stored seconds" << std::endl;
        }
        const std::string since = "INSERT OR IGNORE INTO meta(key, value) VALUES('recs_since', '" + std::to_string(now_ms() / 1000) + "')";
        exec(since.c_str());
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO secs VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &ins_sec, nullptr);
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO mins VALUES(?,?,?,?,?,?,?)", -1, &ins_min, nullptr);
        sqlite3_prepare_v2(db, "SELECT nsec, non, nfr, snr, hist FROM mins WHERE t=? AND track=?", -1, &get_min, nullptr);
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO recs VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &ins_rec, nullptr);
        return ins_sec && ins_min && get_min && ins_rec;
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
        for (auto* s : {ins_sec, ins_min, get_min, ins_rec})
            if (s) sqlite3_finalize(s);
        ins_sec = ins_min = get_min = ins_rec = nullptr;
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
};
struct Min {
    std::array<float, BINS> hist{};
    int nsec = 0, non = 0, nfr = 0, snr = -128;
};
using SK = std::pair<int64_t, int64_t>;   // (track, epoch s / minute start s)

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
            sqlite3_bind_text(st, 2, tid.c_str(), -1, SQLITE_TRANSIENT);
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
        if (!S.tracks.empty())
            std::cout << "Bearing history: " << S.tracks.size() << " frequencies" << std::endl;
    }

    // ---- frames -> the open seconds / minutes
    void take(const QF& f) {
        const int64_t tr = track_for(f.vfo, f.freq);
        if (!tr) return;
        const int64_t s = f.t_ms / 1000;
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
        Min& m = mins[{tr, s - (s % 60 + 60) % 60}];
        if (tot > 0)
            for (int k = 0; k < BINS; k++) m.hist[k] += f.conf * f.lobe[k] / tot;
        m.nfr++;
    }

    // ---- a legacy row (music_frame) -> written with the next flush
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
        if (multi_tuner_mode() || !doa_enabled.load() || doa_is_calibrating()) return;
        const double centre = ChannelManager::get_frequency(active_channel.load());
        const int64_t s = t / 1000;
        const int64_t ts = steady_ms();   // (the retune grace and "gone": not the wall clock, which can jump)
        for (const auto& dec : decimator_manager.getAllDecimators()) {
            if (!dec || !dec->music_processor || dec->being_deleted.load()) continue;
            auto& mp = *dec->music_processor;
            if (!mp.isEnabled()) continue;
            const int id = dec->id;
            const double freq = centre + dec->frequency_offset_hz.load();
            auto vf = vfo_freq.find(id);
            if (vf == vfo_freq.end() || std::fabs(vf->second - freq) > RETUNE_HZ) vfo_moved_ms[id] = ts;
            vfo_freq[id] = freq;
            // just moved and its DoA still the old frequency's (the retune hold): not watched yet
            if (mp.isResultStale() && ts - vfo_moved_ms[id] < RETUNE_GRACE_MS) continue;
            const int64_t tr = track_for(id, freq);
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                SH().vfo_seen_ms[id] = ts;
            }
            if (!tr) continue;
            Sec& x = secs[{tr, s}];
            x.vfo = id;
            x.mon = true;
            float snr;
            if (vlvl::snr_db(id, &snr) && is_finite_value(snr)) x.snr = std::max(x.snr, static_cast<int>(std::clamp(std::lround(snr), -127L, 127L)));
            x.sq = (dec->squelch_enabled.load() ? 1 : 0) | (dec->squelch_open.load() ? 2 : 0);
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

    void flush() {
        if (!db.db || (ready.empty() && ready_min.empty() && ready_rec.empty())) {
            mark_flushed();
            return;
        }
        // every statement's result counts (a full disk, a read-only medium):
        // the first failure is the status' error, the transaction rolled back
        int rc_bad = SQLITE_OK;
        auto chk = [&](int rc) {
            if (rc != SQLITE_DONE && rc != SQLITE_OK && rc != SQLITE_ROW && rc_bad == SQLITE_OK) rc_bad = rc;
        };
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
            sqlite3_bind_int(st, 15, compass ? 1 : 0);
            sqlite3_bind_double(st, 16, smax);
            sqlite3_bind_blob(st, 17, z.data(), static_cast<int>(z.size()), SQLITE_TRANSIENT);
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
        }
        std::map<int64_t, int64_t> last;   // track -> its newest second
        for (const auto& [k, x] : ready) {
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
                const uint32_t flags = (x.fand & (F_POS | F_NORTH | F_HDG_OK)) | (x.flast & (F_STATIC | F_COMPASS));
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
                // a noise-like second (MUSIC with nothing to point at: conf < 0.5)
                // in 16 levels - its lobe hardly compresses (~365 bytes, 120 so);
                // a lobe deflate doesn't shrink is stored as it is (inflate_bytes)
                if (x.csum / x.nf < 0.5)
                    for (auto& b : u) b = static_cast<uint8_t>(b & 0xF0);
                std::string z = deflate_bytes(u.data(), BINS);
                if (z.empty() || z.size() >= static_cast<size_t>(BINS)) z.assign(reinterpret_cast<const char*>(u.data()), BINS);
                sqlite3_bind_blob(st, 14, z.data(), static_cast<int>(z.size()), SQLITE_TRANSIENT);
            } else {
                for (int c = 6; c <= 14; c++) sqlite3_bind_null(st, c);
            }
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            int64_t& l = last[k.first];
            l = std::max(l, k.second);
        }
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
                uint8_t u[BINS];
                if (inflate_bytes(sqlite3_column_blob(g, 4), sqlite3_column_bytes(g, 4), u, BINS))
                    for (int i = 0; i < BINS; i++) m.hist[i] += static_cast<float>((std::exp2(u[i] / HIST_K) - 1) / HIST_S);
            }
            sqlite3_reset(g);
            uint8_t u[BINS];
            for (int i = 0; i < BINS; i++)
                u[i] = static_cast<uint8_t>(std::clamp(std::lround(HIST_K * std::log2(1 + HIST_S * m.hist[i])), 0L, 255L));
            sqlite3_stmt* st = db.ins_min;
            sqlite3_bind_int64(st, 1, k.second);
            sqlite3_bind_int64(st, 2, k.first);
            sqlite3_bind_int(st, 3, m.nsec);
            sqlite3_bind_int(st, 4, m.non);
            sqlite3_bind_int(st, 5, m.nfr);
            if (m.snr > -128) sqlite3_bind_int(st, 6, m.snr);
            else sqlite3_bind_null(st, 6);
            std::string z = deflate_bytes(u, BINS);
            if (z.empty() || z.size() >= static_cast<size_t>(BINS)) z.assign(reinterpret_cast<const char*>(u), BINS);
            sqlite3_bind_blob(st, 7, z.data(), static_cast<int>(z.size()), SQLITE_TRANSIENT);
            chk(sqlite3_step(st));
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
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
        if (rc_bad == SQLITE_OK) chk(sqlite3_exec(db.db, "COMMIT", nullptr, nullptr, nullptr));
        std::string werr;
        if (rc_bad != SQLITE_OK) {
            werr = std::string("cannot write ") + DB_FILE + ": " + sqlite3_errstr(rc_bad);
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
    }
    void hand_to_session();
    // rows numbered up to the last swap are written (or dropped): a session
    // ending at a number below it is complete
    void mark_flushed();

    // ---- the size limit. Past it the oldest data goes first: seconds and rows
    // an hour at a time while they reach back more than 2 h (the minutes stay),
    // then minutes older than the oldest second a day at a time, then seconds,
    // rows and minutes 10 minutes at a time (steps sized to the excess). Never
    // deleted: the last KEEP_S (10 min) before the newest stored second, and the
    // last KEEP_S before now. "2 h" and "10 min" are measured from the newest
    // stored second, not from the wall clock: after the clock went back past
    // the stored data it is no reference (nothing was older than now - 10 min:
    // the limit stopped working), and after it jumped forward it would protect
    // nothing. So the store shrinks from its old end only (by timestamp; rows
    // recorded after a backward jump carry the earlier times and go first,
    // except the clock's last 10 minutes) and exceeds the limit by at most what
    // two 10-minute windows add (one when the clock is right). Not before the
    // persisted limit is known (g_mb_known: main applies it before start()).
    void bound(int64_t t) {
        if (!db.db || !g_mb_known.load()) return;
        const double mb = g_mb.load();
        auto used = [&] {
            return (db.scalar("PRAGMA page_count") - db.scalar("PRAGMA freelist_count")) * db.scalar("PRAGMA page_size");
        };
        const int64_t now_s = t / 1000;
        // the clock's present (rows recorded in its last 10 minutes)
        const int64_t pa = now_s - KEEP_S, pb = now_s + 60;
        char q[400];
        // the oldest second of a table outside the present window (0: none); scale 1000 for recs (ms)
        auto oldest = [&](const char* tb, int64_t scale) {
            snprintf(q, sizeof q, "SELECT IFNULL(MIN(t), 0) FROM %s WHERE t < %lld OR t >= %lld", tb, static_cast<long long>(pa * scale),
                     static_cast<long long>(pb * scale));
            return db.scalar(q) / scale;
        };
        int64_t u = used(), prev_cut = -1, prev_cut_m = -1;
        for (int guard = 0; guard < 4000 && u > mb * 1e6; guard++) {
            // the reference: the newest stored second
            const int64_t ref = std::max({db.scalar("SELECT IFNULL(MAX(t), 0) FROM secs"), db.scalar("SELECT IFNULL(MAX(t), 0) FROM recs") / 1000,
                                          db.scalar("SELECT IFNULL(MAX(t), 0) FROM mins")});
            if (!ref) break;
            int64_t s0 = oldest("secs", 1);
            const int64_t r0 = oldest("recs", 1000);
            if (r0 && (!s0 || r0 < s0)) s0 = r0;
            const int64_t m0 = oldest("mins", 1);
            // a cut from x stops below the present window when that lies above x
            auto below_present = [&](int64_t x, int64_t cap) { return x < pa && pa < cap ? pa : cap; };
            // a step from `from` of at most `maxs` seconds, shorter where the rows
            // are dense (every frame x several VFOs: an hour can be hundreds of
            // MB) - about what the excess needs, at least 10 s
            auto step = [&](int64_t from, int64_t maxs) {
                snprintf(q, sizeof q, "SELECT COUNT(*) FROM recs WHERE t >= %lld AND t < %lld", static_cast<long long>(from) * 1000,
                         static_cast<long long>(from + maxs) * 1000);
                const int64_t nr = db.scalar(q);
                snprintf(q, sizeof q, "SELECT COUNT(*) FROM secs WHERE t >= %lld AND t < %lld", static_cast<long long>(from),
                         static_cast<long long>(from + maxs));
                const double frees = nr * 200.0 + db.scalar(q) * 120.0;   // ~bytes a row / a second
                const double excess = u - mb * 1e6;
                if (!(frees > 0)) return maxs;
                return std::clamp<int64_t>(std::llround(maxs * std::min(1.0, 1.2 * excess / frees)), 10, maxs);
            };
            int64_t lo = 0, cut = 0, lo_m = 0, cut_m = 0;   // seconds + rows in [lo, cut); minutes in [lo_m, cut_m)
            if (s0 && s0 < ref - 2 * 3600) {
                lo = s0;
                cut = std::min(s0 + step(s0, 3600), below_present(s0, ref - 2 * 3600));
            } else if (m0 && m0 < (s0 ? s0 : ref - KEEP_S)) {
                lo_m = m0;
                cut_m = std::min(m0 + 86400, below_present(m0, s0 ? s0 : ref - KEEP_S));
            } else {
                const int64_t base = s0 && m0 ? std::min(s0, m0) : std::max(s0, m0);
                if (!base) break;
                lo = lo_m = base;
                cut = cut_m = std::min(base + step(base, 600), below_present(base, ref - KEEP_S));
                if (cut <= base) break;   // only the newest 10 minutes (and the present) left: kept
            }
            if (cut > lo) {
                snprintf(sql_, sizeof sql_, "DELETE FROM secs WHERE t >= %lld AND t < %lld; DELETE FROM recs WHERE t >= %lld AND t < %lld",
                         static_cast<long long>(lo), static_cast<long long>(cut), static_cast<long long>(lo) * 1000,
                         static_cast<long long>(cut) * 1000);
                db.exec(sql_);
                // trimmed = "nothing before it is stored any more" (but the present
                // window, when the clock is behind the data)
                trimmed_ = std::max(trimmed_, cut);
                snprintf(sql_, sizeof sql_, "INSERT OR REPLACE INTO meta(key, value) VALUES('trimmed_s', '%lld')", static_cast<long long>(trimmed_));
                db.exec(sql_);
                std::lock_guard<std::mutex> lk(SH().mu);
                SH().trimmed_s = trimmed_;
            }
            if (cut_m > lo_m) {
                snprintf(sql_, sizeof sql_, "DELETE FROM mins WHERE t >= %lld AND t < %lld", static_cast<long long>(lo_m), static_cast<long long>(cut_m));
                db.exec(sql_);
            }
            const int64_t u2 = used();
            // a step that deleted nothing twice over (a DELETE failing): stop
            if (u2 >= u && cut == prev_cut && cut_m == prev_cut_m) break;
            prev_cut = cut;
            prev_cut_m = cut_m;
            u = u2;
        }
        // far more free pages than the rolling deletes need (the limit was
        // lowered, a delete): give them back (a file made with auto_vacuum
        // INCREMENTAL - the ones this code creates; older ones keep the size)
        const int64_t ps = db.scalar("PRAGMA page_size"), freep = db.scalar("PRAGMA freelist_count");
        if (ps > 0 && freep * ps > std::max(5e6, 0.1 * mb * 1e6)) {
            const std::string sql = "PRAGMA incremental_vacuum(" + std::to_string(freep - static_cast<int64_t>(0.05 * mb * 1e6 / ps)) + ")";
            db.exec(sql.c_str());
        }
        const int64_t fb = db.scalar("PRAGMA page_count") * ps;
        const int64_t o1 = db.scalar("SELECT IFNULL(MIN(t), 0) FROM mins"), o2 = db.scalar("SELECT IFNULL(MIN(t), 0) FROM secs");
        // (the legacy rows are trimmed with the seconds: their oldest is no older)
        std::lock_guard<std::mutex> lk(SH().mu);
        SH().bytes = u;
        SH().file_bytes = fb;
        SH().oldest_s = o1 && o2 ? std::min(o1, o2) : std::max(o1, o2);
        mark_changed();
    }

    int64_t trimmed_ = 0;
    char sql_[400];

    void drop_open() {
        secs.clear();
        mins.clear();
        ready.clear();
        ready_min.clear();
        ready_rec.clear();
    }

    void run() {
        if (!db.open()) {
            std::lock_guard<std::mutex> lk(SH().mu);
            SH().err = std::string("cannot open ") + DB_FILE;
            mark_changed();
        } else {
            load();
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                trimmed_ = SH().trimmed_s;
            }
            bound(now_ms());
            g_db_ready = true;
        }
        flushed_ms = bounded_ms = steady_ms();
        while (!g_stop.load()) {
            std::deque<QF> fr;
            std::deque<std::pair<uint64_t, DoaRecord>> rr;
            std::deque<std::function<void()>> js;
            int64_t t;
            {
                std::unique_lock<std::mutex> lk(q_mu);
                q_cv.wait_for(lk, std::chrono::milliseconds(200), [] { return !jobs.empty() || g_stop.load(); });
                fr.swap(qf);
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
                    flush();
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
                    flush();
                    std::lock_guard<std::mutex> lk(live_mu);
                    live.clear();
                }
                was_on = on;
            }
            if (on && !sandbox && db.db && g_restored.load()) {
                for (const auto& f : fr)
                    if (!(f.flags & F_SANDBOX)) take(f);
                for (auto& [q, r] : rr) take_rec(q, std::move(r));
                watch(t);
                close(t, false);
            }
            if (ts - flushed_ms >= FLUSH_MS) {
                flush();
                flushed_ms = ts;
            }
            if (ts - bounded_ms >= BOUND_MS) {
                bound(t);
                bounded_ms = ts;
            }
            for (auto& j : js) j();
        }
        close(now_ms(), true);
        if (!sandbox) flush();
        db.close();
    }

    // ---- per-page queries --------------------------------------------------------
    int64_t track_of(int vfo) {
        std::lock_guard<std::mutex> lk(SH().mu);
        auto it = SH().vfo_track.find(vfo);
        return it == SH().vfo_track.end() ? 0 : it->second;
    }

    // BRG_HIST_Q: the time x bearing histogram (binary type 10 sub 1)
    std::string histogram(uint32_t req, int vfo, int64_t t0, int64_t t1, int rows) {
        flush();
        const int64_t tr = track_of(vfo);
        const double bin = static_cast<double>(t1 - t0) / rows;
        std::vector<float> cell(static_cast<size_t>(rows) * BINS, 0.f), marg(BINS, 0.f);
        std::vector<double> mon(rows, 0), onn(rows, 0);
        std::vector<int> snr(rows, -128);
        int north = 0, arr = 0;
        const bool from_secs = bin < 60;
        auto row_of = [&](double tc) { return static_cast<int>(std::floor((t1 - tc) / bin)); };
        if (tr && db.db) {
            sqlite3_stmt* st = nullptr;
            if (from_secs) {
                sqlite3_prepare_v2(db.db, "SELECT t, nf, conf, snr, flags, lobe FROM secs WHERE t>=? AND t<? AND track=?", -1, &st, nullptr);
            } else {
                sqlite3_prepare_v2(db.db, "SELECT t, nsec, non, snr, nfr, hist FROM mins WHERE t>=? AND t<? AND track=?", -1, &st, nullptr);
            }
            if (st) {
                sqlite3_bind_int64(st, 1, from_secs ? t0 : t0 - 59);
                sqlite3_bind_int64(st, 2, t1);
                sqlite3_bind_int64(st, 3, tr);
                uint8_t u[BINS];
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const int64_t t = sqlite3_column_int64(st, 0);
                    const int r = row_of(from_secs ? t + 0.5 : t + 30.0);
                    if (r < 0 || r >= rows) continue;
                    const int sn = sqlite3_column_type(st, 3) == SQLITE_NULL ? -128 : sqlite3_column_int(st, 3);
                    snr[r] = std::max(snr[r], sn);
                    float* c = &cell[static_cast<size_t>(r) * BINS];
                    if (from_secs) {
                        mon[r] += 1;
                        const int nf = sqlite3_column_int(st, 1);
                        if (!nf) continue;
                        onn[r] += 1;
                        (sqlite3_column_int(st, 4) & F_NORTH) ? north++ : arr++;
                        if (!inflate_bytes(sqlite3_column_blob(st, 5), sqlite3_column_bytes(st, 5), u, BINS)) continue;
                        double tot = 0;
                        for (int k = 0; k < BINS; k++) tot += u[k];
                        if (!(tot > 0)) continue;
                        const double w = nf * sqlite3_column_int(st, 2) / 255.0 / tot;
                        for (int k = 0; k < BINS; k++) c[k] += static_cast<float>(w * u[k]);
                    } else {
                        mon[r] += sqlite3_column_int(st, 1);
                        onn[r] += sqlite3_column_int(st, 2);
                        if (!inflate_bytes(sqlite3_column_blob(st, 5), sqlite3_column_bytes(st, 5), u, BINS)) continue;
                        for (int k = 0; k < BINS; k++)
                            if (u[k]) c[k] += static_cast<float>((std::exp2(u[k] / HIST_K) - 1) / HIST_S);
                    }
                }
                sqlite3_finalize(st);
            }
            if (!from_secs) {
                // is the track's history north-referenced? (a look at its newest seconds)
                sqlite3_stmt* q = nullptr;
                if (sqlite3_prepare_v2(db.db, "SELECT flags FROM secs WHERE t>=? AND t<? AND track=? AND nf>0 LIMIT 200", -1, &q,
                                       nullptr) == SQLITE_OK) {
                    sqlite3_bind_int64(q, 1, t0);
                    sqlite3_bind_int64(q, 2, t1);
                    sqlite3_bind_int64(q, 3, tr);
                    while (sqlite3_step(q) == SQLITE_ROW) (sqlite3_column_int(q, 0) & F_NORTH) ? north++ : arr++;
                    sqlite3_finalize(q);
                }
            }
        }
        float vmax = 0;
        for (int r = 0; r < rows; r++)
            for (int k = 0; k < BINS; k++) {
                const float v = cell[static_cast<size_t>(r) * BINS + k];
                vmax = std::max(vmax, v);
                marg[k] += v;
            }
        std::string m;
        m.reserve(64 + static_cast<size_t>(rows) * (BINS + 3) + BINS * 4);
        put<uint32_t>(m, 10);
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
        put<uint32_t>(m, north >= arr ? 1 : 0);
        // cells: 255 * log(1 + 4 v) / log(1 + 4 vmax), row 0 = the newest
        const double lmax = std::log1p(4.0 * vmax);
        for (size_t i = 0; i < cell.size(); i++)
            m += static_cast<char>(lmax > 0 ? std::lround(255.0 * std::log1p(4.0 * cell[i]) / lmax) : 0);
        const double bs = from_secs ? bin : std::max(bin, 60.0);
        for (int r = 0; r < rows; r++) m += static_cast<char>(std::lround(255.0 * std::clamp(mon[r] / bs, 0.0, 1.0)));
        for (int r = 0; r < rows; r++) m += static_cast<char>(std::lround(255.0 * (mon[r] > 0 ? std::clamp(onn[r] / mon[r], 0.0, 1.0) : 0.0)));
        for (int r = 0; r < rows; r++) m += static_cast<char>(static_cast<int8_t>(std::clamp(snr[r], -128, 127)));
        for (int k = 0; k < BINS; k++) put<float>(m, marg[k]);
        return m;
    }

    // BRG_HIST_AT: the stored second in [t0, t1] whose lobe is strongest at
    // the bearing b (b < 0: the one nearest the middle)
    std::string lobe_at(uint32_t req, int vfo, int64_t t0, int64_t t1, double b) {
        flush();
        const int64_t tr = track_of(vfo);
        std::ostringstream o;
        o << "{\"brg_hist_at\":{\"req\":" << req << ",\"vfo\":" << vfo;
        sqlite3_stmt* st = nullptr;
        bool found = false;
        if (tr && db.db &&
            sqlite3_prepare_v2(db.db, "SELECT t, nf, conf, pk, flags, lat, lon, hdg, snr, lobe FROM secs WHERE t>=? AND t<=? AND track=? AND nf>0 LIMIT 50000",
                               -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, t0);
            sqlite3_bind_int64(st, 2, t1);
            sqlite3_bind_int64(st, 3, tr);
            const double mid = 0.5 * (t0 + t1);
            double best = -1;
            uint8_t u[BINS], bu[BINS];
            int64_t bt = 0;
            int bnf = 0, bconf = 0, bpk = 0, bfl = 0, bsnr = -128;
            bool bpos = false, bhdg = false;
            double blat = 0, blon = 0, bh = 0;
            while (sqlite3_step(st) == SQLITE_ROW) {
                if (!inflate_bytes(sqlite3_column_blob(st, 9), sqlite3_column_bytes(st, 9), u, BINS)) continue;
                const int64_t t = sqlite3_column_int64(st, 0);
                const int conf = sqlite3_column_int(st, 2);
                double score;
                if (b >= 0) {
                    int mx = 0;
                    for (int d = -2; d <= 2; d++) mx = std::max<int>(mx, u[(static_cast<int>(std::lround(b)) + d + 720) % BINS]);
                    score = mx * (conf + 1) - 1e-6 * std::fabs(t - mid);
                } else {
                    score = 1e9 - std::fabs(t - mid);
                }
                if (score <= best) continue;
                best = score;
                std::memcpy(bu, u, BINS);
                bt = t;
                bnf = sqlite3_column_int(st, 1);
                bconf = conf;
                bpk = sqlite3_column_int(st, 3);
                bfl = sqlite3_column_int(st, 4);
                bpos = sqlite3_column_type(st, 5) != SQLITE_NULL;
                blat = sqlite3_column_int64(st, 5) / 1e7;
                blon = sqlite3_column_int64(st, 6) / 1e7;
                bhdg = sqlite3_column_type(st, 7) != SQLITE_NULL;
                bh = sqlite3_column_int(st, 7) / 100.0;
                bsnr = sqlite3_column_type(st, 8) == SQLITE_NULL ? -128 : sqlite3_column_int(st, 8);
                found = true;
            }
            sqlite3_finalize(st);
            if (found) {
                double mhz = 0;
                {
                    std::lock_guard<std::mutex> lk(SH().mu);
                    auto it = SH().tracks.find(tr);
                    if (it != SH().tracks.end()) mhz = it->second.freq / 1e6;
                }
                o << ",\"found\":true,\"t\":" << bt << ",\"mhz\":" << num(mhz, 4) << ",\"nf\":" << bnf
                  << ",\"conf\":" << num(bconf / 255.0, 2) << ",\"peak\":" << num(bpk / 100.0, 2)
                  << ",\"north\":" << ((bfl & F_NORTH) ? "true" : "false") << ",\"static\":" << ((bfl & F_STATIC) ? "true" : "false")
                  << ",\"hdg_ok\":" << ((bfl & F_HDG_OK) ? "true" : "false") << ",\"hdg\":" << (bhdg ? num(bh, 2) : "null")
                  << ",\"lat\":" << (bpos ? num(blat, 7) : "null") << ",\"lon\":" << (bpos ? num(blon, 7) : "null")
                  << ",\"snr\":" << (bsnr > -128 ? std::to_string(bsnr) : "null") << ",\"lobe\":\"" << b64(bu, BINS) << "\"";
            }
        }
        if (!found) o << ",\"found\":false";
        o << "}}";
        return o.str();
    }

};

Worker* g_worker = nullptr;   // the worker thread's (jobs run on it)

// ============================================================================
// Exports and the legacy session: the export thread, its own read-only
// connection (WAL: it reads while the worker writes; each chunk is its own
// short read, so checkpoints go on)
// ============================================================================
struct Job {
    uint64_t id = 0;
    Span sp;
    bool stream = false;
    std::string name, path, tmp;    // file: doa_recordings/<name>, written as <name>.tmp and renamed at the end
    StreamDone done;
    std::shared_ptr<std::atomic<bool>> gone;   // a stream's client went away (the route's onAborted)
    bool started = false;
    int phase = 0;                  // 0: seconds before recs_since (rebuilt from secs), 1: recs
    int64_t ct = 0, ctr = 0;        // the cursor: the (t, track) read last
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
};
struct ExpState {                   // the status' "export" (SH().mu)
    uint64_t id = 0;
    std::string state, name, fmt, err;   // state: "" never, running, done, error, cancelled
    int64_t t0 = 0, t1 = 0, track = -1, rows = 0, total = 0, bytes = 0, first_s = 0;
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
    bool dirty = false;
    std::vector<DoaRecord> pend;                     // its rows not written yet (export thread)
    std::atomic<uint64_t> dropped{0};                // rows that found the hand-off full (HANDOFF_MAX)
    DoaFileWriter w;                                 // (export thread)
};
std::mutex e_mu;
std::condition_variable e_cv, sess_cv;
std::deque<std::unique_ptr<Job>> e_jobs;
std::deque<std::shared_ptr<Sess>> g_sessions;       // e_mu: oldest first; done ones leave
std::shared_ptr<Sess> g_last_sess;                  // e_mu: the newest, kept for the status after it ended
std::vector<std::pair<uint64_t, DoaRecord>> g_inbox; // e_mu: rows from the worker for the sessions
uint64_t g_sess_seq = 0;
ExpState g_exp;
std::atomic<bool> g_exp_cancel{false};
std::atomic<bool> g_exp_stop{false};
uint64_t g_job_seq = 0;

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

int64_t floor_div(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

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
    // up to n legacy rows after (*ct, *ctr) with t < lim (track < 0: all), in time order
    int recs(int64_t track, int64_t lim, int64_t* ct, int64_t* ctr, int n, std::vector<DoaRecord>* out) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db,
                               "SELECT t, track, vfo, dt, brg, conf, pw, lp, freq, ant, sid, lat, lon, hdg, hs, smax, spec FROM recs"
                               " WHERE (t, track) > (?1, ?2) AND t < ?3 AND (?4 < 0 OR track = ?4) ORDER BY t, track LIMIT ?5",
                               -1, &st, nullptr) != SQLITE_OK)
            return -1;
        sqlite3_bind_int64(st, 1, *ct);
        sqlite3_bind_int64(st, 2, *ctr);
        sqlite3_bind_int64(st, 3, lim);
        sqlite3_bind_int64(st, 4, track);
        sqlite3_bind_int(st, 5, n);
        int got = 0, rc;
        std::vector<uint8_t> u(BINS);
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            got++;
            *ct = sqlite3_column_int64(st, 0);
            *ctr = sqlite3_column_int64(st, 1);
            const int sn = sqlite3_column_bytes(st, 16);
            if (!unpack_spec(sqlite3_column_blob(st, 16), sn, u.data(), BINS)) continue;
            DoaRecord r;
            r.source_stamp_ms = *ct;
            r.timestamp_ms = *ct + sqlite3_column_int64(st, 3);
            r.decimator_id = sqlite3_column_int(st, 2);
            r.app_bearing = static_cast<float>(sqlite3_column_double(st, 4));
            r.confidence = sqlite3_column_double(st, 5);
            r.power_db = sqlite3_column_double(st, 6);
            r.legacy_power_db = sqlite3_column_double(st, 7);
            r.freq_hz = static_cast<uint64_t>(sqlite3_column_int64(st, 8));
            r.antenna = ant_name(sqlite3_column_int(st, 9));
            r.station_id_csv = sid(sqlite3_column_int64(st, 10));
            r.lat = sqlite3_column_double(st, 11);
            r.lon = sqlite3_column_double(st, 12);
            const double h = sqlite3_column_double(st, 13);
            const bool compass = sqlite3_column_int(st, 14) & 1;
            r.gps_heading = compass ? 0.0 : h;
            r.compass_heading = compass ? h : 0.0;
            r.heading_sensor = compass ? "Compass" : "GPS";
            const double smax = sqlite3_column_double(st, 15);
            r.spectrum.resize(BINS);
            // (the top bin exactly the max: the SQLite format's spec_max_db, recomputed
            // from these, is then the stored one to the bit - fast-math rounds u / 255 * max)
            for (int i = 0; i < BINS; i++) r.spectrum[i] = u[i] == 255 ? smax : u[i] / 255.0 * smax;
            out->push_back(std::move(r));
        }
        sqlite3_finalize(st);
        return rc == SQLITE_DONE ? got : -1;   // BUSY / IOERR / CORRUPT: not the end of the span
    }
    // a format-1 history (before recs_since): one row per second with frames,
    // rebuilt from the second's mean lobe (see the doc: what such rows hold)
    int secs(int64_t track, int64_t lim_s, int64_t* ct, int64_t* ctr, int n, const std::string& ant, const std::string& sidv,
             std::vector<DoaRecord>* out) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db,
                               "SELECT t, track, conf, pk, flags, lat, lon, hdg, lobe FROM secs"
                               " WHERE (t, track) > (?1, ?2) AND t < ?3 AND nf > 0 AND (?4 < 0 OR track = ?4)"
                               // (a second with legacy rows - recorded with the clock behind recs_since - is not rebuilt too)
                               " AND NOT EXISTS (SELECT 1 FROM recs r WHERE r.t >= secs.t * 1000 AND r.t < secs.t * 1000 + 1000 AND r.track = secs.track)"
                               " ORDER BY t, track LIMIT ?5",
                               -1, &st, nullptr) != SQLITE_OK)
            return -1;
        sqlite3_bind_int64(st, 1, *ct);
        sqlite3_bind_int64(st, 2, *ctr);
        sqlite3_bind_int64(st, 3, lim_s);
        sqlite3_bind_int64(st, 4, track);
        sqlite3_bind_int(st, 5, n);
        int got = 0, rc;
        uint8_t u[BINS];
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            got++;
            *ct = sqlite3_column_int64(st, 0);
            *ctr = sqlite3_column_int64(st, 1);
            if (!inflate_bytes(sqlite3_column_blob(st, 8), sqlite3_column_bytes(st, 8), u, BINS)) continue;
            const uint32_t fl = static_cast<uint32_t>(sqlite3_column_int(st, 4));
            const bool north = (fl & F_NORTH) && sqlite3_column_type(st, 7) != SQLITE_NULL;
            const double hdg = north ? sqlite3_column_int(st, 7) / 100.0 : 0.0;
            DoaRecord r;
            r.source_stamp_ms = r.timestamp_ms = *ct * 1000 + 500;
            r.decimator_id = 0;
            r.app_bearing = static_cast<float>(wrap360(sqlite3_column_int(st, 3) / 100.0 - hdg));
            r.confidence = sqlite3_column_int(st, 2) / 255.0;
            r.power_db = 0;
            r.legacy_power_db = -100.0;
            r.freq_hz = static_cast<uint64_t>(std::llround(freq(*ctr)));
            r.antenna = ant;
            r.station_id_csv = sidv;
            const bool pos = (fl & F_POS) && sqlite3_column_type(st, 5) != SQLITE_NULL;
            r.lat = pos ? sqlite3_column_int64(st, 5) / 1e7 : 0.0;
            r.lon = pos ? sqlite3_column_int64(st, 6) / 1e7 : 0.0;
            const bool compass = north && (fl & F_COMPASS);
            r.gps_heading = north && !compass ? hdg : 0.0;
            r.compass_heading = compass ? hdg : 0.0;
            r.heading_sensor = compass ? "Compass" : "GPS";
            // the lobe (north frame, linear min..max) back to the array frame
            // (index i = the unit-circle angle: compass k = heading - i) and to
            // dB above its minimum - the linear u8 floors it at -27 dB
            std::vector<double> db(BINS);
            double mn = 1e9;
            for (int i = 0; i < BINS; i++) {
                const double x = wrap360(hdg - i);
                const int k0 = static_cast<int>(x) % BINS;
                const double fr = x - std::floor(x);
                const double v = (u[k0] * (1 - fr) + u[(k0 + 1) % BINS] * fr) / 255.0;
                db[i] = 10.0 * std::log10(std::max(v, 0.5 / 255.0));
                mn = std::min(mn, db[i]);
            }
            r.spectrum.resize(BINS);
            for (int i = 0; i < BINS; i++) r.spectrum[i] = db[i] - mn;
            out->push_back(std::move(r));
        }
        sqlite3_finalize(st);
        return rc == SQLITE_DONE ? got : -1;
    }
};
Reader g_rd;   // the export thread's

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
            msg = "'" + j.name + "' was created meanwhile - not replaced";
        }
    }
    const bool ok = code == 200;
    if (!ok && !j.tmp.empty()) remove_with_sidecars(j.tmp);
    if (j.stream) {
        if (j.done) j.done(code, ok ? j.tmp : msg, j.rows, j.first_s, j.every);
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
        set_exp(j, "done", "");
    } else {
        std::cerr << "Bearing history: export " << (j.name.empty() ? "(stream)" : j.name) << ": " << msg << std::endl;
        set_exp(j, code == 499 ? "cancelled" : "error", msg);
    }
}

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
    int64_t since_s, trimmed_s;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        since_s = SH().recs_since_s;
        trimmed_s = SH().trimmed_s;
    }
    // the seconds of the old format: s * 1000 + 500 in [t0, t1), before recs_since
    const int64_t s_lo = floor_div(j->sp.t0_ms - 500 + 999, 1000);
    const int64_t s_hi = std::min(floor_div(j->sp.t1_ms - 500 + 999, 1000), since_s);
    if (!j->started) {
        j->started = true;
        int64_t n0 = 0;
        if (s_hi > s_lo)
            n0 = g_rd.scalar("SELECT COUNT(*) FROM secs WHERE t >= ?1 AND t < ?2 AND nf > 0 AND (?3 < 0 OR track = ?3)"
                             " AND NOT EXISTS (SELECT 1 FROM recs r WHERE r.t >= secs.t * 1000 AND r.t < secs.t * 1000 + 1000 AND r.track = secs.track)",
                             {s_lo, s_hi, j->sp.track});
        int64_t n = g_rd.scalar("SELECT COUNT(*) FROM recs WHERE t >= ?1 AND t < ?2 AND (?3 < 0 OR track = ?3)",
                                {j->sp.t0_ms, j->sp.t1_ms, j->sp.track});
        if (n >= 0 && n0 > 0) n += n0;
        if (n < 0 || (s_hi > s_lo && n0 < 0)) return done(500, std::string("read error: ") + sqlite3_errmsg(g_rd.db));
        j->total = n;
        if (!n) {
            if (trimmed_s && j->sp.t1_ms <= trimmed_s * 1000)
                return done(410, "this span is no longer stored: the size limit deleted the history before " + utc_text(trimmed_s));
            return done(404, "no DoA rows in this span");
        }
        if (j->stream && j->sp.max_rows > 0 && n > STREAM_MAX_READ)
            return done(413, std::to_string(n) + " rows in this span: more than " + std::to_string(STREAM_MAX_READ) +
                             " are not read for a replay - choose a shorter span");
        // a replay that asked for at most max_rows: one row of each k (thin_rows)
        if (j->stream && j->sp.max_rows > 0 && n > j->sp.max_rows) {
            j->every = (n + j->sp.max_rows - 1) / j->sp.max_rows;
            n = (n + j->every - 1) / j->every;
            j->total = n;
            // the gap that closes a group: what a group spans when the rows come at the
            // row interval (every x the interval), at least THIN_GAP_MIN_MS
            j->gap_ms = std::max<int64_t>(THIN_GAP_MIN_MS, j->every * std::max(1, g_interval_ms.load()));
            j->gap_left = j->sp.max_rows / 10;
        }
        if (j->stream && n > STREAM_MAX_ROWS)
            return done(413, std::to_string(n) + " rows: more than " + std::to_string(STREAM_MAX_ROWS) + " - choose a shorter span or one VFO");
        std::error_code ec;
        const auto sp = std::filesystem::space(doa_recordings_dir(), ec);
        const double need = n * (j->sp.fmt == DoaFormat::CSV ? CSV_ROW_BYTES : SQL_ROW_BYTES);
        if (!ec && need + FREE_RESERVE > static_cast<double>(sp.available))
            return done(507, "not enough free disk space (" + std::to_string(static_cast<int64_t>(need / 1e6)) + " MB needed)");
        std::string err;
        if (j->stream) sweep_streams(j->tmp, false);
        // a temp file left by an export that was cut off (a crash, power loss):
        // never written onto (the writer adds to an existing file)
        remove_with_sidecars(j->tmp);
        if (!j->w.open(j->sp.fmt, j->tmp, &err)) return done(500, err);
        j->phase = s_hi > s_lo ? 0 : 1;
        j->ct = j->phase == 0 ? s_lo - 1 : j->sp.t0_ms - 1;
        j->ctr = INT64_MAX;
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
    int got;
    if (j->phase == 0) {
        got = g_rd.secs(j->sp.track, s_hi, &j->ct, &j->ctr, EXPORT_CHUNK, j->ant, j->sid, &rows);
        if (got >= 0 && got < EXPORT_CHUNK) {
            j->phase = 1;
            j->ct = j->sp.t0_ms - 1;
            j->ctr = INT64_MAX;
            got = EXPORT_CHUNK;   // (go on with the rows)
        }
    } else {
        got = g_rd.recs(j->sp.track, j->sp.t1_ms, &j->ct, &j->ctr, EXPORT_CHUNK, &rows);
    }
    if (got < 0) return done(500, std::string("read error: ") + sqlite3_errmsg(g_rd.db));
    const bool last = j->phase == 1 && got < EXPORT_CHUNK;
    if (j->every > 1) thin_rows(*j, &rows, last);
    if (!rows.empty()) {
        if (!j->first_s) j->first_s = rows.front().source_stamp_ms / 1000;
        std::string err;
        if (!j->w.write(rows, &err)) return done(500, err.empty() ? "write error" : err);
        j->rows += static_cast<int64_t>(rows.size());
    }
    if (j->phase == 1 && got < EXPORT_CHUNK) return done(200, "");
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
            rows.swap(x.pend);
            stop = x.stop_seq;
        }
        std::string err;
        if (!x.opened && !x.failed) {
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
            ok = x.w.write(rows, &err);
            wrote = ok;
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
            }
            if (!close_ok) x.err = cerr2;
            if (x.opened || end) x.bytes = b;
            if (end) {
                g_sessions.pop_front();
                g_last_sess = ss[k];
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
        if (!ok) std::cerr << "DoaLogger: " << x.name << ": " << err << std::endl;
    }
    return more;
}

void export_main() {
    sweep_streams("", true);
    bool more = false;
    while (true) {
        if (!more) {
            std::unique_lock<std::mutex> lk(e_mu);
            e_cv.wait_for(lk, std::chrono::milliseconds(500));
        }
        more = session_step();
        more = job_step() || more;
        if (g_exp_stop.load()) {
            std::lock_guard<std::mutex> lk(e_mu);
            if (g_sessions.empty() && e_jobs.empty()) break;
        }
    }
    g_rd.close();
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
}

void stop() {
    if (!g_running.exchange(false)) return;
    g_stop = true;
    q_cv.notify_all();
    if (worker_thr.joinable()) worker_thr.join();   // its last rows written and handed over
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

void music_frame(const DecimatorManager::DecimatorInstance& dec) {
    if (!g_on.load(std::memory_order_relaxed) || !g_running.load(std::memory_order_relaxed) || !g_db_ready.load() ||
        !g_restored.load(std::memory_order_relaxed))
        return;
    if (!dec.music_processor) return;
    const int64_t stamp = dec.music_processor->getResultStampMs();
    if (stamp <= 0) return;
    // what the store never keeps: another mode, DoA off, a playback, the noise source
    if (multi_tuner_mode() || !doa_enabled.load(std::memory_order_relaxed) || playback::active() || doa_is_calibrating()) return;
    {
        // the row interval: one row per interval, as the logger wrote them - it
        // woke at every interval and took the newest frame. A grid of due
        // times (due += interval), the first frame at or after each: "at least
        // one interval after the last row" let every row slip by part of a
        // frame time (1.007 s a row at 1 s, 0.107 s at 0.1 s with ~70 frames/s).
        // Every frame when the interval is shorter than the frame time. The grid
        // starts again after a gap (no frame for an interval: the squelch, a
        // retune) and when the clock went back.
        std::lock_guard<std::mutex> lk(cap_mu);
        Pace& p = cap_last[dec.id];
        if (stamp == p.last) return;
        const int64_t iv = g_interval_ms.load(std::memory_order_relaxed);
        if (p.due > 0 && stamp < p.due && stamp >= p.due - iv) return;
        p.due = p.due > 0 && stamp >= p.due && stamp < p.due + iv ? p.due + iv : stamp + iv;
        p.last = stamp;
    }
    DoaRecord r;
    if (!capture_doa_record(dec, now_ms(), station_info.resolve(), &r)) return;
    {
        std::lock_guard<std::mutex> lk(q_mu);
        if (qr.size() >= RQUEUE_MAX) qr.pop_front();
        qr.emplace_back(++g_rec_seq, std::move(r));
    }
}

void settings_restored() { g_restored = true; }

void set_interval_ms(int ms) {
    ms = std::clamp(ms, 1, 60000);
    if (g_interval_ms.exchange(ms) != ms) {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
}
int interval_ms() { return g_interval_ms.load(); }

bool take_files_changed() { return g_files_changed.exchange(false); }

bool parse_span(const std::string& s, Span* out, std::string* err) {
    // <t0>:<t1>:<track|-1>:<csv|sqlite>
    double t0, t1;
    long long tr;
    char fmt[16] = {};
    char tail;
    if (std::sscanf(s.c_str(), "%lf:%lf:%lld:%15[a-z]%c", &t0, &t1, &tr, fmt, &tail) != 4 || !is_finite_value(t0) ||
        !is_finite_value(t1) || t0 < 0 || t1 > 4102444800.0 || !(t1 > t0)) {
        if (err) *err = "span format: <t0>:<t1>:<track|-1>:<csv|sqlite> (epoch s, t1 > t0)";
        return false;
    }
    const std::string f = fmt;
    if (f != "csv" && f != "sqlite") {
        if (err) *err = "format must be csv or sqlite";
        return false;
    }
    out->t0_ms = std::llround(t0 * 1000);
    out->t1_ms = std::llround(t1 * 1000);
    out->track = tr < 0 ? -1 : tr;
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

bool export_command(const std::string& arg, std::string* err) {
    size_t c = std::string::npos;
    for (size_t i = 0, p = 0; i < 4; i++) {
        c = arg.find(':', p);
        if (c == std::string::npos) break;
        p = c + 1;
    }
    Span sp;
    const std::string name = c == std::string::npos ? std::string() : arg.substr(c + 1);
    bool ok;
    if (c == std::string::npos) {
        if (err) *err = "format: BRG_HIST_EXPORT:<t0>:<t1>:<track|-1>:<csv|sqlite>:<name>";
        ok = false;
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
    std::lock_guard<std::mutex> lk(e_mu);
    for (const auto& q : e_jobs)
        if (!q->stream) g_exp_cancel = true;
}

bool export_stream(const Span& sp, StreamDone done, std::string* err, std::shared_ptr<std::atomic<bool>> gone) {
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
            if (err) *err = "busy: other replays are being prepared";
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
    const std::string path = doa_recordings_dir() + "/" + base;
    // CSV text onto an SQLite file: refused at once, as the logger did (16 bytes read)
    if (fmt == DoaFormat::CSV)
        if (std::FILE* probe = std::fopen(path.c_str(), "rb")) {
            char hdr[16] = {};
            const size_t got = std::fread(hdr, 1, sizeof(hdr), probe);
            std::fclose(probe);
            if (got == sizeof(hdr) && std::memcmp(hdr, "SQLite format 3", sizeof(hdr)) == 0) {
                if (err) *err = "'" + base + "' is an SQLite recording - pick another name, or the SQLite format, to add to it";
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
        // the first row of every VFO at once, not up to an interval later (the logger's start)
        std::lock_guard<std::mutex> lk(cap_mu);
        cap_last.clear();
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

bool name_busy(const std::string& name) {
    const std::string base = doa_sanitize_filename(name);
    return !base.empty() && (name_in_session(base) || name_in_export(base));
}

std::string store_error() {
    std::lock_guard<std::mutex> lk(SH().mu);
    return !SH().err.empty() ? SH().err : SH().write_err;
}

SessionInfo session_info() {
    std::lock_guard<std::mutex> lk(e_mu);
    SessionInfo i;
    // the newest session: the one LOG_START made last (running), else the one
    // being finished, else the last one that ended
    std::shared_ptr<Sess> x;
    for (const auto& o : g_sessions)
        if (o->stop_seq == UINT64_MAX) x = o;
    if (!x && !g_sessions.empty()) x = g_sessions.back();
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
    i.err = x->dropped ? std::to_string(x->dropped) + " rows dropped: the file can't keep up (its medium is too slow)" + (x->err.empty() ? "" : "; " + x->err)
                       : x->err;
    return i;
}

void frame(const Frame& f) {
    if (!g_on.load(std::memory_order_relaxed) || !g_running.load(std::memory_order_relaxed)) return;
    if (!f.spec || f.n < 8 || !(f.res_deg > 0) || f.vfo < 0 || doa_is_calibrating()) return;
    // the lobe: the pseudospectrum linear, min..max, turned to the north
    // frame (bin k = compass k deg: the array sees it at heading - k); no
    // heading: the array frame in compass sense (k = 360 - the DoA angle)
    float mx = 0, mn = f.spec[0];
    int im = 0;
    for (int i = 0; i < f.n; i++) {
        if (!(f.spec[i] >= 0) || f.spec[i] > 3e38f) return;
        if (f.spec[i] > mx) { mx = f.spec[i]; im = i; }
        mn = std::min(mn, f.spec[i]);
    }
    if (!(mx > mn)) return;
    const bool north = f.heading && is_finite_value(f.hdg);
    const double hdg = north ? f.hdg : 0.0;
    QF q;
    q.vfo = f.vfo;
    q.freq = f.freq_hz;
    q.t_ms = f.t_ms;
    for (int k = 0; k < BINS; k++) {
        const double x = wrap360(hdg - k) / f.res_deg;
        int i0 = static_cast<int>(x);
        const double fr = x - i0;
        i0 %= f.n;
        const double v = (f.spec[i0] * (1 - fr) + f.spec[(i0 + 1) % f.n] * fr - mn) / (mx - mn);
        q.lobe[k] = static_cast<uint8_t>(std::lround(255 * std::clamp(v, 0.0, 1.0)));
    }
    const double a = f.spec[(im + f.n - 1) % f.n], b = f.spec[im], c = f.spec[(im + 1) % f.n];
    const double den = a - 2 * b + c;
    const double d = den < 0 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
    const double peak = wrap360(hdg - (im + d) * f.res_deg);
    q.conf = std::clamp(is_finite_value(f.conf) ? f.conf : 0.0f, 0.0f, 1.0f);
    q.flags = 0;
    const bool pos = f.pos && is_finite_value(f.lat) && is_finite_value(f.lon) && !(f.lat == 0 && f.lon == 0);
    if (pos) q.flags |= F_POS;
    if (north) q.flags |= F_NORTH;
    if (f.fixed) q.flags |= F_STATIC;
    if (f.compass) q.flags |= F_COMPASS;
    // rdf_mapper's gates: a static location, a compass not turning fast, a GPS
    // course while moving and not turning
    const bool gps_course = !f.compass && !f.fixed;
    if (north && pos &&
        (f.fixed || (f.compass && f.yaw_dps <= rdfmap::YAW_LIMIT_COMPASS_DPS) ||
         (gps_course && f.spd >= rdfmap::MIN_SPEED_MPS && f.yaw_dps <= rdfmap::YAW_LIMIT_GPS_DPS)))
        q.flags |= F_HDG_OK;
    if (playback::active()) q.flags |= F_SANDBOX;
    // the frame's bearing sigma (as rdf_mapper's heat map): MUSIC / site + the heading source
    const double hs = f.fixed ? 1.0 : f.compass ? 4.0 : 1.5 + 8.0 / std::max(f.spd, rdfmap::MIN_SPEED_MPS);
    q.sig = static_cast<float>(std::hypot(BASE_SIGMA_DEG, hs));
    q.lat = pos ? f.lat : NAN;
    q.lon = pos ? f.lon : NAN;
    q.hdg = north ? hdg : NAN;
    q.spd = f.spd;

    // the live waterfall's row (binary type 10 sub 2)
    std::string m;
    m.reserve(64 + BINS);
    put<uint32_t>(m, 10);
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

void set_enabled(bool on) {
    if (g_on.exchange(on) != on) {
        std::lock_guard<std::mutex> lk(SH().mu);
        mark_changed();
    }
}
bool enabled() { return g_on.load(); }

bool set_max_mb(double mb) {
    if (!is_finite_value(mb) || mb < MIN_MB || mb > MAX_MB) return false;
    g_mb = mb;
    g_mb_known = true;   // (the size check may run from now on)
    post([] { if (g_worker) g_worker->bound(now_ms()); });
    return true;
}

void delete_history(int vfo) {
    post([vfo] {
        Worker* w = g_worker;
        if (!w || !w->db.db || playback::active()) return;
        std::vector<int64_t> trs;
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            if (vfo < 0) {
                for (const auto& [id, t] : SH().tracks) trs.push_back(id);
            } else {
                auto it = SH().vfo_track.find(vfo);
                if (it == SH().vfo_track.end()) return;
                trs.push_back(it->second);
            }
            mark_changed();
        }
        for (auto it = w->secs.begin(); it != w->secs.end();)
            it = std::find(trs.begin(), trs.end(), it->first.first) != trs.end() ? w->secs.erase(it) : std::next(it);
        for (auto it = w->mins.begin(); it != w->mins.end();)
            it = std::find(trs.begin(), trs.end(), it->first.first) != trs.end() ? w->mins.erase(it) : std::next(it);
        w->flush();
        w->db.exec("BEGIN");
        for (int64_t tr : trs) {
            const std::string id = std::to_string(tr);
            w->db.exec(("DELETE FROM secs WHERE track=" + id + "; DELETE FROM mins WHERE track=" + id + "; DELETE FROM recs WHERE track=" + id).c_str());
        }
        w->db.exec("COMMIT");
        w->bound(now_ms());
        std::cout << "Bearing history: deleted " << (vfo < 0 ? std::string("everything") : "D" + std::to_string(vfo) + "'s frequency") << std::endl;
    });
}

bool status_changed() {
    std::lock_guard<std::mutex> lk(SH().mu);
    return SH().ver != SH().sent_ver || now_ms() - SH().sent_ms > 5000;
}

std::string status_message() {
    const SessionInfo si = session_info();   // (before S.mu: the export thread takes e_mu, then S.mu)
    Shared& S = SH();
    std::lock_guard<std::mutex> lk(S.mu);
    S.sent_ver = S.ver;
    S.sent_ms = now_ms();
    std::ostringstream o;
    o << "{\"brg_hist\":{\"on\":" << (g_on.load() ? "true" : "false") << ",\"mb\":" << num(g_mb.load(), 0)
      << ",\"bytes\":" << S.bytes << ",\"file\":" << S.file_bytes << ",\"oldest\":" << S.oldest_s
      << ",\"sandbox\":" << (S.sandbox ? "true" : "false") << ",\"err\":\"" << json_escape(!S.err.empty() ? S.err : S.write_err) << "\",\"now\":" << now_ms() / 1000
      << ",\"interval_ms\":" << g_interval_ms.load() << ",\"since\":" << S.recs_since_s << ",\"trimmed\":" << S.trimmed_s;
    if (g_exp.id) {
        const double pct = g_exp.total > 0 ? 100.0 * g_exp.rows / g_exp.total : 0.0;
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
    o << "]}}";
    return o.str();
}

bool query(const std::string& cmd, Reply reply) {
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
    try {
        if (cmd.rfind("BRG_HIST_Q:", 0) == 0) {
            // BRG_HIST_Q:<req>:<vfo>:<t0 s>:<t1 s>:<rows>
            if (!fields(11, 5, &f)) return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(f[0]));
            const int vfo = std::stoi(f[1]);
            const int64_t t0 = std::stoll(f[2]), t1 = std::stoll(f[3]);
            const int rows = std::stoi(f[4]);
            if (rows < 1 || rows > 2000 || t1 <= t0 || t0 < 0 || t1 - t0 > 400LL * 86400) return false;
            post([=] { if (g_worker) reply(g_worker->histogram(req, vfo, t0, t1, rows), true); });
            return true;
        }
        if (cmd.rfind("BRG_HIST_AT:", 0) == 0) {
            // BRG_HIST_AT:<req>:<vfo>:<t0 s>:<t1 s>:<bearing deg | -1>
            if (!fields(12, 5, &f)) return false;
            const uint32_t req = static_cast<uint32_t>(std::stoul(f[0]));
            const int vfo = std::stoi(f[1]);
            const int64_t t0 = std::stoll(f[2]), t1 = std::stoll(f[3]);
            const double b = std::stod(f[4]);
            if (t1 < t0 || t0 < 0 || t1 - t0 > 40LL * 86400 || !is_finite_value(b)) return false;
            post([=] { if (g_worker) reply(g_worker->lobe_at(req, vfo, t0, t1, b < 0 ? -1.0 : wrap360(b)), false); });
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
