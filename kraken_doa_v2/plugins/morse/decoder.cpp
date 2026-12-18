// Morse code (CW / MCW) with ARDF fox transmitters in mind: every keyed
// carrier or keyed tone in the VFO decoded to text, each transmitter named
// by what it sends, its bearing from its own marks.
//
// Emissions: A1A (keyed carrier: ARDF 80 m, CW beacons), A2A (AM: a
// continuous carrier with a keyed AF tone, or the carrier keyed with the
// tone - ARDF 2 m, IARU Region 1 ARDF Rules Part B T2.8, 70 - 80 % depth),
// FM with a keyed AF tone (the "MCW" ID of FM fox transmitters). rx.cpp finds
// the carriers in the 32 kHz VFO, keys each on its carrier or on its tone,
// and reads the Morse at any speed from 3 to 50 WPM.
//
// ARDF (Rules Part B 28.2, S6.3 - S6.4): the finish beacon sends "MO"
// continuously; transmitters 1 - 5 send MOE, MOI, MOS, MOH, MO5 in turn on one
// frequency - one minute each of a 5-minute cycle (classic) or 12 s each of
// a 1-minute cycle (sprint); the sprint's spectator control sends "S". The
// decoder names each fox, measures when it is on the air and predicts when
// each one comes next.
//
// ID separation: a transmitter = its ARDF code, else a callsign it sends
// (twice, or again within 30 min). A word whose first mark may have been cut
// (it began where the channel began to see: the history's start, carrier-up,
// a new tone, the end of a tune) names nothing on its own.
//
// FM transmitters (fm_bearing "Whole carrier", the default): the bearing comes
// from the whole carrier, not only the marks. rx.cpp reports each channel's
// carrier bursts (carrier-up .. carrier-down) and their segments (a level,
// frequency or mix step - someone keying up on top - starts a new one). An ID
// read in a segment attributes it to its transmitter: packets go back to back
// from the segment's start (as far back as the host keeps samples:
// KEEP_STREAM_S asked for - an ID at the end of a 20 s tune gives the whole
// tune its bearing; a host that keeps only its default 1.5 s gives the last
// 1.25 s) through to the segment's end.
// The transmitter is on the air from carrier-up to carrier-down. With
// "Whole carrier + next bursts" (opt-in) the next burst is presumed to be the
// same transmitter when its carrier, level and sub-tone match (see
// presume()); an ID that says otherwise ends the presumption at once. Not
// the default: two foxes alike in all three taking turns, the first having
// sent twice in a row, gave the second one's tune the first one's bearing
// (83 packets 44 deg off) - nothing in the signal tells them apart.
//
// A1A / A2A (and FM with "Marks only"): the DoA comes from exactly its own marks:
// once a transmission is known to be "MOE", each following mark is checked
// against the code's next element (dot / dash and the gap before it) and
// only a mark that fits becomes a kp::Talker packet on the carrier's channel
// (<= 0.24 s pieces) - so the next fox starting on the same frequency at the
// minute, or another signal in a gap, never lends its samples to MOE.

#include "kraken_dsp.hpp"
#include "kraken_plugin.hpp"
#include "rx.hpp"
#include "secondlook.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <deque>
#include <map>
#include <regex>
#include <string>
#include <vector>

