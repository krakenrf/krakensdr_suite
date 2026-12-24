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
#include <fstream>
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
constexpr uint64_t MAX_POST_BYTES_QUEUED = 64u << 20;   // ... or past this many tile bytes
constexpr size_t MAX_JOBS_QUEUED = 256;       // other writer jobs (commands): past this refused
constexpr int MAX_UPLOADS = 2;                // uploads at a time (a third: 503)
constexpr int64_t CLASSIFY_MS = 5000;         // one file's first look, all its queries together
constexpr size_t MAX_READS_QUEUED = 1024;     // reader queue past this: 503
constexpr size_t POST_BATCH = 256;            // posts in one transaction at most
constexpr size_t GC_CHUNK = 2000;             // keys deleted per transaction (a slice)
constexpr int64_t GC_SLICE_MS = 20;           // a deletion slice's reading, at most (then it commits)
constexpr int64_t COUNT_SLICE_MS = 20;        // a counting slice (section 10), at most about
constexpr int64_t COUNT_COLS = 64;            // columns of an area's rectangle per count statement
constexpr int64_t COUNT_STEP = 20000;         // tiles-table keys per count statement
constexpr int SLICE_TRIES = 5;                // failed count / deletion slices of one set before it is set aside
constexpr int64_t SLICE_BACKOFF_MS = 500;     // the wait after a failed slice, doubled with each further one
// The state message's worst case (section 2): OFFMAP_MAX_SETS managed sets of
// OFFMAP_MAX_AREAS areas, every text at its cap (a set's name / attr 200 characters,
// an area's name 60, src 100, date 10) in 4-byte UTF-8, every number at its widest
// (a 48-character id, int64 ids / times / counts): 216 bytes of an area's JSON
// besides its texts, 345 of a set's, 1 kB for the rest (seq, limits, an ack). It must
// stay under the WebSocket's 2 MiB send limit (maxBackpressure: past it uWS closes
// the socket) - 1,900,352 bytes now.
constexpr int64_t STATE_MAX_BYTES =
    1024 + int64_t(OFFMAP_MAX_SETS) * (345 + 1 + 4 * (200 + 200) + int64_t(OFFMAP_MAX_AREAS) * (216 + 1 + 4 * (60 + 100 + 10)));
static_assert(STATE_MAX_BYTES < 2 * 1024 * 1024, "the offline-maps state could pass the WebSocket's 2 MiB send limit");
constexpr int64_t SCAN_EVERY_MS = 10000;      // the folder looked at again
constexpr int64_t READ_LIMIT_MS = 2000;       // one tile / metadata query on a file
constexpr int64_t SCAN_LIMIT_MS = 10000;      // a missing scan, a count
constexpr int64_t WRITE_LIMIT_MS = 30000;     // a writer statement
constexpr int SQL_MAX_LENGTH = 4 * 1024 * 1024;   // a value's bytes (a blob past it fails: TOOBIG)
constexpr size_t POOL_PER_SET = 3, POOL_TOTAL = 48;
constexpr uint64_t UP_HIGH = 16u << 20, UP_LOW = 4u << 20;
constexpr int MAX_BATCHES = 3;                // batch bodies in flight (received, queued, being stored): 48 MiB at most
constexpr size_t JSON_META_MAX = 64 * 1024;   // the `json` metadata row an OFFMAP_ADD may carry
constexpr int64_t JSON_READ_MAX = 1024 * 1024;   // ... and how much of a file set's `json` row is read
constexpr int64_t VENDOR_MAX_BYTES = 8 * 1024 * 1024;   // a /vendor/ file
constexpr const char* VENDOR_DIR = "web_vendor";
constexpr const char* OSM_CREDIT = "\xC2\xA9 OpenStreetMap contributors";
constexpr const char* OSM_CREDIT_FILE = "\xC2\xA9 OpenStreetMap contributors (ODbL, https://www.openstreetmap.org/copyright)";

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
// a position in the tiles table's key order (zoom, column, TMS row)
struct TileCur { int64_t z = -1, x = 0, row = 0; };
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

// --- areas made of cells (section 9.3: integers only) ------------------------------
// A cells area is kept as a Cover, made once (ADD, the file's load) and shared
// read-only: the levels' tiles as disjoint rectangles (a cell's subtree at a
// level >= its own is one rectangle; its ancestors are single tiles, shared
// ones once - the subtrees of cells that do not nest are disjoint, and an
// ancestor of one cell can't lie in another's subtree, that would nest them),
// and two hash sets for the per-tile test.
struct Cell { int c; uint32_t x, y; };
struct RectL { uint32_t x0, x1, y0, y1; };   // inclusive, at one level
struct Cover {
    int z = 0, zmin = 0;
    std::vector<Cell> cells;                  // sorted (c, y, x)
    std::vector<std::vector<RectL>> lv;       // [L - zmin]: the level's tiles as disjoint rectangles
    std::unordered_set<uint64_t> cellk;       // the cells
    std::unordered_set<uint64_t> anck;        // every cell and its ancestors down to zmin
    uint32_t cell_levels = 0;                 // bit c: a cell at level c
    int64_t total = 0;
    Rect bbox;                                // x0..y1 at z: the smallest ranges holding every cell, not wrapping
};
using CoverP = std::shared_ptr<const Cover>;

bool cell_less(const Cell& a, const Cell& b) {
    if (a.c != b.c) return a.c < b.c;
    if (a.y != b.y) return a.y < b.y;
    return a.x < b.x;
}
// the contract's checks on a cell list ("" = valid), then the Cover
std::string make_cover(int z, int zmin, std::vector<Cell> cells, CoverP* out) {
    if (zmin < 0 || zmin > z || z > MAXZ) return "bad zoom levels";
    if (cells.empty()) return "no cell";
    if (cells.size() > static_cast<size_t>(OFFMAP_MAX_CELLS)) return "more than " + std::to_string(OFFMAP_MAX_CELLS) + " cells";
    auto v = std::make_shared<Cover>();
    v->z = z;
    v->zmin = zmin;
    for (size_t i = 0; i < cells.size(); i++) {
        const Cell& c = cells[i];
        if (c.c < zmin || c.c > z) return "cell " + std::to_string(i + 1) + " is outside the zoom levels";
        const uint64_t n = uint64_t(1) << c.c;
        if (c.x >= n || c.y >= n) return "cell " + std::to_string(i + 1) + " is outside its level";
        if (i && !cell_less(cells[i - 1], c)) return "the cells are not sorted (cell " + std::to_string(i + 1) + ")";
        v->cellk.insert(key_of(c.c, c.x, c.y));
        v->cell_levels |= uint32_t(1) << c.c;
    }
    for (size_t i = 0; i < cells.size(); i++) {
        const Cell& c = cells[i];
        for (int up = 1; up <= c.c; up++)
            if (v->cellk.count(key_of(c.c - up, c.x >> up, c.y >> up)))
                return "cell " + std::to_string(i + 1) + " lies inside another cell";
    }
    v->lv.resize(static_cast<size_t>(z - zmin + 1));
    std::unordered_set<uint64_t> anc;
    for (int L = zmin; L <= z; L++) {
        auto& rs = v->lv[static_cast<size_t>(L - zmin)];
        anc.clear();
        for (const Cell& c : cells) {
            if (c.c <= L) {
                const int k = L - c.c;
                rs.push_back({c.x << k, ((c.x + 1) << k) - 1, c.y << k, ((c.y + 1) << k) - 1});
                v->total += int64_t(1) << (2 * k);
            } else {
                const int k = c.c - L;
                const uint64_t key = key_of(L, c.x >> k, c.y >> k);
                if (anc.insert(key).second) {
                    rs.push_back({c.x >> k, c.x >> k, c.y >> k, c.y >> k});
                    v->total++;
                }
            }
        }
        for (uint64_t k : anc) v->anck.insert(k);
    }
    for (const Cell& c : cells) v->anck.insert(key_of(c.c, c.x, c.y));
    uint32_t x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0;
    for (const Cell& c : cells) {
        const int k = z - c.c;
        x0 = std::min(x0, c.x << k);
        y0 = std::min(y0, c.y << k);
        x1 = std::max(x1, ((c.x + 1) << k) - 1);
        y1 = std::max(y1, ((c.y + 1) << k) - 1);
    }
    v->bbox = Rect{z, zmin, x0, y0, x1, y1};
    v->cells = std::move(cells);
    *out = v;
    return "";
}
bool cover_contains(const Cover& v, int L, uint32_t x, uint32_t y) {
    if (L < v.zmin || L > v.z) return false;
    if (v.anck.count(key_of(L, x, y))) return true;   // a cell or an ancestor of one
    for (int c = v.zmin; c < L; c++)                  // under a cell
        if (((v.cell_levels >> c) & 1) && v.cellk.count(key_of(c, x >> (L - c), y >> (L - c)))) return true;
    return false;
}
// "[[c,x,y],...]" - how kraken_areas.cells holds them
std::string cells_text(const std::vector<Cell>& cs) {
    std::string o = "[";
    for (size_t i = 0; i < cs.size(); i++)
        o += (i ? ",[" : "[") + std::to_string(cs[i].c) + "," + std::to_string(cs[i].x) + "," + std::to_string(cs[i].y) + "]";
    return o + "]";
}
bool parse_cells_text(std::string_view s, std::vector<Cell>* out) {
    out->clear();
    size_t p = 0;
    auto num = [&](uint32_t* v) {
        size_t q = p;
        uint64_t n = 0;
        while (q < s.size() && s[q] >= '0' && s[q] <= '9' && q - p < 9) n = n * 10 + uint64_t(s[q++] - '0');
        if (q == p || (q < s.size() && s[q] >= '0' && s[q] <= '9')) return false;
        *v = static_cast<uint32_t>(n);
        p = q;
        return true;
    };
    auto ch = [&](char c) { if (p < s.size() && s[p] == c) { p++; return true; } return false; };
    if (!ch('[')) return false;
    if (ch(']')) return p == s.size();
    for (;;) {
        uint32_t c = 0, x = 0, y = 0;
        if (!ch('[') || !num(&c) || !ch(',') || !num(&x) || !ch(',') || !num(&y) || !ch(']') || c > MAXZ) return false;
        if (out->size() >= static_cast<size_t>(OFFMAP_MAX_CELLS)) return false;
        out->push_back({int(c), x, y});
        if (ch(']')) return p == s.size();
        if (!ch(',')) return false;
    }
}

// an area's shape: a rectangle (cov null) or cells
struct Shape { Rect r; CoverP cov; };
bool covers(const Shape& s, int L, uint32_t x, uint32_t y) {
    return s.cov ? cover_contains(*s.cov, L, x, y) : contains(s.r, L, x, y);
}
// the level's tiles as disjoint rectangles
void level_rects(const Shape& s, int L, std::vector<RectL>* out) {
    out->clear();
    if (L < s.r.zmin || L > s.r.z) return;
    if (s.cov) { *out = s.cov->lv[static_cast<size_t>(L - s.r.zmin)]; return; }
    const Lv v = level(s.r, L);
    uint32_t c[2][2];
    const int nc = col_ranges(v, L, c);
    for (int i = 0; i < nc; i++) out->push_back({c[i][0], c[i][1], v.Y0, v.Y1});
}
bool same_shape(const Shape& a, const Shape& b) {
    if (!a.cov != !b.cov) return false;
    if (!a.cov) return same_rect(a.r, b.r);
    if (a.r.z != b.r.z || a.r.zmin != b.r.zmin || a.cov->cells.size() != b.cov->cells.size()) return false;
    for (size_t i = 0; i < a.cov->cells.size(); i++) {
        const Cell &p = a.cov->cells[i], &q = b.cov->cells[i];
        if (p.c != q.c || p.x != q.x || p.y != q.y) return false;
    }
    return true;
}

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
// control characters (C0, DEL, C1, the Unicode direction controls) and invalid UTF-8 removed, trimmed, at most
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
        if (n == 3 && c == 0xE2) {
            // the direction controls U+202A - U+202E (E2 80 AA-AE) and U+2066 - U+2069 (E2 81 A6-A9)
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]), c2 = static_cast<unsigned char>(s[i + 2]);
            if ((c1 == 0x80 && c2 >= 0xAA && c2 <= 0xAE) || (c1 == 0x81 && c2 >= 0xA6 && c2 <= 0xA9)) { i += n; continue; }
        }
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
    // a gzip stream (deflate): a vector tile as MBTiles keeps it (section 9.2; never inflated here)
    if (b.size() >= 3 && static_cast<unsigned char>(b[0]) == 0x1F && static_cast<unsigned char>(b[1]) == 0x8B &&
        static_cast<unsigned char>(b[2]) == 0x08) return "gz";
    return nullptr;
}
bool is_gzip(std::string_view b) {
    return b.size() >= 2 && static_cast<unsigned char>(b[0]) == 0x1F && static_cast<unsigned char>(b[1]) == 0x8B;
}

// A JSON text read without building a tree (a file's `json` row is somebody
// else's: no recursion, depth at most 64, every byte looked at once). true =
// valid JSON whose top is an object; *ids = the "id" strings of the objects in
// its top-level "vector_layers" array (at most 256 of 64 bytes).
bool json_layer_ids(std::string_view t, std::vector<std::string>* ids) {
    ids->clear();
    struct Fr { bool obj; int kind; };   // kind: 0 other, 1 the vector_layers array, 2 a layer object
    std::vector<Fr> st;
    size_t p = 0;
    auto ws = [&] { while (p < t.size() && (t[p] == ' ' || t[p] == '\t' || t[p] == '\n' || t[p] == '\r')) p++; };
    // a string at p (p at its '"'); *val gets it decoded when wanted (\uXXXX as UTF-8, a surrogate as U+FFFD:
    // ids are only compared with plain ASCII names)
    auto str = [&](std::string* val) {
        p++;
        while (p < t.size()) {
            const unsigned char c = static_cast<unsigned char>(t[p]);
            if (c == '"') { p++; return true; }
            if (c < 0x20) return false;
            if (c == '\\') {
                if (p + 1 >= t.size()) return false;
                const char e = t[p + 1];
                if (e == 'u') {
                    if (p + 5 >= t.size()) return false;
                    for (size_t k = 2; k < 6; k++) if (!std::isxdigit(static_cast<unsigned char>(t[p + k]))) return false;
                    if (val) {
                        unsigned u = static_cast<unsigned>(std::stoul(std::string(t.substr(p + 2, 4)), nullptr, 16));
                        if (u >= 0xD800 && u <= 0xDFFF) u = 0xFFFD;
                        if (u < 0x80) val->push_back(static_cast<char>(u));
                        else if (u < 0x800) { val->push_back(static_cast<char>(0xC0 | (u >> 6))); val->push_back(static_cast<char>(0x80 | (u & 0x3F))); }
                        else {
                            val->push_back(static_cast<char>(0xE0 | (u >> 12)));
                            val->push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
                            val->push_back(static_cast<char>(0x80 | (u & 0x3F)));
                        }
                    }
                    p += 6;
                    continue;
                }
                if (!std::strchr("\"\\/bfnrt", e)) return false;
                if (val) val->push_back(e == 'b' ? '\b' : e == 'f' ? '\f' : e == 'n' ? '\n' : e == 'r' ? '\r' : e == 't' ? '\t' : e);
                p += 2;
                continue;
            }
            if (val) val->push_back(static_cast<char>(c));
            p++;
        }
        return false;
    };
    auto scalar = [&] {
        if (t.substr(p, 4) == "true" || t.substr(p, 4) == "null") { p += 4; return true; }
        if (t.substr(p, 5) == "false") { p += 5; return true; }
        const size_t s0 = p;
        if (p < t.size() && t[p] == '-') p++;
        if (p >= t.size() || !std::isdigit(static_cast<unsigned char>(t[p]))) return false;
        if (t[p] == '0') p++;
        else while (p < t.size() && std::isdigit(static_cast<unsigned char>(t[p]))) p++;
        if (p < t.size() && t[p] == '.') {
            p++;
            if (p >= t.size() || !std::isdigit(static_cast<unsigned char>(t[p]))) return false;
            while (p < t.size() && std::isdigit(static_cast<unsigned char>(t[p]))) p++;
        }
        if (p < t.size() && (t[p] == 'e' || t[p] == 'E')) {
            p++;
            if (p < t.size() && (t[p] == '+' || t[p] == '-')) p++;
            if (p >= t.size() || !std::isdigit(static_cast<unsigned char>(t[p]))) return false;
            while (p < t.size() && std::isdigit(static_cast<unsigned char>(t[p]))) p++;
        }
        return p > s0;
    };
    ws();
    if (p >= t.size() || t[p] != '{') return false;
    // a value starts at p; key = the member name it belongs to (objects), "" else
    std::string key;
    bool expect_value = true;
    for (;;) {
        ws();
        if (p >= t.size()) return false;
        if (expect_value) {
            const char c = t[p];
            if (c == '{' || c == '[') {
                if (st.size() >= 64) return false;
                int kind = 0;
                if (c == '[' && st.size() == 1 && key == "vector_layers") kind = 1;
                if (c == '{' && !st.empty() && st.back().kind == 1) kind = 2;
                st.push_back({c == '{', kind});
                p++;
                ws();
                if (p < t.size() && t[p] == (c == '{' ? '}' : ']')) { p++; st.pop_back(); expect_value = false; if (st.empty()) break; continue; }
                if (c == '{') {
                    if (p >= t.size() || t[p] != '"') return false;
                    key.clear();
                    if (!str(&key)) return false;
                    ws();
                    if (p >= t.size() || t[p] != ':') return false;
                    p++;
                    if (key.size() > 64) key = "#";
                } else key.clear();
                continue;
            }
            if (c == '"') {
                std::string v;
                const bool want = !st.empty() && st.back().kind == 2 && key == "id";
                if (!str(want ? &v : nullptr)) return false;
                if (want && ids->size() < 256 && v.size() <= 64) ids->push_back(v);
            } else if (!scalar()) return false;
            expect_value = false;
            continue;
        }
        // after a value: ',' or the end of the container
        if (st.empty()) return false;
        const char c = t[p];
        if (c == ',') {
            p++;
            ws();
            if (st.back().obj) {
                if (p >= t.size() || t[p] != '"') return false;
                key.clear();
                if (!str(&key)) return false;
                ws();
                if (p >= t.size() || t[p] != ':') return false;
                p++;
                if (key.size() > 64) key = "#";
            } else key.clear();
            expect_value = true;
            continue;
        }
        if (c == (st.back().obj ? '}' : ']')) {
            p++;
            st.pop_back();
            if (st.empty()) break;
            key.clear();
            continue;
        }
        return false;
    }
    ws();
    return p == t.size();
}
// the schema a vector file's layer list names ("" = none this page can draw)
std::string schema_of(const std::vector<std::string>& ids) {
    bool s = false, o = false, pl = false;
    for (auto& i : ids) { s = s || i == "streets"; o = o || i == "ocean"; pl = pl || i == "place_labels"; }
    return s && o && pl ? "shortbread" : "";
}
bool valid_schema(std::string_view s) {
    if (s.empty() || s.size() > 32) return false;
    for (char c : s) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    return true;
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
    int64_t cap = 0;        // steady ms: no deadline past this (a total budget), 0 = none
    int64_t dv = -1;        // PRAGMA data_version after the open (a managed file's write connection)
    bool reader = false;    // opened read-only (read_auth checks its statements)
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
    void limit(int64_t ms) {
        deadline = ms > 0 ? steady_ms() + ms : 0;
        if (cap && (!deadline || deadline > cap)) deadline = cap;
    }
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
        sqlite3_db_config(db, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, &r);   // a reader never writes the file
        d->exec("PRAGMA query_only=1");
        d->exec("PRAGMA cache_size=-2048");
        d->exec("PRAGMA cell_size_check=1");
        sqlite3_set_authorizer(db, read_auth, nullptr);
        d->reader = true;
    } else {
        d->exec("PRAGMA cache_size=-8192");
    }
    return d;
}

