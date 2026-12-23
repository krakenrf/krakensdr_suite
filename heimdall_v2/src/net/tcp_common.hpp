#pragma once

// BSD sockets on Linux, Winsock on Windows. Every socket call of the servers
// goes through the sock_* functions there (the plain BSD calls on Linux):
// on Windows close() on a socket silently does nothing, and Winsock never
// sets errno, which the back-pressure checks (EAGAIN) depend on.
#include "../core/net_compat.hpp"
#include "../core/types.hpp"   // Complex
#include "../core/iq_shm.hpp"
#include <chrono>
#include <memory>
#include <errno.h>
#include <algorithm>
#include <vector>
#include <cstdint>
#include <string>

// Simple TCP Client structure
struct TcpClient {
    int socket;
    bool active;
    std::string rx_buffer;  // partial-command accumulator (control server)
    std::string tx_buffer;  // pending output, flushed when the socket is writable
                            // (control server; the data server keeps the unsent
                            // tail of its in-flight packet here). Never block a
                            // server thread on a client that has stopped reading.
    size_t tx_sent = 0;        // data server: bytes of tx_buffer already sent (the
                               // control server erases them instead)
    uint64_t untold_sets = 0;  // data server: sets this client has missed (dropped
                               // upstream or skipped while it was behind) not yet
                               // told in a header - goes out with its next packet
    bool sent_any = false;     // data server: a packet of ours started going out to
                               // it - before that nothing is missing for it: its
                               // first packet tells 0 (a hole from before it
                               // connected is no gap in ITS stream)

    // data server: the samples through shared memory (core/iq_shm.hpp). The
    // accept thread runs the handshake; all of it under clients_mutex
    bool shm_talking = false;      // its messages are still read (until the handshake is over)
    bool shm_offer_due = false;    // the offer goes out before its next packet
    bool shm_active = false;       // it has the ring mapped: its packets go there
    std::unique_ptr<iqshm::Ring> ring;
    std::chrono::steady_clock::time_point shm_since{};   // offered; no answer in time = no ring

    TcpClient(int s);
    ~TcpClient();
};

// Socket helper functions
bool set_socket_nonblocking(int socket);
bool set_socket_reuse(int socket);

// Complex samples (-1..+1) to interleaved uint8 IQ: clamp(round(x * scale +
// 127.5), 0, 255), halves away from zero, for |x| up to 1e6. dst holds
// 2 * n bytes. Rounded in integers: GCC doesn't vectorize a float select here
// (std::trunc + compare ran 30x slower than this on x86, roundf 20x)
inline void pack_iq_u8(const Complex* samples, size_t n, float scale, uint8_t* __restrict dst) {
    const float* __restrict src = reinterpret_cast<const float*>(samples);
    for (size_t k = 0; k < 2 * n; k++) {
        const float v = src[k] * scale + 127.5f;
        const int t = static_cast<int>(v);
        const int r = t + (v - static_cast<float>(t) >= 0.5f ? 1 : 0);
        dst[k] = static_cast<uint8_t>(std::min(std::max(r, 0), 255));
    }
}

// Why a listening socket couldn't be set up, for the caller's error message,
// from the errno of the failed bind()/listen() (start() keeps it): "" on
// Linux, where a busy port is the realistic cause and the messages say so.
// Windows: " (<reason>)" - a port inside an excluded port range (Hyper-V,
// WSL2 and Docker reserve blocks of them) fails as "access denied", not as
// "in use", and gets a hint how to see those ranges.
std::string listen_error_detail(int err);
