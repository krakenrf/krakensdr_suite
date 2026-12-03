#pragma once

// Morse code receiver: every keyed carrier / keyed tone in a 32 kHz VFO.
//
// Carrier finder (whole input, +-12 kHz): 4096-point FFT every 2048 samples
// (7.8 Hz bins, 64 ms), power averaged (~0.4 s); noise per 500 Hz block (its
// median bin), a bin's noise = the highest block median within +-1 kHz (a
// narrow VFO's filtered edges don't look like quiet spectrum); a carrier =
// a narrow line >= FIND_DB over it in 3 successive spectra, not within
// MIN_SEP_HZ of a channel, and not a sideband: AM / FM sidebands come in
// pairs of equal power around their carrier (the most symmetric centre -
// also one with no line of its own, FM keyed with its carrier), and a lone
// line at a channel's AF tone (or twice it) from its carrier is one too.
// Each carrier gets a Channel - ARDF foxes taking turns on one frequency a
// few hundred Hz apart each get their own -, started BACKLOG_S back in the
// input (its first letters are not lost to the finder's averaging).
//
// Channel: mixed to 0 Hz, 96-tap low-pass, decimated to 16 kHz (+-7 kHz).
// Four key observables every 4 ms tick, each low-passed to +-125 Hz
// (192-tap Blackman: a carrier a few hundred Hz away stays out):
//  - CARRIER: |sum z|^2 - A1A (keyed carrier), A2A with the carrier keyed
//  - TONE: the AF tone found in the channel's own spectrum (both sidebands
//    of the same height around the carrier), AM-detected coherently: the
//    two sidebands' sums against the carrier's phase - A2A on a continuous
//    carrier (and with the carrier keyed)
//  - FM: |sum d e^-jwt|^2 of the discriminator d at the tone found in its
//    spectrum - FM MCW of any deviation (above the FM threshold)
//  - SB: |sum z e^-jwt|^2 + |sum z e^+jwt|^2, the two sidebands' powers -
//    narrow FM MCW too weak for the discriminator
// each in five variants (coherent 8 - 64 ms, then averaged). The last 6 s
// of each in dB, split in two by Otsu's threshold: keyed when the two
// levels are far apart for their spread (d'), with >= 3 marks of <= 2 s.
// Auto keys on the observable with the largest d' (in it the shortest
// variant nearly as clear, within half a dot); the carrier only when it
// rises with the tone (FM's falls), the discriminator only when it moves
// with the channel's own sidebands. The key is "on" above the middle (with
// hysteresis). Decisions lag the input by LA_TICKS, and when a channel's
// levels turn keyed the last 3 s are decided again (a transmission's first
// marks). A channel whose line became another carrier's sideband stops
// keying ("shadow").
//
// MorseStream: the key (debounced by ~0.2 dot) as runs; the dot length and
// the detector's mark lengthening ("bias") from the marks themselves (dot =
// u + b, dash = 3u + b), or from one kind of mark and the gaps inside the
// letters (u - b) - so MO (dashes only) and MO5 read right; letters cut at
// 2 units of gap, words at 5 - or between the two clusters of the longer
// gaps (Farnsworth timing) -, both while the gap grows (no waiting for the
// next mark); a transmission ends after max(2 s, 12 units) without a mark.
// Every mark is handed out with its samples, element and the gap before it
// (the plugin checks it against the transmitter's code before using it for
// the DoA); every word with its quality (marks / gaps within the
// tolerances of 1 / 3 / 7 units).
#include "kraken_plugin.hpp"
#include "kraken_fft.hpp"

#include <algorithm>
#include <complex>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace morse {

constexpr int FS = 32000;            // plugin input
constexpr int DEC = 2;
constexpr int FS2 = FS / DEC;        // a channel's rate
constexpr int NTAPS = 96;            // channel low-pass (at FS): +-7 kHz
constexpr double FIR_DELAY = (NTAPS - 1) / 2.0;   // input samples
constexpr int TICK = 64;             // channel samples per tick (4 ms)
constexpr double TICK_S = static_cast<double>(TICK) / FS2;
constexpr int NF = 4096;             // finder FFT
constexpr int HOPF = 2048;
constexpr double BIN_HZ = static_cast<double>(FS) / NF;
constexpr double SEARCH_HZ = 12000;  // carriers within +-this of the VFO centre
constexpr int NS = 1024;             // channel spectrum (15.6 Hz bins, 64 ms)
constexpr double SBIN_HZ = static_cast<double>(FS2) / NS;
constexpr int WIN_TICKS = 1500;      // 6 s of key levels
constexpr int STATS_TICKS = 62;      // levels re-evaluated every 0.25 s
constexpr int LA_TICKS = 64;         // decision lag (0.256 s)
constexpr int MAX_CHANNELS = 8;
constexpr double MIN_SEP_HZ = 400;   // carriers this close share a channel (its observables' filter: > 70 dB down from ~360 Hz)
constexpr double BACKLOG_S = 1.0;
constexpr double TONE_LO_HZ = 250, TONE_HI_HZ = 2700;

