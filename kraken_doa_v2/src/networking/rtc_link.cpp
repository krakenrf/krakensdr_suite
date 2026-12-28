// WebRTC data channels for a page's live streams (rtc_link.hpp, docs/dev/webrtc.md)
#include "networking/rtc_link.hpp"

#include <rtc/rtc.hpp>
#include <zlib.h>

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <iostream>
#include <mutex>
#include <vector>

#include "utils/log_sanitize.hpp"

namespace rtclink {
namespace {

// Every message starts with 4 bytes: flags, 0, the lane's sequence number (LE)
constexpr uint8_t F_DEFLATED = 1;   // the rest is one zlib stream
constexpr uint8_t F_AUDIO = 2;      // u16 length + this packet + the packet before it (none after a pause)
constexpr uint8_t F_BEAT = 4;       // nothing follows
constexpr size_t HEAD = 4;
constexpr size_t MAX_OFFER = 16 * 1024;
constexpr size_t MIN_DEFLATE = 700;       // smaller: one datagram either way
constexpr size_t SEND_BUFFER = 256 * 1024;   // SCTP's own queue; the largest message (a picture) has to fit
constexpr std::array<const char*, LANES> LABELS{"live", "audio", "video"};

// a link going wrong is the page's business (it falls back): a line at most every 10 s
void log_line(const std::string& s) {
    static std::atomic<int64_t> next{0};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now < next.load(std::memory_order_relaxed)) return;
    next.store(now + 10000, std::memory_order_relaxed);
    std::cerr << "[WebRTC] " << s << std::endl;
}

void init_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        rtc::InitLogger(rtc::LogLevel::Error, [](rtc::LogLevel, std::string m) { log_line(m); });
        rtc::SetThreadPoolSize(2);   // (else one a core; a page needs a fraction of one)
        rtc::SctpSettings s;
        s.sendBufferSize = SEND_BUFFER;
        // A short outage must not end the link (the defaults: 5 tries, each wait twice the
        // last, up to 10 s): the page decides when to go back to TCP
        s.maxRetransmitAttempts = 30;
        s.maxRetransmitTimeout = std::chrono::milliseconds(500);
        s.initialRetransmitTimeout = std::chrono::milliseconds(500);
        // Not the default 200: WiFi holds the page's answers back 200 - 350 ms, which SCTP took for
        // a dead link - it then sends one packet an answer, and everything waited (a Pi 5, 2026-12-28).
        // The live messages expire before a repeat after 200 ms would help. 32 packets on their way
        // instead of 10: such a wait of the usual stream fits
        s.minRetransmitTimeout = std::chrono::milliseconds(500);
        s.initialCongestionWindow = 32;
        rtc::SetSctpSettings(s);
    });
}

// The page's own addresses are not needed (it opens the connection, its checks
// tell us where it is) and not wanted: they would make the receiver look up
// names and send packets wherever an offer says
std::string without_candidates(const std::string& sdp) {
    std::string out;
    out.reserve(sdp.size());
    for (size_t i = 0; i < sdp.size();) {
        size_t e = sdp.find('\n', i);
        e = e == std::string::npos ? sdp.size() : e + 1;
        if (sdp.compare(i, 12, "a=candidate:") != 0) out.append(sdp, i, e - i);
        i = e;
    }
    return out;
}

using Clock = std::chrono::steady_clock;

// What of a lane is still on its way. The page answers with the number of the
// newest message it has (u16 LE); SCTP takes 256 KB before it says it is full,
// seconds on a slow link, and the audio would wait behind that. So: behind = the
// oldest unanswered message is QUEUE older than an answer takes on an idle link
class Flight {
public:
    void sent(uint16_t seq) {
        std::lock_guard<std::mutex> lk(mu_);
        if (out_.size() >= MAX_OUT) out_.pop_front();
        out_.push_back({seq, Clock::now()});
    }
    void answered(uint16_t seq) {
        const auto now = Clock::now();
        std::lock_guard<std::mutex> lk(mu_);
        while (!out_.empty() && static_cast<int16_t>(seq - out_.front().seq) >= 0) {
            if (out_.front().seq == seq) {
                const auto d = now - out_.front().at;
                // the least of this and the last period: a route that got longer is learnt
                if (now - since_ > PERIOD) { prev_ = least_; least_ = d; since_ = now; }
                else least_ = std::min(least_, d);
            }
            out_.pop_front();
        }
    }
    bool behind() const {
        std::lock_guard<std::mutex> lk(mu_);
        if (out_.empty()) return false;
        return Clock::now() - out_.front().at > std::min({least_, prev_, Clock::duration(FIRST)}) + QUEUE;
    }

private:
    static constexpr size_t MAX_OUT = 256;
    static constexpr auto QUEUE = std::chrono::milliseconds(150);
    static constexpr auto FIRST = std::chrono::milliseconds(500);   // no answer yet; also the most
    static constexpr auto PERIOD = std::chrono::seconds(15);
    struct Msg { uint16_t seq; Clock::time_point at; };
    mutable std::mutex mu_;
    std::deque<Msg> out_;
    Clock::duration least_ = FIRST, prev_ = FIRST;
    Clock::time_point since_ = Clock::now();
};

}  // namespace

