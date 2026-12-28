#pragma once

// The bearing history's rotation and the archives' retention (the rule and
// its properties: docs/dev/bearing-history.md "Rotation"). Functions of the
// store's database, the archive folder, the limits and the clock only, so the
// randomized test (the job's t/rot_fuzz.cpp) drives them directly - with a
// crash injected at every step (arch::crash_point).
//
// Recording order, not timestamps (the clock can't be trusted): every row the
// store writes carries the CHUNK it was written in (k: a number that only
// grows - a new one every 60 s of writing, and at a new UTC day). A row
// written again (the clock went back over it) gets the new chunk. Rows from
// before chunks existed (a store of format 2 or older) have none (k NULL:
// "legacy") and count as older than every chunk.
//
// Rotation, when the store's used bytes exceed its limit, until they are
// under TARGET x the limit:
//   - a UNIT leaves the store at a time, oldest first: legacy rows of one
//     UTC day from its oldest on, as far as the excess needs (those stamped
//     in the clock's future first - they can't be placed), then runs of
//     consecutive chunks of one UTC day (at most what the excess needs, at
//     least one chunk, at most UNIT_MAX bytes);
//   - never the newest chunks that hold the last PROTECT_S seconds recorded;
//   - a unit is ARCHIVED (written into the archive file of its day, committed
//     durably, THEN deleted from the store with k_done / leg_step moved in the
//     same transaction) - or DELETED when archives are off (allowed only
//     outside the grace) or the disk can't take it (always);
//   - a crash between the archive's commit and the store's: recover() at the
//     next start removes from the archives what the store still holds.
// Retention of the archive files (oldest seq first), outside the grace: the
// size limit, then the age limit (the newest N day labels); the disk's
// reserve before an archive write (always).
// By time (W24, Params::keep_s): the newest keep_s seconds RECORDED stay (the
// chunks' seconds newest first, then the archive files'); the chunks before
// them are deleted (units, oldest first), then the files before them; the
// archives have no size bound; the disk's reserve still wins (oldest first).

