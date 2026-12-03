#pragma once

// Send IQ to KrakenRF (docs/dev/send-iq.md): the IQ of the antennas chosen
// goes to KrakenRF's write-only submission service (config.hpp SUBMIT_URL) -
// for a decoder people ask for, or to train Signal ID. Either a new recording
// of SUBMIT_MIN_S..SUBMIT_MAX_S seconds of those antennas
// (rec::start_iq_antennas, no station position), sent when it is complete, or
// some antennas of a saved IQ recording. What is sent is a SigMF archive of
// those antennas (one: <base>/, .sigmf-meta, .sigmf-data; several: a
// collection written here + each antenna's files) built on the fly from the
// files (no copy on the disk), its metadata without the station's position,
// heading, track or ID.
//
// Commands (from a page's own socket only - never the settings replay, the
// AI assistant, a scanner - never persisted, refused during a playback):
//   SUBMIT_RECORD:{"seconds":30,"ants":[0,4],"band":"full"|"vfo","vfo":-1|id,<form>}
//     ("ant":2 still taken; no "band" = the full band; vfo -1 = the VFO listened to)
//   SUBMIT_FILE:{"name":"<recording>","ants":[2],<form>}
//     <form> = "purpose":"decoder"|"sigid","description":"...","contact":"",
//              "tags":[...],"consent":true,"terms":SUBMIT_TERMS_VERSION
//   SUBMIT_CANCEL     stop the recording / the upload
//   SUBMIT_CLEAR      forget a finished one (the page's x)
// State to every page: {"submit":{phase idle|recording|uploading|done|
//   failed|cancelled, step, kind record|file, name, ants, ant, band, vfo, seconds, elapsed_s,
//   sent, total, bps, id, status received|suspect|rejected, reason, error,
//   notice, notice_seq, terms, min_s, max_s}}

#include <string>
#include <string_view>
#include <vector>

namespace submit {

bool is_command(std::string_view m);   // SUBMIT_...
// "" = done, else why not (also told to every page as the state's notice)
std::string handle_command(std::string_view m, bool from_page);
std::string state_message();           // {"submit":{...}} (a connecting page's copy)
// the 1 Hz timer (uWS loop): moves a finished recording on to its upload;
// the state when it changed, every second while something runs
std::vector<std::string> tick_messages();
void shutdown();                       // cancels and waits for the upload thread

}  // namespace submit
