#include "rx.hpp"

#include "kraken_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace morse {

namespace {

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

// vertex offset of a parabola through three points (-0.5 .. 0.5)
double parabolic(double a, double b, double c) {
    const double d = a - 2 * b + c;
    if (d >= 0) return 0;
    return std::clamp(0.5 * (a - c) / d, -0.5, 0.5);
}

double db(double p) { return 10.0 * std::log10(p + 1e-30); }

constexpr double UMIN = 6;           // ticks: 24 ms (50 WPM)
constexpr double UMAX = 75;          // 300 ms (4 WPM)
constexpr double FIND_DB = 10;       // a carrier over the finder's noise (7.8 Hz bins)
constexpr double NARROW_DB = 8;      // ... and over its neighbourhood 60 - 125 Hz away
constexpr double MIN_CONTRAST_DB = 4;
constexpr double MIN_DPRIME = 4.5;   // the two levels' distance over their spread
constexpr double MAX_RANGE_DB = 60;  // levels further under the peak count as that
constexpr int MIN_MARKS = 3;         // marks in the 4 s window for a keyed observable
constexpr double MAX_MARK_S = 2.0;
constexpr double CHAN_IDLE_S = 30 * 60;
constexpr double REPLACE_IDLE_S = 30;
constexpr int64_t REPLAY_TICKS = 750;  // 3 s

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
    runs_.clear();
    next_ = 0;
    unit_ = bias_ = prior_ = 0;
    gap_next_ = GAP_START;
    flushed_char_ = flushed_word_ = false;
    char_.clear();
    word_.clear();
    word_code_.clear();
    word_fit_ = word_n_ = word_unknown_ = 0;
}

void MorseStream::restart() {
    const double p = prior_;
    reset();
    prior_ = p;
}

void MorseStream::push(bool key, int64_t t, MorseEvents& ev) {
    if (curlen_ == 0) {
        // the first tick: a mark already in progress is cut - it starts no transmission
        cur_ = key;
        cur_a_ = t;
        curlen_ = 1;
        return;
    } else if (key == cur_) {
        curlen_++;
        if (!cur_ && in_tx_) ongoing_gap(ev);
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
        tx_a_ = t;
        last_mark_e_ = t;
        runs_.clear();
        next_ = 0;
        unit_ = bias_ = 0;
        wcut_ = prior_wcut_ > 5 ? prior_wcut_ : 5;
        gap_next_ = GAP_START;
        char_.clear();
        word_.clear();
        word_code_.clear();
        word_fit_ = word_n_ = word_unknown_ = 0;
        flushed_char_ = flushed_word_ = false;
        ev.tx_start = true;
        ev.tx_start_at = t;
    }
}

void MorseStream::add_run(const Run& r, MorseEvents& ev) {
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
    if (r.on) estimate();
    for (; next_ < runs_.size(); next_++) decode_run(runs_[next_], ev);
}

