// Offline maps (docs/dev/offline-maps.md; section 7 = this file's design notes).
//
// The store: offline_maps/<set>.mbtiles, one MBTiles 1.3 file per set.
//  - managed sets (metadata kraken_offmap = 1): made here from the tiles the
//    page posts; tables metadata, tiles (+ tile_index), kraken_areas (XYZ rows,
//    not flipped), kraken_none (the source's "no tile here" marks, TMS rows).
//    WAL + synchronous=NORMAL while open (a 204 is a commit: it survives a
//    crash of the process); a clean stop checkpoints and switches the file back
//    to journal_mode=DELETE, so a copied file needs no -wal / -shm.
//  - file sets: somebody else's MBTiles file, read only, opened hardened.
//
// Threads (no SQLite call ever runs on the uWS loop thread):
//  - one writer thread: every managed file's write connection, the commands,
//    stored tiles (each run of queued posts = one transaction per set), an
//    area's deletion in chunks (posts and commands go on between the chunks),
//    the folder scan, uploads moved into place, the state broadcast;
//  - a reader pool (OFFMAP_READERS threads): tile GETs and `missing` scans on
//    read-only connections kept in a small pool (WAL: never behind the writer).
// The model (g_sets, under g_mu) is only memory: names, areas, counts. `done`
// is kept per area: counted once with range counts when an area is added or a
// file opened, then +1 for every area covering a key that was new in a
// committed transaction. Keys of a remaining area are never deleted (an area's
// deletion only removes keys no remaining area covers), so `done` never needs
// a decrement and the missing scan keeps a "complete up to here" cursor.

#include "offline_maps.hpp"
#include "config.hpp"
#include "networking/websocket_server.hpp"
#include "geo_address.hpp"
#include "utils/json_escape.hpp"
#include "utils/log_sanitize.hpp"
#include "utils/parse_num.hpp"
#include "utils/disk_util.hpp"
#include "utils/fs_compat.hpp"

#include <sqlite3.h>

#include <algorithm>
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
#include <sstream>
#include <thread>
#include <unordered_set>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace offmap {

namespace {

namespace fs = std::filesystem;
using Json = geo::Json;

constexpr int MAXZ = 22;
constexpr int64_t ACTIVE_MS = 15000;          // `active`: a page asked / stored in the last 15 s
constexpr int64_t BCAST_MIN_MS = 1000;        // state broadcasts without an ack: at most 1 / s
constexpr int OFFMAP_READERS = 2;             // reader threads
constexpr size_t MAX_POSTS_QUEUED = 512;      // writer queue past this: 503
constexpr size_t MAX_READS_QUEUED = 1024;     // reader queue past this: 503
constexpr size_t POST_BATCH = 256;            // posts in one transaction at most
constexpr size_t GC_CHUNK = 2000;             // keys deleted per transaction
constexpr int64_t SCAN_EVERY_MS = 10000;      // the folder looked at again
constexpr int64_t READ_LIMIT_MS = 2000;       // one tile / metadata query on a file
constexpr int64_t SCAN_LIMIT_MS = 10000;      // a missing scan, a count
constexpr int64_t WRITE_LIMIT_MS = 30000;     // a writer statement
constexpr int SQL_MAX_LENGTH = 4 * 1024 * 1024;   // a value's bytes (a blob past it fails: TOOBIG)
constexpr size_t POOL_PER_SET = 3, POOL_TOTAL = 48;
constexpr uint64_t UP_HIGH = 16u << 20, UP_LOW = 4u << 20;

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int64_t epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string dir_path() { return OFFMAP_DIR; }
std::string in_dir(const std::string& file) { return dir_path() + "/" + file; }

// --- logging (file names and metadata text are third-party: sanitized) ------------
std::string L(std::string_view s) { return sanitize_for_terminal(s.substr(0, 300)); }
void warn_throttled(const std::string& what) {
    static std::mutex mu;
    static int64_t last = 0;
    static int suppressed = 0;
    std::lock_guard<std::mutex> lk(mu);
    const int64_t now = steady_ms();
    if (now - last < 5000) { suppressed++; return; }
    std::cerr << "Offline maps: " << L(what);
    if (suppressed) std::cerr << " (" << suppressed << " more warnings not shown)";
    std::cerr << std::endl;
    suppressed = 0;
    last = now;
}

// --- coverage (section 2: integers only) ------------------------------------------
struct Rect { int z = 0, zmin = 0; uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; };
struct Lv { uint32_t X0, X1, Y0, Y1; bool wrap; int64_t count; };

Lv level(const Rect& a, int Lz) {
    const int k = a.z - Lz;
    Lv v{a.x0 >> k, a.x1 >> k, a.y0 >> k, a.y1 >> k, false, 0};
    const int64_t n = int64_t(1) << Lz;
    v.wrap = v.X0 > v.X1;
    const int64_t cols = v.wrap ? n - v.X0 + v.X1 + 1 : int64_t(v.X1) - v.X0 + 1;
    v.count = cols * (int64_t(v.Y1) - v.Y0 + 1);
    return v;
}
bool contains(const Rect& a, int Lz, uint32_t x, uint32_t y) {
    if (Lz < a.zmin || Lz > a.z) return false;
    const Lv v = level(a, Lz);
    if (y < v.Y0 || y > v.Y1) return false;
    return v.wrap ? (x >= v.X0 || x <= v.X1) : (x >= v.X0 && x <= v.X1);
}
int64_t total_of(const Rect& a) {
    int64_t t = 0;
    for (int l = a.zmin; l <= a.z; l++) t += level(a, l).count;
    return t;
}
bool rect_valid(const Rect& a) {
    if (a.zmin < 0 || a.zmin > a.z || a.z > MAXZ) return false;
    const int64_t n = int64_t(1) << a.z;
    if (a.x0 >= n || a.x1 >= n || a.y0 > a.y1 || a.y1 >= n) return false;
    if (a.x0 > a.x1 && (n - a.x0 + a.x1 + 1) * 2 > n) return false;
    return true;
}
bool same_rect(const Rect& a, const Rect& b) {
    return a.z == b.z && a.zmin == b.zmin && a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
}
// column ranges of a level (two for a wrapping one)
int col_ranges(const Lv& v, int Lz, uint32_t c[2][2]) {
    if (!v.wrap) { c[0][0] = v.X0; c[0][1] = v.X1; return 1; }
    c[0][0] = 0; c[0][1] = v.X1;
    c[1][0] = v.X0; c[1][1] = static_cast<uint32_t>((int64_t(1) << Lz) - 1);
    return 2;
}
inline uint32_t tms(int Lz, uint32_t y) { return static_cast<uint32_t>((int64_t(1) << Lz) - 1 - y); }
inline uint64_t key_of(int Lz, uint32_t x, uint32_t y) { return (uint64_t(Lz) << 56) | (uint64_t(x) << 28) | y; }
inline int key_z(uint64_t k) { return int(k >> 56); }
inline uint32_t key_x(uint64_t k) { return uint32_t((k >> 28) & 0xFFFFFFF); }
inline uint32_t key_y(uint64_t k) { return uint32_t(k & 0xFFFFFFF); }

double tile2lon(int64_t x, int z) { return double(x) / double(int64_t(1) << z) * 360.0 - 180.0; }
double tile2lat(int64_t y, int z) {
    const double n = M_PI * (1.0 - 2.0 * double(y) / double(int64_t(1) << z));
    return std::atan(std::sinh(n)) * 180.0 / M_PI;
}
uint32_t lon2x(double lon, int z) {
    const int64_t n = int64_t(1) << z;
    int64_t x = static_cast<int64_t>(std::floor((lon + 180.0) / 360.0 * double(n)));
    return static_cast<uint32_t>(std::clamp<int64_t>(x, 0, n - 1));
}
uint32_t lat2y(double lat, int z) {
    const int64_t n = int64_t(1) << z;
    lat = std::clamp(lat, -85.0511287798, 85.0511287798);
    const double r = lat * M_PI / 180.0;
    int64_t y = static_cast<int64_t>(std::floor((1.0 - std::log(std::tan(r) + 1.0 / std::cos(r)) / M_PI) / 2.0 * double(n)));
    return static_cast<uint32_t>(std::clamp<int64_t>(y, 0, n - 1));
}

// --- text ---------------------------------------------------------------------------
// control characters (C0, DEL, C1) and invalid UTF-8 removed, trimmed, at most
// max_chars code points (*cut: it was longer)
std::string clean_text(std::string_view s, size_t max_chars, bool* cut = nullptr) {
    std::string out;
    size_t chars = 0;
    if (cut) *cut = false;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            i++;
            if (c < 0x20 || c == 0x7F) { if (c == '\t' || c == '\n' || c == '\r') out += ' '; continue; }
            if (chars >= max_chars) { if (cut) *cut = true; break; }
            out += static_cast<char>(c);
            chars++;
            continue;
        }
        const size_t n = json_utf8_len(s, i);
        if (n == 0) { i++; continue; }
        if (c == 0xC2 && static_cast<unsigned char>(s[i + 1]) <= 0x9F) { i += n; continue; }   // C1
        if (chars >= max_chars) { if (cut) *cut = true; break; }
        out.append(s.substr(i, n));
        chars++;
        i += n;
    }
    size_t b = 0, e = out.size();
    while (b < e && out[b] == ' ') b++;
    while (e > b && out[e - 1] == ' ') e--;
    return out.substr(b, e - b);
}
size_t utf8_chars(std::string_view s) {
    size_t n = 0;
    for (char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    return n;
}
bool valid_req(std::string_view s) {
    if (s.empty() || s.size() > 32) return false;
    for (char c : s) if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    return true;
}
bool valid_bg(std::string_view s) {
    if (s.empty()) return true;
    if (s.size() != 7 || s[0] != '#') return false;
    for (size_t i = 1; i < 7; i++) if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    return true;
}
std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool ends_with_ci(std::string_view s, std::string_view suf) {
    if (s.size() < suf.size()) return false;
    for (size_t i = 0; i < suf.size(); i++)
        if (std::tolower(static_cast<unsigned char>(s[s.size() - suf.size() + i])) != suf[i]) return false;
    return true;
}
// a file set's id: its stem lower-cased, every character outside [a-z0-9._-]
// replaced by '-', cut to 48 ("" = no valid id)
std::string id_from_stem(std::string_view stem) {
    std::string id;
    for (size_t i = 0; i < stem.size() && id.size() < 48;) {
        unsigned char c = static_cast<unsigned char>(stem[i]);
        size_t n = 1;
        if (c >= 0x80) { n = json_utf8_len(stem, i); if (n == 0) n = 1; }
        c = static_cast<unsigned char>(std::tolower(c));
        id += (n == 1 && (std::isdigit(c) || (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-')) ? static_cast<char>(c) : '-';
        i += n;
    }
    return valid_set_id(id) ? id : std::string();
}
// "<id>~<n>" / "~<n>": a listed file that is not usable and has no id of its own
bool valid_alias_id(std::string_view s) {
    const size_t t = s.find('~');
    if (t == std::string_view::npos) return false;
    if (t > 0 && !valid_set_id(s.substr(0, t))) return false;
    const std::string_view n = s.substr(t + 1);
    if (n.empty() || n.size() > 6) return false;
    for (char c : n) if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    return true;
}

const char* sniff(std::string_view b) {
    if (b.size() >= 8 && std::memcmp(b.data(), "\x89PNG\r\n\x1a\n", 8) == 0) return "png";
    if (b.size() >= 3 && static_cast<unsigned char>(b[0]) == 0xFF && static_cast<unsigned char>(b[1]) == 0xD8 &&
        static_cast<unsigned char>(b[2]) == 0xFF) return "jpg";
    if (b.size() >= 12 && std::memcmp(b.data(), "RIFF", 4) == 0 && std::memcmp(b.data() + 8, "WEBP", 4) == 0) return "webp";
    return nullptr;
}
const char* mime_of(const char* fmt) {
    if (!fmt) return nullptr;
    if (!std::strcmp(fmt, "png")) return "image/png";
    if (!std::strcmp(fmt, "jpg")) return "image/jpeg";
    if (!std::strcmp(fmt, "webp")) return "image/webp";
    return nullptr;
}
std::string fmt_mb(int64_t b) { return std::to_string(b / (1024 * 1024)) + " MB"; }
std::string thousands(int64_t v) {
    std::string s = std::to_string(v), o;
    for (size_t i = 0; i < s.size(); i++) {
        if (i && (s.size() - i) % 3 == 0) o += ',';
        o += s[i];
    }
    return o;
}

// --- SQLite ------------------------------------------------------------------------
struct Db {
    sqlite3* db = nullptr;
    int64_t deadline = 0;   // steady ms; 0 = none (the progress handler interrupts past it)
    std::vector<std::pair<const char*, sqlite3_stmt*>> st;
    ~Db() { close(); }
    void close() {
        for (auto& p : st) sqlite3_finalize(p.second);
        st.clear();
        if (db) sqlite3_close_v2(db);
        db = nullptr;
    }
    // a cached statement (sql: a literal - compared by pointer)
    sqlite3_stmt* prep(const char* sql) {
        for (auto& p : st)
            if (p.first == sql) { sqlite3_reset(p.second); sqlite3_clear_bindings(p.second); return p.second; }
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &s, nullptr) != SQLITE_OK) return nullptr;
        st.emplace_back(sql, s);
        return s;
    }
    bool exec(const char* sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }
    void limit(int64_t ms) { deadline = ms > 0 ? steady_ms() + ms : 0; }
    std::string err() const { return db ? sqlite3_errmsg(db) : "cannot open"; }
};
// resets a cached statement at the end of its use (a statement left stepping
// holds its read transaction open: an old snapshot, no checkpoint)
struct Q {
    sqlite3_stmt* s;
    explicit Q(sqlite3_stmt* p) : s(p) {}
    ~Q() { if (s) sqlite3_reset(s); }
    explicit operator bool() const { return s != nullptr; }
};

int progress_cb(void* p) {
    const Db* d = static_cast<const Db*>(p);
    return d->deadline && steady_ms() > d->deadline;
}
// a file of somebody else: only reads of tables / views, innocuous functions
int read_auth(void*, int action, const char*, const char*, const char*, const char*) {
    switch (action) {
        case SQLITE_SELECT: case SQLITE_READ: case SQLITE_FUNCTION: case SQLITE_RECURSIVE: return SQLITE_OK;
        default: return SQLITE_DENY;
    }
}

enum class Mode { Read, Write, Create };
std::unique_ptr<Db> open_db(const std::string& path, Mode m, std::string* err) {
    auto d = std::make_unique<Db>();
    const int flags = m == Mode::Read ? SQLITE_OPEN_READONLY
                    : m == Mode::Write ? SQLITE_OPEN_READWRITE : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (sqlite3_open_v2(path.c_str(), &d->db, flags, nullptr) != SQLITE_OK) {
        if (err) *err = d->err();
        return nullptr;
    }
    sqlite3* db = d->db;
    sqlite3_extended_result_codes(db, 1);
    int r = 0;
    sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, &r);
    sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, &r);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_TRIGGER, 0, &r);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, &r);
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, SQL_MAX_LENGTH);
    sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 1000000);
    sqlite3_limit(db, SQLITE_LIMIT_EXPR_DEPTH, 200);
    sqlite3_limit(db, SQLITE_LIMIT_COMPOUND_SELECT, 50);
    sqlite3_limit(db, SQLITE_LIMIT_VDBE_OP, 250000);
    sqlite3_limit(db, SQLITE_LIMIT_ATTACHED, 0);
    sqlite3_limit(db, SQLITE_LIMIT_TRIGGER_DEPTH, 1);
    sqlite3_limit(db, SQLITE_LIMIT_VARIABLE_NUMBER, 64);
    sqlite3_progress_handler(db, 1000, progress_cb, d.get());
    sqlite3_busy_timeout(db, m == Mode::Read ? 2000 : 5000);
    d->exec("PRAGMA mmap_size=0");
    if (m == Mode::Read) {
        d->exec("PRAGMA query_only=1");
        d->exec("PRAGMA cache_size=-2048");
        d->exec("PRAGMA cell_size_check=1");
        sqlite3_set_authorizer(db, read_auth, nullptr);
    } else {
        d->exec("PRAGMA cache_size=-8192");
    }
    return d;
}

