#pragma once

// DoA per talker (P25 unit ID, ...) of ONE VFO.
//
// The VFO's digital decoder says WHO transmits WHEN (dig::TalkerSpan from
// kp::Host::talker), in the VFO's decimated-stream positions; the VFO's MUSIC
// processor hands over every frame's own covariance together with the stream
// samples it was computed from (MUSICProcessor::setFrameTap). Both count the
// same samples (MultiChannelDecimated::stream_pos), so a frame that lies
// entirely inside one talker's confirmed transmission - GUARD_S inside both
// ends, no other talker overlapping it - holds only that radio's signal:
//   - its covariance is added to the talker's current transmission and MUSIC
//     is re-run on the sum (MUSICProcessor::spectrumFromCovariance: the same
//     steering vectors, source count, half-plane and array offset) - the
//     talker's bearing;
//   - the frame alone is run through MUSIC again and handed to the mobile DF
//     (rdf_mapper.cpp) as a record of that talker, so each radio gets its own
//     heat map while driving.
// Frames that straddle a boundary, mix two radios or fall between
// transmissions are dropped: a radio's bearing never contains another's
// samples. A transmission = one span (one call / PTT); its bearing goes to the
// talker's history when the next one starts.
//
// The talker's ID arrives after its first frames (P25: the unit ID is in the
// first LDU1, decoded ~0.5 s after the call header, plus the decoder's queue
// and pipe), so frames wait up to FRAME_WAIT_S for a span to claim them.
//
// Several talker channels (DMR's two timeslots): a radio on one slot may be
// reported after a frame of the other slot's radio was already inside its
// span, so frames of channels other than 0 are committed only CHANNEL_HOLD_MS
// after MUSIC computed them. A span with the id "?" (a slot in use, its radio
// not named yet) holds no talker: frames touching it go to no one.
//
// Packets (kp::Talker::packet - ADS-B / Mode S messages of 64-120 us, AIS
// messages of 27-133 ms, from many aircraft / ships at once): while a VFO's
// decoder reports packets, the pipeline hands every block to add_block().
// Up to RAW_MAX_RATE it keeps the stream itself for RING_S: a packet's
// covariance comes from exactly its samples, and when the packet names its
// channel (freq_hz, bw_hz - AIS A / B in one VFO) each antenna's samples are
// first mixed to that channel and low-pass filtered, so a ship on the other
// channel at the same moment doesn't leak in. Above it (ADS-B at 2.4 MHz) it
// keeps the covariance of each CHUNK-sample piece instead (the whole band): a
// packet's = the sum over the chunks entirely inside it - unless a packet
// named a channel <= WIDE_CHAN_MAX_BW (the ism plugin's devices in 2.4 MHz):
// then the samples are kept as 16-bit for WIDE_RING_S (kept while the decoder
// runs - no idle release: a fob / door sensor after a quiet spell) and each packet's
// channel is filtered out of every antenna like below RAW_MAX_RATE, the
// filter evaluated at <= WIDE_MAX_OUT points spread over the packet (a 0.24 s
// packet at 2.4 MHz has 576k samples, its ~30 kHz channel ~7k independent
// ones - the filter at every sample would cost ~1 G multiply-adds). Trace-normalised;
// packets that overlap another talker's packet ON THE SAME CHANNEL are dropped.
// A packet talker's covariance is an exponentially weighted sum of its
// packets (time constant: the plugin's avg_s, else PACKET_TAU_S; stream
// time), MUSIC re-run on it at most every PACKET_RECOMPUTE_MS; its
// "transmissions" are packets and hist gets its bearing every
// PACKET_HIST_MS. No mobile DF records (aircraft / ships move and say where
// they are).
//
// Packets with their OWN covariance (kp::Talker::cov - the lora plugin
// de-spreads each decoded packet with its chirp on every antenna: separation
// by code): taken as they are - no stream needed for them, no channel filter -
// and never dropped for overlapping another talker's packet (the other one,
// cut from the stream, still is: it holds both); MUSIC with ONE source on
// such a talker.
//
// A longer stream (kp::Host::keep_stream - the morse plugin's FM foxes name
// themselves at the END of a 20 s burst and then report packets for all of
// it): a plugin may ask for up to kp::STREAM_KEEP_MAX_S. Up to RAW_MAX_RATE
// the VFO then keeps its samples for the grant (kp::stream_grant: within
// kp::STREAM_KEEP_BYTES per VFO, KEEP_TOTAL_BYTES for all VFOs together) as
// 16-bit I/Q (x KEEP_SCALE over the decimator's gain: a sample of the tuner's
// full scale = KEEP_SCALE counts at every width) - 30 s at 24 kHz with 5
// antennas is 14.4 MB -, from the request until it is withdrawn (the
// plugin's process ends, the decoder goes off): no PACKET_IDLE_MS release, so
// a fox silent for minutes is covered when it comes back. The plugin is told
// what is kept (stream_kept_s) and keeps its packets inside it.
//
// Packets reported late: a packet's covariance is cut from the stream when it
// arrives, weighted in its talker's sum by its OWN stream time (one older
// than the talker's newest packet by exp(-age / avg_s), as if it had come in
// order), and its times (TalkerInfo first / last frame, last heard, active)
// are its samples' wall-clock times (the report's time less the stream's
// lead over the packet's end). Overlaps are decided whenever a packet comes:
// one overlapping a packet of another talker on the same channel that was
// committed already (PACKET_HOLD_MS ago or more) is dropped AND takes that
// one out of its talker's sum again (KEPT_PACKETS: the committed packets
// still inside the stream kept) - the same rule as for two that arrive
// together: neither holds one talker's signal alone.
//
// Spatial talkers (array plugins, kp::Host::spatial - e.g. the transmitters
// of a single frequency network): the plugin measured each one's covariance
// itself from every antenna. add_spatial() averages a talker's reports over
// their avg_s (default SPATIAL_AVG_S, stream time) and MUSIC runs with ONE
// source on it; every report is also a mobile DF record of that talker.
//
// Threads: add_frame on the decimation pipeline (under the MUSIC processor's
// lock), add_span on the decoder's worker, update / snapshot on the rdf
// sampler thread. update() never calls into the MUSIC processor while holding
// its own lock (the tap takes them in the other order).

