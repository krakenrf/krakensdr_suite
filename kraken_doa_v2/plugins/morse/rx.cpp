#include "rx.hpp"

#include "kraken_dsp.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace morse {

namespace {

// MORSE_FDEBUG=1: the receiver's decisions on stderr (tones, tunes, segments, replays)
bool fdebug() {
    static const bool on = std::getenv("MORSE_FDEBUG") != nullptr;
    return on;
}

// ITU-R M.1677-1 (International Morse code), plus the common prosigns
const char* const MORSE[][2] = {
    {".-", "A"},     {"-...", "B"},   {"-.-.", "C"},   {"-..", "D"},    {".", "E"},      {"..-.", "F"},
    {"--.", "G"},    {"....", "H"},   {"..", "I"},     {".---", "J"},   {"-.-", "K"},    {".-..", "L"},
    {"--", "M"},     {"-.", "N"},     {"---", "O"},    {".--.", "P"},   {"--.-", "Q"},   {".-.", "R"},
    {"...", "S"},    {"-", "T"},      {"..-", "U"},    {"...-", "V"},   {".--", "W"},    {"-..-", "X"},
    {"-.--", "Y"},   {"--..", "Z"},   {"-----", "0"},  {".----", "1"},  {"..---", "2"},  {"...--", "3"},
    {"....-", "4"},  {".....", "5"},  {"-....", "6"},  {"--...", "7"},  {"---..", "8"},  {"----.", "9"},
    {".-.-.-", "."}, {"--..--", ","}, {"..--..", "?"}, {"-..-.", "/"},  {"-...-", "="},  {".-.-.", "+"},
    {"-....-", "-"}, {".--.-.", "@"}, {"---...", ":"}, {".----.", "'"}, {"-.--.", "("},  {"-.--.-", ")"},
    {".-..-.", "\""}, {"...-.-", "<SK>"}, {"-.-.-", "<KA>"}, {"........", "<HH>"}, {"...-.", "<SN>"},
};

double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

float median_f(std::vector<float>& v) {
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}
// the q-quantile (0..1) of v (reordered)
float quantile_f(std::vector<float>& v, double q) {
    if (v.empty()) return 0;
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
    return v[i];
}

// vertex offset of a parabola through three points (-0.5 .. 0.5)
double parabolic(double a, double b, double c) {
    const double d = a - 2 * b + c;
    if (d >= 0) return 0;
    return std::clamp(0.5 * (a - c) / d, -0.5, 0.5);
}

double db(double p) { return 10.0 * std::log10(p + 1e-30); }

constexpr double UMIN = 6;           // ticks: 24 ms (50 WPM)
// 520 ms (2.3 WPM): a PicCon fox sends down to 3 WPM by the book (dot 400
// ms, dash 1.2 s); the range was 4 WPM (75 ticks) and its own 3 WPM ID
// never got a speed. Headroom for a slow sender's timing (+-5 % and 2.5 WPM)
constexpr double UMAX = 130;
constexpr double FIND_DB = 10;       // a carrier over the finder's noise (7.8 Hz bins)
constexpr double NARROW_DB = 8;      // ... and over its neighbourhood 60 - 125 Hz away
constexpr double MIN_CONTRAST_DB = 4;
constexpr double MIN_DPRIME = 4.5;   // the two levels' distance over their spread
constexpr double MAX_RANGE_DB = 60;  // levels further under the peak count as that
constexpr int MIN_MARKS = 3;         // marks in the levels window (STAT_TICKS) for a keyed observable
constexpr double MAX_MARK_S = 2.0;
constexpr double CHAN_IDLE_S = 30 * 60;
constexpr double REPLACE_IDLE_S = 30;
constexpr int64_t REPLAY_TICKS = 750;  // 3 s
constexpr int64_t MUTE_SLACK = 10;     // 40 ms; words are >= 5 units (>= 120 ms at 50 WPM) apart
// a mark this many dots long at the transmission's OWN speed (or this long
// at any speed: over a dash at UMAX) is a steady note - not keying: it ends
// the transmission - and never under LONG_MIN_S (a speed learnt from a
// tune's junk, 46 WPM, made every dash of the next ID a "steady note").
// Invariant: no Morse mark of the range (a dash at UMAX, +5 %, lengthened by
// the detector) is a steady note before its transmission has a speed. The
// last transmission's speed is not used (2026-12-15: after an ID at 20 WPM,
// 6.5 of its dots = 0.39 s, and every dash of the next one at 6 WPM ended
// its transmission: "lower limit seems to be 10 WPM"); LONG_S was 1.2 s, a
// 3 WPM dash
constexpr double LONG_UNITS = 6.5;
constexpr double LONG_S = 1.8;
constexpr double LONG_MIN_S = 0.3;
// tones: a candidate pitch keys when, in its observables rebuilt over the
// last CAND_WINDOW_S of kept samples - or, when that held valid levels with
// too few marks, the last CAND_LONG_S -, its levels are keyed (Levels.ok)
// with >= CAND_MARKS marks <= CAND_MARK_S long and >= CAND_GAPS gaps <=
// CAND_GAP_S between them, and its gaps are quiet (quiet_gaps: what tells it
// from a tune). Invariant: four marks of Morse at any speed of the range fit
// the long window (four dashes at 2.5 WPM: 7.2 s), its dashes are marks (a
// dash at UMAX + 5 %, lengthened: 1.7 s) and its gaps in a letter are short
// gaps (a dot at UMAX: 0.52 s). At 3 s / 0.9 s / 0.45 s (>= 4 WPM) a 3 WPM
// ID never got its tone. A candidate counts a failed check only once
// CAND_LONG_S of it is kept (the spectrum frames are kept that long too:
// the tune before a slow ID is looked for over them)
constexpr double CAND_WINDOW_S = 3.0, CAND_LONG_S = 8.0;
constexpr double CAND_MARK_S = LONG_S, CAND_GAP_S = 0.6;
constexpr int CAND_MARKS = 4, CAND_GAPS = 2;
constexpr double CAND_RECHECK_S = 0.75;
constexpr int CAND_CHECKS = 3;          // candidates checked per statistics pass
constexpr double CAND_BETTER = 1.3;     // a keyed candidate replaces a keyed tone only this much clearer (d')
// two pitches keyed alike up to a sub-tone's pitch apart (COMB_MAX_HZ): one
// is the other's product with the sub-tone (FM's RF sidebands at tone +-
// sub-tone) or the same note seen through the other's observable (+-125 Hz);
// in an FM carrier at any distance (a tune's note keyed along). The tone is
// the one whose discriminator line in the marks is PRODUCT_RATIO stronger
constexpr double PRODUCT_RATIO = 2.0;
constexpr float SIDE_ASYM = 10;         // a discriminator line whose RF sidebands differ this much (10 dB) is another carrier
constexpr double SAME_KEYING = 0.7;     // two pitches' marks this alike (shared / all ticks on): the same Morse
constexpr int WARM = 20;               // ticks before a fresh observable's levels are valid (its low-pass + smoothing)
constexpr float GATED = -400;           // a level not counted (the FM observable with no carrier)
// carrier bursts: up when the power (+-5 kHz, then the signal's width) is
// UP_DB over the noise for 3 decisions, down under DOWN_DB for 5; a change
// inside a burst when, over the last NC ticks against the segment's
// reference, the mean frequency moves FREQ_STEP_HZ or the slow envelope's
// variance (two carriers beating) MIX_STEP - for
// PERSIST ticks
constexpr double UP_DB = 2.0, DOWN_DB = 1.0;
constexpr int NC = 50, PERSIST = 25, SETTLE = 10, REF_N = 75;
constexpr double FREQ_STEP_HZ = 15, MIX_STEP = 0.06;
constexpr int EDGE_TICKS = 24;          // the FM observable counts from this long after carrier-up (and before down)
constexpr int CUT_NEAR_CARRIER = 12;    // a mark starting this close to carrier-up may have started before it
constexpr double HELD_S = 2.0;           // a carrier burst this long is held through the marks (not keyed with them)
constexpr double CARRIER_CUT_HZ = 3500;  // the carrier filter: an FM fox's ID and tune; a neighbour 5 kHz away out
constexpr double COMB_MIN_HZ = 60;       // a sub-tone comb's spacing (CTCSS 67 - 254 Hz)
constexpr double COMB_MAX_HZ = 260;
constexpr int COMB_MISS = 3;             // a comb's chain goes on over this many empty positions in a row (Bessel zeros)
constexpr double COMB_SPAN_HZ = 3000;    // ... this far from its first line (800 Hz on 67 Hz: +-13 lines, +-0.9 kHz)
constexpr size_t NOISE_STEADY_N = 16;   // the finder's noise over this many spectra (1 s) ...
constexpr double NOISE_STEADY_DB = 1;   // ... within this: steady
constexpr double FM_SIDE_HZ = 10000;     // an FM fox's sidebands reach this far: a tune's 3.1 kHz note's 3rd (9.3 kHz) at <= 5 kHz deviation
constexpr double COMB_MEMORY_S = 6;      // a comb's lines remembered this long (their fading average after carrier-down)
constexpr double SUBTONE_HOLD_S = 2.5;     // ... kept over a carrier gap this long (heimdall's calibration burst: ~1 s)
constexpr double SUBTONE_CENTRE_HZ = 40;   // a carrier with a sub-tone measured this close to its channel: centred on it
constexpr double BLOCK_LOW_Q = 0.1;      // a finder block's level for its passband: its 10 % quantile (noise between lines)
constexpr double NOISE_BLOCK_Q = 0.25;   // the noise: the passband's blocks' 25 % quantile (a signal fills fewer than 3 in 4)
constexpr double TUNE_HI_HZ = 3500;      // a tune's notes are looked for up to here (a PicCon tune: 680 - 3080 Hz)
constexpr double SUBTONE_SHORT_A = 0.25;  // the sub-tone over the last ~4 spectrum frames (0.26 s)
constexpr int SUBTONE_CHANGE_FRAMES = 4;   // ... differing from the segment's this many frames in a row: another transmitter (or this one changed)
constexpr int SUBTONE_APPEAR_FRAMES = 8;   // ... a sub-tone appearing on a carrier without one: this many frames, at one pitch
constexpr double SUBTONE_SAME_HZ = 8;      // two sub-tone readings this close are one (half a bin)
// a sub-tone gone from the short window: its bins' power SUBTONE_GONE under
// the segment's mean there (FM: the discriminator's sub-tone does not fade
// with the carrier's level; a voice over it raises the median, not this)
// - and one appearing that much over the segment's mean at its pitch
constexpr double SUBTONE_GONE = 0.1;
constexpr int AFC_BINS = 2;              // the carrier AFC looks this far (31 Hz): under half the lowest sub-tone (67 Hz), never onto a comb line
// another note (a tune) in a pitch's gaps: a 64 ms frame wholly in a gap
// between two marks (each within BUSY_SPAN_S), at least QUIET_FRAMES such
// frames, with another line within BUSY_DB of the pitch's own marks (the
// discriminator's spectrum, the channel's) and over its bin's median by
// BUSY_OVER (13 dB; noise: ~1 frame in 6000) - in the channel a sideband
// pair, each BUSY_PAIR_OVER (8.5 dB) over its bins' medians
constexpr double BUSY_SPAN_S = 0.5;
constexpr double BUSY_DB[2] = {12, 6};
constexpr float BUSY_OVER = 20;
constexpr float BUSY_PAIR_OVER = 7;
// ... and in the discriminator a LINE: LINE_OVER over the bins LINE_NB away
// on both sides (a keyed tone's onset spreads smoothly over hundreds of Hz
// below it, 20 dB over a strong signal's floor: a "tune" in an ID's first
// dash, its K read as T)
constexpr int LINE_NB = 4;
constexpr float LINE_OVER = 4;
constexpr int QUIET_FRAMES = 3;
constexpr int BG_GAP_FRAMES = 4;      // gap frames for the channel view's background in a gap (a sub-tone carrier)
constexpr double CHANGE_SIGMAS = 4;     // a segment change: also this many times the measure's own spread
constexpr double SIGMA_RATE = 0.01;     // ... learnt over ~100 ticks
constexpr double LOCK_S = 30;           // a tone that read a clear word stays (no carrier tracked: this long)
constexpr double END_S = 2.0;           // a transmission is over after this pause at least (over a letter gap at UMAX)
// the tone's lock carried to the carrier's next burst: frequency and
// sub-tone this close; a new pitch then needs marks of two lengths, the
// longer DASH_MIN .. DASH_MAX x the shorter
constexpr double LOCK_HZ = 12, LOCK_CTCSS_HZ = 1.5;
constexpr double DASH_MIN = 2.2, DASH_MAX = 5.0;
// a mark's edge in a 64 ms frame spreads the tone's own line this far (bins
// 5 - 6 x 15.6 Hz off reached 20 - 65 x the median: an FM fox's tune read
// the ID's first dash as a tune; its harmonics' bins stay narrow - a tune
// note 120 Hz from the third harmonic was missed)
constexpr double KEY_SPLAT_HZ = 110;
constexpr double FM_SEEN_S = 30;         // the discriminator read the keying this recently: an FM tone
constexpr int FRAME_TICKS = NS / TICK;   // a channel spectrum frame (64 ms): the tune detector's resolution
// P2, the tune / ID boundary's judge: a SOUND RUN is a stretch of the
// discriminator's spectrum frames with a line at any pitch (the sub-tone's
// comb aside), bounded by frames quiet on every pitch; a run with a line at
// another pitch than the ID's anywhere in it is tune, all of it. A line:
// SOUND_OVER x its bin's noise mean (a bin's noise power is exponential: over
// 20 x its mean once in e^20 - over the ~210 bins of a frame, no false sound
// bridges the 0.45 s pause after a tune; at 5 x, 11 of 150 random foxes had
// their ID's first mark joined to the tune, at 10 x the pause sounded in 9
// frames of 150 foxes). The noise mean: the bin's 20 % quantile over the kept
// frames / 0.223 (the exponential's 20 % quantile; a note or a slow ID's
// marks fill far fewer than 80 % of the frames of one bin)
constexpr float SOUND_OVER = 20;
constexpr float NOISE_Q20 = 0.223f;
constexpr int RUN_NOISE_FRAMES = 48;   // (3 s: the estimate within ~30 % of itself)
// a NOTE: a line holding one pitch (+-NOTE_BINS, 31 Hz) through NOTE_FRAMES
// frames in a row. A tune's shortest note, 0.35 s (the 50 ms blip only
// follows notes), covers 4 whole 64 ms frames at least; 2 leaves 2 of margin
// (for a note's line to fall under SOUND_OVER in one of its frames). An edge,
// a click or a thump lasts one frame (two where it straddles a frame boundary
// at another pitch each)
constexpr int NOTE_BINS = 2;
constexpr int NOTE_FRAMES = 2;

}  // namespace

const char* morse_char(const std::string& code) {
    for (const auto& m : MORSE)
        if (code == m[0]) return m[1];
    return nullptr;
}

const char* morse_code(char c) {
    const char s[2] = {c, 0};
    for (const auto& m : MORSE)
        if (std::strcmp(m[1], s) == 0) return m[0];
    return nullptr;
}

// =============================================================================
// MorseStream
// =============================================================================
void MorseStream::reset() {
    cur_ = false;
    cur_a_ = 0;
    curlen_ = 0;
    in_tx_ = false;
    started_ = false;
    runs_.clear();
    next_ = 0;
    unit_ = bias_ = prior_ = 0;
    gap_next_ = GAP_START;
    flushed_char_ = flushed_word_ = false;
    char_.clear();
    word_.clear();
    word_code_.clear();
    word_fit_ = word_n_ = word_unknown_ = 0;
    cut_next_ = word_cut_ = false;
    clean_tx_ = 0;
    tx_word_e_ = mute_e_ = -1;
    guessed_ = false;
    given_mark_e_ = -1;
    has_pend_ = false;
    given_words_.clear();
}

static bool own_gap_on() {
    static const bool b = std::getenv("MORSE_NOOWNGAP") == nullptr;
    return b;
}

static bool longnew_on() {
    static const bool b = std::getenv("MORSE_NOLONGNEW") == nullptr;
    return b;
}

static bool reread_off() {
    static const bool b = std::getenv("MORSE_NOREREAD") != nullptr;
    return b;
}

void MorseStream::restart() {
    const double p = prior_;
    reset();
    prior_ = p;
}

void MorseStream::push(bool key, int64_t t, MorseEvents& ev) {
    if (has_pend_) {
        has_pend_ = false;
        if (!in_tx_) {
            in_tx_ = true;
            started_ = false;
            tx_a_ = pend_.a;
            last_mark_e_ = pend_.a + pend_.len;
            runs_.clear();
            next_ = 0;
            unit_ = bias_ = 0;
            wcut_ = 5;
            gap_next_ = GAP_START;
            char_.clear();
            word_.clear();
            word_code_.clear();
            word_fit_ = word_n_ = word_unknown_ = 0;
            flushed_char_ = flushed_word_ = false;
            clean_tx_ = 0;
            tx_word_e_ = -1;
            word_cut_ = false;
            guessed_ = false;
            cut_next_ = first_cut_ = false;
            given_words_.clear();
            add_run(pend_, ev);
        }
    }
    if (curlen_ == 0) {
        // the first tick: a mark already in progress is cut - it starts no transmission
        cur_ = key;
        cur_a_ = t;
        curlen_ = 1;
        return;
    } else if (key == cur_) {
        if (curlen_ < (1 << 30)) curlen_++;   // (saturating: a constant spur for 99 days overflowed it - review C3)
        if (!cur_ && in_tx_) ongoing_gap(ev);
        // a steady note in progress ends the transmission now, not at its end
        if (cur_ && in_tx_ && long_note(curlen_)) add_run(Run{true, cur_a_, curlen_}, ev);
        return;
    } else {
        const Run r{cur_, cur_a_, curlen_};
        cur_ = key;
        cur_a_ = t;
        curlen_ = 1;
        if (in_tx_) add_run(r, ev);
    }
    if (key && !in_tx_) {
        in_tx_ = true;
        started_ = false;            // tx_start goes out with its first real mark (a steady note starts nothing)
        tx_a_ = t;
        last_mark_e_ = t;
        runs_.clear();
        next_ = 0;
        unit_ = bias_ = 0;
        wcut_ = 5;
        gap_next_ = GAP_START;
        char_.clear();
        word_.clear();
        word_code_.clear();
        word_fit_ = word_n_ = word_unknown_ = 0;
        flushed_char_ = flushed_word_ = false;
        clean_tx_ = 0;
        tx_word_e_ = -1;
        word_cut_ = false;
        given_words_.clear();
        // its first mark began where the observable began to see: maybe not its start
        cut_next_ = t - vis_t_ <= vis_near_;
        first_cut_ = cut_next_;
    }
}

bool MorseStream::long_note(int len) const {
    return len * TICK_S > LONG_S ||
           (unit_ > 0 && len > LONG_UNITS * unit_ + std::max(0.0, bias_) && len * TICK_S > LONG_MIN_S);
}

void MorseStream::add_run(const Run& r, MorseEvents& ev) {
    if (fdebug() && std::getenv("MORSE_RDEBUG"))
        std::fprintf(stderr, "RUN %c %.3f len %d unit %.1f prior %.1f\n", r.on ? '+' : '_', r.a * TICK_S, r.len, unit_, prior_);
    if (r.on) {
        // a steady note (a tune's): far longer than a dash at the known speed,
        // or than any Morse mark - no keying. It ends the transmission (the
        // marks before it are decoded) and starts none
        if (long_note(r.len)) {
            if (fdebug())
                std::fprintf(stderr, "LONGNOTE %.2f len %d unit %.1f prior %.1f bias %.1f\n", r.a * TICK_S, r.len, unit_, prior_, bias_);
            if (started_) {
                end_tx(ev);
                // P1: a mark of the range (a dash at UMAX, its transmission
                // with no speed yet, is no steady note) that is "long" only at
                // the transmission's unit is not decided at that unit: the
                // speed came from other marks (a tune's notes read as Morse at
                // 25 WPM, "S5D"), and the first two dashes of a 3.4 WPM O
                // after them ended it and started nothing - TL5PW named over
                // OL5PW. It is the first mark of a new transmission, read at
                // its own speed
                // (at the next tick: the ended transmission's events go out first)
                if (!long_note(r.len) && longnew_on()) {
                    pend_ = r;
                    has_pend_ = true;
                }
            } else {
                in_tx_ = false;      // nothing went out yet: as if it never started
                runs_.clear();
                next_ = 0;
            }
            return;
        }
        if (!started_) {
            started_ = true;
            ev.tx_start = true;
            ev.tx_start_at = tx_a_;
        }
    }
    runs_.push_back(r);
    if (runs_.size() > 800) {
        const size_t cut = 200;
        runs_.erase(runs_.begin(), runs_.begin() + cut);
        next_ = next_ > cut ? next_ - cut : 0;
    }
    if (unit_ <= 0) {
        int marks = 0, gaps = 0;
        for (const auto& x : runs_) (x.on ? marks : gaps)++;
        if (marks >= 4 && gaps >= 3) estimate();
        if (unit_ <= 0) return;
        for (; next_ < runs_.size(); next_++) decode_run(runs_[next_], ev);
        return;
    }
    if (r.on) {
        const double u0 = unit_, b0 = bias_;
        const bool g0 = guessed_;
        // P1: a word's speed comes from its own marks. A unit from one kind
        // of mark is a guess (four equal marks with short gaps: dots of a
        // lengthening variant, or dashes at twice the speed - an "H" after a
        // PicCon tune read "----" at 41 WPM, the fox's 21 WPM ID then "6UZB",
        // a named fox with no bearing for a whole transmission). Once the
        // transmission has both kinds, the unit is measured: what was decided
        // at the guess and reads otherwise at it is not decided - the
        // transmission's runs are read again at the measured unit
        if (estimate() && g0 && !guessed_ && !reread_off() && reread_differs(u0, b0)) reread();
    }
    for (; next_ < runs_.size(); next_++) decode_run(runs_[next_], ev);
}

// the runs decoded so far read otherwise at the unit (u0, b0) they were
// decoded at than at the current one: an element or a gap's class differs
bool MorseStream::reread_differs(double u0, double b0) const {
    auto el = [](const Run& r, double u, double b) { return r.len - b < 2 * u ? 0 : 1; };
    auto gap = [&](const Run& r, double u, double b, double cut) {
        const double g = (r.len + b) / u;
        return g < 2 ? GAP_INTRA : g < cut ? GAP_CHAR : GAP_WORD;
    };
    for (size_t i = 0; i < next_ && i < runs_.size(); i++) {
        const Run& r = runs_[i];
        if (r.on ? el(r, u0, b0) != el(r, unit_, bias_) : gap(r, u0, b0, wcut_) != gap(r, unit_, bias_, wcut_)) return true;
    }
    return false;
}

void MorseStream::reread() {
    if (fdebug())
        std::fprintf(stderr, "REREAD %.2f..: unit %.1f bias %.1f (was a guess)\n", tx_a_ * TICK_S, unit_, bias_);
    next_ = 0;
    gap_next_ = GAP_START;
    char_.clear();
    word_.clear();
    word_code_.clear();
    word_fit_ = word_n_ = word_unknown_ = 0;
    flushed_char_ = flushed_word_ = false;
    clean_tx_ = 0;
    tx_word_e_ = -1;
    t_dash_ = t_intra_ = t_char_ = t_word_ = 0;
    word_cut_ = false;
    cut_next_ = first_cut_;
}

// the dot length u and the detector's mark lengthening b (ticks) from the
// last runs: dot = u + b, dash = 3u + b, gap inside a letter = u - b
bool MorseStream::estimate() {
    const size_t from = runs_.size() > 48 ? runs_.size() - 48 : 0;
    std::vector<double> m, g;
    for (size_t i = from; i < runs_.size(); i++) {
        if (runs_[i].on) {
            // a first mark the observable may have caught in its middle has no length of its own
            // ("S" from t = 0: its cut first dot made the real dots dashes)
            if (first_cut_ && runs_[i].a == tx_a_) continue;
            if (runs_[i].len * TICK_S <= MAX_MARK_S) m.push_back(runs_[i].len);
        } else {
            g.push_back(runs_[i].len);
        }
    }
    if (m.empty()) return false;
    std::sort(m.begin(), m.end());
    {
        // blips (noise through the debounce) are no dots: a dot is >= a third of a dash -
        // one 30 ms blip became the "dot" cluster and the real dots and dashes one kind
        const double floor_len = 0.25 * m[m.size() / 2];
        m.erase(std::remove_if(m.begin(), m.end(), [&](double x) { return x < floor_len; }), m.end());
        if (m.empty()) return false;
    }
    std::sort(g.begin(), g.end());
    double u = 0, b = 0;
    bool two = false;
    if (m.size() >= 2 && m.back() >= 2.0 * m.front()) {
        size_t at = 0;
        double best = 0;
        for (size_t i = 0; i + 1 < m.size(); i++)
            if (m[i + 1] / m[i] > best) {
                best = m[i + 1] / m[i];
                at = i;
            }
        const double dot = median_of(std::vector<double>(m.begin(), m.begin() + at + 1));
        const double dash = median_of(std::vector<double>(m.begin() + at + 1, m.end()));
        if (dash / dot >= 1.8 && dash / dot <= 6) {
            u = (dash - dot) / 2;
            b = (3 * dot - dash) / 2;
            two = true;
        }
    }
    if (!two) {
        const double mm = median_of(m);
        // the gaps inside letters: the shortest cluster of gaps
        double gi = 0;
        if (!g.empty()) {
            const double p20 = g[g.size() / 5];
            std::vector<double> c;
            for (double x : g)
                if (x <= 1.6 * p20) c.push_back(x);
            gi = median_of(c);
        }
        // (no gap at all: a lone mark - the last transmission's dot length
        // decided it; it is the transmission's own marks only now)
        const bool dashes = gi > 0 ? mm >= 2.45 * gi : mm * TICK_S >= 0.2;
        if (gi > 0) {
            if (dashes) {
                u = (mm + gi) / 4;
                b = mm - 3 * u;
            } else {
                u = (mm + gi) / 2;
                b = (mm - gi) / 2;
            }
        } else {
            u = dashes ? mm / 3 : mm;
            b = 0;
        }
    }
    b = std::clamp(b, -0.5 * u, 0.5 * u);
    if (u < UMIN || u > UMAX) return false;
    unit_ = u;
    bias_ = b;
    guessed_ = !two;
    // letter / word gaps: 3 and 7 units - or stretched (Farnsworth timing:
    // letters at one speed, the gaps for a slower one). Two clusters of the
    // gaps over 2 units: the cut between them; one cluster far over 3 units
    // of letter gaps with no word gap seen yet keeps the last cut
    std::vector<double> lg;
    for (double x : g) {
        const double r = (x + b) / u;
        if (r >= 2) lg.push_back(r);
    }
    std::sort(lg.begin(), lg.end());
    double cut = 5;
    if (lg.size() >= 2) {
        size_t at = 0;
        double best = 0;
        for (size_t i = 0; i + 1 < lg.size(); i++)
            if (lg[i + 1] / lg[i] > best) {
                best = lg[i + 1] / lg[i];
                at = i;
            }
        if (best >= 1.6 && lg[at + 1] >= 4.5) cut = std::sqrt(lg[at] * lg[at + 1]);
        else if (lg.front() >= 9) cut = 1.8 * median_of(lg);   // all one kind, far over a word gap's 7:
                                                                     // Farnsworth letter gaps (words have several letters)
        else if (lg.front() >= 5.5) cut = 5;   // all one kind, longer than standard (the cut carried over from
                                               // an earlier transmission to break this tie: its mutant, removing it,
                                               // changed no run of the kit's quick set and no scene - deleted)
    }
    wcut_ = std::clamp(cut, 4.0, 60.0);
    // the letter gap in ticks (the end of a transmission waits for 3.5 of them)
    {
        std::vector<double> cg;
        for (double x : lg)
            if (x < wcut_) cg.push_back(x * u - b);
        if (!cg.empty()) char_ticks_ = median_of(cg);
    }
    return true;
}

void MorseStream::decode_run(const Run& r, MorseEvents& ev) {
    const double u = unit_;
    if (r.on) {
        const double m = r.len - bias_;
        const char el = m < 2 * u ? '.' : '-';
        if (el == '-') mean_in(t_dash_, m / u);
        const bool fit = el == '.' ? std::fabs(m / u - 1) <= 0.5 : std::fabs(m / u - 3) <= 1.2;
        const bool cut = cut_next_;
        cut_next_ = false;
        if (word_.empty() && char_.empty()) {
            word_a_ = r.a;
            word_cut_ = cut;
        }
        char_ += el;
        word_e_ = r.a + r.len;
        word_n_++;
        word_fit_ += fit;
        Mark mk;
        mk.a = r.a;
        mk.e = r.a + r.len;
        mk.el = el;
        mk.gap_before = gap_next_;
        mk.fit = fit;
        mk.cut = cut;
        if (mk.e > mute_e_ && mk.e > given_mark_e_) {
            ev.marks.push_back(mk);
            given_mark_e_ = mk.e;
        }
        gap_next_ = GAP_INTRA;
        flushed_char_ = flushed_word_ = false;
        last_mark_e_ = r.a + r.len;
        return;
    }
    const double g = (r.len + bias_) / u;
    const int cls = g < 2 ? GAP_INTRA : g < wcut_ ? GAP_CHAR : GAP_WORD;
    if (cls == GAP_INTRA) mean_in(t_intra_, g);
    else if (cls == GAP_CHAR) mean_in(t_char_, g);
    else if (r.len * TICK_S < 3.0) mean_in(t_word_, g);
    if (cls == GAP_INTRA) {
        word_n_++;
        word_fit_ += std::fabs(g - 1) <= 0.6;
    } else if (cls == GAP_CHAR) {
        word_n_++;
        word_fit_ += wcut_ > 5.5 ? g >= 2 : std::fabs(g - 3) <= 1.5;
    }
    if (cls >= GAP_CHAR && !flushed_char_) flush_char(ev);
    if (cls == GAP_WORD && !flushed_word_) flush_word(ev);
    gap_next_ = cls;
}

