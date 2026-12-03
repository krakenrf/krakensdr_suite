#pragma once
// ⬇ Update from the web page (docs/dev/update.md): Setup Settings -> Update.
//
//   UPDATE:check          fetch the branch's upstream (git fetch, nothing
//                         else changes) and tell every page what is new
//   UPDATE:apply:<hash>   fast-forward the checkout to <hash> - the commit the
//                         last check showed (git merge --ff-only; never a
//                         merge commit, never a discarded change)
//
// The new code is compiled by run.sh's automatic build the next time the
// software starts: at the next boot (the boot service runs run.sh), or at
// once with the page's Restart software when run.sh's supervisor says it
// builds first (KRAKEN_RESTART_BUILDS=1). Every page is told
// ({"update":{...}}, also in the hello a page gets on connecting). Only a
// page's own WebSocket may send these - the settings replay, the AI
// assistant, the web mapper and the scanners are refused - and nothing is
// persisted.
//
// Environment: KRAKEN_NO_UPDATE=1 (no updates from the page),
// KRAKEN_RESTART_BUILDS=1 (set by run.sh's supervisor: a restart builds a
// changed tree first).
#include <string>
#include <string_view>

namespace updater {

// main(), once: reads the environment, then finds the checkout (branch,
// upstream, the commit it runs) on a worker thread; pages are told when done
void init();

// {"update":{...}} - a connecting page's copy
std::string state_message();

bool is_command(std::string_view m);   // "UPDATE:..."

// uWS loop thread. from_page = it came in on a browser's WebSocket (and not
// from the settings replay, the assistant, ...). "" = started, else why not.
std::string handle_command(std::string_view m, bool from_page);

}  // namespace updater
