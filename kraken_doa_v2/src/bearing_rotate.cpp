// The bearing history's rotation and the archives' retention: see
// bearing_rotate.hpp for the rule.
#include "bearing_rotate.hpp"
#include "bearing_ids.hpp"

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>

namespace bhist {
namespace rot {

const char* const SECS_COLS = "t, track, nf, snr, sq, conf, pk, flags, lat, lon, hdg, spd, sig, lobe, hg, hc, hf, hb";
const char* const RECS_COLS = "t, track, vfo, dt, brg, conf, pw, lp, freq, ant, sid, lat, lon, hdg, hs, smax, spec";
const char* const MINS_COLS = "t, track, nsec, non, nfr, snr, hist, hraw, hgps, hcmp, hfix, ngps, ncmp, nfix";

using arch::NB;
using arch::NONE;

// ---- the store's blob encodings ------------------------------------------------
std::string deflate_bytes(const uint8_t* d, size_t n, int level) {
    uLongf len = compressBound(static_cast<uLong>(n));
    std::string out(len, '\0');
    if (compress2(reinterpret_cast<Bytef*>(out.data()), &len, d, static_cast<uLong>(n), level) != Z_OK) return {};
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
std::string pack_spec(const uint8_t* u, size_t n) {
    std::vector<uint8_t> d(n);
    for (size_t i = 0; i < n; i++) d[i] = static_cast<uint8_t>(u[i] - (i ? u[i - 1] : 0));
    std::string z = deflate_bytes(d.data(), d.size());
    if (!z.empty() && z.size() < n) return std::string(1, '\1') + z;
    return std::string(1, '\0') + std::string(reinterpret_cast<const char*>(u), n);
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

namespace {
int ci(sqlite3_stmt* st, int c) { return sqlite3_column_type(st, c) == SQLITE_NULL ? NONE : sqlite3_column_int(st, c); }
int64_t ci64(sqlite3_stmt* st, int c) { return sqlite3_column_type(st, c) == SQLITE_NULL ? NONE : sqlite3_column_int64(st, c); }
bool blob360(sqlite3_stmt* st, int c, std::vector<uint8_t>* v) {
    if (sqlite3_column_type(st, c) == SQLITE_NULL) {
        v->clear();
        return true;
    }
    v->resize(NB);
    return inflate_bytes(sqlite3_column_blob(st, c), sqlite3_column_bytes(st, c), v->data(), NB);
}
}  // namespace

bool read_sec(sqlite3_stmt* st, arch::SecRow* r) {
    r->t = sqlite3_column_int64(st, 0);
    r->track = sqlite3_column_int64(st, 1);
    r->nf = sqlite3_column_int(st, 2);
    r->snr = ci(st, 3);
    r->sq = sqlite3_column_int(st, 4);
    r->conf = ci(st, 5);
    r->pk = ci(st, 6);
    r->flags = ci(st, 7);
    r->lat = ci64(st, 8);
    r->lon = ci64(st, 9);
    r->hdg = ci(st, 10);
    r->spd = ci(st, 11);
    r->sig = ci(st, 12);
    r->hg = ci(st, 14);
    r->hc = ci(st, 15);
    r->hf = ci(st, 16);
    r->hb = ci(st, 17);
    r->arch = false;
    if (r->nf <= 0 || sqlite3_column_type(st, 13) == SQLITE_NULL) {
        r->lobe.clear();
        return true;
    }
    return blob360(st, 13, &r->lobe);
}

bool read_rec(sqlite3_stmt* st, arch::RecRow* r) {
    r->t = sqlite3_column_int64(st, 0);
    r->track = sqlite3_column_int64(st, 1);
    r->vfo = sqlite3_column_int(st, 2);
    r->dt = sqlite3_column_int64(st, 3);
    r->brg = sqlite3_column_double(st, 4);
    r->conf = sqlite3_column_double(st, 5);
    r->pw = sqlite3_column_double(st, 6);
    r->lp = sqlite3_column_double(st, 7);
    r->freq = sqlite3_column_int64(st, 8);
    r->ant = sqlite3_column_int(st, 9);
    r->sid = sqlite3_column_int64(st, 10);
    r->lat = sqlite3_column_double(st, 11);
    r->lon = sqlite3_column_double(st, 12);
    r->hdg = sqlite3_column_double(st, 13);
    r->hs = sqlite3_column_int(st, 14);
    r->smax = sqlite3_column_double(st, 15);
    r->arch = false;
    r->spec.resize(NB);
    return unpack_spec(sqlite3_column_blob(st, 16), sqlite3_column_bytes(st, 16), r->spec.data(), NB);
}

bool read_min(sqlite3_stmt* st, arch::MinRow* r, unsigned frames) {
    r->t = sqlite3_column_int64(st, 0);
    r->track = sqlite3_column_int64(st, 1);
    r->nsec = sqlite3_column_int(st, 2);
    r->non = sqlite3_column_int(st, 3);
    r->nfr = sqlite3_column_int(st, 4);
    r->snr = ci(st, 5);
    r->ngps = ci(st, 11);
    r->ncmp = ci(st, 12);
    r->nfix = ci(st, 13);
    r->arch = false;
    bool ok = true;
    if (frames & 1) ok = blob360(st, 6, &r->hist);
    else r->hist.clear();
    for (int c = 7; c <= 10; c++) {
        std::vector<uint8_t>& v = c == 7 ? r->hraw : c == 8 ? r->hgps : c == 9 ? r->hcmp : r->hfix;
        if (!(frames & (1u << (c - 6)))) v.clear();   // (a frame not asked for: not inflated)
        else if (!blob360(st, c, &v)) v.clear();      // (an extra frame damaged: that frame only)
    }
    return ok;
}

// ---- small SQL helpers -----------------------------------------------------------
namespace {
// the message of the last failed read (sqlite3_errmsg after the statement is finalized says "not an error")
std::string& last_err() {
    static thread_local std::string s;
    return s;
}
int64_t scalar(sqlite3* db, const std::string& sql, int64_t none, bool* err = nullptr) {
    int64_t v = none;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        const int rc = sqlite3_step(st);
        if (rc == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) v = sqlite3_column_int64(st, 0);
        else if (rc != SQLITE_ROW && rc != SQLITE_DONE && err) *err = true, last_err() = sqlite3_errmsg(db);
    } else if (err) {
        *err = true;
        last_err() = sqlite3_errmsg(db);
    }
    if (st) sqlite3_finalize(st);
    return v;
}
std::string text(sqlite3* db, const char* sql) {
    std::string v;
    sqlite3_stmt* st = nullptr;
    int rc = SQLITE_ERROR;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK && (rc = sqlite3_step(st)) == SQLITE_ROW && sqlite3_column_text(st, 0))
        v = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) last_err() = sqlite3_errmsg(db);   // (a failed read: said, not "")
    if (st) sqlite3_finalize(st);
    return v;
}
bool exec(sqlite3* db, const std::string& sql, std::string* err) {
    char* e = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &e) == SQLITE_OK) return true;
    if (err) *err = e ? e : sqlite3_errmsg(db);
    sqlite3_free(e);
    return false;
}
int64_t fdiv(int64_t v, int64_t d) { return v >= 0 ? v / d : -((-v + d - 1) / d); }
std::string S(int64_t v) { return std::to_string(v); }
std::string sqlq(const std::string& v) {   // (an SQL string literal)
    std::string o = "'";
    for (char c : v) o += c == '\'' ? std::string("''") : std::string(1, c);
    return o + "'";
}
// a value of a row could not be read (an I/O error, memory) - not a damaged value
bool io_error(sqlite3* db) {
    const int c = sqlite3_errcode(db);
    return c != SQLITE_OK && c != SQLITE_ROW && c != SQLITE_DONE;
}
// the rows of a unit in one table: its k and its t range (native units: recs ms)
std::string unit_where(const Unit& u, bool recs) {
    const int64_t lo = recs ? (u.lo <= LLONG_MIN / 1000 ? LLONG_MIN : u.lo * 1000) : u.lo;
    const int64_t hi = recs ? (u.hi >= LLONG_MAX / 1000 ? LLONG_MAX : u.hi * 1000 + 999) : u.hi;
    return " t >= " + S(lo) + " AND t <= " + S(hi) + (u.legacy ? " AND k IS NULL" : " AND k >= " + S(u.k0) + " AND k <= " + S(u.k1));
}
}  // namespace

double used_bytes(sqlite3* db) {
    last_err().clear();
    bool e = false;
    const int64_t pc = scalar(db, "PRAGMA page_count", 0, &e), fl = scalar(db, "PRAGMA freelist_count", 0, &e), ps = scalar(db, "PRAGMA page_size", 0, &e);
    return e ? -1 : static_cast<double>(pc - fl) * static_cast<double>(ps);
}

std::string State::keep_sql() const {
    std::string o;
    for (const auto& [a, b] : k_extra) o += (o.empty() ? "" : " OR ") + std::string("(k1 >= ") + std::to_string(a) + " AND k1 <= " + std::to_string(b) + ")";
    return o;
}
std::vector<std::pair<int64_t, int64_t>> parse_ranges(const std::string& t) {
    std::vector<std::pair<int64_t, int64_t>> v;
    size_t p = 0;
    while (p < t.size()) {
        const size_t c = t.find(',', p);
        const std::string one = t.substr(p, c == std::string::npos ? std::string::npos : c - p);
        long long a = 0, b = 0;
        if (std::sscanf(one.c_str(), "%lld-%lld", &a, &b) == 2 && b >= a) v.push_back({a, b});
        if (c == std::string::npos) break;
        p = c + 1;
    }
    return v;
}
std::string ranges_text(const std::vector<std::pair<int64_t, int64_t>>& v) {
    std::string o;
    for (const auto& [a, b] : v) o += (o.empty() ? "" : ",") + std::to_string(a) + "-" + std::to_string(b);
    return o;
}
bool read_state(sqlite3* db, State* s) {
    last_err().clear();   // (a read that fails is not "" - false, last_err() says why: round 7)
    s->store = text(db, "SELECT value FROM meta WHERE key='store'");
    s->k_extra = parse_ranges(text(db, "SELECT value FROM meta WHERE key='k_extra'"));
    s->recs_since = text(db, "SELECT value FROM meta WHERE key='recs_since'");
    s->rebuild_k = text(db, "SELECT value FROM meta WHERE key='rebuild_k'");
    s->k_done = std::atoll(text(db, "SELECT value FROM meta WHERE key='k_done'").c_str());
    s->leg_step = std::atoll(text(db, "SELECT value FROM meta WHERE key='leg_step'").c_str());
    s->seq_next = std::max<int64_t>(1, std::atoll(text(db, "SELECT value FROM meta WHERE key='seq_next'").c_str()));
    return !s->store.empty() && last_err().empty();
}