#include <Eigen/Dense>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <complex>

#include "digital/digital_decoder.hpp"
#include "signal_processing/shared_decimator.hpp"

class MUSICProcessor;

namespace tdoa {

constexpr double GUARD_S = 0.04;                  // a frame must lie this far inside its transmission
constexpr double FRAME_WAIT_S = 6.0;              // a frame waits this long for its talker
constexpr double RETUNE_RESET_HZ = 10000;         // MUSIC frequency moved more: another signal, start over
constexpr int64_t ACTIVE_MS = 3000;               // an open span reported within this long = transmitting
constexpr int64_t TALKER_TTL_MS = 30 * 60 * 1000; // a talker not heard for this long is forgotten
constexpr size_t MAX_TALKERS = 500;                // radios + aircraft + devices (the least recently heard go first)
constexpr size_t MAX_HIST = 20;                   // earlier transmissions kept per talker
constexpr int64_t CHANNEL_HOLD_MS = 1500;         // channels != 0: a frame is committed this long after it was computed
// packet talkers
constexpr int CHUNK = 16;                         // samples per stored covariance (6.7 us at 2.4 MHz)
constexpr double RING_S = 1.5;                    // stream kept for packets reported late (decoder queue + pipe)
constexpr int MIN_PACKET_CHUNKS = 2;
constexpr int64_t PACKET_HOLD_MS = 200;           // a packet waits this long for an overlapping one
constexpr double PACKET_TAU_S = 1.5;              // a packet's weight halves in ~1 s (aircraft move)
constexpr int64_t PACKET_RECOMPUTE_MS = 1000;
constexpr int64_t PACKET_HIST_MS = 10000;
constexpr int64_t PACKET_TTL_MS = 2 * 60 * 1000;
constexpr int64_t PACKET_IDLE_MS = 5 * 60 * 1000; // no packets for this long: stop keeping the stream
constexpr double RAW_MAX_RATE = 500e3;            // up to this VFO rate the samples themselves are kept
constexpr double WIDE_CHAN_MAX_BW = 250e3;        // above it: packets naming a channel this narrow keep them as 16-bit
// ... for this long (2.4 MHz, 5 antennas: 120 MB). The ism plugin reports a
// device when its burst group ends - up to its MAX_LEN_S 1.2 s after the
// device's own rows when other activity keeps the group open - plus the
// decoder's queue; live, a weather station on the tuner centre came 1.3-1.8 s
// after its end: with 1 s kept 8 of 19 transmissions got no bearing
constexpr double WIDE_RING_S = 2.5;
constexpr float WIDE_SCALE = 8192.0f;             // 16-bit sample = value x WIDE_SCALE (+-4 full scale)
constexpr uint64_t WIDE_MAX_OUT = 1024;           // channel-filtered points per packet (spread over it)
constexpr uint64_t WIDE_MAX_PLAIN = 16384;        // samples per piece without a channel (digital squelch)
// a plugin's longer stream (kp::Host::keep_stream): every VFO's together at
// most this much (kp::STREAM_KEEP_BYTES each: 4 VFOs at the full budget)
constexpr double KEEP_TOTAL_BYTES = 96.0 * 1048576;
constexpr float KEEP_SCALE = 8192.0f;             // 16-bit = value / the decimator's gain x KEEP_SCALE (headroom 4x), rounded
// up to this VFO rate a granted stream is kept as float: a narrow VFO's noise
// is under 1.4 counts at KEEP_SCALE (the tuner's quietest floor, ~0.3 LSB, at
// 12 kHz) and 16 bits lose weak signals there (a 200 Hz channel at -6 dB: 8 %
// more bearing error rounded, 3.4 x truncated); 30 s at 12.5 kHz x 8
// antennas as float is 24 MB, inside kp::STREAM_KEEP_BYTES - the grant is
// the SDK's at every rate
constexpr double KEEP_FLOAT_MAX_RATE = 12500;
// a grant is retried (another VFO's bytes came back) only for this much more
constexpr double KEEP_GROW_MIN_S = 2.0;
// a changed request remakes the ring at most this often (a withdrawal at once)
constexpr int64_t KEEP_CHANGE_MIN_MS = 5000;
constexpr size_t KEPT_PACKETS = 4000;              // committed packets kept for late overlaps (and their stream time)
// Digital squelch (whole signal, confirmed samples only)
constexpr int64_t DIG_PUBLISH_MS = 200;           // the VFO's DoA from the samples confirmed since, at most this often
constexpr uint64_t DIG_MIN_SAMPLES = 16;          // a confirmed piece shorter than this is skipped
// spatial talkers (array plugins)
constexpr double SPATIAL_AVG_S = 3.0;
constexpr int64_t SPATIAL_TTL_MS = 2 * 60 * 1000;
constexpr size_t MAX_SPATIAL_FRAMES = 200;
inline bool unnamed_talker(const std::string& id) { return id == "?"; }

// One frame matched to a talker, MUSIC re-run on it alone (a mobile DF record)
struct TalkerFrame {
    std::string id, label;
    int64_t stamp_ms = 0;          // when MUSIC computed it (system clock)
    std::vector<float> spec;       // pseudospectrum, like MUSICProcessor::getPseudospectrum()
    double res = 1;                // degrees per bin
    float conf = 0;
    // (the bearing history's IDs, bearing_history.hpp id_frame)
    std::string plugin;
    int kind = 0;                  // TF_FRAME / TF_SPATIAL / TF_PACKET
    int n = 1;                     // frames / packets it is from
    // the label came from a plugin's private scope not kept (dig::TalkerSpan::label_private): shown live only -
    // never to the bearing history (rdf_mapper passes "" instead; docs/dev/decoder-secrets.md)
    bool label_private = false;
};
// a TalkerFrame: one frame of a transmission (stamp_ms: when MUSIC computed it); a spatial report (a mobile DF
// record of a plugin's spatial talker); a packet talker's bearing recomputed (update(): its averaged packets -
// stamp_ms = the air time of its newest packet: the report's time - the stream's lag then; only to the bearing
// history - not a heat map's frame)
constexpr int TF_FRAME = 0, TF_SPATIAL = 1, TF_PACKET = 2;
// the label the bearing history may store for a frame's talker: "" when it came from a private scope not kept
// (docs/dev/decoder-secrets.md: the history stores only the ID; an empty label leaves the directory's as it was)
inline std::string history_label(const TalkerFrame& f) { return f.label_private ? std::string() : f.label; }

// A packet whose talker said where it was (kp::Talker::lat / lon / alt_m):
// handed to the array calibration (array_cal.hpp) while it collects
struct CalPacket {
    std::string id;
    Eigen::MatrixXcd R;            // trace-normalised covariance of exactly its samples
    double lat, lon, alt_m;
};

// A talker as the UI shows it (snapshot)
struct TalkerInfo {
    std::string id, label, plugin;
    // the label came from a plugin's private scope not kept (dig::TalkerSpan::
    // label_private): the page shows it, the AI assistant gets none
    bool label_private = false;
    bool active = false;           // transmitting now
    int tx = 0;                    // transmissions heard
    int frames = 0;                // frames used, all transmissions
    int64_t first_ms = 0, last_ms = 0;   // first / last heard (system clock)
    // transmissions (not packets / spatial): the latest one's length and
    // all of them together (s, from their spans - the analog_id plugin's tones)
    double dur_s = 0, air_s = 0;
    bool packet = false;           // a packet talker (aircraft, ship): tx = packets, no heat map
    double avg_s = 0;              // packets averaged over (s, 0 = PACKET_TAU_S)
    double keep_s = 0;             // kept after its last packet (s, 0 = packet_ttl_ms's default)
    int64_t spec_ms = 0;           // spec computed (system clock)
    // a packet talker of a granted longer stream (kp::Host::keep_stream): the
    // newest samples' time behind spec (a fox's burst named at its end: up to
    // ~30 s before spec_ms) - rdf_mapper turns its lobe with the heading of
    // then; 0 = spec_ms is that time (every other talker)
    int64_t spec_t_ms = 0;
    // the latest transmission that had frames: MUSIC on its summed covariance
    int tx_frames = 0;
    int64_t tx_start_ms = 0, tx_end_ms = 0;   // its first / last frame
    std::vector<float> spec;       // empty = no bearing yet
    double res = 1;
    float doa = -1, conf = 0;      // peak in degrees as the MUSIC DoA plot shows it (array offset applied)
    struct Hist { int64_t t_ms; float doa, conf; int frames; };
    std::vector<Hist> hist;        // earlier transmissions, oldest first (t = their last frame)
    // a SPATIAL talker: its plugin measured its covariance itself
    // (kp::Spatial - e.g. one transmitter of a single frequency network,
    // told apart by its delay in the channel impulse response). Its delay
    // after the earliest of its group, power relative to the strongest, its
    // peak above the estimation floor, the plugin's reference
    bool spatial = false;
    double sp_delay_us = 0, sp_db = 0, sp_snr = 0;
    bool sp_ref = false;
};

// What became of the packets a VFO's decoder reported (the DF panel says it):
// ok = given to their talker; late = its samples had already left the stream
// kept (reported more than the ring's length after it ended); gap = not held
// for another reason (the stream just started: a VFO's first packet, after a
// calibration / retune gap, after PACKET_IDLE_MS without packets); early =
// reported before its end was in the stream; overlap = another talker's packet
// on the same channel at the same time (both dropped). lag = how long after
// the packet's end the decoder reported it (stream time; the last minute)
struct PacketStats {
    uint64_t in = 0, ok = 0, late = 0, gap = 0, early = 0, overlap = 0, other = 0;
    uint64_t coded = 0;            // of in: with the plugin's own covariance (separation by code)
    double lag_last_s = NAN, lag_med_s = NAN, lag_max_s = NAN;
    double ring_s = 0;             // the stream kept (s)
    struct Drop { std::string id; char why; double lag_s; int64_t t_ms; };
    std::vector<Drop> drops;       // the latest DROPS_KEPT, oldest first
};
constexpr size_t DROPS_KEPT = 20;

class TalkerDoa {
public:
    TalkerDoa() = default;
    ~TalkerDoa();
    // every VFO's granted longer streams together (bytes; KEEP_TOTAL_BYTES at most)
    static double keep_bytes_total();
    TalkerDoa(const TalkerDoa&) = delete;
    TalkerDoa& operator=(const TalkerDoa&) = delete;
    // on while the VFO's digital decoder is on; off forgets everything
    void set_active(bool on);
    bool active() const { return active_.load(std::memory_order_relaxed); }
    // the one plugin whose talkers count ("" = any: Auto detect). A VFO
    // switched to another plugin kept getting the old one's talkers for a
    // few seconds (its queued output) - with a busy 2.4 MHz plugin they
    // stayed in the DF list as if the new decoder had found them
    void set_plugin(const std::string& p);