#include "utils/sqlite_space.hpp"
#include "bearing_archive.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace bhist {
namespace rot {

constexpr int64_t PROTECT_S = 600;            // the newest chunks holding this many seconds recorded never leave
constexpr int64_t FUTURE_S = 600;             // legacy rows stamped later than now + this: placed first
constexpr double TARGET = 0.95;               // a rotation goes down to this share of the limit
constexpr double UNIT_MAX = 64.0 * (1 << 20); // bytes (of the store) one unit takes at most
constexpr int64_t UNIT_ID_MAX = 8LL << 20;    // (fix round 1, F1) and its IDs' rows at most about this many bytes (+ one
                                              // chunk's): the lobes compress no further, and the archive's transaction
                                              // keeps what it writes in memory - 1.2 MB of them a minute at 500 talkers:
                                              // a unit of ~7 minutes then. (Round 2, G4: 8 MB, not 2 - 4x fewer
                                              // segments; the step's added peak 24 MB at 3,000 talkers, its 5 MB rows)
constexpr int64_t RESERVE = sqspace::RESERVE; // free disk an archive write leaves
constexpr int64_t CHUNK_MS = 60000;           // a new chunk every this much writing (steady clock)
constexpr int64_t CHUNK_BYTES = 1 << 20;      // ... or when it holds about this much (a unit is at least one chunk)
constexpr double UNIT_FRAC = 0.04;            // with archives on a unit takes at most this share of the archive limit
                                              // (and a file takes appends while under it: a file is <= ~10 % of the limit)
constexpr double OVERSHOOT = 1.10;            // archive writes failing: over this x the limit the store deletes its oldest
constexpr int ARCH_FAIL_MAX = 3;              // ... and after this many passes in a row whose archive write failed
// (W24, "By time": keep the newest N hours recorded - the store, its archives and the audio)
constexpr double ARCH_NO_BOUND = 1e18;        // Params::arch_limit: archives on, no size bound (By time)
constexpr int64_t WAL_KEEP = 4194304;          // the stores' journal_size_limit: a WAL past it shrinks back at a checkpoint
constexpr int64_t DISK_SETTLE_MS = 60000;      // By time: a disk cut lands (the audio's deletes, both vacuums) before the next
constexpr int64_t DISK_SLACK = 50LL << 20;    // By time: under RESERVE + this free the oldest of both stores goes
                                              // (one shortfall - pass: disk_cut; fix round 1)

// the live store's columns as the readers take them
extern const char* const SECS_COLS;           // t, track, nf, snr, sq, conf, pk, flags, lat, lon, hdg, spd, sig, lobe, hg, hc, hf, hb
extern const char* const RECS_COLS;           // t, track, vfo, dt, brg, conf, pw, lp, freq, ant, sid, lat, lon, hdg, hs, smax, spec
extern const char* const MINS_COLS;           // t, track, nsec, non, nfr, snr, hist, hraw, hgps, hcmp, hfix, ngps, ncmp, nfix
// one row of a statement that selected *_COLS (the store's encodings decoded)
bool read_sec(sqlite3_stmt* st, arch::SecRow* r);
bool read_rec(sqlite3_stmt* st, arch::RecRow* r);
bool read_min(sqlite3_stmt* st, arch::MinRow* r, unsigned frames = 31);   // (frames: arch::decode_mins' bits)

// the store's blob encodings (bearing_history.cpp writes them)
std::string deflate_bytes(const uint8_t* d, size_t n, int level = 6);
bool inflate_bytes(const void* src, int len, uint8_t* dst, size_t n);   // (len == n: stored as it is)
std::string pack_spec(const uint8_t* u, size_t n);                    // recs.spec: codec byte + neighbour differences deflated
bool unpack_spec(const void* src, int len, uint8_t* out, size_t n);

// meta of the store (format 3)
struct State {
    std::string store;          // its id (archives name it)
    int64_t k_done = 0;         // every chunk <= this has left the store
    int64_t leg_step = 0;       // legacy units that left
    int64_t seq_next = 1;       // the next archive file's seq
    // chunk ranges above k_done the archives hold and the store does not (an older copy of the store put back,
    // a store moved away and back: the archives hold chunks it never issued or no longer holds): counted as left
    // (meta k_extra "a-b,c-d")
    std::vector<std::pair<int64_t, int64_t>> k_extra;
    bool left(int64_t k1) const {
        if (k1 <= k_done) return true;
        for (const auto& [a, b] : k_extra)
            if (k1 >= a && k1 <= b) return true;
        return false;
    }
    // (readers only - round 9: the store's k_next; a segment of chunks at or past it the store never made - not its
    // rows, whatever the recovery has counted yet. 0: unknown)
    int64_t k_never = 0;
    std::string keep_sql() const;   // (an SQL condition on segs: the k_extra ranges)
    std::string recs_since, rebuild_k;   // (a new archive file keeps them: the exports' rule for rebuilt seconds)
};
bool read_state(sqlite3* db, State* s);
// k_extra's text "a-b,c-d" and back
std::vector<std::pair<int64_t, int64_t>> parse_ranges(const std::string& t);
std::string ranges_text(const std::vector<std::pair<int64_t, int64_t>>& v);

struct Unit {
    bool legacy = false;
    int64_t k0 = 0, k1 = 0;     // chunks (not legacy)
    int64_t lo = 0, hi = 0;     // the rows' t, s (inclusive): recs t / 1000, mins the minute's start
    int64_t day = 0;            // UTC day number (the file's)
    double est = 0;             // bytes of the store it frees, about
    // (round 8: the part the unit was archived into - the drop's transaction records the segment there: rec_seq 0 none)
    int64_t rec_seq = 0;
    std::string rec_name;
    int64_t rec_ino = 0;
    arch::RecSeg rec_seg;
};
// the next unit to leave (at most max_bytes of the store, at least one chunk); false: none (under the
// target, or only protected data / nothing) - or the store could not be read (*err set)
// (scale: what a legacy unit's estimated byte frees in the store - learned by the pass)
// (k_lim, W24 By time: no chunk past it is taken)
bool next_unit(sqlite3* db, double used, double target, int64_t now_s, double max_bytes, Unit* u, bool* only_protected, std::string* err,
               double scale = 1.0, int64_t k_lim = INT64_MAX);

// the store's used bytes ((page_count - freelist_count) x page_size; -1: error)
double used_bytes(sqlite3* db);

// write the unit's rows into the archive of its day in `dir` (appended to the
// newest file when that is this store's, of that day and under file_cap
// bytes; else a new file). *name = the file; *seq_used = the seq of a new
// file (0: appended)
// round 8 (K1): appended ONLY to the part the record names as the newest - the same name and identity, holding exactly
// the segments recorded there; else a new part. The file is checked after the commit (the same identity, the segment
// in it): else false - the unit stays in the store. *rec: the part and segment for the drop's transaction
// (file_span_s, W24 By time: a part takes appends while its seconds span less than this - 0: no bound)
bool archive_unit(sqlite3* db, const std::string& dir, const State& st, const Unit& u, std::string* name, int64_t* seq_used,
                  std::string* err, const std::atomic<bool>* stop = nullptr, double file_cap = static_cast<double>(arch::FILE_MAX_BYTES), Unit* rec = nullptr,
                  int64_t file_span_s = 0);
// this store's readable archive files, seq order (the only ones the limits and the disk delete; a file that
// can't be read, this store's or not, is never deleted automatically and its bytes don't count against the
// limits - as another store's files). *missing: this store's files known from before that can't be read now
// (a reader of a span they overlap says its rows may be missing - the newest of them, the one appended to, every
// span: its last known span may be short of what it holds), and files never read here that fail with a
// passing error (every span: they may be this store's) - damage SQLite found in a file never read here (junk),
// or a passing error of one that lasted DAMAGED_PASSES passes (round 6), is needed by no span; *complete false: the folder could not be listed to its end (a reader: try again; the
// retention: not now); *passing: a file of this store (or never read here) can't be read NOW - a passing
// error, not damage: the retention waits that pass (the oldest first can't be told), at most DAMAGED_PASSES
// (round 8, K4: each file's skip - the readers' plan: a segment is read once - from the recorded file when it is
// readable, otherwise from a file of this store that holds it; a segment only an unrecorded file holds is read too.
// st: the store's state (which segments have left it); none: every segment counts as left)
std::vector<arch::FileInfo> store_files(const std::string& store, std::vector<arch::FileInfo>* missing = nullptr, bool* complete = nullptr,
                                        bool* passing = nullptr, const State* st = nullptr);
// (round 8: the record made for a store without one - the migration - from its files: every committed segment of the
// file of each seq; called by recover() and pass())
void rec_ensure(const State& st, std::string* notice = nullptr);
// delete the unit's rows from the store, its chunks, move k_done / leg_step
// (and seq_next past seq_used) - one transaction
bool drop_unit(sqlite3* db, const Unit& u, int64_t seq_used, std::string* err);
// make the store agree with its archives - the archives are the authority for what was committed (round 5):
// a segment the store's state does not count as left is rolled FORWARD (the store's copies of its rows
// deleted: a crash between an archive's commit and the store's delete, a delete that failed) or, when the store
// does not hold its chunks, counted as left (k_extra: an older copy of the store put back, a store moved away
// and back - rows recorded after the copy exist only there). k_done = the store's oldest chunk - 1, k_next and
// seq_next after the archives'. *.tmp removed. db: the store, written. Segments of this store whose chunk ranges
// overlap (a cut rotation's segment in a file that came back after its unit was archived again) keep every row
// once. Returns the segments rolled forward, counted or repaired (-1 error; -2 INCOMPLETE: a file that may hold a
// cut rotation's segment - this store's or one never read here - can't be read now, *err names it; nothing
// settled, k_next / seq_next moved past what the files are known to hold - no pass may archive or delete until
// a recovery completes); *notice: what an older copy of the store found ("" an interrupted rotation, or nothing)
int recover(sqlite3* db, const std::string& dir, std::string* err, std::string* notice = nullptr);
// remove from one archive file the segments the store does not count as left
// (a store's delete that failed after the archive's commit); the file too
// when nothing is left in it and it was made for them. false: not done (the
// caller runs recover() before the next rotation)
bool unappend(const std::string& dir, const std::string& name, const State& st, bool new_file);

// the archive files to delete for the limits, oldest seq first (bytes 0: no
// size limit - archives off is the caller's; days 0: no age limit). The
// newest day label counts as day 1. The size limit never takes the newest file
// (the age limit may: its day is older than the newest N).
std::vector<std::string> over_limits(const std::vector<arch::FileInfo>& files, double bytes, int days);

// (W24, By time) the seconds recorded an archive file holds: its busiest frequency's seconds (a lower bound - the time
// rule never deletes early by it; a file of legacy rows only: its span)
int64_t file_rec_s(const arch::FileInfo& f);
// the archive files to delete so that `need` seconds recorded stay, oldest seq first: the newest files that hold them
// stay (the file that reaches `need` too), every older one goes; need <= 0: all of them
std::vector<std::string> over_time(const std::vector<arch::FileInfo>& files, int64_t need);

// One pass, as the store's archive thread runs it (and the test).
struct Params {
    double live_limit = 0;      // bytes
    double arch_limit = 0;      // bytes; 0 = archives off
    double retain_limit = -1;   // bytes the existing archive files are bounded by (-1: arch_limit; 0: no size bound -
                                // within a grace after archives were switched on: round 7)
    int arch_days = 0;          // (applies with archives off too: to the files there are)
    // (W24, By time) keep the newest this many seconds recorded - the store's chunks newest first, then the archive
    // files: what lies before them is deleted, oldest first (0: By size). With it arch_limit is ARCH_NO_BOUND
    int64_t keep_s = 0;
    // (By time, fix round 1) the disk: under RESERVE + DISK_SLACK free, ONE shortfall for both stores - the oldest data
    // of the store's chunks, the archive files and the audio (aud_min) together, oldest second first, until the free
    // space plus the pages both files give back (the store's free list, aud_spare) reach the margin, and no more: the
    // cut second is the Result's disk_t (the audio's chunks ending before it go - the caller tells the audio)
    bool disk_bound = false;
    // (2026-12-28, By size) ONE limit for everything recorded: over total_limit (the store's used bytes, this store's
    // recorded archive files, other_bytes - the audio's and the spectrum's used bytes) the oldest of all of them goes the
    // same way, down to TARGET of it. 0: none - or not over it (the caller looks first: aud_min is read only then)
    double total_limit = 0;
    int64_t other_bytes = 0;
    std::vector<std::pair<int64_t, int64_t>> aud_min;   // (minute's first second, bytes) of the audio, oldest first
    int64_t aud_spare = 0;                              // the audio file's free pages, bytes
    int64_t disk_prev_t = 0;   // the last disk cut's second: the audio before it still there is on its way out (room)
    bool disk_hold = false;    // a disk cut less than DISK_SETTLE_MS ago: no new one until it has landed
    bool fallback = false;      // archive writes failed in ARCH_FAIL_MAX passes in a row: a unit that can't be archived is deleted
    int64_t now_s = 0;
    std::function<int64_t()> free_bytes;   // the archive folder's free disk (-1 unknown)
    std::function<bool()> release_copies;  // the disk short: the downloads' copies are taken back first (true: some were)
    // the store's delete (the writer's thread; default drop_unit): 1 done, 0 failed (rolled back),
    // -1 not known (the receiver stops while it waits: the next start's recover() decides)
    std::function<int(const Unit&, int64_t, std::string*)> drop;
    std::function<bool(const std::string&)> remove_file;            // delete an archive file (close readers first); default unlink
    std::function<void(const char*, double)> progress;              // ("rotating"|"deleting", pct)
    const std::atomic<bool>* stop = nullptr;                         // the receiver stops: an archive write gives up (rolled back)
    std::function<void()> between;                                   // run between two units (the archive thread's waiting downloads)
};
struct Result {
    int archived = 0, deleted = 0, files_deleted = 0;   // units archived / deleted, archive files deleted
    int parts_forgotten = 0;    // (round 9) parts missing from the folder the limits reached: forgotten (nothing freed)
    bool only_protected = false, held = false;         // (held: unused since round 5 - within the grace the limits applied before are in force)
    bool lost = false;          // something was deleted (trimmed moves)
    bool arch_failed = false;   // an archive write failed (the caller counts the passes in a row)
    bool needs_recover = false; // a copy the store's failed delete left could not be removed: recover() first
    // (W24, By time) after the pass: the seconds recorded kept (store + archives; -1 not measured), the oldest kept
    // second's stamp when the rule deleted or would (0: everything recorded is kept), and whether the disk rule deleted
    int64_t kept_s = -1, cut_s = 0;
    bool disk_cut = false;
    // (fix round 1) the disk's cut second (0: none), the shortfall it answered (bytes past what the files give back),
    // and the bytes it chose (the store's, the archives', the audio's)
    int64_t disk_t = 0, disk_need = 0, disk_b = 0, disk_a = 0, disk_au = 0, disk_free = -1, disk_spare = 0;
    int64_t total = 0;          // (By size) what the total limit counted, when it was over it
    std::string err;
};
Result pass(sqlite3* db, const std::string& dir, const Params& p);

}  // namespace rot
}  // namespace bhist
