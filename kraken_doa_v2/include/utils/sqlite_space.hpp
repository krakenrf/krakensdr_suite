#pragma once

// The disk rules the Timeline's stores share (bearings, audio, spectrum): docs/dev/bearing-history.md, "The disk is
// never filled"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>

namespace sqspace {

// the disk keeps this much free: no store, archive, export or file written on goes below it (what a system on the same
// card needs to work and to update itself - the IQ recorder's least reserve, recorder.cpp reserve_for)
inline constexpr int64_t RESERVE = 512LL << 20;

// Free pages back to the file system until `keep` are left: 1 MB a transaction, a checkpoint after each - in one
// transaction the WAL would grow by all that is given back, on a full disk to its last byte. At most `ms`;
// true: more to do (the caller comes again)
inline bool give_back(sqlite3* db, int64_t keep, int64_t ms) {
    auto num = [&](const char* q) {
        int64_t v = 0;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, q, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        if (st) sqlite3_finalize(st);
        return v;
    };
    const int64_t step = std::max<int64_t>(1, (1LL << 20) / std::max<int64_t>(512, num("PRAGMA page_size")));
    const auto t0 = std::chrono::steady_clock::now();
    for (int64_t fl = num("PRAGMA freelist_count"); fl > keep;) {
        if (sqlite3_exec(db, ("PRAGMA incremental_vacuum(" + std::to_string(std::min(step, fl - keep)) + ")").c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) return false;
        const int64_t now = num("PRAGMA freelist_count");
        if (now >= fl) return false;   // (a file made without auto_vacuum keeps its size)
        fl = now;
        int log = 0, done = 0;
        const int rc = sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_PASSIVE, &log, &done);
        // (a reader or another checkpoint holds the WAL: it would only grow - later)
        if (rc != SQLITE_OK || done < log || std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(ms)) return fl > keep;
    }
    return false;
}

}  // namespace sqspace