    // MUSICProcessor::FrameTap
    void add_frame(const Eigen::MatrixXcd& R, uint64_t a, uint64_t b, float rate_hz, double freq_hz, float eig_ratio);
    // DigitalDecoder talker handler (also confirmed frames: TalkerSpan::signal)
    void add_span(const dig::TalkerSpan& s);
    // DigitalDecoder spatial handler (array plugins)
    void add_spatial(const dig::SpatialReport& s);
    // Digital squelch: on while the VFO's squelch is "Digital" (the pipeline,
    // every block). The stream is kept (as for packets) and every piece the
    // decoder CONFIRMED - valid frames with their samples, talkers'
    // transmissions, packets - is accumulated as the covariance of exactly
    // those samples; update() publishes MUSIC on it as the VFO's own DoA
    // (MUSICProcessor::publishFromCovariance; the processor's own frames are
    // held back meanwhile), averaged like its frames (the Averaging setting).
    // Nothing before, between or after the frames gets in.
    void set_digital(bool on);
    bool digital() const { return dig_on_.load(std::memory_order_relaxed); }
    // Pipeline, after MUSIC (same gate: no calibration / retune hold), while
    // wants_blocks(): the stream packets are cut from
    bool wants_blocks() const { return want_blocks_.load(std::memory_order_relaxed); }
    void add_block(const SharedDecimator::MultiChannelDecimated& d);
    // kp::Host::keep_stream of a plugin of this VFO (decoder worker): seconds
    // wanted, 0 = withdrawn. The VFO's plugin's request counts (any in Auto
    // detect: the longest); the stream follows at the next block
    void keep_stream(const std::string& plugin, double want_s);
    // the stream kept for the packets now (s; 0 = none): the grant, or the
    // default ring's length - what the plugins that asked are told
    double stream_kept_s() const { return kept_s_.load(std::memory_order_relaxed); }

