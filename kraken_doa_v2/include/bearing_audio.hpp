#pragma once

// Bearing audio: the received audio recorded with the bearing history
// (bearing_history.hpp), per VFO, stamped with the receiver's wall clock, so a
// replay in the Bearings window plays the voice that belongs to the bearings
// shown (docs/dev/bearing-audio.md - sections 1 - 6 are the contract with the
// page, section 7 this receiver's design).
//
// Feeds (never blocking: bounded queues, what does not fit is dropped and
// counted):
// - data_receiver's decimation thread stamps every IQ packet on the stream
//   clock (stream_stamp: the sample count anchored to the wall clock by the
//   EARLIEST arrivals) and hands each recorded VFO's block (the stream its live
//   audio / the Recorder get) to feed_iq(); the "dsp" thread keeps a 300 ms IQ ring while the
//   squelch is closed, demodulates (its own FMDemodulatorRobust, the live
//   audio's) while it is open + 500 ms, and encodes Opus in 20 ms packets.
// - a digital decoder's decoded voice (8 kHz, dig::set_brg_voice_handler) for
//   a VFO on demod "Digital".
// Store (bearing_audio.sqlite in the working directory, gitignored): chunks
// of <= 50 packets keyed by the bearing store's track id (bhist::audio_track:
// the track the bearing rows of that VFO and moment were stored under) and
// t_ms. Size limit BRG_AUD_MB; the newest 60 s are never trimmed.
//
// Commands (control_handler.cpp): BRG_AUD:0|1, BRG_AUD_MB:<MB>,
// BRG_AUD_KBPS:<kbit/s> (all three persisted), BRG_AUD_DELETE. Per page (websocket_server.cpp): BRG_AUD_Q.
// Route: GET /bearing_audio?track=&t0=&t1=[&fmt=ogg] (websocket_server.cpp).

#include "signal_processing/fm_demodulator.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace baud {

constexpr double DEFAULT_MB = 500, MIN_MB = 20, MAX_MB = 100000;
constexpr int64_t PREROLL_MS = 300;        // audio kept from before the squelch opened
constexpr int64_t HANG_MS = 500;           // ... and after it closed
constexpr int FRAME_MS = 20;               // one Opus packet
constexpr int CHUNK_PACKETS = 50;          // a stored chunk holds at most this many (1 s)
// (recordings, round 4) the latest a chunk is written after its start: its packets (1 s), the timing's hold-back
// (HOLD_MAX_MS 120 s - or a run's stretch waiting at most SEG_IDLE_MS 150 s), waiting for its track (PEND_MAX_MS
// 60 s), the queue to the writer (QUEUE_S 3 s) and the commit (COMMIT_MS 1 s); bearing_audio.cpp checks the sum
constexpr int64_t LATE_MAX_MS = 1000 + 150000 + 60000 + 3000 + 1000;
constexpr int64_t PROTECT_MS = 60000;      // the newest audio the size limit never deletes
constexpr int64_t RESPONSE_MS = 60000;     // audio in one /bearing_audio answer at most
constexpr int64_t OGG_MAX_MS = 6LL * 3600 * 1000;   // a fmt=ogg file at most (413 beyond)
constexpr int MAX_RUNS = 2000;             // BRG_AUD_Q entries at most
constexpr int64_t DRIFT_MS = 250;          // a decoder's voice this far ahead of its run's count starts a new run
constexpr uint16_t FLAG_RUN_START = 1;
// (round 5, N3) a part of an older chunk written again under a new id (a cut: a newer chunk over it, a recording's
// delete across it) - old audio at a new position: never taken for audio written after a recording's mark (span_newer)
constexpr uint16_t FLAG_MOVED = 2;

