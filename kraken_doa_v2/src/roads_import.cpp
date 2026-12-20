// The road-data importer: an OSM extract -> a road file. include/roads_import.hpp,
// docs/dev/navigation.md rules I1 - I16, docs/dev/nav-road-file.md (the passes,
// the memory budget, the tag rules as built).
//
// Everything that grows with the extract goes through Sorter: records are
// byte strings ordered by memcmp (keys big-endian), kept in RAM while they
// fit the budget and sorted into runs under --tmp otherwise, then merged.
// The order is total (equal records are equal bytes), so the road file is
// the same whichever way a sorter went (rule I7).

#if !defined(_WIN32) && !defined(_FILE_OFFSET_BITS)
#define _FILE_OFFSET_BITS 64
#endif

#include "roads_import.hpp"

#include "osm_pbf.hpp"
#include "roads_file.hpp"
#include "roads_preamble.hpp"
#include "utils/fs_compat.hpp"
#include "utils/platform.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <zlib.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <io.h>
#else
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {

using osmpbf::Pb;

// ---------------------------------------------------------------- failures

struct Fail {
    int code;
    std::string sentence;   // for the user (the "error" line)
    std::string detail;     // for stderr
};
[[noreturn]] void fail(int code, std::string sentence, std::string detail = std::string()) {
    throw Fail{code, std::move(sentence), std::move(detail)};
}
struct NeedSlowPath {};   // the extract said it was sorted but is not

volatile std::sig_atomic_t g_stop = 0;
void on_stop(int) { g_stop = 1; }
inline void check_stop() {
    if (g_stop) fail(5, "Stopped.");
}
// --stop-with-parent (rule I1): once the process that started this one has ended, this one stops as
// if told to (SIGTERM to itself: exit 5, its files under --tmp removed) - a receiver that crashed or
// was killed leaves no importer behind. A watch of getppid() (a parent's death re-parents the child;
// a parent-death signal would follow the thread that started it). Windows: the receiver's job object
// (KILL_ON_JOB_CLOSE) ends it.
void stop_with_parent() {
#ifndef _WIN32
    const pid_t parent = getppid();
    std::thread([parent] {
        while (getppid() == parent && parent != 1) std::this_thread::sleep_for(std::chrono::milliseconds(250));
        kill(getpid(), SIGTERM);
    }).detach();
#endif
}

[[noreturn]] void io_fail(int err, const char* what) {
    const std::string d = std::string(what) + ": " + std::strerror(err);
    if (err == ENOSPC || err == EFBIG
#ifdef EDQUOT
        || err == EDQUOT
#endif
    )
        fail(4, "Not enough disk space - free some space and try again.", d);
    fail(1, "Preparing failed: a file could not be written.", d);
}

// ---------------------------------------------------------------- bytes

inline void be16(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}
inline void be32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}
inline void be64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = static_cast<uint8_t>(v >> (56 - 8 * i));
}
inline uint32_t rbe16(const uint8_t* p) { return static_cast<uint32_t>(p[0]) << 8 | p[1]; }
inline uint32_t rbe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 |
           p[3];
}
inline uint64_t rbe64(const uint8_t* p) { return static_cast<uint64_t>(rbe32(p)) << 32 | rbe32(p + 4); }
inline void le32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
inline void le64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
inline uint32_t rle32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
           static_cast<uint32_t>(p[3]) << 24;
}
// an OSM id as a key: signed order as unsigned
inline uint64_t okey(int64_t id) { return static_cast<uint64_t>(id) ^ (1ull << 63); }
inline int32_t s32(uint32_t v) { return static_cast<int32_t>(v); }

void put_varint(std::vector<uint8_t>* out, uint64_t v) {
    while (v >= 0x80) {
        out->push_back(static_cast<uint8_t>(v | 0x80));
        v >>= 7;
    }
    out->push_back(static_cast<uint8_t>(v));
}
inline uint64_t zig(int64_t v) { return (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63); }

// Hilbert curve index of a position (order 32 on each axis)
uint64_t hilbert(int32_t lat_e7, int32_t lon_e7) {
    uint32_t x = static_cast<uint32_t>(static_cast<int64_t>(lon_e7) + 1800000000LL);
    uint32_t y = static_cast<uint32_t>(static_cast<int64_t>(lat_e7) + 900000000LL);
    uint64_t d = 0;
    for (uint32_t s = 1u << 31; s > 0; s >>= 1) {
        const uint32_t rx = (x & s) ? 1u : 0u, ry = (y & s) ? 1u : 0u;
        d += static_cast<uint64_t>(s) * s * ((3u * rx) ^ ry);
        if (ry == 0) {
            if (rx == 1) {
                x = ~x;
                y = ~y;
            }
            std::swap(x, y);
        }
    }
    return d;
}

// ---------------------------------------------------------------- files

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? static_cast<size_t>(n) : 1u, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}
#endif

std::FILE* open_file(const std::string& p, const char* mode) {
#ifdef _WIN32
    return _wfopen(widen(p).c_str(), widen(mode).c_str());
#else
    return std::fopen(p.c_str(), mode);
#endif
}
void remove_file(const std::string& p) {
#ifdef _WIN32
    _wremove(widen(p).c_str());
#else
    std::remove(p.c_str());
#endif
}
bool make_dir(const std::string& p) {
#ifdef _WIN32
    return _wmkdir(widen(p).c_str()) == 0 || errno == EEXIST;
#else
    return mkdir(p.c_str(), 0755) == 0 || errno == EEXIST;
#endif
}
bool is_dir(const std::string& p) {
#ifdef _WIN32
    const DWORD a = GetFileAttributesW(widen(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st {};
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}
uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<uint64_t>(getpid());
#endif
}
std::string dir_of(const std::string& path) {
    const size_t s = path.find_last_of("/\\");
    if (s == std::string::npos) return ".";
    if (s == 0) return path.substr(0, 1);
    return path.substr(0, s);
}

// The files the importer makes under --tmp: kroads-<pid>-<n>, removed when
// it ends whatever the end (rule I5); a kill -9 leaves only these names.
class Tmp {
public:
    std::string dir;
    int64_t bytes_now = 0, bytes_peak = 0;
    // rule I8: the files under --tmp stay under this (set from the extract's
    // size); past it the extract is not a usable one (exit 2)
    int64_t limit = INT64_MAX;
    void room(int64_t n) const {
        if (n > limit - bytes_now)
            fail(2, "Not a usable OpenStreetMap extract - get it from Geofabrik.",
                 "the work files would pass " + std::to_string(limit) + " bytes");
    }
    int make() {
        Entry e;
        e.path = dir + "/kroads-" + std::to_string(process_id()) + "-" + std::to_string(seq_++);
        e.live = true;
        entries_.push_back(e);
        return static_cast<int>(entries_.size() - 1);
    }
    const std::string& path(int id) const { return entries_[static_cast<size_t>(id)].path; }
    void grew(int id, int64_t n) {
        entries_[static_cast<size_t>(id)].bytes += n;
        bytes_now += n;
        if (bytes_now > bytes_peak) bytes_peak = bytes_now;
    }
    void remove(int id) {
        Entry& e = entries_[static_cast<size_t>(id)];
        if (!e.live) return;
        remove_file(e.path);
        bytes_now -= e.bytes;
        e.bytes = 0;
        e.live = false;
    }
    void remove_all() {
        for (size_t i = 0; i < entries_.size(); i++) remove(static_cast<int>(i));
    }

private:
    struct Entry {
        std::string path;
        int64_t bytes = 0;
        bool live = false;
    };
    std::vector<Entry> entries_;
    uint64_t seq_ = 0;
};

// Buffered writing; a failing write ends the import (exit 4 or 1).
class Writer {
public:
    Writer() = default;
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    ~Writer() {
        if (f_) std::fclose(f_);
    }
    void open(Tmp* tmp, int id, size_t buf = 256 * 1024) {
        tmp_ = tmp;
        id_ = id;
        open_path(tmp->path(id), buf);
    }
    void open_path(const std::string& path, size_t buf = 256 * 1024) {
        f_ = open_file(path, "wb");
        if (!f_) io_fail(errno, "create a file");
        std::setvbuf(f_, nullptr, _IONBF, 0);
        cap_ = buf;
        buf_.reset(new uint8_t[cap_]);
        n_ = 0;
    }
    void put(const void* p, size_t len) {
        const uint8_t* s = static_cast<const uint8_t*>(p);
        total_ += len;
        while (len) {
            if (n_ == cap_) flush();
            const size_t k = std::min(len, cap_ - n_);
            std::memcpy(buf_.get() + n_, s, k);
            n_ += k;
            s += k;
            len -= k;
        }
    }
    void u8(uint8_t v) { put(&v, 1); }
    void u32(uint32_t v) {
        uint8_t b[4];
        le32(b, v);
        put(b, 4);
    }
    void flush() {
        if (!n_) return;
        if (tmp_) tmp_->room(static_cast<int64_t>(n_));
        errno = 0;
        const size_t w = std::fwrite(buf_.get(), 1, n_, f_);
        if (w != n_) io_fail(errno ? errno : EIO, "write");
        if (tmp_) tmp_->grew(id_, static_cast<int64_t>(n_));
        n_ = 0;
    }
    // flush, optionally sync to the disk, close
    void close(bool sync = false) {
        if (!f_) return;
        flush();
        errno = 0;
        if (std::fflush(f_) != 0) io_fail(errno ? errno : EIO, "write");
        if (sync) {
#ifdef _WIN32
            if (_commit(_fileno(f_)) != 0) io_fail(errno ? errno : EIO, "sync");
#else
            if (fsync(fileno(f_)) != 0) io_fail(errno ? errno : EIO, "sync");
#endif
        }
        std::FILE* f = f_;
        f_ = nullptr;
        if (std::fclose(f) != 0) io_fail(errno ? errno : EIO, "close");
        buf_.reset();
    }
    uint64_t total() const { return total_; }

private:
    std::FILE* f_ = nullptr;
    Tmp* tmp_ = nullptr;
    int id_ = -1;
    std::unique_ptr<uint8_t[]> buf_;
    size_t cap_ = 0, n_ = 0;
    uint64_t total_ = 0;
};

// Buffered reading of one of our own files.
class Reader {
public:
    Reader() = default;
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ~Reader() {
        if (f_) std::fclose(f_);
    }
    void open(const std::string& path, size_t buf) {
        f_ = open_file(path, "rb");
        if (!f_) fail(1, "Preparing failed: a work file could not be read.", path);
        std::setvbuf(f_, nullptr, _IONBF, 0);
        cap_ = buf;
        buf_.reset(new uint8_t[cap_]);
        pos_ = end_ = 0;
    }
    // up to n bytes; the count read (0 at the end)
    size_t read(void* dst, size_t n) {
        uint8_t* d = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < n) {
            if (pos_ == end_ && !fill()) break;
            const size_t k = std::min(n - got, end_ - pos_);
            std::memcpy(d + got, buf_.get() + pos_, k);
            pos_ += k;
            got += k;
        }
        return got;
    }
    bool byte(uint8_t* b) {
        if (pos_ == end_ && !fill()) return false;
        *b = buf_[pos_++];
        return true;
    }

private:
    bool fill() {
        errno = 0;
        end_ = std::fread(buf_.get(), 1, cap_, f_);
        pos_ = 0;
        if (end_ == 0 && std::ferror(f_)) fail(1, "Preparing failed: a work file could not be read.", std::strerror(errno));
        return end_ > 0;
    }
    std::FILE* f_ = nullptr;
    std::unique_ptr<uint8_t[]> buf_;
    size_t cap_ = 0, pos_ = 0, end_ = 0;
};

// ---------------------------------------------------------------- memory

class Sorter;

// The budget for everything that grows with the extract. Sorters reserve
// their arena from it; RAM-held sorted results may be parked on disk when a
// later step needs the room.
class Pool {
public:
    uint64_t limit = 0, used = 0, peak = 0;
    uint64_t avail() const { return used < limit ? limit - used : 0; }
    // reserves min(want, what is free), at least `least` (a small overrun:
    // the slack above the budget covers it)
    uint64_t take(uint64_t want, uint64_t least);
    void give(uint64_t n) { used = n <= used ? used - n : 0; }
    void add_parkable(Sorter* s) { parkable_.push_back(s); }
    void drop_parkable(Sorter* s) {
        parkable_.erase(std::remove(parkable_.begin(), parkable_.end(), s), parkable_.end());
    }

private:
    std::vector<Sorter*> parkable_;
};

struct Ctx {
    Tmp tmp;
    Pool pool;
};

constexpr uint32_t MAX_REC = 64 * 1024;
constexpr uint64_t MiB = 1024 * 1024;

int cmp_rec(const uint8_t* a, uint32_t na, const uint8_t* b, uint32_t nb) {
    const int c = std::memcmp(a, b, std::min(na, nb));
    if (c) return c;
    return na < nb ? -1 : (na > nb ? 1 : 0);
}

class Sorter {
public:
    // share: the part of the budget this sorter may fill (RAM-held results of
    // earlier steps are parked on disk to make the room)
    Sorter(Ctx& c, const char* name, double share) : c_(c), name_(name) {
        const uint64_t want = static_cast<uint64_t>(static_cast<double>(c_.pool.limit) * share);
        reserved_ = c_.pool.take(std::max<uint64_t>(want, 2 * MiB), 2 * MiB);
        cap_ = std::min<uint64_t>(reserved_, 0xFFFFFFF0ull) & ~static_cast<uint64_t>(15);
    }
    Sorter(const Sorter&) = delete;
    Sorter& operator=(const Sorter&) = delete;
    ~Sorter() {
        c_.pool.drop_parkable(this);
        for (int r : runs_) c_.tmp.remove(r);
        arena_.reset();
        c_.pool.give(reserved_);
    }
    const char* name() const { return name_; }
    uint64_t count() const { return count_; }
    uint64_t runs_made() const { return runs_made_; }
    uint64_t spilled_bytes() const { return spilled_; }

    void add(const uint8_t* r, size_t n) {
        if (n > MAX_REC) fail(1, "Preparing failed: an internal record is too large.");
        if (!arena_) alloc();
        if (front_ + n + 16 * (nidx_ + 1) > cap_) spill();
        std::memcpy(arena_.get() + front_, r, n);
        Ie e;
        e.key = prefix(r, n);
        e.off = static_cast<uint32_t>(front_);
        e.len = static_cast<uint32_t>(n);
        nidx_++;
        std::memcpy(arena_.get() + cap_ - 16 * nidx_, &e, sizeof e);
        front_ += n;
        count_++;
    }
    void add(const std::vector<uint8_t>& v) { add(v.data(), v.size()); }