    void reset();

    // Matches the waiting frames to talkers and re-runs MUSIC (mp) on what
    // changed; the frames matched since the last call go to *out
    // (and, with the Digital squelch, publishes the VFO's DoA on mp)
    void update(MUSICProcessor& mp, std::vector<TalkerFrame>* out);
    std::vector<TalkerInfo> snapshot() const;
    // 📏 whose transmission the stream samples [a, b) are (a VFO level moment,
    // rdf_mapper.cpp), by the spans as frames are matched: 1 = one named
    // talker's span holds them and no other span touches them (*id) - closed,
    // or open and already reported `settle` samples past b (a radio's next
    // link control came since: P25 extends the old talker's span over a new
    // radio's first frames until its LDU1 names it); 0 = not known yet (no
    // span there yet, one may still grow over them / its radio isn't named /
    // a channel != 0 for CHANNEL_HOLD_MS - age_ms = how old they are); -1 =
    // no single talker (two spans, or across a span's start / end)
    int talker_at(uint64_t a, uint64_t b, uint64_t settle, int64_t age_ms, std::string* id) const;
    PacketStats packet_stats() const;
    // the packets with a position committed since the last call (only while
    // the array calibration collects)
    void take_cal(std::vector<CalPacket>* out);

private:
    std::atomic<bool> active_{false};
    std::string plugin_;   // set_plugin (mu_)
    std::map<std::string, double> keep_req_;   // (mu_) plugin -> seconds asked (kp::Host::keep_stream)
    std::atomic<double> want_keep_{0};         // what counts of them (0 = none)
    std::atomic<double> kept_s_{0};            // stream_kept_s
    void update_want_locked();
    mutable std::mutex mu_;