// ============================================================================
// Which unit leaves next
// ============================================================================
bool next_unit(sqlite3* db, double used, double target, int64_t now_s, double max_bytes, Unit* u, bool* only_protected, std::string* err, double scale,
               int64_t k_lim) {
    *only_protected = false;
    last_err().clear();
    if (!(used > target)) return false;
    const double excess = used - target;
    // every read's error counts: a read that failed is not "nothing there" (a
    // chunk taken before the legacy rows, a protected chunk taken - the order breaks)
    bool e = false;
    auto fail = [&](const char* what) {
        if (err) *err = std::string(what) + ": " + (last_err().empty() ? std::string(sqlite3_errmsg(db)) : last_err());
        return false;
    };
    const std::string leg = text(db, "SELECT value FROM meta WHERE key='leg'");
    if (leg.empty() && scalar(db, "SELECT COUNT(*) FROM meta", -1, &e) < 0) return fail("the store's state");
    if (e) return fail("the store's state");
    // 1. legacy rows (k NULL: older than every chunk): those stamped in the
    //    clock's future first (all of them, one unit), then one UTC day at a time
    if (leg == "1") {
        const int64_t fut = now_s + FUTURE_S;
        int64_t fmin = LLONG_MAX, pmin = LLONG_MAX;
        for (const char* tb : {"secs", "mins", "recs"}) {
            const bool recs = tb[0] == 'r';
            const int64_t k = recs ? 1000 : 1;
            const int64_t f = scalar(db, std::string("SELECT MIN(t) FROM ") + tb + " WHERE k IS NULL AND t > " + S(fut * k + (recs ? 999 : 0)), LLONG_MAX, &e);
            if (f != LLONG_MAX) fmin = std::min(fmin, fdiv(f, k));
            const int64_t p = scalar(db, std::string("SELECT MIN(t) FROM ") + tb + " WHERE k IS NULL AND t <= " + S(fut * k + (recs ? 999 : 0)), LLONG_MAX, &e);
            if (p != LLONG_MAX) pmin = std::min(pmin, fdiv(p, k));
        }
        if (e) return fail("the store's legacy rows");
        if (fmin != LLONG_MAX || pmin != LLONG_MAX) {
            u->legacy = true;
            u->k0 = u->k1 = 0;
            // the oldest UTC day of the class (stamps the clock can't place first),
            // from its first row on - as far into the day as the excess needs
            // (spans doubling from 10 min), at most UNIT_MAX: a converted store's
            // day can be far more than one step should move
            const int64_t first = fmin != LLONG_MAX ? fmin : pmin;
            u->day = fdiv(first, 86400);
            const int64_t lo = fmin != LLONG_MAX ? std::max(fut + 1, u->day * 86400) : u->day * 86400;
            const int64_t day_end = fmin != LLONG_MAX ? u->day * 86400 + 86399 : std::min(u->day * 86400 + 86399, fut);
            u->lo = lo;
            // what the rows of [lo, first + span) take: their blobs as stored + a row's columns
            // and keys, x scale (what the store's pages free per such byte - learned from the
            // units before: B-tree pages are not full). A count x a typical row's size
            // underestimated noisy lobes ~3x
            auto est_of = [&](int64_t span) {
                u->hi = std::min(day_end, first + span - 1);
                double est = 0;
                for (const char* tb : {"secs", "mins", "recs"}) {
                    const bool recs = tb[0] == 'r';
                    const char* blobs = recs ? "LENGTH(spec)" : tb[0] == 's' ? "IFNULL(LENGTH(lobe), 0)" : "IFNULL(LENGTH(hist), 0) + IFNULL(LENGTH(hraw), 0) + IFNULL(LENGTH(hgps), 0) + IFNULL(LENGTH(hcmp), 0) + IFNULL(LENGTH(hfix), 0)";
                    est += static_cast<double>(scalar(db, std::string("SELECT IFNULL(SUM(") + blobs + " + " + (recs ? "110" : tb[0] == 's' ? "45" : "40") + "), 0) FROM " + tb + " WHERE" + unit_where(*u, recs), 0, &e));
                }
                return est * scale;
            };
            // the span: doubling from 10 min until it holds what the excess needs (or the day
            // ends), then halved back towards it (within ~1/16 of the span: a unit takes about
            // what is needed, not up to twice it)
            const double need = std::min(excess, max_bytes);
            int64_t span = 600;
            double est = est_of(span);
            while (!e && u->hi < day_end && est < need) est = est_of(span *= 2);
            if (e) return fail("the store's legacy rows");
            if (span > 600 && est >= need) {
                int64_t a = span / 2, b = span;   // est(a) < need <= est(b)
                for (int i = 0; i < 4 && b - a > 60; i++) {
                    const int64_t m = (a + b) / 2;
                    if (est_of(m) >= need) b = m;
                    else a = m;
                    if (e) return fail("the store's legacy rows");
                }
                est = est_of(b);
                if (e) return fail("the store's legacy rows");
            }
            u->est = est;
            return true;
        }
    }
    // 2. chunks, oldest first, never the newest ones that hold the last PROTECT_S seconds
    struct C {
        int64_t k, lo, hi, nsec, day;
        double bytes;
    };
    std::vector<C> cs;
    sqlite3_stmt* st = nullptr;
    int rc = SQLITE_ERROR;
    if (sqlite3_prepare_v2(db, "SELECT k, t_lo, t_hi, nsec, bytes, day FROM chunks ORDER BY k", -1, &st, nullptr) == SQLITE_OK)
        while ((rc = sqlite3_step(st)) == SQLITE_ROW)
            cs.push_back({sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1), sqlite3_column_int64(st, 2), sqlite3_column_int64(st, 3),
                          sqlite3_column_int64(st, 5), sqlite3_column_double(st, 4)});
    if (st) sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return fail("the store's chunks");   // (a part of the list: the protection would be wrong)
    if (cs.empty()) {
        *only_protected = true;   // (nothing movable is left: the store's own pages, the protected rows)
        return false;
    }
    size_t p0 = cs.size();   // cs[p0..] are protected
    {
        int64_t s = 0;
        while (p0 > 0 && s < PROTECT_S) s += cs[--p0].nsec;
    }
    if (p0 == 0) {
        *only_protected = true;
        return false;
    }
    // (W24, By time: no chunk past k_lim - the time rule takes what lies before the kept seconds only)
    while (p0 > 0 && cs[p0 - 1].k > k_lim) p0--;
    if (p0 == 0) return false;
    double tot = 0;
    for (const C& c : cs) tot += c.bytes;
    const double f = tot > 0 ? std::clamp(used / tot, 0.5, 4.0) : 1.0;
    // (the chunk an older store's conversion gave its last 600 s - rebuild_k: an export rebuilds its seconds of the
    // old format - ends a unit: its segment holds no later chunk, or those would count as old-format too / it not)
    bool e2 = false;
    const int64_t rbk = scalar(db, "SELECT CAST(value AS INTEGER) FROM meta WHERE key='rebuild_k'", 0, &e2);
    if (e2) return fail("the store's state");
    u->legacy = false;
    u->day = cs[0].day;
    u->k0 = cs[0].k;
    u->lo = cs[0].lo;
    u->hi = cs[0].hi;
    u->est = cs[0].bytes * f;
    // (fix round 1, F1: the IDs' rows a chunk holds - the lobes: a unit's take at most UNIT_ID_MAX of them)
    std::vector<int64_t> idb(p0, 0);
    {
        sqlite3_stmt* q = nullptr;
        int rq = SQLITE_ERROR;
        if (sqlite3_prepare_v2(db, "SELECT k, SUM(IFNULL(LENGTH(hd), 0) + IFNULL(LENGTH(pts), 0) + IFNULL(LENGTH(lb), 0)) FROM idp WHERE k >= ?1 AND k <= ?2 GROUP BY k", -1, &q,
                               nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, cs[0].k);
            sqlite3_bind_int64(q, 2, cs[p0 - 1].k);
            size_t i = 0;
            while ((rq = sqlite3_step(q)) == SQLITE_ROW) {
                const int64_t k = sqlite3_column_int64(q, 0);
                while (i < p0 && cs[i].k < k) i++;
                if (i < p0 && cs[i].k == k) idb[i] = sqlite3_column_int64(q, 1);
            }
        } else {
            bool e3 = false;   // (a store without the IDs' table: none)
            if (scalar(db, "SELECT COUNT(*) FROM sqlite_master WHERE name='idp'", -1, &e3) == 0 && !e3) rq = SQLITE_DONE;
        }
        if (q) sqlite3_finalize(q);
        if (rq != SQLITE_DONE) return fail("the store's ID rows");
    }
    int64_t ids = idb[0];
    size_t j = 1;
    // (and a unit's chunks are consecutive numbers: a segment k0..k1 holds every chunk of its range - a gap (numbers
    // only the archives hold, k_extra) ends it; else a store put back again could not tell a copy from other rows)
    while (j < p0 && cs[j].day == u->day && u->est < excess && u->est < max_bytes && ids + idb[j] <= UNIT_ID_MAX && !(cs[j - 1].k <= rbk && cs[j].k > rbk) &&
           cs[j].k == cs[j - 1].k + 1) {
        u->lo = std::min(u->lo, cs[j].lo);
        u->hi = std::max(u->hi, cs[j].hi);
        u->est += cs[j].bytes * f;
        ids += idb[j];
        j++;
    }
    u->k1 = cs[j - 1].k;
    return true;
}

// ============================================================================
// Archive a unit / drop it from the store
// ============================================================================
namespace {
template <typename Row, typename Enc>
bool put_block(arch::File& f, int64_t seg, int tbl, std::vector<Row>& rows, Enc enc, std::string* err) {
    if (rows.empty()) return true;
    const std::string d = enc(rows);
    const bool ok = f.add_block(seg, tbl, rows.front().track, rows.front().t, rows.back().t, static_cast<int64_t>(rows.size()), d, err);
    rows.clear();
    arch::crash_point("archive:block");
    return ok;
}
}  // namespace

namespace {
constexpr int ID_BLOCK = 60;   // pieces per archive block (an hour of one track)
// (fix round 1, F1) and at most about this many bytes a block (its pieces' rows - the lobes are most of it), whatever
// is heard (500 talkers: a minute's row ~1.2 MB - a block of 60 would be ~70 MB); a piece bigger alone is a block of
// its own. The step holds a block about twice: the rows are sorted by their keys alone and read one by one (the lobes
// straight into the piece - no sort of the blobs, no SQLite copy), the block's lobes are written into its row's pages
// (add_id_block: no record copy) once the pieces are let go. With a unit's UNIT_ID_MAX the archive step adds
// <= ~16 MB (measured: 100 / 500 / 1,600 talkers)
constexpr size_t ID_BLOCK_BYTES = size_t{1} << 20;
bool archive_ids(sqlite3* db, arch::File& f, int64_t seg, const Unit& u, std::set<int64_t>* trs, const std::function<void(int64_t)>& span, std::string* err) {
    sqlite3_stmt* q = nullptr;
    // (the lobe per ID, 2026-12-20: a store an older program made has no lb column - none then)
    bool lbc = false;
    {
        sqlite3_stmt* c = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM pragma_table_info('idp') WHERE name='lb'", -1, &c, nullptr) == SQLITE_OK && sqlite3_step(c) == SQLITE_ROW) lbc = true;
        if (c) sqlite3_finalize(c);
    }
    // the unit's rows by their keys (sorted small), then each row's blobs by its rowid
    struct Key {
        int64_t rowid, track, t, k, bytes;
        bool lb;
    };
    std::vector<Key> keys;
    {
        const std::string lbx = lbc ? "IFNULL(LENGTH(lb), 0), typeof(lb) = 'blob'" : "0, 0";   // (the row's bytes, has lobes)
        if (sqlite3_prepare_v2(db, ("SELECT rowid, track, t, k, IFNULL(LENGTH(hd), 0) + IFNULL(LENGTH(pts), 0) + " + lbx + " FROM idp WHERE" + unit_where(u, false) +
                                    " ORDER BY track, t, k")
                                       .c_str(),
                               -1, &q, nullptr) != SQLITE_OK) {
            if (err) *err = sqlite3_errmsg(db);
            return false;
        }
        int rk;
        while ((rk = sqlite3_step(q)) == SQLITE_ROW)
            keys.push_back({sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2), sqlite3_column_int64(q, 3),
                            sqlite3_column_int64(q, 4), sqlite3_column_int(q, 5) != 0});
        sqlite3_finalize(q);
        q = nullptr;
        if (rk != SQLITE_DONE) {
            if (err) *err = std::string("read: ") + sqlite3_errmsg(db);
            return false;
        }
    }
    // (no read transaction spans the reads - as the other tables' - the worker never writes a row of a chunk that may
    // be leaving; a row gone or another in its place since the keys were read is left out, as an empty one)
    if (sqlite3_prepare_v2(db, "SELECT hd, pts, track, t, k FROM idp WHERE rowid = ?", -1, &q, nullptr) != SQLITE_OK) {
        if (err) *err = sqlite3_errmsg(db);
        return false;
    }
    sqlite3_blob* lbh = nullptr;
    std::vector<bids::ArchPiece> v;
    size_t vb = 0;   // (the block's bytes so far)
    int64_t cur = 0;
    bool ok = true;
    auto put = [&] {
        if (v.empty()) return true;
        bool r;
        {
            const std::string d = bids::enc_block(v), l = bids::enc_block_lobes(v);
            const int64_t t0 = v.front().t0, t1 = v.back().t0, n = static_cast<int64_t>(v.size());
            v.clear();
            v.shrink_to_fit();
            r = f.add_id_block(seg, cur, t0, t1, n, d, err, l);
        }
        vb = 0;
        arch::crash_point("archive:block");
        return r;
    };
    for (const Key& x : keys) {
        if (!ok) break;
        const size_t rb = static_cast<size_t>(std::max<int64_t>(0, x.bytes));
        if (x.track != cur || v.size() >= static_cast<size_t>(ID_BLOCK) || (!v.empty() && vb + rb > ID_BLOCK_BYTES)) {
            ok = put();
            cur = x.track;
            if (!ok) break;
        }
        bids::ArchPiece a;
        a.t0 = x.t;
        a.k = x.k;
        sqlite3_reset(q);
        sqlite3_bind_int64(q, 1, x.rowid);
        const int rr = sqlite3_step(q);
        if (rr == SQLITE_DONE || (rr == SQLITE_ROW && (sqlite3_column_int64(q, 2) != x.track || sqlite3_column_int64(q, 3) != x.t || sqlite3_column_int64(q, 4) != x.k))) {
            sqlite3_reset(q);
            continue;
        }
        if (rr != SQLITE_ROW) {
            if (err) *err = std::string("read: ") + sqlite3_errmsg(db);
            ok = false;
            break;
        }
        a.head.assign(static_cast<const char*>(sqlite3_column_blob(q, 0)), static_cast<size_t>(sqlite3_column_bytes(q, 0)));
        a.pts.assign(static_cast<const char*>(sqlite3_column_blob(q, 1)), static_cast<size_t>(sqlite3_column_bytes(q, 1)));
        sqlite3_reset(q);
        if (x.lb) {
            // (its lobes read into the piece's own string: one copy)
            int rl = lbh ? sqlite3_blob_reopen(lbh, x.rowid) : sqlite3_blob_open(db, "main", "idp", "lb", x.rowid, 0, &lbh);
            if (rl == SQLITE_OK) {
                a.lb.resize(static_cast<size_t>(std::max(0, sqlite3_blob_bytes(lbh))));
                if (!a.lb.empty()) rl = sqlite3_blob_read(lbh, a.lb.data(), static_cast<int>(a.lb.size()), 0);
            }
            if (rl != SQLITE_OK && (rl & 0xff) != SQLITE_ABORT && (rl & 0xff) != SQLITE_ERROR) {
                if (err) *err = std::string("read: ") + sqlite3_errmsg(db);
                ok = false;
                break;
            }
            if (rl != SQLITE_OK) {   // (the row changed since: without its lobes - the handle opened again for the next)
                a.lb.clear();
                sqlite3_blob_close(lbh);
                lbh = nullptr;
            }
        }
        vb += rb;
        trs->insert(x.track);
        span(x.t);
        v.push_back(std::move(a));
    }
    if (lbh) sqlite3_blob_close(lbh);
    sqlite3_finalize(q);
    return ok && put();
}
}  // namespace