    void finish() {
        if (finished_) return;
        finished_ = true;
        if (nidx_) sort_ram();
        if (!runs_.empty()) {
            if (nidx_) write_run();
            free_arena();
            reduce();
        } else {
            in_ram_ = true;
            // keep what the records use; give the rest of the reservation back
            const uint64_t keep = front_ + 16 * nidx_;
            if (keep < reserved_) {
                c_.pool.give(reserved_ - keep);
                reserved_ = keep;
            }
            if (nidx_) c_.pool.add_parkable(this);
        }
    }

    // done with: its runs removed and its memory given back now, not at the
    // end of the step's scope (the relations' sorters: their disk is bounded too)
    void drop() {
        if (pins_ > 0) return;
        c_.pool.drop_parkable(this);
        for (int r : runs_) c_.tmp.remove(r);
        runs_.clear();
        free_arena();
        in_ram_ = false;
    }

    // write a RAM-held result to disk and free its memory (false if in use)
    bool park() {
        if (!in_ram_ || pins_ > 0 || nidx_ == 0) return false;
        write_run();
        free_arena();
        in_ram_ = false;
        c_.pool.drop_parkable(this);
        return true;
    }
    uint64_t reserved() const { return reserved_; }

    // The sorted records, in order (unique: equal records once).
    class Iter {
    public:
        Iter(Sorter& s, bool unique) : s_(s), unique_(unique) {
            if (!s_.finished_) s_.finish();
            s_.pins_++;
            if (!s_.in_ram_) open_runs();
        }
        Iter(const Iter&) = delete;
        Iter& operator=(const Iter&) = delete;
        ~Iter() {
            s_.pins_--;
            readers_.clear();
            s_.c_.pool.give(buf_reserved_);
        }
        bool next() {
            for (;;) {
                if (!step()) return false;
                if (!unique_ || !have_prev_ || cmp_rec(data, size, prev_.data(), static_cast<uint32_t>(prev_.size())) != 0)
                    break;
            }
            if (unique_) {
                prev_.assign(data, data + size);
                have_prev_ = true;
            }
            if ((++n_ & 0xFFFF) == 0) check_stop();
            return true;
        }
        const uint8_t* data = nullptr;
        uint32_t size = 0;
        uint64_t done() const { return n_; }

    private:
        struct Run {
            Reader rd;
            std::vector<uint8_t> rec;
            bool live = false;
        };
        bool read_rec(Run& r) {
            uint64_t len = 0;
            uint8_t b;
            int shift = 0;
            if (!r.rd.byte(&b)) {
                r.live = false;
                return false;
            }
            for (;;) {
                len |= static_cast<uint64_t>(b & 0x7f) << shift;
                if (!(b & 0x80)) break;
                shift += 7;
                if (shift > 28 || !r.rd.byte(&b)) fail(1, "Preparing failed: a work file is damaged.");
            }
            if (len > MAX_REC) fail(1, "Preparing failed: a work file is damaged.");
            r.rec.resize(static_cast<size_t>(len));
            if (len && r.rd.read(r.rec.data(), static_cast<size_t>(len)) != len)
                fail(1, "Preparing failed: a work file is damaged.");
            r.live = true;
            return true;
        }
        void open_runs() {
            const size_t k = s_.runs_.size();
            if (k == 0) return;
            const uint64_t want = std::clamp<uint64_t>(s_.c_.pool.avail() / (4 * k), 16 * 1024, 1 * MiB);
            buf_reserved_ = s_.c_.pool.take(want * k, 16 * 1024 * k);
            const size_t per = static_cast<size_t>(std::max<uint64_t>(buf_reserved_ / k, 16 * 1024));
            readers_.resize(k);
            for (size_t i = 0; i < k; i++) {
                readers_[i].reset(new Run());
                readers_[i]->rd.open(s_.c_.tmp.path(s_.runs_[i]), per);
                if (read_rec(*readers_[i])) heap_.push_back(static_cast<int>(i));
            }
            std::make_heap(heap_.begin(), heap_.end(), [this](int a, int b) { return greater(a, b); });
        }
        bool greater(int a, int b) const {
            const Run& x = *readers_[static_cast<size_t>(a)];
            const Run& y = *readers_[static_cast<size_t>(b)];
            const int c = cmp_rec(x.rec.data(), static_cast<uint32_t>(x.rec.size()), y.rec.data(),
                                  static_cast<uint32_t>(y.rec.size()));
            return c != 0 ? c > 0 : a > b;
        }
        bool step() {
            if (s_.in_ram_) {
                if (i_ >= s_.nidx_) return false;
                const Ie* e = s_.idx() + i_++;
                data = s_.arena_.get() + e->off;
                size = e->len;
                return true;
            }
            auto cmp = [this](int a, int b) { return greater(a, b); };
            if (last_ >= 0) {   // the run that gave the last record moves on
                Run& r = *readers_[static_cast<size_t>(last_)];
                if (read_rec(r)) {
                    heap_.push_back(last_);
                    std::push_heap(heap_.begin(), heap_.end(), cmp);
                }
                last_ = -1;
            }
            if (heap_.empty()) return false;
            std::pop_heap(heap_.begin(), heap_.end(), cmp);
            last_ = heap_.back();
            heap_.pop_back();
            const Run& r = *readers_[static_cast<size_t>(last_)];
            data = r.rec.data();
            size = static_cast<uint32_t>(r.rec.size());
            return true;
        }
        Sorter& s_;
        bool unique_;
        uint64_t i_ = 0, n_ = 0;
        std::vector<std::unique_ptr<Run>> readers_;
        std::vector<int> heap_;
        int last_ = -1;
        uint64_t buf_reserved_ = 0;
        std::vector<uint8_t> prev_;
        bool have_prev_ = false;
    };

private:
    struct Ie {
        uint64_t key;
        uint32_t off, len;
    };
    static uint64_t prefix(const uint8_t* r, size_t n) {
        uint64_t k = 0;
        for (size_t i = 0; i < 8; i++) k = k << 8 | (i < n ? r[i] : 0);
        return k;
    }
    Ie* idx() const { return reinterpret_cast<Ie*>(arena_.get() + cap_ - 16 * nidx_); }
    void alloc() {
        for (;;) {
            try {
                arena_.reset(new uint8_t[static_cast<size_t>(cap_)]);
                return;
            } catch (const std::bad_alloc&) {
                if (cap_ <= 2 * MiB) throw;
                cap_ = (cap_ / 2) & ~static_cast<uint64_t>(15);
            }
        }
    }
    void free_arena() {
        arena_.reset();
        front_ = 0;
        nidx_ = 0;
        c_.pool.give(reserved_);
        reserved_ = 0;
    }
    void sort_ram() {
        Ie* b = idx();
        const uint8_t* a = arena_.get();
        std::sort(b, b + nidx_, [a](const Ie& x, const Ie& y) {
            if (x.key != y.key) return x.key < y.key;
            return cmp_rec(a + x.off, x.len, a + y.off, y.len) < 0;
        });
    }
    void spill() {
        check_stop();
        if (nidx_ == 0) fail(1, "Preparing failed: not enough memory for one record.");
        sort_ram();
        write_run();
        front_ = 0;
        nidx_ = 0;
    }
    void write_run() {
        const int id = c_.tmp.make();
        Writer w;
        w.open(&c_.tmp, id, 1 * MiB);
        const Ie* b = idx();
        std::vector<uint8_t> v;
        for (uint64_t i = 0; i < nidx_; i++) {
            v.clear();
            put_varint(&v, b[i].len);
            w.put(v.data(), v.size());
            w.put(arena_.get() + b[i].off, b[i].len);
        }
        w.close();
        spilled_ += w.total();
        runs_.push_back(id);
        runs_made_++;
    }
    // merge runs until at most `fanin` are left (each merge reads them all once)
    void reduce() {
        for (;;) {
            const uint64_t fanin = std::clamp<uint64_t>(c_.pool.avail() / (256 * 1024), 4, 64);
            if (runs_.size() <= fanin) return;
            std::vector<int> group(runs_.begin(), runs_.begin() + static_cast<long>(fanin));
            std::vector<int> rest(runs_.begin() + static_cast<long>(fanin), runs_.end());
            const int id = c_.tmp.make();
            {
                Writer w;
                w.open(&c_.tmp, id, 1 * MiB);
                runs_ = group;
                in_ram_ = false;
                Iter it(*this, false);
                std::vector<uint8_t> v;
                while (it.next()) {
                    v.clear();
                    put_varint(&v, it.size);
                    w.put(v.data(), v.size());
                    w.put(it.data, it.size);
                }
                w.close();
                spilled_ += w.total();
            }
            for (int r : group) c_.tmp.remove(r);
            rest.push_back(id);
            runs_ = rest;
            runs_made_++;
        }
    }

    Ctx& c_;
    const char* name_;
    uint64_t reserved_ = 0, cap_ = 0;
    std::unique_ptr<uint8_t[]> arena_;
    uint64_t front_ = 0, nidx_ = 0;
    std::vector<int> runs_;
    bool finished_ = false, in_ram_ = false;
    int pins_ = 0;
    uint64_t count_ = 0, spilled_ = 0, runs_made_ = 0;
};

uint64_t Pool::take(uint64_t want, uint64_t least) {
    // park RAM-held results (largest first) while the room is short
    while (avail() < want && !parkable_.empty()) {
        Sorter* big = nullptr;
        for (Sorter* s : parkable_)
            if (!big || s->reserved() > big->reserved()) big = s;
        if (!big->park()) {
            parkable_.erase(std::remove(parkable_.begin(), parkable_.end(), big), parkable_.end());
            continue;
        }
    }
    uint64_t g = std::min(want, avail());
    if (g < least) g = least;
    used += g;
    if (used > peak) peak = used;
    return g;
}

// ---------------------------------------------------------------- progress

const char* const STAGES[4] = {"scan", "nodes", "build", "write"};

// "progress <stage> <percent>": stages in order, the percent never falling
// within a stage, at most one line per 250 ms (rule I3).
class Progress {
public:
    void set(int stage, double frac) {
        int pct = static_cast<int>(frac * 100.0);
        pct = std::clamp(pct, 0, 100);
        if (stage < stage_) return;
        if (stage > stage_) {
            stage_ = stage;
            pct_ = pct;
        } else if (pct > pct_) {
            pct_ = pct;
        }
        if (stage_ == pstage_ && pct_ == ppct_) return;
        auto now = std::chrono::steady_clock::now();
        if (any_ && now - last_ < GAP) {
            // a new stage is always shown (at most 4 a second: wait out the
            // rest of the gap); a step within a stage may be skipped
            if (stage_ == pstage_) return;
            std::this_thread::sleep_for(GAP - (now - last_));
            now = std::chrono::steady_clock::now();
        }
        std::printf("progress %s %d\n", STAGES[stage_], pct_);
        std::fflush(stdout);
        pstage_ = stage_;
        ppct_ = pct_;
        last_ = now;
        any_ = true;
    }

    // the last stage at 100 before "done", whatever the rate limit skipped
    void finish() {
        if (pstage_ == stage_ && ppct_ == 100) return;
        const auto now = std::chrono::steady_clock::now();
        if (any_ && now - last_ < GAP) std::this_thread::sleep_for(GAP - (now - last_));
        std::printf("progress %s 100\n", STAGES[stage_ < 0 ? 0 : stage_]);
        std::fflush(stdout);
        pstage_ = stage_;
        ppct_ = 100;
        last_ = std::chrono::steady_clock::now();
    }

private:
    static constexpr std::chrono::milliseconds GAP{250};
    int stage_ = -1, pct_ = -1, pstage_ = -1, ppct_ = -1;
    bool any_ = false;
    std::chrono::steady_clock::time_point last_;
};

// ---------------------------------------------------------------- tag rules

bool is(std::string_view a, const char* b) { return a.data() != nullptr && a == std::string_view(b); }
bool in(std::string_view a, std::initializer_list<const char*> l) {
    if (a.data() == nullptr) return false;
    for (const char* s : l)
        if (a == std::string_view(s)) return true;
    return false;
}
// a tag that is there with a value: an empty value counts as no tag (so
// motorcar="" leaves the decision to the next tag of rule I11)
bool present(std::string_view a) { return a.data() != nullptr && !a.empty(); }

// a string as kept: up to the first NUL, at most 255 bytes cut at a character
std::string_view clip(std::string_view s) {
    if (!present(s)) return s;
    const size_t z = s.find('\0');
    if (z != std::string_view::npos) s = s.substr(0, z);
    if (s.size() > 255) {
        size_t n = 255;
        while (n > 0 && (static_cast<uint8_t>(s[n]) & 0xC0) == 0x80) n--;
        s = s.substr(0, n);
    }
    return s;
}

// rule I11: the most specific of motorcar, motor_vehicle, vehicle, access
struct Access {
    std::string_view motorcar, motor_vehicle, vehicle, access;
    std::string_view value() const {
        if (present(motorcar)) return motorcar;
        if (present(motor_vehicle)) return motor_vehicle;
        if (present(vehicle)) return vehicle;
        return access;
    }
    bool take(std::string_view k, std::string_view v) {
        if (k == "motorcar") motorcar = v;
        else if (k == "motor_vehicle") motor_vehicle = v;
        else if (k == "vehicle") vehicle = v;
        else if (k == "access") access = v;
        else return false;
        return true;
    }
};
bool access_denied(std::string_view v) {
    return in(v, {"no", "agricultural", "forestry", "military", "emergency", "bus", "psv"});
}
bool access_restricted(std::string_view v) {
    return in(v, {"private", "destination", "customers", "delivery", "permit", "residents"});
}

struct WayInfo {
    uint8_t cls = 0;
    uint16_t flags = 0;
    uint8_t speed = 255;   // km/h, 255 unknown
    uint8_t dirs = 3;      // bit 0 forward, bit 1 backward
    bool rb = false;       // junction=roundabout (the driving side's evidence)
    std::string_view name, ref, dest, dest_ref;
};

uint8_t parse_maxspeed(std::string_view s, uint16_t* flags) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    if (s == "none") {
        *flags |= roads::WAY_SPEED_NONE;
        return 0;
    }
    if (s == "walk") return 7;
    // <digits>[.<digits>][ ][mph]
    size_t i = 0;
    double v = 0;
    bool digits = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && i < 6) {
        v = v * 10 + (s[i] - '0');
        i++;
        digits = true;
    }
    if (!digits) return 255;
    if (i < s.size() && s[i] == '.') {
        i++;
        double scale = 0.1;
        bool frac = false;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            v += (s[i] - '0') * scale;
            scale /= 10;
            i++;
            frac = true;
        }
        if (!frac) return 255;
    }
    std::string_view rest = s.substr(i);
    if (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
    if (rest == "mph") v *= 1.609344;
    else if (!rest.empty()) return 255;
    const long k = std::lround(v);
    if (k <= 0 || k > 254) return 255;
    return static_cast<uint8_t>(k);
}

