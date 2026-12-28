#pragma once
// heimdall's IQ to a client on the SAME machine through shared memory instead
// of the 8091 TCP stream's payload. The same file in kraken_doa_v2/include/utils/
// and heimdall_v2/src/core/ (iq_shm.cpp next to each: identical but for its
// #include line) - keep them identical. The wire contract is in
// gr-krakensdr_v2/docs/heimdall_v2_data_protocol.md, section 1.7.
//
// One ring per client, made by heimdall when the client asks for it on its 8091
// connection. The connection stays: it carries every packet's header (that is
// also the wake-up), and its end is the ring's end. heimdall writes a slot only
// when the client is done with it, so a packet is never overwritten while it is
// read; a client that falls a whole ring behind misses whole packets, told in the
// next header, as on TCP. A client that doesn't ask, asks from another machine,
// or can't open the ring gets the plain TCP stream.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace iqshm {

// On the 8091 connection, big-endian like the packet header
constexpr uint32_t MSG_REQUEST = 0x4B534852;   // "KSHR" client: + version
constexpr uint32_t MSG_ACCEPT  = 0x4B534841;   // "KSHA" client: + version, the ring is mapped
constexpr uint32_t MSG_DECLINE = 0x4B53484E;   // "KSHN" client: + version, it can't open it
constexpr uint32_t MSG_OFFER   = 0x4B53484F;   // "KSHO" heimdall: OFFER_BYTES, below
constexpr uint32_t MSG_PACKET  = 0x4B534850;   // "KSHP" heimdall: PACKET_PREFIX bytes, then the normal header
constexpr uint32_t VERSION = 1;

constexpr size_t CLIENT_MSG_BYTES = 8;    // message(4) version(4)
constexpr size_t NAME_BYTES = 32;         // NUL-padded
constexpr size_t OFFER_BYTES = 16 + NAME_BYTES;   // message(4) version(4) slots(4) slot_bytes(4) name(32)
constexpr size_t PACKET_PREFIX = 16;      // message(4) 0(4) packet number(8)

// ~0.44 s of packets (6.8 ms each): what a client may fall behind before it
// misses one - about what the kernel's TCP buffers held
constexpr uint32_t SLOTS = 64;

// KRAKEN_IQ_SHM=0 (either app) keeps everything on TCP
bool enabled();

void put_be32(uint8_t* p, uint32_t v);
uint32_t get_be32(const uint8_t* p);
void put_be64(uint8_t* p, uint64_t v);
uint64_t get_be64(const uint8_t* p);

struct Offer {
    uint32_t slots = 0, slot_bytes = 0;
    std::string name;
};
void write_client_msg(uint8_t out[CLIENT_MSG_BYTES], uint32_t msg);
void write_offer(uint8_t out[OFFER_BYTES], const Offer& o);
// false: not an offer this version understands
bool read_offer(const uint8_t in[OFFER_BYTES], Offer& o);

class Ring {
public:
    // heimdall: a new ring under a random name, readable by this user only, its
    // memory reserved up front (a full /dev/shm fails here, not at a write)
    static std::unique_ptr<Ring> create(uint32_t slots, uint32_t slot_bytes, std::string& err);
    // the client: the ring of an offer
    static std::unique_ptr<Ring> open(const Offer& o, std::string& err);
    ~Ring();
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;

    const Offer& offer() const { return offer_; }
    // The name goes as soon as the client has the ring mapped: after a crash of
    // either app nothing stays behind in /dev/shm
    void unlink();

    // heimdall: the slot of the next packet, nullptr while the client still
    // reads every one; publish() after it is filled, before its header is sent.
    // unpublish(): the header could not be sent, the packet never existed
    uint8_t* write_slot();
    uint64_t publish();
    void unpublish();

    // the client: the samples of packet number `seq` (the next one; anything
    // else = nullptr), valid until release()
    const uint8_t* read_slot(uint64_t seq) const;
    void release();

private:
    struct Shared;
    Ring() = default;
    bool map(intptr_t handle, bool fresh, std::string& err);
    uint8_t* slot(uint64_t n) const;

    Offer offer_;
    Shared* shared_ = nullptr;
    size_t bytes_ = 0;
    uint64_t next_ = 0;       // own position (never read back from the shared memory)
    bool named_ = false;
    void* win_mapping_ = nullptr;   // Windows: the mapping keeps the memory
};

}  // namespace iqshm