// name is a real table (type "table": not a view, not a virtual table) or, with
// type nullptr, a real table or a view
bool table_is(Db& d, const char* name, const char* type) {
    d.limit(READ_LIMIT_MS);
    Q q(d.prep("SELECT type, upper(substr(ltrim(sql), 1, 14)) FROM sqlite_master WHERE name=?1 LIMIT 1"));
    if (!q) return false;
    sqlite3_bind_text(q.s, 1, name, -1, SQLITE_STATIC);
    if (sqlite3_step(q.s) != SQLITE_ROW) return false;
    const unsigned char* t = sqlite3_column_text(q.s, 0);
    const unsigned char* sql = sqlite3_column_text(q.s, 1);
    if (!t) return false;
    const bool table = !std::strcmp((const char*)t, "table") && !(sql && !std::strncmp((const char*)sql, "CREATE VIRTUAL", 14));
    const bool view = !std::strcmp((const char*)t, "view");
    return type == nullptr ? (table || view) : (!std::strcmp(type, "table") ? table : view);
}

// --- the model -----------------------------------------------------------------------
struct Area {
    int64_t id = 0;
    std::string name;
    Rect r;                      // a cells area: its z, zmin and box (x0..y1)
    CoverP cov;                  // a cells area's cells (null: a rectangle area)
    std::string src, date;       // the source file and its data date (section 9.4), "" = not given
    Shape shape() const { return Shape{r, cov}; }
    bool covers(int L, uint32_t x, uint32_t y) const { return cov ? cover_contains(*cov, L, x, y) : contains(r, L, x, y); }
    int64_t created_ms = 0, total = 0, done = 0;
    int64_t act_ms = -1000000;   // steady ms of the last missing request / stored tile
    std::string who;
    bool shown_active = false;   // as in the last broadcast
    int cur_l = -1;              // missing scan: every tile before (cur_l, cur_y) is held
    uint32_t cur_y = 0;
    // `done` while it is being counted (a set opened without trusted counts, section 10):
    // levels below count_l are counted, at count_l the rectangles below count_ri, and
    // of rectangle count_ri the columns below count_x; count_l > r.z = counted
    int count_l = MAXZ + 1;
    size_t count_ri = 0;
    uint32_t count_x = 0;
    bool counted() const { return count_l > r.z; }
};
struct Set {
    std::string id, file, path;
    bool managed = false, usable = true;
    std::string why;
    std::string name, attr, fmt = "png", bg;
    std::string schema;               // a vector (pbf) set's: "shortbread"; "" else
    int minz = 0, maxz = 0;
    bool light = false;
    int64_t tiles = 0, bytes = 0;
    bool tiles_known = true;          // false: `tiles` not counted yet (counted by the writer between jobs)
    TileCur tcur;                     // ... the tiles before this key are counted
    std::vector<Area> areas;
    int64_t fsize = -1, fmtime = 0;   // file sets: the scan's cache key
    bool cls_managed = false;         // the first look: a valid managed file
    bool cls_usable = false;          // ... usable (file sets; a managed file once opened)
    std::string cls_why;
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

// its `done` / `tiles` still being counted (section 10; the state's "counting")
bool set_counting(const Set& s) {
    if (!s.managed || !s.usable) return false;
    if (!s.tiles_known) return true;
    for (const Area& a : s.areas) if (!a.counted()) return true;
    return false;
}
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
uint64_t g_post_bytes_queued = 0;
size_t g_jobs_queued = 0;          // writer jobs that are not posts
std::atomic<bool> g_get_queued{false};
// uploads in flight (rule 12): how many, and the bytes they announced and have not written yet
std::mutex g_up_mu;
int g_up_count = 0;
int64_t g_up_pending = 0;
int64_t up_pending() {
    std::lock_guard<std::mutex> lk(g_up_mu);
    return g_up_pending;
}
// what a stored tile may take on the drive: the WAL copy + the pages in the file,
// each with the pages' own overhead (an overflow page holds 4092 bytes of a 4096
// page, a WAL frame adds 24 bytes: < 1/64) and a partly filled last page
inline int64_t post_cost(size_t body) {
    const int64_t b = static_cast<int64_t>(body);
    return 2 * (b + b / 64 + 4096);
}
bool g_stop = false;
std::thread g_writer;

std::mutex g_rmu;
std::condition_variable g_rcv;
std::deque<std::function<void()>> g_rq;
bool g_rstop = false;
std::vector<std::thread> g_readers;

bool writer_post(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(g_qmu);
    if (g_stop || !g_started.load() || g_jobs_queued >= MAX_JOBS_QUEUED) return false;
    Job j;
    j.fn = std::move(fn);
    g_jobs_queued++;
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
// A deletion's tiles, collected in slices by the writer between its jobs: the keys
// of the deleted area (whole: of the whole file, after a stop in the middle of one -
// rule 11) are read in key order, a slice at a time, and every key no area covers
// at that moment goes.
struct Gc {
    std::string id;
    uint64_t gen = 0;
    bool whole = false;
    Shape del;                          // the deleted area (not whole)
    std::map<int64_t, bool> ovl;        // per area id: can it share a tile with `del` (tested once)
    // the read position: table (0 tiles, 1 kraken_none), then level / rectangle /
    // column / next TMS row (whole: the last key read, z -1 = none yet)
    int tbl = 0, l = -1;
    size_t ri = 0;
    bool fresh = true;
    int64_t cx = 0, crow = 0, wz = -1;
    bool scanned = false;
    int64_t gone = 0;                   // keys removed
    bool vacuum = false;
    int64_t last_free = -1;   // the free-list size after the last vacuum step (no progress: done)
};
std::deque<Gc> g_gc;
// (writer) a set whose count ("c" + id) or collection ("g" + id) failed: tried again after
// a wait that doubles, set aside after SLICE_TRIES failures (section 10)
struct Trouble { int fails = 0; int64_t until = 0; };
std::map<std::string, Trouble> g_trouble;
int64_t g_rest_ms = 200;   // (writer) how long it may wait for a job: 0 while a count / collection slice is due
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
// The WAL backlog (rule 12): pages committed to a managed file's -wal are copied
// into the file by a checkpoint later, needing their space a second time. An
// upper bound from the -wal files' sizes (no SQLite: any thread) ...
int64_t wal_files_bytes() {
    std::vector<std::string> paths;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& s : g_sets)
            if (s->managed) paths.push_back(s->path + "-wal");
    }
    int64_t n = 0;
    for (auto& p : paths) n += file_size(p);
    return n;
}
void remove_file_set(const std::string& path) {
    for (const char* suf : {"", "-wal", "-shm", "-journal"}) {
        const std::string p = path + suf;
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(p, ec))) continue;   // (a link: the link itself)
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
          << "\",\"schema\":\"" << json_escape(s->usable && s->fmt == "pbf" ? s->schema : "")
          << "\",\"min\":" << s->minz << ",\"max\":" << s->maxz << ",\"light\":" << (s->light ? "true" : "false")
          << ",\"bg\":\"" << json_escape(s->bg) << "\",\"tiles\":" << s->tiles << ",\"bytes\":" << s->bytes
          << (set_counting(*s) ? ",\"counting\":true" : "") << ",\"areas\":[";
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
              << ",\"active\":" << (a->shown_active ? "true" : "false") << ",\"created_ms\":" << a->created_ms
              << ",\"cells\":" << (a->cov ? a->cov->cells.size() : 0) << ",\"src\":\"" << json_escape(a->src)
              << "\",\"date\":\"" << json_escape(a->date) << "\"}";
            fa = false;
        }
        o << "]}";
    }
    o << "],\"free_bytes\":" << fr << ",\"max_area_tiles\":" << OFFMAP_MAX_AREA_TILES
      << ",\"max_tile_bytes\":" << OFFMAP_MAX_TILE_BYTES << ",\"max_vector_area_tiles\":" << OFFMAP_MAX_VECTOR_AREA_TILES
      << ",\"max_cells\":" << OFFMAP_MAX_CELLS << ",\"max_batch_bytes\":" << OFFMAP_MAX_BATCH_BYTES;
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
// ... the same for one column (the index is (zoom, column, row): a rectangle
// that is a narrow band of a tall level is read column by column, so a query
// never walks the rows of the other areas in its columns)
const char* SQL_COUNT_COL =
    "SELECT (SELECT COUNT(*) FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row BETWEEN ?3 AND ?4)"
    " + (SELECT COUNT(*) FROM kraken_none WHERE zoom_level=?1 AND tile_column=?2 AND tile_row BETWEEN ?3 AND ?4)";
const char* SQL_KEYS_COL =
    "SELECT tile_row FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row BETWEEN ?3 AND ?4"
    " UNION ALL SELECT tile_row FROM kraken_none WHERE zoom_level=?1 AND tile_column=?2 AND tile_row BETWEEN ?3 AND ?4";
bool by_column(const RectL& q, int Lz) {
    const int64_t w = int64_t(q.x1) - q.x0 + 1, h = int64_t(q.y1) - q.y0 + 1;
    return w <= 4096 && h * 4 <= (int64_t(1) << Lz);
}
// how many keys of a level's rectangle the file holds (-1: failed)
int64_t count_rect(Db& d, int l, const RectL& q) {
    if (!by_column(q, l)) {
        Q s(d.prep(SQL_COUNT));
        if (!s) return -1;
        bind5(s.s, l, q.x0, q.x1, tms(l, q.y1), tms(l, q.y0));
        if (sqlite3_step(s.s) != SQLITE_ROW) return -1;
        return sqlite3_column_int64(s.s, 0);
    }
    int64_t n = 0;
    for (uint64_t x = q.x0; x <= q.x1; x++) {
        Q s(d.prep(SQL_COUNT_COL));
        if (!s) return -1;
        sqlite3_bind_int(s.s, 1, l);
        sqlite3_bind_int64(s.s, 2, static_cast<int64_t>(x));
        sqlite3_bind_int64(s.s, 3, tms(l, q.y1));
        sqlite3_bind_int64(s.s, 4, tms(l, q.y0));
        if (sqlite3_step(s.s) != SQLITE_ROW) return -1;
        n += sqlite3_column_int64(s.s, 0);
    }
    return n;
}
// every key of a level's rectangle the file holds, as f(x, y) (false: failed)
template <typename F>
bool keys_rect(Db& d, int l, const RectL& q, F&& f) {
    const int64_t n = int64_t(1) << l;
    int rc = SQLITE_DONE;
    if (!by_column(q, l)) {
        Q s(d.prep(SQL_KEYS));
        if (!s) return false;
        bind5(s.s, l, q.x0, q.x1, tms(l, q.y1), tms(l, q.y0));
        while ((rc = sqlite3_step(s.s)) == SQLITE_ROW) {
            const int64_t x = sqlite3_column_int64(s.s, 0), row = sqlite3_column_int64(s.s, 1);
            if (x < 0 || x >= n || row < 0 || row >= n) continue;
            f(uint32_t(x), tms(l, uint32_t(row)));
        }
        return rc == SQLITE_DONE;
    }
    for (uint64_t x = q.x0; x <= q.x1; x++) {
        Q s(d.prep(SQL_KEYS_COL));
        if (!s) return false;
        sqlite3_bind_int(s.s, 1, l);
        sqlite3_bind_int64(s.s, 2, static_cast<int64_t>(x));
        sqlite3_bind_int64(s.s, 3, tms(l, q.y1));
        sqlite3_bind_int64(s.s, 4, tms(l, q.y0));
        while ((rc = sqlite3_step(s.s)) == SQLITE_ROW) {
            const int64_t row = sqlite3_column_int64(s.s, 0);
            if (row < 0 || row >= n) continue;
            f(uint32_t(x), tms(l, uint32_t(row)));
        }
        if (rc != SQLITE_DONE) return false;
    }
    return true;
}
// how many keys of the area the file holds (-1: failed)
int64_t count_done(Db& d, const Shape& sh) {
    int64_t n = 0;
    std::vector<RectL> rs;
    for (int l = sh.r.zmin; l <= sh.r.z; l++) {
        level_rects(sh, l, &rs);
        for (const RectL& q : rs) {
            const int64_t c = count_rect(d, l, q);
            if (c < 0) return -1;
            n += c;
        }
    }
    return n;
}

// --- counting in slices (section 10) --------------------------------------------------------
// Is a key the area covers inside the part of it already counted? (counted in the
// order level, rectangle of level_rects(), column; a cells level's rectangles are disjoint)
bool area_key_counted(const Area& a, int L, uint32_t x, uint32_t y) {
    if (a.counted() || L < a.count_l) return true;
    if (L > a.count_l) return false;
    std::vector<RectL> tmp;
    const std::vector<RectL>* rs = &tmp;
    if (a.cov) rs = &a.cov->lv[static_cast<size_t>(L - a.r.zmin)];
    else level_rects(a.shape(), L, &tmp);
    for (size_t i = 0; i < rs->size(); i++) {
        const RectL& q = (*rs)[i];
        if (x < q.x0 || x > q.x1 || y < q.y0 || y > q.y1) continue;
        return i < a.count_ri || (i == a.count_ri && x < a.count_x);
    }
    return false;
}
// Is a key of the tiles table inside the part of it already counted? (key order)
bool tile_key_counted(const Set& s, int z, uint32_t x, uint32_t y) {
    if (s.tiles_known) return true;
    const int64_t row = tms(z, y);
    if (z != s.tcur.z) return z < s.tcur.z;
    if (int64_t(x) != s.tcur.x) return int64_t(x) < s.tcur.x;
    return row < s.tcur.row;
}
// a new key held (a tile or a no-tile mark where neither was): each area covering it
// whose count has passed it gets one more; dtile: the tiles table's change (+1 / -1 / 0)
struct KeyChange { uint64_t k; bool new_key; int dtile; };
void key_changed_locked(Set& s, uint64_t k, bool new_key, int dtile) {
    const int z = key_z(k);
    const uint32_t x = key_x(k), y = key_y(k);
    if (new_key)
        for (auto& a : s.areas)
            if (a.covers(z, x, y) && area_key_counted(a, z, x, y)) a.done = std::min(a.done + 1, a.total);
    if (dtile && tile_key_counted(s, z, x, y)) s.tiles = std::max<int64_t>(0, s.tiles + dtile);
}

// --- can two areas share a tile? (exact: their rectangles level by level) -------------------
bool shapes_overlap(const Shape& a, const Shape& b) {
    const int lo = std::max(a.r.zmin, b.r.zmin), hi = std::min(a.r.z, b.r.z);
    std::vector<RectL> ra, rb;
    for (int l = lo; l <= hi; l++) {
        level_rects(a, l, &ra);
        level_rects(b, l, &rb);
        if (ra.empty() || rb.empty()) continue;
        // the boxes first, then b's rectangles sorted by x0 against each of a's
        auto box = [](const std::vector<RectL>& v) {
            RectL r = v[0];
            for (const RectL& q : v) { r.x0 = std::min(r.x0, q.x0); r.x1 = std::max(r.x1, q.x1); r.y0 = std::min(r.y0, q.y0); r.y1 = std::max(r.y1, q.y1); }
            return r;
        };
        const RectL A = box(ra), B = box(rb);
        if (A.x1 < B.x0 || B.x1 < A.x0 || A.y1 < B.y0 || B.y1 < A.y0) continue;
        std::sort(rb.begin(), rb.end(), [](const RectL& p, const RectL& q) { return p.x0 < q.x0; });
        for (const RectL& p : ra) {
            if (p.x1 < B.x0 || p.x0 > B.x1 || p.y1 < B.y0 || p.y0 > B.y1) continue;
            const auto end = std::upper_bound(rb.begin(), rb.end(), p.x1, [](uint32_t v, const RectL& q) { return v < q.x0; });
            for (auto it = rb.begin(); it != end; ++it)
                if (it->x1 >= p.x0 && it->y1 >= p.y0 && it->y0 <= p.y1) return true;
        }
    }
    return false;
}

std::string meta_get_all(Db& d, std::map<std::string, std::string>* m) {
    // only the keys read here; a value cut to 1024 bytes (a 2 GB value fails: TOOBIG)
    d.limit(READ_LIMIT_MS);
    sqlite3_stmt* s = nullptr;
    const char* sql = "SELECT name, substr(value, 1, 1024) FROM metadata WHERE name IN ('name','format','minzoom','maxzoom',"
                      "'bounds','attribution','kraken_offmap','kraken_light','kraken_bg','kraken_gc','kraken_schema') LIMIT 100";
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

bool fmt_is_pbf(const std::string& f0) {
    const std::string f = lower_ascii(clean_text(f0, 40));
    return f == "pbf" || f == "mvt" || f == "application/x-protobuf" || f == "application/vnd.mapbox-vector-tile";
}
// the `json` metadata row, at most JSON_READ_MAX bytes of UTF-8 (false: none, or longer).
// A TEXT value is read as text, so SQLite hands it over in UTF-8 whatever the file's
// encoding (a UTF-16 file - Geofabrik's - stores it in two bytes a character); its size
// in the file is bounded first (at most 2 x JSON_READ_MAX bytes: a UTF-16 text of that
// size is at most 1.5 x as long in UTF-8), the UTF-8 length after. A BLOB value is taken
// as its bytes (UTF-8 expected; anything else fails as JSON with the reason).
bool read_json_meta(Db& d, std::string* out) {
    out->clear();
    d.limit(READ_LIMIT_MS);
    sqlite3_stmt* s = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(d.db, "SELECT typeof(value), CASE WHEN length(CAST(value AS BLOB)) <= ?1 THEN value END "
                                 "FROM metadata WHERE name='json' LIMIT 1",
                           -1, &s, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, 2 * JSON_READ_MAX);
        if (sqlite3_step(s) == SQLITE_ROW) {
            const unsigned char* ty = sqlite3_column_text(s, 0);
            const bool text = ty && !std::strcmp(reinterpret_cast<const char*>(ty), "text");
            const void* b = text ? static_cast<const void*>(sqlite3_column_text(s, 1)) : sqlite3_column_blob(s, 1);
            const int n = sqlite3_column_bytes(s, 1);   // (after the text call: the UTF-8 length)
            if (b && n > 0 && n <= JSON_READ_MAX) { out->assign(static_cast<const char*>(b), static_cast<size_t>(n)); ok = true; }
        }
    }
    sqlite3_finalize(s);
    d.limit(0);
    return ok;
}