void MorseStream::ongoing_gap(MorseEvents& ev) {
    // over: no mark for 2 s, 12 dots, 1.6 word cuts or 3.5 letter gaps (a
    // Farnsworth sender's 3.7 s word gap at 20/5 WPM is not the end) - all
    // at this transmission's own speed. Invariant: a letter gap of the range
    // (3 dots at UMAX: 1.56 s) never ends a transmission, with or without a
    // speed of its own
    const double end_ticks = std::max({END_S / TICK_S, 12 * unit_, 1.6 * wcut_ * unit_, 3.5 * char_ticks_});
    if (unit_ <= 0) {
        // a short transmission: decode what there is once it is over. (A
        // pause of SHORT_END_S 1 s ended one of a few marks when the last
        // transmission had a speed - a tune's junk marks then started no
        // ID - but a letter gap at 3 WPM is 1.2 s: after a fast ID, a slow
        // one lost every letter but its last. The tune's spans end it now)
        if (curlen_ >= END_S / TICK_S) {
            int marks = 0;
            for (const auto& x : runs_) marks += x.on;
            if (marks >= 2 && estimate())
                for (; next_ < runs_.size(); next_++) decode_run(runs_[next_], ev);
            end_tx(ev);
        }
        return;
    }
    const double g = (curlen_ + bias_) / unit_;
    if (!flushed_char_ && g >= 2 && !char_.empty()) flush_char(ev);
    if (!flushed_word_ && g >= wcut_) flush_word(ev);
    if (curlen_ >= end_ticks) end_tx(ev);
}

void MorseStream::flush_char(MorseEvents& ev) {
    flushed_char_ = true;
    if (char_.empty()) return;
    const char* c = morse_char(char_);
    word_ += c ? c : "?";
    word_unknown_ += !c;
    if (!word_code_.empty()) word_code_ += ' ';
    word_code_ += char_;
    if (word_e_ > mute_e_) ev.chars += c ? c : "?";
    char_.clear();
}

void MorseStream::flush_word(MorseEvents& ev) {
    flush_char(ev);
    flushed_word_ = true;
    if (word_.empty()) return;
    Word w;
    w.text = word_;
    w.code = word_code_;
    w.a = word_a_;
    w.e = word_e_;
    tx_word_e_ = word_e_;
    w.quality = word_n_ ? static_cast<double>(word_fit_) / word_n_ : 0;
    w.elements = word_n_;
    w.unknown = word_unknown_;
    w.unit_ticks = unit_;
    w.bias_ticks = bias_;
    w.dash_u = t_dash_;
    w.intra_u = t_intra_;
    w.char_u = t_char_;
    w.word_u = t_word_;
    w.cut = word_cut_;
    word_cut_ = false;
    // (A replay's first word, seen from less than a word gap at its own
    // speed after an unknown stretch, was cut - at 3 WPM a replay 0.9 s
    // before KK4DQ's second letter once gave "K4DQ", named. Its mutant,
    // removing it, named that 3 WPM KK4DQ in 4 of 4 transmissions instead
    // of 2, no wrong ID in the kit's quick set or a scene - deleted)
    if (fdebug())
        std::fprintf(stderr, "WORD %s [%s] %.2f..%.2f unit %.1f bias %.1f q %.2f cut %d%s\n", w.text.c_str(), w.code.c_str(), w.a * TICK_S,
                     w.e * TICK_S, unit_, bias_, w.quality, w.cut, w.e > mute_e_ ? "" : " (muted)");
    // a clean word gives the next transmission its speed - one with dots and
    // dashes (a word of one mark kind, "IEE" from a tune, has no dot length of its own)
    if (w.unknown == 0 && w.quality >= 0.85 && w.text.size() >= 3 && !w.cut && w.code.find('.') != std::string::npos &&
        w.code.find('-') != std::string::npos)
        clean_tx_++;
    // (a re-read gives no word twice: one read the same at both units went out already)
    bool given = false;
    for (const auto& g : given_words_) given = given || (g.first == w.a && g.second == w.text);
    if (w.e > mute_e_ && !given) {
        ev.words.push_back(w);
        ev.chars += ' ';
        if (given_words_.size() < 64) given_words_.emplace_back(w.a, w.text);
    }
    word_.clear();
    word_code_.clear();
    word_fit_ = word_n_ = word_unknown_ = 0;
}

void MorseStream::end_tx(MorseEvents& ev) {
    if (fdebug())
        std::fprintf(stderr, "ENDTX %.2f..%.2f unit %.1f curlen %d cur %d\n", tx_a_ * TICK_S, last_mark_e_ * TICK_S, unit_, curlen_, cur_);
    if (unit_ > 0) flush_word(ev);
    if (started_) {
        ev.tx_end = true;
        ev.tx_a = tx_a_;
        ev.tx_e = last_mark_e_;
    }
    started_ = false;
    in_tx_ = false;
    cut_next_ = false;
    // the last speed is kept only from Morse that read (a tune's notes or
    // noise set it wrong) - shown in the facts; the next transmission is read
    // at its own speed (P1: what an earlier transmission taught never drops a
    // mark, ends a transmission or classes an element)
    if (clean_tx_ > 0) {
        if (unit_ > 0) prior_ = unit_;
    }
    char_ticks_ = 0;
    unit_ = bias_ = 0;
    t_dash_ = t_intra_ = t_char_ = t_word_ = 0;
    runs_.clear();
    next_ = 0;
    char_.clear();
    word_.clear();
    word_code_.clear();
    word_fit_ = word_n_ = word_unknown_ = 0;
}

// =============================================================================
// Obs: a channel's four key observables, tick by tick, from its 16 kHz
// samples - the live one, and fresh ones over the kept samples (a new tone)
// =============================================================================
namespace {

constexpr int NDT = 31;              // the discriminator's +-5 kHz filter
constexpr int NW = 3 * TICK;         // the observables' low-pass (+-125 Hz)

const std::vector<float>& dtaps() {
    static const std::vector<float> t = kp::fir_lowpass(NDT, 5000.0f, static_cast<float>(FS2));
    return t;
}
const std::vector<float>& wtaps() {
    static const std::vector<float> t = kp::fir_lowpass(NW, 125.0f, static_cast<float>(FS2));
    return t;
}

struct TickOut {
    float lvl[NSRC][NVAR];
};

class Obs {
public:
    Obs() {
        dh_.assign(2 * NDT, kp::cf(0, 0));
        for (auto& r : wr_) r.assign(2 * NW, kp::cf(0, 0));
    }
    void set_t(int64_t t) { t_ = t; }
    int64_t t() const { return t_; }
    double tone() const { return tone_; }
    void set_tone(double f) {
        tone_ = f;
        stu_ = std::polar(1.0f, static_cast<float>(-2.0 * M_PI * f / FS2));
        stl_ = std::conj(stu_);
    }
    float d() const { return d_; }
    // one sample; true when it completed a tick (out filled)
    bool push(kp::cf z, TickOut& out) {
        dh_[dp_] = z;
        dh_[dp_ + NDT] = z;
        dp_ = (dp_ + 1) % NDT;
        {
            const kp::cf* h = &dh_[dp_];
            const auto& t = dtaps();
            float re = 0, im = 0;
            for (int k = 0; k < NDT; k++) {
                re += t[k] * h[k].real();
                im += t[k] * h[k].imag();
            }
            const kp::cf zf(re, im);
            d_ = std::arg(zf * std::conj(zprev_));
            zprev_ = zf;
            zp_ = std::norm(zf);
        }
        wr_[0][wp_] = wr_[0][wp_ + NW] = z;
        wr_[1][wp_] = wr_[1][wp_ + NW] = z * ru_;
        wr_[2][wp_] = wr_[2][wp_ + NW] = z * rl_;
        wr_[3][wp_] = wr_[3][wp_ + NW] = d_ * ru_;
        wp_ = (wp_ + 1) % NW;
        ru_ *= stu_;
        rl_ *= stl_;
        if (++tn_ < TICK) return false;
        tn_ = 0;
        ru_ /= std::abs(ru_);
        rl_ /= std::abs(rl_);
        // each path low-passed to +-125 Hz (Blackman, 3 ticks): a carrier a
        // few hundred Hz away - the next fox - stays out (> 70 dB down past
        // ~360 Hz; a plain sum over the tick let it in at -25 dB)
        kp::cf o[4];
        const auto& wt = wtaps();
        for (int j = 0; j < 4; j++) {
            const kp::cf* h = &wr_[j][wp_];
            float re = 0, im = 0;
            for (int k = 0; k < NW; k++) {
                re += wt[k] * h[k].real();
                im += wt[k] * h[k].imag();
            }
            o[j] = kp::cf(re, im) * static_cast<float>(TICK);
        }
        // AM detected coherently: the sidebands against the carrier's phase
        // (~20 ms average): U e^-jt + conj(L e^-jt) = m |C| e^jphi - twice
        // the amplitude of one sideband, the noise of two
        cref_ += 0.2f * (o[0] - cref_);
        const float cm = std::abs(cref_);
        const kp::cf cr = cm > 0 ? cref_ / cm : kp::cf(1, 0);
        const kp::cf am = (o[1] * std::conj(cr) + std::conj(o[2]) * cr) * 0.70710678f;
        const kp::cf zero(0, 0);
        const bool tn = tone_ > 0;
        const kp::cf v[NSRC][2] = {
            {o[0], zero},
            {tn ? am : zero, zero},
            {tn ? o[3] : zero, zero},
            {tn ? o[1] : zero, tn ? o[2] : zero},
        };
        variants(v, out);
        return true;
    }
    // the power of the last sample through the discriminator's filter (the second look's carrier level)
    float zp() const { return zp_; }
    // the FM observable alone from a discriminator sample kept earlier (the
    // second look): the same path as push() takes for SRC_FM - the other
    // observables stay 0
    bool push_d(float d, TickOut& out) {
        wr_[3][wp_] = wr_[3][wp_ + NW] = d * ru_;
        wp_ = (wp_ + 1) % NW;
        ru_ *= stu_;
        rl_ *= stl_;
        if (++tn_ < TICK) return false;
        tn_ = 0;
        ru_ /= std::abs(ru_);
        rl_ /= std::abs(rl_);
        const auto& wt = wtaps();
        const kp::cf* h = &wr_[3][wp_];
        float re = 0, im = 0;
        for (int k = 0; k < NW; k++) {
            re += wt[k] * h[k].real();
            im += wt[k] * h[k].imag();
        }
        const kp::cf zero(0, 0);
        const kp::cf v[NSRC][2] = {{zero, zero}, {zero, zero}, {kp::cf(re, im) * static_cast<float>(TICK), zero}, {zero, zero}};
        variants(v, out);
        return true;
    }

private:
    double tone_ = 0;
    std::vector<kp::cf> dh_;
    int dp_ = 0;
    kp::cf zprev_{0, 0};
    float d_ = 0, zp_ = 0;
    std::vector<kp::cf> wr_[4];
    int wp_ = 0;
    std::complex<float> ru_{1, 0}, rl_{1, 0}, stu_{1, 0}, stl_{1, 0};
    kp::cf cref_{0, 0};
    int tn_ = 0;
    int64_t t_ = 0;                  // the next tick's index
    kp::cf cring_[NSRC][2][32] = {};
    kp::cf csum_[NSRC][2][NVAR] = {};
    float pring_[NSRC][NVAR][16] = {};
    double psum_[NSRC][NVAR] = {};

    // a tick's sums -> each variant's level: coherent over VC ticks (running
    // complex sums), then the power averaged over VS of them
    void variants(const kp::cf (*v)[2], TickOut& out) {
        const int s32 = static_cast<int>(t_ % 32), s16 = static_cast<int>(t_ % 16);
        const bool exact = t_ % 1024 == 0;   // the running sums recomputed now and then (rounding)
        for (int s = 0; s < NSRC; s++) {
            const int nst = s == SRC_SB ? 2 : 1;
            for (int q = 0; q < NVAR; q++) {
                const int C = VC[q], S = VS[q];
                float p = 0;
                for (int k = 0; k < nst; k++) {
                    kp::cf& cs = csum_[s][k][q];
                    if (exact) {
                        cs = v[s][k];
                        for (int j = 1; j < C; j++) cs += cring_[s][k][(s32 + 32 - j) % 32];
                    } else {
                        cs += v[s][k] - cring_[s][k][(s32 + 32 - C) % 32];
                    }
                    p += std::norm(cs);
                }
                p /= static_cast<float>(C) * C * TICK * TICK;
                double& ps = psum_[s][q];
                ps += p - pring_[s][q][(s16 + 16 - S) % 16];
                pring_[s][q][s16] = p;
                if (exact) {
                    ps = 0;
                    for (int j = 0; j < S; j++) ps += pring_[s][q][(s16 + 16 - j) % 16];
                }
                if (ps < 0) ps = 0;
                out.lvl[s][q] = static_cast<float>(db(ps / S));
            }
            for (int k = 0; k < nst; k++) cring_[s][k][s32] = v[s][k];
        }
        t_++;
    }
};

// the two levels of a window (oldest first; GATED values not counted) by
// Otsu's threshold
Levels levels_of(const float* v, int n, double min_dprime, double gate_db, int min_marks = MIN_MARKS) {
    Levels L;
    float vmin = 1e9f, vmax = -1e9f;
    int have = 0;
    for (int i = 0; i < n; i++) {
        if (v[i] <= GATED) continue;
        vmin = std::min(vmin, v[i]);
        vmax = std::max(vmax, v[i]);
        have++;
    }
    if (have < 100) return L;
    // no receiver has more than ~60 dB in 125 Hz: a key-up of exactly nothing (a noise-free
    // test file) would put the middle 150 dB down
    vmin = std::max(vmin, vmax - static_cast<float>(MAX_RANGE_DB));
    if (vmax - vmin < MIN_CONTRAST_DB) return L;
    const int NB = std::min(240, static_cast<int>((vmax - vmin) / 0.25f) + 1);
    const float bw = (vmax - vmin) / NB + 1e-6f;
    double hn[240] = {}, hs[240] = {}, hq[240] = {};
    for (int i = 0; i < n; i++) {
        if (v[i] <= GATED) continue;
        const float x = std::max(vmin, v[i]);
        const int b = std::min(NB - 1, static_cast<int>((x - vmin) / bw));
        hn[b] += 1;
        hs[b] += x;
        hq[b] += static_cast<double>(x) * x;
    }
    const double N = static_cast<double>(have);
    double tot = 0, totq = 0;
    for (int b = 0; b < NB; b++) tot += hs[b], totq += hq[b];
    double n0 = 0, s0 = 0, q0 = 0, best = -1;
    for (int b = 0; b + 1 < NB; b++) {
        n0 += hn[b];
        s0 += hs[b];
        q0 += hq[b];
        const double n1 = N - n0;
        if (n0 < 1 || n1 < 1) continue;
        const double m0 = s0 / n0, m1 = (tot - s0) / n1;
        const double bv = n0 * n1 * (m1 - m0) * (m1 - m0);
        if (bv > best) {
            best = bv;
            L.lo = m0;
            L.hi = m1;
            L.p_on = n1 / N;
            L.sd_hi = std::sqrt(std::max(0.0, (totq - q0) / n1 - m1 * m1));
            L.sd_lo = std::sqrt(std::max(0.0, q0 / n0 - m0 * m0));
        }
    }
    L.contrast = L.hi - L.lo;
    L.dprime = L.contrast / std::sqrt(0.5 * (L.sd_hi * L.sd_hi + L.sd_lo * L.sd_lo) + 0.01);
    // marks in the window at that threshold, and the longest one
    int marks = 0, run = 0, longest = 0;
    const float thr = static_cast<float>(L.lo + 0.5 * L.contrast);
    for (int i = 0; i < n; i++) {
        if (v[i] > thr) {
            run++;
        } else if (run) {
            marks += run >= 2;
            longest = std::max(longest, run);
            run = 0;
        }
    }
    longest = std::max(longest, run);
    L.marks = marks;
    L.ok = L.contrast >= std::max(MIN_CONTRAST_DB, gate_db) && L.dprime >= min_dprime && L.p_on >= 0.03 && L.p_on <= 0.97 &&
           marks >= min_marks && longest * TICK_S <= MAX_MARK_S;
    return L;
}

// keying in a window at its levels' middle: marks of Morse length with short
// gaps between them - not a steady note
bool morse_keying(const float* v, int n, const Levels& L) {
    if (!L.ok) return false;
    const float thr = static_cast<float>(L.lo + 0.5 * L.contrast);
    int marks = 0, gaps = 0, longm = 0;
    int run = 0, gap = -1;           // gap = -1: no mark yet
    for (int i = 0; i <= n; i++) {
        const bool on = i < n && v[i] > GATED && v[i] > thr;
        const bool gated = i < n && v[i] <= GATED;
        if (on) {
            if (run == 0 && gap >= 2 && gap * TICK_S <= CAND_GAP_S) gaps++;
            run++;
            continue;
        }
        if (run >= 2) {
            if (run * TICK_S <= CAND_MARK_S) marks++;
            else longm++;
            gap = 0;
        } else if (run == 1 && gap >= 0) {
            gap += 1;                // a 1-tick blip is part of the gap
        }
        run = 0;
        if (gated) gap = -1;
        else if (gap >= 0) gap++;
    }
    return marks >= CAND_MARKS && gaps >= CAND_GAPS && 2 * longm <= marks;
}

// =============================================================================
// The second look (docs/dev/plugin-morse.md "Round 4: the second look"):
// once a whole word read on the FM tone observable is in, its START is
// decided again over the kept signal with the word's OWN values frozen - its
// pitch, its mark / gap levels, its dot length -, walking back from its last
// mark. An earlier mark is the word's only at the word's pitch and level, a
// dot or a dash long, after a gap of the code, with the carrier up; the walk
// must END on evidence (a word gap, carrier-up, a mark that is not the
// word's), never for lack of history; every mark of the new reading is the
// word's own (its last too); and the new reading is taken only where the
// rest of the word reads as the decoder read it. Nothing adapts inside it.
// Ported from the offline prototype (job e4d82b8e proto/secondlook.py);
// the constants are its, with its reasons
// =============================================================================
// the letter / word gap cut, dots: between a letter gap (3) and a word gap (7)
constexpr double SL_WCUT = 5.0;
// the gap in a letter / between letters, dots: between 1 and 3
constexpr double SL_LETTER_CUT = 2.0;
// a mark is a dot when |m/u - 1| <= 0.5, a dash when |m/u - 3| <= 1.2; a gap
// fits 1 dot +-0.6 or 3 dots +-1.5 - the stream's own fit tolerances
// (decode_run): marks +-5 % and jitter, the detector's edges
constexpr double SL_DOT_TOL = 0.5, SL_DASH_TOL = 1.2, SL_INTRA_TOL = 0.6, SL_CHAR_TOL = 1.5;
// how far back the look may reach, dots (a word gap stops it first; more
// than 3 letters of the heaviest kind)
constexpr double SL_LOOKBACK_U = 40;
constexpr double SL_LOOKBACK_S = 0.3;
// runs shorter than this many dots are flipped (the stream's key debounce)
constexpr double SL_DEBOUNCE_U = 0.2;
// a word shorter than a callsign (3 letters) is not looked at again
constexpr int SL_MIN_LETTERS = 3;
// a mark reaches the word's mark level: its mean over its middle half >= hi -
// a quarter of the contrast (one transmitter at one deviation: its marks share
// one level; a note leaking in from another pitch through the +-125 Hz filter,
// or a mark half in noise, does not)
constexpr double SL_LEVEL_FRAC = 0.25;
// a mark's pitch is looked for within +-300 Hz of the word's (past the
// observable's filter) and must be the word's own: within 3 Hz or a quarter of
// its own resolution (1 / its length). One oscillator keys the ID; a tune's
// note at another pitch is further
constexpr double SL_PITCH_LOOK = 300, SL_PITCH_TOL_HZ = 3.0, SL_PITCH_TOL_BINS = 0.25;
// the head in question: the decoder's letters holding its first 3 marks (its
// levels turn valid ~3 marks into the ID - MIN_MARKS - and the start is
// replayed with what it knew then)
constexpr int SL_HEAD_MARKS = 3;
// no carrier: the channel's power 6 dB under the word's own carrier level -
// noise alone is >= 10 dB under it at the lowest C/N0 of the envelope
// (50 dBHz in +-5 kHz). Without a carrier the discriminator's noise is as loud
// as a mark: no mark there, and nothing before it is the word's
constexpr double SL_CARRIER_DOWN_DB = 6.0;
// the word's pitch: of its 3 strongest discriminator lines 300 Hz apart (past
// the observable's filter) the one whose levels are clearest (d') - a CTCSS
// line in the tone range is steady, not keyed
constexpr int SL_PITCH_CANDS = 3;
constexpr double SL_PITCH_SEP_HZ = 300;
// a word's end is seen after this much quiet (dots): over a letter gap (3,
// +5 %), and the stream's own shortest word cut (estimate: 4) - it gave the
// word after its own cut, which at book timing is sqrt(3 x 7) = 4.6, under
// SL_WCUT: with 5 no word's end was ever seen when it was given
constexpr double SL_END_U = 4.0;
// samples used after the word's last mark: fewer than the 5 dots the stream
// waits before it gives the word
constexpr double SL_AFTER_U = 4.0;
// the spectra: 32768 points at 16 kHz, 0.49 Hz bins (a mark of the range,
// <= 1.82 s, fits one; the word's span in Hann segments of it, half
// overlapped - the prototype's one FFT of the whole span bounded in memory)
constexpr int SL_NFFT = 32768;
// the history kept for it per channel with a tone: 48 s (a 6-character
// callsign at 3 WPM takes up to ~40 s, plus the word gap before it)
constexpr int64_t SL_HIST_TICKS = 12000;
// the level index -> its centre, raw ticks: a level of span s (VC + VS - 1
// ticks, behind the observable's 1.5-tick low-pass) is centred (s + 1) / 2
// ticks back
constexpr int sl_shift(int span) { return (span + 1) / 2; }

bool second_off() {
    static const bool b = std::getenv("MORSE_NOSECOND") != nullptr;
    return b;
}

struct SlFft {
    float* in = nullptr;
    kfft_complex* out = nullptr;
    kfft_plan plan = nullptr;
    std::vector<float> han;          // Hann over n points, rebuilt per length
    SlFft() {
        in = kfft_alloc_real(SL_NFFT);
        out = kfft_alloc_complex(SL_NFFT / 2 + 1);
        plan = kfft_plan_dft_r2c_1d(SL_NFFT, in, out);
    }
    ~SlFft() {
        kfft_destroy_plan(plan);
        kfft_free(in);
        kfft_free(out);
    }
    // |FFT|^2 of x[0..n) (mean removed, Hann over n, zero-padded), added into P (SL_NFFT / 2 + 1 bins)
    void power_add(const float* x, int n, std::vector<double>& P) {
        double m = 0;
        for (int i = 0; i < n; i++) m += x[i];
        m /= n;
        for (int i = 0; i < n; i++) {
            // numpy's hanning: 0.5 - 0.5 cos(2 pi i / (n - 1))
            const double w = 0.5 - 0.5 * std::cos(2 * M_PI * i / (n - 1));
            in[i] = static_cast<float>((x[i] - m) * w);
        }
        for (int i = n; i < SL_NFFT; i++) in[i] = 0;
        kfft_execute(plan);
        for (int k = 0; k <= SL_NFFT / 2; k++)
            P[static_cast<size_t>(k)] += static_cast<double>(out[k][0]) * out[k][0] + static_cast<double>(out[k][1]) * out[k][1];
    }
};
SlFft& sl_fft() {
    static SlFft f;
    return f;
}
constexpr double SL_DF = static_cast<double>(FS2) / SL_NFFT;

// the peak's frequency (Hz) around bin k of P (parabola through the logs)
double sl_peak(const std::vector<double>& P, int k) {
    const double a = std::log(P[static_cast<size_t>(k - 1)] + 1e-30), b = std::log(P[static_cast<size_t>(k)] + 1e-30),
                 c = std::log(P[static_cast<size_t>(k + 1)] + 1e-30);
    const double den = a - 2 * b + c;
    const double dk = den != 0 ? 0.5 * (a - c) / den : 0.0;
    return (k + std::clamp(dk, -0.5, 0.5)) * SL_DF;
}

// the strongest discriminator line of x[0..n) (one mark) within lo .. hi Hz (NaN: too short / long)
double sl_pitch_of(const float* x, int n, double lo, double hi) {
    if (n < 256 || n > SL_NFFT) return std::nan("");
    std::vector<double> P(SL_NFFT / 2 + 1, 0.0);
    sl_fft().power_add(x, n, P);
    // numpy searchsorted(f, lo) - the first bin at or above
    const int k0 = std::max(1, static_cast<int>(std::ceil(lo / SL_DF))), k1 = std::min(SL_NFFT / 2 - 1, static_cast<int>(std::ceil(hi / SL_DF)));
    if (k1 <= k0) return std::nan("");
    int k = k0;
    for (int i = k0; i < k1; i++)
        if (P[static_cast<size_t>(i)] > P[static_cast<size_t>(k)]) k = i;
    return sl_peak(P, k);
}

// the strongest SL_PITCH_CANDS lines of x[0..n) (the word's span) in the tone
// range, strongest first: ONE transform over the whole span (a keyed
// oscillator adds up coherently over all its marks, a tune's 0.4 s note does
// not - in Hann segments of 2 s, power-averaged, a note became a candidate
// keyed clearer than the ID, "EQ4BON" stayed). Its buffers live for this call
// only: up to 2^20 points (a 6-character callsign at 3 WPM, ~40 s), 16 MB
std::vector<double> sl_lines(const float* x, int n) {
    std::vector<double> out;
    if (n < 256) return out;
    int nfft = SL_NFFT;
    while (nfft < n) nfft *= 2;
    const double df = static_cast<double>(FS2) / nfft;
    std::vector<double> P(static_cast<size_t>(nfft / 2 + 1), 0.0);
    if (nfft == SL_NFFT) {
        sl_fft().power_add(x, n, P);
    } else {
        float* in = kfft_alloc_real(static_cast<size_t>(nfft));
        kfft_complex* fo = kfft_alloc_complex(static_cast<size_t>(nfft / 2 + 1));
        kfft_plan plan = kfft_plan_dft_r2c_1d(nfft, in, fo);
        double m = 0;
        for (int i = 0; i < n; i++) m += x[i];
        m /= n;
        for (int i = 0; i < n; i++) in[i] = static_cast<float>((x[i] - m) * (0.5 - 0.5 * std::cos(2 * M_PI * i / (n - 1))));
        for (int i = n; i < nfft; i++) in[i] = 0;
        kfft_execute(plan);
        for (int k = 0; k <= nfft / 2; k++) P[static_cast<size_t>(k)] = static_cast<double>(fo[k][0]) * fo[k][0] + static_cast<double>(fo[k][1]) * fo[k][1];
        kfft_destroy_plan(plan);
        kfft_free(in);
        kfft_free(fo);
    }
    auto peak = [&](int k) {
        const double a = std::log(P[static_cast<size_t>(k - 1)] + 1e-30), b = std::log(P[static_cast<size_t>(k)] + 1e-30),
                     c = std::log(P[static_cast<size_t>(k + 1)] + 1e-30);
        const double den = a - 2 * b + c;
        const double dk = den != 0 ? 0.5 * (a - c) / den : 0.0;
        return (k + std::clamp(dk, -0.5, 0.5)) * df;
    };
    const int k0 = static_cast<int>(TONE_LO_HZ / df), k1 = static_cast<int>(TONE_HI_HZ / df);
    std::vector<double> Q(P.begin() + k0, P.begin() + k1);
    const int w = static_cast<int>(SL_PITCH_SEP_HZ / df);
    for (int c = 0; c < SL_PITCH_CANDS; c++) {
        int k = 0;
        for (int i = 1; i < static_cast<int>(Q.size()); i++)
            if (Q[static_cast<size_t>(i)] > Q[static_cast<size_t>(k)]) k = i;
        if (Q[static_cast<size_t>(k)] <= 0) break;
        out.push_back(peak(k0 + k));
        for (int i = std::max(0, k - w); i <= std::min(static_cast<int>(Q.size()) - 1, k + w); i++) Q[static_cast<size_t>(i)] = 0;
    }
    return out;
}

// runs of a key: (on, start, length)
struct SlRun { bool on; int a, n; };
std::vector<SlRun> sl_runs(const std::vector<uint8_t>& on) {
    std::vector<SlRun> r;
    int a = 0;
    for (int i = 1; i <= static_cast<int>(on.size()); i++)
        if (i == static_cast<int>(on.size()) || on[static_cast<size_t>(i)] != on[static_cast<size_t>(a)]) {
            r.push_back({on[static_cast<size_t>(a)] != 0, a, i - a});
            a = i;
        }
    return r;
}
// the shortest inner run under mn flipped, again, up to 20 times (the stream's debounce, offline)
void sl_debounce(std::vector<uint8_t>& on, int mn) {
    if (mn <= 1) return;
    for (int it = 0; it < 20; it++) {
        const auto rs = sl_runs(on);
        int best = -1;
        for (int i = 1; i + 1 < static_cast<int>(rs.size()); i++)
            if (rs[static_cast<size_t>(i)].n < mn && (best < 0 || rs[static_cast<size_t>(i)].n < rs[static_cast<size_t>(best)].n)) best = i;
        if (best < 0) break;
        const SlRun& r = rs[static_cast<size_t>(best)];
        for (int k = r.a; k < r.a + r.n; k++) on[static_cast<size_t>(k)] = r.on ? 0 : 1;
    }
}

// the dot length u and the lengthening b (ticks) of marks [a, e): dot = u + b,
// dash = 3u + b, gap in a letter u - b, between letters 3u - b (least squares,
// the classes at the running u, b; from the stream's unit u0)
void sl_fit_ub(const std::vector<std::pair<int, int>>& mk, double u0, double& u, double& b) {
    u = u0;
    b = 0;
    for (int it = 0; it < 4; it++) {
        double s11 = 0, s12 = 0, s22 = 0, r1 = 0, r2 = 0;
        int ny = 0;
        auto row = [&](double x1, double x2, double y) {
            s11 += x1 * x1, s12 += x1 * x2, s22 += x2 * x2, r1 += x1 * y, r2 += x2 * y;
            ny++;
        };
        for (size_t i = 0; i < mk.size(); i++) {
            const double L = mk[i].second - mk[i].first;
            row((L - b) < 2 * u ? 1 : 3, 1, L);
            if (i + 1 < mk.size()) {
                const double g = mk[i + 1].first - mk[i].second;
                const double gu = (g + b) / u;
                if (gu < SL_LETTER_CUT) row(1, -1, g);
                else if (gu < SL_WCUT) row(3, -1, g);
            }
        }
        if (ny < 4) break;
        const double det = s11 * s22 - s12 * s12;
        if (std::fabs(det) < 1e-9) break;
        const double un = (r1 * s22 - r2 * s12) / det, bn = (s11 * r2 - s12 * r1) / det;
        if (!(un >= 0.5 * u0 && un <= 2 * u0)) break;
        u = un;
        b = std::clamp(bn, -0.5 * un, 0.5 * un);
    }
}

}  // namespace