bool table_is(Db& d, const char* name, const char* type) {
    d.limit(READ_LIMIT_MS);
    Q q(d.prep("SELECT type FROM sqlite_master WHERE name=?1"));
    if (!q) return false;
    sqlite3_bind_text(q.s, 1, name, -1, SQLITE_STATIC);
    if (sqlite3_step(q.s) != SQLITE_ROW) return false;
    const unsigned char* t = sqlite3_column_text(q.s, 0);
    return t && (type == nullptr ? (!std::strcmp((const char*)t, "table") || !std::strcmp((const char*)t, "view"))
                                 : !std::strcmp((const char*)t, type));
}

// --- the model -----------------------------------------------------------------------
struct Area {
    int64_t id = 0;
    std::string name;
    Rect r;
    int64_t created_ms = 0, total = 0, done = 0;
    int64_t act_ms = -1000000;   // steady ms of the last missing request / stored tile
    std::string who;
    bool shown_active = false;   // as in the last broadcast
    int cur_l = -1;              // missing scan: every tile before (cur_l, cur_y) is held
    uint32_t cur_y = 0;
};
struct Set {
    std::string id, file, path;
    bool managed = false, usable = true;
    std::string why;
    std::string name, attr, fmt = "png", bg;
    int minz = 0, maxz = 0;
    bool light = false;
    int64_t tiles = 0, bytes = 0;
    std::vector<Area> areas;
    int64_t fsize = -1, fmtime = 0;   // file sets: the scan's cache key
    uint64_t gen = 0;                 // a new one when the file is opened / replaced
    int64_t last_write_ms = 0;
    bool ckpt_due = false;
};
using SetP = std::shared_ptr<Set>;

std::mutex g_mu;                 // g_sets and every field in them
std::vector<SetP> g_sets;
std::atomic<uint64_t> g_gen{1};
std::atomic<bool> g_dirty{false};   // the state changed (broadcast within a second)
std::atomic<bool> g_started{false};

SetP find_locked(std::string_view id) {
    for (auto& s : g_sets) if (s->id == id) return s;
    return nullptr;
}
Area* area_locked(Set& s, int64_t id) {
    for (auto& a : s.areas) if (a.id == id) return &a;
    return nullptr;
}
void zooms_locked(Set& s) {
    if (!s.managed) return;
    int lo = MAXZ, hi = 0;
    for (auto& a : s.areas) { lo = std::min(lo, a.r.zmin); hi = std::max(hi, a.r.z); }
    if (s.areas.empty()) lo = hi = 0;
    s.minz = lo;
    s.maxz = hi;
}

// --- the reader connection pool ---------------------------------------------------------
struct PConn { std::unique_ptr<Db> db; std::string id; uint64_t gen; int64_t used; };
std::mutex g_pool_mu;
std::vector<PConn> g_pool;

std::unique_ptr<Db> pool_get(const std::string& id, uint64_t gen, const std::string& path, std::string* err) {
    {
        std::lock_guard<std::mutex> lk(g_pool_mu);
        for (size_t i = 0; i < g_pool.size(); i++)
            if (g_pool[i].id == id && g_pool[i].gen == gen) {
                auto d = std::move(g_pool[i].db);
                g_pool.erase(g_pool.begin() + static_cast<long>(i));
                return d;
            }
    }
    return open_db(path, Mode::Read, err);
}
void pool_put(const std::string& id, uint64_t gen, std::unique_ptr<Db> d) {
    bool current = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(id);
        current = s && s->gen == gen;
    }
    std::unique_ptr<Db> drop;
    {
        std::lock_guard<std::mutex> lk(g_pool_mu);
        size_t same = 0;
        for (auto& p : g_pool) same += p.id == id;
        if (current && same < POOL_PER_SET && g_pool.size() < POOL_TOTAL) g_pool.push_back({std::move(d), id, gen, steady_ms()});
        else drop = std::move(d);
    }
}
// close the idle connections of a set (deleted / replaced) or idle too long
void pool_purge(const std::string& id) {
    std::vector<std::unique_ptr<Db>> drop;
    std::lock_guard<std::mutex> lk(g_pool_mu);
    for (size_t i = 0; i < g_pool.size();)
        if (g_pool[i].id == id) { drop.push_back(std::move(g_pool[i].db)); g_pool.erase(g_pool.begin() + static_cast<long>(i)); }
        else i++;
}
void pool_trim(int64_t idle_ms) {
    std::vector<std::unique_ptr<Db>> drop;
    std::lock_guard<std::mutex> lk(g_pool_mu);
    const int64_t now = steady_ms();
    for (size_t i = 0; i < g_pool.size();)
        if (idle_ms < 0 || now - g_pool[i].used > idle_ms) { drop.push_back(std::move(g_pool[i].db)); g_pool.erase(g_pool.begin() + static_cast<long>(i)); }
        else i++;
}

// --- worker queues --------------------------------------------------------------------
struct PostReq {
    std::string set;
    int z = 0;
    uint32_t x = 0, y = 0;
    int64_t area = 0;
    bool none = false;
    std::string body;
    const char* fmt = nullptr;
    Done done;
};
struct Job {
    bool post = false;
    PostReq p;
    std::function<void()> fn;
};
std::mutex g_qmu;
std::condition_variable g_qcv;
std::deque<Job> g_q;
size_t g_posts_queued = 0;
bool g_stop = false;
std::thread g_writer;

std::mutex g_rmu;
std::condition_variable g_rcv;
std::deque<std::function<void()>> g_rq;
bool g_rstop = false;
std::vector<std::thread> g_readers;

bool writer_post(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(g_qmu);
    if (g_stop || !g_started.load()) return false;
    Job j;
    j.fn = std::move(fn);
    g_q.push_back(std::move(j));
    g_qcv.notify_all();
    return true;
}
bool reader_post(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(g_rmu);
    if (g_rstop || !g_started.load() || g_rq.size() >= MAX_READS_QUEUED) return false;
    g_rq.push_back(std::move(fn));
    g_rcv.notify_one();
    return true;
}
void reader_main() {
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lk(g_rmu);
            g_rcv.wait(lk, [] { return !g_rq.empty() || g_rstop; });
            if (g_rq.empty()) return;
            fn = std::move(g_rq.front());
            g_rq.pop_front();
        }
        fn();
    }
}

Reply text(int code, std::string body) {
    Reply r;
    r.code = code;
    r.body = std::move(body);
    return r;
}

// ======================= writer-thread state (only the writer touches it) =================
std::map<std::string, std::unique_ptr<Db>> g_wdb;   // set id -> write connection
struct Gc { std::string id; uint64_t gen; std::vector<uint64_t> keys; size_t pos = 0; bool vacuum = false; };
std::deque<Gc> g_gc;
std::vector<std::string> g_pending_remove;          // files that could not be removed yet (Windows: still open)
int64_t g_free = 0, g_free_ms = -100000;
int64_t g_seq = 0;
int64_t g_last_bcast = -100000, g_last_scan = 0;

std::mutex g_cache_mu;
std::string g_cached;   // the last state, no ack

int64_t free_bytes(bool fresh = false) {
    const int64_t now = steady_ms();
    if (fresh || now - g_free_ms > 1000) {
        uint64_t f = 0, t = 0;
        if (diskutil::disk_space(dir_path(), &f, &t)) g_free = static_cast<int64_t>(std::min<uint64_t>(f, INT64_MAX));
        g_free_ms = now;
    }
    return g_free;
}
int64_t file_size(const std::string& p) {
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    return ec ? 0 : static_cast<int64_t>(n);
}
void remove_file_set(const std::string& path) {
    for (const char* suf : {"", "-wal", "-shm", "-journal"}) {
        const std::string p = path + suf;
        std::error_code ec;
        if (!fs::exists(p, ec)) continue;
        fs::remove(p, ec);
        if (ec) g_pending_remove.push_back(p);
    }
}

struct Ack { std::string req; bool ok = true; std::string set; int64_t area = 0; std::string error; };