// a managed file's area list, checked as the contract checks an OFFMAP_ADD
// (why = "": every row valid, at most OFFMAP_MAX_AREAS)
// (vector: the file is a pbf set - its areas' limit is OFFMAP_MAX_VECTOR_AREA_TILES).
// A file made before vector maps has no cells / src / date columns: read without them.
std::string read_areas(Db& d, const std::string& path, std::vector<Area>* out, bool vector) {
    out->clear();
    sqlite3_stmt* q = nullptr;
    const std::string lim = " FROM kraken_areas LIMIT " + std::to_string(OFFMAP_MAX_AREAS + 1);
    bool ext = true;
    if (sqlite3_prepare_v2(d.db, ("SELECT id, name, z, zmin, x0, y0, x1, y1, created_ms, cells, src, date" + lim).c_str(), -1, &q,
                           nullptr) != SQLITE_OK) {
        ext = false;
        q = nullptr;
        if (sqlite3_prepare_v2(d.db, ("SELECT id, name, z, zmin, x0, y0, x1, y1, created_ms" + lim).c_str(), -1, &q, nullptr) !=
            SQLITE_OK)
            return "its areas can't be read: " + clean_text(d.err(), 120);
    }
    const int64_t limit = vector ? OFFMAP_MAX_VECTOR_AREA_TILES : OFFMAP_MAX_AREA_TILES;
    std::string why;
    int rc = SQLITE_DONE;
    while (why.empty() && (rc = sqlite3_step(q)) == SQLITE_ROW) {
        if (out->size() >= static_cast<size_t>(OFFMAP_MAX_AREAS)) { why = "it holds more than " + std::to_string(OFFMAP_MAX_AREAS) + " areas"; break; }
        Area a;
        a.id = sqlite3_column_int64(q, 0);
        const unsigned char* nm = sqlite3_column_text(q, 1);
        a.name = clean_text(nm ? std::string_view((const char*)nm, static_cast<size_t>(sqlite3_column_bytes(q, 1))) : "", 1000);
        int64_t v[6];
        bool ints = true;
        for (int k = 0; k < 6; k++) {
            ints = ints && sqlite3_column_type(q, 2 + k) == SQLITE_INTEGER;
            v[k] = sqlite3_column_int64(q, 2 + k);
        }
        a.created_ms = sqlite3_column_int64(q, 8);
        bool ok = ints && a.id > 0 && !a.name.empty() && utf8_chars(a.name) <= 60 && v[0] >= 0 && v[0] <= MAXZ && v[1] >= 0 &&
                  v[1] <= v[0];
        for (int k = 2; ok && k < 6; k++) ok = v[k] >= 0 && v[k] < (int64_t(1) << v[0]);
        if (ok) {
            a.r = Rect{int(v[0]), int(v[1]), uint32_t(v[2]), uint32_t(v[3]), uint32_t(v[4]), uint32_t(v[5])};
            ok = rect_valid(a.r);
        }
        if (ext) {
            auto col = [&](int i, size_t mx, std::string* o) {
                const unsigned char* t = sqlite3_column_text(q, i);
                const size_t n = static_cast<size_t>(sqlite3_column_bytes(q, i));
                if (sqlite3_column_type(q, i) == SQLITE_NULL) { o->clear(); return true; }
                if (!t || n > mx) return false;
                *o = std::string((const char*)t, n);
                return true;
            };
            std::string cs;
            ok = ok && col(9, 20000, &cs) && col(10, 400, &a.src) && col(11, 40, &a.date);
            a.src = clean_text(a.src, 100);
            a.date = clean_text(a.date, 10);
            if (ok && !cs.empty()) {
                std::vector<Cell> cells;
                CoverP cv;
                ok = parse_cells_text(cs, &cells) && make_cover(a.r.z, a.r.zmin, std::move(cells), &cv).empty() &&
                     same_rect(cv->bbox, a.r);
                if (ok) a.cov = cv;
            }
        }
        if (ok) a.total = a.cov ? a.cov->total : total_of(a.r);
        if (!ok) why = "area " + std::to_string(a.id) + " is not a valid tile rectangle or cell list";
        else if (a.total > limit) why = "area " + std::to_string(a.id) + " has more tiles than the limit";
        else out->push_back(std::move(a));
    }
    if (why.empty() && rc != SQLITE_DONE) why = "its areas can't be read: " + clean_text(d.err(), 120);
    sqlite3_finalize(q);
    if (!why.empty()) {
        out->clear();
        warn_throttled(path + ": " + why);
        return "its list of saved areas is damaged (" + why + ")";
    }
    return "";
}

// the four tables of a managed file, real tables (no views, no virtual tables)
bool managed_tables(Db& d) {
    return table_is(d, "tiles", "table") && table_is(d, "metadata", "table") && table_is(d, "kraken_areas", "table") &&
           table_is(d, "kraken_none", "table");
}

// A managed file's tables as the receiver makes them, in what the code relies on
// (section 10): a unique key on (zoom_level, tile_column, tile_row) in tiles and
// kraken_none (the walks step from key to key), whole-number key columns, a unique
// metadata name (INSERT OR REPLACE), kraken_areas ids never used twice (AUTOINCREMENT:
// an id names one area for good). "" = as made here, else what is not.
std::string managed_structure(Db& d) {
    auto lower = [](const unsigned char* t) { return t ? lower_ascii(std::string(reinterpret_cast<const char*>(t))) : std::string(); };
    // a unique, non-partial index on exactly these columns, in this order
    auto unique_on = [&](const char* table, std::initializer_list<const char*> cols) {
        std::vector<std::string> names;
        {
            Q q(d.prep("SELECT name FROM pragma_index_list(?1) WHERE \"unique\" = 1 AND partial = 0"));
            if (!q) return false;
            sqlite3_bind_text(q.s, 1, table, -1, SQLITE_STATIC);
            while (sqlite3_step(q.s) == SQLITE_ROW) names.push_back(lower(sqlite3_column_text(q.s, 0)));
        }
        for (const std::string& n : names) {
            std::vector<std::string> got;
            Q q(d.prep("SELECT name FROM pragma_index_info(?1) ORDER BY seqno"));
            if (!q) return false;
            sqlite3_bind_text(q.s, 1, n.c_str(), -1, SQLITE_TRANSIENT);
            while (sqlite3_step(q.s) == SQLITE_ROW) got.push_back(lower(sqlite3_column_text(q.s, 0)));
            if (got.size() == cols.size() && std::equal(got.begin(), got.end(), cols.begin())) return true;
        }
        return false;
    };
    // the columns' declared types have INTEGER affinity
    auto int_cols = [&](const char* table, std::initializer_list<const char*> cols) {
        std::map<std::string, std::string> ty;
        Q q(d.prep("SELECT name, type FROM pragma_table_info(?1)"));
        if (!q) return false;
        sqlite3_bind_text(q.s, 1, table, -1, SQLITE_STATIC);
        while (sqlite3_step(q.s) == SQLITE_ROW) ty[lower(sqlite3_column_text(q.s, 0))] = lower(sqlite3_column_text(q.s, 1));
        for (const char* c : cols)
            if (!ty.count(c) || ty[c].find("int") == std::string::npos) return false;
        return true;
    };
    d.limit(READ_LIMIT_MS);
    // (the table-valued pragmas below only describe tables, but their virtual tables'
    // set-up is refused by a reader's authorizer: off for this look, on again after it)
    if (d.reader) sqlite3_set_authorizer(d.db, nullptr, nullptr);
    std::string why;
    if (!int_cols("tiles", {"zoom_level", "tile_column", "tile_row"}) || !unique_on("tiles", {"zoom_level", "tile_column", "tile_row"}))
        why = "its tiles table has no unique whole-number key (zoom_level, tile_column, tile_row)";
    else if (!int_cols("kraken_none", {"zoom_level", "tile_column", "tile_row"}) ||
             !unique_on("kraken_none", {"zoom_level", "tile_column", "tile_row"}))
        why = "its kraken_none table has no unique whole-number key (zoom_level, tile_column, tile_row)";
    else if (!unique_on("metadata", {"name"}))
        why = "its metadata table has no unique name";
    else {
        // kraken_areas: id INTEGER PRIMARY KEY AUTOINCREMENT
        bool pk = false, autoinc = false;
        {
            Q q(d.prep("SELECT type, pk FROM pragma_table_info('kraken_areas') WHERE name = 'id'"));
            pk = q && sqlite3_step(q.s) == SQLITE_ROW && lower(sqlite3_column_text(q.s, 0)) == "integer" && sqlite3_column_int(q.s, 1) == 1;
        }
        {
            Q q(d.prep("SELECT upper(sql) FROM sqlite_master WHERE type = 'table' AND name = 'kraken_areas'"));
            autoinc = q && sqlite3_step(q.s) == SQLITE_ROW && sqlite3_column_text(q.s, 0) &&
                      std::strstr(reinterpret_cast<const char*>(sqlite3_column_text(q.s, 0)), "AUTOINCREMENT");
        }
        if (!pk || !autoinc) why = "its kraken_areas table does not keep each area's id for good (id INTEGER PRIMARY KEY AUTOINCREMENT)";
    }
    if (d.reader) sqlite3_set_authorizer(d.db, read_auth, nullptr);
    d.limit(0);
    return why;
}

// The counts row (metadata kraken_counts): "1 <change counter> <tiles> <id>:<done>:<total> ...".
// The change counter is the file header's (offset 24), which SQLite raises by one with
// every transaction committed in journal_mode=DELETE (the mode a clean stop leaves the
// file in, and the one another program finds it in): the row names the value its own
// commit leaves, so a change made while the receiver is stopped is seen.
int64_t header_counter(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    unsigned char h[28];
    if (!f || !f.read(reinterpret_cast<char*>(h), 28)) return -1;
    return (int64_t(h[24]) << 24) | (int64_t(h[25]) << 16) | (int64_t(h[26]) << 8) | int64_t(h[27]);
}
std::string counts_text(const Set& s, int64_t counter) {
    std::string o = "1 " + std::to_string(counter) + " " + std::to_string(s.tiles);
    for (const Area& a : s.areas) o += " " + std::to_string(a.id) + ":" + std::to_string(a.done) + ":" + std::to_string(a.total);
    return o;
}
// PRAGMA data_version of the connection (-1: failed): it moves when ANOTHER connection
// commits to the file or checkpoints it, not for this connection's own commits
int64_t data_version(Db& d) {
    Q q(d.prep("PRAGMA data_version"));
    return q && sqlite3_step(q.s) == SQLITE_ROW ? sqlite3_column_int64(q.s, 0) : -1;
}
// true: the row fits the file's areas (the same ids, in order, and totals) and its
// counts are taken; false: nothing taken
// (max_tiles: the most rows the file can hold - its size in bytes: a row takes more;
// a value past it is refused like a malformed one, so no count can overflow)
bool counts_parse(const std::string& t, int64_t counter, int64_t max_tiles, Set* s) {
    std::istringstream in(t);
    std::string v;
    long long tiles = -1, ctr = -1;
    if (!(in >> v) || v != "1" || !(in >> ctr) || ctr < 0 || ctr != counter || !(in >> tiles) || tiles < 0 || tiles > max_tiles) return false;
    std::vector<int64_t> done;
    for (const Area& a : s->areas) {
        std::string f;
        long long id = 0, dn = 0, tot = 0;
        char c1 = 0, c2 = 0;
        if (!(in >> f)) return false;
        std::istringstream fi(f);
        if (!(fi >> id >> c1 >> dn >> c2 >> tot) || c1 != ':' || c2 != ':' || fi.peek() != EOF) return false;
        if (id != a.id || tot != a.total || dn < 0 || dn > tot) return false;
        done.push_back(dn);
    }
    if (in >> v) return false;
    for (size_t i = 0; i < done.size(); i++) s->areas[i].done = done[i];
    s->tiles = tiles;
    s->tiles_known = true;
    return true;
}

// open a managed file for writing (only after classify() found it managed) and
// load it into a Set (false: err says why)
bool open_managed(const std::string& path, Set* s, std::unique_ptr<Db>* out, bool* gc, std::string* err) {
    // (the header as the file was left: before SQLite opens it; a journal beside it = changed)
    std::error_code jec;
    const int64_t counter = fs::exists(path + "-wal", jec) || fs::exists(path + "-journal", jec) ? -1 : header_counter(path);
    auto d = open_db(path, Mode::Write, err);
    if (!d) return false;
    d->limit(WRITE_LIMIT_MS);
    if (!managed_tables(*d)) { *err = "not a saved-areas file"; return false; }
    if (std::string e = managed_structure(*d); !e.empty()) { *err = e; return false; }
    d->limit(WRITE_LIMIT_MS);
    std::map<std::string, std::string> m;
    if (std::string e = meta_get_all(*d, &m); !e.empty()) { *err = e; return false; }
    if (m["kraken_offmap"] != "1") { *err = "not a saved-areas file"; return false; }
    std::vector<Area> areas;
    const bool vector = fmt_is_pbf(m["format"]);
    d->limit(WRITE_LIMIT_MS);
    if (std::string e = read_areas(*d, path, &areas, vector); !e.empty()) { *err = e; return false; }
    d->limit(WRITE_LIMIT_MS);
    {
        // a file made before vector maps: kraken_areas gets the cells / src / date columns
        sqlite3_stmt* t = nullptr;
        const bool has = sqlite3_prepare_v2(d->db, "SELECT cells, src, date FROM kraken_areas LIMIT 0", -1, &t, nullptr) == SQLITE_OK;
        sqlite3_finalize(t);
        if (!has) {
            const bool ok = d->exec("BEGIN IMMEDIATE") &&
                            d->exec("ALTER TABLE kraken_areas ADD COLUMN cells TEXT NOT NULL DEFAULT ''") &&
                            d->exec("ALTER TABLE kraken_areas ADD COLUMN src TEXT NOT NULL DEFAULT ''") &&
                            d->exec("ALTER TABLE kraken_areas ADD COLUMN date TEXT NOT NULL DEFAULT ''") && d->exec("COMMIT");
            if (!ok) { *err = "can't add the cells columns: " + d->err(); d->exec("ROLLBACK"); return false; }
        }
    }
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
    s->fmt = vector ? "pbf" : f == "jpeg" ? "jpg" : (f == "jpg" || f == "webp") ? f : "png";
    s->schema = "";
    if (vector) {
        if (valid_schema(m["kraken_schema"])) s->schema = m["kraken_schema"];
        else {
            std::string js;
            std::vector<std::string> ids;
            if (read_json_meta(*d, &js) && json_layer_ids(js, &ids)) s->schema = schema_of(ids);
        }
    }
    s->light = m["kraken_light"] == "1";
    s->bg = valid_bg(m["kraken_bg"]) ? m["kraken_bg"] : "";
    *gc = m["kraken_gc"] == "1";
    s->areas = std::move(areas);
    // the counts: the row a clean stop wrote (its last change to the file) is
    // trusted and taken out in its own commit before anything else is written -
    // so it is there only when nothing changed after it; without it every count
    // starts at 0 and the writer counts between its jobs (count_step)
    std::string counts;
    {
        Q q(d->prep("SELECT value FROM metadata WHERE name='kraken_counts'"));
        if (!q) { *err = d->err(); return false; }
        if (sqlite3_step(q.s) == SQLITE_ROW && sqlite3_column_text(q.s, 0))
            counts.assign(reinterpret_cast<const char*>(sqlite3_column_text(q.s, 0)), static_cast<size_t>(sqlite3_column_bytes(q.s, 0)));
    }
    if (!counts.empty() && !(d->exec("BEGIN IMMEDIATE") && meta_del(*d, "kraken_counts") && d->exec("COMMIT"))) {
        *err = d->err();
        d->exec("ROLLBACK");
        return false;
    }
    if (!counts_parse(counts, counter, file_size(path), s)) {
        for (auto& a : s->areas) { a.done = 0; a.count_l = a.r.zmin; a.count_ri = 0; a.count_x = 0; }
        s->tiles = 0;
        s->tiles_known = false;
        s->tcur = TileCur{};
    }
    // (another connection's commit or checkpoint moves it from here on: then no counts row at the stop)
    d->dv = data_version(*d);
    d->limit(0);
    zooms_locked(*s);
    *out = std::move(d);
    return true;
}

