// The bearing history's size limit: see bearing_trim.hpp for the rule.
#include "bearing_trim.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>

namespace bhist {
namespace trim {

namespace {

// floor division (negative stamps too)
int64_t fdiv(int64_t v, int64_t d) { return v >= 0 ? v / d : -((-v + d - 1) / d); }
// saturating (a damaged stamp near the int64 range must not wrap)
int64_t smul(int64_t v, int64_t k) { return v > LLONG_MAX / k ? LLONG_MAX : v < LLONG_MIN / k ? LLONG_MIN : v * k; }
int64_t sadd(int64_t a, int64_t b) { return b > 0 && a > LLONG_MAX - b ? LLONG_MAX : a + b; }

}  // namespace

void note(std::deque<int64_t>& rc, int64_t s) {
    if (!rc.empty() && rc.back() == s) return;
    // written again (the clock went back over it): it moves to the end
    auto it = std::find(rc.begin(), rc.end(), s);
    if (it != rc.end()) rc.erase(it);
    rc.push_back(s);
    while (rc.size() > static_cast<size_t>(PROTECT_S)) rc.pop_front();
}

std::string encode(const std::deque<int64_t>& rc) {
    // runs of consecutive seconds in their order: "a:b" (b >= a), comma-separated
    std::string out;
    for (size_t i = 0; i < rc.size();) {
        size_t j = i;
        while (j + 1 < rc.size() && rc[j + 1] == rc[j] + 1) j++;
        if (!out.empty()) out += ',';
        out += std::to_string(rc[i]) + ':' + std::to_string(rc[j]);
        i = j + 1;
    }
    return out;
}

std::deque<int64_t> decode(const std::string& str) {
    std::deque<int64_t> rc;
    const char* p = str.c_str();
    while (*p) {
        char* e = nullptr;
        const long long a = std::strtoll(p, &e, 10);
        if (e == p || *e != ':') break;
        p = e + 1;
        const long long b = std::strtoll(p, &e, 10);
        if (e == p || b < a || b - a >= PROTECT_S) break;
        for (long long x = a; x <= b; x++) note(rc, x);
        p = e;
        if (*p != ',') break;
        p++;
    }
    return rc;
}

std::vector<Range> ranges(const std::deque<int64_t>& rc) {
    std::vector<Range> r;
    for (int64_t x : rc) r.push_back({x, x});
    return merge(std::move(r));
}

std::vector<Range> merge(std::vector<Range> r) {
    std::sort(r.begin(), r.end(), [](const Range& x, const Range& y) { return x.a < y.a; });
    std::vector<Range> out;
    for (const Range& x : r) {
        if (x.b < x.a) continue;
        if (!out.empty() && x.a <= out.back().b + 1) out.back().b = std::max(out.back().b, x.b);
        else out.push_back(x);
    }
    return out;
}

namespace {

enum : int { T_SECS = 1, T_RECS = 2, T_MINS = 4 };

struct Ctx {
    sqlite3* db;
    int64_t fut;                // stamps later than this (s) are "future"
    std::vector<Range> prot;    // seconds and rows
    std::vector<Range> prot_m;  // minutes (a minute touching a protected range)
    bool err = false;

    // the first column of the first row; `none` when there is no row (or NULL)
    int64_t scalar(const std::string& sql, int64_t none = 0) {
        int64_t v = none;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
            const int rc = sqlite3_step(st);
            if (rc == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) v = sqlite3_column_int64(st, 0);
            else if (rc != SQLITE_ROW && rc != SQLITE_DONE) err = true;
        } else {
            err = true;
        }
        if (st) sqlite3_finalize(st);
        return v;
    }
    void exec(const std::string& sql) {
        if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) err = true;
    }
    int64_t used() { return (scalar("PRAGMA page_count") - scalar("PRAGMA freelist_count")) * scalar("PRAGMA page_size"); }