// =============================================================================
// Channel
// =============================================================================
class Channel {
public:
    Channel(int serial, double f, double start_abs) : serial_(serial), start_abs_(start_abs) {
        taps_ = kp::fir_lowpass(NTAPS, 8000.0f, static_cast<float>(FS));
        hist_.assign(2 * NTAPS, kp::cf(0, 0));
        for (float t : taps_) glp_ += static_cast<double>(t) * t;
        set_freq(f);
        for (int s = 0; s < NSRC; s++)
            for (int v = 0; v < NVAR; v++) wdb_[s][v].assign(WIN_TICKS, -300.0f);
        sbuf_ = kfft_alloc_complex(NS);
        sout_ = kfft_alloc_complex(NS);
        splan_ = kfft_plan_dft_1d(NS, sbuf_, sout_, KFFT_FORWARD);
        swin_.resize(NS);
        for (int i = 0; i < NS; i++) swin_[i] = 0.5f - 0.5f * std::cos(2 * kp::PI * i / NS);
        savg_.assign(NS, 0.0f);
        favg_.assign(NS, 0.0f);
        zh_.assign(static_cast<size_t>(HIST_TICKS) * TICK, kp::cf(0, 0));
        cst_.assign(WIN_TICKS, 0);
        uprun_.assign(WIN_TICKS, 0);
        pw_.assign(WIN_TICKS, 0.0f);
        fq_.assign(WIN_TICKS, 0.0f);
        fw_.assign(WIN_TICKS, 0.0f);
        ev_.assign(WIN_TICKS * EPT, 0.0f);
        set_cfilter(CARRIER_CUT_HZ);
        seg_spec_.assign(NS, 0.0);
        seg_dspec_.assign(40, 0.0);
    }
    ~Channel() {
        kfft_destroy_plan(splan_);
        kfft_free(sbuf_);
        kfft_free(sout_);
    }

    int serial() const { return serial_; }
    double freq() const { return fc_; }
    double tone() const { return tone_; }
    double tone_any() const { return tone_; }
    double am_tone() const { return tone_; }
    double fm_tone() const { return tone_; }
    // the user's AF tone (0 = search) and S/N gate (dB, 0 = automatic)
    void set_user(double tone, double gate, double passband) {
        gate_db_ = gate;
        // the highest tone whose sidebands are inside the input's passband
        tone_max_ = passband > 0 ? std::clamp(passband - std::fabs(fc_) - 30, 0.0, TONE_HI_HZ) : TONE_HI_HZ;
        if (tone > 0 && std::fabs(tone - tone_) > 0.5) acquire(tone);
        fixed_tone_ = tone;
    }
    // the noise per input sample (the finder's)
    void set_noise(double sigma2_in, bool steady = false) {
        noise_in_ = sigma2_in;
        noise_steady_ = steady;
    }
    void seed_tones(double am, double fm) {
        const double t = fm > 0 ? fm : am;
        if (t > 0) set_tone_now(t);
    }
    // the finder: this channel's carrier is the centre of a comb of lines (FM
    // with a sub-tone) - its own AFC (the strongest line) would pick a sideband
    void set_comb(bool c) {
        if (c) comb_until_ = t_ + static_cast<int64_t>(10.0 / TICK_S);   // held 10 s (a weak comb is not seen in every spectrum)
    }
    void steer(double f) {
        if (std::fabs(f - fc_) > 2) set_freq(fc_ + 0.5 * (f - fc_));
    }
    double last_seen_abs = 0;        // the finder saw its carrier
    double sub_f = std::nan(""), sub_abs = -1e18;   // its sub-tone carrier, last measured (finder: where and when)
    double last_key_abs = -1;        // a keyed observable
    double created_abs = 0;
    int away = 0;                    // finder spectra without its carrier where another one is near
    int side = 0;                    // finder spectra with its line a sideband of another carrier
    bool shadow = false;             // ... for long: its key stays up
    int pick = PICK_AUTO;
    MorseEvents ev;

    bool in_tx() const { return ms_.in_tx(); }
    // its events were handed out (ev emptied)
    void reported() { sl_next_ = 0; }
    int src() const { return src_; }
    int smoothing_ticks() const { return var_ >= 0 ? VC[var_] + VS[var_] - 1 : 0; }
    // the best variant's levels of an observable
    const Levels& levels(int s) const { return lv_[s][best_var_[s]]; }
    // the dot length of the transmission being read (0 = not known yet):
    // every speed-dependent choice (smoothing, debounce, the cut near a
    // visibility start) uses its own transmission's. The last one's speed
    // chose them between transmissions: after a 3 WPM ID the debounce was
    // 10 ticks (40 ms) and the next one's 31 WPM dots (39 ms) were lost
    double unit_ticks() const { return ms_.unit_ticks(); }
    // ... or the last one's (the facts' speed)
    double shown_unit_ticks() const { return ms_.unit_ticks() > 0 ? ms_.unit_ticks() : ms_.prior_unit_ticks(); }
    bool carrier_up() const { return state_ == UP; }
    const std::vector<Segment>& segments() const { return segs_; }
    // the carrier's last burst before the open one lasted HELD_S or more (or none was seen)
    bool last_burst_held() const {
        int64_t b = -1;
        double a = 0, e = 0;
        for (auto it = segs_.rbegin(); it != segs_.rend(); ++it) {
            if (it->open) continue;
            if (b < 0) {
                b = it->burst;
                e = it->e_abs;
            }
            if (it->burst != b) break;
            a = it->a_abs;
        }
        return b < 0 || e - a >= HELD_S * FS;
    }
    // its carrier tracker saw a carrier at or after input index t
    bool carrier_since(double t) const { return decided_ < 0 || state_ == UNKNOWN || state_ == UP || (last_up_ >= 0 && seg_abs(last_up_) >= t); }
    // the sub-tone its last segments measured (0 = none)
    // a held FM carrier (up HELD_S, FM by its keying or its sub-tone): half its occupied width, else 0
    double fm_half_width() const {
        if (state_ != UP || decided_ < 0 || segs_.empty() || !segs_.back().open || segs_.back().bw_hz <= 0) return 0;
        if (std::isfinite(subtone_carrier())) return segs_.back().bw_hz / 2;
        if (uprun_[static_cast<size_t>(decided_ % WIN_TICKS)] < static_cast<int>(HELD_S / TICK_S)) return 0;
        if (!(fm_seen() || ctcss() > 0 || src_ == SRC_FM)) return 0;
        return segs_.back().bw_hz / 2;
    }
    // the carrier it tracks, up now with a sub-tone: an FM transmitter (a
    // keyed A1A / A2A carrier has no sub-tone), so at once, not after HELD_S -
    // a PicCon fox's tune starts 0.07 s after carrier-up, and at 624 Hz on
    // 94.85 Hz each of its notes' sidebands carries a comb of its own: 17
    // channels on those lines before the 2 s were up. Where: the segment's
    // measured mean frequency (FM's mean is its carrier, however its lines
    // lie), when within MIN_SEP_HZ of the channel (the carriers it shares;
    // further out the tracker measures a neighbour). NaN = none
    double subtone_carrier() const {
        if (state_ != UP || segs_.empty() || !segs_.back().open || !segs_.back().settled) return std::nan("");
        const Segment& g = segs_.back();
        if (g.ctcss_hz <= 0 || std::fabs(g.freq_hz - fc_) >= MIN_SEP_HZ) return std::nan("");
        return g.freq_hz;
    }
    // ... or (hold) the last one, kept over a gap of up to SUBTONE_HOLD_S
    // while the carrier is down or back but not measured again: heimdall's
    // calibration burst (1 s of noise, the antennas off) inside a PicCon
    // fox's ID turned the AM tone search on again, and it took the comb's
    // products as the tone (788 -> 474 -> 1262 Hz; review B3)
    double subtone_held() const {
        const double f = subtone_carrier();
        if (std::isfinite(f)) return f;
        const double now = seg_abs(t_);
        for (auto it = segs_.rbegin(); it != segs_.rend(); ++it) {
            if (it->open && !it->settled) continue;
            if (it->open || !it->settled || it->ctcss_hz <= 0 || std::fabs(it->freq_hz - fc_) >= MIN_SEP_HZ) break;
            if (now - it->e_abs <= SUBTONE_HOLD_S * FS) return it->freq_hz;
            break;
        }
        return std::nan("");
    }
    // ... centred on the channel (SUBTONE_CENTRE_HZ)
    bool subtone_centred(bool hold = false) const {
        const double f = hold ? subtone_held() : subtone_carrier();
        return std::isfinite(f) && std::fabs(f - fc_) <= SUBTONE_CENTRE_HZ;
    }
    // where its FM carrier is: the sub-tone carrier measured, else its frequency
    double fm_centre() const {
        const double f = subtone_carrier();
        return std::isfinite(f) ? f : fc_;
    }
    double ctcss() const {
        for (auto it = segs_.rbegin(); it != segs_.rend(); ++it)
            if (it->ctcss_hz > 0) return it->ctcss_hz;
        return 0;
    }
    // tick -> input sample index of a key edge: a tick's value is the
    // low-pass over its last 3 ticks (centred 1.5 ticks back), the level at
    // tick t then spans VC + VS - 1 such values
    double tick_origin() const {
        const int span = var_ >= 0 ? VC[var_] + VS[var_] - 1 : 1;
        return start_abs_ + (-span / 2.0) * TICK * DEC + (DEC - 1) - FIR_DELAY;
    }
    // mean level (dB) of the key observable over ticks [a, e) of the Morse stream
    float mark_level(int64_t a, int64_t e) const {
        if (src_ < 0 || var_ < 0) return 0;
        const int64_t off = G_ - 1;
        double s = 0;
        int n = 0;
        for (int64_t k = a + off; k < e + off; k++) {
            if (k < 0 || k > t_ - 1 || t_ - 1 - k >= WIN_TICKS) continue;
            s += wdb_[src_][var_][static_cast<size_t>(k % WIN_TICKS)];
            n++;
        }
        return n ? static_cast<float>(s / n) : 0.0f;
    }

    void set_freq(double f) {
        fc_ = f;
        step_ = std::polar(1.0, -2.0 * M_PI * f / FS);
    }
    void retune(double f) {
        set_freq(f);
        std::fill(savg_.begin(), savg_.end(), 0.0f);
        std::fill(favg_.begin(), favg_.end(), 0.0f);
        nspec_ = 0;
        away = 0;
    }

    void process(const kp::cf* x, size_t n) {
        for (size_t i = 0; i < n; i++) {
            const kp::cf v = x[i] * kp::cf(static_cast<float>(ph_.real()), static_cast<float>(ph_.imag()));
            ph_ *= step_;
            hist_[hpos_] = v;
            hist_[hpos_ + NTAPS] = v;
            hpos_ = (hpos_ + 1) % NTAPS;
            if (++dcount_ == DEC) {
                dcount_ = 0;
                // the oldest sample at hist_[hpos_], the newest at hist_[hpos_ + NTAPS - 1]
                const kp::cf* h = &hist_[hpos_];
                float re = 0, im = 0;
                for (int k = 0; k < NTAPS; k++) {
                    re += taps_[k] * h[k].real();
                    im += taps_[k] * h[k].imag();
                }
                sample(kp::cf(re, im));
            }
        }
        const double a = std::abs(ph_);
        ph_ /= a;
    }

private:
    enum { UNKNOWN = 0, DOWN = 1, UP = 2 };
    static constexpr int EPT = 4;    // envelope blocks per tick (1 ms each)
    static constexpr int NCT = 47;   // the carrier filter's taps
    int serial_;
    double start_abs_;
    double fc_ = 0;
    std::complex<double> ph_{1, 0}, step_{1, 0};
    std::vector<float> taps_;
    double glp_ = 0;                 // the channel filter's noise gain
    std::vector<kp::cf> hist_;
    int hpos_ = 0, dcount_ = 0;
    // the observables
    Obs obs_;
    double tone_ = 0;
    std::vector<kp::cf> zh_;         // the kept samples (HIST_TICKS ticks)
    int64_t n2_ = 0;                 // channel samples so far
    int64_t t_ = 0;                  // ticks so far
    int64_t tstart_[NSRC] = {};      // the first tick of each observable's levels
    std::vector<float> wdb_[NSRC][NVAR];
    Levels lv_[NSRC][NVAR];
    int best_var_[NSRC] = {};
    int src_ = -1, var_ = -1;
    bool raw_ = false, deb_ = false, was_ok_ = false;
    int deb_n_ = 0, G_ = 2;
    int64_t last_d_ = -1;
    int64_t clean_until_ = -1;       // the end of the last transmission that read (its last mark): never decided again
    int64_t given_word_e_ = -1;      // the end of the last word given (stream ticks)
    MorseStream ms_;
    // spectra: the channel's (carrier AFC, AM tone) and the discriminator's (FM tone)
    kfft_complex* sbuf_ = nullptr;
    kfft_complex* sout_ = nullptr;
    kfft_plan splan_ = nullptr;
    std::vector<float> swin_, savg_, favg_;
    std::vector<kp::cf> sraw_;
    std::vector<float> fraw_;
    int nspec_ = 0;
    double fixed_tone_ = 0, gate_db_ = 0, tone_max_ = TONE_HI_HZ;
    int64_t comb_until_ = -1;
    // the discriminator's spectra (to NDB bins) of the last seconds: the tune
    // test - over the whole band a tune's notes use (a PicCon tune's top note
    // is 3080 Hz, over the highest ID tone)
    static constexpr int NDB = static_cast<int>(TUNE_HI_HZ / SBIN_HZ) + 2;
    // ... and the channel's own (RF) around its carrier, -NDB < k < NDB at r[k + NDB]
    struct DFrame { int64_t t0 = -1; float p[NDB] = {}; float r[2 * NDB] = {}; };
    std::vector<DFrame> dfr_ = std::vector<DFrame>(static_cast<size_t>(CAND_LONG_S * FS2 / NS) + 4);
    static constexpr int BG_FRAMES = static_cast<int>(CAND_WINDOW_S * FS2 / NS) + 4;   // the bins' background: the last 3.2 s of frames
    size_t dfp_ = 0;
    // the tone's own level in its marks (dB, per view) and the ticks a tune played
    double mark_db_[2] = {0, 0};
    int mark_n_ = 0;
    int64_t pend_a_ = -1000000, pend_e_ = -1000000;
    // the sound run in progress (P2's judge, level ticks; run_a_ < 0: none) and whether it holds another pitch
    bool am_dbg_ = false;
    int64_t run_a_ = -1, run_e_ = -1;
    bool run_tune_ = false;
    std::vector<double> same_f_;   // pitches keyed with the tone (note_same)
    // per bin, the frames in a row a line at another pitch held there (+-NOTE_BINS)
    std::vector<int> held_ = std::vector<int>(NDB, 0), held_new_ = std::vector<int>(NDB, 0);
    std::vector<char> line_ = std::vector<char>(NDB, 0);
    std::vector<float> nm_keep_;     // the last noise estimate the judge could make
    int64_t lock_t_ = -1, lock_seg_ = 0;
    double lock_tone_ = 0, lock_freq_ = 0, lock_ct_ = 0;
    int64_t fm_seen_t_ = -1;                  // the last tick the discriminator read the keying      // a clear word read on the tone: when, in which segment
    std::deque<std::pair<int64_t, int64_t>> tune_;
    std::vector<uint8_t> tmask_ = std::vector<uint8_t>(WIN_TICKS, 0);
    // tone candidates: pitches seen as lines, checked for keying in the kept samples
    struct Cand { double f; float p; int64_t seen, checked; int fails; int64_t first; };
    std::vector<Cand> cands_;
    // carrier: the carrier filter (+-the signal's width), its power, mean
    // frequency and slow envelope per tick; up / down; segments
    std::vector<float> ctaps_;
    double gc_ = 1;                  // its noise gain
    double ccut_ = 0;
    std::vector<kp::cf> ch_;
    int cp_ = 0;
    kp::cf cprev_{0, 0};
    double acc_p_ = 0, acc_e_ = 0;
    kp::cf acc_f_{0, 0};
    int acc_n_ = 0, acc_en_ = 0, acc_ei_ = 0;
    float acc_eb_[EPT] = {};
    std::vector<uint8_t> cst_;       // per tick: UNKNOWN / DOWN / UP
    std::vector<int> uprun_;         // per tick: UP ticks in a row up to it
    std::vector<float> pw_, fq_, fw_, ev_;
    int64_t decided_ = -1;
    int64_t last_up_ = -1;           // the last tick decided up           // the last tick whose carrier state is decided
    int state_ = UNKNOWN, want_n_ = 0;
    double noise_in_ = 0;            // the finder's noise per input sample
    bool noise_steady_ = false;      // ... steady over the last second (the noise ratio is learnt against it only then)
    // the measured noise over the finder's (its model follows a broadband
    // rise - a noise-source burst, a gain change - the channel's floor with
    // it). Learnt only live: a channel's 1 s backlog at its start was measured
    // against a model the new carrier itself had raised 8 - 9 dB (0.66 - 0.71;
    // the finder's blocks it occupies are left out only once it is measured),
    // and after carrier-down the floor sat 1.8 dB under the noise: the
    // tracker went UP in it between transmissions
    double nratio_ = 1;
    double vnoise_ = 0;              // the noise's slow envelope variance (normalised)
    std::vector<Segment> segs_;
    int64_t seg_next_ = 1, burst_next_ = 1;
    // the open segment's statistics (ticks)
    int64_t seg_a_ = 0;
    int ref_n_ = 0;
    double ref_s_ = 0, ref_fw_ = 0, ref_ff_ = 0, ref_e_ = 0, ref_e2_ = 0;
    double ref_l_ = 0, ref_f_ = 0, ref_v_ = 0;
    int exc_run_ = 0;
    double sf2_ = 0, sv2_ = 0;    // the measures' own spread in this burst (squared)
    int64_t exc_start_ = 0;
    int exc_cause_ = 0;
    std::vector<double> seg_spec_, seg_dspec_;
    int seg_frames_ = 0;
    std::vector<double> dshort_ = std::vector<double>(40, 0.0);   // the discriminator's spectrum, the last frames
    int tone_diff_n_ = 0;
    int64_t tone_diff_t_ = 0;
    double tone_diff_hz_ = 0;        // the short window's sub-tone when it began to differ
    // the second look's history (a channel with a tone only, from when it got
    // one, seeded from the kept samples): the discriminator per sample (int16,
    // +-pi) and the power through its filter per tick (sum), SL_HIST_TICKS each
    std::vector<int16_t> sld_;
    std::vector<float> slp_;
    int64_t sl_first_ = 0;           // the first sample index held
    size_t sl_next_ = 0;             // ev.words from here on not looked at yet
    double slacc_ = 0;