bool archive_unit(sqlite3* db, const std::string& dir, const State& st, const Unit& u, std::string* name, int64_t* seq_used, std::string* err,
                  const std::atomic<bool>* stop, double file_cap, Unit* rec, int64_t file_span_s) {
    *seq_used = 0;
    const std::string day = arch::day_of(u.day * 86400);
    // the file: the newest one when it is this store's, of this day and not full
    std::vector<arch::FileInfo> files = arch::list_files();
    arch::File f;
    // (round 8, K1: the part the record names as the newest - the same name and identity, readable now, holding exactly
    // the segments recorded there - or a new part; never any other file)
    const arch::FileInfo* nw = nullptr;
    const arch::Record rc0 = arch::rec_copy();
    if (rc0.loaded && rc0.store == st.store && rc0.newest > 0) {
        const auto rf = rc0.files.find(rc0.newest);
        if (rf != rc0.files.end())
            for (const auto& x : files) {
                if (x.name != rf->second.name || !x.recorded || !x.ok || x.replaced || x.seq != rc0.newest || x.ino != rf->second.ino) continue;
                std::set<int64_t> a, b;
                for (const auto& g : x.segs) a.insert(g.seg);
                for (const auto& r : rf->second.segs) b.insert(r.seg);
                if (a == b) nw = &x;
            }
        // (and the newest part of this store in the folder: a part made after it - one the store never committed,
        // adopted by the recovery - holds newer chunks; appending to an older part would put chunks out of order)
        for (const auto& x : files)
            if (nw && (x.store == st.store || (x.known && x.store.empty() && x.copy_of.empty())) && x.seq > rc0.newest) nw = nullptr;
    }
    int64_t ino0 = 0, seq_file = 0;
    bool opened = false;
    // (while a download copies that file the unit starts a new part: the rotation never waits for a copy)
    // (W24, By time: and while its seconds span less than file_span_s - the time rule deletes whole parts)
    if (nw && nw->ok && nw->store == st.store && nw->day == day && static_cast<double>(nw->bytes) < std::min(file_cap, static_cast<double>(arch::FILE_MAX_BYTES)) &&
        (file_span_s <= 0 || nw->t1 - nw->t0 < file_span_s))
        opened = f.open(dir + "/" + nw->name, false, nullptr, false);
    if (opened) {
        *name = nw->name;
        ino0 = nw->ino;
        seq_file = nw->seq;
    } else {
        int64_t seq = st.seq_next;
        for (const auto& x : files) seq = std::max(seq, x.seq + 1);
        std::string nm = day + arch::EXT;
        std::error_code ec;
        // (a name is taken only when it is known to be free: a check that fails is not "free" - the new file
        // would replace an archive)
        auto taken = [&](const std::string& n) {
            for (const auto& [sq, rf] : rc0.files)
                if (rf.name == n) return true;   // (round 9: a recorded part's name - missing now, it may come back)
            std::error_code ec2;
            const bool e = std::filesystem::exists(dir + "/" + n, ec2);
            return e || static_cast<bool>(ec2);
        };
        int i = 2;
        for (; taken(nm) && i < 100000; i++) nm = day + "_" + S(i) + arch::EXT;
        if (i >= 100000) {
            if (err) *err = "cannot find a free archive name";
            return false;
        }
        if (!f.create(dir + "/" + nm, st.store, seq, day, err, {{"recs_since", st.recs_since}, {"rebuild_k", st.rebuild_k}})) return false;
        *name = nm;
        *seq_used = seq;
        seq_file = seq;
        ino0 = arch::file_ino(dir + "/" + nm);
    }
    arch::Segment sg;
    sg.k0 = u.k0;
    sg.k1 = u.k1;
    sg.leg = u.legacy ? st.leg_step + 1 : 0;
    sg.raw = static_cast<int64_t>(u.est);
    int64_t seg = 0;
    if (!f.begin_segment(sg, &seg, err)) return false;
    std::set<int64_t> trs, sids;
    bool ok = true;
    auto span = [&](int64_t t_s) {
        sg.t0 = std::min(sg.t0, t_s);
        sg.t1 = std::max(sg.t1, t_s);
    };
    // each table in key order, 5000 rows a statement (short reads), the rows of
    // each track into its own block
    for (int tbl : {arch::T_SECS, arch::T_RECS, arch::T_MINS}) {
        const bool recs = tbl == arch::T_RECS;
        const char* name_tb = tbl == arch::T_SECS ? "secs" : recs ? "recs" : "mins";
        const char* cols = tbl == arch::T_SECS ? SECS_COLS : recs ? RECS_COLS : MINS_COLS;
        const std::string sql = std::string("SELECT ") + cols + " FROM " + name_tb + " WHERE (t, track) > (?1, ?2) AND" + unit_where(u, recs) +
                                " ORDER BY t, track LIMIT 5000";
        std::map<int64_t, std::vector<arch::SecRow>> bs;
        std::map<int64_t, std::vector<arch::RecRow>> br;
        std::map<int64_t, std::vector<arch::MinRow>> bm;
        int64_t ct = LLONG_MIN, ctr = LLONG_MIN;
        while (ok) {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db, sql.c_str(), -1, &q, nullptr) != SQLITE_OK) {
                if (err) *err = sqlite3_errmsg(db);
                ok = false;
                break;
            }
            sqlite3_bind_int64(q, 1, ct);
            sqlite3_bind_int64(q, 2, ctr);
            int got = 0, rc;
            while (ok && (rc = sqlite3_step(q)) == SQLITE_ROW) {
                got++;
                ct = sqlite3_column_int64(q, 0);
                ctr = sqlite3_column_int64(q, 1);
                trs.insert(ctr);
                if (tbl == arch::T_SECS) {
                    auto& v = bs[ctr];
                    v.emplace_back();
                    if (!read_sec(q, &v.back())) {
                        if (io_error(db)) break;
                        v.back().nf = 0, v.back().lobe.clear();   // (a damaged lobe: the second without it)
                    }
                    span(ct);
                    sg.secs++;
                    if (v.size() >= static_cast<size_t>(arch::SECS_BLOCK)) ok = put_block(f, seg, tbl, v, arch::encode_secs, err);
                } else if (recs) {
                    auto& v = br[ctr];
                    v.emplace_back();
                    if (!read_rec(q, &v.back())) {   // (a damaged spectrum: the row can't be exported - left out, as an export would)
                        v.pop_back();
                        if (io_error(db)) break;
                        continue;
                    }
                    sids.insert(v.back().sid);
                    span(fdiv(ct, 1000));
                    sg.recs++;
                    if (v.size() >= static_cast<size_t>(arch::RECS_BLOCK)) ok = put_block(f, seg, tbl, v, arch::encode_recs, err);
                } else {
                    auto& v = bm[ctr];
                    v.emplace_back();
                    if (!read_min(q, &v.back())) {
                        if (io_error(db)) break;
                        v.back().hist.assign(NB, 0);
                    }
                    span(ct);
                    sg.mins++;
                    if (v.size() >= static_cast<size_t>(arch::MINS_BLOCK)) ok = put_block(f, seg, tbl, v, arch::encode_mins, err);
                }
            }
            if (ok && rc != SQLITE_DONE) {   // (an I/O error in a row's value: rc is ROW, the loop broke)
                if (err) *err = std::string("read: ") + sqlite3_errmsg(db);
                ok = false;
            }
            sqlite3_finalize(q);
            if (!ok || got < 5000) break;
            if (stop && stop->load()) {
                if (err) *err = "the receiver is stopping";
                ok = false;
            }
        }
        for (auto& [k, v] : bs) ok = ok && put_block(f, seg, tbl, v, arch::encode_secs, err);
        for (auto& [k, v] : br) ok = ok && put_block(f, seg, tbl, v, arch::encode_recs, err);
        for (auto& [k, v] : bm) ok = ok && put_block(f, seg, tbl, v, arch::encode_mins, err);
    }
    // the IDs' pieces of its chunks (bearing_ids.hpp; none in a legacy unit): as they are, a block per track of
    // up to ID_BLOCK pieces, into the file's idblk - in the segment's transaction (nothing in both, nothing in neither)
    if (ok && !u.legacy) ok = archive_ids(db, f, seg, u, &trs, span, err);
    // the tracks and station IDs its rows name
    sqlite3_stmt* q = nullptr;
    if (ok && sqlite3_prepare_v2(db, "SELECT freq_hz, tid FROM tracks WHERE id=?", -1, &q, nullptr) == SQLITE_OK) {
        for (int64_t t : trs) {
            sqlite3_bind_int64(q, 1, t);
            int64_t fr = 0;
            std::string tid;
            if (sqlite3_step(q) == SQLITE_ROW) {
                fr = sqlite3_column_int64(q, 0);
                if (sqlite3_column_text(q, 1)) tid = reinterpret_cast<const char*>(sqlite3_column_text(q, 1));
            }
            sqlite3_reset(q);
            ok = ok && f.add_track(t, fr, tid, err);
        }
    }
    if (q) sqlite3_finalize(q);
    q = nullptr;
    if (ok && sqlite3_prepare_v2(db, "SELECT s FROM strs WHERE id=?", -1, &q, nullptr) == SQLITE_OK) {
        for (int64_t s : sids) {
            sqlite3_bind_int64(q, 1, s);
            std::string v;
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) v = reinterpret_cast<const char*>(sqlite3_column_text(q, 0));
            sqlite3_reset(q);
            ok = ok && f.add_str(s, v, err);
        }
    }
    if (q) sqlite3_finalize(q);
    if (!ok) {
        f.rollback();
        return false;
    }
    if (!f.commit_segment(seg, sg, err)) return false;
    f.close();
    arch::crash_point("arch:committed");   // (the test: the file replaced or renamed while the unit was written)
    // (round 8: the file at its name is still the one written - the same identity, the segment in it: else the unit
    // stays in the store - its segment went into a file that is not the recording's any more)
    {
        const std::string path = dir + "/" + *name;
        bool same = true;
        const int64_t ino1 = arch::file_ino(path, &same);
        const bool told = same;   // (its identity could be read)
        same = same && (ino0 == 0 || ino1 == ino0);
        const bool our_file = told && (ino0 == 0 || ino1 == ino0);
        if (same) {
            arch::File chk;
            same = chk.open(path, true, nullptr) && std::atoll(chk.meta("seq").c_str()) == seq_file && chk.meta("store") == st.store &&
                   scalar(chk.db(), "SELECT COUNT(*) FROM segs WHERE seg = " + S(seg) + " AND k0 = " + S(sg.k0) + " AND k1 = " + S(sg.k1) + " AND leg = " + S(sg.leg), 0) == 1;
        }
        if (!same) {
            if (err) *err = "the archive " + *name + " was changed while the unit was written: the unit stays in the store";
            // (the same file there - the segment could not be told in it: taken out again, as after a failed delete;
            // another file there: the segment went with the one written - nothing of it here. Not told, or not
            // taken out: the recovery decides before the next unit)
            const bool out = our_file && unappend(dir, *name, st, *seq_used > 0);
            if (rec && !out && (!told || our_file)) rec->rec_seq = -1;
            return false;
        }
        if (rec) {
            *rec = u;
            rec->rec_seq = seq_file;
            rec->rec_name = *name;
            rec->rec_ino = ino1 ? ino1 : ino0;
            rec->rec_seg.seg = seg;
            rec->rec_seg.k0 = sg.k0;
            rec->rec_seg.k1 = sg.k1;
            rec->rec_seg.leg = sg.leg;
            rec->rec_seg.t0 = sg.t0;
            rec->rec_seg.t1 = sg.t1;
        }
    }
    return true;
}

bool drop_unit(sqlite3* db, const Unit& u, int64_t seq_used, std::string* err) {
    if (!exec(db, "BEGIN IMMEDIATE", err)) return false;
    bool ok = exec(db, "DELETE FROM secs WHERE" + unit_where(u, false), err) && exec(db, "DELETE FROM mins WHERE" + unit_where(u, false), err) &&
              exec(db, "DELETE FROM recs WHERE" + unit_where(u, true), err);
    if (ok && !u.legacy)
        ok = exec(db, "DELETE FROM idp WHERE" + unit_where(u, false), err) &&
             exec(db, "DELETE FROM chunks WHERE k >= " + S(u.k0) + " AND k <= " + S(u.k1) + ";"
                      "INSERT OR REPLACE INTO meta(key, value) VALUES('k_done', CAST(MAX(" + S(u.k1) +
                      ", IFNULL((SELECT CAST(value AS INTEGER) FROM meta WHERE key='k_done'), 0)) AS TEXT))",
                  err);
    if (ok && u.legacy)
        ok = exec(db, "INSERT OR REPLACE INTO meta(key, value) VALUES('leg_step', CAST(IFNULL((SELECT CAST(value AS INTEGER) FROM meta WHERE key='leg_step'), 0) + 1 AS TEXT))", err);
    if (ok && seq_used > 0)
        ok = exec(db, "INSERT OR REPLACE INTO meta(key, value) VALUES('seq_next', '" + S(seq_used + 1) + "')", err);
    // (round 8: the segment recorded in its part - with the store's delete, or neither)
    arch::Record nrec;
    if (ok && u.rec_seq > 0) {
        nrec = arch::rec_with(arch::rec_copy(), u.rec_seq, u.rec_name, u.rec_ino, u.rec_seg, true, arch::day_of(u.day * 86400));
        ok = exec(db, "INSERT OR REPLACE INTO meta(key, value) VALUES('arch_files', " + sqlq(arch::rec_to_text(nrec)) + ")", err);
    }
    // no legacy row left: never looked for again (a full scan when none is left)
    if (ok && u.legacy) {
        bool none = true;
        for (const char* tb : {"secs", "mins", "recs"})
            none = none && scalar(db, std::string("SELECT 1 FROM ") + tb + " WHERE k IS NULL LIMIT 1", 0) == 0;
        if (none) ok = exec(db, "INSERT OR REPLACE INTO meta(key, value) VALUES('leg', '0')", err);
    }
    arch::crash_point("drop:commit-before");
    if (!ok || !exec(db, "COMMIT", err)) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return false;
    }
    if (u.rec_seq > 0) arch::rec_add(u.rec_seq, u.rec_name, u.rec_ino, u.rec_seg, true, arch::day_of(u.day * 86400));
    arch::crash_point("drop:commit-after");
    return true;
}

