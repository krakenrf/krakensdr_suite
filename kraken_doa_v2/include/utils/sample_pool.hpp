#pragma once
// Recycled sample blocks. One packet's antenna is 16384 complex floats (128 KB):
// allocated afresh for every antenna of every packet, each block was zero-filled
// and landed on memory no cache held - on a Pi that waiting cost more than the
// arithmetic. The last block returned is handed out first: it is still in cache.
//
//   Vec v = sample_pool::get(n);     // n samples of OLD content: overwrite all of them
//   sample_pool::put(std::move(v));  // when nobody reads it any more (else just let it go)
#include <complex>
#include <cstddef>
#include <mutex>
#include <vector>

namespace sample_pool {

using Vec = std::vector<std::complex<float>>;

constexpr size_t MIN_SAMPLES = 4096;   // smaller blocks: the allocator's own business
constexpr size_t MAX_KEPT = 32;        // four packets of 8 antennas (4 MB)

struct Store {
    std::mutex mu;
    std::vector<Vec> free;
};
inline Store& store() {
    static Store* s = new Store;   // (never destroyed: threads may still return blocks at exit)
    return *s;
}

inline Vec get(size_t n) {
    Vec v;
    if (n >= MIN_SAMPLES) {
        Store& s = store();
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.free.empty()) {
            v = std::move(s.free.back());
            s.free.pop_back();
        }
    }
    v.resize(n);
    return v;
}

inline void put(Vec&& v) {
    Vec mine = std::move(v);   // (one the pool doesn't keep is freed outside the lock)
    if (mine.size() < MIN_SAMPLES) return;
    Store& s = store();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.free.size() < MAX_KEPT) s.free.push_back(std::move(mine));
}

// everything kept, freed (little memory left: load_guard.cpp)
inline void clear() {
    std::vector<Vec> all;
    Store& s = store();
    std::lock_guard<std::mutex> lk(s.mu);
    all.swap(s.free);
}

}  // namespace sample_pool