// rules I10 - I13: is this way a road for cars, and its attributes
bool interpret_way(const osmpbf::Tags& tags, WayInfo* w) {
    std::string_view highway, route, junction, oneway, service, area, maxspeed, toll, tunnel, bridge, surface,
        tracktype, name, ref, dest, dest_ref;
    Access acc;
    bool any = false;
    tags.each([&](const osmpbf::Tag& t) {
        const std::string_view k = t.k, v = t.v;
        if (k == "highway") highway = v, any = true;
        else if (k == "route") route = v, any = true;
        else if (acc.take(k, v)) {
        } else if (k == "junction") junction = v;
        else if (k == "oneway") oneway = v;
        else if (k == "service") service = v;
        else if (k == "area") area = v;
        else if (k == "maxspeed") maxspeed = v;
        else if (k == "toll") toll = v;
        else if (k == "tunnel") tunnel = v;
        else if (k == "bridge") bridge = v;
        else if (k == "surface") surface = v;
        else if (k == "tracktype") tracktype = v;
        else if (k == "name") name = v;
        else if (k == "ref") ref = v;
        else if (k == "destination") dest = v;
        else if (k == "destination:ref") dest_ref = v;
    });
    if (!any) return false;
    *w = WayInfo();
    struct C {
        const char* v;
        uint8_t cls;
        bool link;
    };
    static const C CLASSES[] = {
        {"motorway", roads::CLASS_MOTORWAY, false},   {"motorway_link", roads::CLASS_MOTORWAY, true},
        {"trunk", roads::CLASS_TRUNK, false},         {"trunk_link", roads::CLASS_TRUNK, true},
        {"primary", roads::CLASS_PRIMARY, false},     {"primary_link", roads::CLASS_PRIMARY, true},
        {"secondary", roads::CLASS_SECONDARY, false}, {"secondary_link", roads::CLASS_SECONDARY, true},
        {"tertiary", roads::CLASS_TERTIARY, false},   {"tertiary_link", roads::CLASS_TERTIARY, true},
        {"unclassified", roads::CLASS_UNCLASSIFIED, false},
        {"residential", roads::CLASS_RESIDENTIAL, false},
        {"living_street", roads::CLASS_LIVING_STREET, false},
        {"service", roads::CLASS_SERVICE, false},     {"road", roads::CLASS_ROAD, false},
        {"track", roads::CLASS_TRACK, false},
    };
    const std::string_view av = acc.value();
    if (present(highway)) {
        for (const C& c : CLASSES)
            if (highway == c.v) {
                w->cls = c.cls;
                if (c.link) w->flags |= roads::WAY_LINK;
                break;
            }
    }
    if (w->cls == 0) {
        // a ferry that allows motor vehicles: an access value that is not a "no"
        if (!is(route, "ferry") || !present(av) || access_denied(av)) return false;
        w->cls = roads::CLASS_FERRY;
        w->flags |= roads::WAY_FERRY;
    }
    if (is(area, "yes")) return false;
    if (access_denied(av)) return false;
    if (access_restricted(av)) w->flags |= roads::WAY_RESTRICTED;
    if (w->cls == roads::CLASS_SERVICE && in(service, {"driveway", "parking_aisle"})) w->flags |= roads::WAY_RESTRICTED;
    // direction (rule I12)
    const bool rbj = in(junction, {"roundabout", "circular"});
    if (rbj) w->flags |= roads::WAY_ROUNDABOUT;
    w->rb = is(junction, "roundabout");
    if (in(oneway, {"yes", "true", "1"})) w->dirs = 1;
    else if (in(oneway, {"-1", "reverse"})) w->dirs = 2;
    else if (in(oneway, {"no", "false", "0", "reversible", "alternating"})) w->dirs = 3;
    else if (w->cls == roads::CLASS_MOTORWAY || rbj) w->dirs = 1;   // implied (motorway, motorway_link, roundabouts)
    else w->dirs = 3;
    // attributes (rule I13)
    if (present(maxspeed)) w->speed = parse_maxspeed(maxspeed, &w->flags);
    if (is(toll, "yes")) w->flags |= roads::WAY_TOLL;
    if (present(tunnel) && tunnel != "no") w->flags |= roads::WAY_TUNNEL;
    if (present(bridge) && bridge != "no") w->flags |= roads::WAY_BRIDGE;
    static const std::initializer_list<const char*> UNPAVED = {
        "unpaved", "compacted", "fine_gravel", "gravel", "rock", "pebblestone", "ground", "dirt", "earth", "grass",
        "grass_paver", "mud", "sand", "woodchips", "snow", "ice", "salt", "clay", "shells"};
    static const std::initializer_list<const char*> PAVED = {
        "paved", "asphalt", "chipseal", "concrete", "concrete:plates", "concrete:lanes", "paving_stones", "sett",
        "cobblestone", "unhewn_cobblestone", "metal", "wood", "bricks"};
    if (in(surface, UNPAVED)) w->flags |= roads::WAY_UNPAVED;
    else if (!in(surface, PAVED) && in(tracktype, {"grade2", "grade3", "grade4", "grade5"}))
        w->flags |= roads::WAY_UNPAVED;
    w->name = clip(name);
    w->ref = clip(ref);
    if (w->flags & roads::WAY_LINK) {
        w->dest = clip(dest);
        w->dest_ref = clip(dest_ref);
    }
    return true;
}

struct NodeInfo {
    uint8_t flags = 0;
    std::string_view ref, name;
};
// rule I14
void interpret_node(const osmpbf::Tags& tags, NodeInfo* n) {
    *n = NodeInfo();
    if (tags.empty()) return;
    std::string_view barrier, highway, ref, name;
    Access acc;
    tags.each([&](const osmpbf::Tag& t) {
        if (t.k == "barrier") barrier = t.v;
        else if (t.k == "highway") highway = t.v;
        else if (acc.take(t.k, t.v)) {
        } else if (t.k == "ref") ref = t.v;
        else if (t.k == "name") name = t.v;
    });
    const std::string_view av = acc.value();
    if (in(barrier, {"bollard", "block", "jersey_barrier", "chain", "debris", "log", "cycle_barrier", "turnstile",
                     "stile", "kissing_gate", "sump_buster", "bus_trap", "planter"})) {
        if (!in(av, {"yes", "designated", "permissive"})) n->flags |= roads::NODE_BARRIER;
    } else if (in(barrier, {"gate", "lift_gate"})) {
        n->flags |= in(av, {"no", "private"}) ? roads::NODE_BARRIER : roads::NODE_GATE;
    }
    if (is(highway, "traffic_signals")) n->flags |= roads::NODE_SIGNALS;
    else if (is(highway, "stop")) n->flags |= roads::NODE_STOP;
    else if (is(highway, "give_way")) n->flags |= roads::NODE_GIVE_WAY;
    else if (is(highway, "mini_roundabout")) n->flags |= roads::NODE_MINI_ROUNDABOUT;
    else if (is(highway, "motorway_junction")) {
        n->flags |= roads::NODE_JUNCTION;
        n->ref = clip(ref);
        n->name = clip(name);
    }
}

// rule I15: the kind of a restriction relation, 0 if it is not one we keep
uint32_t restriction_kind(std::string_view v) {
    static const struct {
        const char* v;
        uint32_t kind;
    } K[] = {
        {"no_left_turn", roads::TURN_LEFT},           {"no_right_turn", roads::TURN_RIGHT},
        {"no_straight_on", roads::TURN_STRAIGHT_ON},  {"no_u_turn", roads::TURN_U_TURN},
        {"no_entry", roads::TURN_ENTRY},              {"no_exit", roads::TURN_EXIT},
        {"only_left_turn", 0x100u | roads::TURN_LEFT}, {"only_right_turn", 0x100u | roads::TURN_RIGHT},
        {"only_straight_on", 0x100u | roads::TURN_STRAIGHT_ON},
        {"only_u_turn", 0x100u | roads::TURN_U_TURN},
    };
    if (!present(v)) return 0;
    for (const auto& k : K)
        if (v == k.v) return k.kind;
    return 0;
}
bool except_names_cars(std::string_view v) {
    while (present(v) && !v.empty()) {
        size_t s = v.find(';');
        std::string_view part = v.substr(0, s);
        while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
        while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
        if (part == "motorcar" || part == "motor_vehicle") return true;
        if (s == std::string_view::npos) break;
        v.remove_prefix(s + 1);
    }
    return false;
}

// ---------------------------------------------------------------- the import

constexpr uint32_t FORCED = 0xFFFFFFFFu;   // S_ref: a mark that makes a node a graph node
constexpr uint32_t MAX_WAY_REFS = 2000;    // the OSM API's limit; longer ways are skipped
constexpr uint32_t MAX_MEMBERS = 64;       // a restriction with more members is skipped
constexpr uint64_t MAX_RESTR_PAIRS = 32;   // rule I15 (c): a relation with more (from, to) edge pairs is skipped
constexpr double TURN_MEASURE_M = 15.0;    // rule I15 (b): a member way's direction at the via, over this length
constexpr int32_t NO_ANGLE = INT32_MIN;    // a direction that can't be measured (a way of no length there)
// rule I8: the files under --tmp stay under this x the extract's size + 256 MiB
constexpr int64_t ROADS_IMPORT_TMP_FACTOR = 16;
// why a restriction relation is left out (rule I15): done's "restr_skipped"
enum : uint8_t { SKIP_NOT_END = 1, SKIP_NOT_U_TURN = 2, SKIP_PAIRS = 3, SKIP_NOT_AT_VIA = 4, SKIP_MEMBERS = 5 };
constexpr int SKIP_KINDS = 6;
const char* const SKIP_WHY[SKIP_KINDS] = {"", "member_not_ending_at_via", "no_u_turn_under_90_degrees", "over_32_pairs",
                                          "member_not_at_via", "over_64_members"};

enum : uint8_t { BLOB_NODES = 1, BLOB_WAYS_RELS = 2, BLOB_SEEN = 4 };

struct Stats {
    double t_scan = 0, t_nodes = 0, t_build = 0, t_write = 0;
    uint64_t blobs = 0, ways_road = 0, ways_long = 0, restr_rel = 0, via_way_skipped = 0, nodes_seen = 0,
             nodes_bloom = 0, pieces = 0, cw = 0, ccw = 0, refs_found = 0, refs_missing = 0;
    bool fast = false, slow_restart = false;
    uint64_t sec_bytes[roads::SECTION_COUNT] = {};
    std::vector<std::string> sorter_lines;
};

struct Options {
    std::string in, out, name, tmp;
    uint64_t mem_mb = 512;
    int threads = 1;
};

struct Section {
    std::vector<int> parts;   // tmp files, in order
    uint64_t bytes = 0, count = 0;
};

class Import {
public:
    Import(const Options& o, Ctx& c, Progress& pr, Stats& st) : o_(o), c_(c), pr_(pr), st_(st) {}
    Import(const Import&) = delete;
    Import& operator=(const Import&) = delete;
    // the Bloom filter's reservation back to the pool also when scan_nodes
    // ends by an exception (NeedSlowPath: the second run gets the whole pool)
    ~Import() { c_.pool.give(bloom_bytes_); }
    // throws Fail / NeedSlowPath / osmpbf::Damaged / ReadError
    void run(bool try_fast);
    roads::Preamble pre;
    Section sec[roads::SECTION_COUNT];
    uint64_t via_way_skipped = 0;
    uint64_t restr_skipped[SKIP_KINDS] = {};   // rule I15, by SKIP_* (0 unused)
    uint64_t restr_skipped_total() const {
        uint64_t n = 0;
        for (int i = 1; i < SKIP_KINDS; i++) n += restr_skipped[i];
        return n;
    }

private:
    using Clock = std::chrono::steady_clock;
    static double secs(Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); }
    void index_blobs();
    bool blob_has_ways(size_t i);
    void read_parse(size_t i);
    void scan_ways();
    void scan_relations();
    void scan_nodes();
    void build();
    void sorter_stat(const Sorter& s) {
        st_.sorter_lines.push_back(std::string(s.name()) + " records=" + std::to_string(s.count()) +
                                   " runs=" + std::to_string(s.runs_made()) +
                                   " spilled_bytes=" + std::to_string(s.spilled_bytes()));
    }
    Writer& open_sec(int s, Writer& w) {
        const int id = c_.tmp.make();
        sec[s].parts.push_back(id);
        w.open(&c_.tmp, id);
        return w;
    }

    const Options& o_;
    Ctx& c_;
    Progress& pr_;
    Stats& st_;
    osmpbf::File in_;
    osmpbf::Bytes raw_;
    std::unique_ptr<osmpbf::Block> blk_{new osmpbf::Block()};
    osmpbf::Header hdr_;
    std::vector<int64_t> blob_pos_;
    std::vector<uint32_t> blob_size_;
    std::vector<uint8_t> blob_flags_;
    size_t first_way_blob_ = 0;
    bool fast_ = false;
    uint64_t scan_bytes_total_ = 0, node_bytes_total_ = 0;

    // scan products
    std::unique_ptr<Sorter> s_ref_, s_way_, s_str_, s_wayid_, s_rel_, s_rmem_, s_node_;
    uint32_t ways_ = 0, rels_ = 0;
    // bloom filter of the road nodes' ids
    std::unique_ptr<uint64_t[]> bloom_;
    uint64_t bloom_mask_ = 0, bloom_bytes_ = 0;
    uint32_t restr_kept_ = 0;
};

void Import::index_blobs() {
    osmpbf::BlobRef r;
    if (!in_.blob_at(0, &r) || !r.is_header) fail(2, "This is not an OSM extract (.osm.pbf).");
    in_.read_blob(r, &raw_);
    hdr_ = osmpbf::parse_header(raw_.data(), raw_.size());
    // every data blob's place: a few bytes read per blob
    const uint64_t max_blobs = std::max<uint64_t>(c_.pool.limit / 8 / 13, 4096);
    int64_t pos = r.next_pos();
    while (in_.blob_at(pos, &r)) {
        if (r.is_header) fail(2, "The extract is damaged or cut short - download it again.");
        if (blob_pos_.size() >= max_blobs) fail(1, "The extract is too large for the memory given.");
        blob_pos_.push_back(r.header_pos);
        blob_size_.push_back(r.data_size);
        pos = r.next_pos();
        if ((blob_pos_.size() & 1023) == 0) check_stop();
    }
    blob_flags_.assign(blob_pos_.size(), 0);
    st_.blobs = blob_pos_.size();
}