// startup (main.cpp): the persisted settings first (set_enabled, set_max_mb),
// then start(); stop() at shutdown writes what is queued and closes the store
void start();
void stop();
void set_enabled(bool on);
bool enabled();
bool set_max_mb(double mb);                // false: outside MIN_MB .. MAX_MB (nothing changed)
double max_mb();
// (W24, By time) the bearings' rule in force (bearing_history.cpp - its grace included): by_time - BRG_AUD_MB does
// not apply (since 2026-12-28 always: By size BRG_TOTAL_MB cuts the same way); cut_ms > 0 - the audio that ends before it goes (the bearings kept begin there, or the disk's cut second:
// disk true - fix round 1, one shortfall for both stores, bearing_rotate.cpp disk_cut); tight - the disk under its
// margin: the free pages go back to the file system. Never the newest PROTECT_MS, never in a playback's sandbox
void set_time_rule(bool by_time, int64_t cut_ms, bool disk = false, bool tight = false);
// (fix round 1) for the disk's shortfall: the audio's bytes per minute (first second, bytes - scaled to the pages
// used; the protected newest left out), oldest first, and the file's free pages (bytes). A read-only connection
// the store's used bytes, as the status says them (any thread; the total limit counts them)
int64_t stored_bytes();
bool disk_items(std::vector<std::pair<int64_t, int64_t>>* per_min, int64_t* spare);
// ("Audio quality", 2026-12-18) the Opus bitrate (kbit/s) of what is recorded from now on - also a run's encoder that
// runs now, from its next packet (on the dsp thread); what is stored stays. false: outside BRG_AUD_KBPS_MIN ..
// BRG_AUD_KBPS_MAX (config.hpp; nothing changed)
bool set_kbps(int kbps);
int kbps();
// BRG_AUD_DELETE: every chunk (false: not now - a playback runs)
bool delete_all();
// BRG_HIST_DELETE:<vfo|-1> (bearing_history.cpp, on its worker when it ran):
// the audio of the deleted tracks; and what is still on its way from before
// the command (cut_ms, wall) of that VFO (-1: any) goes too unless it is on a
// track in `kept` (the tracks that existed then and stay); job_ms: when the
// deletion ran (a deleted track's id may be used again after it)
void delete_tracks(int vfo, const std::vector<int64_t>& tracks, const std::vector<int64_t>& kept, int64_t cut_ms, int64_t job_ms);
// (recordings, 2026-12-18; in steps since round 4) a recording deleted: the audio of [a_ms, b_ms) of every track, on
// the store's thread, a transaction of at most ~150 ms a step with the writer's own work between steps. On that thread:
// prog(pct) after a step, then done(0 done | 1 failed, why | 2 not now: stopping, a playback, no store yet - ask
// again). false: not running - done not called. longest_ms: the longest step
struct SpanJob {
    std::function<void(int code, const std::string& why)> done;
    std::function<void(int pct)> prog;
    int64_t longest_ms = 0;
    bool removed = false;   // (round 5, N1) a step committed a change: something of the span was removed
};
bool delete_span(int64_t a_ms, int64_t b_ms, std::shared_ptr<SpanJob> job);
// (round 5, N1) the audio store can be written (a delete's check before it removes anything): false and why if it
// cannot - opened read-only (the file or its folder not writable). No store: true. A connection of its own (any thread)
bool store_writable(std::string* why);
// the newest chunk id the store has written (-1: no store open) - a recording's mark keeps it
int64_t write_pos();
// (recordings, round 4) where a track's audio is: the windows a_ms + n * step_ms of [a_ms, b_ms) that hold a chunk of
// it, found through the store's index (a jump a window, never a walk of the calendar); *first_ms: its first chunk's
// start (0 none). And the oldest chunk start at or after floor_ms (0: none). Read-only connections of their own
std::vector<int64_t> held_windows(int64_t track, int64_t a_ms, int64_t b_ms, int64_t step_ms, int64_t* first_ms);
int64_t first_ms_from(int64_t floor_ms);
// 1: [a_ms, b_ms) holds a chunk written after position pos (a mark's write_pos: the clock was set back over it),
// 0: none, -1: not known (the store could not be read). A read-only connection of its own (any thread)
int span_newer(int64_t a_ms, int64_t b_ms, int64_t pos);
// the settings replay is done (the contract's gate; before it nothing is recorded).
// After a debug playback it also ends the sandbox (section 7: from the playback's
// start until this call the store is not touched)
void settings_restored();
// a settings replay starts (ControlHandler::apply_persisted_settings) - a test
// hook only: with KRAKEN_BAUD_TEST_WINDOW=1 one whole writer pass with a trim
// pass runs now (after a playback: in the window before the user's settings are back)
void settings_replay_begins();

// the brg_hist status' "audio" member ({"on":..,"mb":..,...}); status_changed:
// something a page should see at once (on / off, the limit, a deletion, the
// VFOs being recorded) since the last status_json()
std::string status_json();
bool status_changed();