namespace {

using namespace morse;

constexpr double CALL_MEMORY_S = 1800;     // a callsign heard again within this long is confirmed
constexpr double FACTS_EVERY_S = 1.0;
constexpr double LEVEL_JUMP_DB = 8;        // a mark this far from the transmitter's level is someone else's
constexpr int LINE_CHARS = 64;
constexpr double STRONG_DPRIME = 8;        // levels this clear: one perfect word names a fox
constexpr double HANDOVER_DB = 6;          // a transmitter moves to a channel this much clearer
constexpr double CARRIER_TOL_HZ = 25;     // two callsigns' carriers this close (and alike in sub-tone): one transmitter
constexpr double CALL_DPRIME = 6;          // levels this clear: one perfect sighting names a callsign
// the stream asked of the host for the packets (kp::Host::keep_stream): an FM
// fox's ID comes at the end of its burst (up to ~20 s of tune before it). How
// far back a packet may start is Host::stream_reach_s(): ~28 s granted, 1.25 s
// from a host that keeps only its default 1.5 s - the marks of a word that
// named its sender (pending) and the whole-carrier packets reach that far
constexpr double KEEP_STREAM_S = 30;
constexpr double PENDING_MIN_S = 3;        // unnamed marks kept at least this long for the word that may name them
constexpr double PACKET_S = 0.24;          // a DoA packet's length (the host takes <= 0.25 s)
constexpr double SEG_EDGE_S = 0.02;        // a segment's packets keep this far from its edges (the tracker's timing)
// the next burst presumed the same transmitter (an FM fox sending its ID once
// around a tune: the tune before the ID gets its bearing) only when: the last
// PRESUME_BURSTS bursts of this channel were all named by that transmitter's
// own ID (a burst no ID named, or another's, starts the count again - foxes
// taking turns on one frequency are never presumed), its carrier within
// PRESUME_HZ of the last burst's, its level within PRESUME_DB, its sub-tone
// the same (PRESUME_CTCSS_HZ, measured on both - none, no presumption), no other
// transmitter ever named within PRESUME_SEP_HZ, the last burst ended within
// PRESUME_GAP_S. A presumed burst with no ID keeps the count; an ID that is
// another transmitter's ends the presumption at once
constexpr double PRESUME_HZ = 12;
constexpr double PRESUME_DB = 6;
constexpr double PRESUME_CTCSS_HZ = 1.5;
constexpr int PRESUME_BURSTS = 2;
constexpr double PRESUME_SEP_HZ = 1500;
constexpr double PRESUME_GAP_S = 900;
constexpr double PRESUME_WAIT_S = 1.5;     // a burst's sub-tone is measured within this (else no presumption)
constexpr double FM_HOLD_S = 2.0;          // an FM carrier on this long in one piece is held through the marks
// whole-carrier packets' band clear of another channel's carrier by this
// much (an A2A tone's sideband up to ~1.2 kHz from it), never under CLEAR_MIN_HZ
constexpr double CLEAR_HZ = 1500, CLEAR_MIN_HZ = 1000;
// a word of this many letters (fitting at least KEYED_QUALITY) is keying - an
// ID read or misread; a tune's notes read as Morse give single letters (the
// recording's tune: F, T)
constexpr size_t KEYED_LETTERS = 2;
constexpr double KEYED_QUALITY = 0.5;

struct ArdfCode {
    const char* code;
    int fox;                       // 1..5, 0 = finish beacon, 6 = spectator control
    const char* label;
};
const ArdfCode ARDF[] = {
    {"MOE", 1, "Fox 1"}, {"MOI", 2, "Fox 2"}, {"MOS", 3, "Fox 3"}, {"MOH", 4, "Fox 4"},
    {"MO5", 5, "Fox 5"}, {"MO", 0, "Finish beacon"}, {"S", 6, "Spectator"},
};
const ArdfCode* ardf_code(const std::string& w) {
    for (const auto& a : ARDF)
        if (w == a.code) return &a;
    return nullptr;
}

std::string fmt(const char* f, double v) {
    char b[96];
    snprintf(b, sizeof b, f, v);
    return b;
}

std::string mmss(double s) {
    if (!std::isfinite(s) || s < 0) s = 0;
    const long t = std::lround(s);
    char b[32];
    if (t >= 3600)
        snprintf(b, sizeof b, "%ld:%02ld:%02ld", t / 3600, (t / 60) % 60, t % 60);
    else
        snprintf(b, sizeof b, "%ld:%02ld", t / 60, t % 60);
    return b;
}

double median(std::vector<double> v) {
    if (v.empty()) return NAN;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// a callsign: prefix, one digit, 1 - 4 letters (K1ABC, W2XYZ, K1ABC/B)
bool is_callsign(const std::string& w) {
    static const std::regex re("^(?:[A-Z0-9]{1,4}/)?(?:[A-Z]{1,2}|[0-9][A-Z]{1,2}|[A-Z][0-9][A-Z]?)[0-9][A-Z]{1,4}(?:/[A-Z0-9]{1,4})?$");
    if (w.size() < 3 || w.size() > 14) return false;
    return std::regex_match(w, re);
}

// a word's Morse (".. --- ...") a strict beginning of a code's
bool truncation_of(const std::string& word_code, const std::string& code_text) {
    std::string full;
    for (char ch : code_text) {
        const char* m = morse_code(ch);
        if (!m) return false;
        if (!full.empty()) full += ' ';
        full += m;
    }
    return word_code.size() < full.size() && full.compare(0, word_code.size(), word_code) == 0;
}

// a word whose marks are the start or the end of code_text's (its first or
// last marks lost: "K1ABN" for K1ABC, "M2XYZ" for W2XYZ)
bool piece_of(const std::string& word_code, const std::string& code_text) {
    std::string full;
    for (char ch : code_text) {
        const char* m = morse_code(ch);
        if (!m) return false;
        if (!full.empty()) full += ' ';
        full += m;
    }
    if (word_code.size() >= full.size()) return false;
    return full.compare(0, word_code.size(), word_code) == 0 ||
           full.compare(full.size() - word_code.size(), word_code.size(), word_code) == 0;
}

struct Token {
    char el;
    int cls;                       // GAP_INTRA / GAP_CHAR / GAP_WORD
};

// the elements of a repeated code, with the gap class before each
std::vector<Token> pattern_of(const std::string& text) {
    std::vector<Token> p;
    for (size_t i = 0; i < text.size(); i++) {
        const char* c = morse_code(text[i]);
        if (!c) return {};
        for (size_t j = 0; c[j]; j++) p.push_back({c[j], j ? GAP_INTRA : (i ? GAP_CHAR : GAP_WORD)});
    }
    return p;
}

struct Transmitter {
    std::string id, label, callsign;
    // its DoA packets sent (host time, in start order): never the same
    // samples twice - an ID read before the carrier was known as FM gave its
    // marks and the carrier-down then the whole burst; a channel handing the
    // transmitter over to a clearer one flushed the same word's marks again
    std::deque<std::pair<double, double>> sent;
    int fox = -1;                  // ARDF number, -1 = not an ARDF code
    double freq = 0;               // Hz from the input's 0 Hz
    std::string mode;
    double wpm = 0, tone = 0, snr = NAN;
    double first_t = 0, last_t = -1e9;
    bool on_air = false;
    double on_start = 0;
    std::deque<double> starts, durs;
    int packets = 0, transmissions = 0;
    std::deque<double> fits;       // its last words' timing fit (0..1)
    double table_t = -1e9;
    bool whole = false;            // its DoA from its whole carrier (FM)
    double ctcss = -1;             // its carrier's sub-tone when named (Hz, 0 = none, -1 = not measured)
    double word_a = -1e18, word_e = -1e18;   // the last word that named it (s)
    // FM: what a provisional name (its first sighting) did not reach back to -
    // sent when a second sighting confirms it, if the host still keeps it
    struct Part { double a, e, freq, bw; };
    std::vector<Part> prov;
};

// one letter added, lost or changed (anywhere): the same callsign read two ways
bool one_edit(const std::string& a, const std::string& b) {
    if (a == b) return false;
    const std::string& s = a.size() <= b.size() ? a : b;
    const std::string& l = a.size() <= b.size() ? b : a;
    if (l.size() - s.size() > 1) return false;
    size_t i = 0;
    while (i < s.size() && s[i] == l[i]) i++;
    if (s.size() == l.size()) return s.compare(i + 1, std::string::npos, l, i + 1, std::string::npos) == 0;
    return s.compare(i, std::string::npos, l, i + 1, std::string::npos) == 0;
}

struct ChanState {
    int chan = 0;
    double freq = 0;
    bool tx = false;
    double tx_t0 = 0;
    std::string id;                // the transmitter its marks belong to now ("" = none)
    bool ardf = false;
    std::vector<Token> pat;
    size_t pos = 0;
    bool suspended = false;
    double id_last_e = 0;
    int ids_tx = 0;                // transmitters named in this transmission
    float lvl = 0;
    bool lvl_init = false;
    std::map<std::string, int> words_tx;   // ARDF codes / callsigns in this transmission
    std::map<std::string, double> calls;   // callsign -> last heard (host time)
    // callsign -> the spans of its counted sightings (CALL_MEMORY_S), and
    // whether the second look read each (one transmission, one sighting:
    // below; every span kept - a cut word after a re-read one must not take
    // its place)
    struct Seen { double ta = 0, te = 0; bool relook = false; };
    std::map<std::string, std::vector<Seen>> seen;
    std::string line, text;
    int good_words_tx = 0, clean_words_tx = 0, words_n_tx = 0, n_tx = 0;
    double fit_tx = 0;
    int mixed_tx = 0, nletters_tx = 0;
    std::string letters_tx;
    double wpm = 0, bias_s = 0;    // the last word's speed and mark lengthening
    std::string partial;           // the letters of the word in progress
    struct Pending { double ta, te; int src; };
    std::deque<Pending> pending;   // marks not attributed yet (the last 3 s)
    // keyed words (KEYED_LETTERS+ letters: not a tune's notes) of the last
    // KEEP_STREAM_S: where a whole-segment reach stops (seg_from)
    struct Keyed { double ta, te; std::string text; };
    std::deque<Keyed> keyed;
    Word last;                     // the last word (its timing)
    double fit_line = 0;
    int n_line = 0;
    int src = -1;
    // FM: the bearing from the whole carrier
    bool fm = false;
    int64_t att_seg = 0;           // the segment attributed to id (0 = none)
    double att_to = -1e18;         // packets sent up to (host time)
    bool presumed = false;         // id presumed for this burst, no ID read in it yet
    int64_t seen_burst = 0;        // the burst presumption was decided for
    int64_t named_burst = 0;       // the last burst an ID named
    int64_t down_burst = 0;        // the last burst whose carrier-down was handled
    std::string last_id;           // the transmitter of the last bursts (named by its ID or presumed)
    int run_n = 0;                 // ... the bursts in a row its ID named
    double last_freq = 0, last_ctcss = 0, last_db = 0, last_end = -1e18;
};

class MorseDecoder : public kp::Decoder {
public:
    explicit MorseDecoder(kp::Host& h) : Decoder(h) {
        host.keep_stream(KEEP_STREAM_S);
        host.table_columns(COLS);
        host.table_keep(keep_s_);
    }

    void reset() override {
        rx_.reset();
        sl_.reset();
        for (auto& [k, t] : txs_) host.table_remove(k);
        for (const auto& f : facts_) host.fact(f, "");
        facts_.clear();
        txs_.clear();
        chans_.clear();
        host.table_columns(COLS);
    }

    void option(const std::string& key, const std::string& value) override {
        if (key == "mod") {
            rx_.set_pick(value == "carrier" ? PICK_CARRIER : value == "tone" ? PICK_TONE : PICK_AUTO);
        } else if (key == "tone") {
            const double v = std::atof(value.c_str());
            rx_.set_tone(v);
        } else if (key == "passband") {
            const double v = std::atof(value.c_str());
            rx_.set_search_hz(v > 0 ? v : SEARCH_HZ);
        } else if (key == "gate") {
            rx_.set_gate_db(std::atof(value.c_str()));
        } else if (key == "doa_avg") {
            const double v = std::atof(value.c_str());
            avg_s_ = v > 0 ? std::clamp(v, 1.0, 600.0) : 10.0;
        } else if (key == "fm_bearing") {
            whole_ = value != "marks";
            presume_ = value == "presume";
        } else if (key == "keep_h") {
            const double v = std::atof(value.c_str());
            keep_s_ = (v > 0 ? std::clamp(v, 0.1, 168.0) : 6.0) * 3600;
            host.table_keep(keep_s_);
        }
    }

    void process(const kp::cf* x, size_t n) override {
        base_ = host.time() - static_cast<double>(rx_.samples()) / FS;
        reports_.clear();
        if (second_off()) rx_.process(x, n, &reports_);
        else sl_.process(rx_, x, n, &reports_);   // the second look (secondlook.hpp)
        for (auto& r : reports_) handle(r);
        if (whole_)
            for (const auto& ci : rx_.channels()) carrier(ci);
        const double now = host.time() + static_cast<double>(n) / FS;
        if (now - facts_t_ >= FACTS_EVERY_S) {
            facts_t_ = now;
            update(now);
        }
    }

private:
    const std::vector<std::string> COLS = {"ID", "Kind", "MHz", "Mode", "WPM", "S/N dB", "Fit %", "On air", "Every", "Next"};
    Receiver rx_;
    SlRunner sl_;
    std::vector<ChanReport> reports_;
    std::map<int, ChanState> chans_;
    std::map<std::string, Transmitter> txs_;
    // clean callsigns heard on any channel: foxes taking turns on one
    // frequency each get a fresh channel per transmission, and one that sends
    // its ID once per transmission is heard again only on the next. A
    // sighting counts when it began after the last one ended (not the same
    // word read on a second channel)
    struct Sighting { double e = -1e18; int n = 0; bool relook = false; };   // relook: a sighting the second look read anew
    std::map<std::string, Sighting> heard_;
    std::vector<std::string> facts_;
    double base_ = 0, facts_t_ = -1e9;
    double avg_s_ = 10, keep_s_ = 6 * 3600;
    bool debug_ = std::getenv("MORSE_DEBUG") != nullptr;
    bool whole_ = true;            // FM: bearing from the whole carrier
    bool presume_ = false;         // ... and the next bursts presumed (opt-in: not provably safe)

    double t_of(double abs_idx) const { return base_ + abs_idx / FS; }
    double t_tick(const ChanReport& r, int64_t tick) const {
        return t_of(r.tick_origin + static_cast<double>(tick) * TICK * DEC);
    }

    std::string mhz(double off) const {
        const double rf = host.rf_hz();
        if (std::isfinite(rf)) return fmt("%.5f", (rf + off) / 1e6);
        return fmt("%+.0f Hz", off);
    }

    // the emission: A1A (keyed carrier), A2A (AM tone on a steady carrier,
    // or on a keyed one), FM with a keyed tone. FM shows its tone in the
    // discriminator; its sideband pairs (what the AM search finds) sit at
    // multiples of it
    static bool fm_signal(const ChanInfo& c) {
        if (c.fm_tone_hz <= 0) return false;
        if (c.src == SRC_FM) return true;
        // a sub-tone on its carrier: FM, whichever observable keys it (below
        // FM's threshold the sidebands' level, SB)
        if (c.src != SRC_CARRIER && !c.segs.empty() && c.segs.back().ctcss_hz > 0) return true;
        if (c.tone_hz <= 0) return c.src != SRC_CARRIER;
        const double k = c.tone_hz / c.fm_tone_hz;
        return std::fabs(k - std::round(k)) < 0.05 && c.lv[SRC_FM].ok;
    }
    std::string mode_of(const ChanInfo& c) const {
        if (c.src < 0) return "";
        if (fm_signal(c)) return fmt("FM %.0f Hz", c.fm_tone_hz);
        const bool carrier_keyed = c.lv[SRC_CARRIER].ok;
        if (c.src == SRC_CARRIER && (c.tone_hz <= 0 || !(c.lv[SRC_TONE].ok || c.lv[SRC_SB].ok))) return "A1A";
        if (c.tone_hz <= 0) return "";
        return (carrier_keyed ? "A2A keyed carrier " : "A2A ") + fmt("%.0f Hz", c.tone_hz);
    }

    void fact(const std::string& k, const std::string& v) {
        if (std::find(facts_.begin(), facts_.end(), k) == facts_.end()) facts_.push_back(k);
        host.fact(k, v);
    }

    // --- per channel events ------------------------------------------------------
    void handle(ChanReport& r) {
        ChanState& c = chans_[r.chan];
        c.chan = r.chan;
        c.freq = r.freq_hz;
        MorseEvents& ev = r.ev;
        if (debug_ && ev.tx_start) host.log(fmt("[%8.3f] ", t_tick(r, ev.tx_start_at)) + fmt("ch%.0f tx start", c.chan));
        if (debug_ && ev.tx_end)
            host.log(fmt("[%8.3f] ", t_tick(r, ev.tx_e)) + fmt("ch%.0f tx end", c.chan) + fmt(" (from %.3f)", t_tick(r, ev.tx_a)));
        if (ev.tx_start) {
            c.tx = true;
            c.tx_t0 = t_tick(r, ev.tx_start_at);
            c.ids_tx = 0;
            c.ardf = false;
            c.pending.clear();
            c.words_tx.clear();
            c.line.clear();
            c.good_words_tx = c.clean_words_tx = c.words_n_tx = 0;
            c.mixed_tx = c.nletters_tx = 0;
            c.letters_tx.clear();
            c.fit_tx = 0;
            c.n_tx = 0;
            c.lvl_init = false;
        }
        // marks and words in the order they happened: a word's marks precede
        // it; marks after a word ends are only checked once it confirmed the ID
        size_t mi = 0;
        for (const Word& w : ev.words) {
            for (; mi < ev.marks.size() && ev.marks[mi].a < w.e; mi++) on_mark(r, c, ev.marks[mi]);
            on_word(r, c, w);
        }
        for (; mi < ev.marks.size(); mi++) on_mark(r, c, ev.marks[mi]);
        if (!ev.chars.empty()) {
            const size_t sp = ev.chars.rfind(' ');
            c.partial = sp == std::string::npos ? c.partial + ev.chars : ev.chars.substr(sp + 1);
        }
        if (c.text.size() > 160) c.text.erase(0, c.text.size() - 160);
        // a transmission ended only to be read again from its start (a replay
        // with another observable) goes on: its transmitter stays on the air
        // (it went off and came back - two "on the air" for one beacon)
        if (ev.tx_end && !(ev.tx_abort && ev.tx_start)) {
            if (!c.id.empty() && !whole(c)) id_off(c, c.id_last_e);
            flush_line(c);
            c.tx = false;
            if (!c.text.empty() && c.text.back() != ' ') c.text += ' ';
            if (!c.text.empty() && c.text.compare(c.text.size() - std::min<size_t>(c.text.size(), 3), 3, " | ") != 0)
                c.text += "| ";
        }
    }

    // A cut word the second look read anew counts as that reading only where
    // it is a name counted on this channel (it confirms, as a cut word may);
    // else the word is the stream's (a fragment of an ID, 28.6 WPM, re-read as
    // four letters that are not the ID: taken for another transmitter's
    // keying, the named ID's packets began after it - 79 -> 9)
    void on_word(const ChanReport& r, ChanState& c, const Word& w) {
        const Word* sw = w.cut ? sl_.stream_word(r.chan, w.a) : nullptr;
        if (sw) {
            auto it = c.calls.find(w.text);
            if (it == c.calls.end() || t_tick(r, w.a) - it->second > CALL_MEMORY_S) {
                as_stream_ = true;
                on_word_(r, c, *sw);
                as_stream_ = false;
                return;
            }
        }
        on_word_(r, c, w);
    }
    bool as_stream_ = false;   // on_word_ given the stream's word in place of the look's
    bool relooked(const ChanReport& r, const Word& w) const { return !as_stream_ && sl_.relooked(r.chan, w.a); }

    void on_word_(const ChanReport& r, ChanState& c, const Word& w) {
        const double ta = t_tick(r, w.a), te = t_tick(r, w.e);
        const double wpm = w.unit_ticks > 0 ? 1.2 / (w.unit_ticks * TICK_S) : 0;
        if (w.text.size() >= KEYED_LETTERS && w.quality >= KEYED_QUALITY && w.text != "DE") {
            c.keyed.push_back({ta, te, w.text});
            while (!c.keyed.empty() && c.keyed.front().te < te - KEEP_STREAM_S - 5) c.keyed.pop_front();
        }
        c.wpm = wpm;
        c.bias_s = w.bias_ticks * TICK_S;
        if (host.raw_wanted())
            host.raw("CW " + mhz(r.freq_hz) + fmt(" %.1fwpm", wpm) + fmt(" q%.2f ", w.quality) +
                     kp::printable(w.text) + " [" + w.code + "]");
        if (debug_)
            host.log(fmt("[%8.3f] ", ta) + fmt("ch%.0f word ", c.chan) + w.text + " [" + w.code + "]" +
                     fmt(" q%.2f", w.quality) + fmt(" %.1f WPM", wpm) + fmt(" bias %.1f", w.bias_ticks) +
                     fmt(" .. %.3f", te) + (w.cut ? " cut" : ""));
        const bool clean = w.unknown == 0 && w.quality >= 0.75;
        // a known callsign with its first or last marks lost: a cut word (ARDF
        // codes are each other's prefixes - MO, MOE - and have their own rule)
        bool cut = w.cut;
        std::string whole_of;
        for (const auto& [id, x] : txs_)
            if (!cut && x.fox < 0 && id != w.text && !ardf_code(w.text) && piece_of(w.code, id)) cut = true, whole_of = id;
        // ... unless the piece is sighted more often than that name: the name
        // was the misreading (a letter added - "H9DPZE" named once from a
        // mark at the carrier's drop, then H9DPZ read four times and never
        // named). Its sightings count while it is a piece; once they outnumber
        // the name's (twice at least), it is read as a callsign, and the name
        // one letter away is forgotten (reconcile: the one sighted more often)
        if (cut && !w.cut && !whole_of.empty() && clean && is_callsign(w.text)) {
            Sighting& sg = heard_[w.text];
            const bool before = sg.n > 0 && sg.e < ta && ta - sg.e <= CALL_MEMORY_S;
            const int n_would = sg.e < ta ? (before ? sg.n + 1 : 1) : sg.n;
            const int n_whole = heard_.count(whole_of) ? heard_[whole_of].n : 0;
            if (n_would >= 2 && n_would > n_whole) {
                cut = false;              // (the callsign path below counts this sighting)
            } else {
                sg.n = n_would;
                sg.e = std::max(sg.e, te);
            }
        }
        // a presumed transmitter, and the burst sends another's ID: the presumption ends now
        if (c.presumed && clean && !cut && !c.id.empty() && w.text != c.id && (ardf_code(w.text) || is_callsign(w.text))) {
            if (debug_) host.log(fmt("[%8.3f] ", ta) + fmt("ch%.0f presumption refuted: ", c.chan) + c.id + " / " + w.text);
            c.presumed = false;
            c.att_seg = 0;
            id_off(c, ta);
        }
        if (cut) {
            // its first (or last) marks may be missing: shown, not counted, names only what was named before
            std::string shown = w.text;
            for (char& ch : shown) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            c.text += shown + " ";
            c.partial.clear();
            if (!clean || !is_callsign(w.text)) return;
            auto it = c.calls.find(w.text);
            if (it == c.calls.end() || ta - it->second > CALL_MEMORY_S || c.ardf) return;
            // (one transmission, one sighting - as below: a cut word the
            // second look made confirms nothing its own span confirmed)
            if (read_again(c, w.text, ta, te, relooked(r, w))) return;
            if (c.id != w.text) set_id(c, w.text, false, c.ids_tx == 0 ? c.tx_t0 : ta);
            if (c.id != w.text) return;
            c.calls[w.text] = te;
            confirmed(c, ta, te, true);   // (heard before on this channel)
            // its row's speed and Mode too (review B4: a name given by a cut
            // word left the row's WPM at the last clean word's)
            named_word(c, w.text, wpm);
            return;
        }
        if (clean && w.text.size() >= 3) c.good_words_tx++;
        if (clean) c.clean_words_tx++;
        c.words_n_tx++;
        c.fit_tx += w.quality * w.elements;
        c.n_tx += w.elements;
        c.mixed_tx += mixed_letters(w.text);
        c.nletters_tx += static_cast<int>(w.text.size());
        for (char ch : w.text)
            if (c.letters_tx.find(ch) == std::string::npos) c.letters_tx += ch;
        // the Digital squelch / "Receiving": a well-formed word of a keyed signal
        if (w.unknown == 0 && w.quality >= 0.85 && w.text.size() >= 3 && morse_like(c, w))
            host.valid(std::max(ta, te - 2.9), te);
        // the live text: a word whose timing fits badly (or with a letter that
        // is no Morse character) in lowercase - Morse itself has no case
        std::string shown = w.text;
        if (w.unknown || w.quality < 0.75)
            for (char& ch : shown) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        c.text += shown + " ";
        c.partial.clear();
        c.last = w;
        if (!c.id.empty()) {
            auto& f = txs_[c.id].fits;
            f.push_back(w.quality);
            while (f.size() > 20) f.pop_front();
        }
        c.fit_line += w.quality * w.elements;
        c.n_line += w.elements;
        c.line += w.text + " ";
        if (c.line.size() >= LINE_CHARS) flush_line(c);
        if (!clean) return;
        if (const ArdfCode* a = ardf_code(w.text)) {
            // a fox switched off in the middle of its code: MOS cut after two
            // dots reads MOI, any cut after MO reads MO - not another fox
            if (c.ardf && !c.id.empty() && c.id != w.text && truncation_of(w.code, c.id)) return;
            const int n = ++c.words_tx[w.text];
            // one word names a fox when it is perfect and keyed clearly; else
            // the same code twice (a weak MOE can lose or gain a dot). A fox
            // sends nothing but its code (and now and then its callsign): the
            // code must be most of the transmission's words. "S" is only dots
            // - any steady pulse train reads as E, I, S, H, 5 -: four times
            bool sure = (a->fox >= 1 && a->fox <= 5 && w.quality >= 0.95 && w.dprime >= STRONG_DPRIME) || n >= 2 ||
                        (w.quality >= 0.9 && due_now(a->fox, ta));
            if (2 * n < c.clean_words_tx) sure = false;
            if (a->fox == 6 && (n < 4 || 5 * n < 4 * c.clean_words_tx)) sure = false;
            if (!sure) return;
            if (c.id != w.text) {
                // the first transmitter of a transmission: on the air from its first mark
                set_id(c, w.text, true, c.ids_tx == 0 ? c.tx_t0 : ta);
            } else {
                c.suspended = false;
            }
            if (c.id != w.text) return;  // another channel has it
            const std::string id = c.id;
            confirmed(c, ta, te, n >= 2);
            c.pos = 0;                   // the next mark starts the code again
            named_word(c, id, wpm);
            return;
        }
        // a callsign (also "DE <call>" - the word itself)
        if (!is_callsign(w.text)) return;
        // one transmission, one sighting (read_again)
        if (read_again(c, w.text, ta, te, relooked(r, w))) return;
        const int n = ++c.words_tx[w.text];
        c.calls[w.text] = te;
        Sighting& sg = heard_[w.text];
        const bool before = sg.n > 0 && sg.e < ta && ta - sg.e <= CALL_MEMORY_S;
        if (sg.e < ta) sg.n = before ? sg.n + 1 : 1;
        if (relooked(r, w)) sg.relook = true;
        sg.e = std::max(sg.e, te);
        if (heard_.size() > 256)
            for (auto h = heard_.begin(); h != heard_.end();) h = ta - h->second.e > CALL_MEMORY_S ? heard_.erase(h) : std::next(h);
        // a repeater / beacon IDs once: one perfect, clearly keyed sighting in Morse-like text will do
        const bool clear = w.quality >= 0.95 && w.dprime >= CALL_DPRIME && morse_like(c, w);
        if (n < 2 && !before && !clear) return;
        if (c.ardf && !c.id.empty()) {
            // an ARDF fox's legal ID: noted, the fox keeps its code
            Transmitter& x = txs_[c.id];
            if (x.callsign != w.text) {
                x.callsign = w.text;
                x.table_t = -1e9;
            }
            return;
        }
        // one transmitter per carrier: a callsign one letter from another
        // named on this carrier is that one read two ways - the one sighted
        // more often is the name, the other is forgotten
        const std::string name = reconcile(c, w.text, ta, te);
        if (c.id != name) set_id(c, name, false, c.ids_tx == 0 ? c.tx_t0 : ta);
        if (c.id != name) return;
        // confirmed: read twice, or again within CALL_MEMORY_S, or another
        // reading of a name sighted more often; else provisional (one clear
        // sighting): its whole segment only once a second sighting confirms it.
        // Not while another name one letter away is on this carrier too (a
        // misreading that recurs every cycle - EK1ABC: the tune's last note
        // joined to the ID - is sighted as often as the right one)
        confirmed(c, ta, te, (n >= 2 || before || name != w.text) && !rival(c, name));
        named_word(c, name, wpm);
        if (name == w.text) {
            txs_[name].word_a = ta;
            txs_[name].word_e = te;
        }
        c.suspended = false;
    }

    // a transmitter's word read on channel c: its speed (this word's - a fox
    // heard again at another speed shows the new one) and the channel's
    // emission. By name, not c.id: confirmed() takes a transmitter off the
    // air (c.id cleared) when its ID came out after carrier-down - a slow
    // ID's last word always does (the word ends a word gap after its last
    // mark), and its row kept no Mode and no WPM (the speed went to a
    // transmitter with no name)
    void named_word(const ChanState& c, const std::string& id, double wpm) {
        auto it = txs_.find(id);
        if (it == txs_.end()) return;
        Transmitter& x = it->second;
        if (wpm > 0) x.wpm = wpm;
        for (const auto& ci : rx_.channels())
            if (ci.chan == c.chan) {
                const std::string m = mode_of(ci);
                if (!m.empty()) x.mode = m;
                if (ci.tone_hz > 0) x.tone = ci.tone_hz;
                if (ci.src >= 0 && ci.lv[ci.src].ok) x.snr = ci.lv[ci.src].contrast;
            }
        x.table_t = -1e9;
    }

    // the carrier's sub-tone now (Hz, 0 = none, -1 = not measured)
    double chan_ctcss(const ChanState& c) const {
        const std::vector<Segment>* segs = rx_.segments(c.chan);
        if (!segs) return -1;
        for (auto it = segs->rbegin(); it != segs->rend(); ++it)
            if (it->settled) return it->ctcss_hz;
        return -1;
    }
    static bool same_subtone(double a, double b) { return a < 0 || b < 0 || std::fabs(a - b) <= 1.5; }

    // the name a sighted callsign stands for: itself, or a transmitter on the
    // same carrier one letter away (the one with more sightings - a wrong
    // reading of a known name names nothing; a name read once that turns out
    // to be the wrong reading is forgotten, its row and bearings with it)
    // (also one read at the same time on another channel: a channel on the
    // first one's sideband read the word too, a letter wrong)
    std::string reconcile(const ChanState& c, const std::string& call, double ta, double te) {
        const double ct = chan_ctcss(c);
        for (auto& [id, x] : txs_) {
            if (x.fox >= 0 || !one_edit(id, call)) continue;
            const bool same_time = x.word_e > ta && x.word_a < te;
            if (!same_time && (std::fabs(x.freq - c.freq) > CARRIER_TOL_HZ || !same_subtone(x.ctcss, ct))) continue;
            const int n_new = heard_.count(call) ? heard_[call].n : 0, n_old = heard_.count(id) ? heard_[id].n : 0;
            // (both read once: neither is more likely - both provisional until one is read again)
            if (n_new < n_old || (n_new == n_old && n_old >= 2)) return id;
            if (n_new == n_old) continue;
            forget(id, call);
            break;
        }
        return call;
    }
    // another name one letter from `name` on c's carrier, or a callsign one
    // letter from it sighted lately (the same transmitter read two ways)
    bool rival(const ChanState& c, const std::string& name) const {
        const double ct = chan_ctcss(c);
        for (const auto& [id, x] : txs_)
            if (x.fox < 0 && one_edit(id, name) && std::fabs(x.freq - c.freq) <= CARRIER_TOL_HZ && same_subtone(x.ctcss, ct)) return true;
        // (or only sighted so far - read clean, not named yet)
        for (const auto& [call, sg] : heard_)
            if (one_edit(call, name) && host.time() - sg.e <= CALL_MEMORY_S) return true;
        return false;
    }
    // a name that was the wrong reading of another: gone (the name by value:
    // reconcile passes txs_'s own key, freed by the erase - ASan, main too)
    void forget(const std::string id, const std::string& right) {
        auto it = txs_.find(id);
        if (it == txs_.end()) return;
        for (auto& [k, o] : chans_)
            if (o.id == id) o.id.clear();   // the right name is set on it (on the air from there)
        host.table_remove(id);
        host.talker_forget(id);
        txs_.erase(it);
        heard_.erase(id);
        host.event(id + " was " + right + " read wrong - forgotten", 0.0);
    }

    // an FM channel with its bearing from the whole carrier
    bool whole(const ChanState& c) const { return whole_ && c.fm; }

    // where a segment's packets may start once a word in it named its
    // transmitter: its start when it began at a carrier-up the channel saw -
    // one transmitter all through, any step would have cut it - and no other
    // channel's carrier inside its band was up since; else only the last
    // STREAM_DEFAULT_REACH_S before now, as before the longer stream. A
    // segment a step began (another frequency, a mix, a sub-tone: someone
    // keyed up on top, or left) may still hold whoever keyed up (a voice at
    // -6 dB under an FM fox's second ID gave the fox 18 of the voice's
    // packets); one the channel's start began (SEG_START) had the carrier up
    // before it could see - a fox 40 Hz from another got its own channel
    // halfway through their overlap and its packets over 8 s of the other's
    // carrier (4.9 deg off)
    // A confirmed name only (a provisional one - its first sighting - may be a
    // misreading: K1ABCE for K1ABC took 88 packets): and not past keying in
    // the segment that was not read as this name (an earlier word unread,
    // garbled or another's is taken for another transmitter's ID - foxes
    // taking turns with no gap in one segment: the second one's ID took 6.7 s
    // of the first one's carrier); an ID, tune, ID fox keeps its whole burst
    // A provisional name gets the carrier over the span of the word that named
    // it - from its first mark on, never before it (the tune and the carrier
    // before the word wait for the confirmation: keep_prov / send_prov). The
    // carrier that carried the word is the transmitter that sent it, whichever
    // letters were read; the marks-only path always sent a provisional name's
    // marks. (It was the last STREAM_DEFAULT_REACH_S, 1.25 s: once FM foxes were
    // seen as FM - main took most for A2A and sent their marks - a fox heard
    // once got 4 - 9 packets where main gave it 20 - 50; the kit's held-out
    // pairs, 96 named transmissions with fewer packets than main, 1,681 lost)
    // c's name has a sighting the second look read anew (on any channel: one
    // transmitter may be heard on three in turn - a 31 WPM fox's third
    // transmission 19 -> 9 packets, made sure by its first one read anew)
    bool relook_seen(const ChanState& c) const {
        auto it = c.seen.find(c.id);
        if (it != c.seen.end() && std::any_of(it->second.begin(), it->second.end(), [](const ChanState::Seen& x) { return x.relook; })) return true;
        auto h = heard_.find(c.id);
        return h != heard_.end() && h->second.relook;
    }
    double seg_from(const ChanState& c, const Segment& sg, double a, double word_a, bool sure) const {
        const double recent = std::max(a + SEG_EDGE_S, host.time() - kp::STREAM_DEFAULT_REACH_S);
        if (sg.cause != SEG_UP || !sg.up_seen) {
            // a provisional name: from its word's first mark here too (D1).
            // (It was the later of that and the last 1.25 s - "recent" - so a
            // word that ended more than 1.25 s before its name went out got
            // only the last 1.25 s: in the receiver's morse-piccon playback a
            // tone change just before K1ABC's name began a step segment, and
            // its first sighting had 6 packets, not 18)
            const double from = std::max(a + SEG_EDGE_S, word_a);
            // a name the second look's reading made sure (a sighting of it
            // read anew on this channel) gets no less than a provisional one
            // would: the stream's own reading left it provisional - from its
            // word's first mark (an ID, tune, ID fox whose first ID the
            // stream read short by a letter: the third transmission's second
            // ID 50 -> 35 packets)
            if (sure) return relook_seen(c) ? std::min(recent, from) : recent;
            if (debug_) host.log(fmt("[%8.3f] seg_from: provisional, a step began the segment - from", host.time()) + fmt(" %.3f (word)", from));
            return from;
        }
        double from = a + SEG_EDGE_S;
        if (!sure) from = std::max(from, word_a);
        for (const auto& k : c.keyed)
            if (k.ta < word_a - 1e-6 && k.te > a && k.text != c.id) from = std::max(from, k.te + SEG_EDGE_S);
        const double half = clear_bw(c, sg.bw_hz > 0 ? sg.bw_hz : 12000) / 2 + CLEAR_HZ;
        for (const auto& [k, o] : chans_) {
            if (k == c.chan) continue;
            const std::vector<Segment>* os = rx_.segments(k);
            if (!os) continue;
            for (const Segment& x : *os) {
                if (std::fabs(x.freq_hz - c.freq) > half) continue;
                const double xe = x.open ? host.time() : t_of(x.e_abs);
                if (xe > from) from = std::max(from, std::min(xe + SEG_EDGE_S, host.time()));
            }
        }
        const double r = std::max(std::min(from, recent), a + SEG_EDGE_S);
        if (sure) return r;
        if (debug_) host.log(fmt("[%8.3f] seg_from: provisional", host.time()) + fmt(" from %.3f", std::max(r, word_a)) + fmt(" (word %.3f", word_a) + fmt(", segment %.3f)", a));
        return std::max(r, word_a);
    }

    // one transmission, one sighting: a reading the second look made (its
    // start moved back over marks the stream read as another word) that
    // overlaps the last counted sighting of the same name on this channel -
    // or one the second look made overlapped by the next - is that
    // transmission's ID read twice, not a second sighting (5 WPM id, tune,
    // id: "K1ABC" 65.5 - 78.3 s and a replay's "TABCT" 71.9 - 79.9 s, its head
    // recovered, must not confirm "K1ABC" by itself). True: read again, drop
    // it; else the sighting is recorded. Cut words too (they confirm a name
    // heard before on the channel)
    bool read_again(ChanState& c, const std::string& id, double ta, double te, bool relook) {
        auto& v = c.seen[id];
        for (const ChanState::Seen& x : v)
            if ((relook || x.relook) && ta < x.te && te > x.ta) {
                if (debug_) host.log(fmt("[%8.3f] ", ta) + fmt("ch%.0f ", c.chan) + id + " read again in the same span: not another sighting");
                return true;
            }
        v.erase(std::remove_if(v.begin(), v.end(), [&](const ChanState::Seen& x) { return ta - x.te > CALL_MEMORY_S; }), v.end());
        v.push_back({ta, te, relook});
        if (c.seen.size() > 64)
            for (auto h = c.seen.begin(); h != c.seen.end();)
                h = std::all_of(h->second.begin(), h->second.end(), [&](const ChanState::Seen& x) { return ta - x.te > CALL_MEMORY_S; }) ? c.seen.erase(h) : std::next(h);
        return false;
    }

    // c's transmitter confirmed by a word [ta, te]: its marks (A1A / A2A), or
    // the segment of the carrier the word is in (FM)
    void confirmed(ChanState& c, double ta, double te, bool sure) {
        c.presumed = false;
        if (sure && whole(c)) send_prov(c.id);
        if (!whole(c)) {
            flush_pending(c, ta);
            return;
        }
        c.pending.clear();
        const std::vector<Segment>* segs = rx_.segments(c.chan);
        if (!segs) return;
        for (const Segment& sg : *segs) {
            const double a = t_of(sg.a_abs), e = sg.open ? 1e300 : t_of(sg.e_abs);
            if (te < a || te > e) continue;
            if (!sg.open && sg.end_cause == SEG_DOWN && sg.burst <= c.down_burst) {
                // the carrier went down before the word came out (an ID at the
                // end, a short tail): the burst's packets (what the host still
                // keeps), the burst counted, the transmitter off the air
                txs_[c.id].whole = true;
                if (!sure) keep_prov(c, sg, a, ta, e - SEG_EDGE_S);
                send(c, std::max(c.att_to, seg_from(c, sg, a, ta, sure)), e - SEG_EDGE_S, sg.bw_hz, true);
                c.named_burst = sg.burst;
                c.run_n = c.last_id == c.id ? c.run_n + 1 : 1;
                c.last_id = c.id;
                c.last_freq = sg.freq_hz;
                c.last_ctcss = sg.ctcss_hz;
                c.last_db = sg.level_db;
                c.last_end = e;
                c.att_seg = 0;
                c.presumed = false;
                id_off(c, e);
                return;
            }
            if (c.att_seg != sg.id) {
                c.att_seg = sg.id;
                c.att_to = std::max(c.att_to, seg_from(c, sg, a, ta, sure));
                if (!sure) keep_prov(c, sg, a, ta, c.att_to);
            }
            c.named_burst = sg.burst;
            txs_[c.id].whole = true;
            // on the air from carrier-up when the ID is in the burst's first segment
            Transmitter& x = txs_[c.id];
            if ((sg.cause == SEG_UP || sg.cause == SEG_START) && x.on_air && a < x.on_start) {
                if (!x.starts.empty() && x.starts.back() == x.on_start) x.starts.back() = a;
                x.on_start = a;
                x.table_t = -1e9;
            }
            return;
        }
    }

    // FM: packets for the attributed segment, the transmitter off at
    // carrier-down, the next burst presumed when safe
    void carrier(const ChanInfo& ci) {
        auto it = chans_.find(ci.chan);
        if (it == chans_.end()) return;
        ChanState& c = it->second;
        // FM with its carrier on through the marks (FM_HOLD_S): the observables
        // say FM and a burst outlasts a mark by far (an FM fox keyed with its
        // carrier - and A1A - keep the bearing from their marks)
        bool held = false;
        for (const auto& sg : ci.segs)
            if (sg.e_abs - sg.a_abs >= FM_HOLD_S * FS) held = true;
        if (fm_signal(ci) && held) c.fm = true;   // kept: a second carrier on top upsets the observables, not the carrier
        if (!whole(c) || ci.segs.empty()) return;
        const double now = host.time();
        if (c.att_seg && !c.id.empty()) {
            const Segment* sg = nullptr;
            for (const auto& x : ci.segs)
                if (x.id == c.att_seg) sg = &x;
            if (!sg) {
                c.att_seg = 0;
            } else {
                send(c, std::max(c.att_to, t_of(sg->a_abs) + SEG_EDGE_S), t_of(sg->e_abs) - (sg->open ? 0 : SEG_EDGE_S),
                     sg->bw_hz, !sg->open);
                if (!sg->open) c.att_seg = 0;   // a step (someone on top) or carrier-down: no more
            }
        }
        // carrier-down: the transmitter of the burst is off the air
        for (const auto& sg : ci.segs) {
            if (sg.open || sg.end_cause != SEG_DOWN || sg.burst <= c.down_burst) continue;
            c.down_burst = sg.burst;
            const double e = t_of(sg.e_abs);
            // the run of bursts one transmitter's ID named
            if (!c.id.empty() && c.named_burst == sg.burst) {
                c.run_n = c.last_id == c.id ? c.run_n + 1 : 1;
                c.last_id = c.id;
            } else if (!(c.presumed && c.id == c.last_id)) {
                c.last_id.clear();       // a burst nobody (or someone else, unread) sent
                c.run_n = 0;
            }
            if (!c.last_id.empty()) {
                c.last_freq = sg.freq_hz;
                c.last_ctcss = sg.ctcss_hz;
                c.last_db = sg.level_db;
                c.last_end = e;
            }
            if (!c.id.empty()) {
                if (c.att_seg == 0 || c.att_seg == sg.id) {
                    if (c.att_seg == sg.id) send(c, c.att_to, e - SEG_EDGE_S, sg.bw_hz, true);
                    c.att_seg = 0;
                    c.presumed = false;
                    id_off(c, e);
                }
            }
        }
        if (presume_) presume(c, ci.segs.back(), now);
    }

    // the next burst: the same transmitter as the last, when that is safe
    void presume(ChanState& c, const Segment& sg, double now) {
        if (!sg.open || !sg.settled || sg.cause != SEG_UP || sg.burst == c.seen_burst || !c.id.empty()) return;
        const double a = t_of(sg.a_abs);
        if (c.last_id.empty() || a - c.last_end > PRESUME_GAP_S) {
            c.seen_burst = sg.burst;
            return;
        }
        // the sub-tone measured (or the burst old enough that there is none)
        if (sg.ctcss_hz <= 0 && c.last_ctcss > 0 && now - a < PRESUME_WAIT_S) return;
        c.seen_burst = sg.burst;
        auto xt = txs_.find(c.last_id);
        bool ok = xt != txs_.end() && !xt->second.on_air;
        ok = ok && std::fabs(sg.freq_hz - c.last_freq) <= PRESUME_HZ;
        ok = ok && std::fabs(sg.level_db - c.last_db) <= PRESUME_DB;
        // a sub-tone on both, the same: two foxes without one, alike in carrier
        // and level, taking turns gave the second one's tune the first one's
        // bearing (83 packets, 44 deg off)
        ok = ok && sg.ctcss_hz > 0 && c.last_ctcss > 0 && std::fabs(sg.ctcss_hz - c.last_ctcss) <= PRESUME_CTCSS_HZ;
        ok = ok && c.run_n >= PRESUME_BURSTS;
        for (const auto& [id, x] : txs_)
            if (id != c.last_id && std::fabs(x.freq - sg.freq_hz) <= PRESUME_SEP_HZ) ok = false;
        for (const auto& [k, o] : chans_)
            if (k != c.chan && !o.id.empty() && std::fabs(o.freq - sg.freq_hz) <= PRESUME_SEP_HZ) ok = false;
        if (debug_)
            host.log(fmt("[%8.3f] ", a) + fmt("ch%.0f burst ", c.chan) + (ok ? "presumed " : "not presumed ") + c.last_id +
                     fmt(" (%+.1f Hz", sg.freq_hz - c.last_freq) + fmt(" %+.1f dB", sg.level_db - c.last_db) +
                     fmt(" run %.0f", c.run_n) + fmt(", sub-tone %.1f", sg.ctcss_hz) +
                     fmt(" / %.1f)", c.last_ctcss));
        if (!ok) return;
        const std::string id = c.last_id;
        set_id(c, id, xt->second.fox >= 0, a);
        if (c.id != id) return;
        c.presumed = true;
        c.att_seg = sg.id;
        c.att_to = a + SEG_EDGE_S;
    }

    // a provisional name's segment: what a confirmed one would reach back to
    // (up to e, where its packets start), for when it is confirmed
    void keep_prov(const ChanState& c, const Segment& sg, double a, double word_a, double e) {
        const double from = seg_from(c, sg, a, word_a, true);
        if (e - from < 0.01) return;
        auto& v = txs_[c.id].prov;
        v.push_back({from, e, c.freq, clear_bw(c, sg.bw_hz > 0 ? sg.bw_hz : 12000)});
        if (v.size() > 8) v.erase(v.begin());
    }
    // a name confirmed: its provisional segments' earlier parts the host still keeps
    void send_prov(const std::string& id) {
        auto it = txs_.find(id);
        if (it == txs_.end() || it->second.prov.empty()) return;
        Transmitter& x = it->second;
        const double back = host.time() - host.stream_reach_s();
        for (const auto& pr : x.prov) {
            const double a0 = std::max(pr.a, back);
            if (pr.e - a0 < 0.01) continue;
            if (debug_) host.log(fmt("[%8.3f] ", a0) + id + fmt(" confirmed: its first sighting's segment back to %.3f", a0));
            host.valid(a0, pr.e);
            for (double a = a0; a < pr.e - 0.01; a += PACKET_S)
                unsent(x, a, std::min(pr.e, a + PACKET_S), [&](double p0, double p1) {
                    kp::Talker t;
                    t.id = id;
                    t.label = x.label;
                    t.start_s = p0;
                    t.end_s = p1;
                    t.packet = true;
                    t.freq_hz = pr.freq;
                    t.bw_hz = pr.bw;
                    t.avg_s = avg_s_;
                    t.keep_s = keep_s_;
                    host.talker(t);
                    x.packets++;
                    mark_sent(x, p0, p1);
                });
        }
        x.prov.clear();
        prune_sent(x);
    }

    // whole-carrier packets [a, e) (host time), back to back, no older than
    // the host keeps: whole PACKET_S pieces, the rest once the segment is over
    void send(ChanState& c, double a, double e, double bw, bool last = false) {
        if (c.id.empty()) return;
        a = std::max(a, host.time() - host.stream_reach_s());
        if (!last) e = a + std::floor((e - a) / PACKET_S) * PACKET_S;
        if (e - a < 0.01) {
            if (last) c.att_to = std::max(c.att_to, e);
            return;
        }
        Transmitter& x = txs_[c.id];
        host.valid(a, e);
        auto one = [&](double p0, double p1) {
            kp::Talker t;
            t.id = c.id;
            t.label = x.label;
            t.start_s = p0;
            t.end_s = p1;
            t.packet = true;
            t.freq_hz = c.freq;
            t.bw_hz = clear_bw(c, bw > 0 ? bw : 12000);
            t.avg_s = avg_s_;
            t.keep_s = keep_s_;
            host.talker(t);
            x.packets++;
            mark_sent(x, p0, p1);
        };
        for (; a < e - 0.01; a += PACKET_S) unsent(x, a, std::min(e, a + PACKET_S), one);   // less what was sent
        prune_sent(x);
        c.att_to = std::max(c.att_to, e);
        c.id_last_e = std::max(c.id_last_e, e);
        x.last_t = std::max(x.last_t, e);
    }

    // the packets' band: the carrier's width, but clear of every other
    // channel's carrier by CLEAR_HZ (an A2A beacon 5.5 kHz from an FM fox sat
    // inside its 12 kHz and pulled its bearing 1 deg)
    double clear_bw(const ChanState& c, double bw) const {
        double half = bw / 2;
        for (const auto& kv : chans_)
            if (&kv.second != &c) half = std::min(half, std::fabs(kv.second.freq - c.freq) - CLEAR_HZ);
        return std::max(2 * half, CLEAR_MIN_HZ);
    }

    // a mark's samples, less half the detector's lengthening at each end and a margin
    void mark_span(const ChanReport& r, const ChanState& c, const Mark& m, double* ta, double* te) const {
        const double unit_s = std::max(0.02, c.wpm > 0 ? 1.2 / c.wpm : 0.1);
        const double margin = 0.004 + std::max(0.1 * unit_s, 0.5 * c.bias_s);
        *ta = t_tick(r, m.a) + margin;
        *te = t_tick(r, m.e) - margin;
    }

    void on_mark(const ChanReport& r, ChanState& c, const Mark& m) {
        if (whole(c)) return;            // its whole carrier gives its bearing
        if (c.id.empty() || c.suspended) {
            // not anyone's yet: kept, the word it belongs to may name its transmitter
            if (m.fit) {
                double ta, te;
                mark_span(r, c, m, &ta, &te);
                if (te - ta >= 0.015) c.pending.push_back({ta, te, m.src});
                const double keep = std::max(PENDING_MIN_S, host.stream_reach_s());
                while (!c.pending.empty() && c.pending.front().te < te - keep) c.pending.pop_front();
            }
            return;
        }
        // the same transmitter's level
        if (c.lvl_init && std::fabs(m.level_db - c.lvl) > LEVEL_JUMP_DB) {
            if (c.ardf) {
                c.suspended = true;
            } else {
                id_off(c, c.id_last_e);
            }
            return;
        }
        bool use = m.fit;
        if (c.ardf) {
            if (c.pat.empty()) return;
            const Token& tk = c.pat[c.pos];
            const int cls = m.gap_before == GAP_START ? GAP_WORD : m.gap_before;
            if (m.el != tk.el || cls != tk.cls) {
                c.suspended = true;      // until a word confirms the code again
                return;
            }
            c.pos = (c.pos + 1) % c.pat.size();
        }
        if (!use) return;
        c.lvl = c.lvl_init ? 0.85f * c.lvl + 0.15f * m.level_db : m.level_db;
        c.lvl_init = true;
        double ta, te;
        mark_span(r, c, m, &ta, &te);
        if (te - ta < 0.015) return;
        emit(c, ta, te, m.src);
    }

    // a mark of c's transmitter: valid frame + DoA packets on its carrier
    void emit(ChanState& c, double ta, double te, int src) {
        c.id_last_e = std::max(c.id_last_e, te);
        // no older than the host keeps (a channel started from the backlog reads marks seconds old)
        ta = std::max(ta, host.time() - host.stream_reach_s());
        if (te - ta < 0.015) return;
        Transmitter& x = txs_[c.id];
        x.last_t = std::max(x.last_t, te);
        host.valid(ta, te);
        double bw = 200;
        if (src == SRC_FM) {
            bw = 12000;                  // the FM signal's whole channel
        } else if (src == SRC_SB) {
            for (const auto& ci : rx_.channels())
                if (ci.chan == c.chan && ci.tone_hz > 0) bw = 2 * ci.tone_hz + 400;
        }
        auto one = [&](double p0, double p1) {
            kp::Talker t;
            t.id = c.id;
            t.label = x.label;
            t.start_s = p0;
            t.end_s = p1;
            t.packet = true;
            t.freq_hz = c.freq;
            t.bw_hz = bw;
            t.avg_s = avg_s_;
            t.keep_s = keep_s_;
            host.talker(t);
            x.packets++;
            mark_sent(x, p0, p1);
        };
        for (double a = ta; a < te - 0.01; a += 0.24) unsent(x, a, std::min(te, a + 0.24), one);
        prune_sent(x);
    }

    void mark_sent(Transmitter& x, double p0, double p1) {
        x.sent.insert(std::lower_bound(x.sent.begin(), x.sent.end(), std::make_pair(p0, p1)), {p0, p1});
    }
    void prune_sent(Transmitter& x) {
        const double old = host.time() - host.stream_reach_s() - 1;   // no packet can start before it
        while (!x.sent.empty() && x.sent.front().second < old) x.sent.pop_front();
        while (x.sent.size() > 4096) x.sent.pop_front();
    }

    // [a, e) less the samples a packet of the transmitter already holds:
    // fn(p0, p1) for each piece left (>= 10 ms; found first - fn adds to x.sent)
    template <class F>
    void unsent(const Transmitter& x, double a, double e, F&& fn) const {
        std::vector<std::pair<double, double>> left;
        double p0 = a;
        for (const auto& [m0, m1] : x.sent) {
            if (m1 <= p0) continue;
            if (m0 >= e) break;
            if (m0 - p0 >= 0.01) left.emplace_back(p0, m0);
            p0 = std::max(p0, m1);
        }
        if (e - p0 >= 0.01) left.emplace_back(p0, e);
        for (const auto& [l0, l1] : left) fn(l0, l1);
    }

    // the keying's clarity on a channel now (its levels' contrast)
    double strength(int chan) const {
        for (const auto& ci : rx_.channels())
            if (ci.chan == chan && ci.src >= 0) return ci.lv[ci.src].contrast;
        return 0;
    }

    // the marks of the word that just named c's transmitter (from its start)
    // that are recent enough for the host's DoA (a repeater IDs once: these
    // are all the marks it gets)
    void flush_pending(ChanState& c, double word_start) {
        const double back = host.time() - host.stream_reach_s();
        for (const auto& p : c.pending)
            if (p.ta >= word_start - 0.05 && p.te >= back) emit(c, std::max(p.ta, back), p.te, p.src);
        c.pending.clear();
    }

    void set_id(ChanState& c, const std::string& id, bool ardf, double t_start) {
        // one channel per transmitter: the one holding it keeps it unless this
        // one hears it clearly better (a strong fox leaks into a channel a few
        // hundred Hz away) - then it moves over without going off the air
        bool handover = false;
        for (auto& [k, o] : chans_) {
            if (k == c.chan || o.id != id) continue;
            if (strength(c.chan) < strength(k) + HANDOVER_DB) return;
            o.id.clear();
            o.suspended = false;
            handover = true;
        }
        if (!c.id.empty()) id_off(c, c.id_last_e);
        c.ids_tx++;
        c.id = id;
        c.ardf = ardf;
        c.pat = ardf ? pattern_of(id) : std::vector<Token>{};
        c.pos = 0;
        c.suspended = false;
        c.lvl_init = false;
        c.id_last_e = t_start;
        const bool fresh = txs_.find(id) == txs_.end();
        Transmitter& x = txs_[id];
        x.id = id;
        x.freq = c.freq;
        // its level as the channel keys it now (its emission was taken here
        // too: that mutant, removing it, changed no run of the kit's quick set
        // and no scene - deleted; the once-a-second facts give it)
        for (const auto& ci : rx_.channels())
            if (ci.chan == c.chan && ci.src >= 0 && ci.lv[ci.src].ok) x.snr = ci.lv[ci.src].contrast;
        if (const ArdfCode* a = ardf ? ardf_code(id) : nullptr) {
            x.fox = a->fox;
            x.label = a->label;
        } else {
            x.fox = -1;
            x.label = "CW " + mhz(c.freq);
        }
        if (fresh) x.first_t = t_start;
        if (fresh) x.ctcss = chan_ctcss(c);
        x.table_t = -1e9;
        if (handover && x.on_air) return;
        x.on_air = true;
        x.on_start = t_start;
        x.transmissions++;
        x.starts.push_back(t_start);
        while (x.starts.size() > 12) x.starts.pop_front();
        std::string what = x.fox >= 0 ? " (" + x.label + ")" : "";
        host.event(id + what + " on the air - " + mhz(c.freq) + (std::isfinite(host.rf_hz()) ? " MHz" : ""), 0.0);
    }

    // this channel lets its transmitter go: off the air unless another channel has it
    void id_off(ChanState& c, double at) {
        const std::string id = c.id;
        c.id.clear();
        c.suspended = false;
        auto it = txs_.find(id);
        if (it == txs_.end()) return;
        for (const auto& [k, o] : chans_)
            if (o.id == id) return;
        Transmitter& x = it->second;
        if (!x.on_air) return;
        x.on_air = false;
        const double d = std::max(0.0, at - x.on_start);
        x.durs.push_back(d);
        while (x.durs.size() > 12) x.durs.pop_front();
        x.table_t = -1e9;
        std::string what = x.fox >= 0 ? " (" + x.label + ")" : "";
        host.event(x.id + what + " off the air after " + fmt("%.0f s", d), 0.0);
    }

    void flush_line(ChanState& c) {
        // text of transmissions that aren't an ARDF code repeated
        std::string l = c.line;
        c.line.clear();
        const double fit = c.n_line > 0 ? c.fit_line / c.n_line : 0;
        c.fit_line = 0;
        c.n_line = 0;
        while (!l.empty() && l.back() == ' ') l.pop_back();
        // a line of nothing but transmitters' IDs: they have their own events;
        // and a line with one real word (3+ letters) among fragments: an ID
        // sent once and not confirmed (a misread callsign), no text
        {
            std::string rest, wd;
            int words3 = 0;
            for (size_t i = 0; i <= l.size(); i++) {
                if (i < l.size() && l[i] != ' ') {
                    wd += l[i];
                    continue;
                }
                if (!wd.empty() && txs_.find(wd) == txs_.end()) rest += wd + " ";
                if (wd.size() >= 3) words3++;
                wd.clear();
            }
            if (rest.empty() || words3 < 2) return;
        }
        // only a transmission that is Morse throughout (voice, pulse trains and
        // noise make short "words" of E, T, I ... with no rhythm)
        if (l.empty() || c.good_words_tx == 0 || c.ardf || !morse_like(c, Word()) ||
            10 * c.clean_words_tx < 6 * c.words_n_tx)
            return;
        host.event("CW " + mhz(c.freq) + ": " + kp::printable(l) + fmt(" (fit %.0f %%)", 100 * fit), 600);
    }

    // a transmission that is Morse text throughout, with this word: its marks
    // and gaps fit the 1 / 3 / 7 units, several letters, and a good share of
    // them mix dots and dashes (A, D, K, N, R, V ...) - a pulse train of one
    // length, however regular, only makes E I S H 5 / T M O 0
    static bool morse_like(const ChanState& c, const Word& w) {
        int mixed = c.mixed_tx, letters = c.nletters_tx;
        std::string distinct = c.letters_tx;
        if (w.elements) {
            letters += static_cast<int>(w.text.size());
            mixed += mixed_letters(w.text);
            for (char ch : w.text)
                if (distinct.find(ch) == std::string::npos) distinct += ch;
        }
        const double n = c.n_tx + w.elements, fit = c.fit_tx + w.quality * w.elements;
        return n >= 20 && fit >= 0.85 * n && letters >= 4 && distinct.size() >= 4 && 10 * mixed >= 3 * letters;
    }

    static int mixed_letters(const std::string& text) {
        int m = 0;
        for (char ch : text) {
            const char* c = morse_code(ch);
            if (c && std::strchr(c, '.') && std::strchr(c, '-')) m++;
        }
        return m;
    }

    // --- facts, table, the ARDF cycle -----------------------------------------
    // a transmitter's repetition period (s), NAN = unknown
    static double period_of(const Transmitter& x) {
        std::vector<double> d;
        for (size_t i = 1; i < x.starts.size(); i++) {
            const double v = x.starts[i] - x.starts[i - 1];
            if (v >= 8 && v <= 3600) d.push_back(v);
        }
        if (d.empty()) return NAN;
        // the shortest that repeats (a missed transmission doubles a step)
        std::sort(d.begin(), d.end());
        std::vector<double> base;
        for (double v : d)
            if (v <= 1.3 * d.front()) base.push_back(v);
        return median(base);
    }

    struct Cycle {
        bool ok = false;
        double slot = 0, period = 0;
        const Transmitter* anchor = nullptr;
        std::string kind;
    };

    // the ARDF foxes' cycle: the slot from foxes heard in turn (or their own
    // on-air time), the period from a fox heard twice (else 5 slots)
    Cycle ardf_cycle() const {
        Cycle cy;
        std::vector<const Transmitter*> fx;
        for (const auto& [k, x] : txs_)
            if (x.fox >= 1 && x.fox <= 5 && !x.starts.empty()) fx.push_back(&x);
        if (fx.empty()) return cy;
        std::vector<double> slots, periods;
        for (const auto* a : fx)
            for (const auto* b : fx) {
                if (b->fox <= a->fox) continue;
                const double d = b->starts.back() - a->starts.back();
                const double s = d / (b->fox - a->fox);
                if (d > 0 && s >= 5 && s <= 400) slots.push_back(s);
            }
        for (const auto* a : fx) {
            const double p = period_of(*a);
            if (std::isfinite(p)) periods.push_back(p);
            if (slots.empty())
                for (double d : a->durs)
                    if (d > 4) slots.push_back(d);
        }
        double slot = median(slots);
        if (!std::isfinite(slot)) return cy;
        if (std::fabs(slot - 60) <= 8) slot = 60;
        else if (std::fabs(slot - 12) <= 3) slot = 12;
        double period = median(periods);
        if (!std::isfinite(period)) period = 5 * slot;
        cy.ok = true;
        cy.slot = slot;
        cy.period = period;
        cy.kind = slot == 60 && std::fabs(period - 300) < 20 ? "classic" : slot == 12 && std::fabs(period - 60) < 6 ? "sprint" : "";
        const Transmitter* an = fx.front();
        for (const auto* a : fx)
            if (a->starts.back() > an->starts.back()) an = a;
        cy.anchor = an;
        return cy;
    }

    // the cycle says this fox's slot is running (a sprint slot holds three
    // words: the first may be lost to a moving channel, the last cut off -
    // one clean word of the fox that is due names it)
    bool due_now(int fox, double t) const {
        if (fox < 1 || fox > 5) return false;
        const Cycle cy = ardf_cycle();
        if (!cy.ok || cy.kind.empty()) return false;
        Transmitter tmp;
        tmp.fox = fox;
        const Transmitter* x = &tmp;
        for (const auto& [id, o] : txs_)
            if (o.fox == fox) x = &o;
        const double d = next_due(*x, cy, t);
        return std::isfinite(d) && d <= t + 2;
    }

    // when a fox is next due (host time), NAN = unknown
    double next_due(const Transmitter& x, const Cycle& cy, double now) const {
        double p = period_of(x);
        double ref = x.starts.empty() ? NAN : x.starts.back();
        if (x.fox >= 1 && x.fox <= 5 && cy.ok) {
            if (!std::isfinite(p)) p = cy.period;
            const double r2 = cy.anchor->starts.back() + (x.fox - cy.anchor->fox) * cy.slot;
            if (!std::isfinite(ref) || r2 > ref) ref = r2;
        }
        if (!std::isfinite(p) || !std::isfinite(ref) || p <= 0) return NAN;
        // the slot that started last, if it is still running (due, not heard yet), else the next
        double slot = cy.ok && x.fox >= 1 && x.fox <= 5 ? cy.slot : median(std::vector<double>(x.durs.begin(), x.durs.end()));
        if (!std::isfinite(slot)) slot = 0;
        double t = ref;
        if (t < now) t += std::floor((now - t) / p) * p;
        if (now - t >= slot) t += p;
        return t;
    }

    static std::string due_text(double t, double now) { return t <= now ? "due now" : "in " + mmss(t - now); }

    void update(double now) {
        const auto chans = rx_.channels();
        // the channels: frequency, emission, speed, level, live text
        std::vector<std::string> keep;
        for (const auto& ci : chans) {
            ChanState& c = chans_[ci.chan];
            if (debug_) {
                std::string d = fmt("[%8.3f] ", now) + fmt("ch%.0f ", ci.chan) + fmt("%+.1f Hz", ci.freq_hz) +
                                fmt(" tone %.0f", ci.tone_hz) + fmt(" src %.0f", ci.src);
                for (int s = 0; s < NSRC; s++)
                    d += std::string(" | ") + "CTFS"[s] + fmt(" ok%.0f", ci.lv[s].ok) + fmt(" hi %.1f", ci.lv[s].hi) +
                         fmt(" C %.1f", ci.lv[s].contrast) + fmt(" p %.2f", ci.lv[s].p_on) + fmt(" sd %.1f", ci.lv[s].sd_hi) +
                         fmt(" m %.0f", ci.lv[s].marks) + fmt(" d' %.1f", ci.lv[s].dprime);
                host.log(d);
            }
            c.freq = ci.freq_hz;
            c.src = ci.src;
            const std::string kf = "Carrier " + std::to_string(ci.chan);
            std::string v = mhz(ci.freq_hz) + (std::isfinite(host.rf_hz()) ? " MHz" : "");
            const std::string m = mode_of(ci);
            if (!m.empty()) v += ", " + m;
            if (ci.wpm > 0) v += fmt(", %.0f WPM", ci.wpm);
            if (ci.src >= 0 && ci.lv[ci.src].ok) v += fmt(", S/N %.0f dB", ci.lv[ci.src].contrast);
            v += ci.keying ? ", keying" : (now - t_of(ci.last_key_abs) < 60 && ci.last_key_abs >= 0 ? ", pause" : ", idle");
            if (!c.id.empty()) v += " - " + c.id;
            fact(kf, v);
            keep.push_back(kf);
            const std::string kt = "Text " + std::to_string(ci.chan);
            if (!c.text.empty() || !c.partial.empty()) {
                fact(kt, kp::printable(c.text + c.partial));
                keep.push_back(kt);
            }
            // the timing as measured - what a false decode gives away first
            const std::string km = "Timing " + std::to_string(ci.chan);
            if (c.last.unit_ticks > 0) {
                const Word& w = c.last;
                std::string t = fmt("dot %.0f ms", w.unit_ticks * TICK_S * 1000) +
                                fmt(" (%.1f WPM)", 1.2 / (w.unit_ticks * TICK_S));
                if (w.dash_u > 0) t += fmt(", dash %.1f", w.dash_u);
                t += ", gaps";
                t += w.intra_u > 0 ? fmt(" %.1f", w.intra_u) : std::string(" -");
                t += w.char_u > 0 ? fmt(" / %.1f", w.char_u) : std::string(" / -");
                t += w.word_u > 0 ? fmt(" / %.1f", w.word_u) : std::string(" / -");
                t += " dots (1 / 3 / 7 by the book)";
                t += fmt(", fit %.0f %%", 100 * w.quality) + fmt(", S/N %.0f dB", w.contrast) + fmt(", d' %.1f", w.dprime);
                fact(km, t);
                keep.push_back(km);
            }
            for (auto& [id, x] : txs_)
                if (id == c.id) {
                    x.mode = m;
                    x.tone = ci.tone_hz;
                    x.freq = ci.freq_hz;
                    if (ci.src >= 0 && ci.lv[ci.src].ok) x.snr = ci.lv[ci.src].contrast;
                }
        }
        for (auto it = facts_.begin(); it != facts_.end();) {
            const bool chanfact = it->rfind("Carrier ", 0) == 0 || it->rfind("Text ", 0) == 0 || it->rfind("Timing ", 0) == 0;
            if (chanfact && std::find(keep.begin(), keep.end(), *it) == keep.end()) {
                host.fact(*it, "");
                it = facts_.erase(it);
            } else {
                ++it;
            }
        }
        fact("Carriers", std::to_string(chans.size()));
        // the VFO as the plugin sees it; a narrow one cuts an MCW tone's sidebands
        const double pb = rx_.passband_hz();
        if (pb > 0) {
            std::string v = pb >= SEARCH_HZ - 1 ? std::string("+-12 kHz or wider") : fmt("+-%.1f kHz", pb / 1000);
            if (pb < 1300)
                v += " - narrow: keyed carriers (A1A) decode; an MCW tone (A2A, FM) needs 2 x the tone + 0.5 kHz "
                     "(a 1 kHz tone: 2.5 kHz)";
            fact("VFO", v);
        }
        // the state of channels the receiver dropped, transmitters not heard for the keep time
        for (auto it = chans_.begin(); it != chans_.end();) {
            bool live = false;
            for (const auto& ci : chans) live |= ci.chan == it->first;
            if (live) {
                ++it;
                continue;
            }
            if (!it->second.id.empty()) id_off(it->second, it->second.id_last_e);
            it = chans_.erase(it);
        }
        for (auto it = txs_.begin(); it != txs_.end();) {
            if (!it->second.on_air && now - it->second.last_t > keep_s_) {
                host.table_remove(it->first);
                it = txs_.erase(it);
            } else {
                ++it;
            }
        }
        // the ARDF cycle
        const Cycle cy = ardf_cycle();
        if (cy.ok) {
            std::string v = (cy.kind.empty() ? std::string("") : cy.kind + ", ") + fmt("%.0f s per fox", cy.slot) + ", cycle " + mmss(cy.period);
            std::string on, nxt;
            double best = 1e300;
            for (const auto& [id, x] : txs_) {
                if (x.fox < 1 || x.fox > 5) continue;
                if (x.on_air) on += (on.empty() ? "" : ", ") + id;
            }
            for (int f = 1; f <= 5; f++) {
                // every fox of the cycle, also one not heard yet
                Transmitter tmp;
                tmp.fox = f;
                const Transmitter* x = &tmp;
                for (const auto& [id, t] : txs_)
                    if (t.fox == f) x = &t;
                if (x->on_air) continue;
                const double d = next_due(*x, cy, now);
                if (std::isfinite(d) && d - now < best) {
                    best = d - now;
                    nxt = ARDF[f - 1].code + std::string(" ") + due_text(d, now);
                }
            }
            if (!on.empty()) v += "; on the air: " + on;
            if (!nxt.empty()) v += "; next: " + nxt;
            fact("ARDF", v);
        }
        // the table: one row per transmitter
        for (auto& [id, x] : txs_) {
            if (!x.on_air && now - x.table_t < 1.0) continue;
            if (x.on_air && now - x.table_t < 1.0) continue;
            x.table_t = now;
            const double p = period_of(x);
            const double nd = next_due(x, cy, now);
            const double durm = median(std::vector<double>(x.durs.begin(), x.durs.end()));
            std::string onair = x.on_air ? "on " + mmss(now - x.on_start) : (std::isfinite(durm) ? mmss(durm) : "");
            std::string kind = x.fox >= 0 ? x.label : "Callsign";
            const double pp = std::isfinite(p) ? p : (x.fox >= 1 && x.fox <= 5 && cy.ok ? cy.period : NAN);
            host.table_row(id, {id, kind, mhz(x.freq), x.mode, x.wpm > 0 ? fmt("%.0f", x.wpm) : "",
                                std::isfinite(x.snr) ? fmt("%.0f", x.snr) : "",
                                x.fits.empty() ? "" : fmt("%.0f", 100 * median(std::vector<double>(x.fits.begin(), x.fits.end()))),
                                onair,
                                std::isfinite(pp) ? mmss(pp) : "",
                                x.on_air ? "now" : (std::isfinite(nd) ? due_text(nd, now) : "")});
            std::vector<std::pair<std::string, std::string>> det;
            det.push_back({"Transmitter", x.fox >= 0 ? x.label + " (ARDF code " + id + ")" : "callsign " + id});
            if (!x.callsign.empty()) det.push_back({"Callsign", x.callsign});
            det.push_back({"Frequency", mhz(x.freq) + (std::isfinite(host.rf_hz()) ? " MHz" : "")});
            if (!x.mode.empty()) det.push_back({"Emission", x.mode});
            det.push_back({"Transmissions", fmt("%.0f", x.transmissions)});
            if (std::isfinite(durm)) det.push_back({"On the air", mmss(durm) + " each"});
            if (std::isfinite(p)) det.push_back({"Repeats every", mmss(p)});
            det.push_back({"DoA packets", fmt("%.0f", x.packets) + (x.whole ? " (its whole carrier)" : " (its own marks)")});
            det.push_back({"First heard", mmss(now - x.first_t) + " ago"});
            host.table_detail(id, det);
        }
    }
};

}  // namespace

KRAKEN_PLUGIN(MorseDecoder, {.id = "morse",
                             .name = "Morse code / ARDF foxes (CW, MCW)",
                             .category = "Amateur radio",
                             .description = "Morse code from every keyed carrier (A1A) or keyed AF tone (A2A / MCW on AM "
                                            "or FM) in the VFO, 3 - 50 WPM, the speed found by itself. ARDF transmitters "
                                            "are named by their IARU codes - MOE, MOI, MOS, MOH, MO5 (foxes 1 - 5), MO (finish "
                                            "beacon), S (spectator) - with their on-air times, cycle (classic 5 x 60 s, "
                                            "sprint 5 x 12 s) and when each is due next; other transmitters by the callsign "
                                            "they send. A DoA per transmitter from its own marks, an FM transmitter's (one "
                                            "carrier, also under a strong CTCSS sub-tone) from its whole carrier",
                             .version = "1.0",
                             .sample_rate = FS,
                             .min_vfo_rate = 1000,
                             .author = "KrakenSDR",
                             .options = {{"mod", "Keying", "auto",
                                          "auto=Auto|carrier=Keyed carrier (A1A)|tone=Keyed tone (A2A / MCW)",
                                          "What carries the Morse: Auto picks per carrier - the carrier switched on "
                                          "and off (A1A, also A2A with the carrier keyed), or an AF tone keyed on a "
                                          "carrier that stays on (A2A, FM MCW)"},
                                         {"tone", "Tone (Hz)", "",  "",
                                          "The AF tone of an MCW signal (A2A / FM), 250 - 2700 Hz - empty: found by "
                                          "itself. Set it when a voice or a second tone confuses the search"},
                                         {"passband", "Passband", "12000",
                                          "12000=+-12 kHz|5000=+-5 kHz|2000=+-2 kHz|1000=+-1 kHz|500=+-500 Hz|200=+-200 Hz|100=+-100 Hz",
                                          "Only carriers this close to the VFO centre are decoded: narrow it to one "
                                          "transmitter and its neighbours are ignored"},
                                         {"gate", "Signal gate", "0", "0=Auto|8=8 dB|12=12 dB|16=16 dB|20=20 dB|30=30 dB",
                                          "The S/N (the key's on and off levels apart) a signal needs before it is "
                                          "decoded at all. Auto takes any clearly keyed signal; raise it when noise or "
                                          "fading makes text"},
                                         {"doa_avg", "DoA per transmitter", "10", "3=3 seconds|10=10 seconds|30=30 seconds|60=1 minute",
                                          "How long each transmitter's marks are averaged for its bearing"},
                                         {"fm_bearing", "FM bearing", "carrier", "carrier=Whole carrier|presume=Whole carrier + next bursts|marks=Marks only",
                                          "An FM transmitter's bearing: from its whole carrier (from carrier-up - up "
                                          "to ~28 s back, as long as the receiver keeps the stream -, through its "
                                          "tune, to carrier-down - once its ID named it); + next bursts: also its next bursts from carrier-up when they match its "
                                          "carrier, level and sub-tone (two alike foxes taking turns get mixed up); or "
                                          "only from its Morse marks"},
                                         {"keep_h", "Keep transmitters", "6", "1=1 hour|6=6 hours|24=24 hours",
                                          "How long a transmitter stays listed (table, DF list) after it was last heard"}},
                             .manual_only = true,
                             .talkers = true,
                             .squelch_hold_s = 2.5})
