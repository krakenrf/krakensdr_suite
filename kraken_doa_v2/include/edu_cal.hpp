#pragma once
// Educational mode's Calibration lab (docs/dev/educational-doa.md "The lab"):
// the page runs heimdall's manual calibration steps through kraken_doa.
//
//   EDU_CAL:<action>   mode:manual|auto  noise:1|0  check  lag  phase  full
//                      apply  clear  restart  scramble[:<max samples>]
//                      cancel  shift:<s1>,<s2>,... (samples, channels 1..)
//
// Each goes to heimdall's control port (8092) on the lab's own connection, open
// while Educational mode is on (or, that being down, on one opened for it); the
// answer goes to every page as {"edu_cal_reply":{"action","ok","message","seq"}},
// with the state heimdall is in after it (get_status sent right behind it). Taken only from a
// page's own WebSocket (as ANT_BIAS: - never the settings replay, the AI
// assistant, scanners), only in Educational mode, refused during a debug /
// recording playback (nothing reaches heimdall) and while one is in flight.
// Never persisted or replayed: heimdall owns the state.
//
// The state: heimdall's 2 Hz status (the lab's connection; the shared control
// socket, drained once a second, while that is down) - its calibration fields, copied as they are - goes to the
// pages as {"edu_cal":{...}} while Educational mode is on.
#include <cstddef>
#include <string>
#include <string_view>

namespace educal {

// Bytes from heimdall's control socket (any chunking). Thread-safe.
void ingest(const char* data, size_t n);

bool is_command(std::string_view m);   // "EDU_CAL:..."

// uWS loop thread. "" = sent, else why not (also told to every page).
std::string handle_command(std::string_view m, bool from_page);

// Educational mode was switched off: heimdall back to automatic calibration if
// the lab left it manual (manual calibration is Educational mode's alone;
// heimdall starts automatic). Not during a playback. uWS loop thread.
void leave_educational();
// Educational mode switched on or off: the lab's connection to heimdall opens / closes. Any thread.
void educational_changed();
// Shutdown: joins the connection's thread
void stop();
// {"edu_cal":{...}}: the last state (a connecting page's copy). Thread-safe.
std::string state_message();

}  // namespace educal
