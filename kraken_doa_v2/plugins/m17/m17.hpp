#pragma once

// M17 receiver (m17.cpp): 48 kHz complex -> FM discriminator -> RRC 0.5 ->
// sync search / 40 ms frame grid -> LSF, stream, packet and BERT frames
// (m17_coding.hpp) -> calls, talkers, Codec 2 voice, META (text, GNSS,
// extended callsigns), packets.

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "dig_common.hpp"
#include "dig_fec.hpp"
#include "dig_vocoder.hpp"
#include "kraken_plugin.hpp"
#include "m17_coding.hpp"

namespace m17 {

class Receiver {
public:
    explicit Receiver(kp::Host& h);
    void process(const kp::cf* x, size_t n);
    void reset();

    // thresholds (documented and tested in docs/dev/plugin-m17.md): a sync
    // candidate needs a normalized 8-symbol correlation of SYNC_THRESHOLD
    // and, off the grid, plausible levels (m17.cpp ACQ_*); a frame passes
    // only when its convolutional code re-encodes to within MAX_ERR[kind]
    // of the received bits (MAX_ERR_GRID on the 40 ms grid of a
    // transmission already received) and passes its own check: LSF CRC;
    // LICH Golay with at most LICH_MAX_ERR corrections, counter <= 5 and,
    // on the grid, the next in turn; packet counter; BERT PRBS9
    // (BERT_MAX_CHK of its 188 recursion checks may fail). Packet frames
    // are taken only on the grid of a packet-mode LSF (no LICH: a packet
    // can't be joined late). The grid is followed through MAX_MISS failed
    // frames in a row.
    static constexpr float SYNC_THRESHOLD = 0.85f;
    static constexpr int MAX_ERR[4] = {28, 26, -1, 40};        // LSF / STREAM / PACKET / BERT, of 368 / 272 / 368 / 368 bits
    static constexpr int MAX_ERR_GRID[4] = {28, 30, 36, 44};
    static constexpr int BERT_MAX_CHK = 30;
    static constexpr int LICH_MAX_ERR = 8;                      // Golay corrections over the 4 LICH words
    static constexpr int MAX_MISS = 6;

private:
    kp::Host& host_;
    double t0_ = 0;                          // host.time() of input sample 0
    std::vector<float> lp_;                  // channel filter taps
    std::vector<kp::cf> lph_;                // its history, twice over
    size_t lpos_ = 0;
    kp::cf lprev_{1, 0};
    std::vector<float> disc_;                // discriminator output (Hz)
    void front(const kp::cf* x, size_t n);
    std::vector<float> taps_, hist_;
    size_t hpos_ = 0;
    dig::SampleBuf buf_;                     // RRC output (Hz), absolute input sample indexes
    float tmpl_[2][SYNC_SYMS];               // normalized LSF (= -STREAM) / PACKET (= -BERT) sync templates
    float cring_[2][32] = {{0}};             // correlation of the last 32 samples per template
    struct Peak { bool active = false; float best = 0; int64_t idx = 0; int tpl = 0; int age = 0; } pk_;
    struct Job { int64_t sync_end; int tpl; float sign; bool tracked; };
    std::deque<Job> jobs_;
    int64_t expect_ = -1;                    // sync end of the next frame on the grid
    int misses_ = 0;
    int64_t last_sync_ = -1;
    int expect_kind_ = STREAM;               // what the grid expects next
    float pol_ = 1.0f;                       // polarity of the last good frame
    float trk_scale_ = 0, trk_center_ = 0;   // levels of the last good frames (Hz per level, Hz)
    bool dump_ = false;                      // KRAKEN_M17_DUMP: frames to stderr

    void correlate();
    void add_job(int64_t idx, int tpl, float sign);
    void tracked_job();
    void run_jobs();
    bool readable(int64_t sync_end) const;
    bool fit(int64_t sync_end, int kind, float pol, float* scale, float* center, float* resid = nullptr) const;
    bool try_frame(int64_t sync_end, int kind, float pol, float scale, float center, bool grid);
    bool check_eot(int64_t sync_end);
    double t(int64_t idx) const { return t0_ + static_cast<double>(idx) / 48000.0; }

    // the frame being handled: its samples [frame_a_, frame_b_) in input indexes
    int64_t frame_a_ = 0, frame_b_ = 0;

