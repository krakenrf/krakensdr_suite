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

#include <cstdint>
#include <functional>
#include <memory>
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

}  // namespace roads