    struct Frame {
        Eigen::MatrixXcd R;
        uint64_t a, b;
        float rate;
        double freq;
        int64_t stamp_ms;
    };
    std::deque<Frame> frames_;
    // spatial reports not yet run through MUSIC as mobile DF records
    struct SpFrame { std::string id, label; Eigen::MatrixXcd R; int64_t stamp_ms; bool label_private = false; };
    std::deque<SpFrame> sp_frames_;

    struct Span {
        std::string plugin, id, label;
        uint64_t start, end;
        bool closed;
        int channel;
        uint64_t seq;              // transmission number (unique)
        int64_t updated_ms;
        bool label_private = false;   // its label's (dig::TalkerSpan::label_private; moves with the label)
    };
    std::deque<Span> spans_;

    struct Talker {
        TalkerInfo info;
        uint64_t seq = 0;          // the transmission R sums
        Eigen::MatrixXcd R;        // sum of n * R_frame over it
        double w = 0;              // sum of n
        bool dirty = false;
        int64_t open_ms = 0;       // its open span was last reported (for active)
        // packet talkers: R / w decay with stream time
        double last_s = 0;         // stream time of the latest packet
        int64_t spec_t_ms = 0;     // packet talkers: the newest samples' time (tx_end_ms) of the job computing
        int64_t hist_t_ms = 0;     // ... and of the bearing in info.doa now (its hist row's time)
        int64_t computed_ms = 0, hist_ms = 0;
        int64_t air_ms = 0;        // packet talkers: the air time of the newest packet (report time - lag)
        int npk = 0;               // packets since the last recomputation
        // transmissions' lengths: the span info.dur_s is of, the earlier ones' sum
        uint64_t dur_seq = ~0ull;
        double air_done = 0;
        bool coded = false;        // its latest packet came with its own covariance (MUSIC: one source)
        bool late = false;         // has packets of a granted stream (their times / hist rows are the samples')
        // the clock last_s is on: -1 none yet, 0 the default stream's (position /
        // rate), 1 a granted stream's (CutInfo::ts); a packet on the other one
        // is a discontinuity (bridged by wall time: wall_ms)
        int clk = -1;
        int64_t wall_ms = 0;       // the newest samples summed (wall clock; the report time on the default stream)
    };
    std::map<std::string, Talker> talkers_;