// --- file sets: the hardened read ----------------------------------------------------------
// classify a file (path) as somebody else's MBTiles file: what the state shows
// (cap: the steady-ms end of the whole look; stem: the name shown when the file
// has none of its own)
void read_file_set(const std::string& path, Set* s, int64_t cap, const std::string& stem) {
    s->managed = false;
    s->usable = false;
    s->areas.clear();
    s->name = clean_text(stem, 200);
    std::string err;
    auto d = open_db(path, Mode::Read, &err);
    auto bad = [&](const std::string& why) { s->usable = false; s->why = why; s->fmt = ""; s->areas.clear(); };
    if (!d) return bad("can't open it: " + clean_text(err, 120));
    d->cap = cap;
    if (!table_is(*d, "metadata", nullptr) || !table_is(*d, "tiles", nullptr)) {
        // (a non-SQLite file fails on its first query: "file is not a database")
        const int rc = sqlite3_errcode(d->db);
        if (rc == SQLITE_NOTADB || rc == SQLITE_CORRUPT) return bad("not an MBTiles file (not an SQLite database)");
        return bad("not an MBTiles file (no metadata and tiles tables)");
    }
    std::map<std::string, std::string> m;
    if (std::string e = meta_get_all(*d, &m); !e.empty()) return bad("its metadata can't be read: " + clean_text(e, 120));
    if (std::string nm = clean_text(m["name"], 200); !nm.empty()) s->name = nm;
    s->attr = clean_text(m["attribution"], 200);
    s->light = m["kraken_light"] == "1";
    s->bg = valid_bg(m["kraken_bg"]) ? m["kraken_bg"] : "";
    std::string f = lower_ascii(clean_text(m["format"], 20));
    s->schema = "";
    if (fmt_is_pbf(m["format"])) {
        // vector tiles: usable when the `json` row's layer list is one this page can draw (section 9.1)
        std::string js;
        std::vector<std::string> ids;
        const char* need = "only OpenStreetMap vector tiles of the Shortbread schema (shortbread-tiles.org) can be shown";
        if (!read_json_meta(*d, &js)) return bad(std::string("vector tiles without a readable layer list (json metadata): ") + need);
        if (!json_layer_ids(js, &ids)) return bad(std::string("vector tiles whose layer list (json metadata) is not valid JSON: ") + need);
        const std::string sc = schema_of(ids);
        if (sc.empty()) return bad(std::string("vector tiles of another schema: ") + need);
        s->schema = sc;
        f = "pbf";
    }
    if (f == "jpeg") f = "jpg";
    if (f != "png" && f != "jpg" && f != "webp" && f != "pbf") {
        // no / another format: the first tile says
        d->limit(READ_LIMIT_MS);
        Q q(d->prep("SELECT tile_data FROM tiles LIMIT 1"));
        const char* sn = nullptr;
        if (q && sqlite3_step(q.s) == SQLITE_ROW) {
            const void* b = sqlite3_column_blob(q.s, 0);
            sn = b ? sniff(std::string_view(static_cast<const char*>(b), static_cast<size_t>(sqlite3_column_bytes(q.s, 0)))) : nullptr;
        }
        d->limit(0);
        if (sn && !std::strcmp(sn, "gz")) sn = nullptr;   // (vector tiles say so in `format`)
        if (!sn) return bad(f.empty() ? "no raster tiles found in it (png / jpg / webp)"
                                      : "its tiles are \"" + f + "\": only png / jpg / webp can be shown");
        f = sn;
    }
    s->fmt = f;
    // a name that only says the schema or the format ("Shortbread" in every Geofabrik
    // file): the file's name tells two of them apart
    if (const std::string ln = lower_ascii(s->name);
        ln.empty() || ln == s->schema || ln == f || ln == lower_ascii(clean_text(m["format"], 40)))
        s->name = clean_text(stem, 200);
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

// The first look at a file: read only, hardened, one time budget for all its
// queries. Managed (cls_managed) only with the marker, the four tables as real
// tables and a valid area list; the marker with a damaged list: not usable;
// anything else: a file set. Nothing is written to the file here.
void classify(const std::string& path, Set* s, const std::string& stem) {
    const int64_t cap = steady_ms() + CLASSIFY_MS;
    s->cls_managed = false;
    {
        std::string err;
        auto d = open_db(path, Mode::Read, &err);
        if (d) {
            d->cap = cap;
            if (managed_tables(*d)) {
                std::map<std::string, std::string> m;
                if (meta_get_all(*d, &m).empty() && m["kraken_offmap"] == "1") {
                    std::vector<Area> areas;
                    std::string why = managed_structure(*d);
                    if (!why.empty()) why = "it is not a saved-areas file as this receiver makes them: " + why;
                    d->limit(SCAN_LIMIT_MS);
                    if (why.empty()) why = read_areas(*d, path, &areas, fmt_is_pbf(m["format"]));
                    s->name = clean_text(m["name"], 200);
                    if (s->name.empty()) s->name = clean_text(stem, 200);
                    s->attr = clean_text(m["attribution"], 200);
                    s->managed = false;
                    s->areas.clear();
                    if (!why.empty()) {
                        s->usable = false;
                        s->why = why;
                        s->fmt = "";
                    } else {
                        s->cls_managed = true;
                        s->usable = true;
                        s->why = "";
                    }
                    s->cls_usable = s->usable;
                    s->cls_why = s->why;
                    return;
                }
            }
        }
    }
    read_file_set(path, s, cap, stem);
    s->cls_usable = s->usable;
    s->cls_why = s->why;
}

// --- the folder scan (writer) -----------------------------------------------------------
// A set is its .mbtiles file and nothing else: a journal (-wal / -shm / -journal)
// whose main file is not in the folder is removed - at every look and before a
// new file of that name is put in place (SQLite would replay a stale journal
// into the new file).
const char* const JOURNALS[3] = {"-wal", "-shm", "-journal"};
// the main file's name of a journal's name ("" = not a journal of a map file)
std::string journal_base(const std::string& nm) {
    for (const char* suf : JOURNALS) {
        const size_t n = std::strlen(suf);
        if (nm.size() > n && nm.compare(nm.size() - n, n, suf) == 0) {
            const std::string base = nm.substr(0, nm.size() - n);
            return ends_with_ci(base, ".mbtiles") ? base : std::string();
        }
    }
    return "";
}
// remove path's journals (false: one is still there)
bool remove_journals(const std::string& path) {
    bool ok = true;
    for (const char* suf : JOURNALS) {
        std::error_code ec;
        const std::string j = path + suf;
        if (!fs::exists(fs::symlink_status(j, ec))) continue;
        fs::remove(j, ec);
        if (ec) ok = false;
        else std::cout << "Offline maps: removed " << L(fs::path(j).filename().string()) << " (a journal without its map file)" << std::endl;
    }
    return ok;
}
bool removal_pending(const std::string& path) {
    return std::find(g_pending_remove.begin(), g_pending_remove.end(), path) != g_pending_remove.end();
}
// a set taken out of the list: its connections closed, its queued deletions dropped
void drop_set(const SetP& s) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_sets.erase(std::remove(g_sets.begin(), g_sets.end(), s), g_sets.end());
    }
    pool_purge(s->id);
    auto it = g_wdb.find(s->id);
    if (it != g_wdb.end() && s->managed) g_wdb.erase(it);
    g_gc.erase(std::remove_if(g_gc.begin(), g_gc.end(), [&](const Gc& g) { return g.id == s->id && g.gen == s->gen; }), g_gc.end());
    g_trouble.erase("c" + s->id);
    g_trouble.erase("g" + s->id);
}

std::map<std::string, std::pair<int64_t, int64_t>> g_over;   // files past the set limit: (size, mtime) when last seen
std::map<std::string, SetP> g_preclass;                      // an upload's first look, used once by the scan

// The ids are worked out afresh from the whole folder at every look: managed
// files first, then the others, each in byte order of the file name; the first
// one takes the id of its stem, a later one with the same id is listed as
// "<id>~<n>" (n from 2), never usable. A file is looked at again only when it is
// new or its size / time changed (a managed file in use: never).
bool scan_folder() {
    std::error_code ec;
    struct F { std::string name; int64_t size, mtime; };
    std::vector<F> files;
    std::vector<std::string> journals;
    std::unordered_set<std::string> names;
    static bool name_warned = false;
    for (fs::directory_iterator it(dir_path(), ec), end; !ec && it != end; it.increment(ec)) {
        std::string nm;
        try {
            nm = it->path().filename().string();
        } catch (...) {   // (Windows: a name that has no form in the local code page)
            if (!name_warned) std::cerr << "Offline maps: a file in " << dir_path() << " has a name that can't be read - skipped" << std::endl;
            name_warned = true;
            continue;
        }
        names.insert(nm);
        if (nm.empty() || nm[0] == '.') continue;
        if (!journal_base(nm).empty()) { journals.push_back(nm); continue; }
        if (!ends_with_ci(nm, ".mbtiles")) continue;
        std::error_code e2;
        if (!it->is_regular_file(e2)) continue;   // (a symbolic link to a regular file counts: rule 13)
        const std::string p = in_dir(nm);
        if (removal_pending(p)) continue;         // being deleted: not listed again
        files.push_back({nm, file_size(p), fs_mtime_ms(p)});
    }
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return a.name < b.name; });
    bool changed = false;
    // 1. sets whose file is gone
    std::vector<SetP> cur;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        cur = g_sets;
    }
    std::unordered_set<std::string> present;
    for (const F& f : files) present.insert(f.name);
    for (auto& s : cur) {
        if (present.count(s->file)) continue;
        std::cout << "Offline maps: " << L(s->file) << " is gone from the folder" << std::endl;
        drop_set(s);
        changed = true;
    }
    for (auto it = g_over.begin(); it != g_over.end();) it = present.count(it->first) ? std::next(it) : g_over.erase(it);
    // 2. journals without their main file (after the connections above are closed)
    for (const std::string& j : journals)
        if (!names.count(journal_base(j))) {
            std::error_code e2;
            fs::remove(in_dir(j), e2);
            std::cout << "Offline maps: removed " << L(j) << " (a journal without its map file)" << std::endl;
        }
    // 3. what each file is: known ones keep their look; new / changed ones are looked at
    std::map<std::string, SetP> byfile;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& s : g_sets) byfile[s->file] = s;
    }
    std::vector<SetP> look;   // in the list, in the order of the limit: known first
    std::vector<SetP> fresh_objs;
    size_t n = 0;
    for (const F& f : files) {
        auto it = byfile.find(f.name);
        if (it == byfile.end()) continue;
        SetP k = it->second;
        const bool in_use = k->managed && g_wdb.count(k->id);
        if (in_use || (k->fsize == f.size && k->fmtime == f.mtime)) { look.push_back(k); n++; continue; }
        auto s = std::make_shared<Set>();
        s->file = f.name;
        s->path = in_dir(f.name);
        s->fsize = f.size;
        s->fmtime = f.mtime;
        classify(s->path, s.get(), fs::path(f.name).stem().string());
        std::cout << "Offline maps: " << L(f.name) << " changed - read again" << std::endl;
        look.push_back(s);
        fresh_objs.push_back(s);
        n++;
    }
    for (const F& f : files) {
        if (byfile.count(f.name)) continue;
        auto ov = g_over.find(f.name);
        if (n >= static_cast<size_t>(OFFMAP_MAX_SETS)) {
            // past the limit: remembered, not looked at (warned when new or changed)
            if (ov == g_over.end() || ov->second != std::make_pair(f.size, f.mtime))
                std::cerr << "Offline maps: more than " << OFFMAP_MAX_SETS << " map files in " << dir_path() << ": "
                          << L(f.name) << " is not listed" << std::endl;
            g_over[f.name] = {f.size, f.mtime};
            continue;
        }
        if (ov != g_over.end()) g_over.erase(ov);
        SetP s;
        auto pc = g_preclass.find(f.name);
        if (pc != g_preclass.end() && pc->second->fsize == f.size && pc->second->fmtime == f.mtime) s = pc->second;
        if (pc != g_preclass.end()) g_preclass.erase(pc);
        if (!s) {
            s = std::make_shared<Set>();
            s->file = f.name;
            s->path = in_dir(f.name);
            s->fsize = f.size;
            s->fmtime = f.mtime;
            classify(s->path, s.get(), fs::path(f.name).stem().string());
        }
        look.push_back(s);
        fresh_objs.push_back(s);
        n++;
    }
    // 4. the ids: managed first, then byte order of the file name
    std::vector<SetP> order = look;
    std::stable_sort(order.begin(), order.end(), [](const SetP& a, const SetP& b) {
        return a->cls_managed != b->cls_managed ? a->cls_managed : a->file < b->file;
    });
    std::unordered_set<std::string> claimed;
    std::map<std::string, int> alias_n;
    struct Want { SetP s; std::string id; bool alias; std::string base; };
    std::vector<Want> want;
    for (auto& s : order) {
        const std::string base = id_from_stem(fs::path(s->file).stem().string());
        if (base.empty() || claimed.count(base)) {
            const int k = ++alias_n[base] + 1;
            want.push_back({s, base + "~" + std::to_string(k), true, base});
        } else {
            claimed.insert(base);
            want.push_back({s, base, false, base});
        }
    }
    // 5. the list: an entry whose id / role changed is a new object (its old one's connections close first)
    std::vector<SetP> keep_old;
    for (auto& w : want) {
        const bool is_new = std::find(fresh_objs.begin(), fresh_objs.end(), w.s) != fresh_objs.end();
        const bool was_alias = w.s->id.find('~') != std::string::npos;
        if (!is_new && w.s->id == w.id && was_alias == w.alias) continue;   // unchanged
        auto it = byfile.find(w.s->file);
        if (it != byfile.end() && !is_new) {
            // the same file under another id: a fresh copy of its look
            auto c = std::make_shared<Set>();
            c->file = w.s->file;
            c->path = w.s->path;
            c->fsize = w.s->fsize;
            c->fmtime = w.s->fmtime;
            if (w.s->managed || w.s->cls_managed) classify(c->path, c.get(), fs::path(c->file).stem().string());
            else {
                c->name = w.s->name; c->attr = w.s->attr; c->fmt = w.s->fmt; c->schema = w.s->schema; c->light = w.s->light; c->bg = w.s->bg;
                c->minz = w.s->minz; c->maxz = w.s->maxz; c->tiles = w.s->tiles; c->areas = w.s->areas;
                c->cls_managed = w.s->cls_managed; c->cls_usable = w.s->cls_usable; c->cls_why = w.s->cls_why;
            }
            keep_old.push_back(w.s);
            w.s = c;
        } else if (it != byfile.end()) {
            keep_old.push_back(it->second);   // reclassified (changed file): the old object goes
        }
        changed = true;
    }
    for (auto& o : keep_old) {
        drop_set(o);
    }
    std::vector<SetP> next;
    for (auto& w : want) {
        SetP s = w.s;
        const bool listed_before = [&] {
            std::lock_guard<std::mutex> lk(g_mu);
            return std::find(g_sets.begin(), g_sets.end(), s) != g_sets.end();
        }();
        if (listed_before) { next.push_back(s); continue; }
        s->id = w.id;
        s->gen = g_gen.fetch_add(1);
        s->managed = false;
        s->usable = s->cls_usable;
        s->why = s->cls_why;
        if (w.alias) {
            s->usable = false;
            s->areas.clear();
            s->fmt = "";
            s->why = w.base.empty() ? "the file name must start with a letter or a digit" : "same name as another file";
        } else if (s->cls_managed) {
            std::unique_ptr<Db> wconn;
            bool gc = false;
            std::string err;
            Set loaded;
            if (open_managed(s->path, &loaded, &wconn, &gc, &err)) {
                s->managed = true;
                s->usable = true;
                s->why = "";
                s->name = loaded.name.empty() ? clean_text(fs::path(s->file).stem().string(), 200) : loaded.name;
                s->attr = loaded.attr; s->fmt = loaded.fmt; s->schema = loaded.schema; s->light = loaded.light; s->bg = loaded.bg;
                s->areas = std::move(loaded.areas); s->tiles = loaded.tiles; s->minz = loaded.minz; s->maxz = loaded.maxz;
                s->tiles_known = loaded.tiles_known; s->tcur = loaded.tcur;
                g_wdb[s->id] = std::move(wconn);
                if (gc) {
                    // a deletion that did not finish (rule 11): every key no area covers goes,
                    // read from the whole file in slices
                    Gc g;
                    g.id = s->id;
                    g.gen = s->gen;
                    g.whole = true;
                    g_gc.push_back(std::move(g));
                }
            } else {
                s->usable = false;
                s->areas.clear();
                s->fmt = "";
                s->why = "can't open it for writing: " + clean_text(err, 160);
            }
        }
        std::cout << "Offline maps: " << L(s->file) << " as " << L(s->id) << (s->managed ? " (saved areas, " : " (file, ")
                  << (s->usable ? std::to_string(s->tiles) + " tiles)" : "not usable: " + s->why + ")") << std::endl;
        next.push_back(s);
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (next != g_sets) changed = true;
        g_sets = next;
    }
    g_last_scan = steady_ms();
    return changed;
}

// --- tile posts (writer) ----------------------------------------------------------------
// ... and the exact one (writer only): a passive checkpoint of every write
// connection, then the frames it could not copy yet (a reader holds them).
int64_t wal_backlog() {
    int64_t n = 0;
    for (auto& [id, d] : g_wdb) {
        if (!d || !d->db) continue;
        int nlog = 0, nckpt = 0;
        d->limit(WRITE_LIMIT_MS);
        const int rc = sqlite3_wal_checkpoint_v2(d->db, nullptr, SQLITE_CHECKPOINT_PASSIVE, &nlog, &nckpt);
        int64_t page = 4096;
        if (Q q(d->prep("PRAGMA page_size")); q && sqlite3_step(q.s) == SQLITE_ROW) page = sqlite3_column_int64(q.s, 0);
        d->limit(0);
        if (rc != SQLITE_OK) {   // (unknown: all of it)
            if (const char* f = sqlite3_db_filename(d->db, "main"); f && *f) n += file_size(std::string(f) + "-wal");
        } else if (nlog > nckpt) n += static_cast<int64_t>(nlog - nckpt) * page;
    }
    return n;
}

// a tile's bytes of the wrong kind for the set (fmt = their sniff, null = a no-tile mark): "" = fine
std::string kind_refusal(const Set& s, const char* fmt) {
    if (!fmt) return "";
    const bool gz = !std::strcmp(fmt, "gz");
    if (s.fmt == "pbf" && !gz) return "this map holds vector tiles: the tile must be a gzip'd vector tile";
    if (s.fmt != "pbf" && gz) return "this map holds images (PNG / JPEG / WebP): a vector tile can't be stored in it";
    return "";
}

// one tile (none: the no-tile mark) into the open transaction: a tile replaces a
// mark and the other way round; *had_tile / *had_none: what was there before
bool store_one(Db& d, int z, uint32_t x, uint32_t y, bool none, std::string_view body, bool* had_tile, bool* had_none) {
    const uint32_t row = tms(z, y);
    for (int t = 0; t < 2; t++) {
        Q q(d.prep(t == 0 ? "SELECT 1 FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"
                          : "SELECT 1 FROM kraken_none WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"));
        if (!q) return false;
        sqlite3_bind_int(q.s, 1, z); sqlite3_bind_int64(q.s, 2, x); sqlite3_bind_int64(q.s, 3, row);
        const int rc = sqlite3_step(q.s);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
        (t == 0 ? *had_tile : *had_none) = rc == SQLITE_ROW;
    }
    const char* sql_a = none ? "DELETE FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"
                             : "DELETE FROM kraken_none WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3";
    if (none ? *had_tile : *had_none) {
        Q q(d.prep(sql_a));
        if (!q) return false;
        sqlite3_bind_int(q.s, 1, z); sqlite3_bind_int64(q.s, 2, x); sqlite3_bind_int64(q.s, 3, row);
        if (sqlite3_step(q.s) != SQLITE_DONE) return false;
    }
    if (none) {
        Q q(d.prep("INSERT OR IGNORE INTO kraken_none(zoom_level, tile_column, tile_row) VALUES(?1, ?2, ?3)"));
        if (!q) return false;
        sqlite3_bind_int(q.s, 1, z); sqlite3_bind_int64(q.s, 2, x); sqlite3_bind_int64(q.s, 3, row);
        return sqlite3_step(q.s) == SQLITE_DONE;
    }
    Q q(d.prep("INSERT OR REPLACE INTO tiles(zoom_level, tile_column, tile_row, tile_data) VALUES(?1, ?2, ?3, ?4)"));
    if (!q) return false;
    sqlite3_bind_int(q.s, 1, z); sqlite3_bind_int64(q.s, 2, x); sqlite3_bind_int64(q.s, 3, row);
    sqlite3_bind_blob(q.s, 4, body.data(), static_cast<int>(body.size()), SQLITE_STATIC);
    return sqlite3_step(q.s) == SQLITE_DONE;
}

// Is the tiles table empty (1), not (0), or failed (-1)? Asked of the file, inside the
// writer's transaction, while a set's `tiles` is still being counted: a raster set's
// format is its first tile's.
int tiles_empty(Db& d) {
    Q q(d.prep("SELECT 1 FROM tiles LIMIT 1"));
    if (!q) return -1;
    const int rc = sqlite3_step(q.s);
    return rc == SQLITE_DONE ? 1 : rc == SQLITE_ROW ? 0 : -1;
}