int recover(sqlite3* db, const std::string& dir, std::string* err, std::string* notice) {
    if (notice) notice->clear();
    State st;
    if (!read_state(db, &st)) {
        // (a store without an id has nothing to recover; a read that failed is no "nothing": the recovery fails)
        if (last_err().empty()) return 0;
        if (err) *err = "cannot read the store's state: " + last_err();
        return -1;
    }
    int n = 0;
    std::error_code ec;
    std::vector<std::filesystem::path> tmps;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string nm = it->path().filename().string();
        if (nm.size() > 8 && nm.compare(nm.size() - 8, 8, ".bha.tmp") == 0) tmps.push_back(it->path());
        if (nm.size() > 16 && nm.compare(nm.size() - 16, 16, ".bha.tmp-journal") == 0) tmps.push_back(it->path());
    }
    for (const auto& p : tmps) std::filesystem::remove(p, ec);
    // every archive opened for writing first: a crash in an archive's
    // transaction left a hot journal, which only a writer rolls back (until
    // then a read-only open fails: the file would list as damaged)
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string nm = it->path().filename().string();
        if (arch::valid_name(nm).empty()) continue;
        arch::File f;
        if (f.open(it->path().string(), false, nullptr)) f.segments();   // (a read: the journal is rolled back)
    }
    // (round 8: the record - made from the files for a store without one; parts the store never committed (seq at or
    // past its seq_next: a crash after a new part's first commit, a store older than its archives put back) adopted:
    // of each such seq the file with the most segments, the others are its copies)
    std::string mig_notice;
    rec_ensure(st, &mig_notice);
    if (notice) *notice = mig_notice;   // (round 9: the migration's words, once - also when the recovery waits)
    bool lcomplete = true;
    std::vector<arch::FileInfo> listed = arch::list_files(&lcomplete);
    {
        arch::Record rc = arch::rec_copy();
        std::map<int64_t, const arch::FileInfo*> a1;
        std::set<int64_t> several;   // (round 9: of several files of one seq none is adopted - never the name's order)
        const auto& all = listed;
        for (const auto& fi : all) {
            if (fi.recorded || fi.store != st.store || fi.seq < st.seq_next || rc.files.count(fi.seq)) continue;
            if (!fi.ok) {
                if (fi.known) several.insert(fi.seq);   // (another file of that seq, not readable now: can't tell)
                continue;
            }
            auto& c = a1[fi.seq];
            if (c) several.insert(fi.seq);
            c = &fi;
        }
        for (int64_t sq : several) a1.erase(sq);
        if (!a1.empty()) {
            for (const auto& [sq, fi] : a1) {
                arch::RecFile rf;
                rf.name = fi->name;
                rf.ino = fi->ino;
                rf.day = fi->day;
                for (const auto& g : fi->segs)
                    if (g.leg > 0 ? g.leg <= st.leg_step : st.left(g.k1)) rf.segs.push_back({g.seg, g.k0, g.k1, g.leg, g.t0, g.t1});
                rc.files[sq] = rf;
                if (sq > rc.newest) rc.newest = 0;   // (a part newer than the newest recorded one: the next unit a new part)
            }
            arch::rec_put(rc);
            lcomplete = true;
            listed = arch::list_files(&lcomplete);   // (the adopted files recorded now)
        }
    }
    arch::Record rec = arch::rec_copy();
    auto rec_sql = [&]() { return "INSERT OR REPLACE INTO meta(key, value) VALUES('arch_files', " + sqlq(arch::rec_to_text(rec)) + ");"; };
    // (round 8, D1: a block that did not decode read once more, on its own connection: a read that went wrong passes;
    // twice and the file is listed partly damaged - note_bad_block counts both)
    auto bad_block = [&](const std::string& file, int64_t id) {
        arch::note_bad_block(file, id);
        arch::File f2;
        std::string d2;
        if (!f2.open(dir + "/" + file, true, nullptr) || !f2.block_data(id, &d2)) return;
        sqlite3_stmt* q = nullptr;
        int tbl = 0;
        int64_t tr = 0;
        if (sqlite3_prepare_v2(f2.db(), "SELECT tbl, track FROM blocks WHERE id = ?", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, id);
            if (sqlite3_step(q) == SQLITE_ROW) tbl = sqlite3_column_int(q, 0), tr = sqlite3_column_int64(q, 1);
        }
        if (q) sqlite3_finalize(q);
        bool dec = false;
        if (tbl == arch::T_SECS) {
            std::vector<arch::SecRow> v;
            dec = arch::decode_secs(d2.data(), d2.size(), tr, &v);
        } else if (tbl == arch::T_RECS) {
            std::vector<arch::RecRow> v;
            dec = arch::decode_recs(d2.data(), d2.size(), tr, &v);
        } else if (tbl == arch::T_MINS) {
            std::vector<arch::MinRow> v;
            dec = arch::decode_mins(d2.data(), d2.size(), tr, &v, 0);
        }
        if (!dec) arch::note_bad_block(file, id);
    };
    // every segment of this store's archives: which have not left by the store's state
    struct Sg {
        int64_t k0, k1, leg, t0, t1, seg;
        std::string file;
        int64_t fseq = 0;
        bool inrec = false;   // (round 8: recorded there)
        bool unrec = false;   // (round 8: a file the record does not name - its numbers count, it is never written)
    };
    std::vector<Sg> segs;
    int64_t kmax = 0, legmax = 0, seqmax = 0;
    bool complete = true;
    std::set<std::string> unknown_files;   // files of this store it never made (seq at or past its seq_next)
    // (a file that may hold a cut rotation's segment - this store's, or one never read here - that can't be read NOW:
    // the recovery is incomplete; nothing may be archived or deleted until it is read, or until its error has
    // lasted DAMAGED_PASSES passes - then it is damage, and the recovery goes on without it)
    std::string waits;
    complete = lcomplete;
    for (const auto& fi : listed) {
        if (!fi.ok && !fi.damaged && !fi.missing && ((fi.store == st.store && (fi.recorded || fi.seq >= st.seq_next)) || !fi.known) && waits.empty())
            waits = "the archive " + fi.name + " could not be read now (" + fi.err + ")";
        if (fi.store != st.store) continue;
        // (a file not readable now still holds its numbers: its last known seq and chunks count)
        seqmax = std::max(seqmax, fi.seq);
        kmax = std::max(kmax, fi.k1);
        if (!fi.ok) continue;
        if (fi.seq >= st.seq_next) unknown_files.insert(fi.name);
        // (round 8, K2: only the recorded files are written; another file of this store counts for the store's chunk
        // numbers - unrec)
        const bool unrec = !fi.recorded;
        const auto rfi = unrec ? rec.files.end() : rec.files.find(fi.seq);
        arch::File f;
        if (!f.open(dir + "/" + fi.name, true, err)) continue;   // (not readable now: none of its segments is touched)
        sqlite3_stmt* q = nullptr;
        int rc = SQLITE_ERROR;
        if (sqlite3_prepare_v2(f.db(), "SELECT k0, k1, leg, t0, t1, seg FROM segs", -1, &q, nullptr) == SQLITE_OK)
            while ((rc = sqlite3_step(q)) == SQLITE_ROW)
            {
                Sg g{sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2), sqlite3_column_int64(q, 3), sqlite3_column_int64(q, 4),
                     sqlite3_column_int64(q, 5), fi.name, fi.seq};
                g.unrec = unrec;
                if (rfi != rec.files.end())
                    for (const auto& r : rfi->second.segs) g.inrec = g.inrec || (r.seg == g.seg && r.k0 == g.k0 && r.k1 == g.k1 && r.leg == g.leg);
                segs.push_back(g);
            }
        if (q) sqlite3_finalize(q);
        if (rc != SQLITE_DONE) {
            if (err) *err = "cannot read the segments of " + fi.name;
            return -1;
        }
    }
    if (!complete) {
        if (err) *err = "cannot list the archive folder";
        return -1;
    }
    for (const auto& s : segs) {
        if (s.leg == 0) kmax = std::max(kmax, s.k1);
        else legmax = std::max(legmax, s.leg);
    }
    if (!waits.empty()) {
        // (incomplete: nothing settled; the numbers the files hold - their last known ones too - are kept from new
        // chunks and new files meanwhile)
        // (2026-11-28: a failed read is no 1 - nothing written then; never below the store's own newest chunk + 1)
        bool ke = false;
        const int64_t kn0 = scalar(db, "SELECT CAST(value AS INTEGER) FROM meta WHERE key='k_next'", 1, &ke);
        const int64_t kst = scalar(db, "SELECT IFNULL(MAX(k), 0) FROM chunks", 0, &ke);
        const int64_t kn = std::max<int64_t>({1, kn0, kmax + 1, kst + 1});
        const int64_t sn = std::max(st.seq_next, seqmax + 1);
        if (!ke) exec(db, "BEGIN IMMEDIATE; INSERT OR REPLACE INTO meta(key, value) VALUES('k_next', '" + S(kn) + "'); INSERT OR REPLACE INTO meta(key, value) VALUES('seq_next', '" + S(sn) +
                     "'); COMMIT;",
             nullptr);
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        if (err) *err = waits;
        return -2;
    }
    // segments of this store whose chunk ranges overlap: a rotation cut between the archive's commit and the store's
    // delete left a segment in a file that could not be read at the next start; that file became damage, the unit
    // was archived again - and the file came back (its good copy put back): each such row once. Round 7 (W1): only
    // between files of DIFFERENT seq (copies - one seq - are no part of this: the listing names them), and a row
    // leaves the LATER file only when a file of an earlier seq holds the same row (its key and its contents - a minute
    // more complete in the later file stays there), every block of the earlier one read and decoded first (one that
    // does not decode: no row moves - the file counts toward damage). Overlaps are rare: only their segments are read
    {
        std::vector<size_t> ix;
        for (size_t i = 0; i < segs.size(); i++)
            if (segs[i].leg == 0 && segs[i].inrec) ix.push_back(i);   // (round 8: the record's segments)
        std::sort(ix.begin(), ix.end(), [&](size_t a, size_t b) { return segs[a].k0 != segs[b].k0 ? segs[a].k0 < segs[b].k0 : segs[a].k1 < segs[b].k1; });
        std::set<size_t> inv;
        int64_t reach = INT64_MIN;
        size_t reach_i = 0;
        for (size_t i : ix) {
            if (reach != INT64_MIN && segs[i].k0 <= reach && segs[reach_i].fseq != segs[i].fseq) inv.insert(i), inv.insert(reach_i);
            if (segs[i].k1 > reach || reach == INT64_MIN) reach = segs[i].k1, reach_i = i;
        }
        if (!inv.empty()) {
            std::vector<size_t> order(inv.begin(), inv.end());
            // (round 8: a file kept by hand before every program file - a row both hold leaves the program's file,
            // which the limits may delete; then by seq)
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return segs[a].fseq != segs[b].fseq ? segs[a].fseq < segs[b].fseq : segs[a].seg < segs[b].seg; });
            // pass 1: each key's first holder by seq, and its row's contents (encoded alone)
            std::map<std::tuple<int, int64_t, int64_t>, std::pair<size_t, size_t>> keeper;   // key -> (order index, contents hash)
            std::map<std::tuple<int, int64_t, int64_t>, std::set<size_t>> earlier_rows;          // key -> contents of every earlier holder
            auto read_seg = [&](const Sg& g, auto&& each) {   // each(block id, tbl, track, rows decoded): false = stop
                arch::File f;
                if (!f.open(dir + "/" + g.file, true, err)) return false;
                sqlite3_stmt* q = nullptr;
                bool ok = sqlite3_prepare_v2(f.db(), "SELECT id, tbl, track, data FROM blocks WHERE seg = ?", -1, &q, nullptr) == SQLITE_OK;
                int rc = SQLITE_ERROR;
                if (ok) {
                    sqlite3_bind_int64(q, 1, g.seg);
                    while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
                        const int64_t id = sqlite3_column_int64(q, 0);
                        // (round 8, D1: a block that does not decode is left as it is - its rows are compared with none,
                        // nothing of it is rewritten; it is counted, the file is partly damaged)
                        if (!each(id, sqlite3_column_int(q, 1), sqlite3_column_int64(q, 2), sqlite3_column_blob(q, 3), static_cast<size_t>(sqlite3_column_bytes(q, 3))))
                            bad_block(g.file, id);
                    }
                }
                if (q) sqlite3_finalize(q);
                if (!ok || rc != SQLITE_DONE) {
                    if (err && err->empty()) *err = "cannot read the segments of " + g.file;
                    return false;
                }
                return true;
            };
            auto hrow = [](const std::string& enc) { return std::hash<std::string>{}(enc); };
            for (size_t oi = 0; oi < order.size(); oi++) {
                const Sg& g = segs[order[oi]];
                const bool ok = read_seg(g, [&](int64_t, int tbl, int64_t tr, const void* d, size_t nb) {
                    auto note = [&](int64_t t, size_t h) {
                        const auto key = std::make_tuple(tbl, t, tr);
                        keeper.emplace(key, std::make_pair(oi, h));
                        earlier_rows[key].insert(h ^ (static_cast<size_t>(g.fseq) * 0x9e3779b97f4a7c15ULL));
                    };
                    if (tbl == arch::T_SECS) {
                        std::vector<arch::SecRow> v;
                        if (!arch::decode_secs(d, nb, tr, &v)) return false;
                        for (const auto& r : v) note(r.t, hrow(arch::encode_secs({r})));
                    } else if (tbl == arch::T_RECS) {
                        std::vector<arch::RecRow> v;
                        if (!arch::decode_recs(d, nb, tr, &v)) return false;
                        for (const auto& r : v) note(r.t, hrow(arch::encode_recs({r})));
                    } else if (tbl == arch::T_MINS) {
                        std::vector<arch::MinRow> v;
                        if (!arch::decode_mins(d, nb, tr, &v)) return false;
                        for (const auto& r : v) note(r.t, hrow(arch::encode_mins({r})));
                    }
                    return true;
                });
                if (!ok) return -1;
            }
            // (a row of segment oi with this key and contents: held by a file of an earlier seq?)
            auto held_earlier = [&](const std::tuple<int, int64_t, int64_t>& key, size_t h, int64_t fseq) {
                const auto it = earlier_rows.find(key);
                if (it == earlier_rows.end()) return false;
                for (size_t oj = 0; oj < order.size(); oj++) {
                    const int64_t s2 = segs[order[oj]].fseq;
                    if (s2 < fseq && it->second.count(h ^ (static_cast<size_t>(s2) * 0x9e3779b97f4a7c15ULL))) return true;
                }
                return false;
            };
            // pass 2: each segment without the rows another one keeps (a block rewritten, or deleted when empty; a
            // segment without blocks deleted) - one transaction a file
            int changed = 0;
            for (size_t oi = 0; oi < order.size(); oi++) {
                const Sg& g = segs[order[oi]];
                struct Upd {
                    int64_t id;
                    std::string data;
                    int64_t t0, t1, n;
                };
                std::vector<Upd> upd;
                std::vector<int64_t> del;
                const bool ok = read_seg(g, [&](int64_t id, int tbl, int64_t tr, const void* d, size_t nb) {
                    // (a row stays unless a file of an earlier seq holds the same row)
                    auto keep_row = [&](int64_t t, const std::string& enc) { return !held_earlier(std::make_tuple(tbl, t, tr), hrow(enc), g.fseq); };
                    if (tbl == arch::T_SECS) {
                        std::vector<arch::SecRow> v, w;
                        if (!arch::decode_secs(d, nb, tr, &v)) return false;
                        for (auto& r : v)
                            if (keep_row(r.t, arch::encode_secs({r}))) w.push_back(std::move(r));
                        if (w.size() == v.size()) return true;
                        if (w.empty()) del.push_back(id);
                        else upd.push_back({id, arch::encode_secs(w), w.front().t, w.back().t, static_cast<int64_t>(w.size())});
                    } else if (tbl == arch::T_RECS) {
                        std::vector<arch::RecRow> v, w;
                        if (!arch::decode_recs(d, nb, tr, &v)) return false;
                        for (auto& r : v)
                            if (keep_row(r.t, arch::encode_recs({r}))) w.push_back(std::move(r));
                        if (w.size() == v.size()) return true;
                        if (w.empty()) del.push_back(id);
                        else upd.push_back({id, arch::encode_recs(w), w.front().t, w.back().t, static_cast<int64_t>(w.size())});
                    } else if (tbl == arch::T_MINS) {
                        std::vector<arch::MinRow> v, w;
                        if (!arch::decode_mins(d, nb, tr, &v)) return false;
                        for (auto& r : v)
                            if (keep_row(r.t, arch::encode_mins({r}))) w.push_back(std::move(r));
                        if (w.size() == v.size()) return true;
                        if (w.empty()) del.push_back(id);
                        else upd.push_back({id, arch::encode_mins(w), w.front().t, w.back().t, static_cast<int64_t>(w.size())});
                    }
                    return true;
                });
                if (!ok) return -1;
                if (upd.empty() && del.empty()) continue;
                arch::File f;
                if (!f.open(dir + "/" + g.file, false, err)) return -1;
                bool w = exec(f.db(), "BEGIN IMMEDIATE", err);
                for (const auto& u : upd) {
                    sqlite3_stmt* q = nullptr;
                    w = w && sqlite3_prepare_v2(f.db(), "UPDATE blocks SET data=?, n=?, t0=?, t1=?, codec=? WHERE id=?", -1, &q, nullptr) == SQLITE_OK;
                    if (w) {
                        sqlite3_bind_blob(q, 1, u.data.data(), static_cast<int>(u.data.size()), SQLITE_STATIC);
                        sqlite3_bind_int64(q, 2, u.n);
                        sqlite3_bind_int64(q, 3, u.t0);
                        sqlite3_bind_int64(q, 4, u.t1);
                        sqlite3_bind_int(q, 5, u.data.size() > 1 ? static_cast<uint8_t>(u.data[1]) : 1);
                        sqlite3_bind_int64(q, 6, u.id);
                        w = sqlite3_step(q) == SQLITE_DONE;
                    }
                    if (q) sqlite3_finalize(q);
                    w = w && !u.data.empty();
                }
                for (int64_t id : del) w = w && exec(f.db(), "DELETE FROM blocks WHERE id = " + S(id), err);
                const std::string sg = S(g.seg);
                w = w && exec(f.db(), "UPDATE segs SET recs = (SELECT IFNULL(SUM(n), 0) FROM blocks WHERE seg = " + sg + " AND tbl = " + S(arch::T_RECS) +
                                          "), secs = (SELECT IFNULL(SUM(n), 0) FROM blocks WHERE seg = " + sg + " AND tbl = " + S(arch::T_SECS) +
                                          "), mins = (SELECT IFNULL(SUM(n), 0) FROM blocks WHERE seg = " + sg + " AND tbl = " + S(arch::T_MINS) + ") WHERE seg = " + sg,
                              err);
                w = w && exec(f.db(), "COMMIT", err);
                if (!w) {
                    sqlite3_exec(f.db(), "ROLLBACK", nullptr, nullptr, nullptr);
                    if (err && err->empty()) *err = "cannot repair " + g.file;
                    return -1;
                }
                changed++;
            }
            if (changed > 0) {
                n += changed;
                // (the segments read again: one may be gone)
                std::vector<Sg> keep_segs;
                for (const auto& g : segs) {
                    arch::File f;
                    if (!f.open(dir + "/" + g.file, true, err)) return -1;
                    if (scalar(f.db(), "SELECT COUNT(*) FROM segs WHERE seg = " + S(g.seg), -1) > 0) keep_segs.push_back(g);
                }
                segs.swap(keep_segs);
            }
        }
    }
    std::sort(segs.begin(), segs.end(), [](const Sg& a, const Sg& b) { return a.leg != b.leg ? a.leg < b.leg : a.k0 < b.k0; });
    // the rows (table, t, track) of a segment, read from its file - the proof that the store's rows of its range are
    // copies of them
    auto seg_keys = [&](const Sg& s, std::set<std::tuple<int, int64_t, int64_t>>* keys, bool* bad) {
        arch::File f;
        if (!f.open(dir + "/" + s.file, true, err)) return false;
        sqlite3_stmt* q = nullptr;
        bool ok = sqlite3_prepare_v2(f.db(), "SELECT tbl, track, data, id FROM blocks WHERE seg = ?", -1, &q, nullptr) == SQLITE_OK;
        int rc = SQLITE_ERROR;
        if (ok) {
            sqlite3_bind_int64(q, 1, s.seg);
            while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
                const int tbl = sqlite3_column_int(q, 0);
                const int64_t tr = sqlite3_column_int64(q, 1);
                const void* d = sqlite3_column_blob(q, 2);
                const size_t n = static_cast<size_t>(sqlite3_column_bytes(q, 2));
                bool dec = true;
                if (tbl == arch::T_SECS) {
                    std::vector<arch::SecRow> v;
                    dec = arch::decode_secs(d, n, tr, &v);
                    for (const auto& r : v) keys->insert({1, r.t, tr});
                } else if (tbl == arch::T_RECS) {
                    std::vector<arch::RecRow> v;
                    dec = arch::decode_recs(d, n, tr, &v);
                    for (const auto& r : v) keys->insert({2, r.t, tr});
                } else {
                    std::vector<arch::MinRow> v;
                    dec = arch::decode_mins(d, n, tr, &v, 0);
                    for (const auto& r : v) keys->insert({3, r.t, tr});
                }
                // (round 8, D1: counted - the file is partly damaged; the segment's rows can't all be told)
                if (!dec) {
                    *bad = true;
                    bad_block(s.file, sqlite3_column_int64(q, 3));
                }
            }
        }
        if (q) sqlite3_finalize(q);
        if (!ok || rc != SQLITE_DONE) {
            if (err) *err = "cannot read the segments of " + s.file;
            return false;
        }
        return true;
    };
    int older = 0;   // segments holding all of the store's rows of their range and more (an older copy put back)
    // the store's rows of a range (chunk rows, or legacy rows of a span): 0 none, 1 all in the segment, 2 others too
    // (round 9) the minutes any segment of this store's archives holds (read once, on the first chunk-by-chunk check)
    std::set<std::pair<int64_t, int64_t>> arch_mins;
    bool arch_mins_read = false;
    auto store_vs_seg = [&](const Sg& s, int* verdict, bool mins_anywhere = false) {
        const std::string wk = s.leg > 0 ? " WHERE k IS NULL AND t >= " + S(s.t0) + " AND t <= " + S(s.t1) : " WHERE k >= " + S(s.k0) + " AND k <= " + S(s.k1);
        const std::string wr = s.leg > 0 ? " WHERE k IS NULL AND t >= " + S(s.t0 * 1000) + " AND t <= " + S(s.t1 * 1000 + 999) : wk;
        std::vector<std::tuple<int, int64_t, int64_t>> mine;
        for (const auto& [tbl, sql] : std::vector<std::pair<int, std::string>>{{1, "SELECT t, track FROM secs" + wk}, {2, "SELECT t, track FROM recs" + wr}, {3, "SELECT t, track FROM mins" + wk}}) {
            sqlite3_stmt* q = nullptr;
            int rc = SQLITE_ERROR;
            if (sqlite3_prepare_v2(db, sql.c_str(), -1, &q, nullptr) == SQLITE_OK)
                while ((rc = sqlite3_step(q)) == SQLITE_ROW) mine.push_back({tbl, sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1)});
            if (q) sqlite3_finalize(q);
            if (rc != SQLITE_DONE) {
                if (err) *err = "cannot read the store's rows";
                return false;
            }
        }
        bool e = false;
        const int64_t nch = s.leg > 0 ? 0 : scalar(db, "SELECT COUNT(*) FROM chunks" + wk, 0, &e);
        if (e) {
            if (err) *err = "cannot read the store's chunks";
            return false;
        }
        if (mine.empty() && nch == 0) {
            *verdict = 0;
            return true;
        }
        std::set<std::tuple<int, int64_t, int64_t>> keys;
        bool bad = false;
        if (!seg_keys(s, &keys, &bad)) return false;
        if (bad) {
            // (round 8, D1: a block of it does not decode - which of the store's rows it holds can't be told: it is never
            // taken for a copy of them, nothing is settled by it; the store keeps its rows - archived again, a new part)
            *verdict = 3;
            return true;
        }
        *verdict = 1;
        for (const auto& x : mine)
            if (!keys.count(x) && !(mins_anywhere && std::get<0>(x) == 3 && arch_mins.count({std::get<1>(x), std::get<2>(x)}))) *verdict = 2;
        // (every row of the store in it, and it holds rows the store does not: the store is an OLDER copy - rows
        // recorded after it were archived with them - not a rotation interrupted between commit and delete)
        if (*verdict == 1 && keys.size() > mine.size()) older++;
        return true;
    };
    // a file this store never made (a rotation interrupted before the store's commit leaves one, every row of which
    // the store still holds) with a segment the store holds none of: another copy of the store wrote it after this
    // one - the store is an OLDER copy (its chunk numbers may all have left: the other copy's units then lie below
    // its k_done)
    for (const auto& s : segs) {
        if (!unknown_files.count(s.file)) continue;
        int verdict = 0;
        if (!store_vs_seg(s, &verdict)) return -1;
        if (verdict == 0) older++;
    }
    int rolled = 0, counted = 0, renumbered = 0;
    // (round 9: the archived chunk ranges the store held - in recorded files or not; one is what an interrupted rotation
    // leaves, more is an older copy of the store - a spare of a part is the same range)
    std::set<std::pair<int64_t, int64_t>> held_ranges;
    auto exec_or = [&](const std::string& sql) {
        if (exec(db, sql, err)) return true;
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return false;
    };
    std::vector<Sg> conflicts;
    // a chunk segment the store holds every row of (an interrupted rotation, an older copy's chunks archived since):
    // the store's copies go; one it holds none of: counted as left (k_extra)
    // (round 8: a segment the recovery settles - its rows out of the store, or counted as left - is the recording's:
    // recorded in its part with the store's change)
    auto adopt = [&](const Sg& s) {
        if (s.unrec) return;
        auto it = rec.files.find(s.fseq);
        if (it == rec.files.end() || it->second.name != s.file || s.inrec) return;
        it->second.segs.push_back({s.seg, s.k0, s.k1, s.leg, s.t0, s.t1});
    };
    // the store's ID pieces (bearing_ids.hpp) of chunks k0..k1 that the segment holds - copies, deleted with its
    // other rows (SQL into *sql). A piece the segment lacks (an older program archived the chunk: its segments hold
    // no IDs) stays: the start gives it a new chunk (Worker::ids_stranded) - never deleted unarchived
    auto idp_copies = [&](const Sg& s, int64_t k0, int64_t k1, std::string* sql) {
        sql->clear();
        std::vector<std::tuple<int64_t, int64_t, int64_t>> mine;
        {
            sqlite3_stmt* q = nullptr;
            int rc = SQLITE_ERROR;
            if (sqlite3_prepare_v2(db, ("SELECT track, t, k FROM idp WHERE k >= " + S(k0) + " AND k <= " + S(k1)).c_str(), -1, &q, nullptr) == SQLITE_OK)
                while ((rc = sqlite3_step(q)) == SQLITE_ROW) mine.push_back({sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1), sqlite3_column_int64(q, 2)});
            if (q) sqlite3_finalize(q);
            if (rc != SQLITE_DONE) {
                if (err) *err = "cannot read the store's ID pieces";
                return false;
            }
        }
        if (mine.empty()) return true;
        arch::File f;
        std::set<std::tuple<int64_t, int64_t, int64_t>> keys;
        if (!f.open(dir + "/" + s.file, true, nullptr) || !f.id_keys(s.seg, &keys)) return true;   // (not told: kept - the start renumbers them)
        for (const auto& [tr, t, k] : mine)
            if (keys.count({tr, t, k})) *sql += "DELETE FROM idp WHERE track = " + S(tr) + " AND t = " + S(t) + " AND k = " + S(k) + "; ";
        return true;
    };
    auto settle = [&](const Sg& s, int verdict) {
        const std::string w = " WHERE k >= " + S(s.k0) + " AND k <= " + S(s.k1);
        adopt(s);
        if (verdict == 1) {
            std::string idd;
            if (!idp_copies(s, s.k0, s.k1, &idd)) return false;
            if (!exec_or("BEGIN IMMEDIATE; DELETE FROM secs" + w + "; DELETE FROM mins" + w + "; DELETE FROM recs" + w + "; DELETE FROM chunks" + w + "; " + idd + rec_sql() + " COMMIT;")) return false;
            arch::rec_put(rec, false);
            rolled++;
        } else {
            counted++;
        }
        st.k_extra.push_back({s.k0, s.k1});
        n++;
        return true;
    };
    // (2026-11-29: a legacy step BELOW a recorded one was archived by the program - the files holding it are its archive,
    // recorded or not (a part and its spare: neither adopted). Settled from them too - else the recorded later step moved
    // leg_step past it while the store still held its rows: read twice; found by the randomized run, seed 9525)
    int64_t rec_leg_max = 0;
    for (const auto& s : segs)
        if (s.leg > 0 && !s.unrec) rec_leg_max = std::max(rec_leg_max, s.leg);
    for (const auto& s : segs) {
        // (each range checked against the store: a copy goes, other rows stay)
        if (s.leg > 0 && s.unrec && s.leg >= rec_leg_max) continue;   // (a legacy step: only the recorded files say it)
        if (s.leg > 0) {
            if (s.leg <= st.leg_step) continue;
            // legacy rows of its span still in the store, every one of them in the segment: copies - they go (the
            // archive keeps them); rows that are not in it stay
            const std::string w = " WHERE k IS NULL AND t >= " + S(s.t0) + " AND t <= " + S(s.t1);
            int verdict = 0;
            if (!store_vs_seg(s, &verdict)) return -1;
            if (verdict == 3) {
                if (err) *err = "cannot read the segments of " + s.file + " (a block that does not decode)";
                return -1;   // (a legacy step: the order of the steps - the recovery fails, RECOVER_WAIT bounds it)
            }
            const int64_t held = verdict == 1 ? 1 : 0;
            adopt(s);
            if (held > 0) {
                if (!exec_or("BEGIN IMMEDIATE; DELETE FROM secs" + w + "; DELETE FROM mins" + w + "; DELETE FROM recs WHERE k IS NULL AND t >= " + S(s.t0 * 1000) + " AND t <= " +
                             S(s.t1 * 1000 + 999) + "; COMMIT;"))
                    return -1;
                rolled++;
            } else {
                counted++;
            }
            if (!exec_or("BEGIN IMMEDIATE; INSERT OR REPLACE INTO meta(key, value) VALUES('leg_step', '" + S(s.leg) + "'); " + rec_sql() + " COMMIT;")) return -1;
            arch::rec_put(rec, false);
            st.leg_step = s.leg;
            n++;
            continue;
        }
        if (st.left(s.k1)) continue;
        int verdict = 0;
        if (!store_vs_seg(s, &verdict)) return -1;
        if (verdict == 3) continue;   // (D1: cannot tell - the store keeps its rows)
        if (verdict == 2) {
            conflicts.push_back(s);   // (judged when every proven copy is gone - below)
            continue;
        }
        if (s.unrec) {
            // (a file the record does not name: the store keeps rows it holds too - they are archived into a part of
            // the program's; a range only it holds counts as left, its rows are read from it)
            if (verdict == 0) {
                st.k_extra.push_back({s.k0, s.k1});
                counted++;
                n++;
            } else if (verdict == 1) {
                held_ranges.insert({s.k0, s.k1});   // (round 9: the store holds an archived range - counted for the notice)
            }
            continue;
        }
        if (verdict == 1) held_ranges.insert({s.k0, s.k1});
        if (!settle(s, verdict)) return -1;
    }
    // the segments whose range held other rows of the store too, judged again now that every proven copy is gone:
    // still other rows - chunk numbers of two stores (one moved away while another archived): the store's chunks from
    // there on move after every archived one (their order kept), the segment counts as left
    for (const auto& s : conflicts) {
        int verdict = 0;
        if (!store_vs_seg(s, &verdict)) return -1;
        if (verdict == 3) continue;
        if (verdict == 2) {
            // chunk by chunk first: a chunk of the range every row of which the segment holds is a copy - it goes (a
            // segment of an older rotation may span numbers it does not hold: a chunk there is no collision)
            std::vector<int64_t> ks;
            {
                sqlite3_stmt* q = nullptr;
                int rc = SQLITE_ERROR;
                const std::string r = " WHERE k >= " + S(s.k0) + " AND k <= " + S(s.k1);
                if (sqlite3_prepare_v2(db, ("SELECT k FROM chunks" + r + " UNION SELECT k FROM secs" + r + " UNION SELECT k FROM recs" + r + " UNION SELECT k FROM mins" + r).c_str(),
                                       -1, &q, nullptr) == SQLITE_OK)
                    while ((rc = sqlite3_step(q)) == SQLITE_ROW) ks.push_back(sqlite3_column_int64(q, 0));
                if (q) sqlite3_finalize(q);
                if (rc != SQLITE_DONE) {
                    if (err) *err = "cannot read the store's chunks";
                    return -1;
                }
            }
            if (!s.unrec && !ks.empty() && !arch_mins_read) {
                // (a minute's row moves with its newest second: the store's older version of a minute an archived later
                // chunk holds is a copy too)
                arch_mins_read = true;
                for (const auto& g : segs) {
                    if (g.leg > 0) continue;
                    std::set<std::tuple<int, int64_t, int64_t>> kk;
                    bool bad2 = false;
                    if (!seg_keys(g, &kk, &bad2)) return -1;
                    for (const auto& [tb, t, tr] : kk)
                        if (tb == 3) arch_mins.insert({t, tr});
                }
            }
            for (int64_t k : ks) {
                if (s.unrec) break;   // (no row of the store deleted for a file the record does not name)
                Sg one = s;
                one.k0 = one.k1 = k;
                int v1 = 0;
                if (!store_vs_seg(one, &v1, true)) return -1;
                if (v1 != 1) continue;   // (3: cannot tell - kept)
                const std::string w1 = " WHERE k = " + S(k);
                std::string idd;
                if (!idp_copies(s, k, k, &idd)) return -1;
                if (!exec_or("BEGIN IMMEDIATE; DELETE FROM secs" + w1 + "; DELETE FROM mins" + w1 + "; DELETE FROM recs" + w1 + "; DELETE FROM chunks" + w1 + "; " + idd + "COMMIT;")) return -1;
                rolled++;
            }
            if (!store_vs_seg(s, &verdict)) return -1;
            if (verdict == 3) continue;
        }
        if (verdict == 2) {
            bool e2 = false;
            const int64_t kmax_store = scalar(db, "SELECT MAX(k) FROM chunks", 0, &e2);
            if (e2) {
                if (err) *err = "cannot read the store's chunks";
                return -1;
            }
            const int64_t base = std::max({kmax, kmax_store, static_cast<int64_t>(std::atoll(text(db, "SELECT value FROM meta WHERE key='k_next'").c_str()))}) + 1;
            // (2026-11-29: from the store's lowest chunk that has not left, not from the segment's first: a store chunk
            // below the range, left where it was, was archived later into a newer part than the range's - the archives
            // out of their order, P7; found by the randomized run after the 8-bit lobes, seed 9524 rare)
            const int64_t kmin_unleft = scalar(db, "SELECT MIN(k) FROM (SELECT MIN(k) AS k FROM chunks WHERE k > " + S(st.k_done) + " UNION ALL SELECT MIN(k) FROM secs WHERE k > " +
                                                       S(st.k_done) + " UNION ALL SELECT MIN(k) FROM recs WHERE k > " + S(st.k_done) + " UNION ALL SELECT MIN(k) FROM mins WHERE k > " +
                                                       S(st.k_done) + ")",
                                               s.k0, &e2);
            if (e2) {
                if (err) *err = "cannot read the store's chunks";
                return -1;
            }
            const int64_t from = std::min(s.k0, kmin_unleft);
            const std::string d = S(base - from);
            const std::string ww = " WHERE k >= " + S(from);
            adopt(s);
            // (two steps: the new numbers never meet the old ones - every new one is above every old one)
            if (!exec_or("BEGIN IMMEDIATE; UPDATE chunks SET k = k + " + d + ww + "; UPDATE secs SET k = k + " + d + ww + "; UPDATE recs SET k = k + " + d + ww +
                         "; UPDATE mins SET k = k + " + d + ww + "; UPDATE idp SET k = k + " + d + ww +
                         // (the conversion's chunk moves with them: its seconds stay rebuildable)
                         "; UPDATE meta SET value = CAST(CAST(value AS INTEGER) + " + d + " AS TEXT) WHERE key = 'rebuild_k' AND CAST(value AS INTEGER) >= " + S(from) +
                         " AND CAST(value AS INTEGER) > 0; INSERT OR REPLACE INTO meta(key, value) VALUES('k_next', CAST(" + S(base) + " + (SELECT IFNULL(MAX(k), 0) FROM chunks) - " +
                         S(base) + " + 1 AS TEXT)); " +
                         // (recordings, round 4: a mark's chunk number is void after a renumbering - its count)
                         "INSERT OR REPLACE INTO meta(key, value) VALUES('k_renum', CAST(IFNULL((SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'k_renum'), 0) + 1 AS TEXT)); " +
                         rec_sql() + " COMMIT;"))
                return -1;
            arch::rec_put(rec, false);
            renumbered++;
            st.k_extra.push_back({s.k0, s.k1});
            counted++;
            n++;
            continue;
        }
        if (s.unrec) {
            if (verdict == 0) {
                st.k_extra.push_back({s.k0, s.k1});
                counted++;
                n++;
            }
            continue;
        }
        if (!settle(s, verdict)) return -1;
    }
    // k_done: every chunk up to it is out of the store; the ranges above it the archives hold, counted as left
    bool e = false;
    const int64_t kmin_store = scalar(db, "SELECT MIN(k) FROM (SELECT MIN(k) AS k FROM chunks UNION ALL SELECT MIN(k) FROM secs UNION ALL SELECT MIN(k) FROM recs UNION ALL SELECT MIN(k) FROM mins)", 0, &e);
    // (2026-11-28: k_next read with its error - a failed read was taken for 1 and k_next written back below the store's
    // own chunks, the next chunks then took their numbers; and never below the store's newest chunk + 1)
    const int64_t kmax_store = scalar(db, "SELECT MAX(k) FROM (SELECT MAX(k) AS k FROM chunks UNION ALL SELECT MAX(k) FROM secs UNION ALL SELECT MAX(k) FROM recs UNION ALL SELECT MAX(k) FROM mins)", 0, &e);
    const int64_t k_next = std::max<int64_t>({1, scalar(db, "SELECT CAST(value AS INTEGER) FROM meta WHERE key='k_next'", 1, &e), kmax_store + 1});
    if (e) {
        if (err) *err = "cannot read the store's chunks";
        return -1;
    }
    const int64_t k_done = std::max(st.k_done, kmin_store > 0 ? kmin_store - 1 : std::max(kmax, k_next - 1));
    std::vector<std::pair<int64_t, int64_t>> ex;
    std::sort(st.k_extra.begin(), st.k_extra.end());
    for (const auto& [a, b] : st.k_extra) {
        if (b <= k_done) continue;
        if (!ex.empty() && a <= ex.back().second + 1) ex.back().second = std::max(ex.back().second, b);
        else ex.push_back({a, b});
    }
    const int64_t k_next2 = std::max(k_next, kmax + 1), seq_next2 = std::max(st.seq_next, seqmax + 1);
    if (!exec_or("BEGIN IMMEDIATE; INSERT OR REPLACE INTO meta(key, value) VALUES('k_done', '" + S(k_done) + "'); INSERT OR REPLACE INTO meta(key, value) VALUES('k_extra', '" +
                 ranges_text(ex) + "'); INSERT OR REPLACE INTO meta(key, value) VALUES('k_next', '" + S(k_next2) + "'); INSERT OR REPLACE INTO meta(key, value) VALUES('seq_next', '" +
                 S(seq_next2) + "'); " + rec_sql() + " COMMIT;"))
        return -1;
    arch::rec_put(rec, false);
    // an interrupted rotation leaves one segment the store still held; anything more is an older copy of the store
    if (notice && (counted > 0 || rolled > 1 || held_ranges.size() > 1 || k_next2 > k_next || renumbered > 0 || older > 0))
        *notice = "an older copy of the recording was found: " + std::to_string(rolled) + " archived part(s) it still held were removed from it, " +
                  std::to_string(counted) + " part(s) only the archives hold are kept - no row was lost" + (mig_notice.empty() ? std::string() : "; " + mig_notice);
    (void)legmax;
    return n;
}

