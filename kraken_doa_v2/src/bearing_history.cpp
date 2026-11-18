// ⏱ Bearing history: the always-on, bounded store behind the page's bearing
// waterfall and long-term bearing histogram (bearing_history.hpp,
// docs/dev/bearing-history.md).
#include "bearing_history.hpp"

#include "channel_manager.hpp"
#include "decimator_manager.hpp"
#include "doa_logger.hpp"
#include "globals.hpp"
#include "playback.hpp"
#include "rdf_engine.hpp"
#include "rdf_mapper.hpp"
#include "signal_processing/music_processor.hpp"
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
#include <deque>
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
constexpr size_t PLACE_MAX_SECS = 600;      // seconds combined into one place's record at most (evenly picked)
constexpr double BASE_SIGMA_DEG = 2.0;      // as rdf_mapper: MUSIC / site spread of one frame
// hist encoding (mins): u = 20 log2(1 + 16 v), v = confidence-weighted frames in the bin
constexpr double HIST_K = 20.0, HIST_S = 16.0;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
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

bool in_bearing(double pk, double b0, double b1) {
    if (b1 - b0 >= 360) return true;
    b0 = wrap360(b0);
    b1 = wrap360(b1);
    return b0 <= b1 ? pk >= b0 && pk <= b1 : pk >= b0 || pk <= b1;
}

// --- state shared with the other threads (mu) -------------------------------
struct Region {
    int64_t t0 = 0, t1 = 0;   // epoch s, inclusive
    double b0 = 0, b1 = 360;  // compass deg; b1 - b0 >= 360 = every bearing; b0 > b1 wraps through north
};
// Regions: "t0,t1,b0,b1;..." (also the sel table's form)
std::string regions_text(const std::vector<Region>& regs) {
    std::ostringstream o;
    for (size_t i = 0; i < regs.size(); i++)
        o << (i ? ";" : "") << regs[i].t0 << "," << regs[i].t1 << "," << num(regs[i].b0, 1) << "," << num(regs[i].b1, 1);
    return o.str();
}
bool parse_regions(const std::string& s, std::vector<Region>* out, std::string* err) {
    out->clear();
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find(';', p);
        if (e == std::string::npos) e = s.size();
        const std::string part = s.substr(p, e - p);
        p = e + 1;
        if (part.empty()) continue;
        long long t0, t1;
        double b0, b1;
        char tail;
        if (std::sscanf(part.c_str(), "%lld,%lld,%lf,%lf%c", &t0, &t1, &b0, &b1, &tail) != 4 || !is_finite_value(b0) ||
            !is_finite_value(b1) || t1 < t0 || t0 < 0 || t1 > 4102444800LL || b0 < -360 || b0 > 720 || b1 < -360 || b1 > 720) {
            if (err) *err = "region format: t0,t1,b0,b1 (epoch s, compass deg)";
            return false;
        }
        if (out->size() >= static_cast<size_t>(MAX_REGIONS)) {
            if (err) *err = "at most " + std::to_string(MAX_REGIONS) + " regions";
            return false;
        }
        Region r;
        r.t0 = t0;
        r.t1 = t1;
        if (b1 - b0 >= 360 || b0 == b1) {
            r.b0 = 0;
            r.b1 = 360;
        } else {
            r.b0 = wrap360(b0);
            r.b1 = wrap360(b1);
            if (r.b1 == 0 && b1 > b0) r.b1 = 360;
        }
        out->push_back(r);
    }
    return true;
}


