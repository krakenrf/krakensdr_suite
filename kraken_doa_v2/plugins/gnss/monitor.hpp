#pragma once

// The band monitor: what is in the 2.4 MHz around L1 besides the satellites
// (which are ~20 dB under the receiver's noise and invisible here).
//
// Every 0.25 s of input:
// - power against the receiver's own noise floor (learned: follows a lower
//   level at once, a higher one only while the antennas say it is noise)
// - the antennas' covariance: receiver noise is independent per antenna, one
//   transmitter isn't - its eigenvalues give the interference-to-noise ratio
//   J/N of each source without any learned floor, and its main eigenvector
//   its direction (a talker with that covariance: its bearing on the 📡 DF
//   panel, its heat map while driving)
// - the spectrum (1024 bins, 2.3 kHz): narrowband lines (CW / narrowband
//   jammers), each with its own covariance from every antenna's FFT bins
// - the envelope's spectrum: a swept (chirp) jammer - the "personal privacy
//   device" type - passes through the band once per sweep: pulses at the
//   sweep rate; the instantaneous frequency inside them ramps (chirp) or
//   doesn't (pulsed)
// - amplitude statistics (kurtosis: 2 for noise, ~1 for a CW, more for
//   pulses) and ADC clipping (over 5 %: saturated, the J/N readings capped)
// - where the band holds DME / TACAN replies (962-1213 MHz: NavIC L5): their
//   pulse pairs, each station by its carrier with its own covariance
// Interference above the noise turns on the power-inversion weights (the
// array's nulls on the jammers) for the tracking.

#include "gnss.hpp"
#include "kraken_fft.hpp"
#include "kraken_plugin.hpp"

#include <complex>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace gnss {

using cf = std::complex<float>;
using cd = std::complex<double>;
struct Band;   // signals.hpp

struct Line {
    double f_hz = 0;      // centre, Hz at baseband
    double bw_hz = 0;     // width
    double jn_db = 0;     // its power against the band's noise power
    double peak_db = 0;   // its peak bin over the floor bin
    std::vector<cd> cov;  // m x m from every antenna's bins (m >= 2)
    std::string id;
};

struct Interference {
    bool valid = false;        // an evaluation exists
    bool cal = false;          // the last block was calibration noise
    double power_db = 0;       // band power over the learned floor
    double coh_jn_db = -99;    // the strongest coherent source's J/N (antennas >= 2), dB
    int m = 0;                 // the antennas it was evaluated with (coh_jn_db is measured only at 2+)
    int sources = 0;           // eigenvalues clearly above the noise
    double kurt = 2;           // E|x|^4 / (E|x|^2)^2
    double clip = 0;           // fraction of clipped samples
    double env_ratio = 0;      // envelope spectrum peak / median
    double env_f_hz = 0;       // its frequency (sweep / pulse rate)
    double env_line = 0;       // its strongest line over its own neighbourhood (Hann; periodic pulses: ENV_LINE)
    double sweep_mhz_us = 0;   // chirp rate inside the pulses (MHz / us), 0 = none seen
    double flatness = 1;       // spectral flatness (1 = white)
    std::vector<Line> lines;
    std::string kind;          // "" none, "CW", "narrowband", "swept (chirp)", "pulsed", "wideband noise", "in-band signal",
                               // DME_KIND
    double jn_db = -99;        // the interference's J/N overall (dB)
    // DME / TACAN ground replies (pulse pairs 12 / 30 us apart) - only where the VFO's band
    // overlaps their 962-1213 MHz (NavIC L5: 89X / 90X): aeronautical, not a jammer, the kind
    // DME_KIND (its J/N the average power's: their duty cycle is ~2 %); 0 pairs = none seen
    int dme_pairs = 0;
    char dme_mode = 0;         // 'X' / 'Y'
    double dme_rate = 0, dme_peak_db = 0;   // pairs / s, the strongest pulse over the mean power
    double dme_f_hz = 0;       // the strongest station's carrier (Hz at baseband): its spectrum's line there is the
                               // DME's, not a CW
    struct Dme {
        double f_hz = 0;       // a station's carrier (its pulses' own frequency, Hz at baseband)
        double mhz = 0;        // its channel: the reply frequency, whole MHz (1176 = 89X)
        int pulses = 0;
        std::vector<cd> cov;   // m x m from its pulses' cores, every antenna (its bearing)
    };
    std::vector<Dme> dmes;     // the stations, most pulses first (two channels in the band: 89X + 90X)
    bool saturated = false;    // clip > SATURATED: J/N readings are lower bounds (capped at JN_MAX)
    std::vector<cd> cov;       // m x m per sample (the latest evaluation)
};
constexpr const char* DME_KIND = "pulsed (DME/TACAN)";
constexpr double JN_MAX = 60;           // dB: an ADC full of one signal reads more (a covariance without noise)
constexpr double SATURATED = 0.05;      // samples at the ADC's rails: the receiver is saturated

