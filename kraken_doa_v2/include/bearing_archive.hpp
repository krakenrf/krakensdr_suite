#pragma once

// The bearing history's archives (docs/dev/bearing-history.md "Archives"):
// when the store (bearing_history.sqlite) reaches its size limit its oldest
// data moves, in recording order, into compressed archive files instead of
// being deleted - bearing_archive/<UTC day>.bha, one per day of data.
//
// An archive is an SQLite file (self-describing: any SQLite tool opens it,
// tools/bh_archive.py turns it into the legacy CSV / SQLite without this
// program) of compressed BLOCKS: up to a few thousand rows of one table and
// one track, columnar, deflated (zlib - nothing new linked). Its tables:
//   meta    format "kraken_doa bearing archive", version 1, store (the id of
//           the store that wrote it), seq (the order the store archived:
//           recording order), day
//   tracks  the frequencies its rows belong to (the store's track ids)
//   strs    the station IDs its legacy rows name
//   segs    one per rotation step: the store's chunks k0..k1 it holds (leg >
//           0: a step of the rows from before chunks existed), its span
//   blocks  (seg, tbl 1 secs | 2 recs | 3 mins, track, t0, t1 - the first /
//           last row's t: s, recs ms -, n rows, codec, data)
// This file: the rows as structs (the store's and an archive's read the same
// way), the block codec, one archive file (create, append a segment, read
// blocks, list), the recovery after a crash.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <map>
#include <string>
#include <tuple>
#include <vector>

struct sqlite3;

