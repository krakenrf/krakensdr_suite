#pragma once
// Recordings (2026-12-18, docs/dev/bearing-history.md "Recordings"): the bearing history and its audio cut into
// named recordings by marks. Every moment belongs to exactly one recording: "New recording" ends the present one
// and begins the next at the next whole second; what came before the first mark is the first recording (from the
// oldest data held). There is no stop: the Recording switch only pauses (a gap in the present recording).
// The marks live in bearing_recordings.json (cwd-relative, tied to the store's id, written durably before a
// command is acknowledged). A recording can be shown (the page), renamed, saved as one zip file (bearings.sqlite,
// audio/*.opus, manifest.json - a job like the export's) and deleted (not the present one: the store and the audio
// exactly, the archives by whole blocks).
#include "bearing_audio.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace brec {

constexpr int NAME_MAX_CHARS = 60;      // a recording's name at most (UTF-8 characters; control characters dropped)
constexpr int LIST_MAX = 500;           // the list answers the newest this many
// a recording can be deleted this long after it ended: what the stores write late of it is written by then - the
// bearings' open minutes and ID pieces (BEARING_LATE_S) and the audio (baud::LATE_MAX_MS), and a margin (round 4: was
// 150 s - less than the audio's lateness)
constexpr int64_t BEARING_LATE_S = 150;
constexpr int64_t SETTLE_S = (BEARING_LATE_S > baud::LATE_MAX_MS / 1000 ? BEARING_LATE_S : (baud::LATE_MAX_MS + 999) / 1000) + 15;
constexpr int64_t OGG_PART_MS = 6LL * 3600 * 1000;   // a saved recording's Ogg files hold at most this span each

void start();   // after bhist::start / baud::start: stale save files removed; the marks read once the store is open
void stop();    // a save running is cancelled (its temporary file removed)

// the status' member: ,"rec":{"v":1,"ver":..,"n":..,"cur":{"id":..,"name":"..","t0":ms},"dw":n,"save":{..}} - "" before
// the marks are known (an older page ignores it; the page offers recordings only when it is there). dw (W7): how many
// wait to be deleted (absent from an older program: it refuses a Delete before the recording has settled)
std::string status_member();
// {"brg_rec":{"ver":..,"cur":id,"now":ms,"recs":[...newest first, at most LIST_MAX],"more":n}} (+ "ack" when given)
std::string list_json(const std::string& ack_cmd = "", const std::string& ack_err = "", bool ack = false);
// {"brg_rec_delq":{"id":..,"ok":..,"keep_rows_s":..,"keep_mins_s":..,"arch_s":..,"saved":"<file>"}} - what a delete
// of that recording leaves in the archives (whole blocks only)
std::string delq_json(const std::string& arg);
// (round 4) the same, answered on brec's own thread (it reads the archive files across the span): reply(json) there
void delq_async(const std::string& arg, std::function<void(std::string)> reply);

// the commands (control_handler.cpp): "" done, else why not
std::string cmd_new(const std::string& name);          // BRG_REC_NEW:<name>   (empty: named by its start)
std::string cmd_name(const std::string& arg);          // BRG_REC_NAME:<id>:<name>
// BRG_REC_DELETE:<id> - (W7) taken at any time but for the present recording: one that cannot begin now (not settled,
// being saved, another delete running or waiting) is marked to be deleted (the marks file, before the answer) and the
// tick begins it once it is due, one at a time, the oldest first - with no page open, also after a restart
std::string cmd_delete(const std::string& arg);
std::string cmd_delete_cancel(const std::string& arg); // BRG_REC_DELETE_CANCEL:<id> - the mark off (refused once begun)
std::string cmd_save(const std::string& arg);          // BRG_REC_SAVE:<id>
void cmd_save_cancel();                                // BRG_REC_SAVE_CANCEL (a save's; not an export's)
// (W17, 2026-12-21) BRG_HIST_EXPORT's format zip (bhist::export_command): the span [t0, t1) ms of one track (-1: all)
// or one decimator (lane >= 0) as one zip in the save's layout - the save job for that span and filter (the same names'
// rules, tmp + fsync + fs_replace, free-space check, cancel), its progress and result in the status' export (xid: its
// id there). file: the name (a .zip, checked by the caller); "" = bearings_<t0 UTC>.zip. "" begun, else why not
std::string cmd_export(int64_t t0_ms, int64_t t1_ms, int64_t track, int lane, const std::string& file, uint64_t xid);
void cmd_export_cancel();                              // BRG_HIST_EXPORT_CANCEL (a zip export's)
bool exporting();                                      // the job running is a zip export
void all_deleted();                                    // BRG_HIST_DELETE:-1 - one present recording from now
void data_changed();                                   // a frequency's history or the audio deleted: what the
                                                       // recordings hold is figured again
void files_changed();                                  // LOG_DELETE / LOG_LIST: a saved file gone is no longer named
bool saving();                                         // a save job (or a zip export) runs (the export waits for it, and it for the export)
// the disk's free bytes as the recordings' test switches see them (KRAKEN_REC_TEST_FREE_MB, KRAKEN_REC_TEST_DISK_MB;
// unset: avail as it is) - every free-space check of the stores goes through it
int64_t test_free(int64_t avail);
// (W21, 2026-12-21) "Continue writing": a loaded file of doa_recordings/ - a DoA log (.sqlite / .db, a .csv of this
// receiver's layout) or a saved recording's / an export's zip of this version - gets the new bearing rows (a zip also the
// audio) from now on, beside the store's own recording; one at a time (bearing-history.md "Loaded data: read only or
// continue writing"). BRG_REC_APPEND:<file> - "" begun, else why not (a refusal also for a file that can only be read:
// its layout, its version; the asking page's acknowledgement carries it); BRG_REC_APPEND_STOP - its last rows (a zip:
// the last commit), then closed. coherent: the receiver is in coherent mode; recording: the store records (Rec DoA)
std::string cmd_append(const std::string& file, bool coherent, bool recording);
void cmd_append_stop();
bool append_busy(const std::string& file);             // that file is being written on (LOG_DELETE refuses it)
// the status' member: ,"append":{"v":1[,"id","state","name","kind","since","t1","rows","bytes","ver","commit_ms","commits",
// "every_s","err"]} - v: the capability (an older receiver has none: its page offers read only)
std::string append_member();
// (W24 round 2) a zip being written on: its load (epoch ms) - the audio store keeps its audio from there on against
// the size limit, By time and the disk (bearing_audio.cpp bound(), disk_items); 0 none
int64_t audio_pin_ms();

}  // namespace brec