    static const char* name(int tb) { return tb == T_SECS ? "secs" : tb == T_RECS ? "recs" : "mins"; }
    static int64_t scale(int tb) { return tb == T_RECS ? 1000 : 1; }
    // the class (future or placeable) and outside the protected ranges (those
    // that meet [lo, hi) - the span the statement reads)
    std::string where(int tb, bool future, int64_t lo = LLONG_MIN, int64_t hi = LLONG_MAX) const {
        const int64_t k = scale(tb);
        std::string s = future ? " t > " + std::to_string(smul(fut, k)) : " t <= " + std::to_string(smul(fut, k));
        for (const Range& r : tb == T_MINS ? prot_m : prot)
            if (r.b >= lo && r.a < hi)
                s += " AND NOT (t >= " + std::to_string(smul(r.a, k)) + " AND t < " + std::to_string(smul(sadd(r.b, 1), k)) + ")";
        return s;
    }
    std::string span(int tb, int64_t lo, int64_t hi) const {
        const int64_t k = scale(tb);
        return " AND t >= " + std::to_string(smul(lo, k)) + " AND t < " + std::to_string(smul(hi, k));
    }
    // the oldest second of the tables in the class, outside the protected ranges (LLONG_MAX: none)
    int64_t oldest(int tbs, bool future) {
        int64_t o = LLONG_MAX;
        for (int tb : {T_SECS, T_RECS, T_MINS}) {
            if (!(tbs & tb)) continue;
            // (ORDER BY t LIMIT 1: the key's order, it stops at the first row outside the protected ranges)
            const int64_t v = scalar(std::string("SELECT t FROM ") + name(tb) + " WHERE" + where(tb, future) + " ORDER BY t LIMIT 1", LLONG_MAX);
            if (v != LLONG_MAX) o = std::min(o, fdiv(v, scale(tb)));
        }
        return o;
    }
    void del(int tbs, bool future, int64_t lo, int64_t cut) {
        for (int tb : {T_SECS, T_RECS, T_MINS})
            if (tbs & tb) exec(std::string("DELETE FROM ") + name(tb) + " WHERE" + where(tb, future, lo, cut) + span(tb, lo, cut));
    }
    // a step from `from` of at most maxs seconds, sized to the excess, at least 10 s
    int64_t step(int tbs, bool future, int64_t from, int64_t maxs, double excess) {
        double frees = 0;   // ~bytes a row / a second / a minute
        for (int tb : {T_SECS, T_RECS, T_MINS})
            if (tbs & tb)
                frees += (tb == T_RECS ? 200.0 : tb == T_SECS ? 120.0 : 300.0) *
                         static_cast<double>(scalar(std::string("SELECT COUNT(*) FROM ") + name(tb) + " WHERE" + where(tb, future, from, sadd(from, maxs)) +
                                                    span(tb, from, sadd(from, maxs))));
        if (!(frees > 0)) return maxs;
        return std::clamp<int64_t>(std::llround(maxs * std::min(1.0, 1.2 * excess / frees)), 10, maxs);
    }
    int64_t newest_placeable() {
        int64_t r = LLONG_MIN;
        for (int tb : {T_SECS, T_RECS}) {
            const int64_t v = scalar(std::string("SELECT MAX(t) FROM ") + name(tb) + " WHERE t <= " + std::to_string(smul(fut, scale(tb))), LLONG_MIN);
            if (v != LLONG_MIN) r = std::max(r, fdiv(v, scale(tb)));
        }
        return r;
    }
};

}  // namespace

Result run(sqlite3* db, double limit, int64_t now_s, const std::deque<int64_t>& recent, int64_t trimmed_in) {
    Result res;
    Ctx c{db, now_s + FUTURE_S, ranges(recent), {}};
    {
        std::vector<Range> pm;   // a minute that holds a protected second
        for (const Range& r : c.prot) pm.push_back({fdiv(r.a, 60) * 60, r.b});
        c.prot_m = merge(pm);
    }
    const int ALL = T_SECS | T_RECS | T_MINS;
    int64_t u = c.used();
    for (int guard = 0; guard < 100000 && u > limit && !c.err; guard++) {
        const double excess = u - limit;
        const int64_t f0 = c.oldest(ALL, true);
        if (f0 != LLONG_MAX) {
            // 2. stamped in the future
            c.del(ALL, true, f0, sadd(f0, c.step(ALL, true, f0, 3600, excess)));
        } else {
            const int64_t ref = c.newest_placeable();
            const int64_t s0 = c.oldest(T_SECS | T_RECS, false);
            const int64_t m0 = c.oldest(T_MINS, false);
            if (s0 != LLONG_MAX && ref != LLONG_MIN && s0 < ref - SECS_KEEP_S) {
                // 3. seconds and rows more than 2 h older than the newest second
                c.del(T_SECS | T_RECS, false, s0, std::min(s0 + c.step(T_SECS | T_RECS, false, s0, 3600, excess), ref - SECS_KEEP_S));
            } else if (m0 != LLONG_MAX && (s0 == LLONG_MAX || m0 < s0)) {
                // 4. minutes older than the oldest second
                const int64_t cut = sadd(m0, c.step(T_MINS, false, m0, 86400, excess));
                c.del(T_MINS, false, m0, s0 == LLONG_MAX ? cut : std::min(cut, s0));
            } else if (s0 != LLONG_MAX) {
                // 5. everything not protected, oldest first (m0 >= s0 here)
                c.del(ALL, false, s0, sadd(s0, c.step(ALL, false, s0, 600, excess)));
            } else {
                res.only_protected = true;
                break;
            }
        }
        res.steps++;
        u = c.used();
    }
    res.used = u;
    res.error = c.err;
    if (res.steps > 0 || trimmed_in > 0) {
        // the oldest second or row still stored (any class, protected too)
        int64_t o = LLONG_MAX;
        for (int tb : {T_SECS, T_RECS}) {
            const int64_t v = c.scalar(std::string("SELECT MIN(t) FROM ") + Ctx::name(tb), LLONG_MAX);
            if (v != LLONG_MAX) o = std::min(o, fdiv(v, Ctx::scale(tb)));
        }
        // (0: no claim - a second at or before 1970 is still stored, or the clock is there)
        const int64_t v = std::min(o, now_s);
        res.trimmed = v > 0 ? v : 0;
    }
    return res;
}

}  // namespace trim
}  // namespace bhist