namespace bhist {
namespace arch {

constexpr int NB = 360;                     // bins of a lobe / spectrum / histogram
constexpr int32_t NONE = INT32_MIN;         // a NULL integer column
constexpr const char* DIR = "bearing_archive";
constexpr const char* EXT = ".bha";
constexpr int64_t FILE_MAX_BYTES = 256LL << 20;   // a day's file grows to this, then <day>_2.bha
constexpr int SECS_BLOCK = 3600, RECS_BLOCK = 4096, MINS_BLOCK = 1440;   // rows per block at most


// one per-second row (table secs)
struct SecRow {
    int64_t t = 0, track = 0;
    int nf = 0;                 // frames (0: watched, the signal off - no lobe, the rest NONE)
    int snr = NONE, sq = 0;
    int conf = NONE, pk = NONE, flags = NONE;
    int64_t lat = NONE, lon = NONE;   // 1e-7 deg
    int hdg = NONE, spd = NONE, sig = NONE;   // centideg, dm/s, decideg
    int hg = NONE, hc = NONE, hf = NONE;      // the GPS course / compass / fixed heading (centideg) - format 3
    int hb = NONE;              // their bits (HB_*) - NONE: recorded before format 3
    std::vector<uint8_t> lobe;  // 360 (nf > 0), as recorded
    bool arch = false;          // read from an archive
    int src = -1;               // (an export's reader: which archive file)
};
// HB bits: which headings the second had (the last frame's)
constexpr int HB_GPS = 1, HB_GPS_OK = 2, HB_CMP = 4, HB_FIX = 8;

// one legacy DoA row (table recs): every field of the DOA_value.html / SQLite row
struct RecRow {
    int64_t t = 0, track = 0;   // t: the MUSIC frame's stamp, ms
    int vfo = 0;
    int64_t dt = 0;
    double brg = 0, conf = 0, pw = 0, lp = 0;
    int64_t freq = 0;
    int ant = 0;
    int64_t sid = 0;
    double lat = 0, lon = 0, hdg = 0;
    int hs = 0;
    double smax = 0;
    std::vector<uint8_t> spec;  // 360: the SQLite format's u8 blob
    bool arch = false;
    int src = -1;               // (an export's reader: which archive file)
};

// one per-minute row (table mins)
struct MinRow {
    int64_t t = 0, track = 0;
    int nsec = 0, non = 0, nfr = 0, snr = NONE;
    std::vector<uint8_t> hist;               // 360, as recorded (u = 20 log2(1 + 16 v))
    std::vector<uint8_t> hraw, hgps, hcmp, hfix;   // the same per frame (format 3; empty: none)
    int ngps = NONE, ncmp = NONE, nfix = NONE;     // frames that had that heading
    bool arch = false;
};

enum Tbl : int { T_SECS = 1, T_RECS = 2, T_MINS = 3 };

// ---- the block codec: rows of one table and one track, t ascending ---------
std::string encode_secs(const std::vector<SecRow>& rows);
std::string encode_recs(const std::vector<RecRow>& rows);
std::string encode_mins(const std::vector<MinRow>& rows);
// false: damaged (every length and count is checked - an archive is a file)
bool decode_secs(const void* data, size_t len, int64_t track, std::vector<SecRow>* out);
// (2026-12-15) the same rows without their lobes (empty) - the same blocks accepted: the lobes' bytes checked, not
// decoded (a reading of the integer columns only: the histogram's north vote)
bool decode_secs_head(const void* data, size_t len, int64_t track, std::vector<SecRow>* out);
bool decode_recs(const void* data, size_t len, int64_t track, std::vector<RecRow>* out);
// frames: which histograms to decode (bits: 1 hist, 2 hraw, 4 hgps, 8 hcmp, 16 hfix; the others stay empty)
bool decode_mins(const void* data, size_t len, int64_t track, std::vector<MinRow>* out, unsigned frames = 31);
// (jumping to activity, 2026-12-06) a codec-2 minutes block's integer columns only (t, nsec, non, nfr, snr, ngps,
// ncmp, nfix; no histogram): data = the block's first bytes up to the end of its part 0 (File::block_cols) - the
// rest of the block is neither needed nor checked. false: damaged / not codec 2
bool decode_mins_cols(const void* data, size_t len, int64_t track, std::vector<MinRow>* out);
constexpr int BLOCK_ROWS_MAX = 8192;        // a block a reader accepts holds at most this many rows (the writer: 4096)
constexpr int CODEC = 1;                    // columns v1, deflated (the doc's "Archive format")
constexpr int CODEC_MINS = 2;               // the minutes: the columns and each frame's histograms deflated on their own

// ---- one archive file ---------------------------------------------------------
struct TrackInfo {
    int64_t id = 0;
    int64_t freq_hz = 0;
    std::string tid;
    int64_t recs = 0, secs = 0;
    int64_t mins = 0;           // (the minutes' rows: a track the graph can show - the earlier frequencies' list)
};
// a segment of a file as it is in the file (round 8: the readers' plan, the record's check)
struct SegInfo {
    int64_t seg = 0, k0 = 0, k1 = 0, leg = 0, t0 = 0, t1 = 0, recs = 0, secs = 0, mins = 0;
};
struct FileInfo {
    std::string name;           // in DIR
    std::string day;            // YYYY-MM-DD (meta day)
    int64_t seq = 0;
    std::string store;          // the store that wrote it
    int64_t t0 = 0, t1 = 0;     // first / last second
    int64_t bytes = 0, raw = 0, recs = 0, secs = 0, mins = 0;
    int64_t idblks = 0, id_t0 = 0, id_t1 = 0;   // its blocks of ID pieces, their oldest / newest minute (read from the blocks)
    int64_t k1 = 0;             // the newest chunk in it (0: only legacy rows)
    std::vector<TrackInfo> tracks;
    bool ok = true;
    // !ok: why in err, and which kind (round 5):
    bool later = false;         // a passing error (an I/O error, a lock): "could not be read now (...): try again"
    bool damaged = false;       // it won't be read by trying again - not a database, cut short, malformed, empty,
                                // another format - or a passing error that lasted DAMAGED_PASSES passes:
                                // "cannot be read (...): delete or replace it". Never deleted automatically
    bool lasting = false;       // damaged by a passing error that lasted (not by what SQLite found in it)
    bool newer = false;         // written by a newer version of this program: kept, not read (never "delete or replace it")
    // round 8 (ID): the program's record of its files (arch::Record) decides what a file is - never its name's form,
    // name order or what happens to be readable now
    bool recorded = false;      // the file the record names for its seq (the same name and identity): the recording's own
                                // - the only kind the program appends to, rewrites (as W1 says) and deletes by the limits
    bool replaced = false;      // recorded, but it lacks segments the record names (an older copy put back under its name)
    std::vector<SegInfo> lost;  // those segments (the record's: k and t ranges)
    bool hand = false;          // not recorded, of this store, with segments the recorded files lack: kept, read - outside
                                // the limits (never written, rewritten or deleted automatically; Delete works)
    std::string copy_of;        // not recorded, every segment of it in that recorded (readable) file: a COPY - listed with
                                // store "", like another store's file: read by no reader, counted by no limit, never
                                // written, rewritten or deleted automatically; Delete works
    bool copy_diff = false;     // ... every segment's chunks in a recorded file, some with other contents: a copy from
                                // before that file changed (a track deleted since, rows settled) - not read either
    int bad_blocks = 0;         // readable, but that many blocks did not decode: partly damaged - the rest is read (D1)
    int64_t ino = 0;            // (POSIX: the inode - the record's identity of a file; 0 where there is none)
    std::vector<SegInfo> segs;  // its segments
    std::set<int64_t> skip;     // (rot::store_files: segments a reader does not read - another file's are read, or none)
    bool missing = false;       // (round 9) a part the record names that is not in the folder: listed, in its day, 0 bytes,
                                // ok false - still part of the recording (the limits forget it when they reach it)
    bool known = false;         // it was readable (this run, or before - the store's meta arch_known): store, day,
                                // seq, t0, t1 are as then (a reader of a span it overlaps says so; one never read
                                // here: damage SQLite found - junk - is needed by no span; a passing error, also a
                                // lasting one, may be a file of this store whose state was lost: every span)
    std::string err;
    int64_t mtime = 0;          // (cache key with bytes and ident)
    int64_t ident = 0;          // (POSIX: the inode and the status change time - a file replaced with the same size and time is read again)
};
// a name this program gives a file of that day: <day>.bha or <day>_<n>.bha (only the migration of a store without a
// record uses it - round 8)
bool program_name(const std::string& name, const std::string& day);

// ---- the record (round 8, ID): the program's own account of its files, kept in the store's meta (arch_files) ----
// For every part it made: the name it gave, the file's identity (POSIX inode) and the segments it committed there (the
// store's delete and the record's change in one transaction). Which file is the recording's, where the next unit is
// appended (K1), what recovery may rewrite (K2), what the limits may delete (K3), what readers read (K4) and what a file
// replaced under its name lost (K5) follow from it.
struct RecSeg {
    int64_t seg = 0, k0 = 0, k1 = 0, leg = 0, t0 = 0, t1 = 0;
};
struct RecFile {
    std::string name;
    int64_t ino = 0;
    std::vector<RecSeg> segs;
    std::string day;   // (round 9: its day label - a part missing from the folder is listed in its day)
};
struct Record {
    std::string store;          // the store it belongs to ("" with loaded false: none yet)
    bool loaded = false;
    int64_t newest = 0;         // the seq of the part the next unit may be appended to (0: a new part)
    int rfails = 0;             // (round 8, finding 2: the recovery's failures in a row, kept across starts)
    std::map<int64_t, RecFile> files;   // seq -> the part
};
// load from the store's meta (text ""; the store's id): loaded false when there is none (a store from before - the
// migration makes one at the first recovery / pass)
void rec_load(const std::string& store, const std::string& text);
Record rec_copy();
// a file's identity (POSIX: the inode; 0 where there is none - Windows); *ok false: it could not be read (no file)
int64_t file_ino(const std::string& path, bool* ok = nullptr);
std::string rec_to_text(const Record& r);
// replace it (the recovery, the migration) - dirty: written with the next arch_known write
void rec_put(const Record& r, bool dirty = true);
// the text to keep when it changed since the last call (dirty)
std::string rec_text(bool* dirty);
// the record with one segment added to part seq (made when new) - the drop's transaction writes it, then rec_add
Record rec_with(const Record& base, int64_t seq, const std::string& name, int64_t ino, const RecSeg& s, bool newest, const std::string& day = "");
void rec_add(int64_t seq, const std::string& name, int64_t ino, const RecSeg& s, bool newest, const std::string& day = "");
// (round 9) the part of that name forgotten - only when the program removed it (the limits, the disk rule, Delete, a
// part it made empty) or the limits reached it while it was missing; true: there was one
bool rec_forget(const std::string& name);
// (round 9) before the program removes a file: the record's parts of that name go into the folder's journal
// (.record_forgotten) - a crash between the removal and the record's change still forgets them at the next listing.
// false: the journal could not be written - the caller removes or forgets nothing (a part of the record removed
// without it would be listed missing for good by a store copy put back)
bool rec_journal(const std::string& name);
// the day label of an epoch second (UTC)
std::string day_of(int64_t s);
std::string dir_path();         // DIR under the working directory (created)
// every *.bha in DIR, read (or from the cache when its size, time and identity are the same:
// a stat per file, a file opened only when it changed - a rescan is cheap)
std::vector<FileInfo> list_files(bool* complete = nullptr);   // (*complete false: the folder could not be listed to its end -
                                                             // the files not reached are not "none")
// a failure's kind: SQLite's extended code, or RC_FORMAT / RC_DECODE (round 5). Damaged for good
// (not a database, corrupt, no such table - an empty file -, another format, a block that does not
// decode) or passing (busy, locked, an I/O error, no memory, cannot open now ...)
constexpr int RC_FORMAT = 0x10000;          // not a version-1 bearing archive (above every SQLite extended code)
constexpr int RC_DECODE = 0x10001;          // a block that does not decode
constexpr int RC_NEWER = 0x10002;           // an archive of a newer version (written by a newer program: kept, not read)
constexpr int DAMAGED_PASSES = 3;           // a passing error that lasts this many rotation passes counts as damage
bool permanent_rc(int rc);
// a reader met a file it could not read (rc as above): damage is remembered for the listing until the
// file changes (its size, time or identity). true: it is damage now (a block that does not decode is at its
// second failure, the file unchanged between - the first may be a read that went wrong: it passes)
bool note_read_failure(const std::string& name, int rc, const std::string& why);
// a block of a readable file did not decode (D1, round 8): it is skipped and counted - the file is listed partly
// damaged (the count kept until the file changes, across starts: arch_known), the rest of it is read. Never damage of
// the whole file. true: the block is listed from now on (its second failure, the file unchanged - round 9, D2: the
// caller republishes the list)
bool note_bad_block(const std::string& name, int64_t block_id);
// a rotation pass starts (the count a passing error is measured in)
void pass_started();
// the files' last known state (readable ones: name, seq, store, day, t0, t1), kept in the store's meta
// across starts: load at the start, the text to keep when it changed (dirty: since the last call)
void known_load(const std::string& text);
std::string known_text(bool* dirty);
void known_mark_dirty();
// forget the listing's memory (the cache, the damage noted, the known state) - what a new process starts with
void listing_reset();
// a name as the page may give it: a file of DIR ("" = not one)
std::string valid_name(const std::string& name);

// a segment being written: the rows of one rotation step
struct Segment {
    int64_t k0 = 0, k1 = 0, leg = 0;      // chunks k0..k1 of the store, or leg > 0: legacy step leg
    int64_t t0 = INT64_MAX, t1 = INT64_MIN;
    int64_t recs = 0, secs = 0, mins = 0, raw = 0;
};

class File {
public:
    File() = default;
    ~File();
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    // open an existing archive (ro: read only). Opened for writing it is a WRITER of the file until close():
    // writers and copies of one file exclude each other (round 5) - wait_copies true: a copy running is asked
    // to stop and waited for (one backup step); false (the rotation's append): busy instead (*err "busy: ...")
    bool open(const std::string& path, bool ro, std::string* err, bool wait_copies = true);
    // make a new one (written as <path>.tmp, renamed when its schema is there)
    // (extra: more meta - the store's recs_since and rebuild_k, which the exports read)
    bool create(const std::string& path, const std::string& store, int64_t seq, const std::string& day, std::string* err,
                const std::vector<std::pair<std::string, std::string>>& extra = {});
    void close();
    sqlite3* db() { return db_; }
    const std::string& path() const { return path_; }