void Import::read_parse(size_t i) {
    check_stop();
    osmpbf::BlobRef r;
    if (!in_.blob_at(blob_pos_[i], &r)) fail(2, "The extract is damaged or cut short - download it again.");
    in_.read_blob(r, &raw_);
    blk_->parse(raw_.data(), raw_.size());
    blob_flags_[i] = BLOB_SEEN | (blk_->has_nodes() ? BLOB_NODES : 0) |
                     ((blk_->has_ways() || blk_->has_relations()) ? BLOB_WAYS_RELS : 0);
}

bool Import::blob_has_ways(size_t i) {
    read_parse(i);
    return (blob_flags_[i] & BLOB_WAYS_RELS) != 0;
}

void Import::run(bool try_fast) {
    auto t0 = Clock::now();
    in_.open(o_.in);
    // rule I8: the disk bound (an extract needs about 1.2 - 2.1 x its size)
    c_.tmp.limit = std::min<int64_t>(in_.size(), (INT64_MAX - 256 * static_cast<int64_t>(MiB)) / ROADS_IMPORT_TMP_FACTOR) *
                       ROADS_IMPORT_TMP_FACTOR + 256 * static_cast<int64_t>(MiB);
    pr_.set(0, 0);
    index_blobs();
    pre.osm_time_s = hdr_.osm_time_s;
    if (blob_pos_.empty()) fail(3, "There are no roads for cars in this extract.");
    // the fast path: a sorted extract's ways and relations start at the first
    // blob that has any; find it by bisection
    fast_ = try_fast && hdr_.sorted;
    st_.fast = fast_;
    first_way_blob_ = 0;
    if (fast_) {
        size_t lo = 0, hi = blob_pos_.size();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (blob_has_ways(mid)) hi = mid;
            else lo = mid + 1;
        }
        first_way_blob_ = lo;
    }
    for (size_t i = first_way_blob_; i < blob_pos_.size(); i++) scan_bytes_total_ += blob_size_[i];

    // ---- scan: the ways and the restrictions
    s_ref_.reset(new Sorter(c_, "ref", 0.45));
    s_way_.reset(new Sorter(c_, "way", 0.1));
    s_wayid_.reset(new Sorter(c_, "wayid", 0.12));
    s_str_.reset(new Sorter(c_, "str", 0.1));
    s_rel_.reset(new Sorter(c_, "rel", 0.03));
    s_rmem_.reset(new Sorter(c_, "rmem", 0.05));
    scan_ways();
    s_ref_->finish();
    s_way_->finish();
    s_wayid_->finish();
    s_rel_->finish();
    s_rmem_->finish();
    st_.t_scan = secs(t0);
    if (ways_ == 0) {
        // a file that says it is sorted but is not can hide its ways before
        // the bisection's point: read all of it before saying "no roads"
        if (fast_ && first_way_blob_ > 0) throw NeedSlowPath();
        fail(3, "There are no roads for cars in this extract.");
    }

    // ---- nodes: the positions and tags of the road nodes
    t0 = Clock::now();
    pr_.set(1, 0);
    scan_nodes();
    st_.t_nodes = secs(t0);

    // ---- build
    t0 = Clock::now();
    pr_.set(2, 0);
    build();
    st_.t_build = secs(t0);
}

void Import::scan_ways() {
    std::vector<uint8_t> v;
    uint64_t done_bytes = 0;
    for (size_t i = first_way_blob_; i < blob_pos_.size(); i++) {
        read_parse(i);
        done_bytes += blob_size_[i];
        const osmpbf::Block& b = *blk_;
        if (b.has_ways()) {
            b.ways([&](const osmpbf::Way& way) {
                WayInfo wi;
                if (!interpret_way(way.tags, &wi)) return;
                // the refs: count first (a way longer than the API allows is
                // skipped); the same node twice in a row counts once
                uint32_t n = 0;
                {
                    osmpbf::RefIter it{way.refs};
                    int64_t id, prev = 0;
                    while (it.next(&id)) {
                        if (n && id == prev) continue;
                        prev = id;
                        if (++n > MAX_WAY_REFS) break;
                    }
                }
                if (n > MAX_WAY_REFS) {
                    st_.ways_long++;
                    return;
                }
                if (n < 2) return;
                if (ways_ == 0xFFFFFFFEu) fail(1, "The extract has too many roads for one road file.");
                const uint32_t w = ways_++;
                st_.ways_road++;
                osmpbf::RefIter it{way.refs};
                int64_t id, prev = 0;
                uint32_t pos = 0;
                uint8_t r[16];
                while (it.next(&id)) {
                    if (pos && id == prev) continue;
                    prev = id;
                    be64(r, okey(id));
                    be32(r + 8, w);
                    be32(r + 12, pos++);
                    s_ref_->add(r, 16);
                }
                uint8_t a[22];
                be32(a, w);
                a[4] = wi.cls;
                be16(a + 5, wi.flags);
                a[7] = wi.speed;
                a[8] = wi.dirs;
                a[9] = wi.rb ? 1 : 0;
                be64(a + 10, okey(way.id));
                be32(a + 18, n);   // its references (positions 0 .. n-1): its ends for rule I15 (a)
                s_way_->add(a, 22);
                uint8_t k[12];
                be64(k, okey(way.id));
                be32(k + 8, w);
                s_wayid_->add(k, 12);
                const std::string_view strs[4] = {wi.name, wi.ref, wi.dest, wi.dest_ref};
                for (uint8_t slot = 0; slot < 4; slot++) {
                    if (!present(strs[slot]) || strs[slot].empty()) continue;
                    v.assign(strs[slot].begin(), strs[slot].end());
                    v.push_back(0);
                    v.push_back(0);   // kind 0: a way
                    uint8_t o[9];
                    be64(o, w);
                    v.insert(v.end(), o, o + 8);
                    v.push_back(slot);
                    s_str_->add(v);
                }
            });
        }
        if (b.has_relations()) scan_relations();
        pr_.set(0, scan_bytes_total_ ? static_cast<double>(done_bytes) / static_cast<double>(scan_bytes_total_) : 1.0);
    }
}

void Import::scan_relations() {
    const osmpbf::Block& b = *blk_;
    b.relations([&](const osmpbf::Relation& rel) {
        std::string_view type, r_plain, r_car, r_mv, except, day_on, hour_on;
        rel.tags.each([&](const osmpbf::Tag& t) {
            if (t.k == "type") type = t.v;
            else if (t.k == "restriction") r_plain = t.v;
            else if (t.k == "restriction:motorcar") r_car = t.v;
            else if (t.k == "restriction:motor_vehicle") r_mv = t.v;
            else if (t.k == "except") except = t.v;
            else if (t.k == "day_on") day_on = t.v;
            else if (t.k == "hour_on") hour_on = t.v;
        });
        if (!is(type, "restriction")) return;
        const std::string_view rv = present(r_car) ? r_car : (present(r_mv) ? r_mv : r_plain);
        const uint32_t kind = restriction_kind(rv);
        if (!kind) return;
        if (except_names_cars(except) || present(day_on) || present(hour_on)) return;
        int via_nodes = 0, via_ways = 0, froms = 0, tos = 0, members = 0;
        int64_t via = 0;
        b.members(rel, [&](const osmpbf::Member& m) {
            members++;
            if (m.role == "via") {
                if (m.type == 0) {
                    via_nodes++;
                    via = m.id;
                } else if (m.type == 1) {
                    via_ways++;
                }
            } else if (m.role == "from" && m.type == 1) {
                froms++;
            } else if (m.role == "to" && m.type == 1) {
                tos++;
            }
        });
        if (members > static_cast<int>(MAX_MEMBERS)) {   // left out and counted
            restr_skipped[SKIP_MEMBERS]++;
            if (std::getenv("KRAKEN_ROADS_STATS"))
                std::printf("stat restr_skipped %lld %s 0.0\n", static_cast<long long>(rel.id), SKIP_WHY[SKIP_MEMBERS]);
            return;
        }
        if (froms == 0 || tos == 0) return;
        if (via_ways > 0) {
            via_way_skipped++;
            return;
        }
        if (via_nodes != 1) return;
        if (rels_ == 0xFFFFFFFFu) fail(1, "The extract has too many roads for one road file.");
        st_.restr_rel++;
        const uint32_t r = rels_++;
        uint8_t a[24];
        be32(a, r);
        be32(a + 4, kind);
        be64(a + 8, okey(via));
        be64(a + 16, okey(rel.id));   // for the stat lines only (the file holds no OSM ids)
        s_rel_->add(a, 24);
        b.members(rel, [&](const osmpbf::Member& m) {
            if (m.type != 1) return;
            uint8_t role;
            if (m.role == "from") role = 0;
            else if (m.role == "to") role = 1;
            else return;
            uint8_t x[13];
            be64(x, okey(m.id));
            be32(x + 8, r);
            x[12] = role;
            s_rmem_->add(x, 13);
        });
        // the via node becomes a graph node
        uint8_t f[16];
        be64(f, okey(via));
        be32(f + 8, FORCED);
        be32(f + 12, r);
        s_ref_->add(f, 16);
    });
}

void Import::scan_nodes() {
    // the bloom filter of the road nodes' ids (exact join later: its false
    // positives only cost records)
    uint64_t ids = 0;
    {
        Sorter::Iter it(*s_ref_, false);
        uint64_t prev = 0;
        bool have = false;
        while (it.next()) {
            const uint64_t k = rbe64(it.data);
            if (!have || k != prev) ids++;
            prev = k;
            have = true;
        }
    }
    const uint64_t want = std::max<uint64_t>(ids * 3, 1 * MiB);   // ~24 bits a key: under 0.1 % false positives
    const uint64_t room = std::max<uint64_t>(c_.pool.limit / 4, 1 * MiB);
    uint64_t bytes = 1 * MiB;
    while (bytes * 2 <= std::min(want, room)) bytes *= 2;
    bloom_bytes_ = c_.pool.take(bytes, bytes);
    bloom_.reset(new uint64_t[bytes / 8]());
    bloom_mask_ = bytes * 8 - 1;
    auto mix = [](uint64_t x) {
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        x *= 0xc4ceb9fe1a85ec53ULL;
        x ^= x >> 33;
        return x;
    };
    constexpr int K = 5;
    {
        Sorter::Iter it(*s_ref_, false);
        while (it.next()) {
            const uint64_t h = mix(rbe64(it.data));
            const uint64_t h2 = (h >> 32) | 1;
            for (int j = 0; j < K; j++) {
                const uint64_t bit = (h + static_cast<uint64_t>(j) * h2) & bloom_mask_;
                bloom_[bit >> 6] |= 1ull << (bit & 63);
            }
        }
    }
    s_node_.reset(new Sorter(c_, "node", 0.5));
    for (size_t i = 0; i < blob_pos_.size(); i++)
        if ((fast_ && i < first_way_blob_) || (blob_flags_[i] & BLOB_NODES)) node_bytes_total_ += blob_size_[i];
    uint64_t done = 0;
    std::vector<uint8_t> v;
    for (size_t i = 0; i < blob_pos_.size(); i++) {
        const bool before = fast_ && i < first_way_blob_;
        if (!before && !(blob_flags_[i] & BLOB_NODES)) continue;
        read_parse(i);
        if (before && (blob_flags_[i] & BLOB_WAYS_RELS)) throw NeedSlowPath();
        done += blob_size_[i];
        blk_->nodes([&](const osmpbf::Node& n) {
            st_.nodes_seen++;
            const uint64_t key = okey(n.id);
            const uint64_t h = mix(key), h2 = (h >> 32) | 1;
            for (int j = 0; j < K; j++) {
                const uint64_t bit = (h + static_cast<uint64_t>(j) * h2) & bloom_mask_;
                if (!(bloom_[bit >> 6] & (1ull << (bit & 63)))) return;
            }
            st_.nodes_bloom++;
            NodeInfo ni;
            interpret_node(n.tags, &ni);
            v.resize(17);
            be64(v.data(), key);
            be32(v.data() + 8, static_cast<uint32_t>(n.lat_e7));
            be32(v.data() + 12, static_cast<uint32_t>(n.lon_e7));
            v[16] = ni.flags;
            if (ni.flags & roads::NODE_JUNCTION) {
                v.insert(v.end(), ni.ref.begin(), ni.ref.end());
                v.push_back(0);
                v.insert(v.end(), ni.name.begin(), ni.name.end());
                v.push_back(0);
            }
            s_node_->add(v);
        });
        pr_.set(1, node_bytes_total_ ? static_cast<double>(done) / static_cast<double>(node_bytes_total_) : 1.0);
    }
    bloom_.reset();
    c_.pool.give(bloom_bytes_);
    bloom_bytes_ = 0;
    s_node_->finish();
    in_.close();
}

// the build stage's progress: steps with fixed weights, each by its records
// The preamble's longitudes (rule F2): the narrowest stretch that holds
// every piece's stretch, so its outside is the longest stretch of longitude
// with no road. min > max: it crosses 180 degrees. s: (u32 start east of
// -180 in 1e-7 degrees, 0 .. 360e7 - 1; u32 length), sorted. Two sweeps
// round the circle: the first finds how far the last stretches reach past
// +180, the second sees every gap once, the one across +-180 first. A tie
// keeps the box that does not cross 180 (else the first gap east of -180).
void lon_box(Sorter& s, int32_t* min_lon, int32_t* max_lon) {
    constexpr int64_t C = 3600000000LL, H = 1800000000LL;
    int64_t reach = INT64_MIN;
    {
        Sorter::Iter it(s, true);
        while (it.next()) reach = std::max(reach, static_cast<int64_t>(rbe32(it.data)) + rbe32(it.data + 4));
    }
    if (reach == INT64_MIN) {   // no piece (not reached: no roads ends earlier)
        *min_lon = *max_lon = 0;
        return;
    }
    int64_t best = 0, g0 = 0, g1 = 0;   // the gap (g0, g1): no road strictly inside
    bool best_plain = false;
    reach -= C;   // what reaches past +180 covers the start again
    Sorter::Iter it(s, true);
    while (it.next()) {
        const int64_t st = rbe32(it.data), end = st + rbe32(it.data + 4);
        if (st > reach) {
            const int64_t len = st - reach;
            // the box is st .. reach + C: it does not cross 180 when the gap
            // holds the meridian (reach <= 0; 0: the box ends at +180)
            const bool plain = reach <= 0;
            if (len > best || (len == best && plain && !best_plain)) {
                best = len;
                g0 = reach;
                g1 = st;
                best_plain = plain;
            }
        }
        reach = std::max(reach, end);
    }
    if (best == 0) {   // every longitude has a road
        *min_lon = static_cast<int32_t>(-H);
        *max_lon = static_cast<int32_t>(H);
        return;
    }
    int64_t lo = g1 - H, hi = ((g0 % C) + C) % C - H;
    if (hi < lo && hi == -H) hi = H;   // ends at the meridian: say +180, not crossing
    *min_lon = static_cast<int32_t>(lo);
    *max_lon = static_cast<int32_t>(hi);
}

