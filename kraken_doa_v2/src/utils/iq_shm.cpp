// See iq_shm.hpp. Identical in kraken_doa_v2/src/utils/ and
// heimdall_v2/src/core/ except for the #include line below.
#include "utils/iq_shm.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace iqshm {

namespace {
constexpr uint32_t RING_MAGIC = 0x4B534D31;   // "KSM1"
constexpr size_t SLOTS_AT = 16384;                // slots start here (Apple silicon's page size)
constexpr uint32_t MAX_SLOTS = 1024;
constexpr uint32_t MAX_SLOT_BYTES = 16u << 20;

bool sane(const Offer& o) {
    return o.slots >= 2 && o.slots <= MAX_SLOTS && o.slot_bytes >= 2 && o.slot_bytes <= MAX_SLOT_BYTES;
}

std::string random_name() {
    std::random_device rd;
    char b[NAME_BYTES];
#ifdef _WIN32
    std::snprintf(b, sizeof b, "Local\\kriq-%08x%08x", rd(), rd());
#else
    std::snprintf(b, sizeof b, "/kriq-%08x%08x", rd(), rd());   // macOS: at most 31 characters
#endif
    return b;
}

// only a name random_name() makes is ever opened
bool our_name(const std::string& n) {
#ifdef _WIN32
    const std::string prefix = "Local\\kriq-";
#else
    const std::string prefix = "/kriq-";
#endif
    return n.size() == prefix.size() + 16 && n.compare(0, prefix.size(), prefix) == 0 &&
           n.find_first_not_of("0123456789abcdef", prefix.size()) == std::string::npos;
}

std::string sys_error(const char* what) {
#ifdef _WIN32
    return std::string(what) + ": error " + std::to_string(GetLastError());
#else
    return std::string(what) + ": " + std::strerror(errno);
#endif
}
}  // namespace

// The two positions on cache lines of their own; the slots follow at SLOTS_AT
struct Ring::Shared {
    uint32_t magic, version, slots, slot_bytes;
    alignas(64) std::atomic<uint64_t> written;   // packets published, by heimdall
    alignas(64) std::atomic<uint64_t> done;      // packets the client is done with
};
static_assert(std::atomic<uint64_t>::is_always_lock_free, "shared between processes");

bool enabled() {
    const char* e = std::getenv("KRAKEN_IQ_SHM");
    return !(e && std::strcmp(e, "0") == 0);
}

void put_be32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}
uint32_t get_be32(const uint8_t* p) {
    return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
}
void put_be64(uint8_t* p, uint64_t v) {
    put_be32(p, static_cast<uint32_t>(v >> 32));
    put_be32(p + 4, static_cast<uint32_t>(v));
}
uint64_t get_be64(const uint8_t* p) { return (uint64_t{get_be32(p)} << 32) | get_be32(p + 4); }

void write_client_msg(uint8_t out[CLIENT_MSG_BYTES], uint32_t msg) {
    put_be32(out, msg);
    put_be32(out + 4, VERSION);
}

void write_offer(uint8_t out[OFFER_BYTES], const Offer& o) {
    std::memset(out, 0, OFFER_BYTES);
    put_be32(out, MSG_OFFER);
    put_be32(out + 4, VERSION);
    put_be32(out + 8, o.slots);
    put_be32(out + 12, o.slot_bytes);
    std::memcpy(out + 16, o.name.data(), std::min(o.name.size(), NAME_BYTES - 1));
}

bool read_offer(const uint8_t in[OFFER_BYTES], Offer& o) {
    if (get_be32(in) != MSG_OFFER || get_be32(in + 4) != VERSION) return false;
    o.slots = get_be32(in + 8);
    o.slot_bytes = get_be32(in + 12);
    const char* n = reinterpret_cast<const char*>(in + 16);
    o.name.assign(n, strnlen(n, NAME_BYTES));
    return sane(o) && our_name(o.name);
}

// Maps the opened object; the handle is the caller's
bool Ring::map(intptr_t handle, bool fresh, std::string& err) {
    void* p = nullptr;
#ifdef _WIN32
    p = MapViewOfFile(reinterpret_cast<HANDLE>(handle), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, bytes_);
    if (!p) { err = sys_error("MapViewOfFile"); return false; }
#else
    p = mmap(nullptr, bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, static_cast<int>(handle), 0);
    if (p == MAP_FAILED) { err = sys_error("mmap"); return false; }
#endif
    if (fresh) {
        shared_ = new (p) Shared{};
        shared_->version = VERSION;
        shared_->slots = offer_.slots;
        shared_->slot_bytes = offer_.slot_bytes;
        shared_->magic = RING_MAGIC;
        return true;
    }
    shared_ = static_cast<Shared*>(p);
    if (shared_->magic != RING_MAGIC || shared_->version != VERSION ||
        shared_->slots != offer_.slots || shared_->slot_bytes != offer_.slot_bytes) {
        err = "not the ring that was offered";
        return false;   // (the destructor unmaps)
    }
    return true;
}

