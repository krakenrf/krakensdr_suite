#pragma once

// Offline maps (docs/dev/offline-maps.md): saved map areas and MBTiles files
// kept in offline_maps/ (cwd-relative). The page fetches tiles from the map
// source and posts them here; this module only stores and serves them.
//
// Threads: nothing here calls SQLite on the caller's thread. One writer
// thread owns every managed file's write connection (commands, stored tiles,
// deletions, the folder scan, uploads moved into place); a small reader pool
// answers tile GETs and `missing` scans from read-only connections (WAL: a
// reader never waits for the writer). Answers come back through the Done
// callback on a worker thread - the HTTP routes post them to the uWS loop.
//
// Commands (control_handler.cpp; OFFMAP_* from a page's own socket only, never
// persisted or replayed, allowed during a playback):
//   OFFMAP_ADD:{...}  OFFMAP_DEL:{...}  OFFMAP_RENAME:{...}  GET_OFFMAP
// State to every page: {"offline_maps":{seq, sets[...], free_bytes,
//   max_area_tiles, max_tile_bytes[, ack]}} (section 3 of the doc).

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace offmap {

void start();   // the folder, the store threads, the first scan (main(), before the web server)
void stop();    // answers what is queued, closes every file cleanly (no -wal left)

bool is_command(std::string_view m);   // OFFMAP_ADD: / OFFMAP_DEL: / OFFMAP_RENAME: / GET_OFFMAP
// "" = taken (the answer is the state broadcast with its ack), else the refusal
std::string handle_command(std::string_view m, bool from_page);
std::string state_message();           // the last state, no ack (a connecting page's copy); "" before start()

// --- HTTP (websocket_server.cpp) ---------------------------------------------
struct Reply {
    Reply() = default;
    Reply(int c, std::string b, std::string type = "", bool cache = false, std::string enc = "", std::string tag = "")
        : code(c), body(std::move(b)), content_type(std::move(type)), cacheable(cache), content_encoding(std::move(enc)),
          etag(std::move(tag)) {}
    int code = 500;
    std::string body;
    std::string content_type;          // "" = text/plain; charset=utf-8
    bool cacheable = false;            // a tile: Cache-Control: private, max-age=300
    std::string content_encoding;      // "gzip": a vector tile stored gzip'd (its bytes start 1f 8b)
    std::string etag;                  // /vendor/ files
    std::string path;                  // (theirs too: the file)
};
using Done = std::function<void(Reply)>;   // called once, on any thread
const char* status_line(int code);         // 200 -> "200 OK", ...

// Path checks, done before anything touches the file system (pure; tested).
bool valid_set_id(std::string_view s);     // [a-z0-9][a-z0-9._-]{0,47}
// "<set>/<z>/<x>/<y>" (the part after /maptiles/): plain digits, in range
bool parse_tile_path(std::string_view rest, std::string* set, int* z, uint32_t* x, uint32_t* y);
bool parse_uint(std::string_view s, uint64_t max, uint64_t* out);   // plain decimal digits, <= max
bool valid_who(std::string_view s);        // 1-32 of [A-Za-z0-9]

void get_tile(const std::string& set, int z, uint32_t x, uint32_t y, Done done);
// body = the tile's bytes (none: the no-tile mark, empty body)
void post_tile(const std::string& set, int z, uint32_t x, uint32_t y, int64_t area, bool none,
               std::string body, Done done);
void get_missing(const std::string& set, int64_t area, int max, const std::string& who, Done done);
// GET /maptiles_missing/<set>?...&z=&bx=&by=: one 256 x 256 block of level z as bits
void get_missing_block(const std::string& set, int64_t area, const std::string& who, int z, uint32_t bx, uint32_t by,
                       Done done);
// GET /maptiles_area/<set>?area=<id>: the area's cells (or its rectangle)
void get_area(const std::string& set, int64_t area, Done done);
// POST /maptiles_batch/<set>?area=&who=: records z(1) x(4) y(4) len(4) bytes...,
// stored in one transaction or not at all. batch_begin() takes one of the few
// slots for bodies in flight (false: 503); post_batch() / batch_abort() give it back.
bool batch_begin();
void batch_abort();
void post_batch(const std::string& set, int64_t area, const std::string& who, std::string body, Done done);

// GET /vendor/<path>: a file of web_vendor/ (path checked before the disk is
// touched; a regular file inside the folder only). url = the request's path
// (no query), inm = If-None-Match. 200 / 304 / 404 (runs on the caller's
// thread: a few stat calls and one read of at most 8 MiB, like the page)
Reply vendor_get(std::string_view url, std::string_view inm);
bool vendor_path_ok(std::string_view rest);   // the path check alone (pure)

// POST /maptiles_upload/<name>.mbtiles: the body streamed to a temporary file
// by a thread of its own, checked, moved into place
struct Upload;
Upload* upload_begin(std::string_view name, bool has_length, uint64_t length, Reply* refusal);
bool upload_data(Upload* u, std::string_view chunk, bool* pause);   // false: past the length
void upload_on_drain(Upload* u, std::function<void()> f);
void upload_finish(Upload* u, Done done);   // owns u from here
void upload_abort(Upload* u);               // owns u from here

}  // namespace offmap