std::string build_body() {
    // sizes and free space outside the lock (file system calls)
    std::vector<std::pair<std::string, std::string>> files;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& s : g_sets) files.emplace_back(s->id, s->path);   // every set: managed, file, not usable
    }
    std::map<std::string, int64_t> sizes;
    for (auto& [id, p] : files) sizes[id] = file_size(p) + file_size(p + "-wal");
    const int64_t fr = free_bytes();
    const int64_t now = steady_ms();
    std::ostringstream o;
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<SetP> v = g_sets;
    std::sort(v.begin(), v.end(), [](const SetP& a, const SetP& b) {
        const std::string la = lower_ascii(a->name), lb = lower_ascii(b->name);
        return la != lb ? la < lb : a->id < b->id;
    });
    o << "{\"seq\":" << ++g_seq << ",\"sets\":[";
    bool first = true;
    for (auto& s : v) {
        if (auto it = sizes.find(s->id); it != sizes.end()) s->bytes = it->second;
        o << (first ? "" : ",") << "{\"id\":\"" << json_escape(s->id) << "\",\"name\":\"" << json_escape(s->name)
          << "\",\"attr\":\"" << json_escape(s->attr) << "\",\"file\":\"" << json_escape(s->file)
          << "\",\"managed\":" << (s->managed ? "true" : "false") << ",\"usable\":" << (s->usable ? "true" : "false")
          << ",\"why\":\"" << json_escape(s->why) << "\",\"fmt\":\"" << json_escape(s->usable ? s->fmt : "")
          << "\",\"min\":" << s->minz << ",\"max\":" << s->maxz << ",\"light\":" << (s->light ? "true" : "false")
          << ",\"bg\":\"" << json_escape(s->bg) << "\",\"tiles\":" << s->tiles << ",\"bytes\":" << s->bytes << ",\"areas\":[";
        first = false;
        std::vector<Area*> as;
        for (auto& a : s->areas) as.push_back(&a);
        std::sort(as.begin(), as.end(), [](const Area* a, const Area* b) {
            return a->created_ms != b->created_ms ? a->created_ms < b->created_ms : a->id < b->id;
        });
        bool fa = true;
        for (Area* a : as) {
            a->shown_active = now - a->act_ms < ACTIVE_MS;
            o << (fa ? "" : ",") << "{\"id\":" << a->id << ",\"name\":\"" << json_escape(a->name) << "\",\"z\":" << a->r.z
              << ",\"zmin\":" << a->r.zmin << ",\"x0\":" << a->r.x0 << ",\"y0\":" << a->r.y0 << ",\"x1\":" << a->r.x1
              << ",\"y1\":" << a->r.y1 << ",\"total\":" << a->total << ",\"done\":" << a->done
              << ",\"active\":" << (a->shown_active ? "true" : "false") << ",\"created_ms\":" << a->created_ms << "}";
            fa = false;
        }
        o << "]}";
    }
    o << "],\"free_bytes\":" << fr << ",\"max_area_tiles\":" << OFFMAP_MAX_AREA_TILES
      << ",\"max_tile_bytes\":" << OFFMAP_MAX_TILE_BYTES;
    return o.str();
}

void publish(const Ack* ack) {
    const std::string body = build_body();
    const std::string plain = "{\"offline_maps\":" + body + "}}";
    {
        std::lock_guard<std::mutex> lk(g_cache_mu);
        g_cached = plain;
    }
    if (ack) {
        std::string m = "{\"offline_maps\":" + body + ",\"ack\":{\"req\":\"" + json_escape(ack->req) + "\",\"ok\":" +
                        (ack->ok ? "true" : "false") + ",\"set\":\"" + json_escape(ack->set) + "\",\"area\":" +
                        std::to_string(ack->area) + ",\"error\":\"" + json_escape(ack->error) + "\"}}}";
        WebSocketServer::broadcast_json_message(m);
    } else {
        WebSocketServer::broadcast_json_message(plain);
    }
    g_last_bcast = steady_ms();
    g_dirty.store(false);
}
void answer(Ack a, const std::string& error = "") {
    if (!error.empty()) {
        a.ok = false;
        a.error = error;
        std::cout << "Offline maps: refused - " << L(error) << std::endl;
    }
    publish(&a);
}

// --- managed files -------------------------------------------------------------------------
bool meta_put(Db& d, const char* k, const std::string& v) {
    Q q(d.prep("INSERT OR REPLACE INTO metadata(name, value) VALUES(?1, ?2)"));
    if (!q) return false;
    sqlite3_bind_text(q.s, 1, k, -1, SQLITE_STATIC);
    sqlite3_bind_text(q.s, 2, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
    return sqlite3_step(q.s) == SQLITE_DONE;
}
bool meta_del(Db& d, const char* k) {
    Q q(d.prep("DELETE FROM metadata WHERE name=?1"));
    if (!q) return false;
    sqlite3_bind_text(q.s, 1, k, -1, SQLITE_STATIC);
    return sqlite3_step(q.s) == SQLITE_DONE;
}
std::string num6(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.6f", is_finite_value(v) ? v : 0.0);
    return b;
}
// minzoom / maxzoom / bounds from the areas (in the caller's transaction)
bool meta_extent(Db& d, const std::vector<Rect>& rs) {
    if (rs.empty()) return true;
    int lo = MAXZ, hi = 0;
    double w = 180, s = 90, e = -180, n = -90;
    for (const Rect& r : rs) {
        lo = std::min(lo, r.zmin);
        hi = std::max(hi, r.z);
        if (r.x0 > r.x1) { w = -180; e = 180; }
        else { w = std::min(w, tile2lon(r.x0, r.z)); e = std::max(e, tile2lon(int64_t(r.x1) + 1, r.z)); }
        n = std::max(n, tile2lat(r.y0, r.z));
        s = std::min(s, tile2lat(int64_t(r.y1) + 1, r.z));
    }
    return meta_put(d, "minzoom", std::to_string(lo)) && meta_put(d, "maxzoom", std::to_string(hi)) &&
           meta_put(d, "bounds", num6(w) + "," + num6(s) + "," + num6(e) + "," + num6(n));
}

// tiles + no-tile marks in a rectangle of one level (TMS rows r0..r1)
const char* SQL_COUNT =
    "SELECT (SELECT COUNT(*) FROM tiles WHERE zoom_level=?1 AND tile_column BETWEEN ?2 AND ?3 AND tile_row BETWEEN ?4 AND ?5)"
    " + (SELECT COUNT(*) FROM kraken_none WHERE zoom_level=?1 AND tile_column BETWEEN ?2 AND ?3 AND tile_row BETWEEN ?4 AND ?5)";
const char* SQL_KEYS =
    "SELECT tile_column, tile_row FROM tiles WHERE zoom_level=?1 AND tile_column BETWEEN ?2 AND ?3 AND tile_row BETWEEN ?4 AND ?5"
    " UNION ALL SELECT tile_column, tile_row FROM kraken_none WHERE zoom_level=?1 AND tile_column BETWEEN ?2 AND ?3 AND tile_row BETWEEN ?4 AND ?5";
void bind5(sqlite3_stmt* s, int Lz, uint32_t c0, uint32_t c1, uint32_t r0, uint32_t r1) {
    sqlite3_bind_int(s, 1, Lz);
    sqlite3_bind_int64(s, 2, c0);
    sqlite3_bind_int64(s, 3, c1);
    sqlite3_bind_int64(s, 4, r0);
    sqlite3_bind_int64(s, 5, r1);
}
// how many keys of the area the file holds (-1: failed)
int64_t count_done(Db& d, const Rect& r) {
    int64_t n = 0;
    for (int l = r.zmin; l <= r.z; l++) {
        const Lv v = level(r, l);
        uint32_t c[2][2];
        const int nc = col_ranges(v, l, c);
        for (int i = 0; i < nc; i++) {
            Q q(d.prep(SQL_COUNT));
            if (!q) return -1;
            bind5(q.s, l, c[i][0], c[i][1], tms(l, v.Y1), tms(l, v.Y0));
            if (sqlite3_step(q.s) != SQLITE_ROW) return -1;
            n += sqlite3_column_int64(q.s, 0);
        }
    }
    return n;
}
// every key of the area the file holds
bool keys_in(Db& d, const Rect& r, std::vector<uint64_t>* out) {
    for (int l = r.zmin; l <= r.z; l++) {
        const Lv v = level(r, l);
        uint32_t c[2][2];
        const int nc = col_ranges(v, l, c);
        for (int i = 0; i < nc; i++) {
            Q q(d.prep(SQL_KEYS));
            if (!q) return false;
            bind5(q.s, l, c[i][0], c[i][1], tms(l, v.Y1), tms(l, v.Y0));
            int rc;
            while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) {
                const int64_t x = sqlite3_column_int64(q.s, 0), row = sqlite3_column_int64(q.s, 1);
                const int64_t n = int64_t(1) << l;
                if (x < 0 || x >= n || row < 0 || row >= n) continue;
                out->push_back(key_of(l, uint32_t(x), tms(l, uint32_t(row))));
            }
            if (rc != SQLITE_DONE) return false;
        }
    }
    return true;
}
bool all_keys(Db& d, std::vector<uint64_t>* out) {
    for (const char* sql : {"SELECT zoom_level, tile_column, tile_row FROM tiles", "SELECT zoom_level, tile_column, tile_row FROM kraken_none"}) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(d.db, sql, -1, &s, nullptr) != SQLITE_OK) return false;
        int rc;
        while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
            const int64_t z = sqlite3_column_int64(s, 0), x = sqlite3_column_int64(s, 1), row = sqlite3_column_int64(s, 2);
            if (z < 0 || z > MAXZ) continue;
            const int64_t n = int64_t(1) << z;
            if (x < 0 || x >= n || row < 0 || row >= n) continue;   // nothing a page can ask for: left alone
            out->push_back(key_of(int(z), uint32_t(x), tms(int(z), uint32_t(row))));
        }
        sqlite3_finalize(s);
        if (rc != SQLITE_DONE) return false;
    }
    return true;
}

std::string meta_get_all(Db& d, std::map<std::string, std::string>* m) {
    // only the keys read here; a value cut to 1024 bytes (a 2 GB value fails: TOOBIG)
    d.limit(READ_LIMIT_MS);
    sqlite3_stmt* s = nullptr;
    const char* sql = "SELECT name, substr(value, 1, 1024) FROM metadata WHERE name IN ('name','format','minzoom','maxzoom',"
                      "'bounds','attribution','kraken_offmap','kraken_light','kraken_bg','kraken_gc') LIMIT 100";
    if (sqlite3_prepare_v2(d.db, sql, -1, &s, nullptr) != SQLITE_OK) { std::string e = d.err(); d.limit(0); return e; }
    int rc;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        const unsigned char* k = sqlite3_column_text(s, 0);
        const unsigned char* v = sqlite3_column_text(s, 1);
        if (k && v && !m->count((const char*)k)) (*m)[(const char*)k] = std::string((const char*)v, static_cast<size_t>(sqlite3_column_bytes(s, 1)));
    }
    std::string e = rc == SQLITE_DONE ? "" : d.err();
    sqlite3_finalize(s);
    d.limit(0);
    return e;
}
bool parse_zoom(const std::string& s, int* z) {
    uint64_t v = 0;
    std::string t = clean_text(s, 8);
    if (!parse_uint(t, 99, &v)) return false;
    *z = static_cast<int>(std::min<uint64_t>(v, MAXZ));
    return true;
}