struct Track {
    int64_t id = 0;
    double freq = 0;
    std::string tid;
    int64_t first_s = 0, last_s = 0;
    int vfo = -1;             // the VFO feeding it now (-1: none)
};
struct Sel {
    std::vector<Region> regs;
    uint64_t ver = 0;         // the regions' version (each change)
    uint64_t built = 0;       // the version the solver below is from
    bool building = false;
    std::unique_ptr<rdf::Solver> solver;
    double freq = 0;
    int frames = 0, used = 0, places = 0;   // selected seconds with frames, with a usable heading + position, places
    std::string grid;         // {"rdf_grid":..} for grid_vfo
    int grid_vfo = -1;
    uint64_t grid_ver = 0;
};
struct Shared {
    std::mutex mu;
    std::map<int64_t, Track> tracks;
    std::map<int, int64_t> vfo_track;      // a VFO's current (or last) track
    std::map<int, int64_t> vfo_seen_ms;    // when a VFO was last watched
    std::map<int64_t, Sel> sels;
    uint64_t grid_seq = 0, sel_seq = 0;   // grid versions; selection versions (never reused: a cleared + new selection is another)
    int64_t bytes = 0, file_bytes = 0, oldest_s = 0, rows_s = 0;
    std::string err;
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
std::deque<std::function<void()>> jobs;
std::thread worker_thr, solver_thr;

void post(std::function<void()> j) {
    {
        std::lock_guard<std::mutex> lk(q_mu);
        jobs.push_back(std::move(j));
    }
    q_cv.notify_one();
}

// --- selection heat maps: their own thread (a day's selection takes seconds on a Pi)
struct SecRow {
    int64_t t;
    int nf;
    float conf, sig;
    uint32_t flags;
    double lat, lon;
    std::array<uint8_t, BINS> lobe;
};
struct SolveJob {
    int64_t track;
    uint64_t ver;
    double freq;
    int frames;
    std::vector<SecRow> rows;
};
std::mutex s_mu;
std::condition_variable s_cv;
std::map<int64_t, SolveJob> s_jobs;   // the latest per track

void mark_changed() { SH().ver++; }   // caller holds SH().mu

// ============================================================================
// The database (the worker thread only)
// ============================================================================
struct Db {
    sqlite3* db = nullptr;
    sqlite3_stmt *ins_sec = nullptr, *ins_min = nullptr, *get_min = nullptr;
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
            "CREATE TABLE IF NOT EXISTS sel(track INTEGER PRIMARY KEY, regs TEXT);"
            "INSERT OR IGNORE INTO meta(key, value) VALUES('format', '1');";
        char* e = nullptr;
        if (sqlite3_exec(db, schema, nullptr, nullptr, &e) != SQLITE_OK) {
            std::cerr << "Bearing history: " << (e ? e : "schema error") << std::endl;
            sqlite3_free(e);
            sqlite3_close(db);
            db = nullptr;
            return false;
        }
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO secs VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &ins_sec, nullptr);
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO mins VALUES(?,?,?,?,?,?,?)", -1, &ins_min, nullptr);
        sqlite3_prepare_v2(db, "SELECT nsec, non, nfr, snr, hist FROM mins WHERE t=? AND track=?", -1, &get_min, nullptr);
        return ins_sec && ins_min && get_min;
    }
    void close() {
        for (auto* s : {ins_sec, ins_min, get_min})
            if (s) sqlite3_finalize(s);
        ins_sec = ins_min = get_min = nullptr;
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
    std::map<int, double> vfo_freq;        // the frequency each VFO was last seen on
    std::map<int, int64_t> vfo_moved_ms;
    int64_t flushed_ms = 0, bounded_ms = 0;
    bool sandbox = false, was_on = true;

    // ---- tracks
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
        SH().tracks[id] = t;   // caller holds mu
        return id;
    }
    // the track a VFO on freq feeds (caller holds mu): its current one while
    // within RETUNE_HZ, else the nearest free track within CLAIM_HZ, else a new one
    int64_t track_for(int vfo, double freq) {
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
        if (best) S.tracks[best].vfo = vfo;
        else best = new_track(freq, "", vfo);
        if (best) {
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
        st = nullptr;
        if (sqlite3_prepare_v2(db.db, "SELECT track, regs FROM sel", -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char* r = sqlite3_column_text(st, 1);
                std::vector<Region> regs;
                if (r && parse_regions(reinterpret_cast<const char*>(r), &regs, nullptr) && !regs.empty()) {
                    Sel& s = S.sels[sqlite3_column_int64(st, 0)];
                    s.regs = std::move(regs);
                    s.ver = ++S.sel_seq;
                }
            }
        }
        if (st) sqlite3_finalize(st);
        for (auto& [id, s] : S.sels) {
            auto t = S.tracks.find(id);
            if (t != S.tracks.end()) s.freq = t->second.freq;
        }
        if (!S.tracks.empty())
            std::cout << "Bearing history: " << S.tracks.size() << " frequencies, " << S.sels.size() << " selections" << std::endl;
    }

    // ---- frames -> the open seconds / minutes
    void take(const QF& f) {
        int64_t tr;
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            tr = track_for(f.vfo, f.freq);
        }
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

    // ---- who is watched now: a row per VFO and second, frames or not
    void watch(int64_t t) {
        if (multi_tuner_mode() || !doa_enabled.load() || doa_is_calibrating()) return;
        const double centre = ChannelManager::get_frequency(active_channel.load());
        const int64_t s = t / 1000;
        for (const auto& dec : decimator_manager.getAllDecimators()) {
            if (!dec || !dec->music_processor || dec->being_deleted.load()) continue;
            auto& mp = *dec->music_processor;
            if (!mp.isEnabled()) continue;
            const int id = dec->id;
            const double freq = centre + dec->frequency_offset_hz.load();
            auto vf = vfo_freq.find(id);
            if (vf == vfo_freq.end() || std::fabs(vf->second - freq) > RETUNE_HZ) vfo_moved_ms[id] = t;
            vfo_freq[id] = freq;
            // just moved and its DoA still the old frequency's (the retune hold): not watched yet
            if (mp.isResultStale() && t - vfo_moved_ms[id] < RETUNE_GRACE_MS) continue;
            int64_t tr;
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                tr = track_for(id, freq);
                SH().vfo_seen_ms[id] = t;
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
                if (it == SH().vfo_seen_ms.end() || t - it->second > GONE_MS) {
                    tr.vfo = -1;
                    mark_changed();
                }
            }
    }

    // ---- seconds / minutes that are complete
    void close(int64_t t, bool all) {
        for (auto it = secs.begin(); it != secs.end();) {
            if (!all && (it->first.second + 1) * 1000 + CLOSE_LAG_MS > t) {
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
            if (!all && it->first.second + 60 > open_s) {
                ++it;
                continue;
            }
            ready_min.emplace_back(it->first, it->second);
            it = mins.erase(it);
        }
    }

    void flush() {
        if (!db.db || (ready.empty() && ready_min.empty())) return;
        db.exec("BEGIN");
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
            sqlite3_step(st);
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
            sqlite3_step(st);
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
        }
        sqlite3_stmt* up = nullptr;
        if (sqlite3_prepare_v2(db.db, "UPDATE tracks SET last_s=MAX(last_s, ?) WHERE id=?", -1, &up, nullptr) == SQLITE_OK) {
            for (const auto& [tr, s] : last) {
                sqlite3_bind_int64(up, 1, s);
                sqlite3_bind_int64(up, 2, tr);
                sqlite3_step(up);
                sqlite3_reset(up);
            }
            sqlite3_finalize(up);
        }
        db.exec("COMMIT");
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            for (const auto& [tr, s] : last) {
                auto it = SH().tracks.find(tr);
                if (it != SH().tracks.end()) it->second.last_s = std::max(it->second.last_s, s);
            }
            SH().rows_s += static_cast<int64_t>(ready.size());
            mark_changed();
        }
        ready.clear();
        ready_min.clear();
    }

    // ---- the size limit: the oldest hour of seconds goes (the minutes are
    // kept until the seconds are down to their last 2 h, then a day of them)
    void bound(int64_t t) {
        if (!db.db) return;
        const double mb = g_mb.load();
        auto used = [&] {
            return (db.scalar("PRAGMA page_count") - db.scalar("PRAGMA freelist_count")) * db.scalar("PRAGMA page_size");
        };
        int64_t u = used();
        for (int guard = 0; guard < 2000 && u > mb * 1e6; guard++) {
            const int64_t s0 = db.scalar("SELECT IFNULL(MIN(t), 0) FROM secs");
            char sql[160];
            if (s0 && t / 1000 - s0 > 2 * 3600) {
                snprintf(sql, sizeof sql, "DELETE FROM secs WHERE t < %lld", static_cast<long long>(s0 + 3600));
            } else {
                const int64_t m0 = db.scalar("SELECT IFNULL(MIN(t), 0) FROM mins");
                if (!m0 && !s0) break;
                const int64_t cut = m0 ? m0 + 86400 : s0 + 3600;
                snprintf(sql, sizeof sql, "DELETE FROM mins WHERE t < %lld; DELETE FROM secs WHERE t < %lld",
                         static_cast<long long>(cut), static_cast<long long>(cut));
            }
            db.exec(sql);
            u = used();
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
        std::lock_guard<std::mutex> lk(SH().mu);
        SH().bytes = u;
        SH().file_bytes = fb;
        SH().oldest_s = o1 && o2 ? std::min(o1, o2) : std::max(o1, o2);
        mark_changed();
    }

    void drop_open() {
        secs.clear();
        mins.clear();
        ready.clear();
        ready_min.clear();
    }

    void run() {
        if (!db.open()) {
            std::lock_guard<std::mutex> lk(SH().mu);
            SH().err = std::string("cannot open ") + DB_FILE;
            mark_changed();
        } else {
            load();
            bound(now_ms());
            // the saved selections' heat maps
            std::vector<int64_t> ids;
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                for (const auto& [id, s] : SH().sels) ids.push_back(id);
            }
            for (int64_t id : ids) rebuild(id);
        }
        flushed_ms = bounded_ms = now_ms();
        while (!g_stop.load()) {
            std::deque<QF> fr;
            std::deque<std::function<void()>> js;
            {
                std::unique_lock<std::mutex> lk(q_mu);
                q_cv.wait_for(lk, std::chrono::milliseconds(200), [] { return !jobs.empty() || g_stop.load(); });
                fr.swap(qf);
                js.swap(jobs);
            }
            const int64_t t = now_ms();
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
            if (on && !sandbox && db.db) {
                for (const auto& f : fr)
                    if (!(f.flags & F_SANDBOX)) take(f);
                watch(t);
                close(t, false);
            }
            if (t - flushed_ms >= FLUSH_MS) {
                flush();
                flushed_ms = t;
            }
            if (t - bounded_ms >= BOUND_MS) {
                bound(t);
                bounded_ms = t;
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

    // ---- a selection's heat map: the selected seconds -> the solver thread
    void rebuild(int64_t track) {
        flush();
        std::vector<Region> regs;
        uint64_t ver;
        double freq;
        {
            std::lock_guard<std::mutex> lk(SH().mu);
            auto it = SH().sels.find(track);
            if (it == SH().sels.end()) return;
            regs = it->second.regs;
            ver = it->second.ver;
            freq = it->second.freq;
            it->second.building = true;
            mark_changed();
        }
        SolveJob job{track, ver, freq, 0, {}};
        std::set<int64_t> seen;
        sqlite3_stmt* st = nullptr;
        if (db.db && sqlite3_prepare_v2(db.db, "SELECT t, nf, conf, pk, flags, lat, lon, sig, lobe FROM secs WHERE t>=? AND t<=? AND track=? AND nf>0",
                                        -1, &st, nullptr) == SQLITE_OK) {
            for (const auto& r : regs) {
                sqlite3_bind_int64(st, 1, r.t0);
                sqlite3_bind_int64(st, 2, r.t1);
                sqlite3_bind_int64(st, 3, track);
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const int64_t t = sqlite3_column_int64(st, 0);
                    if (seen.count(t) || !in_bearing(sqlite3_column_int(st, 3) / 100.0, r.b0, r.b1)) continue;
                    seen.insert(t);
                    job.frames++;
                    const uint32_t fl = static_cast<uint32_t>(sqlite3_column_int(st, 4));
                    // the heat map needs where it was and a north-referenced bearing
                    // the heading of which was good enough (rdf_mapper's gates)
                    if (!(fl & F_POS) || !(fl & F_NORTH) || !(fl & (F_HDG_OK | F_STATIC))) continue;
                    SecRow s;
                    s.t = t;
                    s.nf = sqlite3_column_int(st, 1);
                    s.conf = sqlite3_column_int(st, 2) / 255.0f;
                    s.flags = fl;
                    s.lat = sqlite3_column_int64(st, 5) / 1e7;
                    s.lon = sqlite3_column_int64(st, 6) / 1e7;
                    s.sig = sqlite3_column_int(st, 7) / 10.0f;
                    if (!inflate_bytes(sqlite3_column_blob(st, 8), sqlite3_column_bytes(st, 8), s.lobe.data(), BINS)) continue;
                    job.rows.push_back(s);
                }
                sqlite3_reset(st);
            }
            sqlite3_finalize(st);
        }
        std::sort(job.rows.begin(), job.rows.end(), [](const SecRow& a, const SecRow& b) { return a.t < b.t; });
        {
            std::lock_guard<std::mutex> lk(s_mu);
            s_jobs[track] = std::move(job);
        }
        s_cv.notify_one();
    }
};

Worker* g_worker = nullptr;   // the worker thread's (jobs run on it)

// ---- the solver thread: places -> records -> rdf::Solver -> the grid message
void solve(SolveJob& j) {
    // one record per place (PLACE_M squares in a local metric frame): its
    // seconds' lobes combined as rdf::Gate combines a window's frames - the
    // normalised geometric mean of their 5 %-floored probabilities
    std::map<std::pair<int64_t, int64_t>, std::vector<const SecRow*>> places;
    if (!j.rows.empty()) {
        const double lat0 = j.rows.front().lat, lon0 = j.rows.front().lon;
        for (const auto& s : j.rows) {
            double e, n;
            rdf::to_enu(lat0, lon0, s.lat, s.lon, &e, &n);
            places[{static_cast<int64_t>(std::floor(e / PLACE_M)), static_cast<int64_t>(std::floor(n / PLACE_M))}].push_back(&s);
        }
    }
    std::vector<rdf::Record> recs;
    for (auto& [key, ss] : places) {
        std::array<double, rdf::BINS> sum{};
        double slat = 0, slon = 0, sconf = 0;
        int64_t st = 0;
        int frames = 0, used = 0;
        const size_t step = (ss.size() + PLACE_MAX_SECS - 1) / PLACE_MAX_SECS;
        for (size_t i = 0; i < ss.size(); i += std::max<size_t>(step, 1)) {
            const SecRow& s = *ss[i];
            // the stored lobe is the north frame (bin k = compass k deg): as a
            // spectrum of an array facing north (heading 0, b = -tau)
            float spec[BINS];
            for (int b = 0; b < BINS; b++) spec[b] = s.lobe[(BINS - b) % BINS];
            rdf::Lobe p;
            if (!rdf::north_lobe(spec, BINS, 1.0, 0.0, std::max(1.0f, s.sig), &p)) continue;
            for (int k = 0; k < rdf::BINS; k++) sum[k] += std::log(0.95 * p[k] + 0.05 / rdf::BINS);
            slat += s.lat;
            slon += s.lon;
            sconf += s.conf;
            st += s.t;
            frames += s.nf;
            used++;
        }
        if (!used) continue;
        rdf::Record r;
        r.t_ms = st / used * 1000;
        r.lat = slat / used;
        r.lon = slon / used;
        r.conf = static_cast<float>(sconf / used);
        r.frames = frames;
        const double mx = *std::max_element(sum.begin(), sum.end());
        double tot = 0;
        for (int k = 0; k < rdf::BINS; k++) tot += std::exp((sum[k] - mx) / used);
        for (int k = 0; k < rdf::BINS; k++) r.p[k] = static_cast<float>(std::exp((sum[k] - mx) / used) / tot);
        recs.push_back(r);
    }
    std::sort(recs.begin(), recs.end(), [](const rdf::Record& a, const rdf::Record& b) { return a.t_ms < b.t_ms; });
    auto solver = std::make_unique<rdf::Solver>(rdf::Options{}, rdfmap::range_km(), 256);
    if (recs.size() > 4000) {
        // as the live solver: at most 4000 (evenly thinned)
        std::vector<rdf::Record> thin;
        for (size_t i = 0; i < 4000; i++) thin.push_back(recs[i * recs.size() / 4000]);
        recs.swap(thin);
    }
    const int nrec = static_cast<int>(recs.size());
    solver->load(std::move(recs));
    std::lock_guard<std::mutex> lk(SH().mu);
    auto it = SH().sels.find(j.track);
    if (it == SH().sels.end() || it->second.ver != j.ver) return;   // changed meanwhile (another rebuild is queued)
    Sel& s = it->second;
    s.solver = std::move(solver);
    s.built = j.ver;
    s.building = false;
    s.frames = j.frames;
    s.used = static_cast<int>(j.rows.size());
    s.places = nrec;
    s.freq = j.freq;
    s.grid.clear();   // re-rendered for the VFO that shows it (selection_grid)
    s.grid_ver = ++SH().grid_seq;
    mark_changed();
}

void solver_main() {
    while (!g_stop.load()) {
        SolveJob j;
        {
            std::unique_lock<std::mutex> lk(s_mu);
            s_cv.wait_for(lk, std::chrono::milliseconds(500), [] { return !s_jobs.empty() || g_stop.load(); });
            if (g_stop.load() || s_jobs.empty()) continue;
            j = std::move(s_jobs.begin()->second);
            s_jobs.erase(s_jobs.begin());
        }
        solve(j);
    }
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
    solver_thr = std::thread([] {
#ifdef __linux__
        pthread_setname_np(pthread_self(), "bhist-solve");
#endif
        solver_main();
    });
}

void stop() {
    if (!g_running.exchange(false)) return;
    g_stop = true;
    q_cv.notify_all();
    s_cv.notify_all();
    if (worker_thr.joinable()) worker_thr.join();
    if (solver_thr.joinable()) solver_thr.join();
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
    post([] { if (g_worker) g_worker->bound(now_ms()); });
    return true;
}

bool set_selection(int vfo, const std::string& text, std::string* err) {
    std::vector<Region> regs;
    if (!parse_regions(text, &regs, err)) return false;
    int64_t tr;
    {
        std::lock_guard<std::mutex> lk(SH().mu);
        auto it = SH().vfo_track.find(vfo);
        if (it == SH().vfo_track.end()) {
            if (err) *err = "no bearing history for this VFO yet";
            return false;
        }
        tr = it->second;
        if (regs.empty()) {
            SH().sels.erase(tr);
        } else {
            Sel& s = SH().sels[tr];
            s.regs = regs;
            s.ver = ++SH().sel_seq;
            auto t = SH().tracks.find(tr);
            if (t != SH().tracks.end()) s.freq = t->second.freq;
        }
        mark_changed();
    }
    const std::string txt = regions_text(regs);
    post([tr, txt, empty = regs.empty()] {
        Worker* w = g_worker;
        if (!w || !w->db.db) return;
        // the selection is kept with the history (not while a playback runs: nothing persists then)
        if (!playback::active()) {
            sqlite3_stmt* st = nullptr;
            const char* sql = empty ? "DELETE FROM sel WHERE track=?" : "INSERT OR REPLACE INTO sel(track, regs) VALUES(?,?)";
            if (sqlite3_prepare_v2(w->db.db, sql, -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, tr);
                if (!empty) sqlite3_bind_text(st, 2, txt.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        if (!empty) w->rebuild(tr);
    });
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
                SH().sels.clear();
            } else {
                auto it = SH().vfo_track.find(vfo);
                if (it == SH().vfo_track.end()) return;
                trs.push_back(it->second);
                SH().sels.erase(it->second);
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
            w->db.exec(("DELETE FROM secs WHERE track=" + id + "; DELETE FROM mins WHERE track=" + id + "; DELETE FROM sel WHERE track=" + id).c_str());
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
    Shared& S = SH();
    std::lock_guard<std::mutex> lk(S.mu);
    S.sent_ver = S.ver;
    S.sent_ms = now_ms();
    std::ostringstream o;
    o << "{\"brg_hist\":{\"on\":" << (g_on.load() ? "true" : "false") << ",\"mb\":" << num(g_mb.load(), 0)
      << ",\"bytes\":" << S.bytes << ",\"file\":" << S.file_bytes << ",\"oldest\":" << S.oldest_s
      << ",\"sandbox\":" << (S.sandbox ? "true" : "false") << ",\"err\":\"" << json_escape(S.err) << "\",\"now\":" << now_ms() / 1000
      << ",\"vfos\":[";
    bool first = true;
    for (const auto& [vfo, tr] : S.vfo_track) {
        auto t = S.tracks.find(tr);
        if (t == S.tracks.end()) continue;
        o << (first ? "" : ",") << "{\"vfo\":" << vfo << ",\"track\":" << tr << ",\"mhz\":" << num(t->second.freq / 1e6, 4)
          << ",\"first\":" << t->second.first_s << ",\"last\":" << t->second.last_s << ",\"live\":" << (t->second.vfo == vfo ? "true" : "false")
          << ",\"sel\":[";
        auto s = S.sels.find(tr);
        if (s != S.sels.end()) {
            for (size_t i = 0; i < s->second.regs.size(); i++) {
                const Region& r = s->second.regs[i];
                o << (i ? "," : "") << "[" << r.t0 << "," << r.t1 << "," << num(r.b0, 1) << "," << num(r.b1, 1) << "]";
            }
            o << "],\"sel_ver\":" << s->second.ver << ",\"sel_state\":\""
              << (s->second.building || s->second.built != s->second.ver ? "building" : "ready") << "\",\"sel_frames\":" << s->second.frames
              << ",\"sel_used\":" << s->second.used << ",\"sel_places\":" << s->second.places;
        } else {
            o << "]";
        }
        o << "}";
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

bool selection_grid(int vfo, std::string* msg, uint64_t* ver) {
    Shared& S = SH();
    std::lock_guard<std::mutex> lk(S.mu);
    auto it = S.vfo_track.find(vfo);
    if (it == S.vfo_track.end()) return false;
    auto t = S.tracks.find(it->second);
    if (t == S.tracks.end() || t->second.vfo != vfo) return false;   // not on that frequency now
    auto s = S.sels.find(it->second);
    if (s == S.sels.end() || s->second.regs.empty()) return false;
    Sel& sel = s->second;
    msg->clear();
    if (!sel.solver) return true;   // not built yet: the page keeps what it shows
    if (sel.grid.empty() || sel.grid_vfo != vfo) {
        std::ostringstream x;
        x << ",\"brg_sel\":{\"track\":" << it->second << ",\"ver\":" << sel.built << ",\"frames\":" << sel.frames << ",\"used\":"
          << sel.used << ",\"places\":" << sel.places << ",\"regions\":" << sel.regs.size() << "}";
        sel.grid = rdfmap::grid_message(vfo, "", sel.freq, *sel.solver, x.str());
        sel.grid_vfo = vfo;
    }
    *msg = sel.grid;
    *ver = sel.grid_ver;
    return true;
}

}  // namespace bhist