struct StepProgress {
    Progress& pr;
    double base = 0, weight = 0;
    uint64_t total = 1;
    void start(double b, double w, uint64_t t) {
        base = b;
        weight = w;
        total = t ? t : 1;
        pr.set(2, base);
    }
    void at(uint64_t n) {
        if ((n & 0x3FFF) == 0) pr.set(2, base + weight * std::min(1.0, static_cast<double>(n) / static_cast<double>(total)));
    }
};

void Import::build() {
    StepProgress sp{pr_};
    std::vector<uint8_t> v;

    // B1: the join of the way references with the node positions -> way points
    // S_wpt: w, pos, node key, lat, lon, node flags, shared
    Sorter s_wpt(c_, "wpt", 0.5);
    {
        sp.start(0.0, 0.20, s_ref_->count());
        Sorter::Iter ir(*s_ref_, false), in(*s_node_, false);
        bool have_n = in.next();
        bool have_r = ir.next();
        uint64_t nr = 0;
        uint8_t pend[26];
        while (have_r) {
            const uint64_t key = rbe64(ir.data);
            while (have_n && rbe64(in.data) < key) have_n = in.next();
            const bool found = have_n && rbe64(in.data) == key;
            const uint8_t* nd = found ? in.data : nullptr;
            const uint32_t nd_size = found ? in.size : 0;
            uint32_t uses = 0;
            bool have_pend = false, any_real = false;
            for (; have_r && rbe64(ir.data) == key; have_r = ir.next(), sp.at(++nr)) {
                uses++;
                const uint32_t w = rbe32(ir.data + 8);
                if (w == FORCED) continue;
                if (!found) {
                    st_.refs_missing++;
                    continue;
                }
                st_.refs_found++;
                any_real = true;
                uint8_t r[26];
                be32(r, w);
                std::memcpy(r + 4, ir.data + 12, 4);
                be64(r + 8, key);
                std::memcpy(r + 16, nd + 8, 9);   // lat, lon, flags
                r[25] = 0;
                if (have_pend) {
                    pend[25] = 1;
                    s_wpt.add(pend, 26);
                    r[25] = 1;
                    s_wpt.add(r, 26);
                    have_pend = false;
                } else if (uses >= 2) {
                    r[25] = 1;
                    s_wpt.add(r, 26);
                } else {
                    std::memcpy(pend, r, 26);
                    have_pend = true;
                }
            }
            if (have_pend) {
                pend[25] = uses >= 2 ? 1 : 0;
                s_wpt.add(pend, 26);
            }
            // a motorway junction's ref and name, once per node that a road uses
            if (any_real && (nd[16] & roads::NODE_JUNCTION) && nd_size > 17) {
                const uint8_t* p = nd + 17;
                const uint8_t* e = nd + nd_size;
                for (uint8_t slot = 0; slot < 2 && p < e; slot++) {
                    const uint8_t* z = static_cast<const uint8_t*>(std::memchr(p, 0, static_cast<size_t>(e - p)));
                    if (!z) break;
                    if (z > p) {
                        v.assign(p, z);
                        v.push_back(0);
                        v.push_back(1);   // kind 1: a node
                        uint8_t o[8];
                        be64(o, key);
                        v.insert(v.end(), o, o + 8);
                        v.push_back(slot);
                        s_str_->add(v);
                    }
                    p = z + 1;
                }
            }
        }
    }
    sorter_stat(*s_ref_);
    sorter_stat(*s_node_);
    s_ref_.reset();
    s_node_.reset();
    // rule I9: a border cuts a few roads; an extract without most of its
    // roads' nodes would be a region of crumbs
    if (st_.refs_missing > st_.refs_found) fail(2, "This extract lacks most of its roads' positions.");
    s_wpt.finish();

    // B2: the strings, sorted: ids, the string sections; S_own: owner -> id
    Sorter s_own(c_, "own", 0.2);
    {
        sp.start(0.20, 0.05, s_str_->count());
        Writer wo, wb;
        open_sec(roads::SEC_STR_OFF, wo);
        open_sec(roads::SEC_STR, wb);
        wo.u32(0);   // string 0: ""
        uint64_t off = 0;
        uint32_t sid = 0;
        std::vector<uint8_t> prev;
        bool have_prev = false;
        Sorter::Iter it(*s_str_, false);
        uint64_t n = 0;
        while (it.next()) {
            sp.at(++n);
            const uint8_t* z = static_cast<const uint8_t*>(std::memchr(it.data, 0, it.size));
            if (!z || it.data + it.size - z != 11) fail(1, "Preparing failed: an internal record is damaged.");
            const size_t len = static_cast<size_t>(z - it.data);
            if (!have_prev || prev.size() != len || std::memcmp(prev.data(), it.data, len) != 0) {
                if (sid == 0xFFFFFFFEu || off + len > 0xFFFFFFFFull) fail(1, "The extract has too many names for one road file.");
                wo.u32(static_cast<uint32_t>(off));
                wb.put(it.data, len);
                off += len;
                sid++;
                prev.assign(it.data, it.data + len);
                have_prev = true;
            }
            uint8_t o[14];
            std::memcpy(o, z + 1, 10);   // kind, id, slot
            be32(o + 10, sid);
            s_own.add(o, 14);
        }
        wo.u32(static_cast<uint32_t>(off));
        wo.close();
        wb.close();
        sec[roads::SEC_STR_OFF].bytes = wo.total();
        sec[roads::SEC_STR_OFF].count = sid + 2ull;
        sec[roads::SEC_STR].bytes = off;
        sec[roads::SEC_STR].count = off;
        pre.names = sid;
    }
    sorter_stat(*s_str_);
    s_str_.reset();
    s_own.finish();

    // B3: the restrictions' ways: S_rw1 (r, role, w) from (way id -> w)
    Sorter s_rw(c_, "rw", 0.1);
    if (s_rmem_->count()) {
        Sorter s_rw1(c_, "rw1", 0.2);
        {
            Sorter::Iter im(*s_rmem_, false), iw(*s_wayid_, false);
            bool have_w = iw.next();
            while (im.next()) {
                const uint64_t id = rbe64(im.data);
                while (have_w && rbe64(iw.data) < id) have_w = iw.next();
                if (!have_w || rbe64(iw.data) != id) continue;   // not a road: the member is not there
                uint8_t r[9];
                std::memcpy(r, im.data + 8, 5);      // r, role
                std::memcpy(r + 5, iw.data + 8, 4);  // w
                s_rw1.add(r, 9);
            }
        }
        s_rw1.finish();
        // S_rw: w, via key, r, role
        Sorter::Iter i1(s_rw1, false), ir(*s_rel_, false);
        bool have_r = ir.next();
        while (i1.next()) {
            const uint32_t r = rbe32(i1.data);
            while (have_r && rbe32(ir.data) < r) have_r = ir.next();
            if (!have_r || rbe32(ir.data) != r) continue;
            uint8_t x[17];
            std::memcpy(x, i1.data + 5, 4);      // w
            std::memcpy(x + 4, ir.data + 8, 8);  // via
            std::memcpy(x + 12, i1.data, 5);     // r, role
            s_rw.add(x, 17);
        }
    }
    sorter_stat(*s_rmem_);
    sorter_stat(*s_wayid_);
    s_rmem_.reset();
    s_wayid_.reset();
    s_rw.finish();

    // B4: the pieces of each way. S_end: both ends of each piece (by the
    // Hilbert order of their node); S_pce: the piece by temp id t; S_attr: the
    // way's attributes for the dedup; S_rend: restriction members' ends;
    // S_rbad: relations rule I15 (a) leaves out.
    Sorter s_end(c_, "end", 0.3), s_pce(c_, "pce", 0.3), s_attr(c_, "attr", 0.05), s_rend(c_, "rend", 0.05);
    Sorter s_rbad(c_, "rbad", 0.02);
    uint32_t t_next = 0;
    {
        sp.start(0.25, 0.25, s_way_->count());
        Sorter::Iter iway(*s_way_, false), iw(s_wpt, false), io(s_own, false), irw(s_rw, false);
        bool have_w = iw.next(), have_o = io.next(), have_rw = irw.next();
        struct Pt {
            uint32_t pos;
            uint64_t key;
            int32_t lat, lon;
            uint8_t flags, shared;
        };
        std::vector<Pt> pts;
        struct PieceEnd {
            uint32_t t;
            uint64_t ka, sa, kb, sb;
            size_t ia, ib;   // a's and b's index in pts
        };
        std::vector<PieceEnd> made;
        // the way's node keys with their index in pts (sorted), for the
        // restriction members' via nodes; at most MAX_WAY_REFS
        std::vector<std::pair<uint64_t, size_t>> keys;
        std::vector<uint8_t> shape;
        // rule I15 (b): the direction from pts[k] into the way (k = 0 forward,
        // else backward) over TURN_MEASURE_M of it, or to the end of its run
        // of positions when that is shorter; degrees x 1000 clockwise from
        // north, NO_ANGLE when the way has no length there
        auto way_angle = [&](size_t k, bool fwd) -> int32_t {
            const Pt& V = pts[k];
            double lat = V.lat, lon = V.lon;   // the point reached, 1e-7 degrees (lon unwrapped from V)
            double done = 0;
            size_t i = k;
            while (fwd ? i + 1 < pts.size() : i > 0) {
                const size_t j = fwd ? i + 1 : i - 1;
                if ((fwd ? pts[j].pos != pts[i].pos + 1 : pts[i].pos != pts[j].pos + 1)) break;   // a missing node: the run ends
                roads::Pos P{pts[i].lat, pts[i].lon}, Q{pts[j].lat, pts[j].lon};
                const double seg = roads::RoadFile::segment_m(P, Q);
                double dlon = static_cast<double>(Q.lon_e7) - P.lon_e7;
                if (dlon > 1.8e9) dlon -= 3.6e9;
                else if (dlon < -1.8e9) dlon += 3.6e9;
                const double dlat = static_cast<double>(Q.lat_e7) - P.lat_e7;
                if (seg > 0 && done + seg >= TURN_MEASURE_M) {
                    const double f = (TURN_MEASURE_M - done) / seg;
                    lat += f * dlat;
                    lon += f * dlon;
                    done = TURN_MEASURE_M;
                    break;
                }
                lat += dlat;
                lon += dlon;
                done += seg;
                i = j;
            }
            const double dy = lat - V.lat;
            const double dx = (lon - V.lon) * std::cos(V.lat * 1e-7 * 3.14159265358979323846 / 180.0);
            if (done <= 0 || (dx == 0 && dy == 0)) return NO_ANGLE;
            return static_cast<int32_t>(std::lround(std::atan2(dx, dy) * 180.0 / 3.14159265358979323846 * 1000.0));
        };
        uint64_t nw = 0;
        while (iway.next()) {
            sp.at(++nw);
            const uint8_t* a = iway.data;
            const uint32_t w = rbe32(a);
            const uint8_t cls = a[4];
            const uint16_t flags = static_cast<uint16_t>(rbe16(a + 5));
            const uint8_t speed = a[7], dirs = a[8];
            const bool rb = a[9] != 0;
            const uint32_t nrefs = rbe32(a + 18);
            pts.clear();
            while (have_w && rbe32(iw.data) < w) have_w = iw.next();
            while (have_w && rbe32(iw.data) == w) {
                const uint8_t* p = iw.data;
                pts.push_back(Pt{rbe32(p + 4), rbe64(p + 8), s32(rbe32(p + 16)), s32(rbe32(p + 20)), p[24], p[25]});
                have_w = iw.next();
            }
            uint32_t sids[4] = {0, 0, 0, 0};
            while (have_o && io.data[0] == 0 && rbe64(io.data + 1) < w) have_o = io.next();
            while (have_o && io.data[0] == 0 && rbe64(io.data + 1) == w) {
                if (io.data[9] < 4) sids[io.data[9]] = rbe32(io.data + 10);
                have_o = io.next();
            }
            // (the way's restriction members, S_rw, are read below, after its
            // pieces: nothing is held per relation, rule I6)
            if (pts.size() < 2) continue;
            // the driving side's evidence: a one-way roundabout's turning sense
            if (rb && (dirs == 1 || dirs == 2) && pts.size() >= 3) {
                double area = 0;
                const double x0 = pts[0].lon, y0 = pts[0].lat;
                double px = 0, py = 0, ulon = x0;
                for (size_t i = 1; i < pts.size(); i++) {
                    double d = static_cast<double>(pts[i].lon) - pts[i - 1].lon;
                    if (d > 1.8e9) d -= 3.6e9;
                    else if (d < -1.8e9) d += 3.6e9;
                    ulon += d;
                    const double x = ulon - x0, y = pts[i].lat - y0;
                    area += px * y - x * py;
                    px = x;
                    py = y;
                }
                if (dirs == 2) area = -area;
                if (area < 0) st_.cw++;
                else if (area > 0) st_.ccw++;
            }
            made.clear();
            const uint32_t t_first = t_next;
            // segments: runs of consecutive references (a missing node cuts the way)
            size_t s0 = 0;
            while (s0 < pts.size()) {
                size_t s1 = s0 + 1;
                while (s1 < pts.size() && pts[s1].pos == pts[s1 - 1].pos + 1) s1++;
                // [s0, s1): one run; the same node twice in a row counts once
                std::vector<size_t> idx;
                for (size_t i = s0; i < s1; i++)
                    if (idx.empty() || pts[idx.back()].key != pts[i].key) idx.push_back(i);
                if (idx.size() >= 2) {
                    auto is_node = [&](size_t j) {
                        const Pt& p = pts[idx[j]];
                        return j == 0 || j + 1 == idx.size() || p.shared || (p.flags & 0x7F);
                    };
                    size_t from = 0;
                    for (size_t j = 1; j < idx.size(); j++) {
                        if (!is_node(j)) continue;
                        const Pt& A = pts[idx[from]];
                        const Pt& B = pts[idx[j]];
                        if (t_next == 0x7FFFFFFFu) fail(1, "The extract has too many roads for one road file.");
                        const uint32_t t = t_next++;
                        const uint64_t sa = (A.flags & roads::NODE_BARRIER) ? 1 + ((static_cast<uint64_t>(w) << 12) | (static_cast<uint64_t>(A.pos) << 1) | 1u) : 0;
                        const uint64_t sb = (B.flags & roads::NODE_BARRIER) ? 1 + ((static_cast<uint64_t>(w) << 12) | (static_cast<uint64_t>(B.pos) << 1)) : 0;
                        double len = 0;
                        shape.clear();
                        for (size_t q = from + 1; q <= j; q++) {
                            const Pt& P = pts[idx[q - 1]];
                            const Pt& Q = pts[idx[q]];
                            roads::Pos pp{P.lat, P.lon}, qq{Q.lat, Q.lon};
                            len += roads::RoadFile::segment_m(pp, qq);
                            if (q < j) {
                                put_varint(&shape, zig(static_cast<int64_t>(Q.lat) - P.lat));
                                put_varint(&shape, zig(static_cast<int64_t>(Q.lon) - P.lon));
                            }
                        }
                        const double cm = std::floor(len * 100.0 + 0.5);
                        const uint32_t len_cm = cm >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<uint32_t>(cm);
                        const PieceEnd pe{t, A.key, sa, B.key, sb, idx[from], idx[j]};
                        made.push_back(pe);
                        for (int side = 0; side < 2; side++) {
                            const Pt& E = side ? B : A;
                            uint8_t r[38];
                            be64(r, hilbert(E.lat, E.lon));
                            be64(r + 8, E.key);
                            be64(r + 16, side ? sb : sa);
                            be32(r + 24, t);
                            r[28] = static_cast<uint8_t>(side);
                            be32(r + 29, static_cast<uint32_t>(E.lat));
                            be32(r + 33, static_cast<uint32_t>(E.lon));
                            r[37] = E.flags & 0x7F;
                            s_end.add(r, 38);
                        }
                        v.resize(9);
                        be32(v.data(), t);
                        be32(v.data() + 4, len_cm);
                        v[8] = dirs;
                        v.insert(v.end(), shape.begin(), shape.end());
                        s_pce.add(v);
                        from = j;
                    }
                }
                s0 = s1;
            }
            if (made.empty()) continue;
            st_.pieces += made.size();
            uint8_t at[28];
            at[0] = cls;
            at[1] = speed;
            be16(at + 2, flags);
            for (int k = 0; k < 4; k++) be32(at + 4 + 4 * k, sids[k]);
            be32(at + 20, t_first);
            be32(at + 24, t_next - t_first);
            s_attr.add(at, 28);
            // rule I15: this way's restriction members (S_rw: w, via, r, role),
            // read one at a time. A member way must END at the via: the via is
            // its first or last reference and is met nowhere else along the
            // OSM way (a closed way's two ends are one meeting) - or pass it
            // once as a one-way way, which gives exactly one edge for its role
            // and must not be the other member too. Else the relation is left
            // out (S_rbad). The piece ends that meet the via are written.
            while (have_rw && rbe32(irw.data) < w) have_rw = irw.next();
            if (have_rw && rbe32(irw.data) == w) {
                keys.clear();
                for (size_t k = 0; k < pts.size(); k++) keys.push_back({pts[k].key, k});
                std::sort(keys.begin(), keys.end());
                const bool one_way = dirs == 1 || dirs == 2;
                uint32_t through_r = 0xFFFFFFFFu;   // the relation this way last passed the via for
                auto bad = [&](uint32_t r, uint8_t why) {
                    uint8_t x[5];
                    be32(x, r);
                    x[4] = why;
                    s_rbad.add(x, 5);
                };
                for (; have_rw && rbe32(irw.data) == w; have_rw = irw.next()) {
                    const uint64_t via = rbe64(irw.data + 4);
                    const uint32_t r = rbe32(irw.data + 12);
                    const uint8_t role = irw.data[16];
                    auto it = std::lower_bound(keys.begin(), keys.end(), std::make_pair(via, static_cast<size_t>(0)));
                    if (it == keys.end() || it->first != via) {   // it does not meet the via: left out, counted
                        bad(r, SKIP_NOT_AT_VIA);
                        continue;
                    }
                    bool ends = true;
                    size_t meets = 0, mk = 0;
                    for (; it != keys.end() && it->first == via; ++it) {
                        const uint32_t pos = pts[it->second].pos;
                        if (pos != 0 && pos + 1 != nrefs) ends = false;
                        meets++;
                        mk = it->second;
                    }
                    const bool through = !ends && meets == 1 && one_way;
                    if ((!ends && !through) || (through && through_r == r)) {   // (from = to through the via: both roles)
                        bad(r, SKIP_NOT_END);
                        continue;
                    }
                    if (through) through_r = r;
                    for (const PieceEnd& pe : made)
                        for (int side = 0; side < 2; side++) {
                            const size_t k = side ? pe.ib : pe.ia;
                            const size_t want = through ? mk : (side ? pts.size() - 1 : 0);
                            if (k != want || (side ? pe.kb : pe.ka) != via || (side ? pe.sb : pe.sa) != 0) continue;
                            uint8_t x[18];
                            be32(x, pe.t);
                            x[4] = static_cast<uint8_t>(side);
                            be32(x + 5, r);
                            x[9] = role;
                            be32(x + 10, w);
                            be32(x + 14, static_cast<uint32_t>(way_angle(k, side == 0)));
                            s_rend.add(x, 18);
                        }
                }
            }
        }
    }
    sorter_stat(*s_way_);
    sorter_stat(s_wpt);
    sorter_stat(s_rw);
    s_rw.drop();
    s_way_.reset();
    s_end.finish();
    s_pce.finish();
    s_attr.finish();
    s_rend.finish();
    s_rbad.finish();
    if (t_next == 0) fail(3, "There are no roads for cars in this extract.");
    pre.left_hand = st_.cw > st_.ccw;

    // B5: the attributes, deduplicated: ATTRS; S_tattr: t range -> attr id
    Sorter s_tattr(c_, "tattr", 0.05);
    {
        sp.start(0.50, 0.02, s_attr.count());
        Writer wa;
        open_sec(roads::SEC_ATTRS, wa);
        Sorter::Iter it(s_attr, false);
        uint32_t aid = 0;
        uint8_t prev[20];
        bool have_prev = false;
        uint64_t n = 0;
        while (it.next()) {
            sp.at(++n);
            if (!have_prev || std::memcmp(prev, it.data, 20) != 0) {
                if (have_prev) aid++;
                if (aid >= 0x3FFFFFFFu) fail(1, "The extract has too many roads for one road file.");
                const uint8_t* a = it.data;
                uint8_t r[20];
                r[0] = a[0];
                r[1] = a[1];
                r[2] = a[3];   // flags little-endian
                r[3] = a[2];
                for (int k = 0; k < 4; k++) le32(r + 4 + 4 * k, rbe32(a + 4 + 4 * k));
                wa.put(r, 20);
                std::memcpy(prev, it.data, 20);
                have_prev = true;
            }
            uint8_t x[12];
            std::memcpy(x, it.data + 20, 8);
            be32(x + 8, aid);
            s_tattr.add(x, 12);
        }
        wa.close();
        sec[roads::SEC_ATTRS].bytes = wa.total();
        sec[roads::SEC_ATTRS].count = have_prev ? aid + 1ull : 0;
    }
    sorter_stat(s_attr);
    s_tattr.finish();

    // B6: the graph nodes, in Hilbert order: NODE_POS, NODE_FLAGS, NODE_INC;
    // S_tend: (t, side) -> node; S_jn: motorway junctions
    Sorter s_tend(c_, "tend", 0.3), s_jn(c_, "jn", 0.02);
    uint32_t nodes = 0;
    {
        sp.start(0.52, 0.13, s_end.count());
        Writer wp, wf, wi;
        open_sec(roads::SEC_NODE_POS, wp);
        open_sec(roads::SEC_NODE_FLAGS, wf);
        open_sec(roads::SEC_NODE_INC, wi);
        Sorter::Iter it(s_end, false);
        uint8_t prev[24];
        bool have_prev = false;
        uint32_t g = 0, running = 0;
        uint64_t n = 0;
        while (it.next()) {
            sp.at(++n);
            const uint8_t* r = it.data;
            if (!have_prev || std::memcmp(prev, r, 24) != 0) {
                if (have_prev) g++;
                if (g >= 0xFFFFFFF0u) fail(1, "The extract has too many roads for one road file.");
                uint8_t pos[8];
                le32(pos, rbe32(r + 29));
                le32(pos + 4, rbe32(r + 33));
                wp.put(pos, 8);
                wf.u8(r[37]);
                wi.u32(running);
                if (r[37] & roads::NODE_JUNCTION) {
                    uint8_t j[12];
                    std::memcpy(j, r + 8, 8);
                    be32(j + 8, g);
                    s_jn.add(j, 12);
                }
                std::memcpy(prev, r, 24);
                have_prev = true;
            }
            running++;
            uint8_t x[17];
            std::memcpy(x, r + 24, 5);   // t, side
            be32(x + 5, g);
            std::memcpy(x + 9, r + 29, 8);   // lat, lon
            s_tend.add(x, 17);
        }
        nodes = have_prev ? g + 1 : 0;
        wi.u32(running);
        wp.close();
        wf.close();
        wi.close();
        sec[roads::SEC_NODE_POS].bytes = wp.total();
        sec[roads::SEC_NODE_POS].count = nodes;
        sec[roads::SEC_NODE_FLAGS].bytes = wf.total();
        sec[roads::SEC_NODE_FLAGS].count = nodes;
        sec[roads::SEC_NODE_INC].bytes = wi.total();
        sec[roads::SEC_NODE_INC].count = nodes + 1ull;
        pre.nodes = nodes;
    }
    sorter_stat(s_end);
    s_tend.finish();
    s_jn.finish();

    // B7: each piece with its two nodes and attr: S_pfin in the pieces' final
    // order (by their lower node, then upper node, then t)
    Sorter s_pfin(c_, "pfin", 0.5);
    {
        sp.start(0.65, 0.15, s_pce.count());
        Sorter::Iter ip(s_pce, false), ie(s_tend, false), ia(s_tattr, false);
        bool have_a = ia.next();
        uint64_t n = 0;
        while (ip.next()) {
            sp.at(++n);
            const uint32_t t = rbe32(ip.data);
            uint32_t g[2];
            int32_t la[2], lo[2];
            for (int side = 0; side < 2; side++) {
                if (!ie.next() || rbe32(ie.data) != t || ie.data[4] != side)
                    fail(1, "Preparing failed: an internal join went wrong.");
                g[side] = rbe32(ie.data + 5);
                la[side] = s32(rbe32(ie.data + 9));
                lo[side] = s32(rbe32(ie.data + 13));
            }
            while (have_a && rbe32(ia.data) + rbe32(ia.data + 4) <= t) have_a = ia.next();
            if (!have_a || rbe32(ia.data) > t) fail(1, "Preparing failed: an internal join went wrong.");
            const uint32_t aid = rbe32(ia.data + 8);
            v.resize(45);
            be32(v.data(), std::min(g[0], g[1]));
            be32(v.data() + 4, std::max(g[0], g[1]));
            be32(v.data() + 8, t);
            be32(v.data() + 12, g[0]);
            be32(v.data() + 16, g[1]);
            be32(v.data() + 20, static_cast<uint32_t>(la[0]));
            be32(v.data() + 24, static_cast<uint32_t>(lo[0]));
            be32(v.data() + 28, static_cast<uint32_t>(la[1]));
            be32(v.data() + 32, static_cast<uint32_t>(lo[1]));
            std::memcpy(v.data() + 36, ip.data + 4, 5);   // len, dirs
            be32(v.data() + 41, aid);
            v.insert(v.end(), ip.data + 9, ip.data + ip.size);   // shape
            s_pfin.add(v);
        }
    }
    sorter_stat(s_pce);
    sorter_stat(s_tend);
    sorter_stat(s_tattr);
    s_pfin.finish();

    // B8: the pieces in their final order: PIECES, SHAPE_OFF, SHAPE, the
    // R-tree's leaves; S_inc: node -> its pieces; S_tp: t -> p (restrictions)
    Sorter s_inc(c_, "inc", 0.3), s_tp(c_, "tp", 0.1);
    // S_lon: each piece's stretch of longitude (start east of -180, length),
    // for the preamble's box (lon_box below)
    Sorter s_lon(c_, "lon", 0.1);
    const bool want_tp = s_rend.count() > 0;
    Section rt0;
    uint32_t np = 0;
    {
        sp.start(0.80, 0.12, s_pfin.count());
        Writer wpc, wso, wsh, wrt;
        open_sec(roads::SEC_PIECES, wpc);
        open_sec(roads::SEC_SHAPE_OFF, wso);
        open_sec(roads::SEC_SHAPE, wsh);
        const int rt_id = c_.tmp.make();
        rt0.parts.push_back(rt_id);
        wrt.open(&c_.tmp, rt_id);
        Sorter::Iter it(s_pfin, false);
        uint64_t shape_off = 0, len_sum = 0, edges = 0;
        int64_t bmin_lat = INT64_MAX, bmax_lat = INT64_MIN;
        int64_t lmin_lat = 0, lmin_lon = 0, lmax_lat = 0, lmax_lon = 0;
        uint32_t in_leaf = 0;
        uint64_t leaves = 0;
        while (it.next()) {
            sp.at(np + 1ull);
            const uint8_t* r = it.data;
            const uint32_t p = np++;
            const uint32_t ga = rbe32(r + 12), gb = rbe32(r + 16);
            const int32_t alat = s32(rbe32(r + 20)), alon = s32(rbe32(r + 24));
            const int32_t blat = s32(rbe32(r + 28)), blon = s32(rbe32(r + 32));
            const uint32_t len = rbe32(r + 36);
            const uint8_t dirs = r[40];
            const uint32_t aid = rbe32(r + 41);
            uint8_t pc[16];
            le32(pc, ga);
            le32(pc + 4, gb);
            le32(pc + 8, len);
            le32(pc + 12, aid | static_cast<uint32_t>(dirs) << 30);
            wpc.put(pc, 16);
            wso.u32(static_cast<uint32_t>(shape_off));
            const uint32_t shape_len = it.size - 45;
            wsh.put(r + 45, shape_len);
            shape_off += shape_len;
            if (shape_off > 0xFFFFFFFFull) fail(1, "The extract is too large for one road file.");
            len_sum += len;
            edges += (dirs & 1u) + ((dirs >> 1) & 1u);
            // the piece's box: its ends and inner points; one that crosses
            // 180 degrees gets every longitude
            int64_t mnla = std::min(alat, blat), mxla = std::max(alat, blat);
            int64_t mnlo = std::min(alon, blon), mxlo = std::max(alon, blon);
            bool cross = false;
            // the shape unwrapped from a (each step the short way round):
            // the stretch of longitude the piece covers
            int64_t ulo = alon, umin = alon, umax = alon;
            auto step = [&](int64_t d) {
                if (d > 1800000000LL) d -= 3600000000LL;
                else if (d < -1800000000LL) d += 3600000000LL;
                ulo += d;
                umin = std::min(umin, ulo);
                umax = std::max(umax, ulo);
            };
            {
                const uint8_t* q = r + 45;
                const uint8_t* e = r + it.size;
                int64_t la = alat, lo = alon;
                while (q < e) {
                    uint64_t d[2];
                    for (int k = 0; k < 2; k++) {
                        uint64_t x = 0;
                        int sh = 0;
                        for (;;) {
                            const uint8_t b = *q++;
                            x |= static_cast<uint64_t>(b & 0x7f) << sh;
                            if (!(b & 0x80)) break;
                            sh += 7;
                        }
                        d[k] = x;
                    }
                    const int64_t dla = static_cast<int64_t>(d[0] >> 1) ^ -static_cast<int64_t>(d[0] & 1);
                    const int64_t dlo = static_cast<int64_t>(d[1] >> 1) ^ -static_cast<int64_t>(d[1] & 1);
                    if (dlo > 1800000000LL || dlo < -1800000000LL) cross = true;
                    la += dla;
                    lo += dlo;
                    step(dlo);
                    mnla = std::min(mnla, la);
                    mxla = std::max(mxla, la);
                    mnlo = std::min(mnlo, lo);
                    mxlo = std::max(mxlo, lo);
                }
                const int64_t dlo = static_cast<int64_t>(blon) - lo;
                if (dlo > 1800000000LL || dlo < -1800000000LL) cross = true;
                step(dlo);
            }
            bmin_lat = std::min(bmin_lat, mnla);
            bmax_lat = std::max(bmax_lat, mxla);
            {
                const int64_t C = 3600000000LL;
                const int64_t start = ((umin + 1800000000LL) % C + C) % C;
                const int64_t span = std::min<int64_t>(umax - umin, C);
                uint8_t x[8];
                be32(x, static_cast<uint32_t>(start));
                be32(x + 4, static_cast<uint32_t>(span));
                s_lon.add(x, 8);
            }
            if (cross) {
                mnlo = -1800000000LL;
                mxlo = 1800000000LL;
            }
            if (in_leaf == 0) {
                lmin_lat = mnla;
                lmax_lat = mxla;
                lmin_lon = mnlo;
                lmax_lon = mxlo;
            } else {
                lmin_lat = std::min(lmin_lat, mnla);
                lmax_lat = std::max(lmax_lat, mxla);
                lmin_lon = std::min(lmin_lon, mnlo);
                lmax_lon = std::max(lmax_lon, mxlo);
            }
            if (++in_leaf == roads::RTREE_FANOUT) {
                uint8_t bx[16];
                le32(bx, static_cast<uint32_t>(lmin_lat));
                le32(bx + 4, static_cast<uint32_t>(lmin_lon));
                le32(bx + 8, static_cast<uint32_t>(lmax_lat));
                le32(bx + 12, static_cast<uint32_t>(lmax_lon));
                wrt.put(bx, 16);
                leaves++;
                in_leaf = 0;
            }
            for (int side = 0; side < 2; side++) {
                uint8_t x[9];
                be32(x, side ? gb : ga);
                be32(x + 4, p);
                x[8] = static_cast<uint8_t>(side);
                s_inc.add(x, 9);
            }
            if (want_tp) {
                uint8_t x[17];
                std::memcpy(x, r + 8, 4);   // t
                be32(x + 4, p);
                be32(x + 8, ga);
                be32(x + 12, gb);
                x[16] = dirs;
                s_tp.add(x, 17);
            }
        }
        if (in_leaf) {
            uint8_t bx[16];
            le32(bx, static_cast<uint32_t>(lmin_lat));
            le32(bx + 4, static_cast<uint32_t>(lmin_lon));
            le32(bx + 8, static_cast<uint32_t>(lmax_lat));
            le32(bx + 12, static_cast<uint32_t>(lmax_lon));
            wrt.put(bx, 16);
            leaves++;
        }
        wso.u32(static_cast<uint32_t>(shape_off));
        wpc.close();
        wso.close();
        wsh.close();
        wrt.close();
        rt0.bytes = wrt.total();
        rt0.count = leaves;
        sec[roads::SEC_PIECES].bytes = wpc.total();
        sec[roads::SEC_PIECES].count = np;
        sec[roads::SEC_SHAPE_OFF].bytes = wso.total();
        sec[roads::SEC_SHAPE_OFF].count = np + 1ull;
        sec[roads::SEC_SHAPE].bytes = shape_off;
        sec[roads::SEC_SHAPE].count = shape_off;
        pre.edges = edges;
        pre.metres = (len_sum + 50) / 100;
        pre.min_lat_e7 = static_cast<int32_t>(bmin_lat);
        pre.max_lat_e7 = static_cast<int32_t>(bmax_lat);
    }
    s_lon.finish();
    lon_box(s_lon, &pre.min_lon_e7, &pre.max_lon_e7);
    sorter_stat(s_lon);
    sorter_stat(s_pfin);
    s_inc.finish();
    s_tp.finish();

    // B9: INC from S_inc
    {
        sp.start(0.92, 0.04, s_inc.count());
        Writer w;
        open_sec(roads::SEC_INC, w);
        Sorter::Iter it(s_inc, false);
        uint64_t n = 0;
        while (it.next()) {
            sp.at(++n);
            w.u32(rbe32(it.data + 4) * 2 + it.data[8]);
        }
        w.close();
        sec[roads::SEC_INC].bytes = w.total();
        sec[roads::SEC_INC].count = n;
        if (n != 2ull * np) fail(1, "Preparing failed: an internal join went wrong.");
    }
    sorter_stat(s_inc);

    // B10: turn restrictions: S_rr (r, role, p, side, g, dirs, w, angle) ->
    // S_restr, relation by relation (S_rel drives: a relation left out by
    // rule I15 (a) may have no S_rr record at all)
    Sorter s_restr(c_, "restr", 0.1);
    if (s_rel_->count()) {
        sp.start(0.96, 0.02, s_rel_->count());
        Sorter s_rr(c_, "rr", 0.1);
        {
            Sorter::Iter ir(s_rend, false), ip(s_tp, false);
            bool have_p = ip.next();
            while (ir.next()) {
                const uint32_t t = rbe32(ir.data);
                while (have_p && rbe32(ip.data) < t) have_p = ip.next();
                if (!have_p || rbe32(ip.data) != t) fail(1, "Preparing failed: an internal join went wrong.");
                const uint8_t side = ir.data[4];
                uint8_t x[23];
                std::memcpy(x, ir.data + 5, 5);   // r, role
                std::memcpy(x + 5, ip.data + 4, 4);   // p
                x[9] = side;
                std::memcpy(x + 10, ip.data + (side ? 12 : 8), 4);   // the via's graph node
                x[14] = ip.data[16];   // dirs
                std::memcpy(x + 15, ir.data + 10, 8);   // w, angle
                s_rr.add(x, 23);
            }
        }
        sorter_stat(s_rend);
        sorter_stat(s_tp);
        s_rend.drop();
        s_tp.drop();
        Sorter::Iter ir(s_rr, false), ik(*s_rel_, false), ib(s_rbad, false);
        bool have = ir.next(), have_b = ib.next();
        struct End {
            uint32_t e, w;
            int32_t angle;
        };
        std::vector<End> froms, tos;   // at most 2 x MAX_MEMBERS each
        const bool stat = std::getenv("KRAKEN_ROADS_STATS") != nullptr;
        uint64_t nk = 0;
        while (ik.next()) {
            sp.at(++nk);
            const uint32_t r = rbe32(ik.data);
            const uint32_t kind = rbe32(ik.data + 4);
            froms.clear();
            tos.clear();
            uint32_t g = 0;
            bool same_g = true, first = true;
            while (have && rbe32(ir.data) < r) have = ir.next();
            for (; have && rbe32(ir.data) == r; have = ir.next()) {
                const uint8_t role = ir.data[4];
                const uint32_t p = rbe32(ir.data + 5);
                const uint8_t side = ir.data[9];
                const uint32_t gg = rbe32(ir.data + 10);
                const uint8_t dirs = ir.data[14];
                const uint32_t w = rbe32(ir.data + 15);
                const int32_t angle = s32(rbe32(ir.data + 19));
                if (first) g = gg;
                else if (gg != g) same_g = false;
                first = false;
                if (froms.size() + tos.size() >= 4 * MAX_MEMBERS) continue;   // not reached: at most 2 ends a member
                if (role == 0) {   // from: the edge arriving at the via
                    const uint32_t dir = side ? 0u : 1u;
                    if (dirs & (1u << dir)) froms.push_back(End{p * 2 + dir, w, angle});
                } else {           // to: the edge leaving the via
                    const uint32_t dir = side ? 1u : 0u;
                    if (dirs & (1u << dir)) tos.push_back(End{p * 2 + dir, w, angle});
                }
            }
            // rule I15 (a) - (c): left out and counted
            uint8_t why = 0;
            int64_t turn_seen = 0;   // (b): the turn that is not a U-turn, millidegrees (for the stat line)
            // S_rbad: (a) leaves it out; a member way away from the via is
            // ignored as before, and counted only if the relation is then
            // left without a from or a to edge
            uint8_t hard = 0;
            bool away = false;
            while (have_b && rbe32(ib.data) < r) have_b = ib.next();
            for (; have_b && rbe32(ib.data) == r; have_b = ib.next()) {
                if (ib.data[4] == SKIP_NOT_AT_VIA) away = true;
                else if (!hard) hard = ib.data[4];
            }
            if (hard) {
                why = hard;
            } else {
                if (!same_g || froms.empty() || tos.empty()) {   // its members are not all there
                    if (!away) continue;
                    why = SKIP_NOT_AT_VIA;
                } else if (static_cast<uint64_t>(froms.size()) * tos.size() > MAX_RESTR_PAIRS) {
                    why = SKIP_PAIRS;
                } else if (kind == roads::TURN_U_TURN) {
                    // no_u_turn between two ways: the turn from arriving on
                    // the from way to leaving on the to way (each way's angle
                    // points from the via into it)
                    for (const End& f : froms)
                        for (const End& t : tos) {
                            if (f.w == t.w || f.angle == NO_ANGLE || t.angle == NO_ANGLE) continue;
                            int64_t turn = (static_cast<int64_t>(t.angle) - f.angle - 180000) % 360000;
                            if (turn > 180000) turn -= 360000;
                            else if (turn <= -180000) turn += 360000;
                            if (turn < 90000 && turn > -90000) {
                                why = SKIP_NOT_U_TURN;
                                turn_seen = turn;
                            }
                        }
                }
            }
            if (why) {
                restr_skipped[why]++;
                if (stat)
                    std::printf("stat restr_skipped %lld %s %.1f\n", static_cast<long long>(rbe64(ik.data + 16) ^ (1ull << 63)),
                                SKIP_WHY[why], static_cast<double>(turn_seen) / 1000.0);
                continue;
            }
            // A u-turn from a way back onto itself is only the turn back
            // along the same piece; any other kind never names the turn back
            // along the same piece.
            const bool u_turn = (kind & 0xFF) == roads::TURN_U_TURN;
            bool same_way = false;
            for (const End& f : froms)
                for (const End& t : tos)
                    if (f.w == t.w) same_way = true;
            uint32_t pairs = 0;
            for (const End& f : froms)
                for (const End& t : tos) {
                    const bool back = t.e == (f.e ^ 1u);
                    if (u_turn && same_way ? !back : (!u_turn && back)) continue;
                    pairs++;
                    uint8_t x[16];
                    be32(x, g);
                    be32(x + 4, f.e);
                    be32(x + 8, t.e);
                    be32(x + 12, kind);
                    s_restr.add(x, 16);
                }
            if (pairs) restr_kept_++;
        }
        sorter_stat(s_rr);
    }
    sorter_stat(s_rbad);
    sorter_stat(*s_rel_);
    s_rel_.reset();
    {
        Writer w;
        open_sec(roads::SEC_RESTR, w);
        Sorter::Iter it(s_restr, true);
        uint64_t n = 0;
        // NODE_RESTRICTIONS on their via nodes: patched in place, in node
        // order, as the entries come (nothing held per node)
        struct Patch {
            std::FILE* f = nullptr;
            ~Patch() {
                if (f) std::fclose(f);
            }
        } patch;
        bool have_g = false;
        uint32_t last_g = 0;
        while (it.next()) {
            uint8_t x[16];
            for (int k = 0; k < 4; k++) le32(x + 4 * k, rbe32(it.data + 4 * k));
            w.put(x, 16);
            const uint32_t g = rbe32(it.data);
            n++;
            if (have_g && g == last_g) continue;
            have_g = true;
            last_g = g;
            if (!patch.f) {
                patch.f = open_file(c_.tmp.path(sec[roads::SEC_NODE_FLAGS].parts[0]), "r+b");
                if (!patch.f) io_fail(errno, "open a work file");
            }
            std::FILE* f = patch.f;
            uint8_t b = 0;
#ifdef _WIN32
            const bool ok = _fseeki64(f, g, SEEK_SET) == 0 && std::fread(&b, 1, 1, f) == 1 && _fseeki64(f, g, SEEK_SET) == 0;
#else
            const bool ok = fseeko(f, static_cast<off_t>(g), SEEK_SET) == 0 && std::fread(&b, 1, 1, f) == 1 &&
                            fseeko(f, static_cast<off_t>(g), SEEK_SET) == 0;
#endif
            b |= roads::NODE_RESTRICTIONS;
            if (!ok || std::fwrite(&b, 1, 1, f) != 1) io_fail(errno ? errno : EIO, "patch a work file");
        }
        w.close();
        sec[roads::SEC_RESTR].bytes = w.total();
        sec[roads::SEC_RESTR].count = n;
        pre.restrictions = restr_kept_;
        if (patch.f) {
            std::FILE* f = patch.f;
            patch.f = nullptr;
            if (std::fclose(f) != 0) io_fail(errno, "patch a work file");
        }
    }
    sorter_stat(s_restr);

    // B11: motorway junctions' ref / name: S_jn (key -> g) x S_own (kind 1)
    {
        Sorter s_junc(c_, "junc", 0.05);
        {
            Sorter::Iter ij(s_jn, false), io(s_own, false);
            bool have_o = io.next();
            while (ij.next()) {
                const uint64_t key = rbe64(ij.data);
                while (have_o && (io.data[0] < 1 || (io.data[0] == 1 && rbe64(io.data + 1) < key))) have_o = io.next();
                while (have_o && io.data[0] == 1 && rbe64(io.data + 1) == key) {
                    uint8_t x[9];
                    std::memcpy(x, ij.data + 8, 4);   // g
                    x[4] = io.data[9];                // slot
                    std::memcpy(x + 5, io.data + 10, 4);
                    s_junc.add(x, 9);
                    have_o = io.next();
                }
            }
        }
        Writer w;
        open_sec(roads::SEC_JUNCTIONS, w);
        Sorter::Iter it(s_junc, true);
        bool have = it.next();
        uint64_t n = 0;
        while (have) {
            const uint32_t g = rbe32(it.data);
            uint32_t ref = 0, name = 0;
            for (; have && rbe32(it.data) == g; have = it.next()) {
                if (it.data[4] == 0) ref = rbe32(it.data + 5);
                else if (it.data[4] == 1) name = rbe32(it.data + 5);
            }
            w.u32(g);
            w.u32(ref);
            w.u32(name);
            n++;
        }
        w.close();
        sec[roads::SEC_JUNCTIONS].bytes = w.total();
        sec[roads::SEC_JUNCTIONS].count = n;
        sorter_stat(s_junc);
    }
    sorter_stat(s_jn);
    sorter_stat(s_own);

    // B12: the R-tree's upper levels from its leaves
    {
        Section& rt = sec[roads::SEC_RTREE];
        rt.parts = rt0.parts;
        rt.bytes = rt0.bytes;
        rt.count = rt0.count;
        uint64_t level_n = rt0.count;
        int level_file = rt0.parts[0];
        while (level_n > 1) {
            Reader rd;
            rd.open(c_.tmp.path(level_file), 256 * 1024);
            const int id = c_.tmp.make();
            Writer w;
            w.open(&c_.tmp, id);
            uint64_t made = 0;
            for (uint64_t i = 0; i < level_n; i += roads::RTREE_FANOUT) {
                int32_t b[4] = {0, 0, 0, 0};
                const uint64_t k = std::min<uint64_t>(roads::RTREE_FANOUT, level_n - i);
                for (uint64_t j = 0; j < k; j++) {
                    uint8_t x[16];
                    if (rd.read(x, 16) != 16) fail(1, "Preparing failed: a work file is damaged.");
                    const int32_t c[4] = {s32(rle32(x)), s32(rle32(x + 4)), s32(rle32(x + 8)), s32(rle32(x + 12))};
                    if (j == 0) std::memcpy(b, c, sizeof b);
                    else {
                        b[0] = std::min(b[0], c[0]);
                        b[1] = std::min(b[1], c[1]);
                        b[2] = std::max(b[2], c[2]);
                        b[3] = std::max(b[3], c[3]);
                    }
                }
                uint8_t x[16];
                for (int q = 0; q < 4; q++) le32(x + 4 * q, static_cast<uint32_t>(b[q]));
                w.put(x, 16);
                made++;
            }
            w.close();
            rt.parts.push_back(id);
            rt.bytes += w.total();
            rt.count += made;
            level_n = made;
            level_file = id;
        }
    }
    pr_.set(2, 1.0);
}