// open a managed file for writing and load it into a Set (false: not ours / damaged)
bool load_managed(const std::string& path, Set* s, std::unique_ptr<Db>* out, bool* gc, std::string* err) {
    auto d = open_db(path, Mode::Write, err);
    if (!d) return false;
    d->limit(WRITE_LIMIT_MS);
    if (!table_is(*d, "tiles", "table") || !table_is(*d, "metadata", "table") || !table_is(*d, "kraken_areas", "table") ||
        !table_is(*d, "kraken_none", "table")) { *err = "not a saved-areas file"; return false; }
    std::map<std::string, std::string> m;
    if (std::string e = meta_get_all(*d, &m); !e.empty()) { *err = e; return false; }
    if (m["kraken_offmap"] != "1") { *err = "not a saved-areas file"; return false; }
    d->limit(WRITE_LIMIT_MS);
    sqlite3_stmt* jm = nullptr;
    if (sqlite3_prepare_v2(d->db, "PRAGMA journal_mode=WAL", -1, &jm, nullptr) != SQLITE_OK) { *err = d->err(); return false; }
    const int jrc = sqlite3_step(jm);
    const std::string mode = jrc == SQLITE_ROW && sqlite3_column_text(jm, 0) ? (const char*)sqlite3_column_text(jm, 0) : "";
    sqlite3_finalize(jm);
    if (mode != "wal") { *err = "can't open it for writing (" + d->err() + ")"; return false; }
    d->exec("PRAGMA synchronous=NORMAL");
    d->exec("PRAGMA journal_size_limit=16777216");
    s->managed = true;
    s->name = clean_text(m["name"], 200);
    s->attr = clean_text(m["attribution"], 200);
    std::string f = lower_ascii(m["format"]);
    s->fmt = f == "jpeg" ? "jpg" : (f == "jpg" || f == "webp") ? f : "png";
    s->light = m["kraken_light"] == "1";
    s->bg = valid_bg(m["kraken_bg"]) ? m["kraken_bg"] : "";
    *gc = m["kraken_gc"] == "1";
    s->areas.clear();
    {
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(d->db, "SELECT id, name, z, zmin, x0, y0, x1, y1, created_ms FROM kraken_areas LIMIT 1000",
                               -1, &q, nullptr) != SQLITE_OK) { *err = d->err(); return false; }
        while (sqlite3_step(q) == SQLITE_ROW) {
            Area a;
            a.id = sqlite3_column_int64(q, 0);
            const unsigned char* nm = sqlite3_column_text(q, 1);
            a.name = clean_text(nm ? (const char*)nm : "", 60);
            const int64_t z = sqlite3_column_int64(q, 2), zmin = sqlite3_column_int64(q, 3);
            const int64_t x0 = sqlite3_column_int64(q, 4), y0 = sqlite3_column_int64(q, 5), x1 = sqlite3_column_int64(q, 6),
                          y1 = sqlite3_column_int64(q, 7);
            a.created_ms = sqlite3_column_int64(q, 8);
            if (z < 0 || z > MAXZ || zmin < 0 || x0 < 0 || y0 < 0 || x1 < 0 || y1 < 0 || x0 > 0xFFFFFFF || x1 > 0xFFFFFFF ||
                y0 > 0xFFFFFFF || y1 > 0xFFFFFFF || a.id <= 0) continue;
            a.r = Rect{int(z), int(zmin), uint32_t(x0), uint32_t(y0), uint32_t(x1), uint32_t(y1)};
            if (!rect_valid(a.r) || a.name.empty()) { warn_throttled("an area of " + path + " is not valid - ignored"); continue; }
            a.total = total_of(a.r);
            if (s->areas.size() < static_cast<size_t>(OFFMAP_MAX_AREAS)) s->areas.push_back(std::move(a));
        }
        sqlite3_finalize(q);
    }
    for (auto& a : s->areas) {
        const int64_t n = count_done(*d, a.r);
        if (n < 0) { *err = d->err(); return false; }
        a.done = std::min(n, a.total);
    }
    {
        Q q(d->prep("SELECT COUNT(*) FROM tiles"));
        if (q && sqlite3_step(q.s) == SQLITE_ROW) s->tiles = sqlite3_column_int64(q.s, 0);
    }
    d->limit(0);
    zooms_locked(*s);
    *out = std::move(d);
    return true;
}

// --- file sets: the hardened read ----------------------------------------------------------
// classify a file (path) as somebody else's MBTiles file: what the state shows
void read_file_set(const std::string& path, Set* s) {
    s->managed = false;
    s->usable = false;
    s->areas.clear();
    std::string err;
    auto d = open_db(path, Mode::Read, &err);
    auto bad = [&](const std::string& why) { s->usable = false; s->why = why; s->fmt = ""; };
    if (!d) return bad("can't open it: " + clean_text(err, 120));
    if (!table_is(*d, "metadata", nullptr) || !table_is(*d, "tiles", nullptr)) {
        // (a non-SQLite file fails on its first query: "file is not a database")
        const int rc = sqlite3_errcode(d->db);
        if (rc == SQLITE_NOTADB || rc == SQLITE_CORRUPT) return bad("not an MBTiles file (not an SQLite database)");
        return bad("not an MBTiles file (no metadata and tiles tables)");
    }
    std::map<std::string, std::string> m;
    if (std::string e = meta_get_all(*d, &m); !e.empty()) return bad("its metadata can't be read: " + clean_text(e, 120));
    s->name = clean_text(m["name"], 200);
    if (s->name.empty()) s->name = clean_text(fs::path(path).stem().string(), 200);
    s->attr = clean_text(m["attribution"], 200);
    s->light = m["kraken_light"] == "1";
    s->bg = valid_bg(m["kraken_bg"]) ? m["kraken_bg"] : "";
    std::string f = lower_ascii(clean_text(m["format"], 20));
    if (f == "pbf" || f == "mvt" || f == "application/x-protobuf")
        return bad("vector tiles (pbf): only raster maps (png / jpg / webp) can be shown");
    if (f == "jpeg") f = "jpg";
    if (f != "png" && f != "jpg" && f != "webp") {
        // no / another format: the first tile says
        d->limit(READ_LIMIT_MS);
        Q q(d->prep("SELECT tile_data FROM tiles LIMIT 1"));
        const char* sn = nullptr;
        if (q && sqlite3_step(q.s) == SQLITE_ROW) {
            const void* b = sqlite3_column_blob(q.s, 0);
            sn = b ? sniff(std::string_view(static_cast<const char*>(b), static_cast<size_t>(sqlite3_column_bytes(q.s, 0)))) : nullptr;
        }
        d->limit(0);
        if (!sn) return bad(f.empty() ? "no raster tiles found in it (png / jpg / webp)"
                                      : "its tiles are \"" + f + "\": only png / jpg / webp can be shown");
        f = sn;
    }
    s->fmt = f;
    int zmin = -1, zmax = -1;
    if (!parse_zoom(m["minzoom"], &zmin) || !parse_zoom(m["maxzoom"], &zmax) || zmin > zmax) {
        d->limit(SCAN_LIMIT_MS);
        Q q(d->prep("SELECT MIN(zoom_level), MAX(zoom_level) FROM tiles"));
        if (q && sqlite3_step(q.s) == SQLITE_ROW && sqlite3_column_type(q.s, 0) == SQLITE_INTEGER) {
            zmin = static_cast<int>(std::clamp<int64_t>(sqlite3_column_int64(q.s, 0), 0, MAXZ));
            zmax = static_cast<int>(std::clamp<int64_t>(sqlite3_column_int64(q.s, 1), 0, MAXZ));
        }
        d->limit(0);
        if (zmin < 0 || zmax < zmin) return bad("its zoom levels can't be read");
    }
    s->minz = zmin;
    s->maxz = zmax;
    // the synthetic area (id 0): bounds at maxzoom
    Rect r{zmax, zmin, 0, 0, 0, 0};
    const int64_t n = int64_t(1) << zmax;
    double b[4];
    bool have = false;
    {
        const std::string bs = clean_text(m["bounds"], 200);
        int k = 0;
        size_t p = 0;
        while (k < 4 && p <= bs.size()) {
            size_t e = bs.find(',', p);
            if (e == std::string::npos) e = bs.size();
            try { b[k] = std::stod(bs.substr(p, e - p)); } catch (...) { break; }
            if (!is_finite_value(b[k])) break;
            k++;
            p = e + 1;
        }
        have = k == 4 && b[1] < b[3] && b[0] >= -180 && b[2] <= 180 && b[0] <= 180 && b[2] >= -180;
    }
    if (have) {
        r.x0 = lon2x(b[0], zmax);
        r.x1 = b[2] >= 180 ? uint32_t(n - 1) : lon2x(std::nextafter(b[2], -1e9), zmax);
        r.y0 = lat2y(b[3], zmax);
        r.y1 = lat2y(std::nextafter(b[1], 1e9), zmax);
        if (r.y0 > r.y1) std::swap(r.y0, r.y1);
        if (b[0] > b[2] && !rect_valid(r)) { r.x0 = 0; r.x1 = uint32_t(n - 1); }
        if (b[0] <= b[2] && r.x0 > r.x1) std::swap(r.x0, r.x1);
    } else {
        d->limit(SCAN_LIMIT_MS);
        Q q(d->prep("SELECT MIN(tile_column), MAX(tile_column), MIN(tile_row), MAX(tile_row) FROM tiles WHERE zoom_level=?1"));
        bool ok = false;
        if (q) {
            sqlite3_bind_int(q.s, 1, zmax);
            if (sqlite3_step(q.s) == SQLITE_ROW && sqlite3_column_type(q.s, 0) == SQLITE_INTEGER) {
                auto cl = [&](int i) { return uint32_t(std::clamp<int64_t>(sqlite3_column_int64(q.s, i), 0, n - 1)); };
                r.x0 = cl(0); r.x1 = cl(1);
                r.y0 = tms(zmax, cl(3)); r.y1 = tms(zmax, cl(2));
                ok = r.x0 <= r.x1 && r.y0 <= r.y1;
            }
        }
        d->limit(0);
        if (!ok) { r.x0 = 0; r.x1 = uint32_t(n - 1); r.y0 = 0; r.y1 = uint32_t(n - 1); }
    }
    if (!rect_valid(r)) { r.x0 = 0; r.x1 = uint32_t(n - 1); r.y0 = 0; r.y1 = uint32_t(n - 1); }
    Area a;
    a.id = 0;
    a.name = s->name.substr(0, std::min<size_t>(s->name.size(), 240));
    a.name = clean_text(a.name, 60);
    if (a.name.empty()) a.name = "file";
    a.r = r;
    a.total = a.done = total_of(r);
    a.created_ms = fs_mtime_ms(path);
    s->areas.push_back(std::move(a));
    {
        d->limit(SCAN_LIMIT_MS);
        Q q(d->prep("SELECT COUNT(*) FROM tiles"));
        s->tiles = q && sqlite3_step(q.s) == SQLITE_ROW ? sqlite3_column_int64(q.s, 0) : 0;
        d->limit(0);
    }
    s->usable = true;
    s->why = "";
}

// --- the folder scan (writer) -----------------------------------------------------------
int g_alias = 0;
bool scan_folder() {
    std::error_code ec;
    struct F { std::string name; int64_t size, mtime; };
    std::vector<F> files;
    for (fs::directory_iterator it(dir_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string nm = it->path().filename().string();
        if (nm.empty() || nm[0] == '.' || !ends_with_ci(nm, ".mbtiles")) continue;
        std::error_code e2;
        if (!it->is_regular_file(e2)) continue;
        const std::string p = in_dir(nm);
        files.push_back({nm, file_size(p), fs_mtime_ms(p)});
    }
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return a.name < b.name; });
    bool changed = false;
    // gone: dropped (a managed file removed by hand: its connection closed)
    std::vector<SetP> cur;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        cur = g_sets;
    }
    for (auto& s : cur) {
        const bool there = std::any_of(files.begin(), files.end(), [&](const F& f) { return f.name == s->file; });
        if (there) continue;
        std::cout << "Offline maps: " << L(s->file) << " is gone from the folder" << std::endl;
        g_wdb.erase(s->id);
        g_gc.erase(std::remove_if(g_gc.begin(), g_gc.end(), [&](const Gc& g) { return g.id == s->id; }), g_gc.end());
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_sets.erase(std::remove(g_sets.begin(), g_sets.end(), s), g_sets.end());
        }
        pool_purge(s->id);
        changed = true;
    }
    // new or changed files
    std::vector<SetP> fresh;
    for (const F& f : files) {
        SetP known;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            for (auto& s : g_sets) if (s->file == f.name) known = s;
        }
        if (known && (known->managed || (known->fsize == f.size && known->fmtime == f.mtime))) continue;
        auto s = std::make_shared<Set>();
        s->file = f.name;
        s->path = in_dir(f.name);
        s->fsize = f.size;
        s->fmtime = f.mtime;
        s->gen = g_gen.fetch_add(1);
        std::unique_ptr<Db> w;
        bool gc = false;
        std::string err;
        if (load_managed(s->path, s.get(), &w, &gc, &err)) {
            if (s->name.empty()) s->name = clean_text(fs::path(f.name).stem().string(), 200);
            s->managed = true;
            s->usable = true;
        } else {
            read_file_set(s->path, s.get());
        }
        if (known) {
            // replaced while running: the old one's connections go, its id stays
            s->id = known->id;
            std::cout << "Offline maps: " << L(f.name) << " changed - read again" << std::endl;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                for (auto& x : g_sets) if (x == known) x = s;
            }
            pool_purge(known->id);
            if (s->managed) g_wdb[s->id] = std::move(w);
            changed = true;
            continue;
        }
        if (s->managed) {
            // (the id is decided below; the connection is kept with it)
            s->ckpt_due = gc;   // borrowed flag: "resume a deletion" (cleared below)
            fresh.push_back(s);
            g_wdb["\x01" + f.name] = std::move(w);
        } else {
            fresh.push_back(s);
        }
    }
    // ids: the sets already known keep theirs; then managed files; then by file name
    std::stable_sort(fresh.begin(), fresh.end(), [](const SetP& a, const SetP& b) { return a->managed > b->managed; });
    for (auto& s : fresh) {
        const std::string base = id_from_stem(fs::path(s->file).stem().string());
        std::unique_ptr<Db> w;
        if (s->managed) {
            auto it = g_wdb.find("\x01" + s->file);
            w = std::move(it->second);
            g_wdb.erase(it);
        }
        bool taken = base.empty();
        size_t count = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            count = g_sets.size();
            if (!taken) taken = find_locked(base) != nullptr;
        }
        if (count >= static_cast<size_t>(OFFMAP_MAX_SETS)) {
            warn_throttled("more than " + std::to_string(OFFMAP_MAX_SETS) + " map files in " + dir_path() + ": " + s->file + " is not listed");
            continue;
        }
        const bool resume_gc = s->managed && s->ckpt_due;
        s->ckpt_due = false;
        if (taken) {
            s->id = base + "~" + std::to_string(++g_alias + 1);
            s->usable = false;
            s->managed = false;
            s->areas.clear();
            s->why = base.empty() ? "the file name must start with a letter or a digit" : "same name as another file";
            w.reset();
        } else {
            s->id = base;
        }
        if (s->managed) {
            g_wdb[s->id] = std::move(w);
            if (resume_gc) {
                // a deletion that did not finish: the keys no area covers go
                std::vector<uint64_t> keys;
                Db& d = *g_wdb[s->id];
                d.limit(WRITE_LIMIT_MS);
                if (all_keys(d, &keys)) {
                    std::vector<uint64_t> drop;
                    for (uint64_t k : keys) {
                        bool cov = false;
                        for (auto& a : s->areas) if (contains(a.r, key_z(k), key_x(k), key_y(k))) { cov = true; break; }
                        if (!cov) drop.push_back(k);
                    }
                    g_gc.push_back({s->id, s->gen, std::move(drop), 0, false});
                }
                d.limit(0);
            }
        }
        std::cout << "Offline maps: " << L(s->file) << (s->managed ? " (saved areas, " : " (file, ")
                  << (s->usable ? std::to_string(s->tiles) + " tiles)" : "not usable: " + s->why + ")") << std::endl;
        std::lock_guard<std::mutex> lk(g_mu);
        g_sets.push_back(s);
        changed = true;
    }
    g_last_scan = steady_ms();
    return changed;
}

