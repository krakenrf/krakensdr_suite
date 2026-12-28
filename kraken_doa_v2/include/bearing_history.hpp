#pragma once

// Bearing history = the DoA recording (coherent mode, every VFO with DoA): an
// always-on, bounded store of each VFO's MUSIC bearings over hours to days,
// for the page's live azimuth-versus-time waterfall and long-term bearing
// histogram (kraken_doa.html "BEARING HISTORY"), and the rows of the legacy
// DoA recording formats (doa_logger.hpp), exported as files or streamed to
// the page for its map replay (docs/dev/bearing-history.md).
//
// Feeds:
// - rdf_mapper's sampler hands every NEW frame of a VFO with DoA to frame()
//   (not stale after a retune - isResultStale -, with the station's position
//   + heading at the frame's time, the same time alignment as the heat map).
//   Each frame becomes a 360 x 1 deg lobe (the pseudospectrum linear,
//   min..max -> 0..255, turned to the north frame by the heading; the array
//   frame in compass sense when there is no heading), kept in a ring for the
//   live waterfall and summed into the second's row.
// - rdf_mapper's sampler hands every DATA POINT to point(): its recording
//   gate (LOG_GATE:, LOG_GATE_M:, LOG_INTERVAL: - a point every N m driven or
//   every N s, rdf_mapper.hpp) closes a window of the VFO's frames into one
//   row of the legacy formats (the DOA_value.html row's fields; PT_* below
//   say what it is). The same row, read back, is the heat map's bearing.
// Frames while the noise source calibrates are dropped; while a debug playback
// / recording plays (playback::active()) nothing is stored.
//
// Store (bearing_history.sqlite in the working directory, gitignored):
//   secs  one row per VFO and second while the VFO is watched (coherent +
//         DoA on + its MUSIC on, not calibrating) - the level, the squelch,
//         and when MUSIC ran: the frames' mean lobe, peak, confidence,
//         position, heading, bearing sigma. A watched second without frames =
//         the signal was off (squelch closed); no row = nobody watched.
//   mins  one row per VFO and minute: the confidence-weighted bearing
//         histogram of its frames + watched / on seconds (the long spans).
//   recs  the rows of the legacy formats: the data points (one per VFO and
//         gate window), and an older recording's rows (one per VFO and row
//         interval): every field of the DOA_value.html / SQLite row, the
//         spectrum as the SQLite format's u8 blob + its max (deflated); hs =
//         bit 0 compass, the PT_* bits for a point.
//   strs  the station IDs the rows name.
//   tracks  a frequency's history (key: frequency + talker ID, "" = the VFO's
//         whole signal; a VFO moved by more than RETUNE_HZ continues the track
//         within CLAIM_HZ of its new frequency, or starts one).
// Bounded: past the size limit (BRG_HIST_MB, default DEFAULT_MB) the oldest
// data, in recording order, moves into compressed archive files (bearing_archive/,
// bearing_rotate.hpp). All of it - the store, the archives, the audio, the spectrum -
// has one limit (BRG_TOTAL_MB) or is kept by time (BRG_KEEP_H): the oldest goes. The database's freed pages are
// reused - the file stays at about the limit. Queries and exports read through
// the archives.
//
// Commands (control_handler.cpp): BRG_HIST:1 (taken, changes nothing; 0 is
// refused - W20, 2026-12-21: the recording is always on in coherent mode),
// BRG_HIST_MB:<MB> (persisted), BRG_HIST_DELETE:<vfo|-1|T<track>>, GET_BRG_HIST,
// BRG_HIST_EXPORT:<t0>:<t1>:<track|-1>:<csv|sqlite>:<name> (a file in
// doa_recordings/), BRG_HIST_EXPORT_CANCEL; the LOG_* commands
// (doa_logger.hpp). Per page (websocket_server.cpp, transport level, the
// answer goes only to that page): BRG_HIST_Q (a histogram, binary type 12 sub
// 1), BRG_HIST_AT (the lobe at a time, {"brg_hist_at":..}),
// BRG_HIST_LIVE:<vfo|-1> (the waterfall's frames, binary type 12 sub 2),
// BRG_HIST_TRACKS:<req> (the earlier frequencies, {"brg_hist_tracks":..}).
// IDs in the history (2026-12-05): BRG_HIST_IDS:0|1 (persisted); per page
// BRG_HIST_IDQ (the IDs of a span, {"brg_hist_ids":..}), BRG_HIST_IDT (their
// traces, binary type 12 sub 3), BRG_HIST_Q / BRG_HIST_AT with an ID's handle
// I<track>.<hex> as the subject, BRG_HIST_AT's ":1" (the IDs of the moment).
// Route: GET /bearing_history/export?t0=&t1=&track=&fmt= with the header
// X-Kraken-Export: 1 (a span's rows as a legacy CSV / SQLite file, for the
// page's replay).