struct Link::Impl {
    std::shared_ptr<rtc::PeerConnection> pc;
    mutable std::mutex mu;                                  // chan, ev
    std::array<std::shared_ptr<rtc::DataChannel>, LANES> chan;
    Events ev;
    std::atomic<int> open_lanes{0};
    std::atomic<bool> gone{false};
    std::array<Flight, LANES> flight;                       // (its own lock)
    bool deflate = false;
    // the loop thread's
    std::array<uint16_t, LANES> seq{};
    std::string last_audio, buf;
    uint64_t tx = 0;
    std::chrono::steady_clock::time_point last_audio_at{};

    std::shared_ptr<rtc::DataChannel> lane(Lane l) const {
        std::lock_guard<std::mutex> lk(mu);
        return chan[l];
    }
    void end(const std::string& why) {
        if (gone.exchange(true)) return;
        std::function<void(std::string)> f;
        {
            std::lock_guard<std::mutex> lk(mu);
            f = ev.closed;
        }
        if (f) f(why);
    }
    void head(Lane l, uint8_t flags) {
        const uint16_t s = seq[l]++;
        buf.clear();
        buf.push_back(static_cast<char>(flags));
        buf.push_back(0);
        buf.push_back(static_cast<char>(s & 0xff));
        buf.push_back(static_cast<char>(s >> 8));
    }
    bool out(Lane l) {
        if (gone.load(std::memory_order_relaxed)) return false;
        const auto c = lane(l);
        if (!c || !c->isOpen()) return false;
        try {
            if (l != AUDIO) flight[l].sent(static_cast<uint16_t>(seq[l] - 1));
            c->send(reinterpret_cast<const rtc::byte*>(buf.data()), buf.size());
            // as TCP's count has TLS in it: 65 bytes of DTLS and SCTP around each piece of ~1150
            tx += buf.size() + 65 * (buf.size() / 1150 + 1);
            return true;
        } catch (const std::exception& e) {
            end(e.what());
            return false;
        }
    }
};

