#pragma once
// The decoder plugins' secret options (kp::Option::secret - the lora plugin's
// Meshtastic private-channel keys): the receiver-wide store, the page's
// commands and what the pages are told. docs/dev/decoder-secrets.md
//
// Store: secrets/decoder_secrets.json (cwd-relative), the folder created
// owner-only (0700) at startup before any plugin runs - the AI sandbox masks
// the FOLDER, so a file created or replaced later stays hidden from an
// untrusted plugin. The file owner-only (0600; Windows: a DACL of this user,
// SYSTEM and the Administrators), written atomically through a temp file in
// the same folder - "<plugin>.<key>" -> [{label, value, keep}]. A store that
// exists but can't be used (unreadable, a symlink, not a regular file of
// this user) blocks every change and the pages are told; a corrupt one is
// moved aside (decoder_secrets.json.corrupt-<UTC time>, owner-only). Never in doa_settings.json, a
// VFO's options, a recording or anything a browser or the AI assistant gets:
// the pages are told the labels and Keep only.
//
// Commands - from a page's own WebSocket only (as POWER: / ANT_BIAS:): never
// the settings replay, a scanner, the web mapper, the AI assistant or a test
// transmission's commands; refused while a playback runs. Never echoed,
// saved with the settings or printed beyond "DIGITAL_SECRET:<plugin>.<key>:<op>"
// (each part only once validated, else "<malformed>"):
//   DIGITAL_SECRET:<plugin>.<key>:set:<label>:<value>   add, or replace that label's value (Keep stays; off for a new one)
//   DIGITAL_SECRET:<plugin>.<key>:del:<label>
//   DIGITAL_SECRET:<plugin>.<key>:keep:<label>:0|1
// set and keep:1 for an installed plugin's secret option; del and keep:0 for
// anything stored (a plugin since removed, an option renamed).
// label and value percent-encoded (%XX, any byte).
// To the pages (on a change, and to a connecting page):
//   {"decoder_secrets":{"lora.keys":[{"label":"Ops","keep":false}],...},
//    "decoder_secrets_test":true (a debug playback's test keys in use),
//    "decoder_secrets_unusable":"<why>" (the store can't be used: no change)}
// and after a refused command {"decoder_secrets_notice":"<why>"}.
#include <string>
#include <string_view>

#include "digital/dig_secrets.hpp"

namespace decsecret {

constexpr const char* DIR_NAME = "secrets";
constexpr const char* FILE_NAME = "secrets/decoder_secrets.json";

// startup (before the decoders run): the store from secrets/decoder_secrets.json
void load();

bool is_command(std::string_view m);   // "DIGITAL_SECRET:..."
// uWS loop thread. from_page = a browser's own WebSocket (and not the
// settings replay). "" = done, else why not (the pages are told too)
std::string handle_command(std::string_view m, bool from_page);

// m is DIGITAL_SECRET:..., or DIGITAL_OPT:<vfo>:<plugin>.<key>:... for a
// secret option: such a command's text is never printed past log_form()
bool touches_secret(std::string_view m);
// what may be printed of a command that touches a secret ("DIGITAL_SECRET:lora.keys:set")
std::string log_form(std::string_view m);
// a command the AI assistant sent, as its log prints it: log_form for a
// secret; a DIGITAL_OPT's value only for a declared, non-secret option of an
// installed plugin (else ":<withheld>")
std::string ai_log_form(std::string_view m);
// set_decoder_option's arguments as the assistant's tool log prints them: the key only
std::string log_form_args(const std::string& key);
// what the AI assistant is told when it tries
extern const char* const AI_REFUSAL;

// {"decoder_secrets":{...}} (labels and Keep only)
std::string state_message();

// Debug playback (playback.cpp): a catalogue entry's test keys replace the
// store in memory for the playback (the file untouched); playback_end puts
// the user's back. A played recording keeps the user's store
void playback_begin(dig::secrets::Store test);
void playback_end();

}  // namespace decsecret