// --- the taps -----------------------------------------------------------------
// the decimation thread, per VFO and block: does this VFO's audio go into the
// recording now? (cheap: atomics) - the same gates as the bearing history's
bool wants(int vfo, bool music_on);
// The stream clock (section 7): every IQ packet the decimation thread takes,
// in order (seq: the packet's number - a jump = lost samples; samples per
// channel; when it arrived) -> its position on the stream's sample count: the
// epoch (a new one where the count starts again: a reconnect, heimdall
// calibrating - reanchor -) and the ms since the epoch's sample 0. Wall times
// are given to positions later, when they are final (the hold-back)
struct Stamp {
    uint64_t epoch = 0;
    double pos = 0;
};
Stamp stream_stamp(uint64_t seq, uint32_t samples, std::chrono::steady_clock::time_point arrival, bool reanchor);
// its block: the samples its live audio gets (n may be 0: a beamformer's empty
// block keeps the sequence), at rate_hz, on rf_hz; seq = the IQ packet's
// number, epoch / pos = its Stamp; delay_ms = the decimator's delay (pos less
// it is the position of the signal in the block's first sample)
void feed_iq(int vfo, const std::complex<float>* x, size_t n, float rate_hz, double rf_hz, DemodulatorMode mode,
             bool squelch_on, bool squelch_open, bool digital_voice, uint64_t seq, uint64_t epoch, double pos,
             double delay_ms = 0);
// the store is complete up to this wall ms (the status' and BRG_AUD_Q's `final`)
int64_t final_ms();
// a digital decoder's voice (8 kHz), on the decoder's thread
void feed_voice(int vfo, const float* x8k, size_t n);

// --- the questions --------------------------------------------------------------
// BRG_AUD_Q:<req>:<track>:<t0_ms>:<t1_ms> -> reply({"brg_aud":{...}}) later, on
// the reader thread; false = malformed (no answer). One question per page is
// queued: a newer one replaces a waiting older one (that one gets no answer)
bool query(const std::string& cmd, std::function<void(std::string)> reply, uint64_t page);

// (lanes by decimator, bearing_history's BRG_HIST_LANES) per group of pieces (track, a s, b s) - a lane's runs - the share
// of each of cols columns of [t0, t1) s with stored audio: 2 hex digits a column ("--" for one starting before from),
// to done on the reader thread (have false: no audio store - the answer has no "aud"). false: not queued (done not called)
using LanePiece = std::array<int64_t, 3>;
using LaneAudioDone = std::function<void(bool have, std::vector<std::string> hex)>;
bool lane_audio(int64_t t0, int64_t t1, int cols, int64_t from, std::vector<std::vector<LanePiece>> groups, LaneAudioDone done, uint64_t page = 0);

// (the envelope, 2026-12-15) BRG_AUD_ENV:<req>:<track | L<vfo>>:<t0_ms>:<t1_ms>:<cols 1..2000> - the peak of the stored
// audio per column of [t0, t1): {"brg_aud_env":{...,"lvl":"<2 hex digits a column>"}} - 00 no audio, 01 audio recorded
// with no level kept, 02..ff the peak (-60 .. 0 dBFS), -- not known (docs/dev/bearing-audio.md, "The envelope").
// (2026-12-16, status audio.env 3) "avg" beside it, the same length and coding: the column's MEAN level - the mean of
// its packets' amplitudes (linear), as a code.
// parse_env: false = malformed (no answer); a lane (vfo >= 0) is turned into its pieces by the bearing history
// (bhist::lane_env), a track is one piece
struct EnvAsk {
    uint32_t req = 0;
    std::string h;               // the subject as asked ("123", "L0")
    int64_t track = 0;           // a track's question
    int vfo = -1;                // a lane's (L<vfo>: 0..999 - the bearing history refuses those it has no slot for)
    int64_t t0 = 0, t1 = 0;      // ms
    int cols = 0;
    // (a segmented time axis, 2026-12-15) BRG_AUD_ENV:<req>:<subject>:S<a_ms>_<b_ms>_<n>,...:S:<cols> - each segment
    // (a, b ms, n columns) answered as the uniform question of [a, b) with n columns; empty: the uniform form. With
    // segments t0 / t1 are the first a and the last b, cols the sum of the n
    std::vector<std::array<int64_t, 3>> segs;
    // (2026-12-17, status audio.env 4) M<lane>.<lane>... - several lanes in ONE question (the timeline's rows): each a
    // decimator 0..15, or E (-1: the Earlier lane, the runs whose decimator is not known); 1..17 of them, no one twice.
    // The answer carries "lanes":[{"l":"L<vfo>" | "E", "lvl", "avg", "pk", "ok"(, "sok")}] in the order asked
    std::vector<int> many;
};
bool parse_env(const std::string& cmd, EnvAsk* a);
// the answer built on the reader thread (one question a page waits: a newer replaces it - that one gets no answer):
// pieces = (track, a s, b s) - where the subject's audio is that track's; unknown_s: spans (s) whose pieces are not known
// ("--"); ok false: the pieces were not all read. false: no audio store thread (reply not called)
bool envelope(const EnvAsk& a, std::vector<LanePiece> pieces, std::vector<std::pair<int64_t, int64_t>> unknown_s, bool ok,
              std::function<void(std::string)> reply, uint64_t page);