// the dot length u and the detector's mark lengthening b (ticks) from the
// last runs: dot = u + b, dash = 3u + b, gap inside a letter = u - b
bool MorseStream::estimate() {
    const size_t from = runs_.size() > 48 ? runs_.size() - 48 : 0;
    std::vector<double> m, g;
    for (size_t i = from; i < runs_.size(); i++) {
        if (runs_[i].on) {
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
        bool dashes;
        if (gi > 0)
            dashes = mm >= 2.45 * gi;
        else if (prior_ > 0)
            dashes = mm >= 2 * prior_;
        else
            dashes = mm * TICK_S >= 0.2;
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
        else if (lg.front() >= 5.5) cut = wcut_ > 5 ? wcut_ : 5;   // all one kind, longer than standard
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
        if (word_.empty() && char_.empty()) word_a_ = r.a;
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
        ev.marks.push_back(mk);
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
    // Farnsworth sender's 3.7 s word gap at 20/5 WPM is not the end)
    const double end_ticks = std::max({2.0 / TICK_S, 12 * (unit_ > 0 ? unit_ : prior_), 1.6 * wcut_ * unit_,
                                       3.5 * (char_ticks_ > 0 ? char_ticks_ : prior_char_)});
    if (unit_ <= 0) {
        // a short transmission: decode what there is once it is over
        if (curlen_ >= std::max({2.0 / TICK_S, 12 * prior_, 3.5 * prior_char_})) {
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
    ev.chars += c ? c : "?";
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
    w.quality = word_n_ ? static_cast<double>(word_fit_) / word_n_ : 0;
    w.elements = word_n_;
    w.unknown = word_unknown_;
    w.unit_ticks = unit_;
    w.bias_ticks = bias_;
    w.dash_u = t_dash_;
    w.intra_u = t_intra_;
    w.char_u = t_char_;
    w.word_u = t_word_;
    ev.words.push_back(w);
    ev.chars += ' ';
    word_.clear();
    word_code_.clear();
    word_fit_ = word_n_ = word_unknown_ = 0;
}

void MorseStream::end_tx(MorseEvents& ev) {
    if (unit_ > 0) flush_word(ev);
    ev.tx_end = true;
    ev.tx_a = tx_a_;
    ev.tx_e = last_mark_e_;
    in_tx_ = false;
    if (unit_ > 0) prior_ = unit_;
    if (char_ticks_ > 0) prior_char_ = char_ticks_;
    if (wcut_ > 5) prior_wcut_ = wcut_;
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
// Channel
// =============================================================================
class Channel {
public:
    Channel(int serial, double f, double start_abs) : serial_(serial), start_abs_(start_abs) {
        taps_ = kp::fir_lowpass(NTAPS, 8000.0f, static_cast<float>(FS));
        hist_.assign(2 * NTAPS, kp::cf(0, 0));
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
        set_tone(0);
        set_fm_tone(0);
        dtaps_ = kp::fir_lowpass(NDT, 5000.0f, static_cast<float>(FS2));
        dhist_.assign(2 * NDT, kp::cf(0, 0));
        wtaps_ = kp::fir_lowpass(NW, 125.0f, static_cast<float>(FS2));
        for (auto& r : wr_) r.assign(2 * NW, kp::cf(0, 0));
    }
    ~Channel() {
        kfft_destroy_plan(splan_);
        kfft_free(sbuf_);
        kfft_free(sout_);
    }

    int serial() const { return serial_; }
    double freq() const { return fc_; }
    double tone() const { return src_ == SRC_FM ? fm_tone_hz_ : tone_hz_; }
    double tone_any() const { return tone_hz_ > 0 ? tone_hz_ : fm_tone_hz_; }
    double am_tone() const { return tone_hz_; }
    // the user's AF tone (0 = search) and S/N gate (dB, 0 = automatic)
    void set_user(double tone, double gate, double passband) {
        gate_db_ = gate;
        // the highest tone whose sidebands are inside the input's passband
        tone_max_ = passband > 0 ? std::clamp(passband - std::fabs(fc_) - 30, 0.0, TONE_HI_HZ) : TONE_HI_HZ;
        if (tone > 0 && (std::fabs(tone - tone_hz_) > 0.5 || std::fabs(tone - fm_tone_hz_) > 0.5)) {
            set_tone(tone);
            set_fm_tone(tone);
        }
        fixed_tone_ = tone;
    }
    void seed_tones(double am, double fm) {
        if (am > 0) set_tone(am);
        if (fm > 0) set_fm_tone(fm);
    }
    double fm_tone() const { return fm_tone_hz_; }
    double last_seen_abs = 0;        // the finder saw its carrier
    double last_key_abs = -1;        // a keyed observable
    double created_abs = 0;
    int away = 0;                    // finder spectra without its carrier where another one is near
    int side = 0;                    // finder spectra with its line a sideband of another carrier
    bool shadow = false;             // ... for long: its key stays up
    int pick = PICK_AUTO;
    MorseEvents ev;

    bool in_tx() const { return ms_.in_tx(); }
    int src() const { return src_; }
    int smoothing_ticks() const { return var_ >= 0 ? VC[var_] + VS[var_] - 1 : 0; }
    // the best variant's levels of an observable
    const Levels& levels(int s) const { return lv_[s][best_var_[s]]; }
    double unit_ticks() const { return ms_.unit_ticks() > 0 ? ms_.unit_ticks() : ms_.prior_unit_ticks(); }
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
    int serial_;
    double start_abs_;
    double fc_ = 0;
    std::complex<double> ph_{1, 0}, step_{1, 0};
    std::vector<float> taps_;
    std::vector<kp::cf> hist_;
    int hpos_ = 0, dcount_ = 0;
    // tick sums: carrier, the two AM sidebands, the discriminator's tone
    kp::cf sc_{0, 0}, su_{0, 0}, sl_{0, 0}, sf_{0, 0};
    kp::cf cref_{0, 0};              // the carrier's phase reference
    std::complex<float> ru_{1, 0}, rl_{1, 0}, stu_{1, 0}, stl_{1, 0}, rf_{1, 0}, stf_{1, 0};
    kp::cf zprev_{0, 0};
    static constexpr int NDT = 31;
    static constexpr int NW = 3 * TICK;   // the observables' low-pass
    std::vector<float> wtaps_;
    std::vector<kp::cf> wr_[4];
    int wpos_ = 0;
    std::vector<float> dtaps_;
    std::vector<kp::cf> dhist_;
    int dpos_ = 0;
    int tn_ = 0;
    int64_t t_ = 0;                  // ticks so far
    int64_t tstart_[NSRC] = {};      // the first tick of each observable's levels
    // levels: per observable and smoothing variant
    kp::cf cring_[NSRC][2][32] = {};
    kp::cf csum_[NSRC][2][NVAR] = {};
    float pring_[NSRC][NVAR][16] = {};
    double psum_[NSRC][NVAR] = {};
    std::vector<float> wdb_[NSRC][NVAR];
    Levels lv_[NSRC][NVAR];
    int best_var_[NSRC] = {};
    int src_ = -1, var_ = -1;
    bool raw_ = false, deb_ = false, was_ok_ = false;
    int deb_n_ = 0, G_ = 2;
    int64_t last_d_ = -1;
    MorseStream ms_;
    // spectra: the channel's (carrier AFC, AM tone) and the discriminator's (FM tone)
    kfft_complex* sbuf_ = nullptr;
    kfft_complex* sout_ = nullptr;
    kfft_plan splan_ = nullptr;
    std::vector<float> swin_, savg_, favg_;
    std::vector<kp::cf> sraw_;
    std::vector<float> fraw_;
    int nspec_ = 0;
    double tone_hz_ = 0, tone_cand_ = 0;
    int tone_cand_n_ = 0;
    double fm_tone_hz_ = 0, fm_cand_ = 0;
    double fixed_tone_ = 0, gate_db_ = 0, tone_max_ = TONE_HI_HZ;
    int fm_cand_n_ = 0;

    void set_tone(double f) {
        if (tone_hz_ <= 0 && f > 0) tstart_[SRC_TONE] = tstart_[SRC_SB] = t_;   // their levels start now
        tone_hz_ = f;
        stu_ = std::polar(1.0f, static_cast<float>(-2.0 * M_PI * f / FS2));
        stl_ = std::conj(stu_);
    }
    void set_fm_tone(double f) {
        if (fm_tone_hz_ <= 0 && f > 0) tstart_[SRC_FM] = t_;
        fm_tone_hz_ = f;
        stf_ = std::polar(1.0f, static_cast<float>(-2.0 * M_PI * f / FS2));
    }

    void sample(kp::cf z) {
        // the discriminator: Hz of the instantaneous frequency, +-FS2 / 2
        // the discriminator, behind its own +-4.5 kHz filter (a neighbour
        // further out must not capture it)
        dhist_[dpos_] = z;
        dhist_[dpos_ + NDT] = z;
        dpos_ = (dpos_ + 1) % NDT;
        kp::cf zf(0, 0);
        {
            const kp::cf* h = &dhist_[dpos_];
            float re = 0, im = 0;
            for (int k = 0; k < NDT; k++) {
                re += dtaps_[k] * h[k].real();
                im += dtaps_[k] * h[k].imag();
            }
            zf = kp::cf(re, im);
        }
        const float d = std::arg(zf * std::conj(zprev_));
        zprev_ = zf;
        // the four paths into their rings (the tick's low-pass reads them)
        wr_[0][wpos_] = wr_[0][wpos_ + NW] = z;
        wr_[1][wpos_] = wr_[1][wpos_ + NW] = z * ru_;
        wr_[2][wpos_] = wr_[2][wpos_ + NW] = z * rl_;
        wr_[3][wpos_] = wr_[3][wpos_ + NW] = d * rf_;
        wpos_ = (wpos_ + 1) % NW;
        ru_ *= stu_;
        rl_ *= stl_;
        rf_ *= stf_;
        sraw_.push_back(z);
        fraw_.push_back(d);
        if (static_cast<int>(sraw_.size()) == NS) spectrum();
        if (++tn_ == TICK) {
            tn_ = 0;
            ru_ /= std::abs(ru_);
            rl_ /= std::abs(rl_);
            rf_ /= std::abs(rf_);
            // each path low-passed to +-125 Hz (Blackman, 3 ticks): a carrier
            // a few hundred Hz away - the next fox - stays out (> 70 dB down
            // past ~360 Hz; a plain sum over the tick let it in at -25 dB)
            kp::cf o[4];
            for (int j = 0; j < 4; j++) {
                const kp::cf* h = &wr_[j][wpos_];
                float re = 0, im = 0;
                for (int k = 0; k < NW; k++) {
                    re += wtaps_[k] * h[k].real();
                    im += wtaps_[k] * h[k].imag();
                }
                o[j] = kp::cf(re, im) * static_cast<float>(TICK);
            }
            sc_ = o[0];
            su_ = o[1];
            sl_ = o[2];
            sf_ = o[3];
            // AM detected coherently: the sidebands against the carrier's phase
            // (~20 ms average): U e^-jt + conj(L e^-jt) = m |C| e^jphi - twice
            // the amplitude of one sideband, the noise of two
            cref_ += 0.2f * (sc_ - cref_);
            const float cm = std::abs(cref_);
            const kp::cf cr = cm > 0 ? cref_ / cm : kp::cf(1, 0);
            const kp::cf am = (su_ * std::conj(cr) + std::conj(sl_) * cr) * 0.70710678f;
            const kp::cf zero(0, 0);
            const kp::cf v[NSRC][2] = {
                {sc_, zero},
                {tone_hz_ > 0 ? am : zero, zero},
                {fm_tone_hz_ > 0 ? sf_ : zero, zero},
                {tone_hz_ > 0 ? su_ : zero, tone_hz_ > 0 ? sl_ : zero},
            };
            sc_ = su_ = sl_ = sf_ = kp::cf(0, 0);
            tick(v);
        }
    }

    // a tick's sums -> each variant's level: coherent over VC ticks (running
    // complex sums), then the power averaged over VS of them
    void tick(const kp::cf (*v)[2]) {
        const size_t w = static_cast<size_t>(t_ % WIN_TICKS);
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
                wdb_[s][q][w] = static_cast<float>(db(ps / S));
            }
            for (int k = 0; k < nst; k++) cring_[s][k][s32] = v[s][k];
        }
        t_++;
        if (t_ % STATS_TICKS == 0) stats();
        const int64_t d = t_ - 1 - LA_TICKS;
        if (d < 0) return;
        decide(d);
    }

    // the key at level index d -> debounce -> the Morse stream
    void decide(int64_t d) {
        bool key = false;
        if (!shadow && src_ >= 0 && var_ >= 0 && lv_[src_][var_].ok && d >= tstart_[src_]) {
            const Levels& L = lv_[src_][var_];
            const float v = wdb_[src_][var_][static_cast<size_t>(d % WIN_TICKS)];
            key = raw_ ? v > L.lo + 0.42 * L.contrast : v > L.lo + 0.58 * L.contrast;
            last_key_abs = tick_origin() + static_cast<double>(d) * TICK * DEC;
        }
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
        ms_.push(deb_, d - (G_ - 1), ev);
        last_d_ = d;
    }

    // the key observable just became valid on an idle channel: the last
    // seconds decided again with its levels (a transmission's first marks
    // came before the levels knew there was a signal)
    void replay() {
        if (last_d_ < 0) return;
        const int64_t from = std::max({tstart_[src_], last_d_ - REPLAY_TICKS, t_ - WIN_TICKS + 1, int64_t(0)});
        ms_.restart();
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

    // the two levels of a window (Otsu's threshold)
    Levels levels_of(const std::vector<float>& v, int64_t have, double min_dprime) const {
        Levels L;
        float vmin = 1e9f, vmax = -1e9f;
        for (int64_t i = 0; i < have; i++) {
            const float x = v[static_cast<size_t>((t_ - 1 - i) % WIN_TICKS)];
            vmin = std::min(vmin, x);
            vmax = std::max(vmax, x);
        }
        // no receiver has more than ~60 dB in 125 Hz: a key-up of exactly nothing (a noise-free
        // test file) would put the middle 150 dB down
        vmin = std::max(vmin, vmax - static_cast<float>(MAX_RANGE_DB));
        if (vmax - vmin < MIN_CONTRAST_DB) return L;
        const int NB = std::min(240, static_cast<int>((vmax - vmin) / 0.25f) + 1);
        const float bw = (vmax - vmin) / NB + 1e-6f;
        double hn[240] = {}, hs[240] = {}, hq[240] = {};
        for (int64_t i = 0; i < have; i++) {
            const float x = std::max(vmin, v[static_cast<size_t>((t_ - 1 - i) % WIN_TICKS)]);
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
        for (int64_t i = have - 1; i >= 0; i--) {
            if (v[static_cast<size_t>((t_ - 1 - i) % WIN_TICKS)] > thr) {
                run++;
            } else if (run) {
                marks += run >= 2;
                longest = std::max(longest, run);
                run = 0;
            }
        }
        longest = std::max(longest, run);
        L.marks = marks;
        L.ok = L.contrast >= std::max(MIN_CONTRAST_DB, gate_db_) && L.dprime >= min_dprime && L.p_on >= 0.03 && L.p_on <= 0.97 &&
               marks >= MIN_MARKS && longest * TICK_S <= MAX_MARK_S;
        return L;
    }

    void stats() {
        for (int s = 0; s < NSRC; s++) {
            const int64_t have = std::min<int64_t>(t_ - tstart_[s], WIN_TICKS);
            const bool avail = have >= 100 && ((s != SRC_TONE && s != SRC_SB) || tone_hz_ > 0) && (s != SRC_FM || fm_tone_hz_ > 0);
            // the shortest smoothing nearly as clear as the clearest: longer
            // smoothing always narrows the levels, but smears the marks of
            // fast keying (not more than half a dot)
            const double u = unit_ticks();
            double top = 0;
            for (int v = 0; v < NVAR; v++) {
                // the observable in use stays valid down to a lower clarity (no switching back and forth)
                lv_[s][v] = avail ? levels_of(wdb_[s][v], have, s == src_ && v == var_ ? 0.75 * MIN_DPRIME : MIN_DPRIME) : Levels();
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
        if (tone_hz_ > 0) {
            const int64_t have = std::min<int64_t>(t_ - tstart_[SRC_SB], WIN_TICKS);
            if (have >= 100) {
                double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
                for (int64_t i = 0; i < have; i++) {
                    const size_t k = static_cast<size_t>((t_ - 1 - i) % WIN_TICKS);
                    const double x = wdb_[SRC_CARRIER][1][k], y = wdb_[SRC_SB][1][k];
                    sx += x, sy += y, sxx += x * x, syy += y * y, sxy += x * y;
                }
                const double n = static_cast<double>(have);
                const double cxy = sxy / n - sx * sy / n / n;
                const double vx = sxx / n - sx * sx / n / n, vy = syy / n - sy * sy / n / n;
                const double r = vx > 0 && vy > 0 ? cxy / std::sqrt(vx * vy) : 0;
                if (r < -0.2)
                    for (int v = 0; v < NVAR; v++) lv_[SRC_CARRIER][v].ok = false;
                // the discriminator's tone keyed by someone else (it follows the
                // strongest signal in its band): not with this carrier's sidebands
                if (fm_tone_hz_ > 0 && t_ - tstart_[SRC_FM] >= 100) {
                    const int64_t h2 = std::min(have, t_ - tstart_[SRC_FM]);
                    double ax = 0, ay = 0, axx = 0, ayy = 0, axy = 0;
                    for (int64_t i = 0; i < h2; i++) {
                        const size_t k = static_cast<size_t>((t_ - 1 - i) % WIN_TICKS);
                        const double x = wdb_[SRC_FM][1][k], y = wdb_[SRC_SB][1][k];
                        ax += x, ay += y, axx += x * x, ayy += y * y, axy += x * y;
                    }
                    const double m = static_cast<double>(h2);
                    const double c2 = axy / m - ax * ay / m / m;
                    const double v1 = axx / m - ax * ax / m / m, v2 = ayy / m - ay * ay / m / m;
                    const double r2 = v1 > 0 && v2 > 0 ? c2 / std::sqrt(v1 * v2) : 0;
                    if (r2 < 0.2)
                        for (int v = 0; v < NVAR; v++) lv_[SRC_FM][v].ok = false;
                }
            }
        }
        // the observable (and smoothing) to key on: the clearest two levels
        int ws = src_, wv = var_;
        const bool cur_ok = src_ >= 0 && var_ >= 0 && lv_[src_][var_].ok;
        auto allowed = [&](int s) {
            return pick == PICK_AUTO || (pick == PICK_CARRIER && s == SRC_CARRIER) || (pick == PICK_TONE && s != SRC_CARRIER);
        };
        if (!cur_ok || !ms_.in_tx()) {
            int bs = -1, bvv = -1;
            for (int s = 0; s < NSRC; s++) {
                if (!allowed(s)) continue;
                const int v = best_var_[s];
                if (!lv_[s][v].ok) continue;
                if (bs < 0 || lv_[s][v].dprime > lv_[bs][bvv].dprime) bs = s, bvv = v;
            }
            if (bs >= 0 && (!cur_ok || !allowed(src_) || lv_[bs][bvv].dprime > 1.2 * lv_[src_][var_].dprime)) {
                ws = bs;
                wv = bvv;
            }
            if (!allowed(ws)) ws = -1;
        }
        if (ws != src_ || wv != var_) {
            src_ = ws;
            var_ = wv;
            raw_ = deb_ = false;
            deb_n_ = 0;
        }
        const bool ok_now = src_ >= 0 && var_ >= 0 && lv_[src_][var_].ok;
        if (!ms_.in_tx()) {
            const double u = unit_ticks();
            // a blip shorter than a fifth of a dot or half the smoothing is noise
            const int span = var_ >= 0 ? VC[var_] + VS[var_] - 1 : 2;
            G_ = std::clamp(static_cast<int>(std::lround(std::max(u / 5, span / 2.0))), 2, 10);
        }
        if (ok_now && !was_ok_ && !ms_.in_tx()) replay();
        was_ok_ = ok_now;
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
        for (int i = 0; i < NS; i++) {
            const float p = sout_[i][0] * sout_[i][0] + sout_[i][1] * sout_[i][1];
            savg_[i] += a * (p - savg_[i]);
        }
        for (int i = 0; i < NS; i++) {
            sbuf_[i][0] = fraw_[i] * swin_[i];
            sbuf_[i][1] = 0;
        }
        fraw_.clear();
        kfft_execute(splan_);
        for (int i = 0; i < NS; i++) {
            const float p = sout_[i][0] * sout_[i][0] + sout_[i][1] * sout_[i][1];
            favg_[i] += a * (p - favg_[i]);
        }
        nspec_++;
        if (nspec_ < 6) return;
        auto P = [&](int k) { return savg_[static_cast<size_t>((k % NS + NS) % NS)]; };
        const int KP = static_cast<int>(6000 / SBIN_HZ);
        std::vector<float> tmp;
        tmp.reserve(2 * KP + 1);
        for (int k = -KP; k <= KP; k++) tmp.push_back(P(k));
        const float noise = median_f(tmp) + 1e-30f;
        // carrier AFC: the strongest line within +-150 Hz
        int kc = 0;
        for (int k = -10; k <= 10; k++)
            if (P(k) > P(kc)) kc = k;
        if (P(kc) >= noise * 10 && std::abs(kc) < 10) {
            const double d = parabolic(db(P(kc - 1)), db(P(kc)), db(P(kc + 1)));
            const double df = (kc + d) * SBIN_HZ;
            if (std::fabs(df) > 2) set_freq(fc_ + 0.25 * df);
        }
        const int k0 = static_cast<int>(std::ceil(TONE_LO_HZ / SBIN_HZ));
        const int k1 = static_cast<int>(tone_max_ / SBIN_HZ);
        // the AM tone
        {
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
                track(tone_hz_, tone_cand_, tone_cand_n_, (bk + d) * SBIN_HZ, false);
            }
        }
        // the FM tone: a line in the discriminator's spectrum
        {
            auto F = [&](int k) { return favg_[static_cast<size_t>(k)]; };
            const int kf1 = static_cast<int>(6000 / SBIN_HZ);
            std::vector<float> t2;
            for (int k = k0; k <= kf1; k++) t2.push_back(F(k));
            const float fn = median_f(t2) + 1e-30f;
            int bk = 0;
            float bv = 0;
            for (int k = k0; k <= k1; k++) {
                const float v = F(k);
                if (v < fn * 10 || v < F(k - 1) || v < F(k + 1)) continue;
                float around = 0;
                for (int j = 6; j <= 10; j++) around += F(k + j) + F(k - j);
                around /= 10;
                if (v < 4 * around) continue;
                if (v > bv) {
                    bv = v;
                    bk = k;
                }
            }
            if (bk > 0) {
                const double d = parabolic(db(F(bk - 1)), db(F(bk)), db(F(bk + 1)));
                track(fm_tone_hz_, fm_cand_, fm_cand_n_, (bk + d) * SBIN_HZ, true);
            }
        }
    }

    // a tone's frequency, followed slowly; a different one only when it stays
    void track(double& cur, double& cand, int& n, double f, bool fm) {
        if (fixed_tone_ > 0) return;   // the user's tone
        if (!fm && fm_tone_hz_ > 0) {
            // FM: its sideband pairs at k x the tone; the odd ones are opposite
            // in sign (J_-k = -J_k) and cancel in the coherent AM detector - a
            // switch to one (2400 Hz of an 800 Hz tone) dropped the key in dashes
            const double k = f / fm_tone_hz_;
            const long kr = std::lround(k);
            if (kr >= 1 && std::fabs(k - kr) < 0.04 && kr % 2 == 1 && cur > 0) return;
        }
        if (cur <= 0) {
            fm ? set_fm_tone(f) : set_tone(f);
        } else if (std::fabs(f - cur) < 30) {
            fm ? set_fm_tone(0.8 * cur + 0.2 * f) : set_tone(0.8 * cur + 0.2 * f);
            n = 0;
        } else if (std::fabs(f - cand) < 30) {
            if (++n >= 6) {
                fm ? set_fm_tone(f) : set_tone(f);
                n = 0;
            }
        } else {
            cand = f;
            n = 1;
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
        const double u = c->unit_ticks();
        i.wpm = u > 0 ? 1.2 / (u * TICK_S) : 0;
        i.keying = c->in_tx();
        i.last_key_abs = c->last_key_abs;
        v.push_back(i);
    }
    return v;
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
            w.contrast = c->src() >= 0 ? c->levels(c->src()).contrast : 0;
        }
        r.ev = std::move(e);
        e = MorseEvents();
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
    std::vector<float> bmed(nb), tmp(BLK);
    for (int b = 0; b < nb; b++) {
        for (int j = 0; j < BLK; j++) tmp[j] = P(-KS + b * BLK + j);
        bmed[b] = median_f(tmp);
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
        const int c0 = nb / 2 - 1, c1 = nb / 2;
        const float ref = std::min(bmed[c0], bmed[c1]) * 0.1f;
        int lo = c0, hi = c1;
        while (lo > 0 && bmed[lo - 1] >= ref) lo--;
        while (hi < nb - 1 && bmed[hi + 1] >= ref) hi++;
        double pb = std::min((c0 - lo + 1), (hi - c1 + 1)) * BLK * BIN_HZ;
        // no noise to measure (a noise-free test file): the whole input
        float top_b = 0;
        for (int k = -KS; k <= KS; k++) top_b = std::max(top_b, P(k));
        if (std::min(bmed[c0], bmed[c1]) < top_b * 1e-6f) pb = SEARCH_HZ;
        passband_hz_ = passband_hz_ > 0 ? 0.8 * passband_hz_ + 0.2 * pb : pb;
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
        float around = 0;
        for (int j = 8; j <= 16; j++) around += P(k - j) + P(k + j);
        around /= 18;
        if (p < around * std::pow(10.0f, static_cast<float>(NARROW_DB / 10))) continue;
        const double d = parabolic(db(P(k - 1)), db(p), db(P(k + 1)));
        lines.push_back({(k + d) * BIN_HZ, p});
    }
    std::sort(lines.begin(), lines.end(), [](const Line& x, const Line& y) { return x.p > y.p; });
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
    struct Centre { double f; float p; int votes; bool line; std::vector<double> d; float lp = 0; };
    std::vector<Centre> cen;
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
            const double d = std::fabs(l.f - s.f);
            if (d < MIN_SEP_HZ && !virt) side = true;
            else if (d <= 8000 && !virt && power_at(2 * s.f - l.f) >= 0.25f * l.p) side = true;
        }
        for (const Line& c : carriers)
            if (std::fabs(c.f - l.f) < MIN_SEP_HZ) side = true;
        // one sideband of a channel's carrier alone (its pair below the threshold, or cut by the VFO's edge)
        // - unless the line has sidebands of its own: another transmitter's carrier
        for (const auto& c : chans_) {
            const double t = c->tone_any();
            if (t <= 0 || side || votes_at(l.f) > 0) continue;
            const double d = std::fabs(l.f - c->freq());
            for (int k = 1; k <= 3; k++)
                if (std::fabs(d - k * t) <= 25) side = true;
        }
        if (!side) carriers.push_back(l);
    }
    const double now = static_cast<double>(n_in_);
    // channels: their carrier still there, or another one near them now
    for (auto& c : chans_) {
        const Line* own = nullptr;
        const Line* near = nullptr;
        for (const Line& l : lines) {
            const double d = std::fabs(l.f - c->freq());
            if (d <= 40 && !own) own = &l;
            if (d < MIN_SEP_HZ && !near) near = &l;
        }
        // a channel that turned out to sit on a sideband - another
        // transmitter's, now - stops keying (that one gets its own channel),
        // and goes once its transmission is over
        if (own && sideband(static_cast<size_t>(own - lines.data()))) {
            if (++c->side >= 4) {
                c->shadow = true;
                if (!c->in_tx()) c->last_seen_abs = c->last_key_abs = c->created_abs = -1e18;
            }
            continue;
        }
        c->side = 0;
        c->shadow = false;
        if (own) {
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
    auto c = std::make_unique<Channel>(next_serial_++, f, now - static_cast<double>(nb));
    c->created_abs = now;
    c->last_seen_abs = now;
    c->pick = pick_;
    c->seed_tones(am_tone, fm_tone);
    c->set_user(tone_hz_, gate_db_, passband_hz_);
    const size_t L = backlog_.size();
    std::vector<kp::cf> tmp(nb);
    for (size_t k = 0; k < nb; k++) tmp[k] = backlog_[(backlog_pos_ + L - nb + k) % L];
    c->process(tmp.data(), nb);
    return c;
}

}  // namespace morse
