// One page's WebRTC link (docs/dev/webrtc.md): the live streams over UDP
// (ICE + DTLS + SCTP data channels, libdatachannel) instead of the WebSocket.
// The WebSocket stays: it carries the offer / answer, the commands and
// everything that has to arrive. No libdatachannel type leaves rtc_link.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace rtclink {

// The channels the page opens, by their labels. Each unordered, with a
// lifetime the page sets: what is late is dropped instead of delaying the rest
enum Lane { LIVE, AUDIO, VIDEO, LANES };   // "live", "audio", "video"

// Called from libdatachannel's threads, never after close() has returned to
// its caller's thread and the owner dropped the link - post them to the loop
struct Events {
    std::function<void(std::string sdp)> answer;    // the SDP answer, with every local candidate
    std::function<void()> ready;                    // every lane is open on this side
    std::function<void(std::string why)> closed;    // gone (or never came up)
};

class Link {
public:
    // Answers the page's offer on udp_port (one socket shared by every link).
    // deflate: the page can inflate (zlib). nullptr + *error when the offer is
    // junk or the port is taken
    static std::shared_ptr<Link> open(const std::string& offer, int udp_port, bool deflate, Events ev, std::string* error);
    ~Link();

    // The rest: the uWS loop thread only
    bool ready() const;                    // every lane is open
    // false = not sent (closed, or larger than the page takes): use the WebSocket.
    // A lane that is behind drops the message instead (true)
    bool send(Lane lane, std::string_view msg, bool compress);
    void send_audio(std::string_view msg);   // with the packet before it (a single loss is not heard)
    void beat();                           // "still here", for the page's watchdog
    bool behind(Lane lane) const;          // what was sent before is still on its way (Flight)
    uint64_t tx_bytes() const;             // sent with the DTLS and SCTP framing / received, payload
    uint64_t rx_bytes() const;
    void close();                          // no event is called for it

    struct Impl;
    explicit Link(std::shared_ptr<Impl> i) : p_(std::move(i)) {}

private:
    std::shared_ptr<Impl> p_;
};

}  // namespace rtclink