// --- tile posts (writer) ----------------------------------------------------------------
void process_posts(std::vector<Job>& batch) {
    struct Item { PostReq* p; int code = 0; std::string err; };
    std::vector<Item> items;
    for (auto& j : batch) items.push_back({&j.p});
    const int64_t fr = free_bytes();
    std::map<std::string, std::vector<Item*>> by_set;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& it : items) {
            PostReq& p = *it.p;
            SetP s = find_locked(p.set);
            if (!s || !s->usable) { it.code = 404; it.err = "no such map set"; continue; }
            if (!s->managed) { it.code = 403; it.err = "this map set is a file: read only"; continue; }
            Area* a = area_locked(*s, p.area);
            if (!a) { it.code = 404; it.err = "no such area"; continue; }
            if (!contains(a->r, p.z, p.x, p.y)) { it.code = 409; it.err = "the tile is not in that area"; continue; }
            if (fr < OFFMAP_FREE_RESERVE + static_cast<int64_t>(p.body.size())) {
                it.code = 507;
                it.err = "not enough free space (" + fmt_mb(fr) + " free, keeping " + fmt_mb(OFFMAP_FREE_RESERVE) + ")";
                continue;
            }
            by_set[p.set].push_back(&it);
        }
    }
    for (auto& [id, list] : by_set) {
        auto wit = g_wdb.find(id);
        if (wit == g_wdb.end()) { for (Item* it : list) { it->code = 404; it->err = "no such map set"; } continue; }
        Db& d = *wit->second;
        d.limit(WRITE_LIMIT_MS);
        std::vector<uint64_t> new_keys;
        int64_t tile_delta = 0;
        bool ok = d.exec("BEGIN IMMEDIATE");
        std::string first_fmt;
        int64_t tiles_before = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (SetP s = find_locked(id)) tiles_before = s->tiles;
        }
        for (Item* it : list) {
            if (!ok) break;
            PostReq& p = *it->p;
            const uint32_t row = tms(p.z, p.y);
            bool had_tile = false, had_none = false;
            {
                Q q(d.prep("SELECT 1 FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"));
                if (!q) { ok = false; break; }
                sqlite3_bind_int(q.s, 1, p.z); sqlite3_bind_int64(q.s, 2, p.x); sqlite3_bind_int64(q.s, 3, row);
                const int rc = sqlite3_step(q.s);
                if (rc != SQLITE_ROW && rc != SQLITE_DONE) { ok = false; break; }
                had_tile = rc == SQLITE_ROW;
            }
            {
                Q q(d.prep("SELECT 1 FROM kraken_none WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"));
                if (!q) { ok = false; break; }
                sqlite3_bind_int(q.s, 1, p.z); sqlite3_bind_int64(q.s, 2, p.x); sqlite3_bind_int64(q.s, 3, row);
                const int rc = sqlite3_step(q.s);
                if (rc != SQLITE_ROW && rc != SQLITE_DONE) { ok = false; break; }
                had_none = rc == SQLITE_ROW;
            }
            const char* sql_a = p.none ? "DELETE FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"
                                       : "DELETE FROM kraken_none WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3";
            if (p.none ? had_tile : had_none) {
                Q q(d.prep(sql_a));
                if (!q) { ok = false; break; }
                sqlite3_bind_int(q.s, 1, p.z); sqlite3_bind_int64(q.s, 2, p.x); sqlite3_bind_int64(q.s, 3, row);
                if (sqlite3_step(q.s) != SQLITE_DONE) { ok = false; break; }
            }
            if (p.none) {
                Q q(d.prep("INSERT OR IGNORE INTO kraken_none(zoom_level, tile_column, tile_row) VALUES(?1, ?2, ?3)"));
                if (!q) { ok = false; break; }
                sqlite3_bind_int(q.s, 1, p.z); sqlite3_bind_int64(q.s, 2, p.x); sqlite3_bind_int64(q.s, 3, row);
                if (sqlite3_step(q.s) != SQLITE_DONE) { ok = false; break; }
                if (had_tile) tile_delta--;
            } else {
                Q q(d.prep("INSERT OR REPLACE INTO tiles(zoom_level, tile_column, tile_row, tile_data) VALUES(?1, ?2, ?3, ?4)"));
                if (!q) { ok = false; break; }
                sqlite3_bind_int(q.s, 1, p.z); sqlite3_bind_int64(q.s, 2, p.x); sqlite3_bind_int64(q.s, 3, row);
                sqlite3_bind_blob(q.s, 4, p.body.data(), static_cast<int>(p.body.size()), SQLITE_STATIC);
                if (sqlite3_step(q.s) != SQLITE_DONE) { ok = false; break; }
                if (!had_tile) {
                    tile_delta++;
                    if (tiles_before == 0 && first_fmt.empty()) first_fmt = p.fmt;
                }
            }
            if (!had_tile && !had_none) new_keys.push_back(key_of(p.z, p.x, p.y));
        }
        if (ok && !first_fmt.empty()) ok = meta_put(d, "format", first_fmt);
        if (ok) ok = d.exec("COMMIT");
        if (!ok) {
            const std::string e = d.err();
            d.exec("ROLLBACK");
            warn_throttled("storing tiles in " + id + " failed: " + e);
            const bool full = sqlite3_extended_errcode(d.db) == SQLITE_FULL;
            for (Item* it : list) { it->code = full ? 507 : 503; it->err = full ? "the drive is full" : "the store is busy: try again"; }
            d.limit(0);
            continue;
        }
        d.limit(0);
        const int64_t now = steady_ms();
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(id);
        if (!s) continue;
        for (uint64_t k : new_keys)
            for (auto& a : s->areas)
                if (contains(a.r, key_z(k), key_x(k), key_y(k))) a.done = std::min(a.done + 1, a.total);
        s->tiles += tile_delta;
        if (!first_fmt.empty()) s->fmt = first_fmt;
        for (Item* it : list) {
            it->code = 204;
            if (Area* a = area_locked(*s, it->p->area)) a->act_ms = now;
        }
        s->last_write_ms = now;
        s->ckpt_due = true;
        g_dirty.store(true);
    }
    for (auto& it : items) {
        Reply r = text(it.code, it.err);
        if (it.code == 204) r.body.clear();
        if (it.p->done) it.p->done(std::move(r));
    }
}

// --- deletion in chunks (writer) --------------------------------------------------------
void gc_step() {
    if (g_gc.empty()) return;
    Gc& g = g_gc.front();
    std::vector<Rect> rects;
    bool alive = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(g.id);
        if (s && s->gen == g.gen && s->managed) {
            alive = true;
            for (auto& a : s->areas) rects.push_back(a.r);
        }
    }
    auto wit = g_wdb.find(g.id);
    if (!alive || wit == g_wdb.end()) { g_gc.pop_front(); return; }
    Db& d = *wit->second;
    d.limit(WRITE_LIMIT_MS);
    if (g.vacuum) {
        // the freed pages back to the drive, a few thousand at a time
        d.exec("PRAGMA incremental_vacuum(2000)");
        int64_t fl = 0;
        {
            Q q(d.prep("PRAGMA freelist_count"));
            if (q && sqlite3_step(q.s) == SQLITE_ROW) fl = sqlite3_column_int64(q.s, 0);
        }
        d.limit(0);
        if (fl == 0) g_gc.pop_front();
        g_dirty.store(true);
        return;
    }
    const size_t end = std::min(g.keys.size(), g.pos + GC_CHUNK);
    bool ok = d.exec("BEGIN IMMEDIATE");
    int64_t tiles_gone = 0;
    for (size_t i = g.pos; ok && i < end; i++) {
        const uint64_t k = g.keys[i];
        const int z = key_z(k);
        const uint32_t x = key_x(k), y = key_y(k);
        bool cov = false;
        for (const Rect& r : rects) if (contains(r, z, x, y)) { cov = true; break; }
        if (cov) continue;   // an area added meanwhile covers it: it stays
        for (const char* sql : {"DELETE FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3",
                                "DELETE FROM kraken_none WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"}) {
            Q q(d.prep(sql));
            if (!q) { ok = false; break; }
            sqlite3_bind_int(q.s, 1, z); sqlite3_bind_int64(q.s, 2, x); sqlite3_bind_int64(q.s, 3, tms(z, y));
            if (sqlite3_step(q.s) != SQLITE_DONE) { ok = false; break; }
            if (sql[12] == 't') tiles_gone += sqlite3_changes(d.db);
        }
    }
    const bool last = end == g.keys.size();
    if (ok && last) ok = meta_del(d, "kraken_gc");
    if (ok) ok = d.exec("COMMIT");
    if (!ok) {
        warn_throttled("deleting tiles of " + g.id + " failed: " + d.err() + " - tried again");
        d.exec("ROLLBACK");
        d.limit(0);
        return;
    }
    d.limit(0);
    g.pos = end;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (SetP s = find_locked(g.id)) {
            s->tiles = std::max<int64_t>(0, s->tiles - tiles_gone);
            s->last_write_ms = steady_ms();
            s->ckpt_due = true;
        }
    }
    g_dirty.store(true);
    if (last) g.vacuum = true;
}

// --- commands (writer) --------------------------------------------------------------------
struct AddCmd {
    Ack ack;
    std::string id, name, attr, bg;
    bool light = false;
    Area area;
};

