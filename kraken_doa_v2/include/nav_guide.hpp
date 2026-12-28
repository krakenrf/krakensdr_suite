#pragma once

// Guidance (docs/dev/navigation.md section 9, rules G1 - G23; the design as
// built: docs/dev/nav-router.md): the one navigation of the receiver, shared
// by every page. A tick thread follows the station's position along the route
// (every NAV_TICK_MS), a route worker runs the router (nav_router.hpp) so a
// tick never waits for a search; both send {"nav"} / {"nav_route"} with
// WebSocketServer::broadcast_json_message.
//
// Nothing of a destination, a route or a position is written anywhere: not to
// the settings, not to a log line, not to a file (decision 8, rules G17, G19).
//
// Threads and locks: the engine's state has one mutex, the open road files
// another (taken under the first, never the other way round); nav holds
// neither while it calls out (the station's position, rdfmap::estimate(), the
// region source, a broadcast).

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace nav {

struct Region {
    std::string id;
    std::string path;
    uint64_t generation = 0;   // changes when the file does
};
// Who lists the ready regions (called from nav's threads, often, never with a
// lock of nav held); set before start(). Not set: nav lists roads/*.kroads itself
// (the file name without .kroads = id, generation = size + mtime).
void set_region_source(std::function<std::vector<Region>()> f);
// Called before a ready region's file is deleted or replaced (rule S15 / G18):
// returns when nav holds no mapping of that region any more (a search reading
// it is cancelled first: within ~50 ms), or after 3 s all the same - a search
// still reading then keeps its own hold, and the mapping closes when it ends.
// Never waits for the region source.
void release_region(const std::string& id);
// The store's replace after release_region() failed: the old file is still
// there and stays in use (rule G18's last sentence).
void restore_region(const std::string& id);

void start();   // main(), after roads::start()
void stop();    // ends a search and the threads (within 3 s); nothing is kept

// NAV_GO: / NAV_STOP: (page-only) and GET_NAV (from anyone): "" = taken (the
// answer is a {"nav"} with ack), else the refusal (also told in the ack)
bool is_command(std::string_view m);
std::string handle_command(std::string_view m, bool from_page);
// the connect sync (rule G7): {"nav"} (no ack), then {"nav_route"} when there is a route
std::vector<std::string> sync_messages();

}  // namespace nav