void process_posts(std::vector<Job>& batch) {
    struct Item { PostReq* p; int code = 0; std::string err; };
    std::vector<Item> items;
    for (auto& j : batch) items.push_back({&j.p});
    // the reserve against what is announced (rule 12): a fresh sample, less what
    // uploads in flight have yet to write, less the WAL backlog (the -wal files'
    // sizes; near the reserve the exact backlog after a checkpoint, the free
    // space sampled again), less this batch's running sum
    int64_t all = 0;
    for (auto& it : items) all += post_cost(it.p->body.size());
    int64_t fr = free_bytes(true) - up_pending();
    int64_t debt = wal_files_bytes();
    if (fr - debt - all < OFFMAP_FREE_RESERVE) {
        debt = wal_backlog();
        fr = free_bytes(true) - up_pending();
    }
    fr -= debt;
    int64_t sum = 0;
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
            if (!a->covers(p.z, p.x, p.y)) { it.code = 409; it.err = "the tile is not in that area"; continue; }
            if (const std::string k = kind_refusal(*s, p.none ? nullptr : p.fmt); !k.empty()) { it.code = 415; it.err = k; continue; }
            if (fr - sum - post_cost(p.body.size()) < OFFMAP_FREE_RESERVE) {
                it.code = 507;
                it.err = "not enough free space (" + fmt_mb(std::max<int64_t>(fr - sum, 0)) + " free, keeping " + fmt_mb(OFFMAP_FREE_RESERVE) + ")";
                continue;
            }
            sum += post_cost(p.body.size());
            by_set[p.set].push_back(&it);
        }
    }
    for (auto& [id, list] : by_set) {
        auto wit = g_wdb.find(id);
        if (wit == g_wdb.end()) { for (Item* it : list) { it->code = 404; it->err = "no such map set"; } continue; }
        Db& d = *wit->second;
        d.limit(WRITE_LIMIT_MS);
        std::vector<KeyChange> changes;
        bool ok = d.exec("BEGIN IMMEDIATE");
        std::string first_fmt;
        int64_t tiles_before = 0;
        bool vector = false, known = true;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (SetP s = find_locked(id)) { known = s->tiles_known; tiles_before = s->tiles; vector = s->fmt == "pbf"; }
        }
        if (ok && !known && !vector) {
            const int e = tiles_empty(d);
            ok = e >= 0;
            tiles_before = e == 1 ? 0 : 1;
        }
        for (Item* it : list) {
            if (!ok) break;
            PostReq& p = *it->p;
            bool had_tile = false, had_none = false;
            if (!store_one(d, p.z, p.x, p.y, p.none, p.body, &had_tile, &had_none)) { ok = false; break; }
            int dt = 0;
            if (p.none) {
                if (had_tile) dt = -1;
            } else if (!had_tile) {
                dt = 1;
                if (tiles_before == 0 && first_fmt.empty() && !vector) first_fmt = p.fmt;
            }
            changes.push_back({key_of(p.z, p.x, p.y), !had_tile && !had_none, dt});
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
        for (const KeyChange& c : changes) key_changed_locked(*s, c.k, c.new_key, c.dtile);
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

// the `who` rule (one page saves from a set at a time) and the area of a request:
// code 0 = taken (who / act_ms set; take false: only tested), else the refusal;
// check(a) may refuse first (400); *prev: the area's who / act_ms before
struct Taken { std::string who; int64_t act_ms = 0, now = 0; };
template <typename F>
Reply take_area(const std::string& set, int64_t area_id, const std::string& who, F&& check, SetP* sp, Area* copy,
                bool take = true, Taken* prev = nullptr) {
    std::lock_guard<std::mutex> lk(g_mu);
    SetP s = find_locked(set);
    Area* a = s && s->usable && s->managed ? area_locked(*s, area_id) : nullptr;
    const int64_t now = steady_ms();
    if (!s || !s->usable) return text(404, "no such map set");
    if (!s->managed) return text(404, "this map set is a file: nothing to save");
    if (!a) return text(404, "no such area");
    if (Reply r = check(*s, *a); r.code) return r;
    for (const auto& b : s->areas)
        if (now - b.act_ms < ACTIVE_MS && !b.who.empty() && b.who != who) return text(409, "another page is saving from this map set");
    if (prev) *prev = Taken{a->who, a->act_ms, now};
    if (take) {
        if (!(now - a->act_ms < ACTIVE_MS)) g_dirty.store(true);
        a->who = who;
        a->act_ms = now;
    }
    *sp = s;
    *copy = *a;
    Reply ok;
    ok.code = 0;
    return ok;
}

// --- a batch of tiles (writer; section 9.5) ---------------------------------------------------
// Records z (1 byte), x, y, len (4 bytes each, big-endian), then len bytes
// (len 0 = the no-tile mark). Every check before the transaction; one
// transaction; 204 only after its COMMIT. A refusal names the record (from 1).
std::atomic<int> g_batches{0};   // bodies in flight: being received, queued or stored

void process_batch(const std::string& set, int64_t area_id, const std::string& who, const std::string& body, const Done& done) {
    struct Rec { int z; uint32_t x, y; size_t off, len; const char* fmt; };
    std::vector<Rec> recs;
    SetP s;
    Area a;
    Taken taken;
    bool vector = false;
    // the `who` test first; the area is taken (who / act_ms) only when every record
    // passed and there is room: a refused batch changes nothing
    auto fmt_check = [&](const Set& st, const Area&) {
        vector = st.fmt == "pbf";
        Reply r;
        r.code = 0;
        return r;
    };
    Reply ref = take_area(set, area_id, who, fmt_check, &s, &a, false);
    if (ref.code == 404) {
        // (a file set: never written - 403 as for a single post)
        std::lock_guard<std::mutex> lk(g_mu);
        SetP f = find_locked(set);
        if (f && f->usable && !f->managed) ref = text(403, "this map set is a file: read only");
    }
    if (ref.code) return done(std::move(ref));
    auto rn = [](size_t i) { return "record " + std::to_string(i + 1) + ": "; };
    auto be32 = [&](size_t o) {
        return (uint32_t(uint8_t(body[o])) << 24) | (uint32_t(uint8_t(body[o + 1])) << 16) | (uint32_t(uint8_t(body[o + 2])) << 8) |
               uint32_t(uint8_t(body[o + 3]));
    };
    if (body.empty()) return done(text(400, "an empty batch"));
    for (size_t o = 0; o < body.size();) {
        const size_t i = recs.size();
        if (i >= static_cast<size_t>(OFFMAP_MAX_BATCH_RECORDS))
            return done(text(400, rn(i) + "more than " + std::to_string(OFFMAP_MAX_BATCH_RECORDS) + " tiles in one batch"));
        if (body.size() - o < 13) return done(text(400, rn(i) + "cut short"));
        Rec r;
        r.z = uint8_t(body[o]);
        r.x = be32(o + 1);
        r.y = be32(o + 5);
        const uint32_t len = be32(o + 9);
        o += 13;
        if (r.z > MAXZ || r.x >= (uint64_t(1) << r.z) || r.y >= (uint64_t(1) << r.z)) return done(text(400, rn(i) + "not a tile address"));
        if (len > body.size() - o) return done(text(400, rn(i) + "cut short"));
        if (int64_t(len) > OFFMAP_MAX_TILE_BYTES)
            return done(text(413, rn(i) + "the tile is larger than " + std::to_string(OFFMAP_MAX_TILE_BYTES) + " bytes"));
        r.off = o;
        r.len = len;
        r.fmt = len ? sniff(std::string_view(body).substr(o, len)) : nullptr;
        o += len;
        if (len && !r.fmt) return done(text(415, rn(i) + (vector ? "not a gzip'd vector tile" : "not a PNG, JPEG or WebP image")));
        if (len) {
            Set probe;
            probe.fmt = vector ? "pbf" : "png";
            if (const std::string k = kind_refusal(probe, r.fmt); !k.empty()) return done(text(415, rn(i) + k));
        }
        if (!a.covers(r.z, r.x, r.y))
            return done(text(409, rn(i) + "the tile " + std::to_string(r.z) + "/" + std::to_string(r.x) + "/" + std::to_string(r.y) +
                                      " is not in that area"));
        recs.push_back(r);
    }
    // the reserve against what is announced (rule 12): the whole batch, as process_posts counts posts
    int64_t all = 0;
    for (const Rec& r : recs) all += post_cost(r.len);
    int64_t fr = free_bytes(true) - up_pending();
    int64_t debt = wal_files_bytes();
    if (fr - debt - all < OFFMAP_FREE_RESERVE) {
        debt = wal_backlog();
        fr = free_bytes(true) - up_pending();
    }
    fr -= debt;
    if (fr - all < OFFMAP_FREE_RESERVE)
        return done(text(507, "not enough free space for the batch (" + fmt_mb(std::max<int64_t>(fr, 0)) + " free, keeping " +
                                  fmt_mb(OFFMAP_FREE_RESERVE) + ")"));
    auto wit = g_wdb.find(set);
    if (wit == g_wdb.end() || !wit->second) return done(text(404, "no such map set"));
    {
        Taken prev;
        SetP s2;
        Area a2;
        if (Reply r2 = take_area(set, area_id, who, fmt_check, &s2, &a2, true, &prev); r2.code) return done(std::move(r2));
        if (s2 != s) return done(text(503, "the store is busy: try again"));
        taken = prev;
    }
    Db& d = *wit->second;
    d.limit(WRITE_LIMIT_MS);
    std::vector<KeyChange> changes;
    std::string first_fmt;
    int64_t tiles_before;
    bool known;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        known = s->tiles_known;
        tiles_before = s->tiles;
    }
    bool ok = d.exec("BEGIN IMMEDIATE");
    if (ok && !known && !vector) {
        const int e = tiles_empty(d);
        ok = e >= 0;
        tiles_before = e == 1 ? 0 : 1;
    }
    for (const Rec& r : recs) {
        if (!ok) break;
        bool had_tile = false, had_none = false;
        if (!store_one(d, r.z, r.x, r.y, r.len == 0, std::string_view(body).substr(r.off, r.len), &had_tile, &had_none)) { ok = false; break; }
        int dt = 0;
        if (r.len == 0) {
            if (had_tile) dt = -1;
        } else if (!had_tile) {
            dt = 1;
            if (tiles_before == 0 && first_fmt.empty() && !vector) first_fmt = r.fmt;
        }
        changes.push_back({key_of(r.z, r.x, r.y), !had_tile && !had_none, dt});
    }
    if (ok && !first_fmt.empty()) ok = meta_put(d, "format", first_fmt);
    if (ok) ok = d.exec("COMMIT");
    if (!ok) {
        const std::string e = d.err();
        const bool full = sqlite3_extended_errcode(d.db) == SQLITE_FULL;
        d.exec("ROLLBACK");
        d.limit(0);
        warn_throttled("storing a batch in " + set + " failed: " + e);
        {
            // nothing stored: the area as it was before the take
            std::lock_guard<std::mutex> lk(g_mu);
            if (SetP cur = find_locked(set); cur && cur == s)
                if (Area* ap = area_locked(*s, area_id); ap && ap->who == who && ap->act_ms == taken.now) {
                    ap->who = taken.who;
                    ap->act_ms = taken.act_ms;
                }
        }
        return done(text(full ? 507 : 503, full ? "the drive is full" : "the store is busy: try again"));
    }
    d.limit(0);
    {
        const int64_t now = steady_ms();
        std::lock_guard<std::mutex> lk(g_mu);
        if (SetP cur = find_locked(set); cur && cur == s) {
            for (const KeyChange& c : changes) key_changed_locked(*s, c.k, c.new_key, c.dtile);
            if (!first_fmt.empty()) s->fmt = first_fmt;
            if (Area* ap = area_locked(*s, area_id)) ap->act_ms = now;
            s->last_write_ms = now;
            s->ckpt_due = true;
            g_dirty.store(true);
        }
    }
    Reply r = text(204, "");
    done(std::move(r));
}

// --- a count / collection slice that failed (writer; section 10) ----------------------------
// A set set aside: listed, not usable, the reason shown; its connections closed, its
// collections dropped. Its file is looked at again only when its size or time changes
// (scan_folder), so nothing is tried again in a loop. Deleting the set from the page works.
void set_aside(const SetP& s, const std::string& why) {
    pool_purge(s->id);
    if (auto it = g_wdb.find(s->id); it != g_wdb.end()) g_wdb.erase(it);   // (closed: its -wal checkpointed if it can be)
    g_gc.erase(std::remove_if(g_gc.begin(), g_gc.end(), [&](const Gc& g) { return g.id == s->id; }), g_gc.end());
    g_trouble.erase("c" + s->id);
    g_trouble.erase("g" + s->id);
    const int64_t sz = file_size(s->path), mt = fs_mtime_ms(s->path);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s->managed = false;
        s->usable = false;
        s->areas.clear();
        s->fmt = "";
        s->why = why;
        s->fsize = sz;
        s->fmtime = mt;
    }
    g_dirty.store(true);
    std::cerr << "Offline maps: " << L(s->id) << " set aside - " << L(why) << std::endl;
}
// a slice of `what` ("c" count, "g" collection) failed: tried again after a wait (500 ms,
// doubled each time); the SLICE_TRIES-th failure, or one that can never pass (permanent:
// the file's keys break the walk), sets the set aside
void slice_failed(const SetP& s, const char* what, const std::string& err, bool permanent) {
    Trouble& t = g_trouble[what + s->id];
    t.fails++;
    const std::string doing = what[0] == 'c' ? "counting the tiles" : "removing a deleted area's tiles";
    if (permanent || t.fails >= SLICE_TRIES) {
        set_aside(s, "damaged: " + doing + " failed" + (permanent ? "" : " " + std::to_string(t.fails) + " times") + " (" +
                         clean_text(err, 160) + ")");
        return;
    }
    t.until = steady_ms() + (SLICE_BACKOFF_MS << (t.fails - 1));
    warn_throttled(doing + " of " + s->id + " failed: " + err + " - tried again in " +
                   std::to_string(SLICE_BACKOFF_MS << (t.fails - 1)) + " ms");
}
// a slice of `what` passed: its failures forgotten
void slice_ok(const std::string& id, const char* what) {
    if (!g_trouble.empty()) g_trouble.erase(what + id);
}
// how long `what` of a set still waits after a failure (0: it may go now)
int64_t slice_wait(const std::string& id, const char* what, int64_t now) {
    auto it = g_trouble.find(what + id);
    return it == g_trouble.end() ? 0 : std::max<int64_t>(0, it->second.until - now);
}
// the key columns of a row: all three whole numbers (a hand-made file may hold text
// or real numbers there - the walks then stop: a cursor must strictly increase)
bool int_key(sqlite3_stmt* q, int first, int n) {
    for (int i = first; i < first + n; i++)
        if (sqlite3_column_type(q, i) != SQLITE_INTEGER) return false;
    return true;
}
const char* const BAD_KEYS = "its key table holds a key that is not three whole numbers in order";

// --- deletion in slices (writer) --------------------------------------------------------
// Up to `want` keys of table t from the job's read position (advanced past them);
// false: a statement failed (the position is where it was before it), or (*bad set)
// the file's keys would not let the position strictly increase - every step
// below moves the position past the last key read, so each walk ends
// (Db::prep caches a statement by the text's address: string literals only)
#define GC_WHOLE_SQL(T) "SELECT zoom_level, tile_column, tile_row FROM " T \
    " WHERE (zoom_level, tile_column, tile_row) > (?1, ?2, ?3) ORDER BY zoom_level, tile_column, tile_row LIMIT ?4"
#define GC_COL_SQL(T) "SELECT tile_column, tile_row FROM " T \
    " WHERE zoom_level=?1 AND tile_column=?2 AND tile_row BETWEEN ?3 AND ?4 ORDER BY tile_row LIMIT ?5"
#define GC_RANGE_SQL(T) "SELECT tile_column, tile_row FROM " T \
    " WHERE zoom_level=?1 AND (tile_column, tile_row) >= (?2, ?3) AND tile_column <= ?4" \
    " AND tile_row BETWEEN ?5 AND ?6 ORDER BY tile_column, tile_row LIMIT ?7"
const char* const GC_WHOLE[2] = {GC_WHOLE_SQL("tiles"), GC_WHOLE_SQL("kraken_none")};
const char* const GC_COL[2] = {GC_COL_SQL("tiles"), GC_COL_SQL("kraken_none")};
const char* const GC_RANGE[2] = {GC_RANGE_SQL("tiles"), GC_RANGE_SQL("kraken_none")};
#undef GC_WHOLE_SQL
#undef GC_COL_SQL
#undef GC_RANGE_SQL
bool gc_read(Db& d, Gc& g, size_t want, int64_t until, std::vector<uint64_t>* out, bool* bad) {
    if (g.whole) {
        Q q(d.prep(GC_WHOLE[g.tbl]));
        if (!q) return false;
        sqlite3_bind_int64(q.s, 1, g.wz); sqlite3_bind_int64(q.s, 2, g.cx); sqlite3_bind_int64(q.s, 3, g.crow);
        sqlite3_bind_int64(q.s, 4, static_cast<int64_t>(want));
        size_t n = 0;
        int rc;
        while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) {
            n++;
            const int64_t z = sqlite3_column_int64(q.s, 0), x = sqlite3_column_int64(q.s, 1), row = sqlite3_column_int64(q.s, 2);
            if (!int_key(q.s, 0, 3) || std::make_tuple(z, x, row) <= std::make_tuple(g.wz, g.cx, g.crow)) { *bad = true; return false; }
            g.wz = z; g.cx = x; g.crow = row;
            if (z < 0 || z > MAXZ) continue;
            const int64_t m = int64_t(1) << z;
            if (x < 0 || x >= m || row < 0 || row >= m) continue;   // nothing a page can ask for: left alone
            out->push_back(key_of(int(z), uint32_t(x), tms(int(z), uint32_t(row))));
        }
        if (rc != SQLITE_DONE) return false;
        if (n < want) { g.tbl++; g.wz = -1; g.cx = 0; g.crow = 0; }
        return true;
    }
    std::vector<RectL> rs;
    // (one statement at least, however late the slice starts: every slice makes progress)
    for (bool first = true; out->size() < want && g.tbl < 2 && (first || steady_ms() < until);) {
        if (g.l < g.del.r.zmin) g.l = g.del.r.zmin;
        if (g.l > g.del.r.z) { g.tbl++; g.l = g.del.r.zmin; g.ri = 0; g.fresh = true; continue; }
        level_rects(g.del, g.l, &rs);
        if (g.ri >= rs.size()) { g.l++; g.ri = 0; g.fresh = true; continue; }
        const RectL& r = rs[g.ri];
        const int64_t r0 = tms(g.l, r.y1), r1 = tms(g.l, r.y0);
        if (g.fresh) { g.cx = r.x0; g.crow = r0; g.fresh = false; }
        if (g.cx > int64_t(r.x1)) { g.ri++; g.fresh = true; continue; }
        first = false;
        const int64_t lim = static_cast<int64_t>(want - out->size());
        int64_t n = 0, lc = g.cx, lr = g.crow - 1;
        int rc;
        const int L = g.l;
        if (by_column(r, L)) {
            Q q(d.prep(GC_COL[g.tbl]));
            if (!q) return false;
            sqlite3_bind_int(q.s, 1, L); sqlite3_bind_int64(q.s, 2, g.cx); sqlite3_bind_int64(q.s, 3, g.crow);
            sqlite3_bind_int64(q.s, 4, r1); sqlite3_bind_int64(q.s, 5, lim);
            while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) {
                n++;
                const int64_t prev = lr;
                lr = sqlite3_column_int64(q.s, 1);
                if (!int_key(q.s, 0, 2) || lr <= prev || lr > r1) { *bad = true; return false; }
                out->push_back(key_of(L, uint32_t(g.cx), tms(L, uint32_t(lr))));
            }
            if (rc != SQLITE_DONE) return false;
            if (n < lim) { g.cx++; g.crow = r0; }
            else g.crow = lr + 1;
        } else {
            Q q(d.prep(GC_RANGE[g.tbl]));
            if (!q) return false;
            sqlite3_bind_int(q.s, 1, L); sqlite3_bind_int64(q.s, 2, g.cx); sqlite3_bind_int64(q.s, 3, g.crow);
            sqlite3_bind_int64(q.s, 4, r.x1); sqlite3_bind_int64(q.s, 5, r0); sqlite3_bind_int64(q.s, 6, r1);
            sqlite3_bind_int64(q.s, 7, lim);
            int64_t pc = g.cx, pr = g.crow - 1;
            while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) {
                n++;
                lc = sqlite3_column_int64(q.s, 0);
                lr = sqlite3_column_int64(q.s, 1);
                if (!int_key(q.s, 0, 2) || std::make_pair(lc, lr) <= std::make_pair(pc, pr) || lc > int64_t(r.x1) || lr < r0 || lr > r1) {
                    *bad = true;
                    return false;
                }
                pc = lc; pr = lr;
                out->push_back(key_of(L, uint32_t(lc), tms(L, uint32_t(lr))));
            }
            if (rc != SQLITE_DONE) return false;
            if (n < lim) { g.cx = int64_t(r.x1) + 1; }
            else { g.cx = lc; g.crow = lr + 1; }
        }
    }
    return true;
}