// (a segmented time axis) a segmented question's parts: one a segment of a.segs, in its order - each what envelope()
// takes for the uniform question of that segment. One answer; the dirty minutes made by the reader are bounded over
// the whole question (the newest segments first)
struct EnvPart {
    std::vector<LanePiece> pieces;
    std::vector<std::pair<int64_t, int64_t>> unknown_s;
    bool ok = true;
};
bool envelope_seg(const EnvAsk& a, std::vector<EnvPart> parts, std::function<void(std::string)> reply, uint64_t page);
// (2026-12-17) a question of several lanes (a.many): per lane, in a.many's order, its parts - one (the uniform form) or
// one a segment. One answer, the dirty minutes made by the reader bounded over the whole question
bool envelope_many(const EnvAsk& a, std::vector<std::vector<EnvPart>> lanes, std::function<void(std::string)> reply, uint64_t page);
// the answer that says the question was refused (a lane without a question slot; a receiver whose audio store is not running)
std::string env_refused(const EnvAsk& a, const std::string& why);

// GET /bearing_audio: parse the query parameters (false: 400 + *err)
struct Fetch {
    int64_t track = 0, t0 = 0, t1 = 0;
    bool ogg = false;
    bool by_start = false;   // (recordings, 2026-12-18) only the packets starting in [t0, t1): a chunk across an end cut as delete_span cuts it
};
bool parse_fetch(const std::string& track, const std::string& t0, const std::string& t1, const std::string& fmt, Fetch* f,
                 std::string* err);
// the answer, built on the reader thread: done(code, body, filename) - 200 + the
// KBA1 blob (filename "") or the Ogg Opus file (its attachment name), else the
// code and a message. false: not now (too many waiting - 503)
using FetchDone = std::function<void(int code, std::string body, std::string filename)>;
bool fetch(const Fetch& f, FetchDone done);   // (KBA1 only)
// fmt=ogg, in pieces (section 7): ogg_open plans the file on the reader thread
// and calls start(200, "", filename, total bytes, stream) - or an error code and
// a message (404 no audio, 413 over 6 h, 500, 503) with no stream; then each
// ogg_next builds the next piece there: piece(bytes, ok) - ok false: the store
// changed under the plan (end the response; the file would not be what it said).
// Every step is a short read taken only when no question / fetch waits.
// false: not now (503)
struct OggStream;
using OggStart = std::function<void(int code, std::string msg, std::string filename, uint64_t total, std::shared_ptr<OggStream> s)>;
bool ogg_open(const Fetch& f, OggStart start);
bool ogg_next(const std::shared_ptr<OggStream>& s, std::function<void(std::string piece, bool ok)> piece);
void ogg_cancel(const std::shared_ptr<OggStream>& s);   // (the client went away)
// (recordings, 2026-12-18) a planned file's runs: [utc ms of the run's first packet, its granule] - a new run where a
// chunk does not follow the last one's end (a pause); *audio_ms: the audio it holds. Read after start() gave the stream
std::vector<std::pair<int64_t, int64_t>> ogg_runs(const std::shared_ptr<OggStream>& s, int64_t* audio_ms);
int64_t oldest_s();   // the oldest second of audio stored (0: none)
// (recordings' list, 2026-12-18) about how many bytes the store holds of each span [a, b) (ms): its chunks starting
// in the span (counted on the t index) times the store's bytes per chunk. Its own read-only connection - any thread,
// not the uWS loop's (index scans); *stop set: it ends soon. false: the store could not be read (or stopped)
bool span_bytes(const std::vector<std::pair<int64_t, int64_t>>& spans, std::vector<int64_t>* bytes, const std::atomic<bool>* stop = nullptr);

}  // namespace baud