// ---------------------------------------------------------------- the end

std::string done_json(const roads::Preamble& p, uint64_t via_way_skipped, uint64_t restr_skipped) {
    char b[768];
    std::snprintf(b, sizeof b,
                  "{\"version\":%u,\"bytes\":%llu,\"nodes\":%llu,\"edges\":%llu,\"km\":%.1f,\"names\":%llu,"
                  "\"restrictions\":%llu,\"osm_time\":%lld,\"bbox\":[%.7f,%.7f,%.7f,%.7f],\"left\":%s,"
                  "\"via_way_skipped\":%llu,\"restr_skipped\":%llu}",
                  p.version, static_cast<unsigned long long>(p.file_bytes), static_cast<unsigned long long>(p.nodes),
                  static_cast<unsigned long long>(p.edges), static_cast<double>(p.metres) / 1000.0,
                  static_cast<unsigned long long>(p.names), static_cast<unsigned long long>(p.restrictions),
                  static_cast<long long>(p.osm_time_s), p.min_lat_e7 / 1e7, p.min_lon_e7 / 1e7, p.max_lat_e7 / 1e7,
                  p.max_lon_e7 / 1e7, p.left_hand ? "true" : "false", static_cast<unsigned long long>(via_way_skipped),
                  static_cast<unsigned long long>(restr_skipped));
    return b;
}

