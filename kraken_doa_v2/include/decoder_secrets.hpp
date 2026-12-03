#pragma once
// The decoder plugins' secret options (kp::Option::secret - the lora plugin's
// Meshtastic private-channel keys): the receiver-wide store, the page's
// commands and what the pages are told. docs/dev/decoder-secrets.md
//
// Store: decoder_secrets.json in the cwd, owner-only (0600; Windows: a DACL
// of this user, SYSTEM and the Administrators), written atomically -
// "<plugin>.<key>" -> [{label, value, keep}]. Never in doa_settings.json, a
// VFO's options, a recording or anything a browser or the AI assistant gets:
// the pages are told the labels and Keep only.
//
// Commands - from a page's own WebSocket only (as POWER: / ANT_BIAS:): never
// the settings replay, a scanner, the web mapper, the AI assistant or a test
// transmission's commands; refused while a playback runs. Never echoed,
// saved with the settings or printed beyond "DIGITAL_SECRET:<plugin>.<key>:<op>":
//   DIGITAL_SECRET:<plugin>.<key>:set:<label>:<value>   add, or replace that label's value (Keep stays; off for a new one)
//   DIGITAL_SECRET:<plugin>.<key>:del:<label>
//   DIGITAL_SECRET:<plugin>.<key>:keep:<label>:0|1
// label and value percent-encoded (%XX, any byte).
// To the pages (on a change, and to a connecting page):
//   {"decoder_secrets":{"lora.keys":[{"label":"Ops","keep":false}],...},
//    "decoder_secrets_test":true (a debug playback's test keys in use)}
// and after a refused command {"decoder_secrets_notice":"<why>"}.
#include <string>
#include <string_view>

#include "digital/dig_secrets.hpp"

namespace decsecret {

constexpr const char* FILE_NAME = "decoder_secrets.json";

// startup (before the decoders run): the store from decoder_secrets.json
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