std::shared_ptr<Link> Link::open(const std::string& offer, int udp_port, bool deflate, Events ev, std::string* error) {
    auto fail = [&](const std::string& why) {
        if (error) *error = why;
        return std::shared_ptr<Link>();
    };
    if (offer.size() > MAX_OFFER) return fail("the offer is too long");
    try {
        init_once();
        rtc::Configuration cfg;   // no STUN / TURN server: nothing outside is asked
        cfg.enableIceUdpMux = true;
        cfg.portRangeBegin = cfg.portRangeEnd = static_cast<uint16_t>(udp_port);
        cfg.disableAutoNegotiation = true;
        cfg.maxMessageSize = SEND_BUFFER;
        auto im = std::make_shared<Impl>();
        im->ev = std::move(ev);
        im->deflate = deflate;
        im->pc = std::make_shared<rtc::PeerConnection>(cfg);
        // (weak: the callbacks live in pc, which im owns)
        std::weak_ptr<Impl> w = im;
        im->pc->onStateChange([w](rtc::PeerConnection::State s) {
            using S = rtc::PeerConnection::State;
            if (s != S::Failed && s != S::Closed && s != S::Disconnected) return;
            if (auto i = w.lock()) i->end(s == S::Failed ? "no connection over UDP" : "connection lost");
        });
        im->pc->onGatheringStateChange([w](rtc::PeerConnection::GatheringState g) {
            if (g != rtc::PeerConnection::GatheringState::Complete) return;
            auto i = w.lock();
            if (!i) return;
            const auto d = i->pc->localDescription();
            std::function<void(std::string)> f;
            {
                std::lock_guard<std::mutex> lk(i->mu);
                f = std::exchange(i->ev.answer, nullptr);
            }
            if (d && f) f(std::string(*d));
        });
        im->pc->onDataChannel([w](std::shared_ptr<rtc::DataChannel> c) {
            auto i = w.lock();
            if (!i) return;
            int l = 0;
            while (l < LANES && c->label() != LABELS[static_cast<size_t>(l)]) l++;
            {
                std::lock_guard<std::mutex> lk(i->mu);
                if (l == LANES || i->chan[static_cast<size_t>(l)]) { l = LANES; }
                else i->chan[static_cast<size_t>(l)] = c;
            }
            if (l == LANES) { c->close(); return; }
            c->onMessage([w, l](rtc::message_variant m) {   // (always set: unread messages would pile up)
                const auto* b = std::get_if<rtc::binary>(&m);
                if (!b || b->size() != 2) return;
                if (auto k = w.lock())
                    k->flight[static_cast<size_t>(l)].answered(static_cast<uint16_t>(std::to_integer<unsigned>((*b)[0]) | std::to_integer<unsigned>((*b)[1]) << 8));
            });
            c->onClosed([w] { if (auto k = w.lock()) k->end("connection closed"); });
            if (i->open_lanes.fetch_add(1, std::memory_order_release) + 1 < LANES) return;
            std::function<void()> f;
            {
                std::lock_guard<std::mutex> lk(i->mu);
                f = i->ev.ready;
            }
            if (f) f();
        });
        im->pc->setRemoteDescription(rtc::Description(without_candidates(offer), rtc::Description::Type::Offer));
        im->pc->setLocalDescription(rtc::Description::Type::Answer);
        return std::make_shared<Link>(im);
    } catch (const std::exception& e) {
        log_line(std::string("a page's offer failed: ") + e.what());
        return fail("the receiver could not open UDP port " + std::to_string(udp_port));
    }
}

Link::~Link() { close(); }

void Link::close() {
    if (!p_) return;
    p_->gone.store(true);
    {
        std::lock_guard<std::mutex> lk(p_->mu);
        p_->ev = {};
    }
    p_->pc->close();   // (asynchronous)
}

bool Link::ready() const { return !p_->gone.load() && p_->open_lanes.load(std::memory_order_acquire) == LANES; }

bool Link::behind(Lane l) const {
    const auto c = p_->lane(l);
    return c && (c->bufferedAmount() > 0 || (l != AUDIO && p_->flight[l].behind()));
}

bool Link::send(Lane l, std::string_view msg, bool compress) {
    Impl& i = *p_;
    const auto c = i.lane(l);
    if (!c || msg.size() + HEAD > std::min(c->maxMessageSize(), SEND_BUFFER)) return false;
    if (behind(l)) return true;
    if (compress && i.deflate && msg.size() >= MIN_DEFLATE) {
        uLongf n = compressBound(static_cast<uLong>(msg.size()));
        i.head(l, F_DEFLATED);
        i.buf.resize(HEAD + n);
        if (compress2(reinterpret_cast<Bytef*>(i.buf.data() + HEAD), &n, reinterpret_cast<const Bytef*>(msg.data()),
                      static_cast<uLong>(msg.size()), 3) == Z_OK && n < msg.size()) {
            i.buf.resize(HEAD + n);
            return i.out(l);
        }
        i.seq[l]--;
    }
    i.head(l, 0);
    i.buf.append(msg);
    return i.out(l);
}

void Link::send_audio(std::string_view msg) {
    Impl& i = *p_;
    if (msg.empty() || msg.size() > 0xffff || behind(AUDIO)) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - i.last_audio_at > std::chrono::milliseconds(200)) i.last_audio.clear();   // (after a pause: not the old sound)
    i.last_audio_at = now;
    i.head(AUDIO, F_AUDIO);
    i.buf.push_back(static_cast<char>(msg.size() & 0xff));
    i.buf.push_back(static_cast<char>(msg.size() >> 8));
    i.buf.append(msg);
    i.buf.append(i.last_audio);
    i.out(AUDIO);
    i.last_audio.assign(msg);
}

void Link::beat() {   // (also when behind: its answer is what ends that, should all before it be lost)
    p_->head(LIVE, F_BEAT);
    p_->out(LIVE);
}

uint64_t Link::tx_bytes() const { return p_->tx; }
uint64_t Link::rx_bytes() const { return p_->pc->bytesReceived(); }

}  // namespace rtclink
