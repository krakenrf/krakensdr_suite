#pragma once

// The road store (docs/dev/navigation.md section 5, rules S1 - S18; design
// notes in docs/dev/nav-road-store.md): the roads/ folder (cwd-relative), the
// uploads of OpenStreetMap extracts, the queue, the importer run as a child
// process (`<this exe> --roads-import ...`, rule I1), the state broadcast
// {"roads":{...}} and the regions that are ready for the router.
//
// Threads: one store thread owns the folder, the model's changes that touch the
// disk, the importer (spawned, read, stopped through kproc) and every broadcast;
// an upload has a thread of its own that writes its body. Nothing here touches
// the file system on the caller's thread: the HTTP route and the commands only
// hand over (the uWS loop thread checks an upload's first bytes in memory).
//
// Commands (control_handler.cpp): ROADS_DEL:{"req":..,"id":..} from a page's own
// socket only (never the replay, the assistant, scanners; never persisted;
// allowed during a playback); GET_ROADS from anyone.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace roads {

void start();   // the folder, its leftovers removed, the first look, the store thread (main(), beside offmap::start())
void stop();    // the upload cut, a running importer told to stop, killed after 3 s; the extract stays (rule S14)

bool is_command(std::string_view m);   // ROADS_DEL: / GET_ROADS
// "" = taken (answered by the state broadcast with its ack), else the refusal
std::string handle_command(std::string_view m, bool from_page);
std::string state_message();           // the last state without ack (a connecting page's copy); "" before start()

// --- for the router (rule S15) ----------------------------------------------------
struct ReadyRegion {
    std::string id;
    std::string path;          // "roads/<id>.kroads" (cwd-relative)
    uint64_t generation = 0;   // changes whenever the file does
};
std::vector<ReadyRegion> ready();
// Called on the store thread with a region's id before its ready file is deleted
// or replaced; the store waits for it to return (the router closes its mapping
// there: Windows can't delete or replace a mapped file). Never called with a lock
// of the store held. Set it once, before start() or at any time after.
void set_release_hook(std::function<void(const std::string& id)> fn);

// --- HTTP: POST /roads_upload/<name> (websocket_server.cpp) ------------------------
struct Reply {
    int code = 500;
    std::string body;   // plain text: the id (200) or a sentence for the user
    bool close = false; // the connection closed with it (an upload a new try replaced: rule S34)
};
using Done = std::function<void(Reply)>;   // called once, on any thread

// The id of rule S2 for a file name ("" = refused); valid_id: a name the store
// keeps files under. Pure (tested).
std::string id_from_name(std::string_view name);
bool valid_id(std::string_view id);
// The first bytes of an OSM extract (rule S4): a 4-byte big-endian length under
// 64 KiB, then a BlobHeader whose type is "OSMHeader". 1 = yes, 0 = not yet known
// (more bytes needed), -1 = no. Pure (tested).
int sniff_extract(std::string_view head);

struct Upload;
using UploadP = std::shared_ptr<Upload>;
// The checks of rule S4 that need no body (400 name, 411, 503, 409, 507). null +
// *refusal, or the upload: `done` then gets its one answer (200 + the id, 415 at
// its first bytes, 409 cut by ROADS_DEL, 400 more than announced, 500 the disk).
UploadP upload_begin(std::string_view name, bool has_length, uint64_t length, Done done, Reply* refusal);
// A chunk of the body (the uWS loop thread: copied into a queue). false = the
// upload is over (its answer is on the way through done): send no more. *pause:
// the disk is behind - pause the socket until the drain callback.
bool upload_data(const UploadP& u, std::string_view chunk, bool* pause);
void upload_on_drain(const UploadP& u, std::function<void()> f);   // called once on any thread
void upload_finish(const UploadP& u);   // the whole body is there
void upload_abort(const UploadP& u);    // the client went away (rule S5): nothing answered

// --- for roads_fetch.cpp: a download is an upload from the extract server (rules S21 - S28) ------
struct Download {
    std::string id;     // the region's id (rule S21)
    std::string name;   // the catalogue's name ("New Zealand")
    std::string src;    // the catalogue id ("new-zealand", "us/georgia")
    std::string url;    // the extract's address (checked: rule S20)
    std::atomic<int64_t> total{0}, got{0};   // the server's length; bytes held in <id>.upload
    std::atomic<bool> cancel{false};          // ROADS_DEL, the receiver's stop
    int64_t t0_ms = 0;
    // rule S38: a Cancel that gave up waiting for the thread sets `abandoned` (under fmu); the thread and
    // download_end touch <id>.upload / .osm.pbf / .name.next only under fmu and while it is false
    std::mutex fmu;
    std::atomic<bool> abandoned{false};
};
using DownloadP = std::shared_ptr<Download>;
// The free space rule S6 asks for an extract of `length` bytes of region `id` (*need), and
// whether it may come: "" = yes, else the sentence (the room, the region count)
std::string room_for(const std::string& id, int64_t length, int64_t* need);
// The row `downloading` (rule S23; from the ack on, before any request: rule S35 - total 0 until the
// server's first answer): "" = taken (the download is the one running; its ack published), else the
// refusal (its ack published when req is usable). Takes the store's lock only (any thread)
std::string download_begin(const std::string& req, const DownloadP& d);
// The server's length (a changed file): the row's bytes
void download_total(const DownloadP& d, int64_t total);
// Its end (the download's thread): ok = <id>.upload holds the whole extract and passed rule S4's
// test - from here the upload's path; else the sentence (failed; "" = cancelled: nothing said)
void download_end(const DownloadP& d, bool ok, const std::string& why);
// The part file of a download of `id` (roads/<id>.upload)
std::string download_path(const std::string& id);
// An ack in the roads broadcast for a command of the fetch side (posted to the store thread)
void post_ack(const std::string& req, bool ok, const std::string& error);
// Control characters, direction controls and invalid UTF-8 removed, trimmed, at most max chars
std::string clean_text_of(std::string_view s, size_t max_chars);

}  // namespace roads
