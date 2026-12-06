#pragma once
// The entries of the plugins' secret options (kp::Option::secret - e.g. the
// lora plugin's Meshtastic private-channel keys), in memory: what the decoder
// engine sends to the plugin processes (wire SECRETS) and asks when a plugin's
// output comes inside a private scope (wire PRIVATE: kept only when every
// label's entry has Keep on). Filled by decoder_secrets.cpp (the store file,
// the page's DIGITAL_SECRET commands, a debug playback's test keys); this part
// has no file or network code, so the offline tools that link src/digital/
// get it too. Thread-safe. docs/dev/decoder-secrets.md
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace dig::secrets {

struct Entry {
    std::string label;    // the user's name for it (may be shown)
    std::string value;    // the secret: never printed, logged or sent anywhere but to the plugin
    bool keep = false;    // the user allowed its decoded traffic to be kept (decoder log, AI, ...)
};
// "<plugin id>.<option key>" -> its entries, in the order added
using Store = std::map<std::string, std::vector<Entry>>;

void replace(Store s);   // generation() moves on
Store copy();
std::vector<Entry> list(const std::string& plugin, const std::string& key);
// the labels and Keep of every entry - no value (what the pages are told)
std::map<std::string, std::vector<std::pair<std::string, bool>>> labels();
bool has(const std::string& option);   // "<plugin>.<key>" has entries

// A plugin's private scope (wire PRIVATE: labels joined by '\n', "" = none).
// whole = the payload was taken in full: at most SCOPE_MAX_BYTES, at most
// SCOPE_MAX_LABELS labels, each a label secret_label_ok accepts. Anything
// else - cut, too many, empty, control characters, invalid UTF-8 - is an open
// scope that is never kept (fails closed)
constexpr size_t SCOPE_MAX_BYTES = 4096;
constexpr size_t SCOPE_MAX_LABELS = 32;
struct Scope {
    std::vector<std::string> labels;
    bool whole = true;
    bool open() const { return !labels.empty() || !whole; }
};
Scope parse_scope(const char* p, size_t len);
// INVARIANT: true only for a closed scope, or a whole one (the full,
// untruncated label list parsed) whose every label is an entry of one of the
// plugin's secret options with Keep on (an unknown label: no)
bool kept(const std::string& plugin, const Scope& scope);
// moves on with every change (starts at 1)
uint64_t generation();

}  // namespace dig::secrets
