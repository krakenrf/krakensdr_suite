#pragma once

// The bearing history's size limit (bearing_history.cpp; the rule and its
// invariants: docs/dev/bearing-history.md "The size limit"). A function of the
// database, the limit, the clock and the protected ranges only, so a
// randomized test drives it directly (the job's t/trim_fuzz.cpp).
//
// Tables (times in epoch s; recs in ms): secs(t, ...), recs(t, ...), mins(t, ...).
//
// Timestamps can't be trusted (no RTC; NTP, GPS or a hand correction moves the
// clock), so "the newest data" is defined by RECORDING ORDER: `recent` holds the
// last PROTECT_S distinct seconds written (seconds and rows), in the order they
// were written (note()), kept across restarts. Over the limit, until under it:
//   1. never anything of a second in `recent` (a minute: when it holds one);
//   2. first what is stamped later than now + FUTURE_S (it can't be placed in
//      time: written while the clock was ahead), oldest stamp first;
//   3. then seconds and rows more than SECS_KEEP_S (2 h) older than the newest
//      second not in the future (ref), oldest first;
//   4. then minutes older than the oldest remaining second, oldest first;
//   5. then seconds, rows and minutes together, oldest first.
// Each step deletes at least the oldest row of its class (progress) and about
// what the excess needs. It stops under the limit or when only `recent` is
// left: the store exceeds its limit by at most the protected data (PROTECT_S
// seconds x the tracks, their rows and their minutes). trimmed (Result): the
// oldest remaining second or row, never later than now - "nothing before it is
// stored"; 0 (no claim) while nothing was ever deleted, or when that second
// would be at or before 1970.

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

struct sqlite3;

namespace bhist {
namespace trim {

constexpr int64_t PROTECT_S = 600;          // the last 10 minutes recorded are never deleted
constexpr int64_t FUTURE_S = 600;           // a stamp later than now + this can't be placed in time
constexpr int64_t SECS_KEEP_S = 2 * 3600;   // seconds this close to the newest second go after the old minutes

struct Range {
    int64_t a = 0, b = 0;   // seconds, inclusive
};

// record one written second (in the order rows are written; one written again
// moves to the end); keeps the last PROTECT_S
void note(std::deque<int64_t>& recent, int64_t s);
// meta 'recent': runs of consecutive seconds in recording order, "a:b,a:b"
std::string encode(const std::deque<int64_t>& recent);
std::deque<int64_t> decode(const std::string& s);
// sort and join (touching or overlapping ranges)
std::vector<Range> merge(std::vector<Range> r);
// the protected seconds as sorted ranges
std::vector<Range> ranges(const std::deque<int64_t>& recent);

struct Result {
    int64_t used = 0;            // bytes used after
    int64_t trimmed = 0;         // see above
    int steps = 0;               // DELETE steps run now
    bool only_protected = false; // stopped over the limit: nothing deletable left
    bool error = false;          // a statement failed (stopped)
};

Result run(sqlite3* db, double limit_bytes, int64_t now_s, const std::deque<int64_t>& recent, int64_t trimmed_in);

}  // namespace trim
}  // namespace bhist
