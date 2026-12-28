#pragma once

// Timeline spectrum: the main display's spectrum recorded for the Timeline (docs/dev/timeline-spectrum.md - sections
// 1 - 6 are the contract with the page, section 7 this receiver's design).
//
// A LINE is, per point, the largest value of the 50 ms spectrum ticks since the line before (TSPEC_POINTS points over
// the band, 0 - 120 dB as u8), with the enabled VFOs and which of their squelches were open. Two keepers, both off by
// default: the store (timeline_spectrum.sqlite in the working directory, gitignored; BRG_SPEC_RATE lines a second) and
// the memory (the last 30 minutes, every tick a line). Lines are grouped in chunks (KSC1: one tuning, zlib).
//
// Threads: tap() on the uWS loop thread (the 50 ms timer) pools and hands lines over a bounded queue - nothing else
// there, and nothing at all while both keepers are off; "tspec-store" compresses, writes, trims and deletes;
// "tspec-read" answers GET /bearing_spectrum. span() / span_bytes() / disk_items() are for other modules' own threads.

#include "bearing_audio.hpp"   // baud::SpanJob: one delete job's shape for both stores

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

struct SpectrumSnapshot;

namespace tspec {

constexpr double DEFAULT_MB = 500, MIN_MB = 20, MAX_MB = 100000;
constexpr int64_t PROTECT_MS = 60000;                 // the newest lines the size limit never deletes
constexpr int64_t CHUNK_MS = 60000;                   // a stored chunk spans at most this ...
constexpr int CHUNK_ROWS = 300;                       // ... and holds at most this many lines
constexpr int64_t RAM_CHUNK_MS = 10000;               // a memory chunk spans at most this
constexpr int64_t RAM_KEEP_MS = 30LL * 60 * 1000;     // the memory: the last 30 minutes
constexpr int64_t FETCH_MAX_MS = 6LL * 3600 * 1000;   // one question of the route at most
constexpr int64_t FILE_MS = 3600LL * 1000;            // one .ksp file of a zip spans at most this
constexpr int MAX_VFOS = 32;
constexpr int DEFAULT_RATE = 5;   // lines a second (settings_store.cpp: the same; also for a bad saved value)
bool rate_ok(int n);                                  // 1, 2, 5, 10 or 20

// startup (main.cpp): the persisted settings first, then start(); stop() at shutdown writes what is pending
void start();
void stop();
void set_enabled(bool on);
bool enabled();
bool set_max_mb(double mb);    // false: outside MIN_MB .. MAX_MB (nothing changed)
bool set_rate(int lines_s);    // false: not one of the rates (nothing changed)
void set_ram(bool on);         // off: what the memory holds is let go
bool delete_all();             // BRG_SPEC_DELETE, BRG_HIST_DELETE:-1: every line, stored and in memory (false: a playback runs)
// (By time) the bearings' rule in force, as baud::set_time_rule: no size limit, the lines before cut_ms go; tight: the
// disk under its margin, the free pages go back to it
// disk is short. keep_h: never more than so many hours of spectrum either (it is recorded without the bearings too)
void set_time_rule(bool by_time, int64_t cut_ms, bool tight = false, int64_t keep_h = 0);
// the settings replay is done: recording may begin; after a playback also the end of its sandbox (nothing recorded,
// written or deleted from the playback's start until this call)
void settings_restored();

// the 50 ms spectrum timer, every tick (uWS loop thread): snap null = no spectrum of the main display this tick
void tap(const SpectrumSnapshot* snap);

std::string status_json();     // brg_hist's "spectrum" member
bool status_changed();         // a switch, a limit, a deletion, recording begun / ended since the last status_json()

// --- GET /bearing_spectrum ---------------------------------------------------------------------------------------
enum class Src { AUTO, DISK, RAM };
struct Fetch {
    int64_t t0 = 0, t1 = 0;
    Src src = Src::AUTO;
};
bool parse_fetch(const std::string& t0, const std::string& t1, const std::string& src, Fetch* f, std::string* err);
// built on the reader thread: done(200, KSP1 bytes) or done(code, message). false: too many waiting (503)
bool fetch(const Fetch& f, std::function<void(int code, std::string body)> done);

// --- recordings (bearing_recs.cpp), on its threads ---------------------------------------------------------------
// the lines of [a_ms, b_ms) as KSP1 files of at most FILE_MS each, one after the other: the stored chunks, the
// memory's where the store has none; a chunk across an end is cut to it
struct File {
    int64_t t0 = 0, t1 = 0, rows = 0, chunks = 0;
    std::string data;                                 // the KSP1 file ("" = no lines in the hour)
};
// the file of the lines at or after *pos (moved past it) in [.., b_ms). false: the store could not be read (*err);
// true with f->rows 0: nothing left
bool next_file(int64_t* pos, int64_t b_ms, File* f, std::string* err, const std::atomic<bool>* cancel = nullptr);
std::string file_name(int64_t t0_ms);                 // "spectrum/spectrum_<YYYYMMDDTHHMMSS>Z.ksp"
// about how many bytes the lines of each span [a, b) (ms) take, stored or (where not) in memory. false: not readable
bool span_bytes(const std::vector<std::pair<int64_t, int64_t>>& spans, std::vector<int64_t>* bytes, const std::atomic<bool>* stop = nullptr);
int64_t oldest_s();                                   // (s) stored or in memory, as the status says it - cheap: the uWS loop asks
int64_t deletions();                                  // how many times everything was deleted since the start
int64_t oldest_ms();                                  // the oldest line held, stored or in memory (0: none)
int64_t first_ms_from(int64_t floor_ms);              // ... at or after floor_ms
int64_t final_ms();                                   // everything up to this wall ms can be asked for
// a recording deleted: the lines of [a_ms, b_ms), stored and in memory (baud::delete_span's contract)
bool delete_span(int64_t a_ms, int64_t b_ms, std::shared_ptr<baud::SpanJob> job);
bool store_writable(std::string* why);
// the disk's shortfall (By time): the store's bytes per minute, oldest first, and its free pages (baud::disk_items)
// the store's used bytes, as the status says them (any thread; the total limit counts them)
int64_t stored_bytes();
bool disk_items(std::vector<std::pair<int64_t, int64_t>>* per_min, int64_t* spare);

}  // namespace tspec
