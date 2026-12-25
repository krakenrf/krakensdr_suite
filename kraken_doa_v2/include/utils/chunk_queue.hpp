#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <deque>
#include <memory>
#include <vector>

// Bytes waiting to be written, in chunks of one size: what is written leaves
// chunk by chunk, so the memory is what still waits (one std::string held the
// written part too and doubled its capacity: ~280 MB for 67 MB on a Pi that
// couldn't keep up), and nothing is ever moved. A few chunks are kept for the
// next bytes - fresh ones cost page faults. Tested by tools/chunk_queue_test.cpp.
class ChunkQueue {
public:
    static constexpr size_t CHUNK = 256 * 1024;
    static constexpr size_t MAX_SPARE = 8;

    bool empty() const { return size_ == 0; }
    size_t size() const { return size_; }
    size_t held() const { return (chunks_.size() + spare_.size()) * CHUNK; }   // memory

    void append(const void* data, size_t n) {
        const char* p = static_cast<const char*>(data);
        while (n) {
            if (chunks_.empty() || end_ == CHUNK) {
                if (spare_.empty()) {
                    chunks_.push_back(std::unique_ptr<char[]>(new char[CHUNK]));   // (not zeroed)
                } else {
                    chunks_.push_back(std::move(spare_.back()));
                    spare_.pop_back();
                }
                end_ = 0;
            }
            const size_t k = std::min(n, CHUNK - end_);
            std::memcpy(chunks_.back().get() + end_, p, k);
            end_ += k;
            size_ += k;
            p += k;
            n -= k;
        }
    }

    // the oldest bytes, as many as lie together (empty(): 0)
    const char* front() const { return chunks_.empty() ? nullptr : chunks_.front().get() + begin_; }
    size_t front_size() const {
        if (chunks_.empty()) return 0;
        return (chunks_.size() == 1 ? end_ : CHUNK) - begin_;
    }

    // n <= front_size() of them are done
    void pop(size_t n) {
        begin_ += n;
        size_ -= n;
        if (chunks_.empty() || begin_ < (chunks_.size() == 1 ? end_ : CHUNK)) return;
        if (spare_.size() < MAX_SPARE) spare_.push_back(std::move(chunks_.front()));
        chunks_.pop_front();
        begin_ = 0;
    }

    void clear() {   // the memory too
        chunks_.clear();
        spare_.clear();
        begin_ = end_ = size_ = 0;
    }

private:
    std::deque<std::unique_ptr<char[]>> chunks_;
    std::vector<std::unique_ptr<char[]>> spare_;
    size_t begin_ = 0;   // in the first chunk: done up to here
    size_t end_ = 0;     // in the last chunk: filled up to here
    size_t size_ = 0;
};