    // --- tones ---------------------------------------------------------------
    void set_tone_now(double f) {
        tone_ = f;
        obs_.set_tone(f);
        if (f > 0 && sld_.empty() && !second_off()) sl_alloc();
    }
    // --- the second look ---------------------------------------------------------
    static constexpr float SL_Q = 32767.0f / static_cast<float>(M_PI);
    void sl_keep(int64_t n, float d, float zp) {
        const int64_t N = static_cast<int64_t>(sld_.size());
        sld_[static_cast<size_t>(n % N)] = static_cast<int16_t>(std::lround(std::clamp(d * SL_Q, -32767.0f, 32767.0f)));
        slacc_ += zp;
        if ((n + 1) % TICK == 0) {
            slp_[static_cast<size_t>((n / TICK) % SL_HIST_TICKS)] = static_cast<float>(slacc_);
            slacc_ = 0;
        }
    }
    // the history from the kept samples on (the discriminator settles over its filter's length)
    void sl_alloc() {
        sld_.assign(static_cast<size_t>(SL_HIST_TICKS) * TICK, 0);
        slp_.assign(static_cast<size_t>(SL_HIST_TICKS), 0.0f);
        const int64_t L = static_cast<int64_t>(zh_.size());
        const int64_t s0 = std::max<int64_t>(0, n2_ - L);
        Obs o;
        TickOut out;
        slacc_ = 0;
        for (int64_t n = s0; n < n2_; n++) {
            o.push(zh_[static_cast<size_t>(n % L)], out);
            sl_keep(n, o.d(), o.zp());
        }
        sl_first_ = s0 + NDT;
    }
    // the second look at word w (given now, read on the FM observable): its
    // reading in w.sl*; nothing else changes here
    void second_look(Word& w) {
        // an FM transmitter's word: keyed on the discriminator's tone, or on its
        // sidebands / AM-detected tone on a carrier whose keying the
        // discriminator has read (its levels valid past the FM veto), or under
        // a sub-tone - an FM fox's 3 WPM ID read on the AM tone observable,
        // its discriminator vetoed for minutes: "ER1HQO" for F1HQO. Never a
        // keyed carrier (A1A) or an AM tone with no FM keying (A2A): those
        // pass untouched
        const bool fm = src_ == SRC_FM || (src_ >= SRC_TONE && (fm_seen_t_ >= 0 || ctcss() > 0));
        if (sld_.empty() || w.unit_ticks <= 0 || var_ < 0 || !fm) {
            if (fdebug() && std::getenv("MORSE_SLDEBUG")) std::fprintf(stderr, "  SL skip %s src %d var %d\n", w.text.c_str(), src_, var_);
            return;
        }
        std::vector<std::string> Dl;
        {
            size_t p = 0;
            while (p < w.code.size()) {
                const size_t q = w.code.find(' ', p);
                const std::string x = w.code.substr(p, q == std::string::npos ? std::string::npos : q - p);
                if (!x.empty()) Dl.push_back(x);
                if (q == std::string::npos) break;
                p = q + 1;
            }
        }
        if (static_cast<int>(Dl.size()) < SL_MIN_LETTERS) return;
        const auto clk0 = std::chrono::steady_clock::now();
        const char* why = "";
        const char* stop = "";
        double pitch = 0, hist_s = 0;
        std::string own;
        auto done = [&]() {
            if (!fdebug()) return;
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - clk0).count();
            // (times: input seconds, as the decoder's own log shows them)
            const double ta = (tick_origin() + static_cast<double>(w.a) * TICK * DEC) / FS, te = (tick_origin() + static_cast<double>(w.e) * TICK * DEC) / FS;
            std::fprintf(stderr, "SECOND ch%d %.3f..%.3f %s -> %s why %s stop %s pitch %.1f hist %.2f s start %d end %d ms %.1f\n", serial_,
                         ta, te, w.text.c_str(), w.sl == 2 ? w.sl_text.c_str() : own.empty() ? "-" : own.c_str(), why, stop, pitch,
                         hist_s, w.sl_start, w.sl_end, ms);
        };
        const double u0 = w.unit_ticks;
        const int shw = sl_shift(VC[var_] + VS[var_] - 1);
        const int SHMAX = sl_shift(VC[NVAR - 1] + VS[NVAR - 1] - 1);
        // raw ticks (tick r: samples [r TICK, (r + 1) TICK)); the word [k0, k1)
        const int64_t k0 = w.a - shw, k1 = w.e - shw;
        const int64_t n_old = std::max(sl_first_, n2_ - static_cast<int64_t>(sld_.size()));
        const int64_t r_old = (n_old + TICK - 1) / TICK;
        const int64_t r_end = n2_ / TICK - 1 - SHMAX;     // the last tick every variant's level covers
        const int64_t h0 = std::max(r_old, k0 - static_cast<int64_t>(std::ceil(SL_LOOKBACK_U * u0 + SL_LOOKBACK_S / TICK_S)) - WARM);
        const int64_t kw0 = h0 + WARM;
        const int64_t kw1 = std::min(r_end, k1 + static_cast<int64_t>(std::ceil(SL_AFTER_U * u0)));
        if (kw0 >= k0 || kw1 < k1 || r_end < kw1) {
            why = "no history";
            return done();
        }
        const int nt = static_cast<int>(r_end - kw0 + 1);  // the levels: to r_end (the end's check), the marks to kw1
        const int ntw = static_cast<int>(kw1 - kw0 + 1);
        // the discriminator over [h0, r_end + SHMAX] ticks
        const int64_t sa = h0 * TICK, se = (r_end + SHMAX + 1) * TICK;
        std::vector<float> d(static_cast<size_t>(se - sa));
        {
            const int64_t N = static_cast<int64_t>(sld_.size());
            for (int64_t n = sa; n < se; n++) d[static_cast<size_t>(n - sa)] = sld_[static_cast<size_t>(n % N)] / SL_Q;
        }
        auto dat = [&](int64_t n) { return d.data() + (n - sa); };
        // the carrier: a tick SL_CARRIER_DOWN_DB under the word's own level has none
        std::vector<uint8_t> gated(static_cast<size_t>(nt), 0);
        {
            std::vector<float> pc(static_cast<size_t>(nt));
            for (int i = 0; i < nt; i++)
                pc[static_cast<size_t>(i)] = static_cast<float>(db(slp_[static_cast<size_t>((kw0 + i) % SL_HIST_TICKS)] / TICK));
            std::vector<double> span(pc.begin() + (k0 - kw0), pc.begin() + (k1 - kw0));
            const double ref = median_of(span);
            for (int i = 0; i < nt; i++) gated[static_cast<size_t>(i)] = pc[static_cast<size_t>(i)] < ref - SL_CARRIER_DOWN_DB;
        }
        auto gat = [&](int64_t r) { return gated[static_cast<size_t>(r - kw0)] != 0; };
        // the FM observable at pitch f, every variant, centred on raw ticks [kw0, r_end]
        auto observe = [&](double f, std::vector<float> (&V)[NVAR]) {
            for (auto& x : V) x.assign(static_cast<size_t>(nt), 0.0f);
            Obs o;
            o.set_tone(f);
            o.set_t(h0);
            TickOut out;
            for (int64_t n = sa; n < se; n++) {
                if (!o.push_d(d[static_cast<size_t>(n - sa)], out)) continue;
                const int64_t j = o.t() - 1;
                for (int v = 0; v < NVAR; v++) {
                    const int64_t r = j - sl_shift(VC[v] + VS[v] - 1);
                    if (r >= kw0 && r <= r_end) V[v][static_cast<size_t>(r - kw0)] = out.lvl[SRC_FM][v];
                }
            }
        };
        // the two levels of V over the word's span where the carrier is up
        auto levels_span = [&](const std::vector<float>& V) {
            std::vector<float> b;
            for (int64_t r = k0; r < k1; r++)
                if (!gat(r)) b.push_back(V[static_cast<size_t>(r - kw0)]);
            return levels_of(b.data(), static_cast<int>(b.size()), 0, 0, 0);
        };
        // the pitch: of the strongest lines in the word's span, the one that keys clearest
        const int64_t i0 = k0 * TICK + TICK / 2, i1 = k1 * TICK + TICK / 2;
        std::vector<float> V[NVAR], Vc[NVAR];
        double bestd = 0;
        for (double f : sl_lines(dat(i0), static_cast<int>(i1 - i0))) {
            observe(f, Vc);
            const Levels L = levels_span(Vc[1]);
            if (fdebug() && std::getenv("MORSE_SLDEBUG"))
                std::fprintf(stderr, "  SL cand %.1f d' %.2f lo %.1f hi %.1f (window %.2f..%.2f, word %.2f..%.2f)\n", f, L.dprime, L.lo, L.hi, kw0 * TICK_S,
                             kw1 * TICK_S, k0 * TICK_S, k1 * TICK_S);
            if (L.dprime > 0 && L.dprime > bestd) {
                bestd = L.dprime;
                pitch = f;
                for (int v = 0; v < NVAR; v++) V[v].swap(Vc[v]);
            }
        }
        if (bestd <= 0) {
            why = "no pitch";
            return done();
        }
        // the variant: the clearest whose span keeps within half a dot
        int bv = -1;
        Levels L;
        for (int v = 0; v < NVAR; v++) {
            if (VC[v] + VS[v] - 1 > std::max(3.0, 0.5 * u0) && v != 0) continue;
            const Levels Lv = levels_span(V[v]);
            if (Lv.dprime > 0 && (bv < 0 || Lv.dprime > L.dprime)) bv = v, L = Lv;
        }
        if (bv < 0) {
            why = "no levels";
            return done();
        }
        const std::vector<float>& lv = V[bv];
        const double thr = 0.5 * (L.lo + L.hi);
        std::vector<uint8_t> on(static_cast<size_t>(ntw));
        for (int i = 0; i < ntw; i++) on[static_cast<size_t>(i)] = lv[static_cast<size_t>(i)] > thr && !gated[static_cast<size_t>(i)];
        sl_debounce(on, std::max(1, static_cast<int>(std::lround(SL_DEBOUNCE_U * u0))));
        for (int i = 0; i < ntw; i++) on[static_cast<size_t>(i)] = on[static_cast<size_t>(i)] && !gated[static_cast<size_t>(i)];
        std::vector<std::pair<int, int>> mk;           // raw ticks [a, e) - kw0
        for (const auto& r : sl_runs(on))
            if (r.on) mk.emplace_back(r.a, r.a + r.n);
        const int a0 = static_cast<int>(k0 - kw0), a1 = static_cast<int>(k1 - kw0);
        // the word's own marks: within its span (the first one left out: the head is what is in question)
        int nb = 0, ib = -1;
        for (int i = 0; i < static_cast<int>(mk.size()); i++)
            if (mk[static_cast<size_t>(i)].second > a0 && mk[static_cast<size_t>(i)].first < a1 + 1) {
                if (ib < 0) ib = i;
                nb++;
            }
        if (nb < 3) {
            why = "few marks";
            return done();
        }
        const std::vector<std::pair<int, int>> body1(mk.begin() + ib + 1, mk.begin() + ib + nb);
        double u = u0, b = 0;
        sl_fit_ub(body1, u0, u, b);
        // a mark's mean level (its middle half) and its pitch's distance from the word's (NaN: none)
        std::vector<double> m_lvl(mk.size(), std::nan("")), m_dev(mk.size(), std::nan(""));
        std::vector<uint8_t> m_done(mk.size(), 0);
        auto props = [&](int i) {
            if (m_done[static_cast<size_t>(i)]) return;
            m_done[static_cast<size_t>(i)] = 1;
            const int a = mk[static_cast<size_t>(i)].first, e = mk[static_cast<size_t>(i)].second;
            const int q = e - a > 2 ? std::max(1, (e - a) / 4) : 0;
            double s = 0;
            int n = 0;
            for (int k = a + q; k < e - q; k++) s += lv[static_cast<size_t>(k)], n++;
            m_lvl[static_cast<size_t>(i)] = n ? s / n : -1e9;
            const int64_t xa = (kw0 + a) * TICK + TICK / 2, xe = (kw0 + e) * TICK + TICK / 2;
            m_dev[static_cast<size_t>(i)] = sl_pitch_of(dat(xa), static_cast<int>(xe - xa), pitch - SL_PITCH_LOOK, pitch + SL_PITCH_LOOK) - pitch;
        };
        // the word's own pitch as its marks show it (each mark measured alike)
        std::vector<double> devs;
        for (int i = ib + 1; i < ib + nb; i++) {
            props(i);
            if (std::isfinite(m_dev[static_cast<size_t>(i)])) devs.push_back(m_dev[static_cast<size_t>(i)]);
        }
        if (devs.empty()) {
            why = "no mark pitch";
            return done();
        }
        const double p_ref = median_of(devs);
        // a mark is the word's own: a dot or a dash long, at its mark level and pitch
        auto own_mark = [&](int i, bool& fit_m, bool& fit_l, bool& fit_p) {
            props(i);
            const int a = mk[static_cast<size_t>(i)].first, e = mk[static_cast<size_t>(i)].second;
            const double m = (e - a - b) / u;
            fit_m = std::fabs(m - 1) <= SL_DOT_TOL || std::fabs(m - 3) <= SL_DASH_TOL;
            fit_l = m_lvl[static_cast<size_t>(i)] >= L.hi - SL_LEVEL_FRAC * (L.hi - L.lo);
            const double tol = std::max(SL_PITCH_TOL_HZ, SL_PITCH_TOL_BINS / ((e - a) * TICK_S));
            fit_p = std::isfinite(m_dev[static_cast<size_t>(i)]) && std::fabs(m_dev[static_cast<size_t>(i)] - p_ref) <= tol;
        };
        // the last mark of the word, then back while the gaps are no word gap
        // and every mark is the word's, with the carrier up all the way
        int last = -1;
        for (int i = 0; i < static_cast<int>(mk.size()); i++)
            if (mk[static_cast<size_t>(i)].first < a1 + 1) last = i;
        int first = last;
        bool seen = false;
        while (first > 0) {
            const auto& prev = mk[static_cast<size_t>(first - 1)];
            const auto& cur = mk[static_cast<size_t>(first)];
            const double g = (cur.first - prev.second + b) / u;
            if (g >= SL_WCUT) {
                stop = "word gap";
                seen = true;
                break;
            }
            bool gap_down = prev.first > 0 && gated[static_cast<size_t>(prev.first - 1)];
            for (int k = prev.first; k < cur.first && !gap_down; k++) gap_down = gated[static_cast<size_t>(k)];
            if (gap_down) {
                stop = "carrier";
                seen = true;
                break;
            }
            if (prev.first == 0) {
                // it touches the start of the window: its start (so its length) is not seen
                stop = "samples start";
                break;
            }
            bool fit_m, fit_l, fit_p;
            own_mark(first - 1, fit_m, fit_l, fit_p);
            const bool fit_g = std::fabs(g - 1) <= SL_INTRA_TOL || std::fabs(g - 3) <= SL_CHAR_TOL;
            if (!(fit_m && fit_g && fit_l && fit_p)) {
                static char sbuf[32];
                std::snprintf(sbuf, sizeof sbuf, "m%d g%d l%d p%d", fit_m, fit_g, fit_l, fit_p);
                stop = sbuf;
                if (fit_l && fit_p && prev.second > a0) {
                    // a mark the decoder read, at the word's level and pitch, misfit
                    // only in its timing: no evidence that it is not the word's
                    why = "unsure";
                    return done();
                }
                seen = true;
                break;
            }
            first--;
        }
        if (first == 0 && !*stop) {
            // no mark before it in the window: what is there - carrier-up, or a
            // word gap of quiet with the carrier up - or the window's start
            // (history or the look's reach) less than a word gap before it: not seen
            const int a = mk[0].first;
            bool down = false;
            for (int k = 0; k < a && !down; k++) down = gated[static_cast<size_t>(k)];
            if (down) {
                stop = "carrier";
                seen = true;
            } else if ((a + b) / u >= SL_WCUT) {
                stop = "word gap";
                seen = true;
            } else {
                stop = "reach";
            }
        }
        // its end: a word gap of quiet (carrier up) or carrier-down after its
        // last mark, in what the stream had seen when it gave the word
        bool end_seen = false;
        {
            const int e = mk[static_cast<size_t>(last)].second;
            int k = e;
            while (k < nt && !gated[static_cast<size_t>(k)] && !(lv[static_cast<size_t>(k)] > thr)) k++;
            end_seen = (k < nt && gated[static_cast<size_t>(k)]) || (k - e + b) / u >= SL_END_U;
        }
        // its letters
        std::vector<std::string> letters;
        std::string cur;
        for (int i = first; i <= last; i++) {
            const auto& m = mk[static_cast<size_t>(i)];
            cur += (m.second - m.first - b) < 2 * u ? '.' : '-';
            if (i < last && (mk[static_cast<size_t>(i + 1)].first - m.second + b) / u >= SL_LETTER_CUT) {
                letters.push_back(cur);
                cur.clear();
            }
        }
        letters.push_back(cur);
        std::string code;
        bool unknown = false;
        for (const auto& x : letters) {
            const char* c = morse_char(x);
            own += c ? c : "?";
            unknown |= !c;
            if (!code.empty()) code += ' ';
            code += x;
        }
        hist_s = static_cast<double>(k1 - mk[static_cast<size_t>(first)].first - kw0) * TICK_S + SL_AFTER_U * u0 * TICK_S;
        w.sl_start = seen;
        w.sl_end = end_seen;
        if (letters == Dl) {
            w.sl = 1;
            why = "same";
            return done();
        }
        if (!seen) {
            // the walk ran out of history (or reach) before the word's start (3.4 WPM, "UTX" -> "AV6VTX")
            why = "start not seen";
            return done();
        }
        {
            // every mark of the new word is the word's own - its last one too
            // (5 WPM: a tune's first note on the end of a recovered "U0YN", "U0YNT")
            bool fit_m, fit_l, fit_p;
            own_mark(last, fit_m, fit_l, fit_p);
            if (!(fit_m && fit_l && fit_p)) {
                why = "tail not own";
                return done();
            }
        }
        // the head decided again only where the rest of the word reads the
        // same: the decoder's letters after those holding its first
        // SL_HEAD_MARKS marks (what it decided before its levels were valid) -
        // at least one letter of it
        size_t k = 0;
        int n = 0;
        while (k < Dl.size() && n < SL_HEAD_MARKS) n += static_cast<int>(Dl[k++].size());
        const size_t nrest = Dl.size() - k;
        if (!unknown && static_cast<int>(letters.size()) >= SL_MIN_LETTERS && nrest > 0 && letters.size() >= nrest &&
            std::equal(Dl.begin() + static_cast<long>(k), Dl.end(), letters.end() - static_cast<long>(nrest))) {
            w.sl = 2;
            w.sl_text = own;
            w.sl_code = code;
            w.sl_a = kw0 + mk[static_cast<size_t>(first)].first + shw;
            why = "head";
            return done();
        }
        why = "body differs";
        return done();
    }
    // a new tone: its observables rebuilt from the kept samples, the Morse
    // decided again from where they begin
    // a pitch keyed in the same Morse as the tone and harmonic with it (n / m
    // of it, n, m <= 4): the ID's own line (the fundamental under a tone
    // locked on its harmonic, or another harmonic) - not "another pitch" to
    // the sound runs, which are judged again. A weak 25 WPM FM fox's tone
    // locked at 2400 Hz, its 800 Hz fundamental held through every dash: all
    // of it "tune", nothing named. (Harmonic only: same keying alone took a
    // second fox's 1000 Hz beside an 800 Hz one, and PicCon tune notes keyed
    // "alike" with the ID at a 1000 / 1140 Hz tone - "EA1ABC", a tune note
    // in front of the ID)
    void note_same(double f) {
        bool harm = false;
        for (int n = 1; n <= 4 && !harm; n++)
            for (int m = 1; m <= 4 && !harm; m++)
                if (n != m && std::fabs(f * m - tone_ * n) < 0.02 * tone_ * n) harm = true;
        if (!harm) return;
        for (double g : same_f_)
            if (std::fabs(g - f) < 30) return;
        if (same_f_.size() >= 4) return;
        same_f_.push_back(f);
        if (fdebug()) std::fprintf(stderr, "SAME ch%d %.0f keyed with tone %.0f: the ID's own\n", serial_, f, tone_);
        find_tunes();
    }
    void acquire(double f) {
        same_f_.clear();
        if (fdebug()) std::fprintf(stderr, "TONE ch%d %.0f -> %.0f t %.2f\n", serial_, tone_, f, t_ * TICK_S);
        set_tone_now(f);
        const int64_t first = first_kept_tick();
        rebuild(first);
        for (int s : {SRC_TONE, SRC_FM, SRC_SB}) tstart_[s] = first + WARM;
        stats_levels();
        choose();
        find_tunes();
        if (src_ >= 0 && var_ >= 0 && lv_[src_][var_].ok) {
            // (not giving again a word given at the old tone: a heimdall
            // calibration burst mid-ID made the tone hop 788 -> 474 -> 1262 ->
            // 788 and each replay of 9 s gave "K1" again - 4 times; review B3)
            replay(tstart_[src_], HIST_TICKS, given_word_e_ + MUTE_SLACK);
            was_ok_ = true;
        } else {
            // the new tone's levels not valid yet: the old tone's are no
            // "valid" either - when the new ones turn valid the last seconds
            // are decided again (stats). Its first tone a tune note 393 Hz off
            // the ID's (it keyed with the ID through its filter), the judge saw
            // the ID's marks as "another pitch", and at the change to the ID's
            // tone nothing was replayed: T4IFL at 5 WPM read VIFL, not named
            was_ok_ = false;
        }
        // (when the new tone's levels were not valid yet, the old tone's
        // transmission was ended here: without the tune search when they
        // turn valid, its mutant, removing it, changed no test - deleted)
    }
    // the tune's ticks found again for this tone, over the kept frames
    // (oldest first); where a tune played kept from before them only (at
    // the old tone this tone's marks and the gaps between them were
    // "another note": a second fox's ID after the first's burst). (Again
    // when the levels turn valid, if they were not at the tone change:
    // its mutant, removing it, was caught by no test - deleted)
    void find_tunes() {
        tune_.clear();
        mark_n_ = 0;
        pend_a_ = pend_e_ = -1000000;
        // (all the frames kept - 8 s, as far as a replay reaches back for a
        // slow ID's first marks. Over 3 s of frames, as kept before, a
        // replay of 8 s read a tune's notes before a 5 WPM ID as its first
        // letter, "SV6HN"; seen, the tune cuts that first ID by the tune /
        // ID boundary rule, as at 10 - 15 WPM)
        int64_t f0 = t_;
        for (const auto& fr : dfr_)
            if (fr.t0 >= 0) f0 = std::min(f0, fr.t0);
        // twice: the first pass learns the tone's level in its marks, the
        // second finds a tune before the first mark too (the one before an ID)
        for (int pass = 0; pass < 2; pass++) {
            tune_.clear();
            pend_a_ = pend_e_ = -1000000;
            for (size_t i = 0; i < dfr_.size(); i++) {
                const DFrame& fr = dfr_[(dfp_ + i) % dfr_.size()];
                if (fr.t0 >= 0) live_tune(fr);
            }
        }
        // the sound runs, over the same frames (one judge, live and here)
        run_a_ = -1;
        run_tune_ = false;
        const std::vector<float> nm = run_noise();
        for (size_t i = 0; i + 1 < dfr_.size(); i++) {
            const DFrame& fr = dfr_[(dfp_ + i) % dfr_.size()];
            if (fr.t0 >= 0) run_frame(fr, nm);
        }
    }
    // --- P2: the tune / ID boundary's judge ----------------------------------
    // the discriminator's noise mean per bin (empty: not known yet): its 20 %
    // quantile over the kept frames with the carrier held - RUN_NOISE_FRAMES
    // of them at least, else the last such estimate (the 20 % quantile of n
    // exponential samples spreads by ~0.9 / sqrt(n * 0.2) of itself: over 16
    // frames, 1 s of a new burst, the noise was read low, a frame inside a 3
    // WPM ID's first dash held "another pitch" and the dash became tune -
    // QM0BK read "?M0BK" after an earlier transmission, 11 of 12 such runs)
    std::vector<float> run_noise() {
        std::vector<const DFrame*> use;
        for (const auto& fr : dfr_)
            if (fr.t0 >= 0 && carrier_held(fr.t0, fr.t0 + FRAME_TICKS)) use.push_back(&fr);
        if (static_cast<int>(use.size()) < RUN_NOISE_FRAMES) return nm_keep_;
        std::vector<float> nm;
        nm.assign(NDB, 0.0f);
        std::vector<float> col;
        col.reserve(use.size());
        for (int k = 0; k < NDB; k++) {
            col.clear();
            for (const DFrame* fr : use) col.push_back(fr->p[k]);
            nm[static_cast<size_t>(k)] = quantile_f(col, 0.2) / NOISE_Q20 + 1e-30f;
        }
        nm_keep_ = nm;
        return nm;
    }
    // a frame of the discriminator's spectrum: 0 quiet (no line at any pitch
    // COMB_MAX_HZ - TUNE_HI_HZ but the sub-tone's comb), 1 sound at the ID's
    // pitch only (its harmonics and their products with the sub-tone too),
    // 2 a line at another pitch: SOUND_OVER over the noise, a line (LINE_OVER
    // over the bins LINE_NB away on both sides) - and, with the ID's tone in the
    // frame, within BUSY_DB of it and past its keying splatter (a mark's edge
    // in a frame spreads the tone 18 - 25 dB under its line, hundreds of Hz
    // wide: in the prototype 9 of 6,224 marks were "tune" without this)
    int run_class(const DFrame& fr, const std::vector<float>& nm) {
        const int kf = static_cast<int>(std::lround(tone_ / SBIN_HZ));
        const int kc = kct();
        const double ct = ct_hz();
        const int k0 = static_cast<int>(std::ceil(COMB_MAX_HZ / SBIN_HZ));
        auto comb = [&](int k) {
            if (ct <= 0) return false;
            const double hz = k * SBIN_HZ, n = std::round(hz / ct);
            return n >= 1 && std::fabs(hz - n * ct) < SBIN_HZ;
        };
        auto at_tone = [&](int k) {
            for (double g : same_f_) {
                const int kg = static_cast<int>(std::lround(g / SBIN_HZ));
                for (int m = 1; m <= 4; m++)
                    if (std::abs(k - m * kg) <= (m == 1 ? 2 : 3)) return true;
            }
            for (int m = 1; m <= 4; m++) {
                if (std::abs(k - m * kf) <= (m == 1 ? 2 : 3)) return true;
                if (kc > 0)
                    for (int j = 1; j <= 2; j++)
                        if (std::abs(k - m * kf - j * kc) <= 2 || std::abs(k - m * kf + j * kc) <= 2) return true;
            }
            return false;
        };
        bool sound = false, tone_on = false;
        float tpk = 0;
        std::fill(line_.begin(), line_.end(), 0);
        for (int k = k0; k < NDB; k++) {
            if (comb(k)) continue;
            const float x = fr.p[k];
            if (x < SOUND_OVER * nm[static_cast<size_t>(k)]) continue;
            sound = true;
            if (at_tone(k)) tone_on = true;
            if (std::abs(k - kf) <= 2) tpk = std::max(tpk, x);
        }
        if (!sound) return 0;
        const int splat = static_cast<int>(std::lround(KEY_SPLAT_HZ / SBIN_HZ));
        const float rel = tone_on ? tpk * std::pow(10.0f, static_cast<float>(-BUSY_DB[0] / 10)) : 0.0f;
        int c = 1;
        for (int k = k0; k < NDB; k++) {
            if (comb(k) || at_tone(k) || (tone_on && std::abs(k - kf) <= splat)) continue;
            const float x = fr.p[k];
            if (x < SOUND_OVER * nm[static_cast<size_t>(k)] || x < rel) continue;
            const float l = k >= LINE_NB ? fr.p[k - LINE_NB] : 0.0f, r = k + LINE_NB < NDB ? fr.p[k + LINE_NB] : 0.0f;
            if (x >= LINE_OVER * std::max(l, r)) {
                line_[static_cast<size_t>(k)] = 1;
                c = 2;
            }
        }
        return c;
    }
    // one frame (in time order) into the sound runs: a run with another
    // pitch in it is a tune span from its first frame to its last - the
    // ticks of its notes at the ID's pitch too (P2: a note followed or
    // preceded at once by another pitch is the tune's, whatever its length)
    void run_frame(const DFrame& fr, const std::vector<float>& nm) {
        // the discriminator only with the carrier held (without it, noise).
        // (Not only once it read the keying, as live_tune: at a fresh fox's
        // tone change the FM levels were not valid yet, the judge saw nothing
        // of the tune, and a 3 WPM T4IFL's tune left "A" in front - A4IFL)
        // Clear of carrier-up and -down by EDGE_TICKS, as the FM observable (the
        // discriminator's click at carrier-up is a frame of lines at every pitch).
        // Not on a carrier keyed with its marks (A1A / A2A keyed): no tune
        // there, and in its gaps the discriminator is a neighbour's - the
        // morse-mixed-emissions entry's A2A beacon MO read nothing in 3 of 4
        // seeds, its marks "tune" for the FM fox's 800 Hz next to it.
        // Not on an AM tone: its dips make broadband discriminator noise, lines
        // at every pitch - the kit's AM emission, ARDF foxes and real A2A
        // recording ran "tune" in every word and named nothing (the
        // discriminator "keys" there too, its noise in the marks: d' 4.3 ok).
        // AM by its sidebands: coherently against the carrier (SRC_TONE) an
        // AM pair adds up to the power of the two (SRC_SB) in the marks; an FM
        // pair (opposite signs) cancels, leaving what a sub-tone's phase wobble
        // leaks and the noise - an FM fox's coherent level 3.4 - 17 dB under
        // the pair's (half the noise: 6 dB under at S/N 0 dB in the marks).
        // AM: S + N/2 against S + N, within 1.8 dB down to S/N -3 dB - 2 dB.
        const Levels& lt = levels(SRC_TONE);
        const Levels& ls = levels(SRC_SB);
        const bool am_tone = lt.ok && lt.hi >= ls.hi - 2;
        if (fdebug() && am_tone != am_dbg_) {
            std::fprintf(stderr, "AMTONE ch%d %d at %.2f (coherent %.1f dB, pair %.1f dB)\n", serial_, am_tone ? 1 : 0, fr.t0 * TICK_S, lt.hi, ls.hi);
            am_dbg_ = am_tone;
        }
        if (nm.empty() || tone_ <= 0 || am_tone || keyed_carrier() ||
            !carrier_held(fr.t0 - EDGE_TICKS, fr.t0 + FRAME_TICKS + EDGE_TICKS)) {
            run_a_ = -1;
            run_tune_ = false;
            std::fill(held_.begin(), held_.end(), 0);
            return;
        }
        const int c = run_class(fr, nm);
        if (fdebug() && std::getenv("MORSE_RUNDEBUG") && run_a_ >= 0)
            std::fprintf(stderr, "RUNFR ch%d %.2f class %d (run from %.2f tune %d)\n", serial_, fr.t0 * TICK_S, c, run_a_ * TICK_S, run_tune_ ? 1 : 0);
        if (c == 0) {
            if (fdebug() && run_tune_) std::fprintf(stderr, "TUNE ch%d run %.2f .. %.2f ends\n", serial_, run_a_ * TICK_S, run_e_ * TICK_S);
            run_a_ = -1;
            run_tune_ = false;
            std::fill(held_.begin(), held_.end(), 0);
            return;
        }
        // the frame's ticks in the levels (their filters' delays, as live_tune)
        const int span = var_ >= 0 ? VC[var_] + VS[var_] - 1 : 2;
        const int64_t a = fr.t0 + 2 + span / 2 - 2, e = fr.t0 + FRAME_TICKS + 2 + span / 2 + 2;
        if (run_a_ < 0 || a > run_e_) {
            run_a_ = a;
            run_tune_ = false;
        }
        run_e_ = e;
        // a NOTE holds one pitch for a note's length; a mark's edge, a key
        // click or a key-up thump in a frame does not hold one through the
        // next (the real 2026-12-14 recording's last dot: its key-up frame a
        // line at 688 Hz, the frame after a thump at 336 Hz - "tune", and its
        // last dash went with it; Farnsworth and 25 WPM FM IDs, an edge in
        // every frame, read "tune" in plain keying)
        int hold = 0, hold_k = -1;
        for (int k = 0; k < NDB; k++) {
            int h = 0;
            if (line_[static_cast<size_t>(k)])
                for (int j = std::max(0, k - NOTE_BINS); j <= std::min(NDB - 1, k + NOTE_BINS); j++) h = std::max(h, held_[static_cast<size_t>(j)]);
            held_new_[static_cast<size_t>(k)] = line_[static_cast<size_t>(k)] ? h + 1 : 0;
            if (held_new_[static_cast<size_t>(k)] > hold) { hold = held_new_[static_cast<size_t>(k)]; hold_k = k; }
        }
        held_.swap(held_new_);
        if (c == 2 && !run_tune_ && hold >= NOTE_FRAMES) {
            run_tune_ = true;
            if (fdebug()) std::fprintf(stderr, "TUNE ch%d run from %.2f (another pitch, %.0f Hz, held %d frames to %.2f) tone %.0f\n", serial_, run_a_ * TICK_S, hold_k * SBIN_HZ, hold, fr.t0 * TICK_S, tone_);
        }
        if (run_tune_) add_tune(run_a_, run_e_);
    }
    void add_tune(int64_t a, int64_t e) {
        for (auto it = tune_.rbegin(); it != tune_.rend(); ++it)
            if (it->first <= e && a <= it->second) {
                it->first = std::min(it->first, a);
                it->second = std::max(it->second, e);
                return;
            }
        tune_.emplace_back(a, e);
        std::sort(tune_.begin(), tune_.end());
        while (tune_.size() > 64) tune_.pop_front();
    }
    int64_t first_kept_tick() const {
        const int64_t s0 = std::max<int64_t>(0, n2_ - static_cast<int64_t>(zh_.size()));
        return (s0 + TICK - 1) / TICK;
    }
    // the observables from tick h0 on, computed again from the kept samples
    // with the current tone (the carrier's are the same: not rewritten)
    void rebuild(int64_t h0) {
        Obs o;
        o.set_tone(tone_);
        o.set_t(h0);
        TickOut out;
        const size_t L = zh_.size();
        for (int64_t k = h0 * TICK; k < n2_; k++) {
            if (!o.push(zh_[static_cast<size_t>(k % static_cast<int64_t>(L))], out)) continue;
            const int64_t j = o.t() - 1;
            const size_t w = static_cast<size_t>(j % WIN_TICKS);
            for (int s : {SRC_TONE, SRC_FM, SRC_SB})
                for (int v = 0; v < NVAR; v++) wdb_[s][v][w] = j >= h0 + WARM ? out.lvl[s][v] : -300.0f;
        }
        obs_ = o;
    }
    // keying at pitch f in the last CAND_WINDOW_S of kept samples: the
    // clearest keyed levels' d' (0 = no keying) and its key, tick by tick
    struct Keyed {
        double d = 0;
        int64_t first = 0;
        std::vector<uint8_t> on;
    };
    Keyed keyed_at(double f) const {
        Keyed K;
        const int64_t first = first_kept_tick();
        const int SR[3] = {SRC_TONE, SRC_FM, SRC_SB};
        // the observables at f from tick h0 (WARM ticks to settle), judged over
        // what follows; `marks`: the most marks a variant's valid levels held
        int marks = 0;
        auto judge = [&](int64_t h0, int pass) {
            const int n = static_cast<int>(t_ - (h0 + WARM));
            if (n < 125) return;
            Obs o;
            o.set_tone(f);
            o.set_t(h0);
            std::vector<float> a[3][NVAR];
            for (auto& x : a)
                for (auto& y : x) y.reserve(static_cast<size_t>(n));
            TickOut out;
            const size_t L = zh_.size();
            for (int64_t k = h0 * TICK; k < t_ * TICK; k++) {
                if (!o.push(zh_[static_cast<size_t>(k % static_cast<int64_t>(L))], out)) continue;
                const int64_t j = o.t() - 1;
                if (j < h0 + WARM) continue;
                for (int i = 0; i < 3; i++)
                    for (int v = 0; v < NVAR; v++)
                        a[i][v].push_back(SR[i] == SRC_FM && !fm_valid(j, v) ? GATED : out.lvl[SR[i]][v]);
            }
            for (int i = 0; i < 3; i++)
                for (int v = 0; v < NVAR; v++) {
                    if (!fits(v, 0)) continue;
                    const auto& x = a[i][v];
                    const Levels L2 = levels_of(x.data(), static_cast<int>(x.size()), MIN_DPRIME, gate_db_);
                    // only valid levels count: noise's levels split anywhere (41 "marks" at d' 2.3
                    // kept the long window below from ever running)
                    if (L2.ok) marks = std::max(marks, L2.marks);
                    if (fdebug() && std::getenv("MORSE_RDEBUG"))
                        std::fprintf(stderr, "  keyed %.0f pass %d src %d var %d ok %d d' %.1f marks %d keying %d\n", f, pass, SR[i], v, L2.ok,
                                     L2.dprime, L2.marks, morse_keying(x.data(), static_cast<int>(x.size()), L2));
                    if (L2.dprime <= K.d || !morse_keying(x.data(), static_cast<int>(x.size()), L2)) continue;
                    if (!quiet_gaps(x, h0 + WARM, L2, f, VC[v] + VS[v] - 1)) continue;
                    K.d = L2.dprime;
                    K.first = h0 + WARM;
                    const float thr = static_cast<float>(L2.lo + 0.5 * L2.contrast);
                    K.on.resize(x.size());
                    for (size_t k = 0; k < x.size(); k++) K.on[k] = x[k] > thr;
                }
        };
        const int64_t hs = std::max(first, t_ - static_cast<int64_t>(CAND_WINDOW_S / TICK_S) - WARM);
        judge(hs, 0);
        // keyed in the short window, but too few marks in it to tell (a 3 WPM
        // "M1" holds 3 at most in 3 s): the long one, when the pitch's line came
        // and went CAND_MARKS times in its spectrum frames there (a tune's note
        // at one pitch is one run). The long window costs its 8 s of observables
        // per check: on every candidate it made the decoder 2.5 x slower. Not
        // while the tone in use keys: a line keyed with it (its product with a
        // weak sub-tone, 200 Hz up) passed in 8 s and took a 5 WPM ID over
        // halfway, "?UN" for CQ8UN; a new pitch then shows in 3 s. The tone in
        // use itself always may: judged on 3 s, a 4 WPM ID's tone had d' 0
        // ("vs tone 788 d' 0.0 same 0") and a tune note at 1873 Hz (d' 5.0)
        // replaced it mid-ID - A1ABC read for K1ABC
        const bool tone_keys = tone_ > 0 && src_ >= SRC_TONE && var_ >= 0 && lv_[src_][var_].ok && std::fabs(f - tone_) >= 30;
        const int64_t hl = std::max(first, t_ - static_cast<int64_t>(CAND_LONG_S / TICK_S) - WARM);
        if (K.d <= 0 && !tone_keys && marks > 0 && marks < CAND_MARKS && hl < hs && frame_runs(f, hl + WARM) >= CAND_MARKS) judge(hl, 1);
        return K;
    }
    // the times the pitch's line came and went in the spectrum frames from
    // tick `from` (in either view: the discriminator's while the carrier is
    // held - without one it is noise -, the channel's sideband pair): on 9 dB
    // over the pitch's 20 % quantile there for 3 frames or more (0.19 s: the
    // long window is for keying too slow for the short one - its dots 0.24 s
    // and longer; a fast ID's keying flickers in a harmonic's bins too)
    int frame_runs(double f, int64_t from) const {
        const int kf = static_cast<int>(std::lround(f / SBIN_HZ));
        if (kf < 1 || kf + 2 >= NDB) return 0;
        std::vector<const DFrame*> fr;
        for (size_t i = 0; i < dfr_.size(); i++) {
            const DFrame& x = dfr_[(dfp_ + i) % dfr_.size()];
            if (x.t0 >= from) fr.push_back(&x);
        }
        if (fr.size() < 8) return 0;
        int best = 0;
        std::vector<float> lv, tmp;
        for (int view = 0; view < 2; view++) {
            lv.clear();
            for (const DFrame* x : fr) lv.push_back(view == 0 && !carrier_held(x->t0, x->t0 + 16) ? -1.0f : frame_own(*x, view, kf));
            tmp.clear();
            for (float x : lv)
                if (x >= 0) tmp.push_back(x);
            if (tmp.size() < 8) continue;
            const float on = 8.0f * quantile_f(tmp, 0.2) + 1e-30f;
            int runs = 0, len = 0;
            for (size_t i = 0; i <= lv.size(); i++) {
                if (i < lv.size() && lv[i] > on) {
                    len++;
                    continue;
                }
                runs += len >= 3;
                len = 0;
            }
            best = std::max(best, runs);
        }
        if (fdebug() && std::getenv("MORSE_RDEBUG")) std::fprintf(stderr, "  runs %.0f: %d\n", f, best);
        return best;
    }
    // two keys alike: the same marks (over the ticks both cover)
    static double agreement(const Keyed& A, const Keyed& B) {
        const int64_t a = std::max(A.first, B.first);
        const int64_t e = std::min(A.first + static_cast<int64_t>(A.on.size()), B.first + static_cast<int64_t>(B.on.size()));
        int64_t both = 0, either = 0;
        for (int64_t k = a; k < e; k++) {
            const bool x = A.on[static_cast<size_t>(k - A.first)], y = B.on[static_cast<size_t>(k - B.first)];
            both += x && y;
            either += x || y;
        }
        return either ? static_cast<double>(both) / static_cast<double>(either) : 0;
    }
    // keying, not a tune: in the gaps between the notes at pitch f nothing
    // else sounds (a tune's other notes do; Morse's gaps carry nothing but the
    // sub-tone). From the discriminator's spectra: frames wholly in a gap
    // between two marks, at least QUIET_FRAMES of them, most without another
    // line within BUSY_DB of the pitch's own marks (and clear of the noise).
    // Fast keying's gaps hold no whole frame (a 64 ms frame and its margins
    // are 80 ms; letter gaps at 31 WPM 116 ms): fewer than QUIET_FRAMES whole
    // ones are topped up with frames between two marks that hold both marks
    // and gaps (mostly one gap) - in the discriminator only, clear of the
    // tone's keying splatter (as live_tune judges a partial frame). Without them a single
    // word at 31 WPM got no tone in 2 of 6 runs (one whole gap frame)
    bool quiet_gaps(const std::vector<float>& lv, int64_t first, const Levels& L, double f, int span) const {
        const float thr = static_cast<float>(L.lo + 0.5 * L.contrast);
        const int n = static_cast<int>(lv.size());
        const int sh = 2 + span / 2;     // a frame's samples in the levels (the filters' delays)
        const int kf = static_cast<int>(std::lround(f / SBIN_HZ));
        // only gaps between two marks (a tune before or after an ID is not in the ID's gaps)
        const int span_t = static_cast<int>(BUSY_SPAN_S / TICK_S);
        std::vector<int> prev_on(static_cast<size_t>(n)), next_on(static_cast<size_t>(n));
        for (int k = 0, last = -1000000; k < n; k++) {
            if (lv[static_cast<size_t>(k)] > thr) last = k;
            prev_on[static_cast<size_t>(k)] = last;
        }
        for (int k = n - 1, nxt = 2000000; k >= 0; k--) {
            if (lv[static_cast<size_t>(k)] > thr) nxt = k;
            next_on[static_cast<size_t>(k)] = nxt;
        }
        std::vector<const DFrame*> mf, gf, pf;
        for (const auto& fr : dfr_) {
            if (fr.t0 < 0) continue;
            const int64_t a = fr.t0 + sh - 2 - first, e = fr.t0 + 16 + sh + 2 - first;
            if (a < 0 || e > n) continue;
            bool on = true, off = true, gated = false;
            for (int64_t k = a; k < e; k++) {
                const float x = lv[static_cast<size_t>(k)];
                if (x <= GATED) on = off = false, gated = true;
                else if (x > thr) off = false;
                else on = false;
            }
            if (on) mf.push_back(&fr);
            const bool between = a - prev_on[static_cast<size_t>(a)] <= span_t && next_on[static_cast<size_t>(e - 1)] - (e - 1) <= span_t;
            if (off && between) gf.push_back(&fr);
            // a partial frame: mostly one gap (half its ticks or more, in one
            // piece - not a note's level flickering), a mark before and after it
            else if (!on && !off && !gated && between) {
                int offn = 0, pieces = 0;
                bool was = false;
                for (int64_t k = a; k < e; k++) {
                    const bool g = lv[static_cast<size_t>(k)] <= thr;
                    offn += g;
                    pieces += g && !was;
                    was = g;
                }
                if (pieces == 1 && 2 * offn >= e - a) pf.push_back(&fr);
            }
        }
        const int whole = static_cast<int>(gf.size());
        if (whole >= QUIET_FRAMES) pf.clear();
        if (mf.empty() || whole + static_cast<int>(pf.size()) < QUIET_FRAMES || kf + 2 >= NDB) {
            if (fdebug()) std::fprintf(stderr, "  quiet %.0f: marks %zu gaps %zu+%zu: too few frames\n", f, mf.size(), gf.size(), pf.size());
            return false;
        }
        int busy_d = 0, busy_r = 0, busy_p = 0;
        std::string dl;
        for (int view = 0; view < 2; view++) {
            std::vector<float> pm;
            for (const DFrame* fr : mf) pm.push_back(frame_own(*fr, view, kf));
            const float mark = median_f(pm) * std::pow(10.0f, static_cast<float>(-BUSY_DB[view] / 10));
            const std::vector<float> bg = frame_bg(view, kf);
            for (int part = 0; part < 2; part++) {
                if (part == 1 && view == 1) break;   // the channel's spectrum: whole gaps only (the tone's products next to its marks)
                int& busy = part ? busy_p : view ? busy_r : busy_d;
                for (const DFrame* fr : part ? pf : gf) {
                    const float other = frame_other(*fr, view, kf, bg, part == 1);
                    busy += other >= mark;
                    char t[32];
                    std::snprintf(t, sizeof t, " %.0f", db(other) - db(mark));
                    dl += t;
                }
            }
            dl += " |";
        }
        if (fdebug())
            std::fprintf(stderr, "  quiet %.0f: marks %zu gaps %zu+%zu busy %d/%d/%d:%s\n", f, mf.size(), gf.size(), pf.size(), busy_d, busy_r,
                         busy_p, dl.c_str());
        // the discriminator's gap frames, whole and partial, together; the
        // channel's spectrum over whole ones only. (Each kind on its own
        // changed no test, and the 16 fresh 31 WPM IDs of the kit named one
        // fewer: deleted)
        const int np = static_cast<int>(pf.size());
        return 2 * (busy_d + busy_p) < whole + np && (whole == 0 || 2 * busy_r < whole);
    }
    // the spectra's frames: view 0 the discriminator's (FM: the notes
    // themselves), 1 the channel's (the notes' sidebands - clearer below FM's
    // threshold). A pitch's own level (bin kf); each bin's median over the
    // kept frames (a line there all the time - the sub-tone's harmonics, a
    // hum - is no other note); the strongest other line over it: in the
    // discriminator BUSY_OVER over its median, in the channel a sideband pair
    // each BUSY_PAIR_OVER over theirs (a pair over the noise is rarely chance)
    static float frame_at(const DFrame& fr, int view, int k) { return view ? fr.r[k + NDB] : fr.p[k]; }
    static float frame_own(const DFrame& fr, int view, int kf) {
        auto at = [&](int k) { return std::max({frame_at(fr, view, k - 1), frame_at(fr, view, k), frame_at(fr, view, k + 1)}); };
        if (!view) return at(kf);
        float o = 0;
        for (int m = 1; m <= 3 && m * kf + 1 < NDB; m++) o = std::max(o, std::min(at(m * kf), at(-m * kf)));
        return o;
    }
    // bins no other note is looked for in: the sub-tone's comb around the
    // carrier, the pitch and its harmonics, and their products with the sub-tone (kct bins)
    // ct (the channel's spectrum only): the sub-tone, every order of its
    // comb skipped too - the carrier's own lines are no other note. Past
    // COMB_MAX_HZ only a sub-tone over 130 Hz has its 2nd line: 413 Hz of a
    // weak 206.5 Hz one, 9 dB over the gaps' median in one gap, was "a tune"
    // touching a 5 WPM ID's first letter - "I4HAJ" for H4HAJ. And a channel
    // that moved onto a second fox 300 Hz from the first (the first one's
    // comb memory held it 6 s on the old centre) saw lines at +-297 Hz - 3 x
    // the new fox's 100 Hz sub-tone, its comb's third order - ~30 dB over the
    // same bins before the move: "TUNE ch1 from
    // 26.96 (view 1)", W2XYZ read W2XK + Z, never named (regress twofox
    // df=300, every seed). (A background only from frames at the same mixer
    // centre cured that one too; with this rule in, its mutant changed no run
    // of the kit's quick set, no seed of twofoxtest.py and no scene - deleted)
    static bool frame_skip(int k, int kf, int kct, int near = 4, double ct = 0) {
        const int a = std::abs(k);
        if (a < static_cast<int>(std::ceil(COMB_MAX_HZ / SBIN_HZ))) return true;
        if (ct > 0) {
            const double hz = a * SBIN_HZ, n = std::round(hz / ct);
            if (n >= 1 && std::fabs(hz - n * ct) < SBIN_HZ) return true;
        }
        for (int m = 1; m <= 4; m++) {
            if (std::abs(a - m * kf) <= (m == 1 ? near : 4)) return true;
            if (kct > 0)
                for (int j = 1; j <= 2; j++)
                    if (std::abs(a - m * kf - j * kct) <= 2 || std::abs(a - m * kf + j * kct) <= 2) return true;
        }
        return false;
    }
    double ct_hz() const {
        for (auto it = segs_.rbegin(); it != segs_.rend(); ++it)
            if (it->ctcss_hz > 0) return it->ctcss_hz;
        return 0;
    }
    int kct() const {
        for (auto it = segs_.rbegin(); it != segs_.rend(); ++it)
            if (it->ctcss_hz > 0) return static_cast<int>(std::lround(it->ctcss_hz / SBIN_HZ));
        return 0;
    }
    // a frame wholly in a gap of the keyed tone (its levels' ticks as
    // live_tune reads them): 1; in a mark or partly: 0; levels not known: -1
    int frame_gap(const DFrame& fr) const {
        if (tone_ <= 0 || src_ < SRC_TONE || var_ < 0 || !lv_[src_][var_].ok) return -1;
        const int span = VC[var_] + VS[var_] - 1;
        const int64_t a = fr.t0 + 2 + span / 2 - 2, e = fr.t0 + 16 + 2 + span / 2 + 2;
        if (a < tstart_[src_] || e > t_ || t_ - a >= WIN_TICKS) return -1;
        const Levels& L = lv_[src_][var_];
        const float thr = static_cast<float>(L.lo + 0.5 * L.contrast);
        for (int64_t k = a; k < e; k++) {
            if (src_ == SRC_FM && !fm_valid(k, var_)) return -1;
            if (wdb_[src_][var_][static_cast<size_t>(k % WIN_TICKS)] > thr) return 0;
        }
        return 1;
    }
    // gaps: the channel's spectrum of a carrier with a sub-tone, judged in a
    // gap of the keyed tone, against the bins' level in the other gaps
    std::vector<float> frame_bg(int view, int kf, bool gaps = false) const {
        const int lo = view ? 1 - NDB : 0, kc = kct();
        const double ct = ct_hz();
        std::vector<float> bg(static_cast<size_t>(NDB - lo), 0.0f), col;
        // the channel's spectrum of a carrier with a sub-tone: the frames with
        // the carrier up only - after a pause the window is the noise's, and a
        // strong carrier's sub-tone comb past COMB_MAX_HZ (its 3rd - 8th lines
        // at 80 dBHz) became a "tune" between carrier-up and the ID's first
        // mark (its first letter cut). (Without a sub-tone, all frames: a weak
        // A2A carrier's tracker drops out, and MOE at 33 dBHz went unread)
        std::vector<const DFrame*> use;
        for (const auto& fr : dfr_)
            if (fr.t0 >= 0 && fr.t0 > t_ - BG_FRAMES * FRAME_TICKS && (!view || kc <= 0 || carrier_held(fr.t0, fr.t0 + 16)))
                use.push_back(&fr);
        // ... and in a gap, the gaps' frames only. In a mark the tone's FM
        // takes the carrier's comb down by J0 of the tone's index (788 Hz at
        // 1.4 kHz: -9.6 dB) and spreads it around the tone's sidebands; in a
        // gap the comb is back whole. Over all frames of an ID whose marks
        // fill most of them, a gap's comb line stood over its median: the
        // 5th pair (474 Hz) of 94.85 Hz at 624 Hz deviation, 9.1 dB over, was
        // "another note" in the middle of a 9 WPM ID - "TUNE ch1 from 8.71
        // (view 1)", K1ABC read K1 + BC. A tune's notes in the gaps change
        // every half second: each bin holds one in few gap frames, under
        // their median
        if (gaps && view && kc > 0) {
            std::vector<const DFrame*> g;
            for (const DFrame* fr : use)
                if (frame_gap(*fr) == 1) g.push_back(fr);
            if (static_cast<int>(g.size()) >= BG_GAP_FRAMES) use.swap(g);
        }
        for (int k = lo; k < NDB; k++) {
            if (frame_skip(k, kf, kc, 4, view ? ct : 0)) continue;
            col.clear();
            for (const DFrame* fr : use) col.push_back(frame_at(*fr, view, k));
            bg[static_cast<size_t>(k - lo)] = col.empty() ? 0.0f : median_f(col);
        }
        return bg;
    }
    // edge: a mark's edge in the frame (its keying splatters the tone's line
    // over KEY_SPLAT_HZ either side)
    float frame_other(const DFrame& fr, int view, int kf, const std::vector<float>& bg, bool edge = false, int* where = nullptr) const {
        const int lo = view ? 1 - NDB : 0, kc = kct();
        const double ct = ct_hz();
        const int near = edge ? static_cast<int>(std::lround(KEY_SPLAT_HZ / SBIN_HZ)) : 4;
        float other = 0;
        auto mark_at = [&](int k) { if (where) *where = k; };
        for (int k = view ? 1 : 0; k < NDB; k++) {
            if (frame_skip(k, kf, kc, near, view ? ct : 0)) continue;
            const float b = bg[static_cast<size_t>(k - lo)], x = frame_at(fr, view, k);
            if (!view) {
                const float l = k >= LINE_NB ? fr.p[k - LINE_NB] : 0.0f, r = k + LINE_NB < NDB ? fr.p[k + LINE_NB] : 0.0f;
                if (x >= BUSY_OVER * b && x >= LINE_OVER * std::max(l, r) && x - b > other) other = x - b, mark_at(k);
                continue;
            }
            const float b2 = bg[static_cast<size_t>(-k - lo)], x2 = frame_at(fr, view, -k);
            if (x >= BUSY_PAIR_OVER * b && x2 >= BUSY_PAIR_OVER * b2 && std::min(x - b, x2 - b2) > other) other = std::min(x - b, x2 - b2), mark_at(k);
        }
        return other;
    }
    // live: a frame wholly in a gap of the keyed tone with another note in it
    // - a tune is playing. Its ticks are no keying (they end a transmission)
    // and a word next to them is cut (a tune's notes at the tone's pitch)
    void live_tune(const DFrame& fr) {
        if (fm_read()) fm_seen_t_ = t_;
        if (tone_ <= 0 || src_ < SRC_TONE || var_ < 0 || !lv_[src_][var_].ok) return;
        const int span = VC[var_] + VS[var_] - 1;
        const int64_t a = fr.t0 + 2 + span / 2 - 2, e = fr.t0 + 16 + 2 + span / 2 + 2;
        if (a < tstart_[src_] || e > t_ || t_ - a >= WIN_TICKS) return;
        const Levels& L = lv_[src_][var_];
        const float thr = static_cast<float>(L.lo + 0.5 * L.contrast);
        bool on = true, off = true;
        // the frame's ticks less a run of the tone at either end (the next
        // transmission's first mark right after a tune is not the tune's)
        int64_t ta = a, te = e;
        for (int64_t k = a; k < e; k++) {
            const float x = wdb_[src_][var_][static_cast<size_t>(k % WIN_TICKS)];
            if (src_ == SRC_FM && !fm_valid(k, var_)) return;
            if (x > thr) off = false;
            else on = false;
        }
        auto key_at = [&](int64_t k) { return wdb_[src_][var_][static_cast<size_t>(k % WIN_TICKS)] > thr; };
        while (te > ta && key_at(te - 1)) te--;
        while (ta < te && key_at(ta)) ta++;
        const int kf = static_cast<int>(std::lround(tone_ / SBIN_HZ));
        if (kf + 2 >= NDB) return;
        if (on) {
            for (int v = 0; v < 2; v++) {
                const double o = db(frame_own(fr, v, kf));
                mark_db_[v] = mark_n_ ? 0.8 * mark_db_[v] + 0.2 * o : o;
            }
            mark_n_++;
            return;
        }
        // a frame in a gap - or partly: a fast run of a tune's notes keeps the
        // tone's level flickering (the tone's own products are not looked at)
        if (mark_n_ < 2) return;
        for (int v = 0; v < 2; v++) {
            // the channel's spectrum only in a whole gap (the tone's own products
            // with the sub-tone and the noise make lines next to its marks there)
            if (v == 1 && !off) continue;
            // the discriminator only with the carrier up (a keyed carrier's
            // gaps are the discriminator's noise, not another note) and when it
            // reads the keying (an FM tone: an AM tone's dips make broadband
            // discriminator noise, no note). (Kept beside the sound runs: they
            // do not run where the envelope keys too - an FM fox's weak
            // sub-tone can make it - and a 31 WPM T4IFL's tune then read
            // "T" in front without this view)
            if (v == 0 && (!carrier_held(fr.t0, fr.t0 + 16) || !fm_seen())) continue;
            if (v == 1 && !frame_centred(fr)) continue;
            int kw = 0;
            const std::vector<float> bgv = frame_bg(v, kf, true);
            const float other = frame_other(fr, v, kf, bgv, !off, &kw);
            if (other <= 0 || db(other) < mark_db_[v] - BUSY_DB[v]) continue;
            const double own = db(frame_own(fr, v, kf));
            if (fdebug() && std::getenv("MORSE_TDEBUG"))
                std::fprintf(stderr, "  tunefr ch%d %.2f view %d off %d k %d (%.0f Hz) x %.1f dB bg %.1f dB mark %.1f dB own %.1f dB kct %d\n", serial_,
                             fr.t0 * TICK_S, v, off, kw, kw * SBIN_HZ, db(frame_at(fr, v, kw)), db(bgv[static_cast<size_t>(kw - (v ? 1 - NDB : 0))]),
                             mark_db_[v], own, kct());
            // P2: the gap is the view's own too - a whole gap by the key's
            // levels with the tone's line in the same frame at its marks'
            // level (its marks' mean or over) is a mark the levels did not see (just after a change of
            // the key observable, CF8BQD's 3.6 WPM first dash read "off"
            // through 0.6 s). The lines next to it are the tone's FM products
            // with its strong sub-tone (n x tone + 3 x sub-tone), no other
            // note: the dash went into a tune, "RF8BQD" named over CF8BQD
            if (off && own_gap_on() && own >= mark_db_[v]) continue;
            // a tune plays on: two such frames in a row (one alone may be a click)
            const bool run = pend_e_ >= a - 4;
            const int64_t a0 = run ? pend_a_ : ta;
            pend_a_ = ta;
            pend_e_ = e;
            if (!run || te <= ta) return;
            if (!tune_.empty() && tune_.back().second >= a0) {
                tune_.back().second = te;
                return;
            }
            tune_.emplace_back(a0, te);
            while (tune_.size() > 64) tune_.pop_front();
            if (fdebug())
                std::fprintf(stderr, "TUNE ch%d from %.2f (view %d) tone %.0f\n", serial_, a0 * TICK_S, v, tone_);
            return;
        }
    }
    // the channel's spectrum is the carrier's sidebands (lines in pairs
    // around its centre) only once the carrier's frequency is measured - its
    // segment settled. Before, a new transmitter off the channel's centre
    // makes pairs that are no notes: in the 0.36 s of bare carrier before a
    // second fox's ID (120 Hz from the first) a "tune" touched the ID's
    // first mark (the morse-piccon entry, 2 of 6 noise seeds)
    bool frame_centred(const DFrame& fr) const {
        const double s = seg_abs(fr.t0);
        for (auto it = segs_.rbegin(); it != segs_.rend(); ++it)
            if (it->a_abs <= s) return it->settled && it->settled_abs <= s;
        return true;
    }
    bool in_tune(int64_t k) const {
        for (auto it = tune_.rbegin(); it != tune_.rend(); ++it)
            if (k >= it->first && k < it->second) return true;
            else if (it->second < k - 2 * WIN_TICKS) break;
        return false;
    }

    // the next burst of the same carrier (its frequency and sub-tone) as the
    // one whose tone read a clear word, with that tone still: a new pitch then
    // needs Morse's two mark lengths (a tune before the ID keys at its notes)
    bool soft_locked() const {
        if (lock_seg_ <= 0 || segs_.empty() || std::fabs(tone_ - lock_tone_) >= 30) return false;
        const Segment& g = segs_.back();
        if (!g.open || !g.settled || g.id == lock_seg_) return false;
        return std::fabs(g.freq_hz - lock_freq_) <= LOCK_HZ &&
               ((g.ctcss_hz <= 0 && lock_ct_ <= 0) || std::fabs(g.ctcss_hz - lock_ct_) <= LOCK_CTCSS_HZ);
    }
    bool locked() const {
        if (lock_seg_ > 0 && !segs_.empty() && segs_.back().open && segs_.back().id == lock_seg_) return true;
        return lock_t_ >= 0 && t_ - lock_t_ < static_cast<int64_t>(LOCK_S / TICK_S) && state_ != DOWN && segs_.empty();
    }