// One slice of the first collection whose set is not waiting after a failure.
// Returns how long the writer may rest: 0 (more now), the ms until a waiting one may
// go again, or -1 (no collection queued).
int64_t gc_step() {
    if (g_gc.empty()) return -1;
    const int64_t now0 = steady_ms();
    int64_t rest = -1;
    auto git = g_gc.begin();
    for (; git != g_gc.end(); ++git) {
        const int64_t w = slice_wait(git->id, "g", now0);
        if (w == 0) break;
        rest = rest < 0 ? w : std::min(rest, w);
    }
    if (git == g_gc.end()) return rest;
    Gc& g = *git;
    std::vector<std::pair<int64_t, Shape>> cur;
    SetP set;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(g.id);
        if (s && s->gen == g.gen && s->managed) {
            set = s;
            for (auto& a : s->areas) cur.push_back({a.id, a.shape()});
        }
    }
    auto wit = g_wdb.find(g.id);
    if (!set || wit == g_wdb.end()) { g_gc.erase(git); return 0; }
    Db& d = *wit->second;
    const int64_t until = steady_ms() + GC_SLICE_MS;
    if (g.vacuum) {
        // the freed pages back to the drive, a few thousand at a time; ends when
        // nothing is left or a step freed nothing (a file without auto_vacuum)
        d.limit(WRITE_LIMIT_MS);
        d.exec("PRAGMA incremental_vacuum(2000)");
        int64_t fl = 0;
        {
            Q q(d.prep("PRAGMA freelist_count"));
            if (q && sqlite3_step(q.s) == SQLITE_ROW) fl = sqlite3_column_int64(q.s, 0);
        }
        d.limit(0);
        const bool progress = g.last_free < 0 || fl < g.last_free;
        g.last_free = fl;
        if (fl == 0 || !progress) g_gc.erase(git);
        else g_dirty.store(true);
        return 0;
    }
    // the areas that can share a tile with the deleted one: each tested once (an
    // area added meanwhile when first seen), a slice's time at most; only these
    // are tested against the keys
    std::vector<Shape> test;
    bool tested = false;
    for (auto& [id, sh] : cur) {
        if (g.whole) { test.push_back(sh); continue; }
        auto it = g.ovl.find(id);
        if (it == g.ovl.end()) {
            if (tested && steady_ms() >= until) { g_dirty.store(true); return 0; }   // (the rest next slice; one at least)
            tested = true;
            it = g.ovl.emplace(id, shapes_overlap(g.del, sh)).first;
        }
        if (it->second) test.push_back(sh);
    }
    d.limit(WRITE_LIMIT_MS);
    bool ok = d.exec("BEGIN IMMEDIATE");
    const Gc saved = g;   // (the read position goes back if the slice fails)
    std::vector<uint64_t> keys, gone_tiles;
    bool bad = false;
    if (ok) ok = gc_read(d, g, GC_CHUNK, until, &keys, &bad);
    int64_t gone = 0;
    for (size_t i = 0; ok && i < keys.size(); i++) {
        const uint64_t k = keys[i];
        const int z = key_z(k);
        const uint32_t x = key_x(k), y = key_y(k);
        bool cov = false;
        for (const Shape& r : test) if (covers(r, z, x, y)) { cov = true; break; }
        if (cov) continue;   // an area covers it (one added meanwhile too): it stays
        bool any = false;
        for (const char* sql : {"DELETE FROM tiles WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3",
                                "DELETE FROM kraken_none WHERE zoom_level=?1 AND tile_column=?2 AND tile_row=?3"}) {
            Q q(d.prep(sql));
            if (!q) { ok = false; break; }
            sqlite3_bind_int(q.s, 1, z); sqlite3_bind_int64(q.s, 2, x); sqlite3_bind_int64(q.s, 3, tms(z, y));
            if (sqlite3_step(q.s) != SQLITE_DONE) { ok = false; break; }
            if (sqlite3_changes(d.db) > 0) {
                any = true;
                if (sql[12] == 't') gone_tiles.push_back(k);
            }
        }
        if (any) gone++;
    }
    const bool last = ok && g.tbl >= 2;
    // kraken_gc ("may hold tiles no area covers") is set in the transaction that
    // removes an area row and cleared only with the last slice of the last
    // deletion queued for this file (rule 11: several deletions, one flag)
    bool others = false;
    for (const Gc& o : g_gc)
        if (&o != &g && o.id == g.id && !o.vacuum && !o.scanned) others = true;
    if (ok && last && !others) ok = meta_del(d, "kraken_gc");
    if (ok) ok = d.exec("COMMIT");
    if (!ok) {
        const std::string e = bad ? std::string(BAD_KEYS) : d.err();
        d.exec("ROLLBACK");
        d.limit(0);
        g = saved;
        slice_failed(set, "g", e, bad);   // (tried again after a wait, or the set is set aside)
        return 0;
    }
    d.limit(0);
    slice_ok(g.id, "g");
    g.gone += gone;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (SetP s = find_locked(g.id); s && s->gen == g.gen) {
            for (uint64_t k : gone_tiles) key_changed_locked(*s, k, false, -1);
            if (!gone_tiles.empty() || last) {
                s->last_write_ms = steady_ms();
                s->ckpt_due = true;
            }
        }
    }
    g_dirty.store(true);
    if (last) {
        g.scanned = true;
        g.vacuum = true;
        int64_t n_ovl = 0;
        for (auto& [id, o] : g.ovl) n_ovl += o;
        std::cout << "Offline maps: " << L(g.id) << ": " << (g.whole ? "tiles no area covers" : "the deleted area's tiles")
                  << " removed (" << g.gone << " tiles" << (g.whole ? "" : ", " + std::to_string(n_ovl) + " other areas overlap it") << ")"
                  << std::endl;
    }
    return 0;
}

// --- counting in slices (writer; section 10) ---------------------------------------------------
// The set with the least to count (the smallest file) among those with something not
// counted and not waiting after a failure: its areas' `done` by 64-column chunks,
// then its `tiles` by COUNT_STEP keys in key order, a slice's time at most. The tiles
// walk's cursor strictly increases (a key read must be three whole numbers past it),
// and `tiles` never exceeds the rows the file's bytes can hold - or the set is set
// aside. A failed statement is tried again after a wait (slice_failed). Returns how
// long the writer may rest: 0 (more now), the ms until a waiting set may go, -1 (none).
int64_t count_step() {
    SetP s;
    int64_t aid = -1;
    Shape sh;
    int l = 0;
    size_t ri = 0;
    uint32_t x = 0;
    TileCur tc;
    int64_t rest = -1;
    {
        const int64_t now = steady_ms();
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& c : g_sets) {
            if (!set_counting(*c) || !g_wdb.count(c->id)) continue;
            if (const int64_t w = slice_wait(c->id, "c", now); w > 0) { rest = rest < 0 ? w : std::min(rest, w); continue; }
            if (!s || c->fsize < s->fsize) s = c;
        }
        if (s) {
            for (auto& a : s->areas)
                if (!a.counted()) { aid = a.id; sh = a.shape(); l = a.count_l; ri = a.count_ri; x = a.count_x; break; }
            tc = s->tcur;
        }
    }
    if (!s) return rest;
    Db& d = *g_wdb[s->id];
    const int64_t until = steady_ms() + COUNT_SLICE_MS;
    std::vector<RectL> rs;
    bool failed = false, bad = false;
    std::string why;
    for (bool first = true; (first || steady_ms() < until) && !failed; first = false) {   // (one step at least)
        if (aid >= 0) {
            int64_t n = 0;
            if (l > sh.r.z) break;   // (just counted: the next slice takes the next one)
            level_rects(sh, l, &rs);
            if (ri >= rs.size()) { l++; ri = 0; x = 0; }
            else {
                const RectL& q = rs[ri];
                const uint32_t x0 = std::max(x, q.x0);
                const uint32_t x1 = static_cast<uint32_t>(std::min<int64_t>(int64_t(x0) + COUNT_COLS - 1, q.x1));
                d.limit(SCAN_LIMIT_MS);
                n = count_rect(d, l, RectL{x0, x1, q.y0, q.y1});
                d.limit(0);
                if (n < 0) { failed = true; break; }
                if (x1 >= q.x1) { ri++; x = 0; }
                else x = x1 + 1;
                if (ri >= rs.size()) { l++; ri = 0; x = 0; }   // (the level done: the cursor at the next one)
            }
            std::lock_guard<std::mutex> lk(g_mu);
            if (find_locked(s->id) != s) return 0;
            Area* a = area_locked(*s, aid);
            if (!a) return 0;   // deleted meanwhile
            a->done = std::min(a->done + n, a->total);
            a->count_l = l > sh.r.z ? MAXZ + 1 : l;
            a->count_ri = ri;
            a->count_x = x;
            g_dirty.store(true);
            if (a->counted()) break;
            continue;
        }
        // the tiles table: the key COUNT_STEP keys on, or the rest
        int64_t n = -1;
        TileCur next = tc;
        bool end = false;
        d.limit(SCAN_LIMIT_MS);
        {
            Q q(d.prep("SELECT zoom_level, tile_column, tile_row FROM tiles WHERE (zoom_level, tile_column, tile_row) >= (?1, ?2, ?3)"
                       " ORDER BY zoom_level, tile_column, tile_row LIMIT 1 OFFSET ?4"));
            if (q) {
                sqlite3_bind_int64(q.s, 1, tc.z); sqlite3_bind_int64(q.s, 2, tc.x); sqlite3_bind_int64(q.s, 3, tc.row);
                sqlite3_bind_int64(q.s, 4, COUNT_STEP);
                const int rc = sqlite3_step(q.s);
                if (rc == SQLITE_ROW) {
                    n = COUNT_STEP;
                    next = TileCur{sqlite3_column_int64(q.s, 0), sqlite3_column_int64(q.s, 1), sqlite3_column_int64(q.s, 2)};
                    // (the walk's progress: the next cursor past this one, whole numbers)
                    if (!int_key(q.s, 0, 3) || std::make_tuple(next.z, next.x, next.row) <= std::make_tuple(tc.z, tc.x, tc.row)) {
                        n = -1;
                        bad = true;
                        why = BAD_KEYS;
                    }
                } else if (rc == SQLITE_DONE) end = true;
            }
        }
        if (end) {
            Q q(d.prep("SELECT COUNT(*) FROM tiles WHERE (zoom_level, tile_column, tile_row) >= (?1, ?2, ?3)"));
            if (q) {
                sqlite3_bind_int64(q.s, 1, tc.z); sqlite3_bind_int64(q.s, 2, tc.x); sqlite3_bind_int64(q.s, 3, tc.row);
                if (sqlite3_step(q.s) == SQLITE_ROW) n = sqlite3_column_int64(q.s, 0);
            }
        }
        d.limit(0);
        if (n < 0) { failed = true; break; }
        std::lock_guard<std::mutex> lk(g_mu);
        if (find_locked(s->id) != s) return 0;
        // (no row is smaller than a byte: more rows than the file's bytes = a walk gone wrong)
        if (s->tiles + n > file_size(s->path) + file_size(s->path + "-wal")) {
            failed = bad = true;
            why = "its tiles table counts more rows than its size can hold";
            break;
        }
        s->tiles += n;
        g_dirty.store(true);
        if (end) { s->tiles_known = true; break; }
        s->tcur = tc = next;
    }
    if (failed) {
        slice_failed(s, "c", bad ? why : d.err(), bad);   // (tried again after a wait, or the set is set aside)
        return 0;
    }
    slice_ok(s->id, "c");
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (find_locked(s->id) == s && !set_counting(*s))
            std::cout << "Offline maps: " << L(s->id) << " counted (" << s->tiles << " tiles)" << std::endl;
    }
    return 0;
}

// --- commands (writer) --------------------------------------------------------------------
struct AddCmd {
    Ack ack;
    std::string id, name, attr, bg;
    bool light = false;
    bool vector = false;          // set.fmt "pbf": a vector set (its file's kind must agree)
    std::string schema, json;     // a vector set's, used when its file is made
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
                          "zmin INTEGER, x0 INTEGER, y0 INTEGER, x1 INTEGER, y1 INTEGER, created_ms INTEGER, "
                          "cells TEXT NOT NULL DEFAULT '', src TEXT NOT NULL DEFAULT '', date TEXT NOT NULL DEFAULT '')") &&
                  d->exec("CREATE TABLE kraken_none (zoom_level integer, tile_column integer, tile_row integer, "
                          "PRIMARY KEY (zoom_level, tile_column, tile_row)) WITHOUT ROWID") &&
                  meta_put(*d, "name", c.name) && meta_put(*d, "format", c.vector ? "pbf" : "png") && meta_put(*d, "type", "baselayer") &&
                  // a vector set of OpenStreetMap data: the notice a copy of the file must carry (section 9.4)
                  meta_put(*d, "attribution", c.vector && c.attr == OSM_CREDIT ? std::string(OSM_CREDIT_FILE) : c.attr) &&
                  (!c.vector || c.schema.empty() || meta_put(*d, "kraken_schema", c.schema)) &&
                  (!c.vector || c.json.empty() || meta_put(*d, "json", c.json)) &&
                  meta_put(*d, "kraken_offmap", "1") &&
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
    // no journal of an earlier file of this name may meet the new one (rule 8):
    // removed (and the removal made durable) before the new file is in place
    if (!remove_journals(path)) {
        fs::remove(tmp, ec);
        return "can't create the file: an old journal of " + file + " can't be removed";
    }
    fs_fsync_dir(dir_path());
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
            if (why.empty() && (s->fmt == "pbf") != c.vector)
                why = s->fmt == "pbf" ? "this map holds vector tiles: an area of images can't be added to it"
                                      : "this map holds images (PNG / JPEG / WebP): a vector area can't be added to it";
            for (auto& a : s->areas)
                if (why.empty() && same_shape(a.shape(), c.area.shape())) why = "this area is saved already (" + a.name + ")";
        } else if (g_sets.size() >= static_cast<size_t>(OFFMAP_MAX_SETS)) {
            why = "the receiver holds " + std::to_string(OFFMAP_MAX_SETS) + " maps, the most it keeps: delete one first";
        }
    }
    if (!why.empty()) return answer(ack, why);
    const int64_t fr = free_bytes(true) - up_pending();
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
        classify(path, ns.get(), c.id);   // (the same first look as any file)
        if (!ns->cls_managed || !open_managed(path, ns.get(), &w, &gc, &err)) {
            std::error_code ec;
            fs::remove(path, ec);
            return answer(ack, "can't open the new file: " + (err.empty() ? ns->cls_why : err));
        }
        ns->id = c.id;
        ns->file = c.id + ".mbtiles";
        ns->path = path;
        ns->fsize = file_size(path);
        ns->fmtime = fs_mtime_ms(path);
        ns->gen = g_gen.fetch_add(1);
        ns->usable = true;
        ns->tiles = 0;            // (made just now: empty, nothing to count)
        ns->tiles_known = true;
        ns->tcur = TileCur{};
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
    rects.push_back(c.area.r);   // (a cells area: its box)
    c.area.created_ms = epoch_ms();
    bool ok = d.exec("BEGIN IMMEDIATE");
    if (ok) {
        Q q(d.prep("INSERT INTO kraken_areas(name, z, zmin, x0, y0, x1, y1, created_ms, cells, src, date) "
                   "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)"));
        ok = (bool)q;
        if (ok) {
            const Rect& r = c.area.r;
            sqlite3_bind_text(q.s, 1, c.area.name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(q.s, 2, r.z); sqlite3_bind_int(q.s, 3, r.zmin);
            sqlite3_bind_int64(q.s, 4, r.x0); sqlite3_bind_int64(q.s, 5, r.y0);
            sqlite3_bind_int64(q.s, 6, r.x1); sqlite3_bind_int64(q.s, 7, r.y1);
            sqlite3_bind_int64(q.s, 8, c.area.created_ms);
            const std::string cs = c.area.cov ? cells_text(c.area.cov->cells) : std::string();
            sqlite3_bind_text(q.s, 9, cs.c_str(), static_cast<int>(cs.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(q.s, 10, c.area.src.c_str(), static_cast<int>(c.area.src.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(q.s, 11, c.area.date.c_str(), static_cast<int>(c.area.date.size()), SQLITE_TRANSIENT);
            ok = sqlite3_step(q.s) == SQLITE_DONE;
            c.area.id = sqlite3_last_insert_rowid(d.db);
        }
    }
    if (ok) ok = meta_extent(d, rects);
    const int64_t done = ok ? count_done(d, c.area.shape()) : -1;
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
    // a collection's overlap answers are per area id: none may outlive the area it was for
    for (Gc& g : g_gc)
        if (g.id == c.id) g.ovl.erase(c.area.id);
    answer(ack);
}

void delete_set(const SetP& s) {
    drop_set(s);   // (closing the write connection checkpoints and drops the -wal)
    remove_file_set(s->path);   // the main file first, then its journals (a file that stays: retried, not listed)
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
    std::vector<Rect> rest_r;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& a : s->areas) if (a.id != area.id) rest_r.push_back(a.r);
    }
    // the row and the mark only: the area's tiles are collected afterwards, in slices
    // (gc_step), tested against the areas that can overlap it - they stay served until then
    bool ok = d.exec("BEGIN IMMEDIATE");
    if (ok) {
        Q q(d.prep("DELETE FROM kraken_areas WHERE id=?1"));
        ok = (bool)q;
        if (ok) { sqlite3_bind_int64(q.s, 1, area.id); ok = sqlite3_step(q.s) == SQLITE_DONE; }
    }
    if (ok) ok = meta_put(d, "kraken_gc", "1");
    if (ok) ok = meta_extent(d, rest_r);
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
    std::cout << "Offline maps: " << L(s->id) << ": area " << area.id << " deleted (its tiles are removed in the background)" << std::endl;
    for (Gc& o : g_gc)
        if (o.id == s->id) o.ovl.erase(area.id);   // (an answer for an id no area has any more)
    Gc g;
    g.id = s->id;
    g.gen = s->gen;
    g.del = area.shape();
    g_gc.push_back(std::move(g));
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
                g_qcv.wait_for(lk, std::chrono::milliseconds(g_rest_ms), [] { return !g_q.empty() || g_stop; });
            if (g_q.empty() && g_stop) break;
            if (!g_q.empty()) {
                if (g_q.front().post) {
                    while (!g_q.empty() && g_q.front().post && batch.size() < POST_BATCH) {
                        g_post_bytes_queued -= std::min<uint64_t>(g_post_bytes_queued, g_q.front().p.body.size());
                        batch.push_back(std::move(g_q.front()));
                        g_q.pop_front();
                        g_posts_queued--;
                    }
                } else {
                    batch.push_back(std::move(g_q.front()));
                    g_q.pop_front();
                    g_jobs_queued--;
                }
            }
        }
        // nothing may leave the writer thread (a file name, an allocation): logged, the loop goes on
        try {
            if (!batch.empty()) {
                if (batch[0].post) process_posts(batch);
                else batch[0].fn();
            }
            const int64_t gw = gc_step(), cw = count_step();
            // (the next wait: none while a slice is due; else until a set waiting after a failure may go, 200 ms at most)
            int64_t rest = 200;
            for (const int64_t w : {gw, cw})
                if (w >= 0) rest = std::min(rest, w);
            g_rest_ms = rest;
            const int64_t now = steady_ms();
            if (now - last_hk >= 100) { housekeeping(); last_hk = now; }
        } catch (const std::exception& e) {
            warn_throttled(std::string("the store's thread: ") + e.what());
        } catch (...) {
            warn_throttled("the store's thread: an unknown error");
        }
    }
    if (g_dirty.load()) publish(nullptr);
    // a clean stop: every file back to journal_mode=DELETE (no -wal / -shm needed by a
    // copy), then the counts row of a set fully counted, as the file's last change (section 10; open_managed takes it out before any write)
    for (auto& [id, d] : g_wdb) {
        if (!d || !d->db) continue;
        d->limit(WRITE_LIMIT_MS);
        sqlite3_wal_checkpoint_v2(d->db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
        // another connection committed to the file (or checkpointed it) since the open: the
        // counts may not be the file's - no row, the next start counts (section 10)
        const bool foreign = data_version(*d) != d->dv || d->dv < 0;
        if (foreign) std::cout << "Offline maps: " << L(id) << " was changed by another program while open: counted at the next start" << std::endl;
        bool del_mode = false;
        {
            Q q(d->prep("PRAGMA journal_mode=DELETE"));
            del_mode = q && sqlite3_step(q.s) == SQLITE_ROW && sqlite3_column_text(q.s, 0) &&
                       std::string(reinterpret_cast<const char*>(sqlite3_column_text(q.s, 0))) == "delete";
        }
        const int64_t dv_del = data_version(*d);   // (the switch itself moves it: the new base)
        Set tmp;
        bool eligible = false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            // (a deletion still collecting is fine: its kraken_gc mark stays, and the pass
            // after the start subtracts what it removes from these counts)
            SetP s = find_locked(id);
            if (s && s->managed && s->usable && !set_counting(*s)) {
                eligible = true;
                tmp.path = s->path; tmp.tiles = s->tiles; tmp.areas = s->areas;
            }
        }
        const int64_t c0 = eligible && del_mode && !foreign ? header_counter(tmp.path) : -1;
        if (c0 >= 0) {
            const std::string path = tmp.path;
            const std::string row = counts_text(tmp, (c0 + 1) & 0xFFFFFFFF);
            // (with the write lock held: nobody committed since the switch either)
            if (d->exec("BEGIN IMMEDIATE") && dv_del >= 0 && data_version(*d) == dv_del && meta_put(*d, "kraken_counts", row) &&
                d->exec("COMMIT")) {
                // (the counter as SQLite left it: else the row is taken out again)
                if (header_counter(path) != ((c0 + 1) & 0xFFFFFFFF)) meta_del(*d, "kraken_counts");
            } else d->exec("ROLLBACK");
        }
        d->close();
    }
    g_wdb.clear();
}