// rule I2: the lowest CPU and I/O priority there is
void lower_priority() {
#ifdef _WIN32
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    SetPriorityClass(GetCurrentProcess(), PROCESS_MODE_BACKGROUND_BEGIN);   // also very low I/O priority
#else
    setpriority(PRIO_PROCESS, 0, 19);
#if defined(__linux__) && defined(SYS_ioprio_set)
    // IOPRIO_WHO_PROCESS 1, IOPRIO_CLASS_IDLE 3 (<< 13)
    syscall(SYS_ioprio_set, 1, 0, 3 << 13);
#elif defined(__APPLE__)
    setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_THROTTLE);
#endif
#endif
}

bool parse_u64(const char* s, uint64_t* out) {
    if (!s || !*s) return false;
    uint64_t v = 0;
    for (const char* p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        if (v > (UINT64_MAX - 9) / 10) return false;
        v = v * 10 + static_cast<uint64_t>(*p - '0');
    }
    *out = v;
    return true;
}

void write_output(const Options& o, Import& im, Ctx& c, Progress& pr, Stats& st) {
    // offsets: the preamble, the table, the sections 8-aligned
    uint64_t at = roads::SECTIONS_AT;
    uint64_t off[roads::SECTION_COUNT];
    for (uint32_t i = 0; i < roads::SECTION_COUNT; i++) {
        at = (at + 7) & ~7ull;
        off[i] = at;
        at += im.sec[i].bytes;
        st.sec_bytes[i] = im.sec[i].bytes;
    }
    const uint64_t total = (at + 7) & ~7ull;
    roads::Preamble& p = im.pre;
    p.file_bytes = total;
    p.created_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
    p.name = o.name;
    uint8_t pre[roads::PREAMBLE_BYTES];
    roads::preamble_encode(p, pre);
    uint8_t tab[roads::SECTION_TABLE_BYTES];
    std::memset(tab, 0, sizeof tab);
    le32(tab, roads::SECTION_MAGIC);
    le32(tab + 4, roads::SECTION_COUNT);
    for (uint32_t i = 0; i < roads::SECTION_COUNT; i++) {
        le64(tab + 8 + 24 * i, off[i]);
        le64(tab + 16 + 24 * i, im.sec[i].bytes);
        le64(tab + 24 + 24 * i, im.sec[i].count);
    }
    const uint32_t crc_at = static_cast<uint32_t>(roads::SECTION_TABLE_BYTES - 8);
    le32(tab + crc_at, static_cast<uint32_t>(crc32(crc32(0L, Z_NULL, 0), tab, crc_at)));

    const std::string part = o.out + ".tmp";
    Writer w;
    w.open_path(part, 1 * MiB);
    w.put(pre, sizeof pre);
    w.put(tab, sizeof tab);
    std::unique_ptr<uint8_t[]> buf(new uint8_t[1 * MiB]);
    static const uint8_t zero[8] = {0};
    uint64_t written = roads::SECTIONS_AT;
    for (uint32_t i = 0; i < roads::SECTION_COUNT; i++) {
        if (written < off[i]) {
            w.put(zero, static_cast<size_t>(off[i] - written));
            written = off[i];
        }
        for (int id : im.sec[i].parts) {
            Reader rd;
            rd.open(c.tmp.path(id), 1 * MiB);
            size_t n;
            while ((n = rd.read(buf.get(), 1 * MiB)) > 0) {
                check_stop();
                w.put(buf.get(), n);
                written += n;
                pr.set(3, static_cast<double>(written) / static_cast<double>(total));
            }
        }
    }
    if (written < total) w.put(zero, static_cast<size_t>(total - written));
    if (w.total() != total) fail(1, "Preparing failed: the road file came out the wrong size.");
    w.close(true);
    c.tmp.remove_all();
    check_stop();
    if (fs_replace(part, o.out) != 0) io_fail(errno, "rename the road file");
    fs_fsync_dir(dir_of(o.out));
    pr.set(3, 1.0);
}

}   // namespace