bool unappend(const std::string& dir, const std::string& name, const State& st, bool new_file) {
    arch::File f;
    if (!f.open(dir + "/" + name, false, nullptr)) return false;
    if (f.drop_uncommitted(st.k_done, st.leg_step, st.keep_sql()) < 0) return false;
    const bool empty = new_file && f.segments() == 0;
    f.close();
    std::error_code ec;
    if (empty && arch::rec_journal(name) && std::filesystem::remove(dir + "/" + name, ec)) arch::rec_forget(name);
    return true;
}

std::vector<arch::FileInfo> store_files(const std::string& store, std::vector<arch::FileInfo>* missing, bool* complete, bool* passing, const State* st) {
    std::vector<arch::FileInfo> v;
    if (missing) missing->clear();
    if (passing) *passing = false;
    bool comp = true;
    auto all = arch::list_files(&comp);
    const bool norec = !(arch::rec_copy().loaded && arch::rec_copy().store == store);   // (no record of it: as before round 8)
    // (this store's newest file - the only one a rotation appends to - may hold more than its last known span: its
    // rows since are known to none but the file itself)
    int64_t newest = -1;
    for (const auto& f : all)
        if ((f.ok || f.known) && f.store == store) newest = std::max(newest, f.seq);
    for (auto& f : all) {
        if (f.missing) continue;   // (round 9: the record's - its segments read elsewhere, or the readers told)
        // (a file of this store - or one never read here - that can't be read NOW, not damage: the oldest first
        // can't be told this pass; it is damage after DAMAGED_PASSES passes, then the rest go on without it)
        // (round 8: a file the record does not name stops nothing - the limits never take it)
        if (passing && !f.ok && !f.damaged && (!f.known || (f.store == store && (f.recorded || norec)))) *passing = true;
        if (!f.ok && !f.known && !f.damaged) {
            // a file never read here that fails with a PASSING error (busy, an I/O error): it may be one of this
            // store's (its last known state lost with a crash before it was kept) - its span unknown, a reader of
            // any span says so; damage SQLite found in it, or a passing error that lasted DAMAGED_PASSES passes
            // (a permission, a medium that does not come back): no part of this store's recording any more for
            // the readers (junk - listed with its text, Delete works)
            if (missing) {
                f.t0 = -(int64_t{1} << 40);   // (every span: +-35,000 years - the readers multiply by 1000)
                f.t1 = int64_t{1} << 40;
                missing->push_back(std::move(f));
            }
            continue;
        }
        if (store.empty() || f.store != store) continue;
        if (f.ok) {
            v.push_back(std::move(f));
        } else if (f.known && (f.recorded || norec || !f.damaged) && missing) {
            // (round 8: what an unrecorded one held that matters is the record's - when it is damaged; round 9: one not
            // readable NOW - a passing error - may hold the only copy of rows (kept by hand): the readers are told to try
            // again, never left without them silently)
            if (f.seq == newest) {
                f.t0 = -(int64_t{1} << 40);
                f.t1 = int64_t{1} << 40;
            }
            missing->push_back(std::move(f));
        }
    }
    // round 8 (K4): the readers' plan - a segment is read once: the record's segments from their recorded files (one
    // of each chunk range); one no recorded file provides now (not readable, replaced) from another file of this store
    // holding that chunk range; then the segments no recorded one names - in unrecorded files, a recorded file's
    // leftovers - that have left the store, the widest first, none whose chunks a chosen one holds. The rest skipped
    const arch::Record rec = arch::rec_copy();
    const bool have = rec.loaded && rec.store == store;
    using Key = std::tuple<int64_t, int64_t, int64_t>;
    auto key = [](int64_t leg, int64_t k0, int64_t k1) { return Key{leg, leg > 0 ? 0 : k0, leg > 0 ? 0 : k1}; };
    auto left = [&](const arch::SegInfo& g) {
        return !st || (g.leg > 0 ? g.leg <= st->leg_step : st->left(g.k1) || (st->k_never > 0 && g.k0 >= st->k_never));
    };
    std::set<Key> chosen;
    std::vector<std::pair<int64_t, int64_t>> ranges;
    std::set<int64_t> legs;
    std::vector<std::set<int64_t>> pick(v.size());
    auto take = [&](size_t i, const arch::SegInfo& g) {
        pick[i].insert(g.seg);
        chosen.insert(key(g.leg, g.k0, g.k1));
        if (g.leg > 0) legs.insert(g.leg);
        else ranges.push_back({g.k0, g.k1});
    };
    auto held = [&](const arch::SegInfo& g) {
        if (chosen.count(key(g.leg, g.k0, g.k1))) return true;
        if (g.leg > 0) return legs.count(g.leg) > 0;
        for (const auto& [a, b] : ranges)
            if (g.k0 <= b && a <= g.k1) return true;
        return false;
    };
    auto in_rec = [&](const arch::FileInfo& f, const arch::SegInfo& g) {
        if (!have || !f.recorded) return false;
        const auto rf = rec.files.find(f.seq);
        if (rf == rec.files.end() || rf->second.name != f.name) return false;
        for (const auto& r : rf->second.segs)
            if (r.seg == g.seg && r.k0 == g.k0 && r.k1 == g.k1 && r.leg == g.leg) return true;
        return false;
    };
    for (size_t i = 0; i < v.size(); i++)
        for (const auto& g : v[i].segs)
            if (in_rec(v[i], g) && !chosen.count(key(g.leg, g.k0, g.k1))) take(i, g);
    std::vector<std::pair<int64_t, std::string>> unprovided;   // (the record's segments no file provides now)
    std::set<std::string> gone_names;
    for (const auto& f : all)
        if (f.missing) gone_names.insert(f.name);
    if (have)
        for (const auto& [sq, rf] : rec.files)
            for (const auto& r : rf.segs) {
                if (chosen.count(key(r.leg, r.k0, r.k1))) continue;
                bool got = false;
                for (size_t i = 0; i < v.size() && !got; i++)
                    for (const auto& g : v[i].segs)
                        if (key(g.leg, g.k0, g.k1) == key(r.leg, r.k0, r.k1) && left(g)) {
                            take(i, g);
                            got = true;
                            break;
                        }
                if (!got && missing) {
                    arch::FileInfo m;
                    m.name = rf.name;
                    m.store = store;
                    m.seq = sq;
                    m.ok = false;
                    m.known = true;
                    m.t0 = r.t0;
                    m.t1 = r.t1;
                    m.missing = gone_names.count(rf.name) > 0;   // (round 9: the whole part missing from the folder)
                    m.err = "a recorded part of it is not in the folder";
                    missing->push_back(std::move(m));
                }
            }
    {
        struct C {
            size_t i;
            const arch::SegInfo* g;
        };
        std::vector<C> cs;
        for (size_t i = 0; i < v.size(); i++)
            for (const auto& g : v[i].segs)
                if (!in_rec(v[i], g) && left(g)) cs.push_back({i, &g});
        std::stable_sort(cs.begin(), cs.end(), [&](const C& a, const C& b) {
            const int64_t wa = a.g->leg > 0 ? 0 : a.g->k1 - a.g->k0, wb = b.g->leg > 0 ? 0 : b.g->k1 - b.g->k0;
            if (wa != wb) return wa > wb;
            if (v[a.i].seq != v[b.i].seq) return v[a.i].seq < v[b.i].seq;
            if (v[a.i].name != v[b.i].name) return v[a.i].name < v[b.i].name;
            return a.g->seg < b.g->seg;
        });
        for (const auto& c : cs)
            if (!held(*c.g)) take(c.i, *c.g);
    }
    for (size_t i = 0; i < v.size(); i++) {
        v[i].skip.clear();
        for (const auto& g : v[i].segs)
            // (a recorded file's segment that has not left the store is not skipped: the readers' own state leaves it
            // out until it leaves - the drop records it then, a reader running across adopts it)
            // (a part the store has not committed yet - seq at or past its seq_next: one being made now - likewise)
            if (!pick[i].count(g.seg) && !((v[i].recorded || (st && v[i].seq >= st->seq_next)) && !left(g))) v[i].skip.insert(g.seg);
    }
    if (complete) *complete = comp;
    return v;
}

