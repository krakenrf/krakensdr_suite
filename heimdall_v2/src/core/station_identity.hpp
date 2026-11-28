#pragma once

// Station identity: the callsign and colour swatch of this receiver, as
// kraken_doa's Station Information sets them (../docs/dev/station-identity.md,
// the wire contract). kraken_doa owns the setting and sends it on 8092
// (set_station_identity); heimdall keeps a copy - in memory and in
// heimdall_settings.conf (station_callsign / station_color) - and reports it
// in the 8092 status and its page's STATE ("station":{callsign, color}), so
// its page shows the station in the tab title, the favicon, the badge and the
// band even while kraken_doa is not running.
//
// Thread safety: the identity is guarded by its own mutex (get / set never
// call out while holding it), so any thread may read or set it. settings.cpp
// reads it inside its own lock (g_settings_mutex -> this one, never the
// other way round).
#include <cstdint>
#include <string>
#include <string_view>

namespace station {

// The callsign's limit in bytes of UTF-8, after the control characters are
// stripped (cut at a character boundary, never inside one)
constexpr size_t CALLSIGN_MAX_BYTES = 64;

// The accepted colour ids: "none" first, then the swatches in the order of
// scripts/station-identity.js (STN_SWATCHES). The ONE list in heimdall;
// scripts/check-station-identity.js compares it with the page block. Never
// rename or reuse an id (they are saved on receivers); new ones go at the end.
// STATION_SWATCH_IDS BEGIN
inline constexpr const char* const SWATCH_IDS[] = {
    "none",
    "red", "orange", "yellow", "lime", "green", "teal", "sky", "blue", "purple", "magenta",
    "hazard", "candy", "checker", "dots", "bars", "grid",
};
// STATION_SWATCH_IDS END

struct Identity {
    std::string callsign;      // "" = never set (the page shows the host name)
    std::string color{"none"};
};

// The identity now (a copy)
Identity get();
// Sets it: the callsign through sanitize_callsign, the colour through
// valid_color. true = it changed (the caller saves the settings).
bool set(std::string_view callsign, std::string_view color);
// Bumped by every change: the web server re-sends STATE when it moves
uint32_t generation();

// The callsign as stored: invalid UTF-8 replaced with U+FFFD, control
// characters (C0, DEL, C1) removed, then cut to CALLSIGN_MAX_BYTES at a
// UTF-8 character boundary
std::string sanitize_callsign(std::string_view utf8);
// id when it is in SWATCH_IDS, else "none" (a newer kraken_doa may know more)
std::string valid_color(std::string_view id);

// {"callsign":"...","color":"..."} for the 8092 status and the page's STATE
std::string json();

// A JSON string literal's content: `"`, `\` and every character below U+0020
// (and DEL, U+2028, U+2029) escaped; the text must be valid UTF-8 (both
// stored values are). No surrounding quotes.
std::string json_escape(std::string_view utf8);

// Decodes the JSON string literal at s[pos] (s[pos] == '"'): escapes
// \" \\ \/ \b \f \n \r \t \uXXXX (a surrogate pair -> one character; a lone
// surrogate -> U+FFFD), raw bytes copied (invalid UTF-8 is replaced later by
// sanitize_callsign). pos is left after the closing quote. false = not a
// complete, well-formed string (an unknown escape, a bad \u, no closing
// quote): out is then unspecified.
bool json_string_decode(std::string_view s, size_t& pos, std::string& out);

// The 8092 command {"command":"set_station_identity","callsign":"<text>",
// "color":"<id>"}, parsed as a JSON object (top-level keys only; the last of
// a repeated key wins).
enum class CommandParse {
    NOT_THIS,     // a well-formed object whose "command" is something else
    OK,           // callsign / color filled in (sanitized, a missing callsign = "")
    BAD,          // set_station_identity, but malformed: error in `error`
};
CommandParse parse_command(std::string_view json, std::string& callsign, std::string& color, std::string& error);

}  // namespace station