std::unique_ptr<Ring> Ring::create(uint32_t slots, uint32_t slot_bytes, std::string& err) {
    std::unique_ptr<Ring> r(new Ring());
    r->offer_.slots = slots;
    r->offer_.slot_bytes = slot_bytes;
    if (!sane(r->offer_)) { err = "bad ring size"; return nullptr; }
    r->bytes_ = SLOTS_AT + size_t{slots} * slot_bytes;
    r->offer_.name = random_name();
#ifdef _WIN32
    const uint64_t n = r->bytes_;
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(n >> 32),
                                  static_cast<DWORD>(n), r->offer_.name.c_str());
    if (!h) { err = sys_error("CreateFileMapping"); return nullptr; }
    r->win_mapping_ = h;
    if (GetLastError() == ERROR_ALREADY_EXISTS) { err = "the name is taken"; return nullptr; }
    if (!r->map(reinterpret_cast<intptr_t>(h), true, err)) return nullptr;
#else
    const int fd = shm_open(r->offer_.name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) { err = sys_error("shm_open"); return nullptr; }
    r->named_ = true;
    bool ok = ftruncate(fd, static_cast<off_t>(r->bytes_)) == 0;
    if (!ok) err = sys_error("ftruncate");
#ifdef __linux__
    // ftruncate alone reserves nothing: a write into a full /dev/shm is a SIGBUS
    if (ok) {
        const int e = posix_fallocate(fd, 0, static_cast<off_t>(r->bytes_));
        if (e != 0) { err = std::string("no room in /dev/shm: ") + std::strerror(e); ok = false; }
    }
#endif
    ok = ok && r->map(fd, true, err);
    ::close(fd);
    if (!ok) return nullptr;
#endif
    return r;
}

std::unique_ptr<Ring> Ring::open(const Offer& o, std::string& err) {
    if (!sane(o) || !our_name(o.name)) { err = "bad offer"; return nullptr; }
    std::unique_ptr<Ring> r(new Ring());
    r->offer_ = o;
    r->bytes_ = SLOTS_AT + size_t{o.slots} * o.slot_bytes;
#ifdef _WIN32
    HANDLE h = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, o.name.c_str());
    if (!h) { err = sys_error("OpenFileMapping"); return nullptr; }
    r->win_mapping_ = h;
    if (!r->map(reinterpret_cast<intptr_t>(h), false, err)) return nullptr;
#else
    const int fd = shm_open(o.name.c_str(), O_RDWR, 0);
    if (fd < 0) { err = sys_error("shm_open"); return nullptr; }
    struct stat st{};
    // (a shorter object would be a SIGBUS at the first read past its end)
    bool ok = fstat(fd, &st) == 0 && static_cast<uint64_t>(st.st_size) >= r->bytes_;
    if (!ok) err = "the ring is too short";
    ok = ok && r->map(fd, false, err);
    ::close(fd);
    if (!ok) return nullptr;
#endif
    return r;
}

Ring::~Ring() {
    unlink();
#ifdef _WIN32
    if (shared_) UnmapViewOfFile(shared_);
    if (win_mapping_) CloseHandle(static_cast<HANDLE>(win_mapping_));
#else
    if (shared_) munmap(static_cast<void*>(shared_), bytes_);
#endif
}

void Ring::unlink() {
#ifndef _WIN32
    if (named_) shm_unlink(offer_.name.c_str());
#endif
    named_ = false;   // (Windows: the name goes with the last handle)
}

uint8_t* Ring::slot(uint64_t n) const {
    return reinterpret_cast<uint8_t*>(shared_) + SLOTS_AT + (n % offer_.slots) * offer_.slot_bytes;
}

uint8_t* Ring::write_slot() {
    // acquire: the client's reads of the slot are over. (A nonsense position -
    // it is the client's to write - reads as a full ring)
    const uint64_t done = shared_->done.load(std::memory_order_acquire);
    if (next_ - done >= offer_.slots) return nullptr;
    return slot(next_);
}

uint64_t Ring::publish() {
    shared_->written.store(next_ + 1, std::memory_order_release);
    return next_++;
}

void Ring::unpublish() {
    next_--;
    shared_->written.store(next_, std::memory_order_release);
}

const uint8_t* Ring::read_slot(uint64_t seq) const {
    if (seq != next_ || shared_->written.load(std::memory_order_acquire) <= seq) return nullptr;
    return slot(seq);
}

void Ring::release() {
    next_++;
    shared_->done.store(next_, std::memory_order_release);
}

}  // namespace iqshm