// --- missing (reader) -----------------------------------------------------------------------
// --- missing, block by block (reader) ---------------------------------------------------------
// The tiles of level L in block (bx, by) - x >> 8 == bx, y >> 8 == by - that
// are in the area (rs: the level's disjoint rectangles) and that the file does
// not hold, as 8192 bytes: tile (x, y) = bit (y & 255) * 256 + (x & 255). The
// file is read column by column (rows of the block only), only the columns
// with a tile of the area. false: a query failed.
bool block_missing(Db& d, const std::vector<RectL>& rs, int L, uint32_t bx, uint32_t by, std::vector<uint8_t>* bits, int* n) {
    bits->assign(8192, 0);
    *n = 0;
    const uint64_t side = uint64_t(1) << L;
    const uint64_t bx0 = uint64_t(bx) << 8, by0 = uint64_t(by) << 8;
    const uint64_t bx1 = std::min<uint64_t>(bx0 + 255, side - 1), by1 = std::min<uint64_t>(by0 + 255, side - 1);
    bool col_any[256] = {};
    uint32_t col_lo[256], col_hi[256];
    for (const RectL& q : rs) {
        const uint64_t x0 = std::max<uint64_t>(q.x0, bx0), x1 = std::min<uint64_t>(q.x1, bx1);
        const uint64_t y0 = std::max<uint64_t>(q.y0, by0), y1 = std::min<uint64_t>(q.y1, by1);
        if (x0 > x1 || y0 > y1) continue;
        for (uint64_t y = y0; y <= y1; y++)
            for (uint64_t x = x0; x <= x1; x++) {
                const uint32_t i = uint32_t((y & 255) * 256 + (x & 255));
                (*bits)[i >> 3] |= uint8_t(1u << (i & 7));
            }
        for (uint64_t x = x0; x <= x1; x++) {
            const size_t c = size_t(x & 255);
            if (!col_any[c]) { col_any[c] = true; col_lo[c] = uint32_t(y0); col_hi[c] = uint32_t(y1); }
            else { col_lo[c] = std::min(col_lo[c], uint32_t(y0)); col_hi[c] = std::max(col_hi[c], uint32_t(y1)); }
        }
    }
    for (size_t c = 0; c < 256; c++) {
        if (!col_any[c]) continue;
        const uint32_t x = uint32_t(bx0 + c);
        const bool ok = keys_rect(d, L, RectL{x, x, col_lo[c], col_hi[c]}, [&](uint32_t, uint32_t y) {
            const uint32_t i = uint32_t((y & 255) * 256 + c);
            (*bits)[i >> 3] &= uint8_t(~(1u << (i & 7)));
        });
        if (!ok) return false;
    }
    for (uint8_t b : *bits) *n += __builtin_popcount(b);
    return true;
}
std::string base64(const uint8_t* p, size_t n) {
    static const char* A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t(p[i]) << 16) | (i + 1 < n ? uint32_t(p[i + 1]) << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        o += A[(v >> 18) & 63];
        o += A[(v >> 12) & 63];
        o += i + 1 < n ? A[(v >> 6) & 63] : '=';
        o += i + 2 < n ? A[v & 63] : '=';
    }
    return o;
}
// the list form for a cells area: (level, row, column) order from the cursor,
// a band of 256 rows at a time (the blocks of the band that the area touches)
void missing_cells(Db& d, const Shape& sh, int cur_l, uint32_t cur_y, int max, std::string* out, int* n, int* new_l,
                   uint32_t* new_y, bool* failed) {
    bool complete_prefix = true;
    std::vector<RectL> rs;
    std::vector<uint32_t> bxs;
    std::vector<std::vector<uint8_t>> bits;
    for (int l = cur_l; l <= sh.r.z && *n < max && !*failed; l++) {
        level_rects(sh, l, &rs);
        uint32_t ymin = UINT32_MAX, ymax = 0;
        for (const RectL& q : rs) { ymin = std::min(ymin, q.y0); ymax = std::max(ymax, q.y1); }
        const uint32_t ys = l == cur_l ? std::max(cur_y, ymin) : ymin;
        if (rs.empty() || ys > ymax) { if (complete_prefix) { *new_l = l + 1; *new_y = 0; } continue; }
        for (uint32_t by = ys >> 8; by <= (ymax >> 8) && *n < max && !*failed; by++) {
            const uint32_t r0 = std::max(ys, by << 8), r1 = std::min(ymax, (by << 8) + 255);
            bxs.clear();
            for (const RectL& q : rs)
                if (q.y1 >= r0 && q.y0 <= r1)
                    for (uint32_t b = q.x0 >> 8; b <= (q.x1 >> 8); b++) bxs.push_back(b);
            std::sort(bxs.begin(), bxs.end());
            bxs.erase(std::unique(bxs.begin(), bxs.end()), bxs.end());
            bits.resize(bxs.size());
            for (size_t i = 0; i < bxs.size() && !*failed; i++) {
                int nb = 0;
                if (!block_missing(d, rs, l, bxs[i], by, &bits[i], &nb)) *failed = true;
            }
            if (*failed) break;
            for (uint32_t y = r0; y <= r1 && *n < max; y++) {
                bool row_full = true;
                for (size_t i = 0; i < bxs.size() && *n < max; i++)
                    for (uint32_t xl = 0; xl < 256 && *n < max; xl++) {
                        const uint32_t k = (y & 255) * 256 + xl;
                        if (!((bits[i][k >> 3] >> (k & 7)) & 1)) continue;
                        row_full = false;
                        *out += (*n ? ",[" : "[") + std::to_string(l) + "," + std::to_string((uint64_t(bxs[i]) << 8) + xl) + "," +
                                std::to_string(y) + "]";
                        (*n)++;
                    }
                if (complete_prefix && row_full) { *new_l = l; *new_y = y + 1; }
                else complete_prefix = false;
            }
        }
        if (complete_prefix && !*failed && *n < max) { *new_l = l + 1; *new_y = 0; }
    }
}

// ... and for a rectangle area, in the same order: the rows of a level a chunk at a
// time (its held keys into a bitmap of the chunk's rows x the level's columns), the
// first chunk 65,536 tiles, each next one twice the last up to 1,048,576 - so a request
// costs what its `max` needs and holds one chunk's bitmap (128 kB at most; a row of a
// level wider than that is one chunk of one row)
void missing_rect(Db& d, const Rect& r, int cur_l, uint32_t cur_y, int max, std::string* out, int* n, int* new_l, uint32_t* new_y,
                  bool* failed) {
    bool complete_prefix = true;
    std::vector<uint8_t> bits;
    int64_t budget = int64_t(1) << 16;
    for (int l = cur_l; l <= r.z && *n < max && !*failed; l++) {
        const Lv v = level(r, l);
        const uint32_t ys = l == cur_l ? std::max(cur_y, v.Y0) : v.Y0;
        if (ys > v.Y1) { if (complete_prefix) { *new_l = l + 1; *new_y = 0; } continue; }
        uint32_t c[2][2];
        const int nc = col_ranges(v, l, c);
        int64_t W = 0;
        for (int i = 0; i < nc; i++) W += int64_t(c[i][1]) - c[i][0] + 1;
        for (int64_t ya = ys; ya <= int64_t(v.Y1) && *n < max && !*failed;) {
            const int64_t rows = std::max<int64_t>(1, budget / W);
            const int64_t yb = std::min<int64_t>(v.Y1, ya + rows - 1);
            budget = std::min<int64_t>(budget * 2, int64_t(1) << 20);
            const int64_t H = yb - ya + 1;
            bits.assign(static_cast<size_t>((W * H + 7) / 8), 0);
            // a column's bit offset: its place in the (one or two) column ranges
            int64_t base = 0;
            for (int i = 0; i < nc && !*failed; i++) {
                const RectL q{c[i][0], c[i][1], uint32_t(ya), uint32_t(yb)};
                const int64_t b0 = base;
                if (!keys_rect(d, l, q, [&](uint32_t x, uint32_t y) {
                        const int64_t k = (int64_t(y) - ya) * W + b0 + (int64_t(x) - q.x0);
                        bits[static_cast<size_t>(k >> 3)] |= uint8_t(1u << (k & 7));
                    }))
                    *failed = true;
                base += int64_t(c[i][1]) - c[i][0] + 1;
            }
            if (*failed) break;
            for (int64_t y = ya; y <= yb && *n < max; y++) {
                bool row_full = true;
                int64_t col = 0;
                for (int i = 0; i < nc && *n < max; i++)
                    for (uint64_t x = c[i][0]; x <= c[i][1] && *n < max; x++, col++) {
                        const int64_t k = (y - ya) * W + col;
                        if ((bits[static_cast<size_t>(k >> 3)] >> (k & 7)) & 1) continue;
                        row_full = false;
                        *out += (*n ? ",[" : "[") + std::to_string(l) + "," + std::to_string(x) + "," + std::to_string(y) + "]";
                        (*n)++;
                    }
                if (complete_prefix && row_full) { *new_l = l; *new_y = uint32_t(y + 1); }
                else complete_prefix = false;
            }
            ya = yb + 1;
        }
        if (complete_prefix && !*failed && *n < max) { *new_l = l + 1; *new_y = 0; }
    }
    std::vector<uint8_t>().swap(bits);
}

void do_missing_block(const std::string& set, int64_t area_id, const std::string& who, int L, uint32_t bx, uint32_t by,
                      const Done& done) {
    SetP s;
    Area a;
    Reply ref = take_area(set, area_id, who, [&](const Set&, const Area& ar) {
        Reply r;
        r.code = 0;
        const uint64_t nb = ((uint64_t(1) << L) + 255) >> 8;   // blocks of the level per side
        if (L < ar.r.zmin || L > ar.r.z) r = text(400, "the level is outside the area's zoom levels");
        else if (bx >= nb || by >= nb) r = text(400, "the block is outside the level");
        return r;
    }, &s, &a);
    if (ref.code) return done(std::move(ref));
    std::vector<uint8_t> bits(8192, 0);
    int n = 0;
    if (a.done < a.total) {
        std::string path, err;
        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            path = s->path;
            gen = s->gen;
        }
        auto d = pool_get(set, gen, path, &err);
        if (!d) return done(text(503, "the store is busy: try again"));
        d->limit(SCAN_LIMIT_MS);
        std::vector<RectL> rs;
        level_rects(a.shape(), L, &rs);
        const bool ok = block_missing(*d, rs, L, bx, by, &bits, &n);
        d->limit(0);
        pool_put(set, gen, std::move(d));
        if (!ok) return done(text(503, "the store is busy: try again"));
    }
    done(Reply{200,
               "{\"total\":" + std::to_string(a.total) + ",\"done\":" + std::to_string(a.done) + ",\"z\":" + std::to_string(L) +
                   ",\"bx\":" + std::to_string(bx) + ",\"by\":" + std::to_string(by) + ",\"n\":" + std::to_string(n) +
                   ",\"bits\":\"" + base64(bits.data(), bits.size()) + "\"}",
               "application/json", false});
}

void do_area(const std::string& set, int64_t area_id, const Done& done) {
    std::string out;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(set);
        const Area* a = s && s->usable ? area_locked(*s, area_id) : nullptr;   // (a file set's area 0 too: the state lists it)
        if (a) {
            out = "{\"id\":" + std::to_string(a->id) + ",\"z\":" + std::to_string(a->r.z) + ",\"zmin\":" + std::to_string(a->r.zmin) +
                  ",\"x0\":" + std::to_string(a->r.x0) + ",\"y0\":" + std::to_string(a->r.y0) + ",\"x1\":" + std::to_string(a->r.x1) +
                  ",\"y1\":" + std::to_string(a->r.y1) + ",\"cells\":" + (a->cov ? cells_text(a->cov->cells) : std::string("[]")) + "}";
        }
    }
    if (out.empty()) return done(text(404, "no such area"));
    done(Reply{200, out, "application/json", false});
}