void rec_ensure(const State& st, std::string* notice) {
    const arch::Record cur = arch::rec_copy();
    if (st.store.empty() || (cur.loaded && cur.store == st.store)) return;
    // (a store without a record - kept from before round 8: conservative, never clever. Of each seq of its readable
    // files: a single file is recorded; of several, the one arch_known names (the file it was before), if just one;
    // a file of the folder that can't be read now: its seq - when known - is recorded for none, and when its seq is
    // not known only files arch_known names are recorded. What is left out is unrecorded: read, never written or
    // deleted automatically - the safe side - and the status says so once)
    arch::Record r;
    r.store = st.store;
    r.loaded = true;
    std::map<int64_t, std::vector<const arch::FileInfo*>> by;
    std::set<int64_t> unsure;
    bool unknown_unreadable = false;
    const auto all = arch::list_files();
    for (const auto& f : all) {
        if (f.ok && f.store == st.store) by[f.seq].push_back(&f);
        if (!f.ok && !f.missing) {
            if (f.known && f.store == st.store) unsure.insert(f.seq);
            else if (!f.known) unknown_unreadable = true;
        }
    }
    int left_out = 0, recorded = 0;
    std::string why;
    for (const auto& [sq, fs] : by) {
        const arch::FileInfo* c = nullptr;
        if (unsure.count(sq)) {
            why = "a file of that part could not be read";
        } else if (fs.size() == 1) {
            if (!unknown_unreadable || fs[0]->known) c = fs[0];
            else why = "a file of the folder could not be read";
        } else {
            for (const auto* f : fs)
                if (f->known) {
                    if (c) {
                        c = nullptr;
                        break;
                    }
                    c = f;
                }
            if (!c) why = "several files of one part";
        }
        if (!c) {
            left_out += static_cast<int>(fs.size());
            continue;
        }
        if (fs.size() > 1) why = "several files of one part";   // (the one the store knew recorded, the others left out)
        left_out += static_cast<int>(fs.size()) - 1;
        arch::RecFile rf;
        rf.name = c->name;
        rf.ino = c->ino;
        rf.day = c->day;
        for (const auto& g : c->segs)
            if (g.leg > 0 ? g.leg <= st.leg_step : st.left(g.k1)) rf.segs.push_back({g.seg, g.k0, g.k1, g.leg, g.t0, g.t1});
        r.files[sq] = rf;
        recorded++;
    }
    r.newest = 0;   // (a new part next: nothing is appended to a part the migration recorded)
    arch::rec_put(r);
    if (notice && left_out > 0)
        *notice = "the archives' record was made: " + std::to_string(recorded) + " part(s) recorded, " + std::to_string(left_out) +
                  " file(s) left out (" + why + ") - they are read, never written or deleted automatically";
}

