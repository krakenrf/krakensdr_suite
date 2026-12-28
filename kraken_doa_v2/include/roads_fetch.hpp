#pragma once

// Downloading road data (docs/dev/navigation.md section 6a, rules S19 - S31;
// design notes and tests in docs/dev/nav-road-download.md): the extract
// server's region index (the catalogue), the regions whose outline holds a
// point, one HEAD for an extract's size, and the download of an extract into
// the store's upload path (roads_store.cpp takes it from there: queued,
// preparing, ready).
//
// Threads: one fetch thread asks the server for the catalogue and the sizes
// (and reads them); a download has a thread of its own. Nothing here runs on
// the uWS loop but handing over; answers to one page go through
// WebSocketServer::send_to_page.
//
// Commands (control_handler.cpp, through roads::handle_command): ROADS_CAT:,
// ROADS_ASK:, ROADS_GET: - page-only (never the replay, the assistant,
// scanners), never persisted, allowed during a playback.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace roads {
namespace fetch {

void start();   // the fetch thread (roads::start)
void stop();    // a running fetch and download cut, the threads joined (roads::stop)

bool is_command(std::string_view m);   // ROADS_CAT: / ROADS_ASK: / ROADS_GET:
// (uWS loop) "" = taken (answered later: roads_cat / roads_ask to the page,
// ROADS_GET's ack in the roads broadcast), else the refusal sentence
std::string handle_command(std::string_view m, bool from_page, uint64_t page);

// --- pure parts (tested) ------------------------------------------------------------
// A region's store id from a catalogue id (rule S21): '/' as '-', then rule
// S2's cleaning ("us/georgia" -> "us-georgia"); "" = none
std::string id_of(std::string_view catalogue_id);

}  // namespace fetch
}  // namespace roads