void do_missing(const std::string& set, int64_t area_id, int max, const std::string& who, const Done& done) {
    std::string path;
    uint64_t gen = 0;
    Rect r;
    int64_t total = 0, held = 0;
    int cur_l = -1;
    uint32_t cur_y = 0;
    CoverP cov;
    Reply refusal;   // (answered outside g_mu; code 0 = none)
    refusal.code = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(set);
        Area* a = s && s->usable && s->managed ? area_locked(*s, area_id) : nullptr;
        const int64_t now = steady_ms();
        // one page saves from a set (a source) at a time: another `who` active on ANY of its areas
        // in the last ACTIVE_MS (a missing request or a stored tile) -> 409
        auto other_saving = [&] {
            for (const auto& b : s->areas)
                if (now - b.act_ms < ACTIVE_MS && !b.who.empty() && b.who != who) return true;
            return false;
        };
        if (!s || !s->usable) refusal = text(404, "no such map set");
        else if (!s->managed) refusal = text(404, "this map set is a file: nothing to save");
        else if (!a) refusal = text(404, "no such area");
        else if (other_saving()) refusal = text(409, "another page is saving from this map set");
        else {
            if (!(now - a->act_ms < ACTIVE_MS)) g_dirty.store(true);
            a->who = who;
            a->act_ms = now;
            r = a->r;
            total = a->total;
            held = a->done;
            cov = a->cov;
            cur_l = a->cur_l < 0 ? a->r.zmin : a->cur_l;
            cur_y = a->cur_l < 0 ? (cov ? 0 : level(a->r, a->r.zmin).Y0) : a->cur_y;
            path = s->path;
            gen = s->gen;
        }
    }
    if (refusal.code) return done(std::move(refusal));
    std::string out = "{\"total\":" + std::to_string(total) + ",\"done\":" + std::to_string(held) + ",\"missing\":[";
    if (held >= total) return done(Reply{200, out + "]}", "application/json", false});
    std::string err;
    auto d = pool_get(set, gen, path, &err);
    if (!d) return done(text(503, "the store is busy: try again"));
    d->limit(SCAN_LIMIT_MS);
    int n = 0;
    bool failed = false;
    int new_l = cur_l;
    uint32_t new_y = cur_y;
    if (cov) missing_cells(*d, Shape{r, cov}, cur_l, cur_y, max, &out, &n, &new_l, &new_y, &failed);   // (level, row, column)
    else missing_rect(*d, r, cur_l, cur_y, max, &out, &n, &new_l, &new_y, &failed);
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
    bool found = false, vector = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        SetP s = find_locked(set);
        if (s && s->usable) { found = true; path = s->path; gen = s->gen; vector = s->fmt == "pbf"; }
    }
    if (!found) return done(text(404, "no such map set"));   // (answered outside g_mu)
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
                if (vector) {
                    // a vector set: a protobuf, gzip'd when its bytes say so (a file set may hold plain MVT); never an image type
                    r = Reply{200, std::string(v), "application/x-protobuf", true, is_gzip(v) ? "gzip" : "", ""};
                } else if (const char* m = mime_of(sniff(v))) r = Reply{200, std::string(v), m, true};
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
// a name: control characters out, trimmed FIRST, then 1 - 60 characters
std::string parse_name(const Json* v, std::string* out) {
    if (!v || v->type != Json::STR) return "a name is needed";
    *out = clean_text(v->s, 100000);
    if (out->empty() || utf8_chars(*out) > 60) return "a name needs 1 to 60 characters";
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
        case 304: return "304 Not Modified";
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

// --- /vendor/ (section 9.5) ------------------------------------------------------------------
// The one route of this feature without the X-Kraken-Offmap header and the
// token (a <script> and a worker can't send them): so nothing but a file of
// web_vendor/ can come out of it. The path is checked as text first (no disk):
// 1 - 4 segments of [A-Za-z0-9][A-Za-z0-9._@-]{0,63}, no "..", no '%', the
// last with an extension of the list. Then the disk: web_vendor itself may be
// a symbolic link (Docker links it into /data/kraken_doa), nothing below it may
// be (each step is looked at with symlink_status), the last a regular file of at
// most 8 MiB, its canonical path inside the folder's canonical path.
const char* vendor_type(std::string_view last) {
    auto ends = [&](std::string_view e) { return last.size() > e.size() && last.substr(last.size() - e.size()) == e; };
    if (ends(".js") || ends(".mjs")) return "text/javascript; charset=utf-8";
    if (ends(".css")) return "text/css; charset=utf-8";
    if (ends(".json")) return "application/json";
    if (ends(".png")) return "image/png";
    if (ends(".txt")) return "text/plain; charset=utf-8";
    return nullptr;
}
bool vendor_path_ok(std::string_view rest) {
    if (rest.empty() || rest.size() > 4 * 65) return false;
    int segs = 0;
    std::string_view last;
    while (true) {
        const size_t e = rest.find('/');
        const std::string_view seg = rest.substr(0, e);
        if (++segs > 4 || seg.empty() || seg.size() > 64) return false;
        if (!std::isalnum(static_cast<unsigned char>(seg[0]))) return false;
        for (char c : seg)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '@' || c == '-')) return false;
        if (seg.find("..") != std::string_view::npos) return false;
        last = seg;
        if (e == std::string_view::npos) break;
        rest.remove_prefix(e + 1);
    }
    return vendor_type(last) != nullptr;
}
Reply vendor_get(std::string_view url, std::string_view inm) {
    const Reply nf = text(404, "not found");
    const std::string_view prefix = "/vendor/";
    if (url.size() <= prefix.size() || url.substr(0, prefix.size()) != prefix) return nf;
    const std::string_view rest = url.substr(prefix.size());
    if (!vendor_path_ok(rest)) return nf;   // (nothing touched yet)
    std::error_code ec;
    const fs::path base(VENDOR_DIR);
    if (!fs::is_directory(fs::status(base, ec)) || ec) return nf;   // (the folder: followed if a link)
    fs::path p = base;
    size_t b = 0;
    while (true) {
        const size_t e = rest.find('/', b);
        p /= std::string(rest.substr(b, e == std::string_view::npos ? std::string_view::npos : e - b));
        const fs::file_status st = fs::symlink_status(p, ec);
        if (ec || fs::is_symlink(st)) return nf;
        if (e == std::string_view::npos) { if (!fs::is_regular_file(st)) return nf; break; }
        if (!fs::is_directory(st)) return nf;
        b = e + 1;
    }
    const fs::path cb = fs::canonical(base, ec);
    if (ec) return nf;
    const fs::path cp = fs::canonical(p, ec);
    if (ec) return nf;
    const std::string cbs = cb.generic_string() + "/", cps = cp.generic_string();
    if (cps.size() <= cbs.size() || cps.compare(0, cbs.size(), cbs) != 0) return nf;
    const auto size = fs::file_size(p, ec);
    if (ec || size > static_cast<uintmax_t>(VENDOR_MAX_BYTES)) return nf;
    const auto mt = fs::last_write_time(p, ec);
    if (ec) return nf;
    char tag[64];
    std::snprintf(tag, sizeof tag, "\"%llx-%llx\"", static_cast<unsigned long long>(size),
                  static_cast<unsigned long long>(mt.time_since_epoch().count()));
    Reply r;
    r.etag = tag;
    r.path = p.generic_string();
    r.content_type = vendor_type(rest.substr(rest.rfind('/') == std::string_view::npos ? 0 : rest.rfind('/') + 1));
    // If-None-Match: the tag, a list holding it (a weak W/ form too), or *
    for (size_t i = 0; i <= inm.size();) {
        size_t e = inm.find(',', i);
        if (e == std::string_view::npos) e = inm.size();
        std::string_view t = inm.substr(i, e - i);
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.remove_suffix(1);
        if (t.size() > 2 && t.substr(0, 2) == "W/") t.remove_prefix(2);
        if (!t.empty() && (t == r.etag || t == "*")) { r.code = 304; return r; }
        i = e + 1;
    }
    std::ifstream f(p, std::ios::binary);
    if (!f) return nf;
    r.body.resize(static_cast<size_t>(size));
    if (size && !f.read(&r.body[0], static_cast<std::streamsize>(size))) return nf;
    if (f.peek() != std::char_traits<char>::eof()) return nf;   // (grew while read: asked again next time)
    r.code = 200;
    return r;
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
        // one queued at a time: a flood of them is one look and one broadcast
        if (!g_get_queued.exchange(true) && !writer_post([] { g_get_queued.store(false); scan_folder(); publish(nullptr); }))
            g_get_queued.store(false);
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
        if (!fs_portable_name(c.id + ".mbtiles")) return refuse("the map's id can't be a file name on every system (" + c.id + ")");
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
        // a vector set (section 9.4): fmt "pbf" (else absent), schema and json used when its file is made
        if (const Json* f = js->get("fmt")) {
            if (f->type != Json::STR || f->s != "pbf") return refuse("the map's format must be pbf (vector tiles) or not given");
            c.vector = true;
        }
        if (const Json* sc = js->get("schema")) {
            if (sc->type != Json::STR || (!sc->s.empty() && !valid_schema(sc->s))) return refuse("bad schema");
            c.schema = sc->s;
        }
        if (const Json* jj = js->get("json")) {
            std::vector<std::string> ids;
            if (jj->type != Json::STR || jj->s.size() > JSON_META_MAX || !json_layer_ids(jj->s, &ids))
                return refuse("bad layer list (json: a JSON object of at most " + std::to_string(JSON_META_MAX / 1024) + " kB)");
            c.json = jj->s;
        }
        if (std::string e = parse_name(ja->get("name"), &c.area.name); !e.empty()) return refuse("the area: " + e);
        for (const char* k : {"src", "date"}) {
            const Json* t = ja->get(k);
            if (!t) continue;
            const size_t mx = k[0] == 's' ? 100 : 10;
            if (t->type != Json::STR || utf8_chars(t->s) > mx) return refuse(std::string("bad ") + k + " (text of at most " + std::to_string(mx) + " characters)");
            (k[0] == 's' ? c.area.src : c.area.date) = clean_text(t->s, mx);
        }
        if (const Json* cl = ja->get("cells")) {
            // an area made of cells (section 9.3)
            int64_t z = 0, zmin = 0;
            if (!json_int(*ja, "z", 0, MAXZ, &z) || !json_int(*ja, "zmin", 0, MAXZ, &zmin) || zmin > z)
                return refuse("the area's zoom levels are not valid");
            if (cl->type != Json::ARR) return refuse("the area's cells are not a list");
            if (cl->a.size() > static_cast<size_t>(OFFMAP_MAX_CELLS))
                return refuse("the area has more than " + std::to_string(OFFMAP_MAX_CELLS) + " cells");
            std::vector<Cell> cells;
            for (size_t i = 0; i < cl->a.size(); i++) {
                const Json& e = cl->a[i];
                bool good = e.type == Json::ARR && e.a.size() == 3;
                int64_t v[3] = {0, 0, 0};
                for (int k = 0; good && k < 3; k++) {
                    const Json& n = e.a[static_cast<size_t>(k)];
                    good = n.type == Json::NUM && is_finite_value(n.n) && n.n == std::floor(n.n) && n.n >= 0 && n.n <= double(0xFFFFFFF);
                    if (good) v[k] = static_cast<int64_t>(n.n);
                }
                if (!good || v[0] > MAXZ) return refuse("the area's cell " + std::to_string(i + 1) + " is not a tile address [z, x, y]");
                cells.push_back({int(v[0]), uint32_t(v[1]), uint32_t(v[2])});
            }
            CoverP cv;
            if (std::string e = make_cover(int(z), int(zmin), std::move(cells), &cv); !e.empty())
                return refuse("the area's cells are not valid: " + e);
            c.area.cov = cv;
            c.area.r = cv->bbox;
            c.area.total = cv->total;
        } else {
            int64_t v[6];
            const char* keys[6] = {"z", "zmin", "x0", "y0", "x1", "y1"};
            for (int i = 0; i < 6; i++)
                if (!json_int(*ja, keys[i], 0, 0xFFFFFFF, &v[i])) return refuse("the area is not a valid tile rectangle");
            c.area.r = Rect{int(std::min<int64_t>(v[0], 99)), int(std::min<int64_t>(v[1], 99)), uint32_t(v[2]), uint32_t(v[3]),
                            uint32_t(v[4]), uint32_t(v[5])};
            if (v[0] > MAXZ || !rect_valid(c.area.r)) return refuse("the area is not a valid tile rectangle");
            c.area.total = total_of(c.area.r);
        }
        const int64_t limit = c.vector ? OFFMAP_MAX_VECTOR_AREA_TILES : OFFMAP_MAX_AREA_TILES;
        if (c.area.total > limit)
            return refuse("the area has " + thousands(c.area.total) + " tiles; the limit is " + thousands(limit) +
                          " - choose less detail or a smaller area");
        if (!writer_post([c = std::move(c)]() mutable { cmd_add(std::move(c)); })) return refuse("the receiver is busy: try again");
        return "";
    }
    if (verb == "OFFMAP_DEL" || verb == "OFFMAP_RENAME") {
        const std::string sid = j.str("set");
        const bool alias = valid_alias_id(sid);
        // (a refusal echoes the id only when it is one: cut and cleaned otherwise)
        ack.set = valid_set_id(sid) || alias ? sid : clean_text(sid, 48);
        if (!valid_set_id(ack.set) && !(alias && verb == "OFFMAP_DEL")) return refuse("no such map");
        const bool has_area = j.get("area") != nullptr;
        if (has_area && !json_int(j, "area", 1, INT64_C(1) << 53, &ack.area)) return refuse("bad area id");
        if (verb == "OFFMAP_DEL") {
            if (alias && has_area) return refuse("bad area id");
            if (!writer_post([ack, has_area] { cmd_del(ack, !has_area); })) return refuse("the receiver is busy: try again");
            return "";
        }
        if (!has_area) return refuse("which area?");
        std::string name;
        if (std::string e = parse_name(j.get("name"), &name); !e.empty()) return refuse(e);
        if (!writer_post([ack, name] { cmd_rename(ack, name); })) return refuse("the receiver is busy: try again");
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
    if (!none && !j.p.fmt) return done(text(415, "not a PNG, JPEG or WebP image, nor a gzip'd vector tile"));
    j.p.done = std::move(done);
    {
        std::lock_guard<std::mutex> lk(g_qmu);
        if (!g_stop && g_started.load() && g_posts_queued < MAX_POSTS_QUEUED &&
            g_post_bytes_queued + j.p.body.size() <= MAX_POST_BYTES_QUEUED) {
            g_posts_queued++;
            g_post_bytes_queued += j.p.body.size();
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

void get_missing_block(const std::string& set, int64_t area, const std::string& who, int z, uint32_t bx, uint32_t by, Done done) {
    auto d = std::make_shared<Done>(std::move(done));
    if (!reader_post([set, area, who, z, bx, by, d] { do_missing_block(set, area, who, z, bx, by, *d); }))
        (*d)(text(503, "busy: try again"));
}

void get_area(const std::string& set, int64_t area, Done done) {
    auto d = std::make_shared<Done>(std::move(done));
    if (!reader_post([set, area, d] { do_area(set, area, *d); })) (*d)(text(503, "busy: try again"));
}

bool batch_begin() {
    if (!g_started.load()) return false;
    int n = g_batches.load();
    while (n < MAX_BATCHES)
        if (g_batches.compare_exchange_weak(n, n + 1)) return true;
    return false;
}
void batch_abort() { g_batches.fetch_sub(1); }
void post_batch(const std::string& set, int64_t area, const std::string& who, std::string body, Done done) {
    // the slot is given back before the answer goes out (a page's next batch may follow it at once)
    // (answered once, also when the store's thread fails while storing it)
    auto once = std::make_shared<std::atomic<bool>>(false);
    auto dn = std::make_shared<Done>([done = std::move(done), once](Reply r) {
        if (once->exchange(true)) return;
        g_batches.fetch_sub(1);
        done(std::move(r));
    });
    auto b = std::make_shared<std::string>(std::move(body));
    if (!writer_post([set, area, who, b, dn] {
            try {
                process_batch(set, area, who, *b, *dn);
            } catch (...) {
                (*dn)(text(503, "the store is busy: try again"));
                throw;
            }
            (*dn)(text(503, "the store is busy: try again"));   // (no-op: answered above)
        }))
        (*dn)(text(503, "busy: try again"));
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
void upload_release_bytes(int64_t n) {
    std::lock_guard<std::mutex> lk(g_up_mu);
    g_up_pending = std::max<int64_t>(0, g_up_pending - n);
}
// the end of an upload in flight (its reserved bytes and its slot)
void upload_release(int64_t unwritten) {
    std::lock_guard<std::mutex> lk(g_up_mu);
    g_up_pending = std::max<int64_t>(0, g_up_pending - unwritten);
    g_up_count = std::max(0, g_up_count - 1);
}

// An uploaded file never brings a counts row with it (section 10): one in its metadata
// is deleted before the file is put in place (a file without one is not touched).
// false: it is there and could not be deleted (err says why).
bool strip_counts(const std::string& path, std::string* err) {
    auto d = open_db(path, Mode::Write, err);
    if (!d) return false;
    d->limit(WRITE_LIMIT_MS);
    bool has = false;
    {
        Q q(d->prep("SELECT 1 FROM metadata WHERE name='kraken_counts' LIMIT 1"));
        has = q && sqlite3_step(q.s) == SQLITE_ROW;
    }
    if (!has) return true;
    if (d->exec("BEGIN IMMEDIATE") && meta_del(*d, "kraken_counts") && d->exec("COMMIT")) return true;
    *err = d->err();
    d->exec("ROLLBACK");
    return false;
}

void upload_place(const std::string& part, const std::string& final_path, const std::string& id, const std::string& name,
                  const Done& done) {
    std::error_code ec;
    auto refuse = [&](int code, const std::string& why) {
        for (const char* suf : {"", "-wal", "-shm", "-journal"}) fs::remove(part + suf, ec);
        upload_release(0);
        std::cout << "Offline maps: upload " << L(name) << " refused - " << L(why) << std::endl;
        done(text(code, why));
    };
    // the limit and the names before the file is looked at
    bool taken = false, full = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        taken = find_locked(id) != nullptr;
        full = g_sets.size() >= static_cast<size_t>(OFFMAP_MAX_SETS);
    }
    if (full) return refuse(409, "the receiver holds " + std::to_string(OFFMAP_MAX_SETS) + " maps, the most it keeps: delete one first");
    if (taken || fs::exists(final_path, ec)) return refuse(409, taken ? "a map with this name exists" : "a file of that name exists");
    // its one first look (the scan uses it, does not look again)
    const std::string file = fs::path(final_path).filename().string();
    auto probe = std::make_shared<Set>();
    classify(part, probe.get(), fs::path(file).stem().string());
    std::string serr;
    const bool stripped = !probe->cls_usable || strip_counts(part, &serr);
    for (const char* suf : {"-wal", "-shm", "-journal"}) fs::remove(part + suf, ec);   // (a WAL-mode file's reader made them)
    if (!probe->cls_usable) return refuse(415, probe->cls_why);
    if (!stripped) return refuse(500, "can't prepare the file: " + clean_text(serr, 120));
    if (!remove_journals(final_path)) return refuse(409, "an old journal of a file of that name can't be removed");
    fs_fsync_dir(dir_path());
    if (fs_replace(part, final_path) != 0) return refuse(500, std::string("can't move the file into place: ") + std::strerror(errno));
    fs_fsync_dir(dir_path());
    upload_release(0);
    probe->file = file;
    probe->path = final_path;
    probe->fsize = file_size(final_path);
    probe->fmtime = fs_mtime_ms(final_path);
    g_preclass[file] = probe;
    scan_folder();
    publish(nullptr);
    std::cout << "Offline maps: uploaded " << L(name) << std::endl;
    std::string got;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& s : g_sets) if (s->file == file) got = s->id;
    }
    done(text(200, got.empty() ? id : got));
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
            upload_release_bytes(static_cast<int64_t>(chunk.size()));   // (now on the drive: the free space shows them)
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
    const int64_t unwritten = static_cast<int64_t>(u->length > written ? u->length - written : 0);
    Done done = std::move(u->done);
    const std::string part = u->part, final_path = u->final_path, id = u->id, name = u->name;
    std::thread self = std::move(u->th);
    self.detach();
    delete u;
    std::error_code ec;
    if (aborted || !fail.empty()) {
        fs::remove(part, ec);
        upload_release(unwritten);
        if (aborted) std::cout << "Offline maps: upload " << L(name) << " aborted" << std::endl;
        if (!aborted && done) done(text(400, fail));
        return;
    }
    upload_release_bytes(unwritten);
    auto dp = std::make_shared<Done>(std::move(done));
    if (!writer_post([part, final_path, id, name, dp] { upload_place(part, final_path, id, name, *dp); })) {
        fs::remove(part, ec);
        upload_release(0);
        if (*dp) (*dp)(text(503, "busy: try again"));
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
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_sets.size() >= static_cast<size_t>(OFFMAP_MAX_SETS))
            return refuse(409, "the receiver holds " + std::to_string(OFFMAP_MAX_SETS) + " maps, the most it keeps: delete one first");
    }
    // the reserve against what is announced (rule 12): this length + what the
    // uploads in flight have yet to write + the WAL backlog (its upper bound: the
    // -wal files' sizes); at most MAX_UPLOADS at a time
    {
        uint64_t fr = 0, tot = 0;
        diskutil::disk_space(dir_path(), &fr, &tot);
        const int64_t debt = wal_files_bytes();
        std::lock_guard<std::mutex> lk(g_up_mu);
        if (g_up_count >= MAX_UPLOADS) return refuse(503, "two files are being received: try again in a moment");
        const int64_t avail = static_cast<int64_t>(std::min<uint64_t>(fr, INT64_MAX)) - g_up_pending - debt;
        if (length > static_cast<uint64_t>(INT64_MAX / 2) || avail - static_cast<int64_t>(length) < OFFMAP_FREE_RESERVE)
            return refuse(507, "not enough free space (" + fmt_mb(std::max<int64_t>(avail, 0)) + " free, keeping " +
                                   fmt_mb(OFFMAP_FREE_RESERVE) + ")");
        g_up_count++;
        g_up_pending += static_cast<int64_t>(length);
    }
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
        upload_release(static_cast<int64_t>(length));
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