using cf = std::complex<float>;

enum KeySrc { SRC_CARRIER = 0, SRC_TONE = 1, SRC_FM = 2, SRC_SB = 3, NSRC = 4 };
// the levels of each observable in five variants: coherent over VC ticks, then
// the power averaged over VS of them - short for fast keying, long for weak
// signals; the clearest that keeps within half a dot is used. By span
constexpr int NVAR = 5;
constexpr int VC[NVAR] = {2, 2, 2, 8, 16};
constexpr int VS[NVAR] = {1, 3, 8, 2, 2};
enum GapClass { GAP_INTRA = 0, GAP_CHAR = 1, GAP_WORD = 2, GAP_START = 3 };
enum ModePick { PICK_AUTO = 0, PICK_CARRIER = 1, PICK_TONE = 2 };

const char* morse_char(const std::string& code);   // ".-" -> "A", nullptr = not a character
const char* morse_code(char c);                    // 'A' -> ".-", nullptr = none

// the two levels of a key observable over the last WIN_TICKS
struct Levels {
    bool ok = false;                 // keyed: two levels far enough apart
    double hi = 0, lo = 0;           // dB
    double contrast = 0;             // hi - lo
    double p_on = 0;                 // share of the window at the upper level
    double sd_hi = 0, sd_lo = 0;
    double dprime = 0;               // contrast / the levels' spread
    int marks = 0;                   // marks in the window
};

// --- streaming Morse decoder ---------------------------------------------------
struct Mark {
    int64_t a = 0, e = 0;            // ticks [a, e)
    char el = '.';                   // '.' / '-'
    int gap_before = GAP_START;      // class of the gap before it
    bool fit = true;                 // its length within the tolerance
    float level_db = 0;              // the key observable's mean level over it (filled by the Receiver)
    int src = -1;                    // ... which observable
};
struct Word {
    std::string text, code;          // "MOE", "-- --- ."
    int64_t a = 0, e = 0;            // ticks: first mark .. end of the last
    double quality = 0;              // share of its marks / gaps that fit 1 / 3 / 7 units
    int elements = 0;                // marks and gaps it was judged on
    int unknown = 0;                 // letters that are no Morse character
    double unit_ticks = 0, bias_ticks = 0;
    double dprime = 0;               // the clarity of the key's levels (filled by the Receiver)
    double contrast = 0;             // ... its two levels apart, dB (filled by the Receiver)
    // the sender's timing as measured, in dots (running means over the
    // transmission, the detector's lengthening taken off): dash, the gaps in a
    // letter, between letters, between words (0 = none seen yet)
    double dash_u = 0, intra_u = 0, char_u = 0, word_u = 0;
};

struct MorseEvents {
    bool tx_start = false;
    int64_t tx_start_at = 0;
    std::vector<Mark> marks;
    std::string chars;               // decoded since the last call (' ' after a word)
    std::vector<Word> words;
    bool tx_end = false;
    int64_t tx_a = 0, tx_e = 0;      // the ended transmission: first mark .. end of its last
};