std::vector<std::string> over_limits(const std::vector<arch::FileInfo>& files, double bytes, int days) {
    // files in seq order (list_files); the victims are always a prefix of it
    size_t cut = 0;   // files[0..cut) go
    if (bytes > 0) {
        double tot = 0;
        for (const auto& f : files) tot += static_cast<double>(f.bytes);
        // (never the newest file: it leaves when newer data stands behind it - the size limit alone
        // never leaves nothing; a limit under the newest file's size keeps that one file)
        while (cut + 1 < files.size() && tot > bytes) tot -= static_cast<double>(files[cut++].bytes);
    }
    if (days > 0) {
        std::set<std::string> lab;
        for (size_t i = files.size(); i-- > 0;) {
            if (!lab.count(files[i].day)) {
                if (static_cast<int>(lab.size()) >= days) {
                    cut = std::max(cut, i + 1);
                    break;
                }
                lab.insert(files[i].day);
            }
        }
    }
    std::vector<std::string> out;
    for (size_t i = 0; i < cut; i++) out.push_back(files[i].name);
    return out;
}

// (W24, By time) a file's seconds recorded: its busiest frequency's per-second rows (a lower bound: a file is never
// deleted early by it); a file of legacy rows only: its span
int64_t file_rec_s(const arch::FileInfo& f) {
    int64_t m = 0;
    for (const auto& t : f.tracks) m = std::max(m, t.secs);
    if (m == 0 && f.recs + f.mins > 0 && f.t1 >= f.t0) m = f.t1 - f.t0 + 1;
    return m;
}
std::vector<std::string> over_time(const std::vector<arch::FileInfo>& files, int64_t need) {
    // files in seq order; walked newest first: the file that reaches `need` and the newer ones stay
    size_t cut = files.size();   // files[0..cut) go
    if (need > 0) {
        cut = 0;
        int64_t s = 0;
        for (size_t i = files.size(); i-- > 0;) {
            s += file_rec_s(files[i]);
            if (s >= need) {
                cut = i;
                break;
            }
        }
    }
    std::vector<std::string> out;
    for (size_t i = 0; i < cut; i++) out.push_back(files[i].name);
    return out;
}
// (By time) the store's chunks newest first: their seconds recorded in all (*sum), and the chunk where they reach
// `need` (its k and first second; 0: they don't). false: the store could not be read
static bool chunk_walk(sqlite3* db, int64_t need, int64_t* sum, int64_t* k_at, int64_t* t_at) {
    *sum = *k_at = *t_at = 0;
    sqlite3_stmt* q = nullptr;
    int rc = SQLITE_ERROR;
    if (sqlite3_prepare_v2(db, "SELECT k, t_lo, nsec FROM chunks ORDER BY k DESC", -1, &q, nullptr) == SQLITE_OK)
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            *sum += sqlite3_column_int64(q, 2);
            if (*k_at == 0 && need > 0 && *sum >= need) {
                *k_at = sqlite3_column_int64(q, 0);
                *t_at = sqlite3_column_int64(q, 1);
            }
        }
    if (q) sqlite3_finalize(q);
    return rc == SQLITE_DONE;
}

// (fix round 1) the disk, By time: under RESERVE + DISK_SLACK free, the shortfall less what the two files give back
// (their free pages) is met from the oldest data of both stores together - the store's chunks (their bytes scaled to
// the store's used bytes, as next_unit does), this store's recorded archive files, the audio's minutes -, walked
// oldest first by their LAST second until the bytes reach it; the cut second is one past that item's end, never into
// the protected newest PROTECT_S of the store (nothing protected goes: the audio's reserve stop is the last word)
// (2026-12-28) And the total limit, By size: what everything takes past it, met from the same list the same way - the
// larger of the two needs. The store's and the archives' items stand in recording order (each at the latest end up to
// it): after a clock set back the cut still moves past them - the chunks and files that go are a prefix in that order
static void disk_cut(sqlite3* db, const State& st, const Params& p, double used, Result* r) {
    const int64_t low = RESERVE + DISK_SLACK;
    // (the audio before the last cut, still in its file: on its way out - room, not data to choose again)
    int64_t pend = 0;
    for (const auto& m : p.aud_min)
        if (m.first + 59 < p.disk_prev_t) pend += m.second;
    int64_t need = 0, over = 0;   // (over: the total limit's own)
    bool by_disk = false;
    int64_t fr = p.free_bytes();
    if (fr >= 0 && fr < low && p.release_copies && p.release_copies()) fr = p.free_bytes();
    if (fr >= 0 && fr < low) {
        bool e1 = false, e2 = false, e3 = false;
        const int64_t ps = scalar(db, "PRAGMA page_size", 0, &e2);
        int64_t spare = scalar(db, "PRAGMA freelist_count", 0, &e1) * ps;
        // (the pages given back but not yet cut from the file - WAL mode: at the next checkpoint - are room too)
        const int64_t pc = scalar(db, "PRAGMA page_count", 0, &e3);
        // (and a WAL grown past its 4 MB limit - the freed pages moved through it: back to 4 MB at its next checkpoint)
        if (const char* fn = sqlite3_db_filename(db, "main"); fn && *fn && !e3) {
            std::error_code ec;
            const auto sz = std::filesystem::file_size(fn, ec);
            if (!ec) spare += std::max<int64_t>(0, static_cast<int64_t>(sz) - pc * ps);
            const auto wz = std::filesystem::file_size(std::string(fn) + "-wal", ec);
            if (!ec) spare += std::max<int64_t>(0, static_cast<int64_t>(wz) - WAL_KEEP);
        }
        spare += pend;
        need = low - fr - (e1 || e2 ? 0 : spare) - std::max<int64_t>(0, p.aud_spare);
        r->disk_free = fr;
        r->disk_spare = spare + std::max<int64_t>(0, p.aud_spare);
        by_disk = need > 0;   // (else the free pages given back cover it - the files shrink)
    }
    std::vector<arch::FileInfo> files;
    if (by_disk || p.total_limit > 0) {
        bool complete = true, passing = false;
        for (auto& fi : store_files(st.store, nullptr, &complete, &passing))
            if (fi.recorded && !fi.missing && fi.ok) files.push_back(std::move(fi));
    }
    if (p.total_limit > 0) {
        double tot = std::max(0.0, used) + static_cast<double>(std::max<int64_t>(0, p.other_bytes - pend));
        for (const auto& fi : files) tot += static_cast<double>(fi.bytes);
        r->total = static_cast<int64_t>(tot);
        if (tot > p.total_limit) over = static_cast<int64_t>(tot - TARGET * p.total_limit);
        need = std::max(need, over);
    }
    r->disk_need = need;
    if (need <= 0) return;
    if (p.disk_hold) return;  // (the last cut has not landed yet: the next pass looks again)
    struct It {
        int64_t end, bytes;
        int kind;   // 0 store, 1 archive, 2 audio and spectrum
    };
    std::vector<It> v;
    int64_t newest = 0, tot = 0, top = 0;
    for (const auto& fi : files) v.push_back({top = std::max(top, fi.t1), fi.bytes, 1});
    {
        // (rows from before the chunks - a converted store's: by the hour, their bytes as next_unit estimates them)
        sqlite3_stmt* q = nullptr;
        if (text(db, "SELECT value FROM meta WHERE key='leg'") == "1") {
            std::map<int64_t, int64_t> hours;
            for (const char* sql : {"SELECT t / 3600, SUM(IFNULL(LENGTH(lobe), 0) + 45) FROM secs WHERE k IS NULL GROUP BY 1",
                                    "SELECT t / 3600, SUM(IFNULL(LENGTH(hist), 0) + IFNULL(LENGTH(hraw), 0) + IFNULL(LENGTH(hgps), 0) + IFNULL(LENGTH(hcmp), 0) + IFNULL(LENGTH(hfix), 0) + 40) FROM mins WHERE k IS NULL GROUP BY 1",
                                    "SELECT t / 3600000, SUM(IFNULL(LENGTH(spec), 0) + 110) FROM recs WHERE k IS NULL GROUP BY 1"}) {
                if (sqlite3_prepare_v2(db, sql, -1, &q, nullptr) == SQLITE_OK)
                    while (sqlite3_step(q) == SQLITE_ROW) hours[sqlite3_column_int64(q, 0)] += sqlite3_column_int64(q, 1);
                if (q) sqlite3_finalize(q);
                q = nullptr;
            }
            for (const auto& [h, b] : hours) v.push_back({top = std::max(top, h * 3600 + 3599), b, 0}), tot += b;
        }
        if (sqlite3_prepare_v2(db, "SELECT t_hi, bytes FROM chunks ORDER BY k", -1, &q, nullptr) == SQLITE_OK)
            while (sqlite3_step(q) == SQLITE_ROW) {
                const int64_t t = sqlite3_column_int64(q, 0), b = sqlite3_column_int64(q, 1);
                v.push_back({top = std::max(top, t), b, 0});
                newest = std::max(newest, t);
                tot += b;
            }
        if (q) sqlite3_finalize(q);
    }
    const double f = tot > 0 && used > 0 ? std::clamp(used / static_cast<double>(tot), 0.5, 4.0) : 1.0;
    for (auto& x : v)
        if (x.kind == 0) x.bytes = static_cast<int64_t>(static_cast<double>(x.bytes) * f);
    for (const auto& m : p.aud_min)
        if (m.first + 59 >= p.disk_prev_t) v.push_back({m.first + 59, m.second, 2});
    std::stable_sort(v.begin(), v.end(), [](const It& a, const It& b) { return a.end < b.end; });
    // (the store's protected newest is never counted on - drop leaves it; the audio's and the spectrum's newest are not
    // in aud_min. With no bearings recorded for a while the others' minutes still go: they are past its newest)
    const int64_t lim = newest > 0 ? newest - PROTECT_S : INT64_MAX;
    // (a disk something else filled: when all of it could not bring back the room recording needs, none goes for it -
    // nothing would be recorded in its place)
    if (by_disk) {
        int64_t all = r->disk_free + r->disk_spare;
        for (const It& x : v)
            if (x.kind == 2 || x.end < lim) all += x.bytes;
        if (all < RESERVE) {
            by_disk = false;
            r->disk_need = need = over;
            if (need <= 0) return;
        }
    }
    int64_t got = 0, t = 0, by[3] = {0, 0, 0};
    for (const It& x : v) {
        if (x.kind != 2 && x.end >= lim) continue;
        got += x.bytes;
        by[x.kind] += x.bytes;
        t = x.end + 1;
        if (got >= need) break;
    }
    if (t <= 0) return;
    r->disk_t = t;
    r->disk_b = by[0];
    r->disk_a = by[1];
    r->disk_au = by[2];
    r->disk_cut = by_disk;
}