public:
    // a word read (after its cut flag): a clear one locks the tone
    void note_word(const Word& w) {
        if (w.cut || w.unknown || w.quality < 0.9 || w.text.size() < 3) return;
        lock_t_ = t_;
        // its segment: the open one - or the last, closed after the word's
        // last mark (an ID at the end of a burst comes out after carrier-down:
        // a 10 WPM fox's tune,id never carried its lock to the next burst)
        lock_seg_ = 0;
        if (!segs_.empty()) {
            const Segment& g = segs_.back();
            if (g.open || (seg_abs(w.e + G_ - 1) >= g.a_abs && seg_abs(w.e + G_ - 1) <= g.e_abs)) lock_seg_ = g.id;
        }
        lock_tone_ = tone_;
        if (lock_seg_) {
            lock_freq_ = segs_.back().freq_hz;
            lock_ct_ = segs_.back().ctcss_hz;
        }
    }
    // a word (stream ticks) with a tune's notes (at this tone) inside it (no
    // margin: a word cut next to a span ends its transmission, and the rest
    // of the ID a letter gap later came out as a new, clean word - KB4LMN
    // read B4LMN; a word near a span is the word-gap rule's)
    bool overlaps_tune(int64_t a, int64_t e) const {
        const int64_t off = G_ - 1;    // stream ticks -> level ticks
        for (const auto& t : tune_)
            if (t.first < e + off && t.second > a + off) return true;
        return false;
    }
    // a word's cut for a tune: one with the tune's notes in it (true: its
    // transmission ends, the next marks start afresh). (A word a tune only
    // touched - within a spectrum frame of its first or last mark - was cut
    // too, its edge "uncertain": with the sound-run judge its mutant,
    // removing it, changed no run of round 2's 68 wrong-ID runs and 12 runs
    // it lost - deleted)
    bool tune_cut(Word& w) const {
        if (w.cut) return false;
        if (overlaps_tune(w.a, w.e)) return w.cut = true;
        return false;
    }