std::string create_file(const AddCmd& c, std::string* final_path) {
    const std::string file = c.id + ".mbtiles";
    const std::string path = in_dir(file), tmp = in_dir(".new-" + file);
    std::error_code ec;
    if (fs::exists(path, ec)) return "a file named " + file + " is in the folder already";
    fs::remove(tmp, ec);
    std::string err;
    {
        auto d = open_db(tmp, Mode::Create, &err);
        if (!d) return "can't create the file: " + err;
        d->limit(WRITE_LIMIT_MS);
        bool ok = d->exec("PRAGMA auto_vacuum=INCREMENTAL") && d->exec("PRAGMA journal_mode=DELETE") && d->exec("BEGIN") &&
                  d->exec("CREATE TABLE metadata (name text, value text)") &&
                  d->exec("CREATE UNIQUE INDEX name ON metadata (name)") &&
                  d->exec("CREATE TABLE tiles (zoom_level integer, tile_column integer, tile_row integer, tile_data blob)") &&
                  d->exec("CREATE UNIQUE INDEX tile_index ON tiles (zoom_level, tile_column, tile_row)") &&
                  d->exec("CREATE TABLE kraken_areas (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, z INTEGER, "
                          "zmin INTEGER, x0 INTEGER, y0 INTEGER, x1 INTEGER, y1 INTEGER, created_ms INTEGER)") &&
                  d->exec("CREATE TABLE kraken_none (zoom_level integer, tile_column integer, tile_row integer, "
                          "PRIMARY KEY (zoom_level, tile_column, tile_row)) WITHOUT ROWID") &&
                  meta_put(*d, "name", c.name) && meta_put(*d, "format", "png") && meta_put(*d, "type", "baselayer") &&
                  meta_put(*d, "attribution", c.attr) && meta_put(*d, "kraken_offmap", "1") &&
                  meta_put(*d, "kraken_light", c.light ? "1" : "0") && meta_put(*d, "kraken_bg", c.bg) &&
                  meta_put(*d, "description", "KrakenSDR offline map (saved areas)") &&
                  meta_extent(*d, {c.area.r}) && d->exec("COMMIT");
        if (!ok) {
            err = d->err();
            d.reset();
            fs::remove(tmp, ec);
            return "can't create the file: " + err;
        }
    }
    if (fs_replace(tmp, path) != 0) {
        fs::remove(tmp, ec);
        return "can't create the file: " + std::string(std::strerror(errno));
    }
    fs_fsync_dir(dir_path());
    *final_path = path;
    return "";
}

void cmd_add(AddCmd c) {
    Ack& ack = c.ack;
    ack.set = c.id;
    SetP s;
    std::string why;   // (answered outside g_mu: the state is built under it)
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s = find_locked(c.id);
        if (s && !s->managed) {
            why = s->usable ? s->name + " is an MBTiles file: it can't be changed (read only)"
                            : "a file named " + s->file + " is in the folder and can't be used: delete it first";
        } else if (s) {
            if (s->areas.size() >= static_cast<size_t>(OFFMAP_MAX_AREAS))
                why = "this map holds " + std::to_string(OFFMAP_MAX_AREAS) + " saved areas, the most it keeps: delete one first";
            for (auto& a : s->areas)
                if (why.empty() && same_rect(a.r, c.area.r)) why = "this area is saved already (" + a.name + ")";
        } else if (g_sets.size() >= static_cast<size_t>(OFFMAP_MAX_SETS)) {
            why = "the receiver holds " + std::to_string(OFFMAP_MAX_SETS) + " maps, the most it keeps: delete one first";
        }
    }
    if (!why.empty()) return answer(ack, why);
    const int64_t fr = free_bytes(true);
    if (fr < OFFMAP_FREE_RESERVE)
        return answer(ack, "not enough free space on the receiver's drive (" + fmt_mb(fr) + " free, " +
                               fmt_mb(OFFMAP_FREE_RESERVE) + " are kept free)");
    if (!s) {
        std::string path;
        if (std::string e = create_file(c, &path); !e.empty()) return answer(ack, e);
        auto ns = std::make_shared<Set>();
        std::unique_ptr<Db> w;
        bool gc = false;
        std::string err;
        if (!load_managed(path, ns.get(), &w, &gc, &err)) {
            std::error_code ec;
            fs::remove(path, ec);
            return answer(ack, "can't open the new file: " + err);
        }
        ns->id = c.id;
        ns->file = c.id + ".mbtiles";
        ns->path = path;
        ns->gen = g_gen.fetch_add(1);
        ns->usable = true;
        g_wdb[c.id] = std::move(w);
        std::cout << "Offline maps: new map " << L(c.id) << " (" << L(c.name) << ")" << std::endl;
        std::lock_guard<std::mutex> lk(g_mu);
        g_sets.push_back(ns);
        s = ns;
    }
    auto wit = g_wdb.find(c.id);
    if (wit == g_wdb.end() || !wit->second) return answer(ack, "the map's file is not open");
    Db& d = *wit->second;
    d.limit(WRITE_LIMIT_MS);
    std::vector<Rect> rects;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& a : s->areas) rects.push_back(a.r);
    }
    rects.push_back(c.area.r);
    c.area.created_ms = epoch_ms();
    bool ok = d.exec("BEGIN IMMEDIATE");
    if (ok) {
        Q q(d.prep("INSERT INTO kraken_areas(name, z, zmin, x0, y0, x1, y1, created_ms) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)"));
        ok = (bool)q;
        if (ok) {
            const Rect& r = c.area.r;
            sqlite3_bind_text(q.s, 1, c.area.name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(q.s, 2, r.z); sqlite3_bind_int(q.s, 3, r.zmin);
            sqlite3_bind_int64(q.s, 4, r.x0); sqlite3_bind_int64(q.s, 5, r.y0);
            sqlite3_bind_int64(q.s, 6, r.x1); sqlite3_bind_int64(q.s, 7, r.y1);
            sqlite3_bind_int64(q.s, 8, c.area.created_ms);
            ok = sqlite3_step(q.s) == SQLITE_DONE;
            c.area.id = sqlite3_last_insert_rowid(d.db);
        }
    }
    if (ok) ok = meta_extent(d, rects);
    const int64_t done = ok ? count_done(d, c.area.r) : -1;
    ok = ok && done >= 0 && d.exec("COMMIT");
    if (!ok) {
        const std::string e = d.err();
        d.exec("ROLLBACK");
        d.limit(0);
        return answer(ack, "can't save the area: " + e);
    }
    d.limit(0);
    c.area.done = std::min(done, c.area.total);
    ack.area = c.area.id;
    std::cout << "Offline maps: " << L(c.id) << ": area " << c.area.id << " (" << L(c.area.name) << ", "
              << c.area.total << " tiles, " << c.area.done << " held)" << std::endl;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s->areas.push_back(c.area);
        zooms_locked(*s);
    }
    answer(ack);
}

void delete_set(const SetP& s) {
    g_wdb.erase(s->id);   // (closing the write connection checkpoints and drops the -wal)
    g_gc.erase(std::remove_if(g_gc.begin(), g_gc.end(), [&](const Gc& g) { return g.id == s->id; }), g_gc.end());
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_sets.erase(std::remove(g_sets.begin(), g_sets.end(), s), g_sets.end());
    }
    pool_purge(s->id);
    remove_file_set(s->path);
    fs_fsync_dir(dir_path());
    std::cout << "Offline maps: deleted " << L(s->file) << std::endl;
}

void cmd_del(Ack ack, bool whole) {
    SetP s;
    Area area;
    size_t left = 0;
    std::string why;   // (answered outside g_mu: the state is built under it)
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s = find_locked(ack.set);
        if (!s) why = "no such map: " + ack.set;
        else if (!whole) {
            Area* a = s->managed ? area_locked(*s, ack.area) : nullptr;
            if (!s->managed) why = "a file has no areas of its own: delete the whole file";
            else if (!a) why = "no such area";
            else { area = *a; left = s->areas.size() - 1; }
        }
    }
    if (!why.empty()) return answer(ack, why);
    if (whole || left == 0) {
        delete_set(s);
        return answer(ack);
    }
    auto wit = g_wdb.find(s->id);
    if (wit == g_wdb.end() || !wit->second) return answer(ack, "the map's file is not open");
    Db& d = *wit->second;
    d.limit(WRITE_LIMIT_MS);
    std::vector<Rect> rest;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& a : s->areas) if (a.id != area.id) rest.push_back(a.r);
    }
    std::vector<uint64_t> keys, drop;
    bool ok = d.exec("BEGIN IMMEDIATE") && keys_in(d, area.r, &keys);
    if (ok) {
        Q q(d.prep("DELETE FROM kraken_areas WHERE id=?1"));
        ok = (bool)q;
        if (ok) { sqlite3_bind_int64(q.s, 1, area.id); ok = sqlite3_step(q.s) == SQLITE_DONE; }
    }
    for (uint64_t k : keys) {
        bool cov = false;
        for (const Rect& r : rest) if (contains(r, key_z(k), key_x(k), key_y(k))) { cov = true; break; }
        if (!cov) drop.push_back(k);
    }
    if (ok && !drop.empty()) ok = meta_put(d, "kraken_gc", "1");
    if (ok) ok = meta_extent(d, rest);
    if (ok) ok = d.exec("COMMIT");
    if (!ok) {
        const std::string e = d.err();
        d.exec("ROLLBACK");
        d.limit(0);
        return answer(ack, "can't delete the area: " + e);
    }
    d.limit(0);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s->areas.erase(std::remove_if(s->areas.begin(), s->areas.end(), [&](const Area& a) { return a.id == area.id; }),
                       s->areas.end());
        zooms_locked(*s);
    }
    std::cout << "Offline maps: " << L(s->id) << ": area " << area.id << " deleted (" << drop.size() << " tiles to remove)" << std::endl;
    if (!drop.empty()) g_gc.push_back({s->id, s->gen, std::move(drop), 0, false});
    answer(ack);
}

void cmd_rename(Ack ack, std::string name) {
    SetP s;
    std::string why;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s = find_locked(ack.set);
        if (!s) why = "no such map: " + ack.set;
        else if (!s->managed) why = "a file can't be renamed here";
        else if (!area_locked(*s, ack.area)) why = "no such area";
    }
    if (!why.empty()) return answer(ack, why);
    auto wit = g_wdb.find(s->id);
    if (wit == g_wdb.end() || !wit->second) return answer(ack, "the map's file is not open");
    Db& d = *wit->second;
    d.limit(WRITE_LIMIT_MS);
    bool ok = false;
    {
        Q q(d.prep("UPDATE kraken_areas SET name=?1 WHERE id=?2"));
        if (q) {
            sqlite3_bind_text(q.s, 1, name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(q.s, 2, ack.area);
            ok = sqlite3_step(q.s) == SQLITE_DONE;
        }
    }
    d.limit(0);
    if (!ok) return answer(ack, "can't rename the area: " + d.err());
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (Area* a = area_locked(*s, ack.area)) a->name = name;
    }
    answer(ack);
}

// --- housekeeping (writer, between jobs) ---------------------------------------------------
void housekeeping() {
    const int64_t now = steady_ms();
    // `active` turning on / off
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& s : g_sets)
            for (auto& a : s->areas)
                if ((now - a.act_ms < ACTIVE_MS) != a.shown_active) g_dirty.store(true);
    }
    if (now - g_last_scan > SCAN_EVERY_MS && scan_folder()) g_dirty.store(true);
    if (g_dirty.load() && now - g_last_bcast >= BCAST_MIN_MS) publish(nullptr);
    // an idle store: its WAL into the file (a copy of the file is then nearly current)
    std::vector<std::string> ck;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& s : g_sets)
            if (s->ckpt_due && now - s->last_write_ms > 3000) { s->ckpt_due = false; ck.push_back(s->id); }
    }
    for (auto& id : ck) {
        auto it = g_wdb.find(id);
        if (it == g_wdb.end()) continue;
        it->second->limit(WRITE_LIMIT_MS);
        sqlite3_wal_checkpoint_v2(it->second->db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
        it->second->limit(0);
    }
    if (!g_pending_remove.empty()) {
        std::vector<std::string> again;
        for (auto& p : g_pending_remove) {
            std::error_code ec;
            fs::remove(p, ec);
            if (ec && fs::exists(p, ec)) again.push_back(p);
        }
        g_pending_remove.swap(again);
    }
    pool_trim(60000);
}