// ============================================================================
// One pass
// ============================================================================
// (round 9) the recorded parts of this store in seq order: the readable ones the limits see and the ones missing from
// the folder (0 bytes) - in their oldest-first place
static std::vector<arch::FileInfo> with_missing(std::vector<arch::FileInfo> files, const std::string& store) {
    for (auto& f : arch::list_files())
        if (f.missing && f.store == store) files.push_back(std::move(f));
    std::stable_sort(files.begin(), files.end(), [](const arch::FileInfo& a, const arch::FileInfo& b) { return a.seq < b.seq; });
    return files;
}
Result pass(sqlite3* db, const std::string& dir, const Params& p) {
    Result r;
    arch::pass_started();
    auto drop = [&](const Unit& u, int64_t seq, std::string* e) {
        if (p.drop) return p.drop(u, seq, e);
        return drop_unit(db, u, seq, e) ? 1 : 0;
    };
    auto remove = [&](const std::string& name) {
        bool ok;
        // (round 9: the journal first - a crash after the removal still forgets the part; not written: not removed)
        if (!arch::rec_journal(name)) return false;
        if (p.remove_file) {
            ok = p.remove_file(name);
        } else {
            std::error_code ec;
            ok = std::filesystem::remove(dir + "/" + name, ec);
        }
        if (ok) arch::rec_forget(name);   // (round 9: the program removed it - the record forgets it)
        return ok;
    };
    double used = used_bytes(db);
    double u0 = used;
    // with archives on, a unit of at most UNIT_FRAC of the archive limit and a file
    // taking appends while under it: a file is <= ~2 x that, so one deletion of the
    // retention takes <= ~10 % of what is kept (a unit is one chunk at least)
    const double unit_max = p.arch_limit > 0 ? std::min(UNIT_MAX, UNIT_FRAC * p.arch_limit) : UNIT_MAX;
    const double file_cap = p.arch_limit > 0 ? UNIT_FRAC * p.arch_limit : static_cast<double>(arch::FILE_MAX_BYTES);
    double leg_scale = 1.0;   // (a legacy unit's estimate x this = what it frees: learned unit by unit)
    State st0;
    last_err().clear();
    if (!read_state(db, &st0)) r.err = last_err().empty() ? std::string("the store has no id") : "cannot read the store's state: " + last_err();
    else rec_ensure(st0);
    if (used < 0) r.err = std::string("cannot read the store's size: ") + last_err();
    // (fix round 1) the disk, By time: one shortfall for both stores - disk_cut below
    if (r.err.empty() && p.disk_bound && p.free_bytes) disk_cut(db, st0, p, used, &r);
    // (W24, By time) the chunks before the newest keep_s seconds recorded leave the store first - deleted, they are
    // older than what is kept -, oldest first, a unit at a time (legacy rows before them); never the protected newest.
    // The archive files before the kept seconds go with the retention, below. The disk's cut second the same way
    if (r.err.empty() && (p.keep_s > 0 || r.disk_t > 0)) {
        int64_t sum = 0, k_cut = 0, t_cut = 0;
        if (p.keep_s > 0 && !chunk_walk(db, p.keep_s, &sum, &k_cut, &t_cut)) r.err = std::string("cannot read the store's chunks: ") + sqlite3_errmsg(db);
        const int64_t k_time = k_cut;   // (the time rule's own: 0 - everything recorded is within it)
        if (r.disk_t > 0 && r.err.empty()) {
            // (the chunks in recording order before the first one that ends at or after the disk's cut)
            bool ce = false;
            const int64_t kd = scalar(db, "SELECT IFNULL(MIN(k), 0) FROM chunks WHERE t_hi >= " + S(r.disk_t), 0, &ce);
            const int64_t kmax = scalar(db, "SELECT IFNULL(MAX(k), 0) FROM chunks", 0, &ce);
            const int64_t kc = kd > 0 ? kd : kmax + 1;
            if (!ce) k_cut = std::max(k_cut, kc);
        }
        for (int guard = 0; r.err.empty() && k_cut > 0 && guard < 100000; guard++) {
            arch::crash_point("pass:unit");
            if (p.between) p.between();
            State st;
            last_err().clear();
            if (!read_state(db, &st)) {
                r.err = last_err().empty() ? std::string("the store has no id") : "cannot read the store's state: " + last_err();
                break;
            }
            Unit u;
            std::string e;
            bool op = false;
            if (!next_unit(db, 1e30, 0, p.now_s, unit_max, &u, &op, &e, leg_scale, k_cut - 1)) {
                if (!e.empty()) r.err = "cannot read the store: " + e;
                break;
            }
            // (rows from before the chunks: a cut takes those before its second alone - By time what lies before the
            // kept seconds is past; those stamped in the clock's future go first, whole)
            if (u.legacy && !(p.keep_s > 0 && k_time > 0) && u.lo <= p.now_s) {
                u.hi = std::min(u.hi, r.disk_t - 1);
                // (none of them left before it: done - an empty unit would be taken again and again)
                bool le = false;
                const int64_t any = u.hi < u.lo ? 0 : scalar(db, "SELECT EXISTS(SELECT 1 FROM secs WHERE" + unit_where(u, false) + ") OR EXISTS(SELECT 1 FROM mins WHERE" + unit_where(u, false) +
                                                                 ") OR EXISTS(SELECT 1 FROM recs WHERE" + unit_where(u, true) + ")", 0, &le);
                if (le) r.err = "cannot read the store's old rows";
                if (any == 0) break;
            }
            if (p.progress) p.progress("deleting", 0);
            bool ce = false;
            const int64_t nch0 = u.legacy ? 0 : scalar(db, "SELECT COUNT(*) FROM chunks WHERE k <= " + S(u.k1), -1, &ce);
            arch::crash_point("pass:delete");
            if (drop(u, 0, &e) != 1) {
                r.err = "cannot delete from the store: " + e;
                break;
            }
            r.deleted++;
            r.lost = true;
            State st2;
            read_state(db, &st2);
            bool ce2 = false;
            const int64_t nch1 = u.legacy ? 0 : scalar(db, "SELECT COUNT(*) FROM chunks WHERE k <= " + S(u.k1), -1, &ce2);
            if (u.legacy ? st2.leg_step <= st.leg_step : (!ce && !ce2 && nch1 >= nch0)) {
                r.err = "the rotation made no progress";
                break;
            }
        }
        used = used_bytes(db);
        if (used < 0 && r.err.empty()) r.err = std::string("cannot read the store's size: ") + last_err();
    }
    const double live = p.live_limit;
    if (r.err.empty() && used > live) {
        const double target = TARGET * live;
        u0 = used;
        for (int guard = 0; guard < 100000 && used > target; guard++) {
            arch::crash_point("pass:unit");   // (the test: a step's boundary)
            if (p.between) p.between();
            State st;
            last_err().clear();
            if (!read_state(db, &st)) {
                r.err = last_err().empty() ? std::string("the store has no id") : "cannot read the store's state: " + last_err();
                break;
            }
            Unit u;
            std::string e;
            if (!next_unit(db, used, target, p.now_s, unit_max, &u, &r.only_protected, &e, leg_scale)) {
                if (!e.empty()) r.err = "cannot read the store: " + e;
                break;
            }
            if (p.progress) p.progress("rotating", u0 > target ? 100.0 * (u0 - used) / (u0 - target) : 0);
            // progress: a unit takes its chunks (or a legacy step) with it - counted among
            // the chunks it can take (the worker opens new ones meanwhile)
            bool ce = false;
            const int64_t nch0 = u.legacy ? 0 : scalar(db, "SELECT COUNT(*) FROM chunks WHERE k <= " + S(u.k1), -1, &ce);
            // a unit that leaves without an archive (archives off, the disk, failing archive writes)
            auto delete_unit = [&](const std::string& why) {
                arch::crash_point("pass:delete");   // (the test: a unit deleted, not archived)
                const int d = drop(u, 0, &e);
                if (d != 1) {
                    r.err = "cannot delete from the store: " + e;
                    return false;
                }
                r.deleted++;
                r.lost = true;
                if (!why.empty()) r.err = why;
                return true;
            };
            if (p.arch_limit > 0) {
                // the disk first: an archive write leaves RESERVE free. When deleting this
                // store's oldest archives can make that room they go (the oldest data
                // first); when it can't (the disk is full of something else) none goes -
                // the unit itself is deleted, not archived (the store keeps its limit)
                const double need = u.est / 2 + static_cast<double>(RESERVE);
                int64_t fr = p.free_bytes ? p.free_bytes() : -1;
                // (copies held for downloads are no reason to delete, nor room: they go first)
                if (fr >= 0 && static_cast<double>(fr) < need && p.release_copies && p.release_copies()) fr = p.free_bytes();
                bool archive = true;
                if (fr >= 0 && static_cast<double>(fr) < need) {
                    // (this store's readable files, oldest first - a file that can't be read is not one
                    // of them and stops nothing; a folder that could not be listed to its end: not now)
                    bool complete = true, passing = false;
                    auto ours = store_files(st.store, nullptr, &complete, &passing);
                    // (round 8, K3: only the recorded files - another is never deleted automatically)
                    ours.erase(std::remove_if(ours.begin(), ours.end(), [](const arch::FileInfo& f) { return !f.recorded; }), ours.end());
                    ours = with_missing(std::move(ours), st.store);   // (round 9: a missing part in its place - nothing freed)
                    if (!complete || passing) {
                        r.err = !complete ? "cannot list the archive folder now: the rotation waits" : "an archive could not be read now: the rotation waits";
                        break;
                    }
                    double can = 0;
                    for (const auto& fi : ours) can += static_cast<double>(fi.bytes);
                    if (static_cast<double>(fr) + can >= need) {
                        for (const auto& fi : ours) {
                            if (static_cast<double>(fr) >= need) break;
                            if (fi.missing) {   // (round 9: reached while missing - forgotten; the rule goes on)
                                if (arch::rec_journal(fi.name) && arch::rec_forget(fi.name)) r.parts_forgotten++;
                                continue;
                            }
                            if (!remove(fi.name)) break;   // (oldest first: a file that can't be removed stops it)
                            r.files_deleted++;
                            r.lost = true;
                            r.disk_cut = true;
                            fr = p.free_bytes();
                        }
                    }
                    archive = static_cast<double>(fr) >= need;
                }
                if (!archive) {
                    if (!delete_unit("the disk is nearly full: the oldest recording is deleted, not archived")) break;
                    r.disk_cut = true;
                } else {
                    std::string name;
                    int64_t seq = 0;
                    Unit ur;
                    // (By time: a part spans at most an eighth of the kept time, 1 h - 1 day: the time rule deletes whole parts)
                    const int64_t span = p.keep_s > 0 ? std::clamp<int64_t>(p.keep_s / 8, 3600, 86400) : 0;
                    if (!archive_unit(db, dir, st, u, &name, &seq, &e, p.stop, file_cap, &ur, span)) {
                        r.arch_failed = true;
                        if (ur.rec_seq < 0) {
                            // (written, and the file at that name not the one written - or not told: the recovery
                            // settles the segment before anything else is archived or deleted)
                            r.needs_recover = true;
                            r.err = "cannot write the archive: " + e;
                            break;
                        }
                        // the rows stay in the store - unless the writes have failed for a while,
                        // or the store is OVERSHOOT over its limit: BRG_HIST_MB bounds it always
                        if (p.stop && p.stop->load()) {
                            r.err = "cannot write the archive: " + e;
                            break;
                        }
                        if (p.fallback || used > OVERSHOOT * p.live_limit) {
                            if (!delete_unit("cannot write the archive (" + e + "): the oldest recording is deleted, not archived")) break;
                        } else {
                            r.err = "cannot write the archive: " + e;
                            break;
                        }
                    } else {
                        const int d = drop(ur, seq, &e);
                        if (d != 1) {
                            r.err = "cannot delete from the store: " + e;
                            // archived but not deleted: the copy goes again now (the store's state
                            // says the unit did not leave) - when that fails too, or the delete's
                            // outcome is not known (stopping), recover() decides before the next one
                            if (d == 0 && !unappend(dir, name, st, seq > 0)) r.needs_recover = true;
                            if (d < 0) r.needs_recover = true;
                            break;
                        }
                        r.archived++;
                    }
                }
            } else {
                if (!delete_unit("")) break;
            }
            {
                State st2;
                read_state(db, &st2);
                bool ce2 = false;
                const int64_t nch1 = u.legacy ? 0 : scalar(db, "SELECT COUNT(*) FROM chunks WHERE k <= " + S(u.k1), -1, &ce2);
                if (u.legacy ? st2.leg_step <= st.leg_step : (!ce && !ce2 && nch1 >= nch0)) {
                    r.err = "the rotation made no progress";
                    break;
                }
            }
            const double before_unit = used;
            used = used_bytes(db);
            if (used < 0) {
                r.err = std::string("cannot read the store's size: ") + last_err();
                break;
            }
            // what a legacy unit's estimated byte freed in the store's pages: the next one's scale
            if (u.legacy && u.est > 0 && before_unit - used > 0) leg_scale = std::clamp(leg_scale * (before_unit - used) / u.est, 0.25, 8.0);
        }
    }
    // the archives' own limits: this store's readable files, oldest first (the age
    // limit also with archives off: to the files there are)
    const double retain = p.retain_limit >= 0 ? p.retain_limit : p.arch_limit;   // (round 7: the existing files' own bound)
    // (W24, By time) the seconds the store keeps now (after its rotation): the archive files hold the rest of keep_s
    int64_t store_s = 0, k_at = 0, t_at = 0;
    if (p.keep_s > 0 && !chunk_walk(db, p.keep_s, &store_s, &k_at, &t_at) && r.err.empty()) r.err = std::string("cannot read the store's chunks: ") + sqlite3_errmsg(db);
    const bool timed = p.keep_s > 0 && r.err.empty();
    if (timed) {
        r.kept_s = store_s;
        r.cut_s = k_at > 0 ? t_at : 0;
    }
    if (retain > 0 || p.arch_days > 0 || timed || r.disk_t > 0) {
        // (a file that can't be read is not among them and stops nothing; a folder that could not be
        // listed to its end: the limits wait - the oldest first could not be told)
        bool complete = true, passing = false;
        auto files = store_files(st0.store, nullptr, &complete, &passing);
        // (round 8, K3: the limits hold for the recorded files alone - another is not counted, never deleted automatically)
        files.erase(std::remove_if(files.begin(), files.end(), [](const arch::FileInfo& f) { return !f.recorded; }), files.end());
        files = with_missing(std::move(files), st0.store);   // (round 9: missing parts in their oldest-first place, 0 bytes)
        std::set<std::string> gone;
        for (const auto& f : files)
            if (f.missing) gone.insert(f.name);
        auto victims = complete && !passing ? over_limits(files, retain, p.arch_days) : std::vector<std::string>{};
        if (timed && complete && !passing) {
            // (the files before the kept seconds - oldest first, a prefix as the limits' victims: the longer one goes)
            auto vt = over_time(files, p.keep_s - store_s);
            if (vt.size() > victims.size()) victims.swap(vt);
        }
        if (r.disk_t > 0 && complete && !passing) {
            // (fix round 1: the files that end before the disk's cut - a prefix in recording order)
            size_t n = 0;
            while (n < files.size() && files[n].t1 < r.disk_t) n++;
            if (n > victims.size()) {
                victims.clear();
                for (size_t i = 0; i < n; i++) victims.push_back(files[i].name);
            }
        }
        if (timed && complete && !passing) {
            // what stays: the seconds kept; the oldest kept second's stamp - the first second of the file that reaches
            // keep_s (when the store's chunks don't)
            int64_t s2 = store_s;
            for (size_t i = files.size(); i-- > victims.size();) {
                const int64_t fs = file_rec_s(files[i]);
                s2 += fs;
                r.kept_s += fs;
                if (k_at == 0 && r.cut_s == 0 && s2 >= p.keep_s && !files[i].missing) r.cut_s = files[i].t0;
            }
        }
        if (timed && (!complete || passing)) r.kept_s = -1;
        if (!complete && r.err.empty()) r.err = "cannot list the archive folder now: the archive limits wait";
        if (complete && passing && r.err.empty()) r.err = "an archive could not be read now: the archive limits wait";
        if (!victims.empty()) {
            if (p.progress) p.progress("deleting", 0);
            for (const auto& v : victims) {
                if (gone.count(v)) {   // (round 9: reached while missing from the folder - forgotten, nothing to unlink)
                    if (arch::rec_journal(v) && arch::rec_forget(v)) r.parts_forgotten++;
                    continue;
                }
                // (oldest first: a file the system refuses to remove stops it - no newer one goes before it)
                if (!remove(v)) {
                    if (r.err.empty()) r.err = "cannot delete the archive " + v + ": the archive limits wait";
                    break;
                }
                r.files_deleted++;
                r.lost = true;
            }
        }
    }
    return r;
}

}  // namespace rot
}  // namespace bhist