private:
    // a line at pitch f in a spectrum: the current tone refined, or a candidate
    void tone_line(double f, float p) {
        if (fixed_tone_ > 0) return;
        if (tone_ > 0 && std::fabs(f - tone_) < 30) {
            set_tone_now(0.8 * tone_ + 0.2 * f);
            return;
        }
        // a harmonic of a tone that keys: its own sidebands (FM's 2nd pair),
        // not another pitch. (Not the other way: the tone may BE such a pair -
        // at index ~2.8 FM's 2nd pair is its strongest, the AM search took
        // 2130 Hz for a 1065 Hz FM tone and the row said "A2A"; the
        // fundamental stays a candidate, check_cands decides)
        if (tone_ > 0 && src_ >= SRC_TONE && var_ >= 0 && lv_[src_][var_].ok) {
            for (int k = 2; k <= 4; k++)
                if (std::fabs(f - k * tone_) < 0.04 * f) return;
        }
        for (auto& c : cands_)
            if (std::fabs(c.f - f) < 30) {
                c.f = f;
                c.p = std::max(c.p, p);
                c.seen = t_;
                return;
            }
        if (cands_.size() < 8) cands_.push_back({f, p, t_, -1000000, 0, t_});
    }
    // check the candidates (strongest first, up to CAND_CHECKS each time, each
    // now and then); the clearest keyed one becomes the tone - unless the tone
    // keys too: then only one keyed much more clearly (CAND_BETTER), and in
    // the middle of a transmission that read, only with the same marks (the
    // tone's sideband, a sub-tone's product with it: the same Morse read better)
    // the discriminator's line at pitch f (+-1 bin) in the frames wholly
    // inside the marks of a key (its median; 0 = fewer than 2 such frames) -
    // during the marks, not on average (a tune's note is loud in between)
    float fline(double f, const Keyed& K) const {
        const int k = static_cast<int>(std::lround(f / SBIN_HZ));
        if (k < 1 || k + 1 >= NDB || K.on.empty()) return 0;
        std::vector<float> v;
        for (const auto& fr : dfr_) {
            if (fr.t0 < 0) continue;
            bool on = true;
            for (int64_t t = fr.t0 + 2; t < fr.t0 + 14 && on; t++) {
                const int64_t i = t - K.first;
                on = i >= 0 && i < static_cast<int64_t>(K.on.size()) && K.on[static_cast<size_t>(i)];
            }
            if (on) v.push_back(std::max({fr.p[k - 1], fr.p[k], fr.p[k + 1]}));
        }
        return v.size() < 2 ? 0.0f : median_f(v);
    }
    // a pitch's RF sidebands in the frames inside its marks: AM's and FM's are
    // a pair of equal power; a carrier on one side only (a neighbour keying
    // - two neighbours taking turns at +-f look like a pair on average) is no tone
    // a carrier keyed with its marks (its bursts under HELD_S - A1A / A2A
    // keyed, the transmitter's tone on it in each mark)
    bool keyed_carrier() const {
        if (state_ == UNKNOWN || decided_ < 0 || last_burst_held()) return false;
        return !(state_ == UP && uprun_[static_cast<size_t>(decided_ % WIN_TICKS)] >= static_cast<int>(HELD_S / TICK_S));
    }
    bool pair_in_marks(double f, const Keyed& K) const {
        const int k = static_cast<int>(std::lround(f / SBIN_HZ));
        if (k < 1 || k + 1 >= NDB || K.on.empty()) return true;
        std::vector<float> ratio, tmp;
        int n_in = 0;
        for (const auto& fr : dfr_) {
            if (fr.t0 < 0) continue;
            bool on = true;
            for (int64_t t = fr.t0 + 2; t < fr.t0 + 14 && on; t++) {
                const int64_t i = t - K.first;
                on = i >= 0 && i < static_cast<int64_t>(K.on.size()) && K.on[static_cast<size_t>(i)];
            }
            if (!on) continue;
            auto at = [&](int j) { return std::max({fr.r[j - 1 + NDB], fr.r[j + NDB], fr.r[j + 1 + NDB]}); };
            const float up = at(k), lo = at(-k);
            tmp.assign(fr.r, fr.r + 2 * NDB);
            const float noise = median_f(tmp) + 1e-30f;
            n_in++;
            if (std::max(up, lo) < 10 * noise) continue;   // too weak to tell (FM with J1 ~ 0)
            ratio.push_back(std::max(up, lo) / (std::min(up, lo) + 1e-30f));
        }
        // On a carrier keyed with its marks a tone of its own is in every mark
        // (A2A: AM's pair at +-f): a pitch with no sidebands in most of its
        // marks' frames is another transmitter's - the discriminator follows
        // whatever else is in the channel's band. (The morse-mixed-emissions
        // entry's FM fox MOE 5.5 kHz below the A2A keyed beacon MO: its 800 Hz
        // keyed in MO's channel, "CAND ch3 800 d' 7.9 (tone 1020)", and took
        // the tone from MO's 1020 Hz whenever MO's 3 s window held its word
        // gap ("vs tone 1020 d' 0.0") - live every 1 - 2 s, the row's mode
        // flipping A2A / FM, MO named late or not at all)
        if (keyed_carrier() && n_in >= 2 && 2 * static_cast<int>(ratio.size()) < n_in) {
            if (fdebug()) std::fprintf(stderr, "  %.0f: sidebands in %d of %d mark frames on a keyed carrier\n", f, static_cast<int>(ratio.size()), n_in);
            return false;
        }
        return ratio.size() < 2 || median_f(ratio) < SIDE_ASYM;
    }
    // two pitches a sub-tone's products apart (or neighbouring notes)
    static bool subtone_apart(double f1, double f2) { return std::fabs(f1 - f2) <= COMB_MAX_HZ + 10; }
    // h a whole multiple (2 - 4) of f: an FM tone's sideband pair at h
    static bool harmonic_of(double h, double f) {
        for (int k = 2; k <= 4; k++)
            if (std::fabs(h - k * f) < 0.04 * h) return true;
        return false;
    }
    // an FM carrier: the discriminator reads the keying, or a sub-tone is up on it
    bool fm_carrier() const { return fm_read() || subtone_centred(true); }
    // the discriminator reads the keying: an FM tone (its line is the tone's
    // own; an AM tone's discriminator is noise)
    bool fm_read() const { return lv_[SRC_FM][best_var_[SRC_FM]].ok; }
    // ... within the last FM_SEEN_S (its levels flicker while a tune plays)
    bool fm_seen() const { return fm_seen_t_ >= 0 && t_ - fm_seen_t_ < static_cast<int64_t>(FM_SEEN_S / TICK_S); }
    // a key with Morse's two mark lengths (dash ~ 3 dots): a callsign ID has
    // both; a tune's notes of one length (and rests) don't
    static bool dot_dash(const Keyed& K) {
        std::vector<int> m;
        int run = 0;
        for (size_t i = 0; i <= K.on.size(); i++) {
            if (i < K.on.size() && K.on[i]) {
                run++;
                continue;
            }
            if (run > 0) m.push_back(run);
            run = 0;
        }
        if (m.size() < 4) return false;
        std::sort(m.begin(), m.end());
        const double sh = m[m.size() / 4], lo = m[(m.size() * 9) / 10 < m.size() ? (m.size() * 9) / 10 : m.size() - 1];
        return lo >= DASH_MIN * sh && lo <= DASH_MAX * sh;
    }
    void check_cands() {
        cands_.erase(std::remove_if(cands_.begin(), cands_.end(),
                                    [&](const Cand& c) { return t_ - c.seen > static_cast<int64_t>(2.0 / TICK_S); }),
                     cands_.end());
        if (cands_.empty() || fixed_tone_ > 0) return;
        // the tone read Morse in this carrier's burst: it stays for the burst
        // (one fox per burst; a tune's notes with rests between them can look
        // like slow keying) - but for its own product with the sub-tone
        const bool lk = tone_ > 0 && locked();
        const bool soft = tone_ > 0 && !lk && soft_locked();
        std::sort(cands_.begin(), cands_.end(), [](const Cand& x, const Cand& y) { return x.p > y.p; });
        const bool dbg = fdebug();
        int checks = 0;
        Keyed best;
        double bf = 0;
        for (auto& c : cands_) {
            if (checks >= CAND_CHECKS) break;
            if (lk && !(fm_carrier() ? std::fabs(c.f - tone_) >= 30 : subtone_apart(c.f, tone_) || harmonic_of(tone_, c.f))) continue;
            const int64_t wait = static_cast<int64_t>(CAND_RECHECK_S / TICK_S) * (c.fails >= 3 ? 6 : 1);
            if (t_ - c.checked < wait) continue;
            c.checked = t_;
            checks++;
            Keyed k = keyed_at(c.f);
            if (dbg) std::fprintf(stderr, "CAND ch%d %.0f d' %.1f (tone %.0f) t %.2f\n", serial_, c.f, k.d, tone_, t_ * TICK_S);
            if (k.d > 0 && soft && !dot_dash(k)) {
                // checked below against the tone when it is the same Morse
                const Keyed cur = keyed_at(tone_);
                if (!(cur.d > 0 && agreement(cur, k) >= SAME_KEYING)) {
                    if (dbg) std::fprintf(stderr, "  %.0f: no dots and dashes (soft lock)\n", c.f);
                    k.d = 0;
                }
            }
            if (k.d > 0 && !pair_in_marks(c.f, k)) {
                if (dbg) std::fprintf(stderr, "  %.0f one-sided: another carrier\n", c.f);
                k.d = 0;
            }
            if (k.d > 0 && tone_ > 0 && std::fabs(c.f - tone_) >= 30) {
                const Keyed cur = keyed_at(tone_);
                if (cur.d > 0 && agreement(cur, k) >= SAME_KEYING) note_same(c.f);
            }
            if (k.d <= 0) {
                // (a fail counts once the pitch's kept samples cover the window:
                // an A2A fox at 33 dBHz failed thrice in its first 2.5 s and was
                // looked at again only after 4.5 s more)
                if (t_ - c.first >= static_cast<int64_t>(CAND_LONG_S / TICK_S)) c.fails++;
                continue;
            }
            if (k.d > best.d) {
                best = std::move(k);
                bf = c.f;
            }
        }
        if (best.d <= 0) return;
        // a product of the tone with the sub-tone: the tone itself instead
        for (auto& c : cands_) {
            if (!subtone_apart(c.f, bf) || std::fabs(c.f - bf) < 30) continue;
            Keyed k = keyed_at(c.f);
            if (k.d <= 0 || agreement(k, best) < SAME_KEYING) continue;
            if (fline(c.f, best) < PRODUCT_RATIO * fline(bf, best)) continue;
            if (dbg) std::fprintf(stderr, "  %.0f is a product of %.0f\n", bf, c.f);
            best = std::move(k);
            bf = c.f;
            break;
        }
        // the lock carried over: another pitch only with Morse's two mark lengths
        if (soft && !dot_dash(best) && !subtone_apart(bf, tone_)) {
            if (dbg) std::fprintf(stderr, "  %.0f: no dots and dashes (soft lock)\n", bf);
            return;
        }
        if (tone_ > 0) {
            const Keyed cur = keyed_at(tone_);
            const bool same = cur.d > 0 && agreement(cur, best) >= SAME_KEYING;
            if (dbg) std::fprintf(stderr, "  vs tone %.0f d' %.1f same %d\n", tone_, cur.d, same);
            // (or of any carrier whose discriminator line at the new pitch is the
            // stronger: two FM foxes without sub-tones taking turns, 1000 / 600 Hz -
            // the old tone kept reading the second through its RF sidebands, its
            // row "A2A 1000 Hz"; review B1)
            const bool disc = fline(bf, cur) >= PRODUCT_RATIO * fline(tone_, cur);
            if (same && (fm_carrier() || harmonic_of(tone_, bf) || disc) && std::fabs(tone_ - bf) >= 30) {
                // the same Morse at another pitch of an FM carrier (a sub-tone's
                // product, a tune's note keyed with it): the stronger discriminator line
                if (fline(bf, cur) < PRODUCT_RATIO * fline(tone_, cur)) return;
            } else {
                if (lk) return;
                if (cur.d > 0 && best.d < CAND_BETTER * cur.d) return;
                if (ms_.in_tx() && ms_.clean_words() > 0 && !same) return;
            }
        }
        cands_.erase(std::remove_if(cands_.begin(), cands_.end(), [&](const Cand& c) { return std::fabs(c.f - bf) < 30; }),
                     cands_.end());
        ms_.abort(ev);                   // read again with the new tone from the kept samples
        acquire(bf);
    }

    // --- samples and ticks ----------------------------------------------------
    void sample(kp::cf z) {
        zh_[static_cast<size_t>(n2_ % static_cast<int64_t>(zh_.size()))] = z;
        n2_++;
        carrier_sample(z);
        TickOut out;
        const bool done = obs_.push(z, out);
        if (!sld_.empty()) sl_keep(n2_ - 1, obs_.d(), obs_.zp());
        sraw_.push_back(z);
        fraw_.push_back(obs_.d());
        if (done) on_tick(out);
        if (static_cast<int>(sraw_.size()) == NS) spectrum();
        // the second look at each word given at this sample (on what the
        // channel holds now: the same whatever the input's block size);
        // applied when the words are reported (Receiver::process)
        if (ev.words.size() > sl_next_) {
            for (size_t i = sl_next_; i < ev.words.size(); i++)
                if (!sld_.empty()) second_look(ev.words[i]);
            sl_next_ = ev.words.size();
        }
    }

    void on_tick(const TickOut& out) {
        const size_t w = static_cast<size_t>(t_ % WIN_TICKS);
        for (int s = 0; s < NSRC; s++)
            for (int v = 0; v < NVAR; v++) wdb_[s][v][w] = out.lvl[s][v];
        carrier_tick();
        t_++;
        if (t_ % STATS_TICKS == 0) stats();
        const int64_t d = t_ - 1 - LA_TICKS;
        if (d < 0) return;
        decide(d);
    }

    // the key at level index d -> debounce -> the Morse stream
    void decide(int64_t d) {
        if (d == 0) ms_.set_visible(0, hard_near());
        // the carrier came up: a tone observable sees from here (nothing was sent
        // before) - when the carrier is held through the marks (its last burst
        // HELD_S or longer); a carrier keyed with the tone starts each mark
        if (src_ >= SRC_TONE && up_edge(d) && last_burst_held()) ms_.set_visible(d, CUT_NEAR_CARRIER);
        bool key = false;
        const bool tune = src_ >= SRC_TONE && in_tune(d);
        // a word the tune broke off: its end may be lost (cut - the morse-piccon
        // entry through kraken_doa named a W2XYZ broken off in its Y)
        const size_t nw0 = ev.words.size();
        if (tune && ms_.in_tx()) ms_.end_now(ev);
        for (size_t i = nw0; i < ev.words.size(); i++) {
            if (!ev.words[i].cut) {
                ev.words[i].cut = true;
                ms_.uncount(ev.words[i]);
            }
        }
        if (!tune && !shadow && src_ >= 0 && var_ >= 0 && lv_[src_][var_].ok && d >= tstart_[src_] &&
            (src_ != SRC_FM || fm_valid(d, var_))) {
            const Levels& L = lv_[src_][var_];
            const float v = wdb_[src_][var_][static_cast<size_t>(d % WIN_TICKS)];
            key = raw_ ? v > L.lo + 0.42 * L.contrast : v > L.lo + 0.58 * L.contrast;
            last_key_abs = tick_origin() + static_cast<double>(d) * TICK * DEC;
        }
        // (A mark that began within a spectrum frame of a tune's end was held
        // off as the tune's last note until the key stayed off 128 ms - "the
        // tail rule". The sound runs judge that note now, whatever its pitch:
        // with the rule removed two more transmissions were named on round 2's
        // 68 wrong-ID runs and none lost - deleted)
        if (key != raw_ && fdebug() && std::getenv("MORSE_KDEBUG") && src_ >= 0 && var_ >= 0)
            std::fprintf(stderr, "KEY ch%d %d at %.3f src %d/%d lvl %.1f lo %.1f c %.1f up(d) %d up(d+6) %d decided %.3f\n", serial_, key ? 1 : 0,
                         d * TICK_S, src_, var_, wdb_[src_][var_][static_cast<size_t>(d % WIN_TICKS)], lv_[src_][var_].lo, lv_[src_][var_].contrast,
                         uprun_[static_cast<size_t>(d % WIN_TICKS)], uprun_[static_cast<size_t>((d + 6) % WIN_TICKS)], decided_ * TICK_S);
        raw_ = key;
        // debounce: a change counts after G ticks; both edges move by the same G - 1
        if (key != deb_) {
            if (++deb_n_ >= G_) {
                deb_ = key;
                deb_n_ = 0;
            }
        } else {
            deb_n_ = 0;
        }
        const bool was = ms_.in_tx();
        const int clean = ms_.clean_words();
        const size_t nw = ev.words.size();
        ms_.push(deb_, d - (G_ - 1), ev);
        // a word next to a tune's notes is the tune's: cut, and its
        // transmission ends with it (the next marks start afresh - an ID after
        // a pause is not read at the tune's "speed")
        bool tuned = false;
        for (size_t i = nw; i < ev.words.size(); i++) {
            Word& w = ev.words[i];
            const bool c0 = w.cut;
            tuned |= tune_cut(w);
            if (w.cut && !c0) ms_.uncount(w);
        }
        if (tuned && ms_.in_tx()) ms_.end_now(ev);
        for (size_t i = nw0; i < ev.words.size(); i++) given_word_e_ = std::max(given_word_e_, ev.words[i].e);
        // (its last mark's end, not the tick its end was decided - a word gap
        // or more later: a second fox keying up in that time on another pitch
        // was replayed from there at its pitch, its first letter lost)
        if (was && !ms_.in_tx() && clean > 0) clean_until_ = std::min(d, ev.tx_e + G_ - 1);
        last_d_ = d;
    }
    // a word gap: a mark this close to where the observable began to see may have lost its start
    int hard_near() const {
        const double u = unit_ticks();
        return u > 0 ? static_cast<int>(std::clamp(6 * u, 25.0, 125.0)) : 100;
    }

    // the key observable just became valid (or a new tone): the last seconds
    // decided again with its levels (a transmission's first marks came before
    // the levels knew there was a signal)
    void replay(int64_t from_tick, int64_t back = REPLAY_TICKS, int64_t mute = -1, int64_t quiet_from = -1) {
        if (last_d_ < 0) return;
        const int64_t from = std::max({from_tick, last_d_ - back, t_ - WIN_TICKS + 1, clean_until_ + 1, int64_t(0)});
        if (from > last_d_) return;
        if (fdebug())
            std::fprintf(stderr, "REPLAY ch%d %.2f .. %.2f src %d var %d\n", serial_, from * TICK_S, last_d_ * TICK_S, src_, var_);
        ms_.abort(ev);
        ms_.restart();
        ms_.mute_until(mute);
        // (from a tune's end - the floor - the observable saw the quiet
        // between it and the ID's first mark: not a cut start. With the
        // judge's runs held to notes the floor is the tune's last note; a
        // 10 WPM ID 0.4 s after its tune was "cut" in its first transmission,
        // its name waiting for the third - PicCon cells at 10 - 25 WPM)
        ms_.set_visible(from, from == quiet_from ? 0 : hard_near());
        raw_ = deb_ = false;
        deb_n_ = 0;
        const int64_t to = last_d_;
        for (int64_t d = from; d <= to; d++) decide(d);
    }

    // a variant's span within half a dot (u ticks; 0 = speed unknown: up to 40 ms)
    static bool fits(int v, double u) {
        const int span = VC[v] + VS[v] - 1;
        return u > 0 ? span <= std::max(2.0, u / 2) : span <= 10;
    }

    // the window of an observable (oldest first): the FM observable only where
    // its carrier was up; a tone's not where a tune played (its long notes are no marks)
    int window(int s, int v, std::vector<float>& buf) const {
        const int64_t from = std::max<int64_t>(tstart_[s], t_ - STAT_TICKS);
        buf.clear();
        int valid = 0;
        for (int64_t k = from; k < t_; k++) {
            float x = wdb_[s][v][static_cast<size_t>(k % WIN_TICKS)];
            if (s == SRC_FM && !fm_valid(k, v)) x = GATED;
            if (s != SRC_CARRIER && tmask_[static_cast<size_t>(k % WIN_TICKS)]) x = GATED;
            valid += x > GATED;
            buf.push_back(x);
        }
        return valid;
    }

    void stats_levels() {
        // the tune's ticks in the window
        std::fill(tmask_.begin(), tmask_.end(), 0);
        for (const auto& tn : tune_)
            for (int64_t k = std::max(tn.first, t_ - STAT_TICKS); k < std::min(tn.second, t_); k++) tmask_[static_cast<size_t>(k % WIN_TICKS)] = 1;
        std::vector<float> buf;
        buf.reserve(STAT_TICKS);
        for (int s = 0; s < NSRC; s++) {
            const bool avail = (s == SRC_CARRIER || tone_ > 0) && t_ - tstart_[s] >= 100;
            // the shortest smoothing nearly as clear as the clearest: longer
            // smoothing always narrows the levels, but smears the marks of
            // fast keying (not more than half a dot)
            const double u = unit_ticks();
            double top = 0;
            for (int v = 0; v < NVAR; v++) {
                // the observable in use stays valid down to a lower clarity (no switching back and forth)
                if (avail) {
                    window(s, v, buf);
                    // (and down to one mark fewer: at 3 WPM the first two
                    // dashes of a Z fill the window's 6 s with two marks once
                    // the tune before them leaves it - the levels went invalid
                    // inside the second dash and cut it, Z read as "MI")
                    const bool in_use = s == src_ && v == var_;
                    lv_[s][v] = levels_of(buf.data(), static_cast<int>(buf.size()), in_use ? 0.75 * MIN_DPRIME : MIN_DPRIME, gate_db_,
                                          in_use ? MIN_MARKS - 1 : MIN_MARKS);
                } else {
                    lv_[s][v] = Levels();
                }
                if (lv_[s][v].ok && fits(v, u)) top = std::max(top, lv_[s][v].dprime);
            }
            int bv = -1;
            for (int v = 0; v < NVAR && bv < 0; v++)
                if (lv_[s][v].ok && fits(v, u) && lv_[s][v].dprime >= 0.75 * top) bv = v;
            if (bv < 0) {
                bv = 0;
                for (int v = 1; v < NVAR; v++)
                    if (lv_[s][v].dprime > lv_[s][bv].dprime) bv = v;
            }
            best_var_[s] = bv;
        }
        // FM with a keyed tone: its carrier DROPS while the tone is on - keyed
        // the wrong way round. The carrier keys only when it rises with the
        // tone's sidebands (A1A has no tone; A2A's keyed carrier rises with it)
        if (tone_ > 0) {
            if (corr(SRC_CARRIER, SRC_SB) < -0.2)
                for (int v = 0; v < NVAR; v++) lv_[SRC_CARRIER][v].ok = false;
            // the discriminator's tone keyed by someone else (it follows the
            // strongest signal in its band): neither with this carrier's
            // sidebands nor against its carrier line. FM's own tone scales
            // every line of the carrier by J0 (its index) and adds its
            // sidebands: one of the two moves with it. Not the sidebands
            // alone: at index ~4 (J1 ~ 0) under a sub-tone near tone / k (546
            // Hz on 131.8 Hz) they hold the sub-tone's 4th line, which DROPS
            // with the tone (-0.73) - the tone was dropped and an RF product
            // read wrong letters
            const double cs = corr(SRC_FM, SRC_SB), cc = corr(SRC_FM, SRC_CARRIER);
            const bool veto = !subtone_centred(true) && cs < 0.2 && cc > -0.2;
            if (veto)
                for (int v = 0; v < NVAR; v++) lv_[SRC_FM][v].ok = false;
        }
    }
    // correlation of two observables' levels (variant 1) over the window (where both count)
    double corr(int a, int b) const {
        const int64_t from = std::max({tstart_[a], tstart_[b], t_ - STAT_TICKS});
        double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
        int64_t n = 0;
        for (int64_t k = from; k < t_; k++) {
            if ((a == SRC_FM || b == SRC_FM) && !fm_valid(k, 1)) continue;
            const size_t i = static_cast<size_t>(k % WIN_TICKS);
            const double x = wdb_[a][1][i], y = wdb_[b][1][i];
            sx += x, sy += y, sxx += x * x, syy += y * y, sxy += x * y;
            n++;
        }
        if (n < 100) return a == SRC_FM ? 0 : 1;   // too little to tell: FM not trusted, the carrier not vetoed
        const double m = static_cast<double>(n);
        const double c = sxy / m - sx * sy / m / m;
        const double vx = sxx / m - sx * sx / m / m, vy = syy / m - sy * sy / m / m;
        return vx > 0 && vy > 0 ? c / std::sqrt(vx * vy) : 0;
    }
    // the observable (and smoothing) to key on: the clearest two levels - the
    // discriminator's preferred on an FM signal (its sidebands' contrast is
    // capped by a sub-tone's lines next to them)
    void choose() {
        int ws = src_, wv = var_;
        const bool cur_ok = src_ >= 0 && var_ >= 0 && lv_[src_][var_].ok;
        auto allowed = [&](int s) {
            return pick == PICK_AUTO || (pick == PICK_CARRIER && s == SRC_CARRIER) || (pick == PICK_TONE && s != SRC_CARRIER);
        };
        auto score = [&](int s, int v) { return lv_[s][v].dprime * (s == SRC_FM ? 1.25 : 1.0); };
        // between transmissions, or in one that has read no clean word yet:
        // another observable 1.2 x clearer (a separate "two bad words in a
        // row" clause, BAD_WORDS, changed no test in either round - deleted).
        // Inside a transmission only when it can be read again from its start
        // (the replay reaches back as far as the ticks kept): a slow sender's
        // ID is one word that takes up to 25 s at 3 WPM - a switch late in it
        // replayed from the middle and lost its first letters ("E5WHV" for
        // S5WHV at 4 WPM)
        const bool mid = cur_ok && ms_.in_tx();
        // (or as far back as the observable in use sees: a switch at the
        // channel's start, MOE at 10 WPM, is no loss)
        auto reaches = [&](int s) {
            const int64_t from = std::max({tstart_[s], t_ - WIN_TICKS + 1, clean_until_ + 1});
            return from <= ms_.tx_start() - hard_near() - 2 || from <= tstart_[src_];
        };
        if (!cur_ok || !ms_.in_tx() || ms_.clean_words() == 0) {
            int bs = -1, bvv = -1;
            for (int s = 0; s < NSRC; s++) {
                if (!allowed(s)) continue;
                const int v = best_var_[s];
                if (!lv_[s][v].ok) continue;
                if (bs < 0 || score(s, v) > score(bs, bvv)) bs = s, bvv = v;
            }
            if (bs >= 0 && (!cur_ok || !allowed(src_) || score(bs, bvv) > 1.2 * score(src_, var_)) &&
                (!mid || !allowed(src_) || reaches(bs))) {
                ws = bs;
                wv = bvv;
            }
            if (!allowed(ws)) ws = -1;
        }
        if (ws != src_ || wv != var_) {
            if (fdebug())
                std::fprintf(stderr, "SRC ch%d %d/%d -> %d/%d t %.2f (d' %.1f %.1f %.1f %.1f ok %d%d%d%d corr fm/sb %.2f fm/c %.2f)\n", serial_, src_, var_, ws, wv, t_ * TICK_S,
                             lv_[0][best_var_[0]].dprime, lv_[1][best_var_[1]].dprime, lv_[2][best_var_[2]].dprime, lv_[3][best_var_[3]].dprime,
                             lv_[0][best_var_[0]].ok, lv_[1][best_var_[1]].ok, lv_[2][best_var_[2]].ok, lv_[3][best_var_[3]].ok,
                             tone_ > 0 ? corr(SRC_FM, SRC_SB) : 0.0, tone_ > 0 ? corr(SRC_FM, SRC_CARRIER) : 0.0);
            src_ = ws;
            var_ = wv;
            raw_ = deb_ = false;
            deb_n_ = 0;
        }
        if (!ms_.in_tx()) {
            // a blip shorter than half the smoothing is noise. (It was a fifth
            // of the last transmission's dot too - up to 10 ticks, a 31 WPM
            // dot after a slow ID: the next transmission's speed is unknown here)
            const int span = var_ >= 0 ? VC[var_] + VS[var_] - 1 : 2;
            G_ = std::clamp(static_cast<int>(std::lround(span / 2.0)), 2, 10);
        }
    }
    void stats() {
        check_cands();
        stats_levels();
        const int s0 = src_, v0 = var_;
        choose();
        const bool ok_now = src_ >= 0 && var_ >= 0 && lv_[src_][var_].ok;
        // the key observable just became valid, or another one is clearer: the
        // last seconds decided again with it (unless they read already)
        // (a switch within a transmission: from before its first mark - clear
        // of the cut a visibility start makes -, as far as the levels reach,
        // the words it gave already read again but not given twice; a replay
        // starting inside the ID's first dash lost it, one starting after a
        // Farnsworth sender's word gaps split its next word's letters)
        if (ok_now && ((!was_ok_ && !ms_.in_tx()) || ((src_ != s0 || var_ != v0) && ms_.clean_words() == 0))) {
            // (and back to END_S before where its keying began - at 3 WPM
            // the three marks that make the levels valid take up to 5 s, and
            // the first was lost behind REPLAY_TICKS; what ended before that
            // keying was given already. Not further: 3.6 s before it a 15 s
            // tune's notes at the ID's pitch were read into it, "?NECQ8UN")
            int64_t back = REPLAY_TICKS, mute = -1;
            int64_t floor = -1;
            const int64_t ks = keying_start(&floor);
            if (ks >= 0 && last_d_ >= 0) {
                back = std::max(back, last_d_ - std::max(ks - static_cast<int64_t>(END_S / TICK_S) - 10, floor));
                // (the words of a transmission that ended were muted here
                // too: its mutant, removing it, changed no run of the kit's quick
                // set and no scene - deleted)
                mute = ks - 1;
            }
            if (ms_.in_tx() && last_d_ >= 0) {
                back = std::max(back, last_d_ - (ms_.tx_start() - hard_near() - 2));
                // (+ MUTE_SLACK: another variant's smoothing moves a mark's end a few ticks)
                if (ms_.tx_word_end() >= 0) mute = std::max(mute, ms_.tx_word_end() + MUTE_SLACK);
            }
            if (floor >= 0 && last_d_ >= 0) back = std::min(back, last_d_ - floor);
            // the levels just turned valid: the tune looked for again over the
            // kept frames first, as at a tone change (live, live_tune saw nothing
            // while they were not valid). A 4 WPM ID after its tune on the last
            // transmission's tone: no tone change, the levels valid only 0.7 s
            // into the ID, and the tune's last note at the pitch, a letter gap
            // before the ID, read as its first letter - "EI0HLW" in 3 of 6
            // transmissions. (Over only the frames it had passed over, adding to
            // the tunes found before: a 3 WPM ID's first K went into a tune,
            // KK4DQ named in none of 4 transmissions instead of 2)
            if (!was_ok_) find_tunes();
            replay(tstart_[src_], back, mute, floor);
        }
        was_ok_ = ok_now;
    }

    // where the key observable's keying began (-1: none): its marks (at the
    // levels' middle) back from the last decided tick through gaps under
    // END_S (a gap that long ends a transmission), within the levels'
    // window, not into a tune (it ends a transmission too). `floor`: the
    // first tick a replay may decide - after a tune, and after a mark that
    // touches the tune's end (within a spectrum frame: a note at the pitch
    // right after the tune's others is the tune's last note - P2; replayed,
    // it was read into the ID, "TS1TP" at 9 WPM, "ES1TP" at 5)
    int64_t keying_start(int64_t* floor = nullptr) const {
        if (floor) *floor = -1;
        if (src_ < 0 || var_ < 0 || last_d_ < 0) return -1;
        const Levels& L = lv_[src_][var_];
        const float thr = static_cast<float>(L.lo + 0.5 * L.contrast);
        const int64_t lo = std::max<int64_t>(tstart_[src_], t_ - STAT_TICKS);
        const int64_t gmax = static_cast<int64_t>(END_S / TICK_S);
        int64_t start = -1, gap = 0, later = -1, run_end = -1;   // later: the start of the run after this one
        for (int64_t d = std::min(last_d_, t_ - 1); d >= lo; d--) {
            if (src_ != SRC_CARRIER && in_tune(d)) {
                // the run that began within a frame of the tune: the tune's own
                if (start >= 0 && start - d <= FRAME_TICKS) {
                    if (floor) *floor = run_end + 1;
                    start = later;
                } else if (floor) {
                    *floor = d + 1;
                }
                break;
            }
            float x = wdb_[src_][var_][static_cast<size_t>(d % WIN_TICKS)];
            if (src_ == SRC_FM && !fm_valid(d, var_)) x = GATED;
            if (x > GATED && x > thr) {
                if (start < 0 || gap > 0) later = start, run_end = d;
                start = d;
                gap = 0;
            } else if (start >= 0 && ++gap > gmax) {
                break;
            }
        }
        return start;
    }

    // --- the carrier: up / down, segments ------------------------------------
    void set_cfilter(double cut) {
        ccut_ = cut;
        ctaps_ = kp::fir_lowpass(NCT, static_cast<float>(cut), static_cast<float>(FS2));
        gc_ = 0;
        for (float t : ctaps_) gc_ += static_cast<double>(t) * t;
        ch_.assign(2 * NCT, kp::cf(0, 0));
        cp_ = 0;
        // the noise's slow envelope variance: about 1 / the independent samples per block
        vnoise_ = 1.0 / std::max(2.0, (FS2 / 1000.0) * std::min(1.0, 2.0 * cut / FS2));
    }
    double floor_p() const { return noise_in_ * glp_ * gc_ * nratio_; }
    void carrier_sample(kp::cf z) {
        ch_[cp_] = z;
        ch_[cp_ + NCT] = z;
        cp_ = (cp_ + 1) % NCT;
        const kp::cf* h = &ch_[cp_];
        float re = 0, im = 0;
        for (int k = 0; k < NCT; k++) {
            re += ctaps_[k] * h[k].real();
            im += ctaps_[k] * h[k].imag();
        }
        const kp::cf zc(re, im);
        const float p = std::norm(zc);
        acc_p_ += p;
        acc_f_ += zc * std::conj(cprev_);
        cprev_ = zc;
        acc_n_++;
        acc_e_ += p;
        if (++acc_en_ == TICK / EPT) {
            if (acc_ei_ < EPT) acc_eb_[acc_ei_++] = static_cast<float>(acc_e_ / acc_en_);
            acc_e_ = 0;
            acc_en_ = 0;
        }
    }
    void carrier_tick() {
        const int64_t k = t_;
        const size_t w = static_cast<size_t>(k % WIN_TICKS);
        pw_[w] = static_cast<float>(acc_n_ ? acc_p_ / acc_n_ : 0);
        fq_[w] = static_cast<float>(fc_ + std::arg(acc_f_) * FS2 / (2 * M_PI));
        fw_[w] = std::abs(acc_f_);
        for (int i = 0; i < EPT; i++) ev_[w * EPT + i] = i < acc_ei_ ? acc_eb_[i] : 0.0f;
        acc_p_ = 0;
        acc_f_ = kp::cf(0, 0);
        acc_n_ = acc_ei_ = 0;
        const double fl = floor_p();
        if (fl <= 0 || k < 4) return;
        double p5 = 0;
        for (int i = 0; i < 5; i++) p5 += pw_[static_cast<size_t>((k - i) % WIN_TICKS)];
        p5 /= 5;
        const int64_t j = k - 2;
        const bool hi = p5 > fl * std::pow(10.0, UP_DB / 10), lo = p5 < fl * std::pow(10.0, DOWN_DB / 10);
        int st = state_;
        int64_t from = j;
        if (st == UNKNOWN) {
            st = hi ? UP : DOWN;
        } else if (st == DOWN) {
            want_n_ = hi ? want_n_ + 1 : 0;
            if (want_n_ >= 3) {
                st = UP;
                from = j - want_n_ + 1;
                want_n_ = 0;
            }
        } else {
            want_n_ = lo ? want_n_ + 1 : 0;
            if (want_n_ >= 5) {
                st = DOWN;
                from = j - want_n_ + 1;
                want_n_ = 0;
                // down after the carrier's last tick (a strong carrier keeps the
                // 5-tick mean over DOWN_DB up to 6 ticks past its end: a burst's
                // last packet ran 5 ms past the carrier): the newest tick, back
                // over the mean's span, whose own power is over the noise by half
                // the burst's level in dB (a tick the carrier fills >= 1 / sqrt
                // of it; the noise's own ticks stay far under that)
                if (!segs_.empty() && segs_.back().open && segs_.back().settled) {
                    const double half = fl * std::pow(10.0, std::max(UP_DB, segs_.back().level_db / 2) / 10);
                    for (int64_t i = from; i >= std::max<int64_t>(0, from - 8); i--)
                        if (pw_[static_cast<size_t>(i % WIN_TICKS)] > half) {
                            from = std::min(from, i + 1);
                            break;
                        }
                }
            }
        }
        if (st != state_) {
            if (fdebug())
                std::fprintf(stderr, "CSTATE ch%d %d->%d t %.2f p5/fl %.2f dB noise_in %.3g nratio %.2f\n", serial_, state_, st, t_ * TICK_S,
                             db(p5 / fl), noise_in_, nratio_);
            const int old = state_;
            state_ = st;
            for (int64_t i = std::max(from, decided_ + 1 - 8); i <= j; i++) set_state(i, st);
            if (st == UP) seg_open(from, old == DOWN ? SEG_UP : SEG_START, old == DOWN);
            else if (old == UP) seg_close(from, SEG_DOWN);
        } else {
            set_state(j, st);
        }
        decided_ = j;
        if (state_ == DOWN && pw_[static_cast<size_t>(j % WIN_TICKS)] > 0) {
            // the noise as this channel measures it (the finder's is a model of it)
            const double r = pw_[static_cast<size_t>(j % WIN_TICKS)] / std::max(1e-30, noise_in_ * glp_ * gc_);
            // (only while the finder's noise is steady: see Receiver::finder)
            if (noise_steady_) nratio_ = std::clamp(nratio_ + 0.002 * (r - nratio_), 0.3, 3.0);
            vnoise_ += 0.01 * (env_var(j, 1) - vnoise_);
        }
        if (state_ == UP) seg_tick(j);
            // confirmed (no change can still be found before it) once its detector runs
        if (!segs_.empty() && segs_.back().open && segs_.back().settled && j - seg_a_ >= SETTLE + REF_N + NC)
            segs_.back().e_abs = std::max(segs_.back().e_abs, seg_abs(j - NC - PERSIST - 2));
    }
    void set_state(int64_t i, int st) {
        if (i < 0) return;
        const size_t w = static_cast<size_t>(i % WIN_TICKS);
        cst_[w] = static_cast<uint8_t>(st);
        const int prev = i > 0 ? uprun_[static_cast<size_t>((i - 1) % WIN_TICKS)] : 0;
        uprun_[w] = st == UP ? std::min(prev, 1 << 30) + 1 : 0;   // (saturating - review C3)
        if (st == UP) last_up_ = i;
    }
    bool up_edge(int64_t d) const {
        if (d < 1 || d > decided_) return false;
        return cst_[static_cast<size_t>(d % WIN_TICKS)] == UP && cst_[static_cast<size_t>((d - 1) % WIN_TICKS)] == DOWN;
    }
    // the FM observable counts at tick k (variant v): the carrier up over
    // everything its level spans, clear of the up / down edges' clicks
    // the carrier up over ticks [a, e) as far as decided (and up since)
    bool carrier_held(int64_t a, int64_t e) const {
        if (decided_ < 0 || state_ == UNKNOWN) return true;   // no carrier tracked: no gating
        const int64_t j = std::min(e - 1, decided_);
        if (j < a) return state_ == UP;
        return uprun_[static_cast<size_t>(j % WIN_TICKS)] >= j - a + 1 && (j == e - 1 || state_ == UP);
    }
    // Before the drop of a held carrier (up HELD_S - its drop ends the
    // transmission, no mark): EDGE_TICKS, as after carrier-up. The
    // discriminator turns to noise where the carrier goes, and the carrier's
    // detector calls it down some ticks later: a 3 WPM ID's tone level rose
    // 12 ticks before the detector's drop, a 6-tick mark read as a dot -
    // "H9DPZE" for H9DPZ, and that name, sighted once, kept the four right
    // readings after it from naming. A carrier keyed with the marks (each
    // burst shorter than HELD_S): a few ticks, its click
    // (Looked at only as far as the carrier is decided: a tick the drop is not
    // known for yet is not held back - live_tune's frames and the levels'
    // newest ticks waited 18 ticks more, a tune went unseen and its notes read
    // as an ID's first letters, "ITI I T A4XDO" for WQ4XDO)
    bool fm_valid(int64_t k, int v) const {
        const int64_t e = k + 6;
        if (e > decided_ || state_ == UNKNOWN) return state_ == UNKNOWN && decided_ < 0;
        const int span = VC[v] + VS[v] - 1;
        if (uprun_[static_cast<size_t>(e % WIN_TICKS)] < span + EDGE_TICKS + 6) return false;
        if (uprun_[static_cast<size_t>(k % WIN_TICKS)] >= static_cast<int>(HELD_S / TICK_S)) {
            const int64_t e2 = std::min(k + EDGE_TICKS, decided_);
            if (uprun_[static_cast<size_t>(e2 % WIN_TICKS)] < e2 - k) return false;   // it drops within EDGE_TICKS
        }
        return true;
    }
    double seg_abs(int64_t tick) const {
        // the carrier filter's and the channel filter's delays; a tick's middle
        return start_abs_ + (static_cast<double>(tick) + 0.5) * TICK * DEC - FIR_DELAY - (NCT - 1) / 2.0 * DEC;
    }
    // the slow envelope's variance over the n ticks up to j (normalised)
    double env_var(int64_t j, int n) const {
        double s = 0, q = 0;
        int m = 0;
        for (int64_t k = j - n + 1; k <= j; k++) {
            if (k < 0) continue;
            const size_t w = static_cast<size_t>(k % WIN_TICKS);
            for (int i = 0; i < EPT; i++) {
                const double e = ev_[w * EPT + i];
                s += e;
                q += e * e;
                m++;
            }
        }
        if (m < 2 || s <= 0) return 0;
        const double mu = s / m;
        return std::max(0.0, q / m - mu * mu) / (mu * mu);
    }
    // ... less what one carrier and the noise give at that level
    double env_excess(int64_t j, int n) const {
        double s = 0;
        int m = 0;
        for (int64_t k = j - n + 1; k <= j; k++)
            if (k >= 0) s += pw_[static_cast<size_t>(k % WIN_TICKS)], m++;
        if (!m) return 0;
        const double P = s / m, N = floor_p(), S = std::max(0.0, P - N);
        const double v1 = vnoise_ * (N * N + 2 * S * N) / ((S + N) * (S + N) + 1e-30);
        return env_var(j, n) - v1;
    }
    void seg_open(int64_t a, int cause, bool up_seen) {
        if (fdebug()) {
            if (!segs_.empty()) {
                const Segment& p = segs_.back();
                std::fprintf(stderr, "SEG ch%d #%lld end cause %d: %.2f..%.2f lvl %.1f f %.1f ctcss %.1f bw %.0f\n", serial_,
                             static_cast<long long>(p.id), cause, p.a_abs / FS, p.e_abs / FS, p.level_db, p.freq_hz, p.ctcss_hz, p.bw_hz);
            }
            std::fprintf(stderr, "SEG ch%d open %.2f cause %d (t %.2f)\n", serial_, seg_abs(a) / FS, cause, t_ * TICK_S);
        }
        Segment s;
        s.id = seg_next_++;
        if (cause == SEG_UP || cause == SEG_START) s.burst = burst_next_++;
        else s.burst = segs_.empty() ? burst_next_++ : segs_.back().burst;
        s.a_abs = s.e_abs = seg_abs(a);
        s.open = true;
        s.up_seen = up_seen;
        s.cause = cause;
        s.freq_hz = fc_;
        segs_.push_back(s);
        while (segs_.size() > 12) segs_.erase(segs_.begin());
        seg_a_ = a;
        if (cause == SEG_UP || cause == SEG_START) sf2_ = sv2_ = 0;
        ref_n_ = 0;
        ref_s_ = ref_fw_ = ref_ff_ = ref_e_ = ref_e2_ = 0;
        exc_run_ = 0;
        std::fill(seg_spec_.begin(), seg_spec_.end(), 0.0);
        std::fill(seg_dspec_.begin(), seg_dspec_.end(), 0.0);
        std::fill(dshort_.begin(), dshort_.end(), 0.0);   // (it kept the last burst's sub-tone through the carrier's absence)
        tone_diff_n_ = 0;
        seg_frames_ = 0;
    }
    void seg_close(int64_t e, int cause) {
        if (segs_.empty() || !segs_.back().open) return;
        Segment& s = segs_.back();
        s.open = false;
        s.end_cause = cause;
        s.e_abs = std::max(s.a_abs, seg_abs(e));
    }
    // a tick of the open segment: its reference, then changes against it
    void seg_tick(int64_t j) {
        if (segs_.empty() || !segs_.back().open) return;
        Segment& sg = segs_.back();
        const int64_t age = j - seg_a_;
        const double N = floor_p();
        if (age < SETTLE) return;
        if (ref_n_ < REF_N) {
            const size_t w = static_cast<size_t>(j % WIN_TICKS);
            ref_s_ += std::max(0.0, static_cast<double>(pw_[w]) - N);
            ref_fw_ += fw_[w];
            ref_ff_ += fw_[w] * static_cast<double>(fq_[w]);
            ref_n_++;
            if (ref_n_ == REF_N) {
                ref_l_ = db(ref_s_ / REF_N);
                ref_f_ = ref_fw_ > 0 ? ref_ff_ / ref_fw_ : fc_;
                ref_v_ = env_excess(j, REF_N);
                sg.settled = true;
                sg.settled_abs = seg_abs(j);
                sg.level_db = ref_l_ - db(N);
                sg.freq_hz = ref_f_;
            }
            return;
        }
        if (age < SETTLE + REF_N + NC) return;
        double s = 0, fw = 0, ff = 0;
        for (int64_t k = j - NC + 1; k <= j; k++) {
            const size_t w = static_cast<size_t>(k % WIN_TICKS);
            s += std::max(0.0, static_cast<double>(pw_[w]) - N);
            fw += fw_[w];
            ff += fw_[w] * static_cast<double>(fq_[w]);
        }
        const double l = db(s / NC), f = fw > 0 ? ff / fw : ref_f_, v = env_excess(j, NC);
        // a change: over the step, and over what the signal's own modulation
        // moves the measures (a fox's square-wave tones shift its mean
        // frequency by some Hz per note). The level starts no segment (a level
        // step's segments changed no name and no wrong / mixed packet in any test)
        int cause = 0;
        if (std::fabs(f - ref_f_) > std::max(FREQ_STEP_HZ, CHANGE_SIGMAS * std::sqrt(sf2_))) cause = SEG_FREQ;
        else if (v - ref_v_ > std::max(MIX_STEP, CHANGE_SIGMAS * std::sqrt(sv2_))) cause = SEG_MIX;
        if (!cause) {
            exc_run_ = 0;
            sf2_ += SIGMA_RATE * ((f - ref_f_) * (f - ref_f_) - sf2_);
            sv2_ += SIGMA_RATE * ((v - ref_v_) * (v - ref_v_) - sv2_);
            // slow drift (a crystal warming) followed
            ref_l_ += (l - ref_l_) / 500;
            ref_f_ += (f - ref_f_) / 500;
            ref_v_ += (v - ref_v_) / 500;
            sg.level_db = ref_l_ - db(N);
            sg.freq_hz = ref_f_;
            return;
        }
        if (exc_run_++ == 0) {
            exc_start_ = j;
            exc_cause_ = cause;
        }
        if (exc_run_ < PERSIST) return;
        // another transmitter (or this one changed): the segment ends where the
        // window first saw it - attribution never crosses it
        seg_close(std::max(seg_a_, exc_start_ - NC), exc_cause_);
        seg_open(j, exc_cause_, false);
    }
    // a sub-tone in a discriminator spectrum: a line 60 - 260 Hz (Hz, 0 = none)
    static double subtone_in(const std::vector<double>& d) {
        int bk = 0;
        double bv = 0;
        std::vector<double> t(d.begin() + 4, d.begin() + 40);
        std::nth_element(t.begin(), t.begin() + static_cast<std::ptrdiff_t>(t.size() / 2), t.end());
        const double med = t[t.size() / 2] + 1e-30;
        for (int k = 4; k <= 17; k++) {
            const double v = d[static_cast<size_t>(k)];
            if (v > bv && v >= d[static_cast<size_t>(k - 1)] && v >= d[static_cast<size_t>(k + 1)]) {
                bv = v;
                bk = k;
            }
        }
        if (bk <= 0 || bv <= 10 * med) return 0;
        return (bk + parabolic(db(d[static_cast<size_t>(bk - 1)]), db(bv), db(d[static_cast<size_t>(bk + 1)]))) * SBIN_HZ;
    }
    // a spectrum frame of the open segment: its sub-tone and occupied width
    void seg_frame(const std::vector<float>& P) {
        if (segs_.empty() || !segs_.back().open || state_ != UP) return;
        Segment& sg = segs_.back();
        seg_frames_++;
        const double nb = noise_in_ * glp_ * nratio_ * NS * 0.375;   // the noise per bin of the channel's spectrum
        for (int i = 0; i < NS; i++) seg_spec_[static_cast<size_t>(i)] += std::max(0.0, static_cast<double>(P[static_cast<size_t>(i)]) - nb);
        for (int i = 0; i < 40; i++) {
            const double re = sout_[i][0], im = sout_[i][1];
            seg_dspec_[static_cast<size_t>(i)] += re * re + im * im;
            dshort_[static_cast<size_t>(i)] += SUBTONE_SHORT_A * (re * re + im * im - dshort_[static_cast<size_t>(i)]);
        }
        if (seg_frames_ < 3) return;
        // the sub-tone: a line 60 - 260 Hz in the discriminator
        sg.ctcss_hz = subtone_in(seg_dspec_);
        // the sub-tone appearing, vanishing or changing against the segment's
        // (measured): another transmitter on the carrier - or this one changed
        // - the segment ends where the short window began to differ
        // (a voice's pitch in 60 - 260 Hz is no sub-tone: an appearing one must
        // stay at one pitch, and a changing one must leave the old pitch empty)
        {
            const double st = subtone_in(dshort_);
            const double n = seg_frames_;
            // the power at a pitch (3 bins) in the short window over the segment's mean there
            auto rel = [&](double hz) {
                const int k = static_cast<int>(std::lround(hz / SBIN_HZ));
                double s = 0, l = 0;
                for (int j = std::max(1, k - 1); j <= std::min(38, k + 1); j++) {
                    s += dshort_[static_cast<size_t>(j)];
                    l += seg_dspec_[static_cast<size_t>(j)] / n;
                }
                return s / (l + 1e-30);
            };
            const double A = sg.ctcss_hz;
            bool differs = false;
            int need = SUBTONE_CHANGE_FRAMES;
            if (A > 0) {
                // vanishing or changing: the segment's pitch gone
                differs = rel(A) < SUBTONE_GONE && (st <= 0 || std::fabs(st - A) > SUBTONE_SAME_HZ);
            } else if (st > 0 && rel(st) > 1 / SUBTONE_GONE) {
                // appearing: at one pitch all along
                differs = tone_diff_n_ == 0 || std::fabs(st - tone_diff_hz_) <= SUBTONE_SAME_HZ;
                need = SUBTONE_APPEAR_FRAMES;
            }
            const int64_t ft = (n2_ - NS) / TICK;   // the frame's first tick
            if (!differs) {
                tone_diff_n_ = 0;
            } else if (tone_diff_n_++ == 0) {
                // the short window's lag: an old pitch's power falls under
                // SUBTONE_GONE after ln(GONE) / ln(1 - a) frames (8); a new
                // one is over the segment's mean in one
                const double back = A > 0 ? std::ceil(std::log(SUBTONE_GONE) / std::log(1 - SUBTONE_SHORT_A)) : 1;
                tone_diff_t_ = ft - static_cast<int64_t>(back) * (NS / TICK);
                tone_diff_hz_ = st;
            }
            if (tone_diff_n_ >= need && tone_diff_t_ > seg_a_) {
                tone_diff_n_ = 0;
                seg_close(tone_diff_t_, SEG_TONE);
                seg_open(tone_diff_t_, SEG_TONE, false);
                return;
            }
        }
        // the occupied width: 99 % of the power on each side of the carrier, the
        // narrower side (a neighbour makes the other one wide)
        {
            const int k0 = static_cast<int>(std::lround((sg.freq_hz - fc_) / SBIN_HZ));
            const int KM = static_cast<int>(7000 / SBIN_HZ);
            auto at = [&](int k) { return seg_spec_[static_cast<size_t>(((k % NS) + NS) % NS)]; };
            double lt = 0, rt = 0;
            for (int k = 1; k <= KM; k++) lt += at(k0 - k), rt += at(k0 + k);
            auto half = [&](int sign, double tot) {
                double c = 0;
                for (int k = 1; k <= KM; k++) {
                    c += at(k0 + sign * k);
                    if (c >= 0.99 * tot) return k;
                }
                return KM;
            };
            if (lt > 0 && rt > 0) sg.bw_hz = std::clamp(2.0 * (std::min(half(-1, lt), half(1, rt)) + 1) * SBIN_HZ, 1000.0, 14000.0);
        }
    }

    // the channel's own spectrum (carrier AFC, the AM tone: a line of the same
    // height on both sides) and the discriminator's (the FM tone)
    void spectrum() {
        for (int i = 0; i < NS; i++) {
            sbuf_[i][0] = sraw_[i].real() * swin_[i];
            sbuf_[i][1] = sraw_[i].imag() * swin_[i];
        }
        sraw_.clear();
        kfft_execute(splan_);
        const float a = nspec_ < 4 ? 1.0f / (nspec_ + 1) : 0.08f;
        std::vector<float> pf(NS);
        for (int i = 0; i < NS; i++) {
            const float p = sout_[i][0] * sout_[i][0] + sout_[i][1] * sout_[i][1];
            pf[static_cast<size_t>(i)] = p;
            savg_[i] += a * (p - savg_[i]);
        }
        for (int i = 0; i < NS; i++) {
            sbuf_[i][0] = fraw_[i] * swin_[i];
            sbuf_[i][1] = 0;
        }
        fraw_.clear();
        kfft_execute(splan_);
        DFrame& fr = dfr_[dfp_];
        dfp_ = (dfp_ + 1) % dfr_.size();
        fr.t0 = (n2_ - NS) / TICK;
        for (int i = 0; i < NS; i++) {
            const float p = sout_[i][0] * sout_[i][0] + sout_[i][1] * sout_[i][1];
            favg_[i] += a * (p - favg_[i]);
            if (i < NDB) fr.p[i] = p;
        }
        for (int k = 1 - NDB; k < NDB; k++) fr.r[k + NDB] = pf[static_cast<size_t>((k + NS) % NS)];
        // the frame before (its ticks' levels are in by now)
        live_tune(dfr_[(dfp_ + dfr_.size() - 2) % dfr_.size()]);
        run_frame(dfr_[(dfp_ + dfr_.size() - 2) % dfr_.size()], run_noise());
        seg_frame(pf);
        nspec_++;
        if (nspec_ < 6) return;
        auto P = [&](int k) { return savg_[static_cast<size_t>((k % NS + NS) % NS)]; };
        const int KP = static_cast<int>(6000 / SBIN_HZ);
        std::vector<float> tmp;
        tmp.reserve(2 * KP + 1);
        for (int k = -KP; k <= KP; k++) tmp.push_back(P(k));
        const float noise = median_f(tmp) + 1e-30f;
        // carrier AFC: the strongest line within +-AFC_BINS - never a comb's
        // line (FM with a sub-tone: its sidebands are stronger than its
        // carrier, 67 - 254 Hz out; the finder steers it to the comb's centre)
        int kc = 0;
        for (int k = -AFC_BINS; k <= AFC_BINS; k++)
            if (P(k) > P(kc)) kc = k;
        if (t_ >= comb_until_ && P(kc) >= noise * 10) {
            const double d = parabolic(db(P(kc - 1)), db(P(kc)), db(P(kc + 1)));
            const double df = (kc + d) * SBIN_HZ;
            if (std::fabs(df) > 2) set_freq(fc_ + 0.25 * df);
        }
        const int k0 = static_cast<int>(std::ceil(TONE_LO_HZ / SBIN_HZ));
        const int k1 = static_cast<int>(tone_max_ / SBIN_HZ);
        // AM tone candidates: sideband pairs of the same height - not on an FM
        // carrier with a sub-tone: there every pair is the sub-tone's comb or
        // its products with the tone (624 Hz on 94.85 Hz: the comb's 5th pair
        // at 474 Hz dips while the ID's tone is on and took the tone from the
        // ID's 788 Hz; the pair at 788 + 5 x 94.85 Hz keyed the ID too); its
        // tone is the discriminator's line (P3: keyed on the discriminator's
        // tone, never on one RF line's level)
        if (!subtone_centred(true)) {
            auto side = [&](int k) { return std::max({P(k - 1), P(k), P(k + 1)}); };
            int bk = 0;
            float bv = 0;
            for (int k = k0; k <= k1; k++) {
                const float v = std::min(side(k), side(-k));
                const float w = std::max(side(k), side(-k));
                if (w > 2 * v) continue;                           // AM sidebands: the same power (+-3 dB)
                if (v < noise * 3.2f) continue;
                if (P(k) < P(k - 1) || P(k) < P(k + 1)) continue;   // the upper side's peak
                float around = 0;
                for (int j = 6; j <= 10; j++) around += P(k + j) + P(k - j);
                around /= 10;
                if (P(k) < 4 * around) continue;
                if (v > bv) {
                    bv = v;
                    bk = k;
                }
            }
            if (bk > 0) {
                const double d = parabolic(db(P(bk - 1) + P(-bk + 1)), db(P(bk) + P(-bk)), db(P(bk + 1) + P(-bk - 1)));
                tone_line((bk + d) * SBIN_HZ, bv / noise);
            }
        }
        // FM tone candidates: lines in the discriminator's spectrum
        {
            auto F = [&](int k) { return favg_[static_cast<size_t>(k)]; };
            const int kf1 = static_cast<int>(6000 / SBIN_HZ);
            std::vector<float> t2;
            for (int k = k0; k <= kf1; k++) t2.push_back(F(k));
            const float fn = median_f(t2) + 1e-30f;
            // the two strongest lines
            int b1 = 0, b2 = 0;
            for (int k = k0; k <= k1; k++) {
                const float v = F(k);
                if (v < fn * 10 || v < F(k - 1) || v < F(k + 1)) continue;
                float around = 0;
                for (int j = 6; j <= 10; j++) around += F(k + j) + F(k - j);
                around /= 10;
                if (v < 4 * around) continue;
                if (!b1 || v > F(b1)) {
                    b2 = b1;
                    b1 = k;
                } else if (!b2 || v > F(b2)) {
                    b2 = k;
                }
            }
            for (int bk : {b1, b2}) {
                if (!bk) continue;
                // FM's sidebands at +-f are equal (any index, any number of
                // tones); a line on one side only is another carrier beating
                // with this one in the discriminator - not a tone
                auto side = [&](int k) { return std::max({P(k - 1), P(k), P(k + 1)}); };
                const float up = side(bk), lo = side(-bk);
                if (std::max(up, lo) > 10 * noise && std::max(up, lo) > SIDE_ASYM * std::min(up, lo)) continue;
                const double d = parabolic(db(F(bk - 1)), db(F(bk)), db(F(bk + 1)));
                tone_line((bk + d) * SBIN_HZ, F(bk) / fn);
            }
        }
    }
};