int roads_import_main(int argc, char** argv) {
    using Clock = std::chrono::steady_clock;
    const auto t_start = Clock::now();
    lower_priority();
#if defined(__GLIBC__)
    // big blocks straight from the OS and back to it when freed: resident
    // memory follows the budget, not the heap's high-water mark
    mallopt(M_MMAP_THRESHOLD, 1024 * 1024);
    mallopt(M_TRIM_THRESHOLD, 4 * 1024 * 1024);
    mallopt(M_ARENA_MAX, 1);
#endif
    platform::install_stop_handler(on_stop);
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);   // a closed stdout: the writes fail, the import goes on
    std::signal(SIGXFSZ, SIG_IGN);   // a file-size limit: the write fails (exit 4)
#endif
    Options o;
    Ctx c;
    Stats st;
    bool out_named = false;
    auto finish_fail = [&](int code, const std::string& sentence, const std::string& detail) {
        c.tmp.remove_all();
        if (out_named) {
            remove_file(o.out + ".tmp");
            remove_file(o.out);
        }
        if (!detail.empty()) std::fprintf(stderr, "roads import: %s\n", detail.c_str());
        std::printf("error %s\n", sentence.c_str());
        std::fflush(stdout);
        return code;
    };
    try {
        if (argc < 4) fail(1, "Usage: --roads-import <in.osm.pbf> <out file> [--name <text>] [--mem-mb <n>] [--tmp <dir>] [--threads <n>] [--stop-with-parent]");
        o.in = argv[2];
        o.out = argv[3];
        if (o.in.empty() || o.out.empty()) fail(1, "Preparing failed: no file named.");
        for (int i = 4; i < argc; i++) {
            const std::string a = argv[i];
            if (a == "--stop-with-parent") { stop_with_parent(); continue; }
            if (i + 1 >= argc) fail(1, "Preparing failed: " + a + " needs a value.");
            const char* v = argv[++i];
            uint64_t n = 0;
            if (a == "--name") o.name = v;
            else if (a == "--tmp") o.tmp = v;
            else if (a == "--mem-mb") {
                if (!parse_u64(v, &n) || n < 64) fail(1, "Preparing failed: --mem-mb must be at least 64.");
                o.mem_mb = std::min<uint64_t>(n, 1u << 20);
            } else if (a == "--threads") {
                if (!parse_u64(v, &n) || n < 1 || n > 256) fail(1, "Preparing failed: --threads must be 1 to 256.");
                o.threads = static_cast<int>(n);   // one thread in this version
            } else {
                fail(1, "Preparing failed: unknown option " + a + ".");
            }
        }
        out_named = true;
        if (o.tmp.empty()) o.tmp = dir_of(o.out);
        if (!is_dir(o.tmp) && !make_dir(o.tmp)) fail(1, "Preparing failed: the work folder can't be made.", o.tmp);
        c.tmp.dir = o.tmp;
        // the budget: what grows with the extract gets mem-mb less 32 MiB; the
        // blob being read (at most 32 MiB + its string index) and the program
        // itself live in the rest and in rule I6's 64 MiB above it
        c.pool.limit = o.mem_mb * MiB - 32 * MiB;
        Progress pr;
        std::unique_ptr<Import> im(new Import(o, c, pr, st));
        try {
            im->run(true);
        } catch (const NeedSlowPath&) {
            st.slow_restart = true;
            im.reset();
            c.tmp.remove_all();
            im.reset(new Import(o, c, pr, st));
            im->run(false);
        }
        const auto tw = Clock::now();
        pr.set(3, 0);
        write_output(o, *im, c, pr, st);
        st.t_write = std::chrono::duration<double>(Clock::now() - tw).count();
        if (std::getenv("KRAKEN_ROADS_STATS")) {
            std::printf("stat seconds scan=%.2f nodes=%.2f build=%.2f write=%.2f total=%.2f\n", st.t_scan, st.t_nodes,
                        st.t_build, st.t_write, std::chrono::duration<double>(Clock::now() - t_start).count());
            std::printf("stat path=%s restart=%d blobs=%llu road_ways=%llu long_ways=%llu restr_rel=%llu "
                        "nodes_seen=%llu nodes_bloom=%llu pieces=%llu roundabouts_cw=%llu ccw=%llu\n",
                        st.fast ? "fast" : "slow", st.slow_restart ? 1 : 0, static_cast<unsigned long long>(st.blobs),
                        static_cast<unsigned long long>(st.ways_road), static_cast<unsigned long long>(st.ways_long),
                        static_cast<unsigned long long>(st.restr_rel), static_cast<unsigned long long>(st.nodes_seen),
                        static_cast<unsigned long long>(st.nodes_bloom), static_cast<unsigned long long>(st.pieces),
                        static_cast<unsigned long long>(st.cw), static_cast<unsigned long long>(st.ccw));
            std::printf("stat memory pool_limit=%llu pool_peak=%llu tmp_peak=%lld tmp_limit=%lld\n",
                        static_cast<unsigned long long>(c.pool.limit), static_cast<unsigned long long>(c.pool.peak),
                        static_cast<long long>(c.tmp.bytes_peak), static_cast<long long>(c.tmp.limit));
            std::printf("stat refs found=%llu missing=%llu restr_skipped not_end=%llu not_u_turn=%llu pairs=%llu not_at_via=%llu members=%llu\n",
                        static_cast<unsigned long long>(st.refs_found), static_cast<unsigned long long>(st.refs_missing),
                        static_cast<unsigned long long>(im->restr_skipped[SKIP_NOT_END]),
                        static_cast<unsigned long long>(im->restr_skipped[SKIP_NOT_U_TURN]),
                        static_cast<unsigned long long>(im->restr_skipped[SKIP_PAIRS]),
                        static_cast<unsigned long long>(im->restr_skipped[SKIP_NOT_AT_VIA]),
                        static_cast<unsigned long long>(im->restr_skipped[SKIP_MEMBERS]));
            std::printf("stat sections");
            for (uint32_t i = 0; i < roads::SECTION_COUNT; i++)
                std::printf(" %u=%llu", i, static_cast<unsigned long long>(st.sec_bytes[i]));
            std::printf("\n");
            for (const std::string& s : st.sorter_lines) std::printf("stat sorter %s\n", s.c_str());
        }
        pr.finish();
        std::printf("done %s\n", done_json(im->pre, im->via_way_skipped, im->restr_skipped_total()).c_str());
        std::fflush(stdout);
        return 0;
    } catch (const Fail& f) {
        return finish_fail(f.code, f.sentence, f.detail);
    } catch (const osmpbf::Damaged& d) {
        return finish_fail(2, d.what(), "");
    } catch (const osmpbf::ReadError& e) {
        return finish_fail(1, "Preparing failed: the extract could not be read.", e.what());
    } catch (const std::bad_alloc&) {
        return finish_fail(1, "Preparing failed: not enough memory - close other programs and try again.", "out of memory");
    } catch (const std::exception& e) {
        return finish_fail(1, "Preparing failed.", e.what());
    }
}
