#include "digital/dig_secrets.hpp"

#include <atomic>
#include <mutex>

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

bool kept(const std::string& plugin, const std::vector<std::string>& labels) {
    if (labels.empty()) return true;
    std::lock_guard<std::mutex> lk(mu);
    const std::string pre = plugin + ".";
    for (const auto& l : labels) {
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