// =============================================================================
// Receiver
// =============================================================================
Receiver::Receiver() {
    fin_ = kfft_alloc_complex(NF);
    fout_ = kfft_alloc_complex(NF);
    plan_ = kfft_plan_dft_1d(NF, fin_, fout_, KFFT_FORWARD);
    win_.resize(NF);
    for (int i = 0; i < NF; i++) win_[i] = 0.5f - 0.5f * std::cos(2 * kp::PI * i / NF);
    reset();
}

Receiver::~Receiver() {
    chans_.clear();
    kfft_destroy_plan(plan_);
    kfft_free(fin_);
    kfft_free(fout_);
}

void Receiver::reset() {
    chans_.clear();
    cands_.clear();
    quiet_.clear();
    comb_mem_.clear();
    noise_hist_.clear();
    n_in_ = 0;
    passband_hz_ = 0;
    pavg_.assign(NF, 0.0f);
    ring_.assign(NF, kp::cf(0, 0));
    ring_pos_ = 0;
    since_hop_ = 0;
    spectra_ = 0;
    backlog_.assign(static_cast<size_t>(BACKLOG_S * FS), kp::cf(0, 0));
    backlog_pos_ = 0;
}

std::vector<ChanInfo> Receiver::channels() const {
    std::vector<ChanInfo> v;
    for (const auto& c : chans_) {
        ChanInfo i;
        i.chan = c->serial();
        i.freq_hz = c->freq();
        i.tone_hz = c->am_tone();
        i.fm_tone_hz = c->fm_tone();
        i.src = c->src();
        for (int s = 0; s < NSRC; s++) i.lv[s] = c->levels(s);
        i.smooth_ticks = c->smoothing_ticks();
        const double u = c->shown_unit_ticks();
        i.wpm = u > 0 ? 1.2 / (u * TICK_S) : 0;
        i.keying = c->in_tx();
        i.last_key_abs = c->last_key_abs;
        i.carrier_up = c->carrier_up();
        i.segs = c->segments();
        v.push_back(i);
    }
    return v;
}

const std::vector<Segment>* Receiver::segments(int chan) const {
    for (const auto& c : chans_)
        if (c->serial() == chan) return &c->segments();
    return nullptr;
}

void Receiver::process(const kp::cf* x, size_t n, std::vector<ChanReport>* out) {
    size_t i = 0;
    while (i < n) {
        const size_t take = std::min(n - i, static_cast<size_t>(HOPF - since_hop_));
        for (auto& c : chans_) {
            c->pick = pick_;
            c->set_user(tone_hz_, gate_db_, passband_hz_);
            c->process(x + i, take);
        }
        for (size_t k = 0; k < take; k++) {
            ring_[ring_pos_] = x[i + k];
            ring_pos_ = (ring_pos_ + 1) % NF;
            backlog_[backlog_pos_] = x[i + k];
            backlog_pos_ = (backlog_pos_ + 1) % backlog_.size();
        }
        i += take;
        n_in_ += static_cast<int64_t>(take);
        since_hop_ += static_cast<int64_t>(take);
        if (since_hop_ >= HOPF) {
            since_hop_ = 0;
            if (n_in_ >= NF) finder();
        }
    }
    for (auto& c : chans_) {
        MorseEvents& e = c->ev;
        if (!e.tx_start && !e.tx_end && e.marks.empty() && e.words.empty() && e.chars.empty()) continue;
        ChanReport r;
        r.chan = c->serial();
        r.freq_hz = c->freq();
        r.tick_origin = c->tick_origin();
        // marks' levels while the ticks are still in the channel's window
        for (auto& m : e.marks) {
            m.level_db = c->mark_level(m.a, m.e);
            m.src = c->src();
        }
        for (auto& w : e.words) {
            w.dprime = c->src() >= 0 ? c->levels(c->src()).dprime : 0;
            c->tune_cut(w);
            c->note_word(w);
            w.contrast = c->src() >= 0 ? c->levels(c->src()).contrast : 0;
            // the second look's reading: the word as it reads from its own start
            if (w.sl == 2) {
                w.text = w.sl_text;
                w.code = w.sl_code;
                w.a = w.sl_a;
                w.unknown = 0;
                w.relook = true;
            }
            if (w.cut && w.sl > 0 && w.sl_start && w.sl_end && std::getenv("MORSE_SLCUT")) w.cut = false;
        }
        r.ev = std::move(e);
        e = MorseEvents();
        c->reported();
        out->push_back(std::move(r));
    }
}