void writer_main() {
    scan_folder();
    publish(nullptr);
    int64_t last_hk = 0;
    for (;;) {
        std::vector<Job> batch;
        {
            std::unique_lock<std::mutex> lk(g_qmu);
            if (g_q.empty() && !g_stop)
                g_qcv.wait_for(lk, std::chrono::milliseconds(g_gc.empty() ? 200 : 0), [] { return !g_q.empty() || g_stop; });
            if (g_q.empty() && g_stop) break;
            if (!g_q.empty()) {
                if (g_q.front().post) {
                    while (!g_q.empty() && g_q.front().post && batch.size() < POST_BATCH) {
                        batch.push_back(std::move(g_q.front()));
                        g_q.pop_front();
                        g_posts_queued--;
                    }
                } else {
                    batch.push_back(std::move(g_q.front()));
                    g_q.pop_front();
                }
            }
        }
        if (!batch.empty()) {
            if (batch[0].post) process_posts(batch);
            else batch[0].fn();
        }
        gc_step();
        const int64_t now = steady_ms();
        if (now - last_hk >= 100) { housekeeping(); last_hk = now; }
    }
    if (g_dirty.load()) publish(nullptr);
    // a clean stop: every file back to journal_mode=DELETE (no -wal / -shm needed by a copy)
    for (auto& [id, d] : g_wdb) {
        if (!d || !d->db) continue;
        d->limit(WRITE_LIMIT_MS);
        sqlite3_wal_checkpoint_v2(d->db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
        d->exec("PRAGMA journal_mode=DELETE");
        d->close();
    }
    g_wdb.clear();
}

// --- missing (reader) -----------------------------------------------------------------------
void do_missing(const std::string& set, int64_t area_id, int max, const std::string& who, const Done& done) {
    std::string path;
    uint64_t gen = 0;
    Rect r;
    int64_t total = 0, held = 0;
    int cur_l = -1;
    uint32_t cur_y = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(set);
        if (!s || !s->usable) return done(text(404, "no such map set"));
        if (!s->managed) return done(text(404, "this map set is a file: nothing to save"));
        Area* a = area_locked(*s, area_id);
        if (!a) return done(text(404, "no such area"));
        const int64_t now = steady_ms();
        if (now - a->act_ms < ACTIVE_MS && !a->who.empty() && a->who != who)
            return done(text(409, "another page is saving this area"));
        if (!(now - a->act_ms < ACTIVE_MS)) g_dirty.store(true);
        a->who = who;
        a->act_ms = now;
        r = a->r;
        total = a->total;
        held = a->done;
        cur_l = a->cur_l < 0 ? a->r.zmin : a->cur_l;
        cur_y = a->cur_l < 0 ? level(a->r, a->r.zmin).Y0 : a->cur_y;
        path = s->path;
        gen = s->gen;
    }
    std::string out = "{\"total\":" + std::to_string(total) + ",\"done\":" + std::to_string(held) + ",\"missing\":[";
    if (held >= total) return done(Reply{200, out + "]}", "application/json", false});
    std::string err;
    auto d = pool_get(set, gen, path, &err);
    if (!d) return done(text(503, "the store is busy: try again"));
    d->limit(SCAN_LIMIT_MS);
    int n = 0;
    bool failed = false, complete_prefix = true;
    int new_l = cur_l;
    uint32_t new_y = cur_y;
    std::unordered_set<uint64_t> have;
    for (int l = cur_l; l <= r.z && n < max && !failed; l++) {
        const Lv v = level(r, l);
        const uint32_t ys = l == cur_l ? std::max(cur_y, v.Y0) : v.Y0;
        if (ys > v.Y1) { if (complete_prefix) { new_l = l + 1; new_y = 0; } continue; }
        have.clear();
        uint32_t c[2][2];
        const int nc = col_ranges(v, l, c);
        for (int i = 0; i < nc && !failed; i++) {
            Q q(d->prep(SQL_KEYS));
            if (!q) { failed = true; break; }
            bind5(q.s, l, c[i][0], c[i][1], tms(l, v.Y1), tms(l, ys));
            int rc;
            while ((rc = sqlite3_step(q.s)) == SQLITE_ROW)
                have.insert((uint64_t(sqlite3_column_int64(q.s, 0)) << 32) | uint64_t(tms(l, uint32_t(sqlite3_column_int64(q.s, 1)))));
            if (rc != SQLITE_DONE) failed = true;
        }
        if (failed) break;
        for (uint32_t y = ys; y <= v.Y1 && n < max; y++) {
            bool row_full = true;
            for (int i = 0; i < nc && n < max; i++)
                for (uint64_t x = c[i][0]; x <= c[i][1] && n < max; x++) {
                    if (have.count((x << 32) | y)) continue;
                    row_full = false;
                    out += (n ? ",[" : "[") + std::to_string(l) + "," + std::to_string(x) + "," + std::to_string(y) + "]";
                    n++;
                }
            if (complete_prefix && row_full) { new_l = l; new_y = y + 1; }
            else complete_prefix = false;
        }
        if (complete_prefix) { new_l = l + 1; new_y = 0; }
    }
    d->limit(0);
    pool_put(set, gen, std::move(d));
    if (failed) return done(text(503, "the store is busy: try again"));
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (SetP s = find_locked(set); s && s->gen == gen)
            if (Area* a = area_locked(*s, area_id))
                if (new_l > a->cur_l || (new_l == a->cur_l && new_y > a->cur_y)) { a->cur_l = new_l; a->cur_y = new_y; }
    }
    done(Reply{200, out + "]}", "application/json", false});
}

void do_get(const std::string& set, int z, uint32_t x, uint32_t y, const Done& done) {
    std::string path;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(set);
        if (!s || !s->usable) return done(text(404, "no such map set"));
        path = s->path;
        gen = s->gen;
    }
    std::string err;
    auto d = pool_get(set, gen, path, &err);
    if (!d) return done(text(404, "the map file can't be read"));
    d->limit(READ_LIMIT_MS);
    Reply r = text(404, "no such tile");
    {
        Q q(d->prep("SELECT tile_data FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"));
        if (q) {
            sqlite3_bind_int(q.s, 1, z); sqlite3_bind_int64(q.s, 2, x); sqlite3_bind_int64(q.s, 3, tms(z, y));
            const int rc = sqlite3_step(q.s);
            if (rc == SQLITE_ROW) {
                const void* b = sqlite3_column_blob(q.s, 0);
                const int nb = sqlite3_column_bytes(q.s, 0);
                const std::string_view v(static_cast<const char*>(b ? b : ""), static_cast<size_t>(std::max(nb, 0)));
                if (const char* m = mime_of(sniff(v))) r = Reply{200, std::string(v), m, true};
                else r = text(404, "the stored tile is not an image");
            } else if (rc != SQLITE_DONE) {
                r = text(404, "the tile can't be read");
                warn_throttled("reading a tile of " + set + ": " + d->err());
            }
        }
    }
    d->limit(0);
    pool_put(set, gen, std::move(d));
    done(std::move(r));
}

// --- command parsing (caller's thread: no file access) -----------------------------------------
bool json_int(const Json& j, const char* k, int64_t lo, int64_t hi, int64_t* out) {
    const Json* v = j.get(k);
    if (!v || v->type != Json::NUM || !is_finite_value(v->n) || v->n != std::floor(v->n) || v->n < double(lo) || v->n > double(hi))
        return false;
    *out = static_cast<int64_t>(v->n);
    return true;
}
std::string parse_name(const Json* v, std::string* out) {
    if (!v || v->type != Json::STR) return "a name is needed";
    bool cut = false;
    *out = clean_text(v->s, 60, &cut);
    if (out->empty() || cut) return "a name needs 1 to 60 characters";
    return "";
}

}  // namespace

// ======================= public =========================================================
bool valid_set_id(std::string_view s) {
    if (s.empty() || s.size() > 48) return false;
    for (size_t i = 0; i < s.size(); i++) {
        const char c = s[i];
        const bool an = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!(an || (i > 0 && (c == '.' || c == '_' || c == '-')))) return false;
    }
    return true;
}
bool parse_uint(std::string_view s, uint64_t max, uint64_t* out) {
    if (s.empty() || s.size() > 18) return false;
    if (s.size() > 1 && s[0] == '0') return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + uint64_t(c - '0');
    }
    if (v > max) return false;
    *out = v;
    return true;
}
bool valid_who(std::string_view s) { return valid_req(s); }
bool parse_tile_path(std::string_view rest, std::string* set, int* z, uint32_t* x, uint32_t* y) {
    std::string_view part[4];
    for (int i = 0; i < 4; i++) {
        const size_t e = rest.find('/');
        if (i < 3) {
            if (e == std::string_view::npos) return false;
            part[i] = rest.substr(0, e);
            rest.remove_prefix(e + 1);
        } else {
            if (e != std::string_view::npos) return false;
            part[i] = rest;
        }
    }
    if (!valid_set_id(part[0])) return false;
    uint64_t zz = 0, xx = 0, yy = 0;
    if (!parse_uint(part[1], MAXZ, &zz)) return false;
    const uint64_t n = uint64_t(1) << zz;
    if (!parse_uint(part[2], n - 1, &xx) || !parse_uint(part[3], n - 1, &yy)) return false;
    *set = std::string(part[0]);
    *z = static_cast<int>(zz);
    *x = static_cast<uint32_t>(xx);
    *y = static_cast<uint32_t>(yy);
    return true;
}
const char* status_line(int code) {
    switch (code) {
        case 200: return "200 OK";
        case 204: return "204 No Content";
        case 400: return "400 Bad Request";
        case 401: return "401 Unauthorized";
        case 403: return "403 Forbidden";
        case 404: return "404 Not Found";
        case 409: return "409 Conflict";
        case 411: return "411 Length Required";
        case 413: return "413 Payload Too Large";
        case 415: return "415 Unsupported Media Type";
        case 503: return "503 Service Unavailable";
        case 507: return "507 Insufficient Storage";
        default: return "500 Internal Server Error";
    }
}

