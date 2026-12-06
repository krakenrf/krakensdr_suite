#include "digital/dig_secrets.hpp"

#include <atomic>
#include <mutex>

#include "../../plugins/sdk/kraken_plugin.hpp"   // kp::wire::secret_label_ok

namespace dig::secrets {

namespace {
std::mutex mu;
Store store;
std::atomic<uint64_t> gen{1};
}  // namespace

void replace(Store s) {
    std::lock_guard<std::mutex> lk(mu);
    store.swap(s);
    gen++;
}

Store copy() {
    std::lock_guard<std::mutex> lk(mu);
    return store;
}

std::vector<Entry> list(const std::string& plugin, const std::string& key) {
    std::lock_guard<std::mutex> lk(mu);
    const auto it = store.find(plugin + "." + key);
    return it == store.end() ? std::vector<Entry>{} : it->second;
}

std::map<std::string, std::vector<std::pair<std::string, bool>>> labels() {
    std::map<std::string, std::vector<std::pair<std::string, bool>>> o;
    std::lock_guard<std::mutex> lk(mu);
    for (const auto& [k, list] : store)
        for (const auto& e : list) o[k].push_back({e.label, e.keep});
    return o;
}

bool has(const std::string& option) {
    std::lock_guard<std::mutex> lk(mu);
    const auto it = store.find(option);
    return it != store.end() && !it->second.empty();
}

Scope parse_scope(const char* p, size_t len) {
    Scope sc;
    if (len == 0) return sc;
    if (len > SCOPE_MAX_BYTES) {
        sc.whole = false;
        return sc;
    }
    const std::string s(p, len);
    size_t a = 0;
    while (a <= s.size()) {
        size_t b = s.find('\n', a);
        if (b == std::string::npos) b = s.size();
        std::string l = s.substr(a, b - a);
        if (sc.labels.size() >= SCOPE_MAX_LABELS || !kp::wire::secret_label_ok(l)) {
            sc.whole = false;
            break;
        }
        sc.labels.push_back(std::move(l));
        a = b + 1;
    }
    return sc;
}

bool kept(const std::string& plugin, const Scope& scope) {
    if (!scope.open()) return true;
    if (!scope.whole || scope.labels.empty()) return false;
    std::lock_guard<std::mutex> lk(mu);
    const std::string pre = plugin + ".";
    for (const auto& l : scope.labels) {
        bool found = false, keep = true;
        for (auto it = store.lower_bound(pre); it != store.end() && it->first.compare(0, pre.size(), pre) == 0; ++it)
            for (const auto& e : it->second)
                if (e.label == l) {
                    found = true;
                    keep = keep && e.keep;
                }
        if (!found || !keep) return false;
    }
    return true;
}

uint64_t generation() { return gen.load(); }

}  // namespace dig::secrets