    // --- transmissions ---
    // A stream frame as continuity sees it (docs/dev/plugin-m17.md "One
    // continuous stream")
    struct SFrame {
        int64_t sync = 0, a = 0, b = 0;      // sync end; the frame's input samples [a, b)
        int fn = 0, cnt = 0;                 // frame number (16 bits), LICH counter
        uint8_t chunk[5] = {0};              // its LICH chunk
        uint8_t pay[16] = {0};               // its payload
    };
    // slots from reference (sync, fn15, cnt) to f when f continues it: (a)
    // on its 40 ms grid, (b) the frame number and (c) the LICH counter
    // advanced by as many slots; 0 = not continuous. fn / cnt < 0: free
    int slots(int64_t ref_sync, int ref_fn, int ref_cnt, bool signed_ok, const SFrame& f) const;
    // the candidate: a stream frame that continued neither the stream nor
    // an earlier candidate - the possible first frame of a new transmission,
    // decided by the next stream frame
    struct Cand { bool active = false; SFrame f; } cand_;
    static constexpr int MAX_SLOTS = 25;     // 1 s: a stream continues across at most this many slots
    struct IdRec { int64_t a; int cnt; uint8_t c[5]; };
    struct Tx {
        bool active = false;
        int kind = STREAM;                   // STREAM / PACKET / BERT
        int64_t start = 0, last_end = 0;     // input indexes: first sample, end of the last frame credited
        int64_t span_start = 0;              // the talker span's start
        int64_t last_b = 0;                  // end of the stream's last good frame (credited or not)
        bool from_lsf = false;
        bool have_lsd = false;
        uint8_t lsd[30] = {0};
        TypeInfo type;
        std::string src, dst;
        bool src_call = false;               // src is a callsign (a talker)
        // the stream's last good frame (continuity reference): sync end,
        // frame number (15 bits), LICH counter; -1 = none yet / free
        int64_t ref_sync = -1;
        int ref_fn = -1, ref_cnt = -1;
        // LICH: the six 40-bit chunks of the current superframe
        uint8_t chunk[6][5] = {{0}};
        int chunk_mask = 0;
        // identity chunks (0-2) received, for where a link setup found late begins
        std::deque<IdRec> id_hist;
        bool id_hist_cut = false;            // its oldest entries dropped
        // SUSPECT: an identity chunk contradicted the trusted link setup
        bool suspect = false;
        int64_t sus_a = 0, sus_end = 0;      // the suspect frame's start; the span's end before it
        int sus_frames = 0;
        uint8_t sus_chunk[6][5] = {{0}};
        int sus_mask = 0;
        int frames = 0, lost = 0;
        bool announced = false;
        std::string desc;                    // "SRC → DST"
        // META, each kind reported once per change
        uint8_t text[15][13] = {{0}};
        int text_have = 0, text_n = 0;       // blocks received since the text last changed; its block count
        uint8_t text_seen[15] = {0};         // how often each (up to 2)
        std::string text_done, orig, refl;
        std::string map_id;                  // the id this transmission's position is filed under
        uint8_t gnss_last[14] = {0}, ecd_last[14] = {0};
        bool gnss_seen = false, ecd_seen = false;
        // packet
        std::vector<uint8_t> pkt;
        int pkt_next = 0;
        bool pkt_gap = false;
        // stream data (data / voice + data)
        std::string data;
        int64_t data_bytes = 0;
        // voice
        int voice_frames = 0;
        bool muted_said = false;
        // BERT
        dig::Bits bert;
        int64_t bert_bits = 0, bert_errs = 0;
        bool bert_sync = false;
        m17::Prbs9 prbs;
        int bert_good = 0;
        // signature
        std::string signer;
    } tx_;
    static constexpr int64_t GAP = 48000;    // no frame for 1 s: the transmission is over
    void begin_tx(int kind, bool from_lsf, int64_t a, int64_t b);
    void end_tx(const char* why);
    void apply_lsd(const uint8_t* lsd30, bool from_lsf);
    void lsd_facts();
    void announce();
    void meta(const uint8_t* m14, Meta kind);
    void meta_text(const uint8_t* m14, bool v3);
    void gnss(const uint8_t* m14);
    void talker_frame(int64_t b);
    void on_lsf(const uint8_t* bits240);
    void on_stream(const uint8_t* lich48, const uint8_t* bits144);
    bool stream_continues(const SFrame& f) const;
    void stream_frame(const SFrame& f, int k);
    void trust_lich(const uint8_t* lsd30);
    void confirm_suspect(const SFrame& f);
    void on_packet(const uint8_t* bits206);
    void on_bert(const uint8_t* bits197);
    void packet_done();
    bool voice(const uint8_t* payload16);
    void stream_data(const uint8_t* bytes, int n);
    void tick(int64_t now);
    void gap_end(int64_t a);             // the 1 s rule at a frame starting at a (stream time)
    std::string who() const;

    // voice
    std::unique_ptr<dig::Codec2Stream> c2_;
    std::vector<float> pcm_;

    std::map<std::string, std::string> facts_;
    void fact(const std::string& k, const std::string& v);
    void event(const std::string& text, double dedup_s);
    std::string talker_id_;
};

}  // namespace m17