#include "decimator_manager.hpp"
#include "doa_logger.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace baud { struct EnvAsk; }

namespace bhist {

constexpr int BINS = 360;                  // stored lobe: 1 deg bins
// the binary message type of the histogram (sub 1) and the live waterfall (sub 2); 10 and 11 are
// sweep mode's (main's sweep mode took them first)
constexpr uint32_t BRG_HIST_BIN_TYPE = 12;
constexpr double RETUNE_HZ = 10000;        // a VFO moved further: another frequency's history
constexpr double CLAIM_HZ = 5000;          // a frequency within this of a track continues it
constexpr size_t LIVE_ROWS = 1200;         // frames kept per VFO for the live waterfall
constexpr double DEFAULT_MB = 500, MIN_MB = 20, MAX_MB = 100000;
constexpr int64_t STREAM_MAX_ROWS = 400000; // rows one /bearing_history/export request may carry
// rows a thinned stream (&max=) may read: it reads the whole span to keep one of
// each k - a long span would keep the export thread (and the replay waiting)
// busy for minutes on a Pi (measured: bearing-history.md, (c'))
constexpr int64_t STREAM_MAX_READ = 2000000;   // (the page's BH_RP_MAX_READ: keep equal)
// a thinning group closes at a gap in its rows longer than max(this, every x the row
// interval) - what a group spans at the interval; this: the page's shortest hold of a
// replay row (LR_HOLD) - so rows across a quiet stretch never compete and each side
// keeps a row the page can show
constexpr int64_t THIN_GAP_MIN_MS = 30000;

// frame flags (stored per second, sent with the live rows)
constexpr uint32_t F_POS = 1;              // the station's position is known
constexpr uint32_t F_NORTH = 2;            // its heading is known: the lobe is a compass bearing
constexpr uint32_t F_STATIC = 4;           // a static location (Station Information)
constexpr uint32_t F_COMPASS = 8;          // the heading came from a compass
constexpr uint32_t F_HDG_OK = 16;          // the heading is good enough for the heat map (rdf_mapper's gates)
constexpr uint32_t F_SANDBOX = 32;         // a debug playback's frame (live rows only, never stored)
// the heading was a GPS station's typed one (GPS_HEADING:): a FIXED heading in
// the bearing frames' terms (as F_STATIC's), on a row whose position is the
// GPS's, not a static location's (since 2026-12-16; a receiver from before
// reads such a row's heading as a GPS course)
constexpr uint32_t F_MANUAL = 64;

struct Frame {
    int vfo = -1;
    double freq_hz = 0;
    int64_t t_ms = 0;                      // when its samples were taken (stamp - FRAME_LAG)
    const float* spec = nullptr;           // pseudospectrum, linear, array frame (unit circle CCW from ANT0)
    int n = 0;
    double res_deg = 0;
    float conf = 0;
    bool pos = false;                      // position then known (lat, lon)
    double lat = 0, lon = 0;
    bool heading = false;                  // heading then known (hdg, compass deg)
    double hdg = 0, spd = 0, yaw_dps = 0;
    bool compass = false, fixed = false;   // heading from a compass / a static location
    // the heading typed for a GPS station (manual_ok: not while it moves -
    // rdf_mapper's ManualMotion: the heat map takes it)
    bool manual = false, manual_ok = false;
    // every heading source of that moment (the bearing frames, protocol 3): the
    // GPS course (gps_ok: it passes the heat map's gate - moving, not turning),
    // the compass, a static location's or a GPS station's typed (fixed) heading
    bool gps = false, gps_ok = false, cmp = false, fix = false;
    double gps_hdg = 0, cmp_hdg = 0, fix_hdg = 0;
};

void start();
void stop();
// rdf_mapper's sampler: every new frame of a VFO with DoA (cheap: a lobe + a queue)
void frame(const Frame& f);

// A data point's facts (DoaRecord::row_flags = the store's recs.hs, the
// exports' P<flags> / row_flags): bit 0 compass (as an older row's hs), PT_POINT
// set on every point. A row without PT_POINT is a frame's row (an older
// recording): its replay gates it as it always did
constexpr uint32_t PT_COMPASS = 1;
constexpr uint32_t PT_POINT = 2;
// a BEARING OF THE MAP: the heat map took it (and a replay takes it) - the window
// the heat map's gate makes from the usable frames, or a burst's (rdf_engine.hpp
// GateCfg::keep). Off: no usable heading at all, or a stretch that ended before
// it covered its distance / period because the station stopped or turned (the
// frames went on without a usable heading), its age, a Reset, a change of the
// station or the settings. A row with frames in its lobe (bits 8-17) holds the
// lobe in its spectrum (array frame, at its heading) with the bit on or off
constexpr uint32_t PT_MAP = 4;
constexpr int PT_KIND_SHIFT = 3;           // 3 bits: the heading's source
constexpr uint32_t PT_KIND_GPS = 1, PT_KIND_COMPASS = 2, PT_KIND_STATIC = 3, PT_KIND_TYPED = 4;
constexpr uint32_t PT_TIME = 64;           // made by time (else by distance)
constexpr int PT_FRAMES_SHIFT = 8;         // 10 bits: the frames in its lobe (capped 1023)
constexpr int PT_ALL_SHIFT = 18;           // 10 bits: all its frames (capped 1023)
constexpr uint32_t PT_COUNT_MAX = 1023;
// rdf_mapper's sampler: a data point's row (row_flags set) - stored with the
// next flush unless the store is off, not ready or a debug playback runs
void point(DoaRecord&& r);

// the startup settings replay ran (control_handler): before it nothing is
// stored - the receiver doesn't know its frequency yet (it takes heimdall's
// data for its default 100 MHz), rows would land on a wrong track
void settings_restored();
// always true (W20, 2026-12-21: no switch); what pauses it - another mode, a
// playback, a calibration - is the sampler's and the worker's own
bool enabled();
// IDs in the history (docs "IDs in the history", bearing_ids.hpp): rdf_mapper's sampler, a talker's new result -
// a transmission's frame (f.t_ms = its stamp - FRAME_LAG) or a packet talker's recomputed bearing (f.t_ms = the
// air time of its newest packet); its spectrum's peak is the bearing, as frame() takes a VFO's. tid "" / "?" and
// spatial talkers never come here. n = the frames / packets it is from. Cheap: a peak + a queue
void id_frame(const Frame& f, const std::string& tid, const std::string& label, const std::string& plugin, bool packet, int n);
// BRG_HIST_IDS:0|1 (persisted, default on): off = no new ID points (the stored ones stay readable)
void set_ids_enabled(bool on);
bool ids_enabled();
bool set_max_mb(double mb);
double max_mb();
// the archives (bearing_archive.hpp, bearing_rotate.hpp): their size limit (0 =
// off: the oldest is deleted when the store is full) and age limit in days
// recorded (0 = none). from_page: a page's change (not the startup / replay) -
// deletions wait DELETE_GRACE after the last one
constexpr double ARCH_DEFAULT_MB = 1000, ARCH_MIN_MB = 20, ARCH_MAX_MB = 1000000;
constexpr int ARCH_MAX_DAYS = 36500;
bool set_arch_mb(double mb, bool from_page);
bool set_arch_days(int days, bool from_page);
double arch_mb();
int arch_days();
// (W24) BRG_KEEP_H:<hours> - what is kept: 0 By size (the limits above, the audio's BRG_AUD_MB), 1 - KEEP_MAX_H By
// time: the newest that many hours recorded of the bearings (the store and its archives) and the audio, the older
// deleted oldest first; the archives' size and age limits and the audio's size limit do not apply then, the disk's
// reserve does (its oldest first). from_page: the grace as for the limits above
constexpr int64_t KEEP_MAX_H = 36500LL * 24;
bool set_keep_h(int64_t h, bool from_page);
int64_t keep_h();
// (2026-12-28) BRG_TOTAL_MB:<MB> - By size, ONE limit for everything recorded: the store, its archives, the audio and the
// spectrum; past it the oldest of all of them goes. BRG_HIST_MB only says when the store's oldest moves into the
// archives (half of this at most); BRG_ARCH_MB, BRG_AUD_MB, BRG_SPEC_MB are kept for older pages and act no more
constexpr double TOTAL_DEFAULT_MB = 1000, TOTAL_MIN_MB = 100, TOTAL_MAX_MB = 1000000;
bool set_total_mb(double mb, bool from_page);
double total_mb();
// a size limit changed from a page (BRG_HIST_MB): deletions wait the grace too
void limit_changed_from_page();
// {"brg_arch":{ver, dir, files:[...]}} (BRG_ARCH_LIST)
std::string arch_list_message();
// the archive list changed since the last call (the pages are sent it again)
bool take_arch_changed();
// BRG_ARCH_LIST: the folder rescanned on the archive thread (a stat per file, a file read
// only when it changed), then every page sent the list (take_arch_changed); false: not
// running - the caller sends arch_list_message() itself
bool arch_list_request();
// BRG_ARCH_DELETE:<name|day> / BRG_ARCH_EXPORT:<name|day>:<fmt>[:<file>]: queued; the
// answer (or refusal) in the status' arch.last (a day: "<YYYY-MM-DD>@<store id>"; its
// delete takes every part or none)
void arch_command(const std::string& cmd);
// an archive file's path for the download route ("" = no such archive)
std::string arch_path(const std::string& name);
// a day of one store, "<YYYY-MM-DD>@<store id>" (the list's `dayref` / days[].ref): true + its parts
bool parse_day_ref(const std::string& ref, std::string* day, std::string* store);
// what an archive reference names in the published list: a file name -> that file; a day
// reference -> the day's files in recording order (part 1 first); empty: nothing listed
std::vector<std::string> arch_names(const std::string& ref);
// GET /bearing_archive/<name>: a consistent copy of the archive into a temporary
// file (doa_recordings/bhx-arch-*.tmp, the caller removes it), made on the archive
// thread - never of a file in the middle of a write. done(200, path) or done(code,
// message); false: not now (not running, too many waiting)
using SnapDone = std::function<void(int code, const std::string& path_or_msg)>;
bool arch_snapshot(const std::string& name, SnapDone done);
// the copy's bytes stay held (capped, counted as free for the disk rule) until the lease is dropped - the
// route keeps it while it sends the copy; a copy nobody takes: copy_release
std::shared_ptr<void> copy_lease(const std::string& path);
void copy_release(const std::string& path);
// the route: how to end a copy's download while it is sent (the disk rule takes the copies' room back first)
void copy_on_cancel(const std::string& path, std::function<void()> fn);
// the disk short: every download copy held is stopped and its bytes given back (true: there were some)
bool release_copies();
// the recording gate's period (LOG_INTERVAL:), 100 .. 3600000 ms (status interval_ms)
void set_interval_ms(int ms);
int interval_ms();
// the gate's settings or the gate in use changed: the status (brg_hist.gate = rdfmap::gate_json) goes out
void gate_changed();
// forget the history of the VFO's current frequency (-1: everything)
void delete_history(int vfo);
// forget one track's history (BRG_HIST_DELETE:T<track> - an earlier frequency's, or any); false + *err: no such track
bool delete_track(int64_t track, std::string* err);
// {"brg_hist":{on, mb, bytes, ..., vfos:[...], export:{...}}} - see the doc
// (recordings, bearing_recs.hpp, 2026-12-18; in steps since round 4) delete the seconds [a, b) of every track: the
// store, in steps of at most ~150 ms on the worker (its frames, flushes and the pages' questions served between
// them); the audio (baud::delete_span, its own steps); then the archives' blocks wholly inside (whole blocks only);
// then the IDs' directory counted again from what is kept - driven from the archive thread, in that order. Every step
// is complete when it commits: a delete cut off is done again from its start and goes on from what the stores hold.
// (round 5) Everything that can refuse is asked before the first removal: a span that holds data written after its
// end mark (kpos / apos: the stores' write positions the mark kept, -1 none; rows before b - late_s only), an archive
// file it changes or a store that cannot be written. Then a mark in the store says the delete began (until it is
// done): a failure after it - in this run or a later one - is "stopped part way", never "refused".
// prog(pct) and done(end, why) on the archive thread. false: not now (not running, a playback)
enum class SpanEnd {
    done,      // everything of it is gone from the store, the audio and the archives
    refused,   // nothing of it was removed (why)
    failed,    // stopped part way (why): done again, it goes on
    stopped    // the program stops: it goes on at the next start
};
struct SpanDel {
    int64_t a = 0, b = 0;            // seconds
    int64_t kpos = -1, apos = -1;    // the end mark's positions: the bearing store's chunk number, the audio's chunk id
    int64_t late_s = 0;              // data later than the mark counts only before b - late_s (what the stores write late)
    bool resumed = false;            // an older program's run (no mark in the store) may have removed part of it
};
using SpanDone = std::function<void(SpanEnd end, const std::string& why)>;
using SpanProgress = std::function<void(int pct)>;
bool delete_span(const SpanDel& d, SpanDone done, SpanProgress prog);
// the bearing store's newest chunk number (-1: not open) and the count of its renumberings (a position of another
// count says nothing) - a recording's mark keeps both
int64_t write_pos();
int64_t write_epoch();
// what of [a, b) the archives keep after delete_span: seconds of rows in blocks across its edges, seconds of the
// minutes' blocks (a day each) across them, and the seconds of the span the archive files cover. false: a file
// could not be read
bool span_edges(int64_t a, int64_t b, int64_t* keep_rows_s, int64_t* keep_mins_s, int64_t* arch_rows_s);
// (recordings' list, 2026-12-18) about how many bytes the store and this store's archives hold of each span [a, b)
// (seconds): the store's chunks and the archive files, each in proportion to its overlap. Its own read-only
// connection - any thread, not the uWS loop's (a read of the chunks table). false: the store could not be read
bool span_bytes(const std::vector<std::pair<int64_t, int64_t>>& spans, std::vector<int64_t>* bytes);
void poke_status();                                      // the status sent again soon (another module's part changed)
std::vector<std::pair<int64_t, double>> track_freqs();   // every track: id, frequency (Hz)
// (recordings, round 4) the decimators (VFOs) a track was on in [a_s, b_s) - the lanes' runs (a read-only connection)
std::vector<int> track_lanes(int64_t track, int64_t a_s, int64_t b_s);
// the oldest second held at or after floor_s (the store and this store's archive files; 0: none) - a recording's start
// read past rows stamped before the clock was set
int64_t first_s_from(int64_t floor_s);
int64_t oldest_s();                                      // the oldest second held: the store's or this store's archives' (0: none)
bool export_running();                                   // a file export (BRG_HIST_EXPORT) runs
std::string status_message();
bool status_changed();   // since the last status_message() (+ every 5 s)
// a file in doa_recordings/ was written or finished since the last call (the
// pages' recordings list is sent again)
bool take_files_changed();
void mark_files_changed();   // (another writer of doa_recordings/: a saved recording, 2026-12-18)

// Per-page queries: parse cmd (BRG_HIST_Q:... / BRG_HIST_AT:...), run it on
// the history's thread, the answer to reply() from there. false: malformed.
// The <vfo> field may be T<track>: a question about that track (an earlier
// frequency no VFO is on; the answer's vfo -1). BRG_HIST_TRACKS:<req> - the
// earlier frequencies' list ({"brg_hist_tracks":..}) - is answered at once
using Reply = std::function<void(std::string msg, bool binary)>;
// page: the asking page (0: none) - a page has one question of a kind per VFO
// (and one by track, whatever the track) queued at most: a newer one replaces
// a queued older one, which gets no answer
bool query(const std::string& cmd, Reply reply, uint64_t page = 0);
// the live waterfall: the VFO's frames after *seq (binary type 12 sub 2), at
// most max (the newest); *seq moves on
std::vector<std::string> live_rows(int vfo, uint64_t* seq, size_t max);

// --- exports: a span of the legacy rows in the legacy formats ---------------
struct Span {
    int64_t t0_ms = 0, t1_ms = 0;          // [t0, t1)
    int64_t track = -1;                    // a track's rows; -1 = every track (every VFO)
    int lane = -1;                         // (lanes by decimator, 2026-12-15) >= 0: only decimator <lane>'s rows - "L<lane>" in
                                           // the track field (track -1 then)
    DoaFormat fmt = DoaFormat::CSV;
    int64_t max_rows = 0;                  // a stream (the replay): at most ~this many - one row of each k (0: all)
    std::string arch;                      // only this archive file's rows, or a day's ("<day>@<store>": every part, rows once in
                                           // recording order) ("" = the store and this store's archives)
    std::vector<std::pair<int64_t, int64_t>> spans;   // only rows inside these [a, b) ms (empty: all of [t0, t1))
    bool whole = false;                    // (a recording saved, bearing_recs.hpp) a stream without STREAM_MAX_ROWS
    // (an ID's heat map, 2026-12-20) a stream of one ID's seconds only: its handle I<track>.<hex> / X<plugin>.<hex>
    // (the route's &id=; track then not read) - each second a data point of its lobe (or its point) at its heading
    std::string idh;
};
// (an ID's heat map) a handle the route's &id= takes: I<track>.<hex> or X<plugin>.<hex>, as the moment questions
bool id_handle_ok(const std::string& h);
// parse "<a>-<b>,<a>-<b>" (epoch s, decimals allowed; <= 64) into sp->spans; false + *err
bool parse_spans(const std::string& s, Span* sp, std::string* err);
// parse "<t0>:<t1>:<track|-1|L<vfo>>:<csv|sqlite>" (epoch s, decimals allowed); false + *err
bool parse_span(const std::string& s, Span* out, std::string* err);
// write it into doa_recordings/<name> (a new file; one export at a time):
// progress and the result in the status' "export"; false + *err: refused
bool export_file(const Span& sp, const std::string& name, std::string* err);
// BRG_HIST_EXPORT:'s argument "<t0>:<t1>:<track|-1>:<csv|sqlite|zip>:<name>" ->
// export_file (zip: brec::cmd_export); a refusal is also put into the status'
// "export" (state "error"), so the page that asked sees why
bool export_command(const std::string& arg, std::string* err);
void export_cancel();
// (W17, 2026-12-21) an export in format zip runs as brec's save job (bearing_recs.hpp cmd_export); its progress and
// result are the status' export as any export's: begun (state running, fmt "zip"), then each note of its job (pct
// given by the job; rows = the bearings' rows once known). A note for another export id is dropped
void export_zip_begin(uint64_t id, const Span& sp, const std::string& name);
void export_zip_note(uint64_t id, const std::string& state, double pct, int64_t rows, int64_t bytes, const std::string& err);
// the same into a temporary file for the route: done() on the export thread
// with the HTTP status (200: path = the file, to stream and remove; else
// path = the message), the rows, the first stored second of the span
// (every: 1 = every row of the span, k = one row of each k - Span::max_rows)
using StreamDone = std::function<void(int status, const std::string& path, int64_t rows, int64_t first_s, int64_t every)>;
// (round 9, D2) the same with the answer's note: "" or, at 200, what the file lacks - blocks of an archive that did not
// decode were skipped ("some of the archive <name> could not be read (a block that does not decode)"); the route sends
// it as the header X-Kraken-Partial
using StreamDoneNote = std::function<void(int status, const std::string& path, int64_t rows, int64_t first_s, int64_t every, const std::string& note)>;
bool export_stream(const Span& sp, StreamDoneNote done, std::string* err, std::shared_ptr<std::atomic<bool>> gone = nullptr);
// gone: set when the client goes away - the export then ends at its next step
// (waiting or halfway) with 499 and its place in the queue is free
bool export_stream(const Span& sp, StreamDone done, std::string* err, std::shared_ptr<std::atomic<bool>> gone = nullptr);

// --- the legacy DoA Recording session (LOG_START .. LOG_STOP; doa_logger.hpp)
struct SessionInfo {
    bool running = false;                  // LOG_START .. LOG_STOP
    bool finishing = false;                // LOG_STOP sent, the last rows being written
    DoaFormat fmt = DoaFormat::SQLITE;
    std::string name;                      // the file in doa_recordings/
    int64_t t0_ms = 0, t1_ms = 0;
    uint64_t bytes = 0, entries = 0;
    std::string err;
};
// the rows queued from now on (every VFO, by row number - not by the clock)
// go into doa_recordings/<name> too (added to an existing file, as the logger
// did). Never waits: the file is opened on the export thread, a session still
// being finished is followed by this one. false + *err: refused (no name, CSV
// onto SQLite, a file export's name, the store can't record)
bool session_start(DoaFormat fmt, const std::string& name, std::string* err);
// the rows queued up to now are written, then the file closed (asynchronous;
// SessionInfo::finishing until then)
void session_stop();
bool session_wait(int timeout_ms);         // true: no session busy (any more)
// (W21, 2026-12-21) a loaded file written on (brec's "Continue writing"): the rows queued from now on also go into path
// (an existing DoA log - its rows kept, the new ones added as a session adds them: SQLite transactions, CSV lines,
// made durable every SYNC_MS) - not the DoA Recording's session (its status and LOG_* never show it). One session
// runs at a time: refused while one runs (and session_start while this runs). hold: the file is not opened (its rows
// wait) until append_release - a file still being made. id > 0, or 0 + *err
uint64_t append_start(DoaFormat fmt, const std::string& path, const std::string& name, std::string* err, bool hold = false);
void append_release(uint64_t id);
void append_stop(uint64_t id);             // the rows queued up to now written, then the file closed
struct AppendInfo {
    bool known = false, running = false, done = false, opened = false;
    uint64_t entries = 0, bytes = 0;
    uint64_t syncs = 0;                    // how often its rows were made durable in the file
    std::string err;
};
AppendInfo append_info(uint64_t id);
SessionInfo session_info();
// a session or a file export writes doa_recordings/<name> (LOG_DELETE refuses it)
bool name_busy(const std::string& name);
// the store can't write ("" = fine): the database can't be opened / the last write failed
std::string store_error();

// --- the bearing audio's pairing (bearing_audio.hpp) ----------------------------
// this store's id ("" until the store is open)
std::string store_id();
// the track the bearing rows of VFO vfo at wall time t_ms (epoch ms) were
// stored under - by the VFO and the moment alone: > 0 that track; 0 none (no
// row of that VFO then - nothing of that moment is kept); -1 not known yet (the
// worker has not closed that moment's seconds - ask again; wait = false: the
// rows made so far decide, -1 only if there is none and the moment is open)
int64_t audio_track(int vfo, int64_t t_ms, bool wait);
// (the envelope, 2026-12-15) BRG_AUD_ENV of a lane (L<vfo>): its pieces - which track the decimator recorded when -
// found on the worker (one such question a page waits: a newer replaces it), then the audio store's reader answers
// (baud::envelope); a decimator number without a question slot is refused there. reply: on either thread
bool lane_env(const baud::EnvAsk& a, std::function<void(std::string)> reply, uint64_t page);

}  // namespace bhist