    // appending a segment: begin, blocks, tracks / strs it names, commit (durable: FULL sync)
    bool begin_segment(const Segment& s, int64_t* seg_id, std::string* err);
    bool add_block(int64_t seg, int tbl, int64_t track, int64_t t0, int64_t t1, int64_t n, const std::string& data, std::string* err);
    bool add_track(int64_t id, int64_t freq_hz, const std::string& tid, std::string* err);
    bool add_str(int64_t id, const std::string& s, std::string* err);
    bool commit_segment(int64_t seg, const Segment& s, std::string* err);
    void rollback();

    // the blocks of a table (one track, or every track: -1) that may hold rows in [lo, hi] (native units)
    struct Block {
        int64_t id = 0, seg = 0, track = 0, t0 = 0, t1 = 0, n = 0;
        int codec = 0;
        int64_t k1 = 0, leg = 0;   // its segment's newest chunk / legacy step (a reader takes only committed ones)
        int64_t bytes = 0;         // (id_blocks: its data's size - a question's read limit, before reading it)
    };
    bool blocks(int tbl, int64_t track, int64_t lo, int64_t hi, std::vector<Block>* out);
    bool block_data(int64_t id, std::string* data);
    // (2026-12-06) a codec-2 minutes block's first bytes up to the end of its part 0 (the integer columns) - read with
    // SQLite's incremental blob I/O, so the histograms' pages are not read. false: not readable / not that layout
    bool block_cols(int64_t id, std::string* data);
    // IDs in the history (bearing_ids.hpp): their pieces in a table of their own, idblk (an older program reads,
    // copies and deletes files without looking at it). A block = pieces of one track (bids::enc_block); read only
    // with a committed segment of its file and its track in the file's tracks (an older program's drop of the
    // track or of an uncommitted segment leaves its idblk rows: never read). t0 / t1: the pieces' minutes
    bool add_id_block(int64_t seg, int64_t track, int64_t t0, int64_t t1, int64_t n, const std::string& data, std::string* err, const std::string& lb = "");
    // (the lobe per ID, 2026-12-20) the block's lobes (bids::enc_block_lobes) in idblk's lb column - added to a file
    // made before when lobes come; an older program reads data alone. id_block_lobe: the piece at index (the block's
    // order) - its lobes' blob, "" when it has none (no column, NULL); false: not readable
    bool has_id_lobes();
    bool id_block_lobe(int64_t id, size_t index, std::string* out);
    bool id_blocks(int64_t track, int64_t lo, int64_t hi, std::vector<Block>* out);
    bool id_block_data(int64_t id, std::string* data);
    bool has_ids();   // the file has the table (a file of an older program, or one no ID went into: false)
    // (the segment's pieces' keys (track, t0, k): the recovery's test of a store's pieces against a segment)
    bool id_keys(int64_t seg, std::set<std::tuple<int64_t, int64_t, int64_t>>* keys);
    std::string meta(const std::string& key);
    std::map<int64_t, std::string> strs();
    std::map<int64_t, std::pair<int64_t, std::string>> tracks();   // id -> (freq, tid)
    bool info(FileInfo* fi);
    // remove the segments the store still holds (written, the store's delete not
    // committed: a crash between the two): chunk segments past k_done, legacy
    // steps past leg_step; returns how many were removed (-1: error)
    int drop_uncommitted(int64_t k_done, int64_t leg_step, const std::string& keep = "");   // keep: segments of k_extra (an SQL condition)
    // (round 8, K4: the segments blocks() leaves out - another file's are read, or none: FileInfo::skip)
    void set_skip(const std::set<int64_t>& s) { skip_ = s; }
    // drop every block of these tracks (Delete a frequency's history); true: something was removed
    bool drop_tracks(const std::vector<int64_t>& tracks, std::string* err);
    // (recordings, 2026-12-18) drop the blocks wholly inside the seconds [lo, hi) - a recording deleted: whole blocks
    // only (a block across an edge stays whole); its ID blocks too. true: something was removed. *n: blocks removed
    bool drop_span(int64_t lo, int64_t hi, int64_t* n, std::string* err);
    // (round 5, N1) what drop_span(lo, hi) would remove (blocks), the file tried for writing first if any (a write
    // begun and rolled back): -1 it cannot be read or written (*err), else the count - before anything is removed
    int64_t drop_check(int64_t lo, int64_t hi, std::string* err);
    // the seconds of [lo, hi) that blocks across its edges keep (what drop_span leaves): per table the union of the
    // overlaps, in seconds (secs / recs; the minutes' blocks hold a day each: their overlap apart)
    bool span_edges(int64_t lo, int64_t hi, int64_t* keep_rows_s, int64_t* keep_mins_s);
    int64_t segments();   // -1: could not be read
    int last_rc() const { return rc_; }   // the last failure's kind (permanent_rc); 0: none / the row was not there


private:
    std::set<int64_t> skip_;
    int id_lb_ = -1;   // (has_id_lobes: -1 not asked yet)
    int rc_ = 0;
    std::string wname_;   // registered as this file's writer (released at close)
    sqlite3* db_ = nullptr;
    std::string path_;
    bool in_tx_ = false;
};

// a consistent copy of an archive into dst (a new file): SQLite's backup, a step at a time, from a
// read-only connection - after a writer of the file finished its step; a writer that comes meanwhile asks it
// to stop (false, *cancelled true). The rotation's appends never wait for it
bool copy_archive(const std::string& path, const std::string& dst, std::string* err, bool* cancelled);
// every copy in progress - or waiting for a writer - stops (false, *cancelled true): the receiver stopping, the
// disk rule taking the copies' room back
void copies_cancel();
// a download's copy of this file (a name in DIR) is being made now
bool copying(const std::string& name);

// test hook: called at the named points of a rotation (the randomized test
// throws from it to simulate a crash there)
extern std::function<void(const char*)> crash_hook;
inline void crash_point(const char* where) {
    if (crash_hook) crash_hook(where);
}

}  // namespace arch
}  // namespace bhist