    // packets waiting PACKET_HOLD_MS for an overlapping one (then committed)
    struct Packet {
        std::string plugin, id, label;
        uint64_t a, b;
        float rate;
        double freq, bw, avg;      // channel (NAN = whole VFO), averaging
        Eigen::MatrixXcd R;        // trace-normalised
        int64_t stamp_ms;
        bool bad = false;          // overlaps another talker's packet
        double lat = NAN, lon = NAN, alt_m = NAN;   // where its talker was (NAN = unknown)
        double keep = 0;           // kp::Talker::keep_s
        double lag = NAN;          // how long after its end it was reported (s)
        bool coded = false;        // R = the plugin's own covariance (kp::Talker::cov)
        int64_t t0_ms = 0, t1_ms = 0;   // its samples' wall-clock times (stamp_ms less the lag)
        // cut from a granted longer stream (kp::Host::keep_stream): only such
        // packets are late-packet aware (weighted and timed by their samples,
        // the late-overlap rule); every other one is handled as before it
        bool granted = false;
        double ts = 0;             // granted: its stream time (s, continuous over rate changes: CutInfo)
        double kept = 0;           // granted: the stream kept when it was cut (s)
        uint64_t epoch = 0;        // granted: the ring's epoch (positions comparable within one)
        bool label_private = false;   // dig::TalkerSpan::label_private
    };
    // committed packets still inside the stream kept: a late packet overlapping
    // one of another talker takes it out of its talker's sum again
    struct Done {
        std::string id;
        uint64_t a, b;
        float rate;
        double freq, bw;
        double ts;                 // its stream time (s) as summed
        Eigen::MatrixXcd R;        // as summed (weight 1 at ts)
        bool coded;                // the plugin's own covariance: never taken out (it holds its own transmitter)
        bool gone = false;
        uint64_t epoch = 0;        // the ring's epoch its positions belong to
    };
    std::deque<Done> done_;
    void withdraw_locked(Done& d, int64_t now);
    void prune_done_locked(uint64_t low, uint64_t epoch);
    std::vector<CalPacket> cal_;   // for take_cal
    std::deque<Packet> packets_;
    std::atomic<bool> want_blocks_{false};
    int64_t last_packet_ms_ = 0;
    void add_packet(const dig::TalkerSpan& s);
    void commit_packet_locked(Packet& p, int64_t now);
    PacketStats pstats_;                       // (mu_) drops = the latest DROPS_KEPT
    std::deque<std::pair<int64_t, double>> lags_;   // (mu_) (when, lag s) of the last minute
    void packet_drop_locked(const std::string& id, char why, double lag_s, int64_t t);