class MorseStream {
public:
    void reset();
    void restart();                  // a new start, keeping the last speed
    // one tick of the (debounced) key; t = its tick index (increasing by 1)
    void push(bool key, int64_t t, MorseEvents& ev);
    double unit_ticks() const { return unit_; }
    double prior_unit_ticks() const { return prior_; }
    bool in_tx() const { return in_tx_; }
    int64_t tx_start() const { return tx_a_; }

private:
    struct Run { bool on; int64_t a; int len; };
    bool cur_ = false;
    int64_t cur_a_ = 0;
    int curlen_ = 0;
    bool in_tx_ = false;
    int64_t tx_a_ = 0, last_mark_e_ = 0;
    std::vector<Run> runs_;          // this transmission (capped)
    size_t next_ = 0;                // first run not decoded yet (until the unit is known)
    double unit_ = 0, bias_ = 0, prior_ = 0;
    double wcut_ = 5;                // letter / word gap cut, units
    double prior_wcut_ = 0;          // ... of the last transmission
    double char_ticks_ = 0, prior_char_ = 0;   // the letter gap (ticks) now / of the last transmission
    double t_dash_ = 0, t_intra_ = 0, t_char_ = 0, t_word_ = 0;   // timing means, units
    static void mean_in(double& m, double v) { m = m > 0 ? 0.8 * m + 0.2 * v : v; }
    int gap_next_ = GAP_START;
    bool flushed_char_ = false, flushed_word_ = false;
    std::string char_, word_, word_code_;
    int64_t word_a_ = 0, word_e_ = 0;
    int word_fit_ = 0, word_n_ = 0, word_unknown_ = 0;

    bool estimate();
    void decode_run(const Run& r, MorseEvents& ev);
    void ongoing_gap(MorseEvents& ev);
    void flush_char(MorseEvents& ev);
    void flush_word(MorseEvents& ev);
    void end_tx(MorseEvents& ev);
    void add_run(const Run& r, MorseEvents& ev);
};

// what a channel reports from one process() call
struct ChanReport {
    int chan = 0;                    // channel serial
    double freq_hz = 0;              // carrier, Hz from the input's 0 Hz
    MorseEvents ev;
    // tick -> input sample index: idx = tick_origin + tick * TICK * DEC
    double tick_origin = 0;
};

// a channel's state for the facts
struct ChanInfo {
    int chan = 0;
    double freq_hz = 0;
    double tone_hz = 0;              // the AM sidebands' tone (0 = none found)
    double fm_tone_hz = 0;           // the discriminator's tone (0 = none)
    int src = -1;                    // key observable in use (-1 none)
    Levels lv[NSRC];
    int smooth_ticks = 0;
    double wpm = 0;                  // 0 = not known
    bool keying = false;             // a transmission in progress
    double last_key_abs = -1;        // input index of the last tick with a keyed observable
};

class Channel;

class Receiver {
public:
    Receiver();
    ~Receiver();
    void reset();
    void set_pick(int p) { pick_ = p; }
    // the user's settings: carriers within +-hz of the centre (the passband);
    // the AF tone (0 = found by itself); the S/N a key needs (0 = automatic)
    void set_search_hz(double hz) { search_hz_ = std::clamp(hz, 50.0, SEARCH_HZ); }
    void set_tone(double hz) { tone_hz_ = hz >= TONE_LO_HZ && hz <= TONE_HI_HZ ? hz : 0; }
    void set_gate_db(double db) { gate_db_ = std::clamp(db, 0.0, 60.0); }
    double search_hz() const { return search_hz_; }
    void process(const kp::cf* x, size_t n, std::vector<ChanReport>* out);
    int64_t samples() const { return n_in_; }
    std::vector<ChanInfo> channels() const;
    double noise_db() const { return noise_db_; }
    double passband_hz() const { return passband_hz_; }   // the input's measured half-width (0 = not yet)

private:
    struct Cand { double f; double p; int seen; int miss; };
    int pick_ = PICK_AUTO;
    double search_hz_ = SEARCH_HZ, tone_hz_ = 0, gate_db_ = 0, passband_hz_ = 0;
    int64_t n_in_ = 0;
    int next_serial_ = 1;
    std::vector<std::unique_ptr<Channel>> chans_;
    std::vector<Cand> cands_;
    // finder
    kfft_complex* fin_ = nullptr;
    kfft_complex* fout_ = nullptr;
    kfft_plan plan_ = nullptr;
    std::vector<float> win_, pavg_;
    std::vector<kp::cf> ring_;       // the last NF input samples
    size_t ring_pos_ = 0;
    int64_t since_hop_ = 0;
    int spectra_ = 0;
    std::vector<kp::cf> backlog_;    // the last BACKLOG_S of input
    size_t backlog_pos_ = 0;
    double noise_db_ = 0;
    std::vector<std::pair<double, int64_t>> quiet_;   // replaced channels' frequencies (a spur doesn't come back at once)

    void finder();
    void start_channel(double f);
    std::unique_ptr<Channel> make_channel(double f, double am_tone, double fm_tone);
};

}  // namespace morse
