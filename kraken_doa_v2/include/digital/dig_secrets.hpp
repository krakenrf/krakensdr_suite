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
// output in a scope of these labels may be kept: every label is an entry of
// one of the plugin's secret options with Keep on (an unknown label: no)
bool kept(const std::string& plugin, const std::vector<std::string>& labels);
// moves on with every change (starts at 1)
uint64_t generation();

}  // namespace dig::secrets
