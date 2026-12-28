// ChunkQueue (include/utils/chunk_queue.hpp) against a plain byte string.
//   g++ -std=c++20 -O2 -fsanitize=address,undefined -Iinclude tools/chunk_queue_test.cpp -o /tmp/cq && /tmp/cq
#include "utils/chunk_queue.hpp"

#include <cstdio>
#include <random>
#include <string>

int main() {
    std::mt19937 rng(7);
    ChunkQueue q;
    std::string in;
    size_t done = 0, most = 0;
    int bad = 0;
    std::vector<char> b(700000);
    for (int i = 0; i < 6000 && !bad; i++) {
        // phases: it fills, then it drains; sizes around the chunk's
        if (rng() % 100 < (i / 500 % 2 ? 30u : 55u)) {
            size_t n = rng() % 4 == 0 ? ChunkQueue::CHUNK - 2 + rng() % 4 : rng() % (rng() % 2 ? 9 : b.size());
            for (size_t k = 0; k < n; k++) b[k] = static_cast<char>(rng());
            q.append(b.data(), n);
            in.append(b.data(), n);
        } else if (!q.empty()) {
            const size_t have = q.front_size(), n = rng() % 3 ? have : 1 + rng() % have;
            bad += have == 0 || std::memcmp(q.front(), in.data() + done, have) != 0;
            q.pop(n);
            done += n;
        }
        bad += q.size() != in.size() - done || q.empty() != (q.size() == 0) || (!q.empty() && q.front_size() == 0);
        bad += q.held() > q.size() + (ChunkQueue::MAX_SPARE + 2) * ChunkQueue::CHUNK;
        most = std::max(most, q.size());
        if (done > (32u << 20)) { in.erase(0, done); done = 0; }
        if (i % 1999 == 1998) { q.clear(); in.clear(); done = 0; bad += q.held() != 0 || q.front_size() != 0; }
    }
    std::printf("%s: the bytes in order, the memory never more than what waits + 2.5 MB (at most %zu MB waited)\n", bad ? "FAIL" : "ok", most >> 20);
    return bad || most < (8u << 20) ? 1 : 0;
}