void start() {
    if (g_started.load()) return;
    if (!diskutil::mkdirs(dir_path())) {
        std::cerr << "Offline maps: can't create the folder " << dir_path() << " - saved maps are off" << std::endl;
        return;
    }
    // what an interrupted upload / creation left
    std::error_code ec;
    for (fs::directory_iterator it(dir_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string nm = it->path().filename().string();
        if (nm.rfind(".upload-", 0) == 0 || nm.rfind(".new-", 0) == 0) {
            std::error_code e2;
            fs::remove(it->path(), e2);
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_qmu);
        g_stop = false;
    }
    {
        std::lock_guard<std::mutex> lk(g_rmu);
        g_rstop = false;
    }
    g_started.store(true);
    g_writer = std::thread(writer_main);
    for (int i = 0; i < OFFMAP_READERS; i++) g_readers.emplace_back(reader_main);
}

void stop() {
    if (!g_started.load()) return;
    {
        std::lock_guard<std::mutex> lk(g_rmu);
        g_rstop = true;
        g_rcv.notify_all();
    }
    for (auto& t : g_readers) if (t.joinable()) t.join();
    g_readers.clear();
    pool_trim(-1);
    {
        std::lock_guard<std::mutex> lk(g_qmu);
        g_stop = true;
        g_qcv.notify_all();
    }
    if (g_writer.joinable()) g_writer.join();
    g_started.store(false);
    std::cout << "Offline maps: closed" << std::endl;
}

bool is_command(std::string_view m) {
    return m.starts_with("OFFMAP_ADD:") || m.starts_with("OFFMAP_DEL:") || m.starts_with("OFFMAP_RENAME:") || m == "GET_OFFMAP";
}

std::string handle_command(std::string_view m, bool from_page) {
    if (m == "GET_OFFMAP") {
        writer_post([] { scan_folder(); publish(nullptr); });
        return "";
    }
    const size_t colon = m.find(':');
    const std::string verb(m.substr(0, colon));
    Json j;
    const bool parsed = geo::json_parse(std::string(m.substr(colon + 1)), &j) && j.type == Json::OBJ;
    Ack ack;
    if (parsed && valid_req(j.str("req"))) ack.req = j.str("req");
    auto refuse = [&](const std::string& why) {
        std::cout << "Offline maps: refused " << verb << " - " << why << std::endl;
        Ack a = ack;
        a.ok = false;
        a.error = why;
        writer_post([a] { publish(&a); });
        return why;
    };
    if (!from_page) return refuse("only the page's Offline maps panel can change saved maps");
    if (!parsed || ack.req.empty()) return refuse("bad request");
    if (verb == "OFFMAP_ADD") {
        const Json* js = j.get("set");
        const Json* ja = j.get("area");
        if (!js || js->type != Json::OBJ || !ja || ja->type != Json::OBJ) return refuse("bad request");
        AddCmd c;
        c.ack = ack;
        c.id = js->str("id");
        if (!valid_set_id(c.id)) return refuse("the map's id is not valid");
        c.ack.set = c.id;
        ack.set = c.id;
        if (std::string e = parse_name(js->get("name"), &c.name); !e.empty()) return refuse("the map: " + e);
        if (const Json* a = js->get("attr"); a && a->type != Json::STR) return refuse("bad attribution");
        c.attr = clean_text(js->str("attr"), 200);
        int64_t mx = 0;
        if (js->get("max") && !json_int(*js, "max", 0, MAXZ, &mx)) return refuse("bad deepest zoom");
        if (const Json* l = js->get("light")) {
            if (l->type != Json::BOOL) return refuse("bad light flag");
            c.light = l->b;
        }
        c.bg = js->str("bg");
        if (const Json* b = js->get("bg"); (b && b->type != Json::STR) || !valid_bg(c.bg)) return refuse("bad background colour");
        if (std::string e = parse_name(ja->get("name"), &c.area.name); !e.empty()) return refuse("the area: " + e);
        int64_t v[6];
        const char* keys[6] = {"z", "zmin", "x0", "y0", "x1", "y1"};
        for (int i = 0; i < 6; i++)
            if (!json_int(*ja, keys[i], 0, 0xFFFFFFF, &v[i])) return refuse("the area is not a valid tile rectangle");
        c.area.r = Rect{int(std::min<int64_t>(v[0], 99)), int(std::min<int64_t>(v[1], 99)), uint32_t(v[2]), uint32_t(v[3]),
                        uint32_t(v[4]), uint32_t(v[5])};
        if (v[0] > MAXZ || !rect_valid(c.area.r)) return refuse("the area is not a valid tile rectangle");
        c.area.total = total_of(c.area.r);
        if (c.area.total > OFFMAP_MAX_AREA_TILES)
            return refuse("the area has " + thousands(c.area.total) + " tiles; the limit is " + thousands(OFFMAP_MAX_AREA_TILES) +
                          " - choose less detail or a smaller view");
        if (!writer_post([c = std::move(c)]() mutable { cmd_add(std::move(c)); })) return "offline maps are not running";
        return "";
    }
    if (verb == "OFFMAP_DEL" || verb == "OFFMAP_RENAME") {
        ack.set = j.str("set");
        const bool alias = valid_alias_id(ack.set);
        if (!valid_set_id(ack.set) && !(alias && verb == "OFFMAP_DEL")) return refuse("no such map");
        const bool has_area = j.get("area") != nullptr;
        if (has_area && !json_int(j, "area", 1, INT64_C(1) << 53, &ack.area)) return refuse("bad area id");
        if (verb == "OFFMAP_DEL") {
            if (alias && has_area) return refuse("bad area id");
            if (!writer_post([ack, has_area] { cmd_del(ack, !has_area); })) return "offline maps are not running";
            return "";
        }
        if (!has_area) return refuse("which area?");
        std::string name;
        if (std::string e = parse_name(j.get("name"), &name); !e.empty()) return refuse(e);
        if (!writer_post([ack, name] { cmd_rename(ack, name); })) return "offline maps are not running";
        return "";
    }
    return refuse("unknown command");
}

std::string state_message() {
    std::lock_guard<std::mutex> lk(g_cache_mu);
    return g_cached;
}

void get_tile(const std::string& set, int z, uint32_t x, uint32_t y, Done done) {
    auto d = std::make_shared<Done>(std::move(done));
    if (!reader_post([set, z, x, y, d] { do_get(set, z, x, y, *d); })) (*d)(text(503, "busy: try again"));
}

void post_tile(const std::string& set, int z, uint32_t x, uint32_t y, int64_t area, bool none, std::string body, Done done) {
    Job j;
    j.post = true;
    j.p.set = set;
    j.p.z = z;
    j.p.x = x;
    j.p.y = y;
    j.p.area = area;
    j.p.none = none;
    j.p.fmt = none ? nullptr : sniff(body);
    j.p.body = std::move(body);
    if (!none && !j.p.fmt) return done(text(415, "not a PNG, JPEG or WebP image"));
    j.p.done = std::move(done);
    {
        std::lock_guard<std::mutex> lk(g_qmu);
        if (!g_stop && g_started.load() && g_posts_queued < MAX_POSTS_QUEUED) {
            g_posts_queued++;
            g_q.push_back(std::move(j));
            g_qcv.notify_all();
            return;
        }
    }
    j.p.done(text(503, "busy: try again"));
}

void get_missing(const std::string& set, int64_t area, int max, const std::string& who, Done done) {
    auto d = std::make_shared<Done>(std::move(done));
    if (!reader_post([set, area, max, who, d] { do_missing(set, area, max, who, *d); })) (*d)(text(503, "busy: try again"));
}

// --- upload ---------------------------------------------------------------------------------
struct Upload {
    std::string name, id, part, final_path;
    uint64_t length = 0, got = 0;
    FILE* f = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> q;
    uint64_t queued = 0;
    bool finish = false, abort = false, failed = false;
    std::function<void()> on_drain;
    Done done;
    std::thread th;
};

namespace {
std::atomic<int> g_up_serial{0};

// the writer: check the finished file, move it into place
void upload_place(const std::string& part, const std::string& final_path, const std::string& id, const std::string& name,
                  const Done& done) {
    std::error_code ec;
    Set probe;
    read_file_set(part, &probe);
    if (!probe.usable) {
        fs::remove(part, ec);
        std::cout << "Offline maps: upload " << L(name) << " refused - " << L(probe.why) << std::endl;
        return done(text(415, probe.why));
    }
    bool taken = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        taken = find_locked(id) != nullptr || g_sets.size() >= static_cast<size_t>(OFFMAP_MAX_SETS);
    }
    if (taken || fs::exists(final_path, ec)) {
        fs::remove(part, ec);
        return done(text(409, taken ? "a map with this name exists (or the receiver holds the most maps it keeps)"
                                    : "a file of that name exists"));
    }
    if (fs_replace(part, final_path) != 0) {
        const std::string e = std::strerror(errno);
        fs::remove(part, ec);
        return done(text(500, "can't move the file into place: " + e));
    }
    fs_fsync_dir(dir_path());
    scan_folder();
    publish(nullptr);
    std::cout << "Offline maps: uploaded " << L(name) << std::endl;
    done(text(200, id));
}

void upload_main(Upload* u) {
    uint64_t written = 0;
    for (;;) {
        std::string chunk;
        std::function<void()> drain;
        bool fin = false, ab = false;
        {
            std::unique_lock<std::mutex> lk(u->mu);
            u->cv.wait(lk, [&] { return !u->q.empty() || u->finish || u->abort; });
            ab = u->abort;
            if (!ab && !u->q.empty()) { chunk = std::move(u->q.front()); u->q.pop_front(); }
            else if (!ab) fin = u->finish;
        }
        if (ab) break;
        if (!chunk.empty()) {
            if (!u->failed && std::fwrite(chunk.data(), 1, chunk.size(), u->f) != chunk.size()) u->failed = true;
            written += chunk.size();
            std::lock_guard<std::mutex> lk(u->mu);
            u->queued -= std::min<uint64_t>(u->queued, chunk.size());
            if (u->on_drain && u->queued < UP_LOW) { drain = std::move(u->on_drain); u->on_drain = nullptr; }
        }
        if (drain) drain();
        if (fin) break;
    }
    bool aborted;
    {
        std::lock_guard<std::mutex> lk(u->mu);
        aborted = u->abort;
    }
    std::string fail;
    if (u->f) {
        if (!aborted && !u->failed && (std::fflush(u->f) != 0 || fdatasync(fileno(u->f)) != 0)) u->failed = true;
        std::fclose(u->f);
        u->f = nullptr;
    }
    if (!aborted && u->failed) fail = "writing the file failed";
    if (!aborted && fail.empty() && written != u->length)
        fail = "the upload ended after " + std::to_string(written) + " of " + std::to_string(u->length) + " bytes";
    Done done = std::move(u->done);
    const std::string part = u->part, final_path = u->final_path, id = u->id, name = u->name;
    std::thread self = std::move(u->th);
    self.detach();
    delete u;
    std::error_code ec;
    if (aborted || !fail.empty()) {
        fs::remove(part, ec);
        if (aborted) std::cout << "Offline maps: upload " << L(name) << " aborted" << std::endl;
        if (!aborted && done) done(text(400, fail));
        return;
    }
    auto dp = std::make_shared<Done>(std::move(done));
    if (!writer_post([part, final_path, id, name, dp] { upload_place(part, final_path, id, name, *dp); })) {
        fs::remove(part, ec);
        if (*dp) (*dp)(text(503, "offline maps are not running"));
    }
}
}  // namespace

Upload* upload_begin(std::string_view name, bool has_length, uint64_t length, Reply* refusal) {
    auto refuse = [&](int code, std::string why) { *refusal = text(code, std::move(why)); return nullptr; };
    if (!g_started.load()) return refuse(503, "offline maps are not running");
    // <name>.mbtiles: letters, digits, space . _ ( ) -, starting with a letter or digit
    if (name.size() < 9 || name.size() > 108 || !ends_with_ci(name, ".mbtiles")) return refuse(400, "the name must end in .mbtiles");
    const std::string_view stem = name.substr(0, name.size() - 8);
    if (!std::isalnum(static_cast<unsigned char>(stem[0]))) return refuse(400, "the name must start with a letter or a digit");
    for (char c : stem)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '.' || c == '_' || c == '-' || c == '(' || c == ')'))
            return refuse(400, "the name may hold letters, digits, space . _ ( ) - only");
    if (!fs_portable_name(name)) return refuse(400, "not a valid file name");
    const std::string id = id_from_stem(stem);
    if (id.empty()) return refuse(400, "not a valid name");
    if (!has_length || length == 0) return refuse(411, "the upload needs a length");
    const std::string final_path = in_dir(std::string(name));
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (find_locked(id)) return refuse(409, "a map with this name exists");
        for (auto& s : g_sets) if (lower_ascii(s->file) == lower_ascii(std::string(name))) return refuse(409, "a file of that name exists");
    }
    std::error_code ec;
    if (fs::exists(final_path, ec)) return refuse(409, "a file of that name exists");
    uint64_t fr = 0, tot = 0;
    diskutil::disk_space(dir_path(), &fr, &tot);
    if (length + static_cast<uint64_t>(OFFMAP_FREE_RESERVE) > fr)
        return refuse(507, "not enough free space (" + fmt_mb(static_cast<int64_t>(fr)) + " free, keeping " +
                               fmt_mb(OFFMAP_FREE_RESERVE) + ")");
    auto* u = new Upload;
    u->name = std::string(name);
    u->id = id;
    u->final_path = final_path;
    u->part = in_dir(".upload-" + std::to_string(epoch_ms()) + "-" + std::to_string(++g_up_serial) + ".part");
    u->length = length;
    u->f = std::fopen(u->part.c_str(), "wbx");
    if (!u->f) {
        const std::string e = std::strerror(errno);
        delete u;
        return refuse(500, "can't create the file: " + e);
    }
    u->th = std::thread(upload_main, u);
    std::cout << "Offline maps: receiving " << L(name) << " (" << length / 1000000 << " MB)" << std::endl;
    return u;
}

bool upload_data(Upload* u, std::string_view chunk, bool* pause) {
    std::lock_guard<std::mutex> lk(u->mu);
    u->got += chunk.size();
    if (u->got > u->length) return false;
    if (!chunk.empty()) {
        u->q.emplace_back(chunk);
        u->queued += chunk.size();
        u->cv.notify_all();
    }
    *pause = u->queued >= UP_HIGH;
    return true;
}
void upload_on_drain(Upload* u, std::function<void()> f) {
    bool now = false;
    {
        std::lock_guard<std::mutex> lk(u->mu);
        if (u->queued < UP_LOW) now = true;
        else u->on_drain = std::move(f);
    }
    if (now && f) f();
}
void upload_finish(Upload* u, Done done) {
    std::lock_guard<std::mutex> lk(u->mu);
    u->done = std::move(done);
    u->finish = true;
    u->cv.notify_all();
}
void upload_abort(Upload* u) {
    std::lock_guard<std::mutex> lk(u->mu);
    u->abort = true;
    u->on_drain = nullptr;
    u->cv.notify_all();
}

}  // namespace offmap