void Receiver::finder() {
    for (int k = 0; k < NF; k++) {
        const kp::cf v = ring_[(ring_pos_ + k) % NF] * win_[k];
        fin_[k][0] = v.real();
        fin_[k][1] = v.imag();
    }
    kfft_execute(plan_);
    const float a = spectra_ < 6 ? 1.0f / (spectra_ + 1) : 0.15f;
    for (int k = 0; k < NF; k++) {
        const float p = fout_[k][0] * fout_[k][0] + fout_[k][1] * fout_[k][1];
        pavg_[k] += a * (p - pavg_[k]);
    }
    spectra_++;
    if (spectra_ < 4) return;
    auto P = [&](int k) { return pavg_[static_cast<size_t>((k % NF + NF) % NF)]; };
    const int KS = static_cast<int>(SEARCH_HZ / BIN_HZ);
    constexpr int BLK = 64;
    const int nb = (2 * KS) / BLK;
    std::vector<float> bmed(nb), blow(nb), tmp(BLK);
    for (int b = 0; b < nb; b++) {
        for (int j = 0; j < BLK; j++) tmp[j] = P(-KS + b * BLK + j);
        bmed[b] = median_f(tmp);
        blow[b] = quantile_f(tmp, BLOCK_LOW_Q);   // the gaps between a strong signal's lines: the noise there
    }
    {
        std::vector<float> t2 = bmed;
        noise_db_ = db(median_f(t2));
    }
    // the passband this input really has (the VFO may be narrower than the
    // plugin's 32 kHz: its edges are filtered, beyond them only the
    // resampler's images of a strong carrier): out from the centre while a
    // block's noise is within 10 dB of the centre's (a VFO is >= 1 kHz wide)
    {
        // (the blocks' low quantile: a strong FM signal on the centre fills
        // its blocks' medians, and the noise 10 dB under it ended the passband)
        const int c0 = nb / 2 - 1, c1 = nb / 2;
        const float ref = std::min(blow[c0], blow[c1]) * 0.1f;
        int lo = c0, hi = c1;
        while (lo > 0 && blow[lo - 1] >= ref) lo--;
        while (hi < nb - 1 && blow[hi + 1] >= ref) hi++;
        double pb = std::min((c0 - lo + 1), (hi - c1 + 1)) * BLK * BIN_HZ;
        // no noise to measure (a noise-free test file): the whole input
        float top_b = 0;
        for (int k = -KS; k <= KS; k++) top_b = std::max(top_b, P(k));
        if (std::min(bmed[c0], bmed[c1]) < top_b * 1e-6f) pb = SEARCH_HZ;
        passband_hz_ = passband_hz_ > 0 ? 0.8 * passband_hz_ + 0.2 * pb : pb;
        // the noise per input sample: a low quantile of the passband's blocks
        // (those a strong signal fills are above it; a Hann window's power
        // gain 0.375 per point) - the channels' carrier detectors' floor
        std::vector<float> in(bmed.begin() + lo, bmed.begin() + hi + 1);
        noise_in_ = quantile_f(in, NOISE_BLOCK_Q) / (0.375 * NF);
        // steady: within NOISE_STEADY_DB over the last second. The channels
        // learn their own noise ratio against it only then: this estimate
        // lags their live measure by the average's seconds, and a strong
        // carrier coming up raises it (its FM sidebands fill the passband's
        // blocks, 8 - 9 dB at 80 dBHz) - a channel that learnt its ratio
        // there (0.66 - 0.71) sat ~1.8 dB under the real noise once the
        // carrier was gone and went UP in the pauses (K1ABC read Q1ABC; a
        // noise-source burst taught 0.74 the same way)
        noise_hist_.push_back(noise_in_);
        while (noise_hist_.size() > NOISE_STEADY_N) noise_hist_.pop_front();
        const auto [nmin, nmax] = std::minmax_element(noise_hist_.begin(), noise_hist_.end());
        const bool steady = noise_hist_.size() == NOISE_STEADY_N && db(*nmax) - db(*nmin) <= NOISE_STEADY_DB;
        for (auto& c : chans_) c->set_noise(noise_in_, steady);
    }
    struct Line { double f; float p; };
    std::vector<Line> lines;
    // a receiver's own dynamic range: nothing 80 dB under the strongest bin
    // counts (a noise-free test file otherwise grows lines from rounding)
    float top = 0;
    for (int k = -KS; k <= KS; k++) top = std::max(top, P(k));
    const float floor_p = top * 1e-8f;
    for (int k = -KS + 16; k <= KS - 16; k++) {
        const float p = P(k);
        const int b = std::clamp((k + KS) / BLK, 0, nb - 1);
        float nz = 0;
        for (int j = std::max(0, b - 2); j <= std::min(nb - 1, b + 2); j++) nz = std::max(nz, bmed[j]);
        if (p < std::max(nz, floor_p) * std::pow(10.0f, static_cast<float>(FIND_DB / 10))) continue;
        bool peak = true;
        for (int j = 1; j <= 3 && peak; j++) peak = p >= P(k - j) && p >= P(k + j);
        if (!peak) continue;
        // narrow: over its neighbourhood 60 - 125 Hz away - the quieter half of
        // it (a sub-tone's comb has lines 67 - 254 Hz apart; keying clicks and
        // a voice are broad on both sides)
        float nbh[18];
        for (int j = 8; j <= 16; j++) nbh[j - 8] = P(k - j), nbh[j + 1] = P(k + j);
        std::sort(nbh, nbh + 18);
        float around = 0;
        for (int j = 0; j < 9; j++) around += nbh[j];
        around /= 9;
        if (p < around * std::pow(10.0f, static_cast<float>(NARROW_DB / 10))) continue;
        const double d = parabolic(db(P(k - 1)), db(p), db(P(k + 1)));
        lines.push_back({(k + d) * BIN_HZ, p});
    }
    std::sort(lines.begin(), lines.end(), [](const Line& x, const Line& y) { return x.p > y.p; });
    // FM with a sub-tone (CTCSS 67 - 254 Hz): a comb of lines at whole
    // multiples of the sub-tone around its carrier, symmetric in power, the
    // first pair often stronger than the carrier (which may vanish). A line of
    // such a comb chosen as a carrier stands for the comb's centre (a channel
    // sat on a first sideband, 162 Hz off; with a +-200 Hz passband the true
    // carrier was vetoed by it). The lines themselves stay: the sideband pairs
    // of a keyed tone (each with its own small comb) are matched line by line
    struct Comb { double c, sp; float p; std::vector<double> mem; };
    std::vector<Comb> combs;
    {
        std::vector<char> used(lines.size(), 0);
        const double tol = 1.6 * BIN_HZ;
        // the chain of lines at f_i + k sp, walked out from line i on both
        // sides while no more than COMB_MISS positions in a row are empty
        // (Bessel zeros: at index 6.6 J1 and J3 are near zero), the spacing
        // refitted as it grows (15 lines out a 0.5 Hz error is a bin). It was
        // the lines within 8 spacings of the STRONGEST line: at index 6.6 (624
        // Hz on 94.85 Hz, a PicCon fox's radio) the strongest lines are the
        // 5th pair, so the chain held one side and its "centre" was a line 3
        // spacings off - a channel on it, then on every other piece
        // the lines by frequency (a chain's next position looked up, not searched)
        std::vector<size_t> byf(lines.size());
        for (size_t m = 0; m < lines.size(); m++) byf[m] = m;
        std::sort(byf.begin(), byf.end(), [&](size_t x, size_t y) { return lines[x].f < lines[y].f; });
        std::vector<double> fsort(lines.size());
        for (size_t m = 0; m < lines.size(); m++) fsort[m] = lines[byf[m]].f;
        // (a line already in the chain is not taken again)
        auto nearest = [&](double want, const std::vector<size_t>& mem) {
            size_t hit = lines.size();
            for (size_t q = static_cast<size_t>(std::lower_bound(fsort.begin(), fsort.end(), want - tol) - fsort.begin());
                 q < fsort.size() && fsort[q] <= want + tol; q++)
                if (!used[byf[q]] && (hit == lines.size() || std::fabs(fsort[q] - want) < std::fabs(lines[hit].f - want)) &&
                    std::find(mem.begin(), mem.end(), byf[q]) == mem.end())
                    hit = byf[q];
            return hit;
        };
        // Bounded (review C1): the refitted spacing stays within COMB_MIN_HZ -
        // COMB_MAX_HZ, each line is taken once, and a side walks at most
        // COMB_STEPS positions - an unclamped refit could shrink the spacing
        // towards 0 Hz, take one line again and again and never leave the span
        constexpr long COMB_STEPS = static_cast<long>(COMB_SPAN_HZ / COMB_MIN_HZ) + 1;
        auto chain = [&](size_t i, double sp0, std::vector<size_t>& mem, std::vector<long>& ks) {
            mem.assign(1, i);
            ks.assign(1, 0);
            double a = lines[i].f, sp = sp0;
            double sk = 0, sf = lines[i].f, skk = 0, skf = 0;
            for (int dir : {1, -1}) {
                int miss = 0;
                for (long k = dir; miss <= COMB_MISS && std::labs(k) <= COMB_STEPS && std::fabs(static_cast<double>(k) * sp) <= COMB_SPAN_HZ;
                     k += dir) {
                    const size_t hit = nearest(a + static_cast<double>(k) * sp, mem);
                    if (hit == lines.size()) {
                        miss++;
                        continue;
                    }
                    miss = 0;
                    mem.push_back(hit);
                    ks.push_back(k);
                    // least squares f = a + k sp over the members
                    const double kx = static_cast<double>(k), fx = lines[hit].f, n = static_cast<double>(mem.size());
                    sk += kx, sf += fx, skk += kx * kx, skf += kx * fx;
                    const double den = n * skk - sk * sk;
                    if (den > 0) {
                        const double sp2 = (n * skf - sk * sf) / den;
                        // (a fit outside the sub-tones' range: the spacing and start kept)
                        if (std::isfinite(sp2) && sp2 >= COMB_MIN_HZ && sp2 <= COMB_MAX_HZ) {
                            sp = sp2;
                            a = (sf - sp * sk) / n;
                        }
                    }
                }
            }
            return std::make_pair(a, sp);
        };
        for (size_t i = 0; i < lines.size(); i++) {
            if (used[i]) continue;
            std::vector<size_t> best;
            double best_s = 0, best_c = 0;
            for (size_t j = 0; j < lines.size(); j++) {
                if (j == i || used[j]) continue;
                const double sp0 = std::fabs(lines[j].f - lines[i].f);
                if (sp0 < COMB_MIN_HZ || sp0 > COMB_MAX_HZ) continue;
                std::vector<size_t> mem;
                std::vector<long> ks;
                const auto [a0, sp] = chain(i, sp0, mem, ks);
                if (mem.size() < 3 || mem.size() <= best.size()) continue;
                // its centre: on the chain, where its two sides mirror each
                // other best (the sum of the smaller power of each mirrored
                // pair; a tie to the power-weighted mean) - an FM comb's lines
                // are J_k^2 = J_-k^2 around the carrier, whose own line may be
                // missing (J0 ~ 0)
                long kmin = 0, kmax = 0;
                double sw = 0, swk = 0;
                for (size_t x = 0; x < mem.size(); x++) {
                    kmin = std::min(kmin, ks[x]);
                    kmax = std::max(kmax, ks[x]);
                    sw += lines[mem[x]].p, swk += lines[mem[x]].p * static_cast<double>(ks[x]);
                }
                std::vector<float> pk(static_cast<size_t>(kmax - kmin + 1), 0.0f);
                for (size_t x = 0; x < mem.size(); x++) pk[static_cast<size_t>(ks[x] - kmin)] = lines[mem[x]].p;
                const double kw = swk / sw;
                long kc = std::lround(kw);
                double best_m = -1;
                for (long c2 = kmin; c2 <= kmax; c2++) {
                    double m = 0;
                    for (long d = 1; c2 - d >= kmin && c2 + d <= kmax; d++)
                        m += std::min(pk[static_cast<size_t>(c2 - d - kmin)], pk[static_cast<size_t>(c2 + d - kmin)]);
                    if (m > best_m * 1.0001 || (m >= best_m * 0.9999 && std::fabs(c2 - kw) < std::fabs(kc - kw))) {
                        best_m = m;
                        kc = c2;
                    }
                }
                // symmetric: a pair around the centre of about equal power, the two sides' powers alike
                double lo = 0, hi = 0;
                bool pair = false;
                for (size_t x = 0; x < mem.size(); x++) {
                    const long kx = ks[x] - kc;
                    if (kx < 0) lo += lines[mem[x]].p;
                    if (kx > 0) hi += lines[mem[x]].p;
                    for (size_t y = 0; y < mem.size(); y++)
                        if (kx > 0 && ks[y] - kc == -kx && lines[mem[x]].p <= 2.8f * lines[mem[y]].p &&
                            lines[mem[y]].p <= 2.8f * lines[mem[x]].p)
                            pair = true;
                }
                if (!pair || lo > 2.5 * hi || hi > 2.5 * lo) continue;
                best = mem;
                best_s = sp;
                best_c = a0 + kc * sp;
            }
            if (best.empty()) continue;
            Comb cb{best_c, best_s, 0, {}};
            for (size_t m : best) {
                cb.p += lines[m].p;
                cb.mem.push_back(lines[m].f);
                used[m] = 1;
            }
            combs.push_back(cb);
        }
        // a comb's lines fading after carrier-down (the average falls ~11 dB
        // a second: a strong comb's last lines outlive the rest by seconds):
        // a line where a comb's line was, no stronger (2x: the average jitters), is still that comb's -
        // alone it made a channel on a sideband 4 s after carrier-down
        {
            const int64_t now_i = n_in_;
            const int64_t keep = static_cast<int64_t>(COMB_MEMORY_S * FS);
            comb_mem_.erase(std::remove_if(comb_mem_.begin(), comb_mem_.end(), [&](const CombLine& m) { return now_i - m.t > keep; }),
                            comb_mem_.end());
            std::vector<Comb> held;
            for (size_t i = 0; i < lines.size(); i++) {
                if (used[i]) continue;
                for (const CombLine& m : comb_mem_) {
                    if (std::fabs(lines[i].f - m.f) > tol || lines[i].p > 2 * m.p) continue;
                    Comb* h = nullptr;
                    for (auto& x : held)
                        if (std::fabs(x.c - m.c) < 1) h = &x;
                    if (!h) {
                        held.push_back({m.c, m.sp, 0, {}});
                        h = &held.back();
                    }
                    h->p += lines[i].p;
                    h->mem.push_back(lines[i].f);
                    used[i] = 1;
                    break;
                }
            }
            for (const Comb& cb : combs)
                for (double f : cb.mem) {
                    float p = 0;
                    for (const Line& l : lines)
                        if (l.f == f) p = l.p;
                    bool found = false;
                    for (CombLine& m : comb_mem_)
                        if (std::fabs(m.f - f) <= tol) {
                            m = {f, p, cb.c, cb.sp, now_i};
                            found = true;
                            break;
                        }
                    if (!found) comb_mem_.push_back({f, p, cb.c, cb.sp, now_i});
                }
            for (auto& h : held) combs.push_back(std::move(h));
        }
        if (fdebug()) {
            std::fprintf(stderr, "F %.2f: [n %.3g pb %.0f]", static_cast<double>(n_in_) / FS, noise_in_, passband_hz_);
            for (const auto& l : lines) std::fprintf(stderr, " %.0f/%.0f", l.f, db(l.p));
            for (const auto& c : combs) std::fprintf(stderr, " C%.0f/%.0f", c.c, c.sp);
            std::fprintf(stderr, "\n");
        }
    }
    // the comb a line belongs to
    auto comb_of = [&](double f) -> const Comb* {
        for (const auto& c : combs)
            for (double m : c.mem)
                if (std::fabs(m - f) < 0.5) return &c;
        return nullptr;
    };
    auto power_at = [&](double f) {
        const int k = static_cast<int>(std::lround(f / BIN_HZ));
        return std::max({P(k - 2), P(k - 1), P(k), P(k + 1), P(k + 2)});
    };
    // AM / FM sidebands come in pairs of equal power (+-3 dB) around their
    // carrier. Every such pair votes for its midpoint; a midpoint with a line
    // on it and one vote, or with >= 3 votes and no line (FM with a large
    // deviation keyed with its carrier: the carrier line may be too weak to
    // see) at whole multiples of one spacing (a comb: +-f, +-2f ...; two
    // foxes cross-fading in the average pair up at random distances), is a
    // CENTRE; a line that is one of a pair around a centre at least as voted
    // as itself is a sideband
    struct Centre { double f; float p; int votes; bool line; std::vector<double> d; float lp = 0; bool held = false; };
    std::vector<Centre> cen;
    // a sub-tone's carrier a channel tracked within COMB_MEMORY_S: a centre
    // with one pair around it, line or not. Its carrier gone, the lines its
    // tail left in the average stay seconds (the recording's radio sends a 56
    // Hz squelch-tail tone at carrier-down: pairs at +-550 and +-494 Hz, no
    // comb this finder knows, made two channels 4 s after; a 67 Hz sub-tone
    // at 800 Hz deviation, 13 / 13 / 20 / 9 WPM: 3 carriers without it, 1
    // with - the kit's quick set and the targeted scenes did not catch its
    // mutant, this scene did)
    for (const auto& c : chans_)
        if (std::isfinite(c->sub_f) && static_cast<double>(n_in_) - c->sub_abs <= COMB_MEMORY_S * FS) {
            Centre h{c->sub_f, 0, 0, false, {}};
            h.held = true;
            cen.push_back(h);
        }
    auto matched = [](float a, float b) { return a >= 0.5f * b && a <= 2 * b; };
    for (size_t i = 0; i < lines.size(); i++)
        for (size_t j = i + 1; j < lines.size(); j++) {
            const double d = std::fabs(lines[i].f - lines[j].f);
            if (d < 400 || d > 16000 || !matched(lines[i].p, lines[j].p)) continue;
            const double m = 0.5 * (lines[i].f + lines[j].f);
            const float pp = std::max(lines[i].p, lines[j].p);
            bool found = false;
            for (auto& c : cen)
                if (std::fabs(c.f - m) <= 2.5 * BIN_HZ) {
                    c.votes++;
                    c.p = std::max(c.p, pp);
                    c.d.push_back(0.5 * d);
                    found = true;
                    break;
                }
            if (!found) cen.push_back({m, pp, 1, false, {0.5 * d}});
        }
    for (auto& c : cen)
        for (const Line& l : lines)
            if (std::fabs(l.f - c.f) <= 2.5 * BIN_HZ) {
                c.line = true;
                c.f = l.f;
                c.lp = l.p;
            }
    auto comb = [](const Centre& c) {
        const double d0 = *std::min_element(c.d.begin(), c.d.end());
        for (double x : c.d) {
            const double k = x / d0;
            if (std::fabs(k - std::round(k)) > 0.06 || k > 8.5) return false;
        }
        return true;
    };
    // one pair around a line: that line must be at least about as strong as
    // the pair (an AM carrier is; two foxes' carriers 2 kHz apart made a "pair"
    // around the first one's lower sideband, which then muted both)
    auto is_centre = [&](const Centre& c) {
        if (c.held) return c.votes >= 1;
        if (c.line) return c.votes >= 2 || (c.votes == 1 && c.lp >= 0.7f * c.p);
        return c.votes >= 3 && comb(c);
    };
    auto votes_at = [&](double f) {
        int v = 0;
        for (const auto& c : cen)
            if (is_centre(c) && std::fabs(c.f - f) <= 2.5 * BIN_HZ) v = std::max(v, c.votes);
        return v;
    };
    auto sideband = [&](size_t li) {
        const Line& l = lines[li];
        const int own = votes_at(l.f);
        for (const auto& c : cen) {
            if (!is_centre(c) || c.votes < std::max(1, own)) continue;
            const double d = std::fabs(l.f - c.f);
            if (d < 200 || d > 8000) continue;
            const double mf = 2 * c.f - l.f;
            for (const Line& m : lines)
                if (std::fabs(m.f - mf) <= 2.5 * BIN_HZ && matched(m.p, l.p)) return true;
        }
        return false;
    };
    // carriers: the strongest first; a weaker line near a stronger one, or one
    // half of a mirror pair around it, is its sideband. Centres without a
    // line are carriers too (the most voted of those near each other)
    std::vector<Line> cand_lines = lines;
    for (const auto& c : cen) {
        if (c.line || !is_centre(c)) continue;
        bool best = true;
        for (const auto& o : cen)
            if (&o != &c && std::fabs(o.f - c.f) < 8000 && o.votes >= c.votes && (o.line || o.votes > c.votes)) best = false;
        if (best) cand_lines.push_back({c.f, c.p});
    }
    std::sort(cand_lines.begin(), cand_lines.end(), [](const Line& x, const Line& y) { return x.p > y.p; });
    std::vector<Line> carriers;
    // a held FM carrier's half occupied width - only while its own carrier is
    // a line (or a sub-tone comb's centre) here: a channel off the air whose
    // tracker is held up by another transmitter's carrier next to it (an A2A
    // sprint's next fox 500 Hz away) measures that one's width and keying
    auto held_fm_hw = [&](const Channel& c) {
        const double hw = c.fm_half_width();
        if (hw <= 0) return 0.0;
        for (const Line& l : lines)
            if (std::fabs(l.f - c.freq()) <= 40) return hw;
        for (const Comb& cb : combs)
            if (std::fabs(cb.c - c.freq()) <= 40) return hw;
        // (a sub-tone's carrier often has no line of its own, and during a
        // tune its m = 0 comb is under the threshold: its tracker says where it is)
        if (std::isfinite(c.subtone_carrier())) return hw;
        return 0.0;
    };
    for (const Line& l : cand_lines) {
        if (std::fabs(l.f) > search_hz_) continue;   // outside the user's passband
        if (std::fabs(l.f) > passband_hz_ + 100) continue;   // outside the VFO: an image
        size_t li = lines.size();
        for (size_t i = 0; i < lines.size(); i++)
            if (lines[i].f == l.f) li = i;
        bool side = li < lines.size() && sideband(li);
        const bool virt = li == lines.size() || votes_at(l.f) > 0;   // a centre: its sidebands may be stronger
        for (const Line& s : cand_lines) {
            if (side || s.p <= l.p) break;
            if (std::fabs(s.f) > search_hz_) continue;   // a line outside the user's passband vetoes nothing inside it
            const double d = std::fabs(l.f - s.f);
            if (d < MIN_SEP_HZ && !virt) side = true;
            else if (d <= 8000 && !virt && power_at(2 * s.f - l.f) >= 0.25f * l.p) side = true;
        }
        Line lc = l;
        if (const Comb* cb = li < lines.size() ? comb_of(l.f) : nullptr) lc = {cb->c, cb->p};
        for (const Line& c : carriers)
            if (std::fabs(c.f - lc.f) < MIN_SEP_HZ) side = true;
        // one sideband of a channel's carrier alone (its pair below the threshold, or cut by the VFO's edge)
        // - unless the line has sidebands of its own: another transmitter's carrier
        for (const auto& c : chans_) {
            const double t = c->tone_any();
            if (t <= 0 || side || votes_at(l.f) > 0) continue;
            const double d = std::fabs(l.f - c->freq());
            for (int k = 1; k <= 3; k++)
                if (std::fabs(d - k * t) <= 25) side = true;
        }
        // the mirror of a line around an FM carrier with a sub-tone (up now)
        // as strong as it (within 4x, its +-2 bins): its sideband - FM's are
        // symmetric in power, whatever the tones. The occupied width (99 % of
        // the segment's power) left out a tune note's 3rd sidebands (1873 Hz
        // at 3.5 kHz deviation: 5.6 kHz out, a channel on them; 2.6 kHz at
        // 4.5 kHz: 7.8 and 8.0 kHz out, past the first limit of 7 kHz)
        for (const auto& c : chans_) {
            if (side) break;
            const double sc = c->subtone_carrier();
            if (!std::isfinite(sc) || li == lines.size()) continue;
            const double d = std::fabs(l.f - sc);
            if (d < MIN_SEP_HZ || d > FM_SIDE_HZ) continue;
            const float m = power_at(2 * sc - l.f);
            if (m >= 0.25f * l.p && m <= 4 * l.p) side = true;
        }
        // inside a held FM carrier's occupied width: its sidebands and their
        // products (tone +- sub-tone, the tune's notes), not a transmitter
        for (const auto& c : chans_) {
            if (side) break;
            const double hw = held_fm_hw(*c), d = std::fabs(lc.f - c->fm_centre());
            if (hw > 0 && d >= MIN_SEP_HZ && d < hw) side = true;
        }
        if (!side) carriers.push_back(lc);
    }
    const double now = static_cast<double>(n_in_);
    // channels: their carrier still there, or another one near them now
    for (auto& c : chans_) {
        const Line* own = nullptr;
        const Line* near = nullptr;
        // its carrier the centre of a comb (FM with a sub-tone): its lines are its own
        const Comb* mine = nullptr;
        for (const auto& cb : combs)
            if (std::fabs(cb.c - c->freq()) <= 40) mine = &cb;
        // another carrier near it: for a held carrier (a keyed tone) only while its tracker sees a carrier (a
        // spectrum's fading lines after carrier-down are nobody's), and not
        // a line its sub-tone's pitch away (its own comb, partly seen)
        const bool up = c->src() == SRC_CARRIER || c->carrier_since(now - FS);   // a keyed carrier's tracker is as narrow as its line
        const double ct = c->src() == SRC_CARRIER ? 0 : c->ctcss();   // a keyed carrier has no sub-tone
        for (const Line& l : lines) {
            const double d = std::fabs(l.f - c->freq());
            if (d <= 40 && !own) own = &l;
            bool comb_line = mine && comb_of(l.f) == mine;
            for (int k = 1; k <= 3 && ct > 0; k++)
                if (std::fabs(d - k * ct) <= 10) comb_line = true;
            // (`up` = 1 s of carrier: its sub-tone is measured by then - a sub-tone
            // guard of its own, 0.5 s, changed nothing in any test and went)
            if (d < MIN_SEP_HZ && !near && up && !comb_line) near = &l;
        }
        if (const double sc = c->subtone_carrier(); std::isfinite(sc)) {
            c->sub_f = sc;
            c->sub_abs = now;
        }
        if (mine) {
            c->set_comb(true);
            c->steer(mine->c);
        } else if (const double sc = c->subtone_carrier(); std::isfinite(sc) && !c->subtone_centred()) {
            // its tracker measures a sub-tone's carrier off its centre (the
            // finder saw no whole comb: a strong one's lines come and go
            // under its threshold): steered there, the line AFC off
            c->set_comb(true);
            c->steer(sc);
        }
        // a channel inside an older held FM carrier's occupied width (made
        // before that carrier was held): its sideband, not a transmitter -
        // stops keying, goes once its transmission is over
        bool inside = false;
        for (const auto& o : chans_) {
            if (o.get() == c.get() || o->serial() > c->serial()) continue;
            const double hw = held_fm_hw(*o), d = std::fabs(o->fm_centre() - c->freq());
            if (hw > 0 && d >= MIN_SEP_HZ && d < hw) inside = true;
        }
        if (inside) {
            c->shadow = true;
            if (!c->in_tx()) c->last_seen_abs = c->last_key_abs = c->created_abs = -1e18;
            continue;
        }
        // a channel that turned out to sit on a sideband - another
        // transmitter's, now - stops keying (that one gets its own channel),
        // and goes once its transmission is over
        if (own && !mine && sideband(static_cast<size_t>(own - lines.data()))) {
            if (++c->side >= 4) {
                c->shadow = true;
                if (!c->in_tx()) c->last_seen_abs = c->last_key_abs = c->created_abs = -1e18;
            }
            continue;
        }
        c->side = 0;
        c->shadow = false;
        // (an FM carrier with a sub-tone up on it: its own lines are around
        // it, the line at its centre may be gone - not "another carrier near")
        if (own || mine || c->subtone_centred()) {
            c->last_seen_abs = now;
            c->away = 0;
        } else if (near) {
            // another carrier near it and its own gone: the next fox on (almost) the
            // same frequency - followed at once between transmissions, after 1 s in one
            if (++c->away >= (c->in_tx() ? 16 : 4)) {
                // a fresh channel on it from the backlog: the new fox's first
                // marks are read on its own carrier (the tones carried over -
                // the foxes of one set are built alike)
                auto n = make_channel(near->f, c->am_tone(), c->fm_tone());
                c = std::move(n);
            }
        } else {
            c->away = 0;
        }
    }
    // a channel not heard for a long time goes, and one outside the passband
    chans_.erase(std::remove_if(chans_.begin(), chans_.end(),
                                [&](const std::unique_ptr<Channel>& c) {
                                    const double act = std::max({c->last_seen_abs, c->last_key_abs, c->created_abs});
                                    if (std::fabs(c->freq()) > search_hz_ + 100) return true;
                                    return !c->in_tx() && now - act > CHAN_IDLE_S * FS;
                                }),
                 chans_.end());
    quiet_.erase(std::remove_if(quiet_.begin(), quiet_.end(),
                                [&](const std::pair<double, int64_t>& q) { return now - q.second > 300.0 * FS; }),
                 quiet_.end());
    // new carriers (seen in 3 successive spectra)
    for (auto& c : cands_) c.miss++;
    for (const Line& l : carriers) {
        bool taken = false;
        for (const auto& c : chans_)
            if (std::fabs(l.f - c->freq()) < MIN_SEP_HZ) taken = true;
        if (taken) continue;
        Cand* m = nullptr;
        for (auto& c : cands_)
            if (std::fabs(c.f - l.f) <= 2.5 * BIN_HZ) m = &c;
        if (!m) {
            cands_.push_back({l.f, l.p, 1, 0});
            continue;
        }
        m->f = l.f;
        m->p = l.p;
        m->seen++;
        m->miss = 0;
    }
    cands_.erase(std::remove_if(cands_.begin(), cands_.end(), [](const Cand& c) { return c.miss > 1; }), cands_.end());
    std::sort(cands_.begin(), cands_.end(), [](const Cand& x, const Cand& y) { return x.p > y.p; });
    for (auto it = cands_.begin(); it != cands_.end();) {
        if (it->seen < 3) {
            ++it;
            continue;
        }
        bool taken = false;
        for (const auto& c : chans_)
            if (std::fabs(it->f - c->freq()) < MIN_SEP_HZ) taken = true;
        if (!taken) start_channel(it->f);
        it = cands_.erase(it);
    }
}

void Receiver::start_channel(double f) {
    const double now = static_cast<double>(n_in_);
    if (static_cast<int>(chans_.size()) >= MAX_CHANNELS) {
        for (const auto& q : quiet_)
            if (std::fabs(q.first - f) < 100) return;
        // the channel idle longest makes room
        int worst = -1;
        double worst_act = 1e300;
        for (size_t i = 0; i < chans_.size(); i++) {
            const auto& c = chans_[i];
            const double act = std::max(c->last_key_abs, c->created_abs);
            if (c->in_tx() || now - act < REPLACE_IDLE_S * FS) continue;
            if (act < worst_act) {
                worst_act = act;
                worst = static_cast<int>(i);
            }
        }
        if (worst < 0) return;
        quiet_.emplace_back(chans_[worst]->freq(), static_cast<int64_t>(now));
        chans_.erase(chans_.begin() + worst);
    }
    chans_.push_back(make_channel(f, 0, 0));
}

// a channel on f, its first second from the backlog (oldest first)
std::unique_ptr<Channel> Receiver::make_channel(double f, double am_tone, double fm_tone) {
    const double now = static_cast<double>(n_in_);
    const size_t nb = std::min(backlog_.size(), static_cast<size_t>(n_in_));
    if (fdebug()) std::fprintf(stderr, "NEWCH %d at %.0f Hz t %.2f\n", next_serial_, f, now / FS);
    auto c = std::make_unique<Channel>(next_serial_++, f, now - static_cast<double>(nb));
    c->created_abs = now;
    c->last_seen_abs = now;
    c->pick = pick_;
    c->seed_tones(am_tone, fm_tone);
    c->set_user(tone_hz_, gate_db_, passband_hz_);
    c->set_noise(noise_in_);
    const size_t L = backlog_.size();
    std::vector<kp::cf> tmp(nb);
    for (size_t k = 0; k < nb; k++) tmp[k] = backlog_[(backlog_pos_ + L - nb + k) % L];
    c->process(tmp.data(), nb);
    return c;
}

}  // namespace morse