    // per-chunk covariances (upper triangle, row-major) of the stream
    mutable std::mutex ring_mu_;
    int ring_m_ = 0, ring_tri_ = 0;
    float ring_rate_ = 0;
    size_t ring_cap_ = 0;
    std::vector<std::complex<float>> ring_;
    std::vector<uint64_t> ring_tag_;       // chunk number + 1 held by the slot (0 = none)
    std::vector<std::complex<float>> part_;   // the chunk being summed
    uint64_t part_chunk_ = ~0ull;
    int part_n_ = 0;
    uint64_t ring_next_ = ~0ull;           // stream position the next block should start at
    // the stream itself (rate <= RAW_MAX_RATE): sample p of antenna k at
    // raw_[(p % raw_cap_) * ring_m_ + k], held for raw_lo_ <= p < raw_hi_
    bool raw_mode_ = false;
    std::vector<std::complex<float>> raw_;
    size_t raw_cap_ = 0;
    uint64_t raw_lo_ = 0, raw_hi_ = 0;
    // above RAW_MAX_RATE once a packet named a channel <= WIDE_CHAN_MAX_BW:
    // raw mode with the samples in wide_raw_ (16-bit, same layout as raw_)
    std::atomic<bool> want_wide_{false};
    // the VFO stream's newest sample and rate (every block, kept or not): how far a packet the plugin coded itself
    // (its own covariance - no stream kept) lies behind the stream when it is reported - its air time
    std::atomic<uint64_t> head_pos_{0};
    std::atomic<float> head_rate_{0.f};
    bool wide_ = false;
    void put16(const std::complex<float>* const* ch, int m, size_t n, float scale, uint64_t pos);
    std::vector<std::complex<int16_t>> wide_raw_;
    // a granted longer stream (rate <= RAW_MAX_RATE): raw mode with the samples
    // as 16-bit in wide_raw_ (x keep_scale_), raw_cap_ = the grant
    bool keep_ = false;
    bool raw16_ = false;       // raw mode's samples are in wide_raw_ (16-bit: wide_, or a grant above KEEP_FLOAT_MAX_RATE)
    double keep_want_ = 0;     // the request the ring was made for
    int64_t keep_changed_ms_ = 0;   // when a changed request last remade the ring (KEEP_CHANGE_MIN_MS)
    uint64_t ring_made_ = 0;   // rings made (tests: none without a reason)
    // stream time: sample p of the current epoch is at sec0_ + (p - pos0_) /
    // ring_rate_ s; a new epoch (rate change, positions jumping) continues
    // from the head's time, so a talker's stream clock never runs backwards
    uint64_t epoch_ = 1, pos0_ = 0;
    // when the last block came (wall clock): the stream clock follows wall time
    // across a freed ring or positions going back (resume_sec)
    int64_t head_wall_ms_ = 0;
    // a granted ring being remade keeping its samples, by some VFO (one at a time)
    static std::atomic<bool> carry_busy_;
    double resume_sec(size_t n, double rate) const;
    double sec0_ = 0;
    double head_sec() const { return raw_mode_ && ring_rate_ > 0 ? sec0_ + static_cast<double>(raw_hi_ - pos0_) / ring_rate_ : sec0_; }
    void new_epoch(uint64_t pos, double sec);
    double keep_s_ = 0;        // granted (s)
    float keep_scale_ = 1;
    int keep_bw_ = 0;          // the bandwidth keep_scale_ is for
    double keep_bytes_ = 0;    // its share of KEEP_TOTAL_BYTES
    uint64_t keep_gen_seen_ = 0;   // the budget's generation at the last grant (a smaller one is retried when it moves)
    void release_keep_locked();
    void free_ring();
    // false: not all of [a, b) is held (*why: 'l' late - gone from a full
    // ring, 'g' a gap - the ring started after a, 'e' early - b not in it
    // yet, 'x' other). freq / bw: the channel to filter out (raw mode only;
    // NAN = the whole VFO). *lag_s: how far the stream is past b
    // what packet_cov says about the stream it cut from (raw mode)
    struct CutInfo {
        bool granted = false;      // a granted longer stream (keep_)
        double ts = 0;             // the packet's stream time (s): continuous over rate changes and gaps
        double kept = 0;           // the stream kept (s)
        uint64_t epoch = 0;        // positions comparable within one epoch (a rate change / jump starts a new one)
    };
    bool packet_cov(uint64_t a, uint64_t b, double freq, double bw, Eigen::MatrixXcd* R,
                    char* why = nullptr, double* lag_s = nullptr, CutInfo* cut = nullptr) const;
    // (takes the caller's ring_mu_ lock: with a channel the samples are copied
    // out and the lock released before the filter runs)
    bool packet_cov_raw(std::unique_lock<std::mutex>& lk, uint64_t a, uint64_t b, double freq, double bw,
                        Eigen::MatrixXcd* R, char* why) const;
    bool packet_cov_wide(uint64_t a, uint64_t b, double freq, double bw, Eigen::MatrixXcd* R, char* why) const;
    char raw_miss(uint64_t a, uint64_t b, uint64_t half) const;   // why [a - half, b + half) isn't held

    // digital squelch
    std::atomic<bool> dig_on_{false};
    uint64_t dig_done_ = 0;        // stream position up to which confirmed samples were taken
    Eigen::MatrixXcd dig_R_;       // sum of n * R of the pieces confirmed since the last publish
    double dig_w_ = 0;
    int64_t dig_pub_ms_ = 0;
    Eigen::MatrixXcd dig_avg_;     // what was published (update() only)
    void dig_confirm(uint64_t a, uint64_t b);              // a confirmed piece of the stream
    void dig_add_locked(const Eigen::MatrixXcd& R, double n);
    uint64_t ring_low() const;     // oldest stream position the ring still holds (ring_mu_ held)

    uint64_t next_seq_ = 1;
    double freq_ = 0;              // MUSIC frequency of the frames (0 = none yet)
    int64_t recompute_ms_ = 0;

    void reset_locked();
    void prune_locked(int64_t now);
};

}  // namespace tdoa