class Monitor {
public:
    Monitor();
    ~Monitor();
    Monitor(const Monitor&) = delete;
    Monitor& operator=(const Monitor&) = delete;
    void reset();
    // the VFO's RF (NAN = L1): which band the texts name, whether DME pulses can be in it
    void set_rf(double rf_hz) { rf_ = rf_hz; }
    // the VFO's 2.4 MHz overlaps the DME / TACAN replies' 962-1213 MHz (NavIC L5's holds 89X / 90X)
    bool dme_band() const { return std::isfinite(rf_) && rf_ + FS / 2 > 961.5e6 && rf_ - FS / 2 < 1213.5e6; }
    // "GPS band" on L1 (and an unknown RF; with other systems searched there the systems:
    // set_systems), else the band the VFO is on ("NavIC L5 band", "GLONASS window k -2..+1")
    std::string band_name() const;
    // the L1 band's systems as the texts name it ("GPS / Galileo / BeiDou B1C / QZSS / SBAS";
    // "" = GPS + SBAS alone: "GPS band" as the GPS receiver said)
    void set_systems(const std::string& s) { sys_label_ = s; }
    // a block of every antenna (abs = the receiver's sample position of x[k][0])
    void feed(const cf* const* x, int m, size_t n, bool cal, double t, uint64_t abs);
    const Interference& state() const { return st_; }
    // the narrowband interference to notch (Hz at baseband): lines that matter
    std::vector<double> notch_freqs() const;
    std::vector<std::pair<std::string, std::string>> facts(int m) const;
    std::vector<kp::Talker> talkers();
    bool plot_due();
    kp::Plot plot() const;
    std::vector<std::string> events;
    // the time (Host time) the interference began, -1 = none
    double since() const { return since_; }
    bool jammed() const { return !st_.kind.empty() && st_.jn_db >= 10; }
    // counts the band's steps up with no satellite tracked before (BLIND_*: an antenna appearing or
    // coming back): the receiver's searches start over at each (decoder.cpp, Receiver::search_again)
    int searches_again() const { return search_again_; }
    // ... and waiting for the searches on such a step now (states 4 / 5)
    bool step_waits() const { return step_st_ == 4 || step_st_ == 5; }
    // the tracked signals' C/N0 now (an id per signal, dB-Hz; Host time t): one antenna's power
    // step is interference only with the C/N0 loss its J/N implies - without it the receiver's
    // gain changed (the plugin isn't told), and the floor is learned anew (GAIN_* in monitor.cpp)
    void sky(double t, const std::vector<std::pair<int, double>>& cn0);
    // the band's power stepped up with the tracked signals' C/N0 UP together, by more than the band's
    // step (CN0_RISE_DB in monitor.cpp): neither a gain change nor interference - more signal in the
    // band, a stronger copy of every signal (Spoof's "rise" sign); never learned as the gain. on while the band stays up;
    // t its finding (Host time), db the signals' median rise, band_db the band's step, n the signals
    struct Rise {
        bool on = false;
        double t = -1, db = 0, band_db = 0;
        int n = 0;
    };
    const Rise& rise() const { return rise_; }

private:
    static constexpr int NF = 1024;          // spectrum FFT
    static constexpr int NE = 8192;          // envelope FFT
    static constexpr double EVAL_S = 0.25;
    int m_ = 0;
    kfft_plan fft_ = nullptr, efft_ = nullptr;
    kfft_complex *fin_ = nullptr, *fout_ = nullptr, *eout_ = nullptr;
    float* ein_ = nullptr;
    std::vector<float> win_;
    // accumulators of the current evaluation window
    std::vector<double> psd_;               // averaged over antennas and frames
    int frames_ = 0;
    std::vector<cd> R_;                     // every 4th sample
    double rn_ = 0;
    double p2_ = 0, p4_ = 0, np_ = 0, clipn_ = 0;
    std::vector<double> envs_;              // envelope power spectra, summed
    std::vector<double> envh_;              // ... of Hann-windowed segments
    std::vector<double> bpow_;              // the window's 100 us blocks' power (BLK)
    double bacc_ = 0;
    size_t bcnt_ = 0;
    std::vector<float> ewin_;
    int env_n_ = 0;
    std::vector<float> ebuf_;               // envelope samples being collected
    std::vector<cf> xbuf_[8];               // the last NF samples of each antenna (spectrum frames)
    size_t fill_ = 0, since_frame_ = 0;
    std::vector<cf> pulse_;                 // samples of antenna 0 for the chirp-rate check
    double sweep_acc_ = 0, sweep_w_ = 0;
    // DME / TACAN pulse pairs among the strong pulses (absolute sample of the last two peaks)
    uint64_t dme_last_ = 0, dme_prev_ = 0;
    int dme_pulses_ = 0, dme_x_ = 0, dme_y_ = 0;
    double dme_peak_ = 0, dme_since_ = -1, dme_seen_ = -1;
    struct DmePulse {
        double f = 0;                       // its carrier (its core's phase steps)
        std::vector<cd> R;                  // its core's m x m
    };
    std::vector<DmePulse> dme_p_;           // this window's strong short pulses
    double rf_ = NAN;
    std::string sys_label_;
    // the band the VFO is on (nullptr: none / L1 by an unknown RF); a GLONASS window's FDMA
    // channels (k lo..hi whose carriers are within 0.9 MHz of the centre)
    const Band* band() const;
    bool glo_window(int* lo, int* hi) const;
    uint64_t win_samples_ = 0;
    double t_win_ = 0;
    uint64_t abs_end_ = 0;
    // line covariances (bins chosen at the last evaluation)
    std::vector<int> line_bins_;
    std::vector<std::vector<cd>> line_R_;
    // learned state
    double floor_ = -1;                     // band power of the receiver's noise
    bool have_floor_ = false;
    Interference st_;
    std::vector<cd> rcov_;
    double since_ = -1, last_seen_ = -1;
    struct Held {
        double f = 0, last = 0;
    };
    std::vector<Held> held_;   // lines kept notched for a while after they were last seen
    std::string last_kind_, kind_cand_;
    int kind_n_ = 0;
    double kurt_floor_ = -1;   // the quiet band's kurtosis (learned; < 0 = not yet)
    int start_n_ = 0;          // evaluations in a row with a kind (START_N)
    // the power step check (sky()): the C/N0 samples of the last seconds; the kind's run - its
    // first evaluation, its windows' power; the check's state: 0 none, 1 hidden while it is
    // decided, 2 decided (shown as before), 3 the slow check (hidden); its reference (per signal, before the run)
    std::deque<std::pair<double, std::vector<std::pair<int, double>>>> sky_;
    double run_t0_ = -1;
    std::vector<double> run_pm_;
    struct Shape {
        double t, kurt, flat, duty, line;
    };
    std::vector<Shape> run_shape_;   // the run's windows' shape (GAIN_SHAPE: a gain change moves none)
    std::deque<Shape> shape_ref_;    // ... and the windows' before it (SHAPE_REF)
    int step_st_ = 0;
    double step_t_ = -1;
    std::vector<std::pair<int, double>> step_ref_;
    std::vector<std::pair<int, double>> slow_ref_;   // the slow check's reference (state 3: GAIN_SLOW_*)
    // the rise (CN0_RISE_*): the evaluations' band power (absolute, dB; the last RISE_HIST_S), the
    // power before the finding, the gain check's per-signal reference for it
    std::deque<std::pair<double, double>> pw_hist_;
    double rise_bref_ = 0;        // the band's power (absolute, dB) the finding's step is over
    double rise_bref_run_ = 1e9;  // the band's power before the gain check's run (absolute, dB)
    std::vector<std::pair<int, double>> rise_ref_;
    Rise rise_;
    // each signal's reference (its mean over [t1 - RISE_MEAN_S, t1], at least its median over
    // [t1 - RISE_HIST_S, t1]; signals under GAIN_CN0_LOW left out) and the median rise over it of now's
    // values (-99 under RISE_MIN_N signals; *n their number)
    std::vector<std::pair<int, double>> rise_ref_at(double t1) const;
    static double rise_of(const std::vector<std::pair<int, double>>& ref, const std::vector<std::pair<int, double>>& now, int* n = nullptr);
    std::vector<std::pair<int, double>> sky_mean(double lo, double hi) const;
    void rise_found(double db, double band_db, int n, double bref);
    int relearns_ = 0;
    // the antenna gone (ANT_*): each evaluation's floor (dB) and tracked signals (the last
    // RISE_HIST_S); dead_: the floor fell DEAD_DB with every signal lost - the signals' levels and the
    // band's shape before the fall
    struct FloorAt {
        double t, floor_db;
        size_t n;
    };
    std::deque<FloorAt> fl_hist_;
    bool dead_ = false;
    double dead_t_ = -1;          // the last time the signals were tracked on the antenna's floor
    std::vector<std::pair<int, double>> dead_ref_;
    std::deque<Shape> dead_shape_;
    // the antenna appearing (BLIND_*): the first sky() and the last one with a signal (Host time);
    // the run began with nothing tracked for BLIND_PRE_S; while a step waits for the searches its
    // band step (dB) and seconds so far (NAN: none waiting - the Interference row's text)
    double sky_t0_ = -1, last_trk_t_ = -1;
    bool run_blind_ = false;
    double wait_db_ = NAN, wait_s_ = 0;
    bool wait_lost_ = false;
    int search_again_ = 0;   // (the satellites were tracked, then lost with the antenna: state 4)
    // the latest signals since the run began: n at BLIND_CN0+, and their power's share of the band's
    // step (dB; BLIND_SIG_DB): 1 BLIND_N of them under it (the antenna's), -1 over it (the step is
    // signal), 0 not yet
    int appeared(double step_lin, int* n, double* share_db) const;
    bool jam_told_ = false;   // this interference's "⚠ JAMMING" event was sent
    double t_now_ = 0;
    double last_plot_ = -1e9;
    std::vector<float> plot_y_;
    std::vector<kp::Talker> pending_;
    uint64_t abs_win0_ = 0;
    void evaluate();
    void frame(int m);
    void reset_window();
};

}  // namespace gnss
