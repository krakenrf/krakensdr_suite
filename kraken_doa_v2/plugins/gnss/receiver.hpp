#pragma once

// The GPS receiver: sample rings (the tracking stream + every antenna),
// acquisition scheduling, tracking channels (FLL-assisted Costas PLL,
// carrier-aided DLL, C/N0), bit / frame sync and LNAV subframes, transmit
// times for the pseudoranges, and per-antenna prompt correlations for each
// satellite's spatial covariance ("separation by code": the satellites are
// far below the noise - only after despreading do their directions show).
//
// Sample positions are absolute (uint64, samples since the decoder
// started); a position n is Host::time() t0 + n / FS.

#include "acq.hpp"
#include "nav.hpp"

#include <array>
#include <complex>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace gnss {

constexpr int MAX_ANT = 8;
constexpr int MAX_CH = 16;

// a sample ring of the tracking stream or one antenna
struct Ring {
    static constexpr size_t SZ = 1u << 18;   // 109 ms at 2.4 MHz
    static constexpr size_t MASK = SZ - 1;
    std::vector<cf> b = std::vector<cf>(SZ);
    // n samples from absolute position p (still in the ring) - a pointer into it,
    // or into tmp when they wrap
    const cf* get(uint64_t p, size_t n, std::vector<cf>& tmp) const {
        const size_t i0 = static_cast<size_t>(p & MASK);
        if (i0 + n <= SZ) return &b[i0];
        tmp.resize(n);
        const size_t k = SZ - i0;
        std::copy(b.begin() + static_cast<long>(i0), b.end(), tmp.begin());
        std::copy(b.begin(), b.begin() + static_cast<long>(n - k), tmp.begin() + static_cast<long>(k));
        return tmp.data();
    }
};

// one satellite's per-antenna prompts over a run of epochs: sum P P^H
struct SpatialCap {
    int m = 0, epochs = 0;
    std::vector<std::complex<double>> R;   // m x m
    uint64_t n0 = 0, n1 = 0;               // the samples (absolute)
    double sig = 0, noise = 0;             // mean |P|^2, |N|^2 of the tracking stream over them
    double samples = 0;                    // sum of the epochs' lengths
};

enum class ChState { IDLE, PULL_IN, TRACK };

struct Channel {
    int prn = 0;
    bool sbas = false;
    ChState st = ChState::IDLE;
    std::vector<float> code_ext;   // chips -1 .. 1024 (index + 1)
    std::vector<float> noise_ext;  // the noise correlator's code, the same way
    // NCOs
    double t_epoch = 0;            // absolute sample (fractional) where the current code period begins
    uint64_t ms = 0;               // code periods processed since the start
    double phase = 0;              // carrier phase (cycles) at sample ceil(t_epoch)
    double fc = 0;                 // carrier, Hz at baseband
    double code_rate = CHIP_HZ;    // chips / s
    double f_int = 0;              // the carrier loop's frequency integrator
    double t_start = 0;            // ms when tracking began
    double f_off = 0;              // L1's place at baseband (Doppler = fc - f_off)
    // the latest correlations
    cf E, P, L, N;
    // the FLL's prompt sums: fl_len ms in the pull-in (5 for a satellite found
    // under 37 dB-Hz - 1 ms products are too noisy there), 10 ms while tracking
    cf fl_sum, fl_prev;
    int fl_n = 0, fl_len = 1;
    bool fl_have = false;
    // C/N0 + lock
    double s_acc = 0, n_acc = 0, pli_acc = 0;
    int acc_n = 0, pli_n = 0;
    double ic = 0, qc = 0;         // 10 ms coherent sums (the phase lock indicator)
    int icn = 0;
    double cyc = 0;                // carrier cycles since the start
    std::deque<std::pair<double, double>> cyc_hist;   // (sample, cycles) every 100 ms
    double cn0 = 0;                // dB-Hz (smoothed)
    double pli = 0;                // phase lock indicator (cos 2 phi, smoothed)
    double low_ms = 0;             // ms with C/N0 under the lock limit
    int locked_ms = 0;             // consecutive ms in phase lock
    uint64_t xc_ms0 = 0;           // a cross-correlation suspicion began (ms), 0 = none
    std::string acq_note;          // "acquired: ..." - an event once the pull-in succeeds
    // bit sync
    std::deque<float> ih;          // prompts (I) until the bit edges are known
    std::deque<uint8_t> ih_ok;
    uint64_t ih_ms0 = 0;
    int bit_phase = -1;
    int bs_cand = -1, bs_hits = 0; // the bit phase the last energy tests agreed on, how often
    double bit_acc = 0;
    int bit_cnt = 0;
    bool bit_bad = false;          // a coasted epoch inside the bit
    // navigation bits (raw sign, 1 = negative), with the ms index of each bit's start
    std::deque<uint8_t> bits;
    std::deque<uint8_t> bit_ok;
    uint64_t bit_ms0 = 0;          // ms index of bits[0]
    bool frame = false;
    size_t sf_pos = 0;             // index in bits of the next subframe's first bit
    int sf_fail = 0;
    // transmit time: epoch ms_ref began at tow_ref (GPS seconds of week)
    bool have_time = false;
    uint64_t ms_ref = 0;
    double tow_ref = 0;
    int week = -1;
    int subframes = 0, parity_fail = 0;
    double last_sf_t = -1;         // Host time of the last good subframe
    // ephemeris: being collected / in use
    Ephemeris eph_new, eph;
    bool eph_ok = false;
    // per-antenna capture (spatial covariance)
    int cap_left = 0;
    SpatialCap cap;
    bool cap_ready = false;
    // anomalies seen (spoofing checks)
    int time_jumps = 0;
    double last_jump_s = 0;
    int eph_mismatch = 0;
    double doppler() const { return fc - f_off; }
    // the Doppler averaged over the last second (the carrier's cycles: the PLL
    // keeps the phase, so this is the signal's mean frequency)
    double doppler_avg() const {
        if (cyc_hist.size() < 3) return doppler();
        const auto& a = cyc_hist.front();
        const auto& b = cyc_hist.back();
        const double dt = (b.first - a.first) / FS;
        return dt > 0.15 ? (b.second - a.second) / dt - f_off : doppler();
    }
};

struct AcqStats {
    int passes = 0;
    int searched = 0;
    int found = 0;
};

class Receiver {
public:
    Receiver();
    void reset();
    // every antenna's block (m >= 1); cal = calibration noise (not the antennas)
    void push(const cf* const* x, int m, size_t n, bool cal);
    // narrowband interference (Hz at baseband): notched out of every antenna
    // alike, before anything else (at most 4)
    void set_notches(const std::vector<double>& f);
    int notches() const { return static_cast<int>(notch_.size()); }
    // anti-jam: the array's power-inversion nulls on interference above the noise
    bool anti_jam = true;
    bool nulling() const { return !weights_.empty(); }
    // the (notched) antennas' covariance per sample, the noise per antenna and
    // what is above it (the interference's power per antenna), recent
    const std::vector<std::complex<double>>& cov() const { return rcov_; }
    double noise_pw() const { return noise_; }
    double excess_pw() const { return excess_; }
    double coh_jn_db() const { return coh_jn_db_; }
    // track every channel as far as the data goes, one acquisition step
    void step(double host_t);
    // options
    bool sbas = true;
    double f_off = 0;              // L1 at baseband (Hz): L1 - the VFO's RF
    double clock_hz = NAN;         // the receiver oscillator's offset at L1 from the fix (NAN = unknown)
    double acq_budget = 1500;      // FFTs per second of input (x4 while fewer than 4 satellites are tracked)
    int max_ch = 12;

    // the state for the decoder
    std::vector<Channel> ch;        // MAX_CH slots (st IDLE = free)
    IonoUtc iu;
    uint64_t end() const { return end_; }
    int m() const { return m_; }
    double t0_host = 0;             // Host::time() of sample 0
    double time_of(double n) const { return t0_host + n / FS; }
    // transmit time (GPS s of week) of channel c's signal at absolute sample n
    bool tx_time(const Channel& c, double n, double* t) const;
    AcqStats acq_stats;
    double cpu_track = 0, cpu_acq = 0;   // seconds spent (the offline profile)
    // second-signal (spoofing) search results: PRN -> the latest finding
    struct Second {
        int prn = 0;
        double t = -1;              // Host time
        double dcode_chips = 0, dfreq = 0, cn0 = 0, cn0_main = 0;
        bool found = false;
    };
    std::vector<Second> seconds;    // appended; the decoder takes them
    std::vector<std::string> log;   // debug lines
    std::vector<std::string> notes; // events for the decoder (it takes them)
    // per-antenna raw covariance of the latest block (for the noise correction of the captures)
    void request_capture(Channel& c, int epochs);

private:
    int m_ = 1;
    uint64_t end_ = 0;
    struct NotchSt {
        double f = 0;
        float r = 0.98f;           // notch width ~ (1 - r) fs / pi = 15 kHz
        cf rot;
        cf xp[MAX_ANT], yp[MAX_ANT];
    };
    std::vector<NotchSt> notch_;
    std::vector<cf> nb_[MAX_ANT];
    std::vector<std::complex<double>> racc_, rcov_;
    double rcnt_ = 0, noise_ = 0, excess_ = 0, coh_jn_db_ = -99, pi_on_ = 0, pi_off_ = 0;
    void cov_update();
    Ring trk_;
    std::vector<Ring> ant_;
    std::vector<cf> weights_;
    std::vector<cf> tmp_, tmp2_[MAX_ANT];
    std::vector<float> pc_;         // per epoch: prompt code -1..len
    std::vector<float> nc_;
    std::vector<float> zr_, zi_;
    bool acq_active_ = false;
    std::deque<std::pair<uint64_t, uint64_t>> bad_;   // calibration / gaps
    // acquisition
    Acquirer acq_;
    std::vector<cf> acq_buf_;
    int acq_k_ = 0;                 // blocks in acq_buf_
    int acq_want_ = 0;              // blocks wanted
    uint64_t acq_t0_ = 0;           // absolute sample of acq_buf_[0]
    std::vector<int> acq_list_;     // PRNs left in this pass
    size_t acq_i_ = 0;
    int acq_pass_ = 0;
    int pass0_next_ = 1;            // the pass after a pass 0 (2: a quick sweep between deep ones)
    double shallow_ms_ = -1e18;     // the last pass 0 began (ms)
    std::deque<double> loss_ms_;    // satellites lost in the last 2 s (ms)
    double acq_credit_ = 0;
    uint64_t acq_credit_end_ = 0;
    double acq_next_pass_ms_ = 0;
    std::vector<double> retry_at_; // per PRN slot: no search before this (ms)
    struct Reacq {
        int prn = 0;
        double fc = 0;              // its carrier when it was lost
        double until = 0;           // ms
    };
    std::vector<Reacq> reacq_;      // lost satellites: searched first, near their Doppler
    int second_prn_ = -1;           // a second-signal search of this tracked PRN is collected
    double second_next_ms_ = 0;
    size_t second_rr_ = 0;

    double now_ms() const { return static_cast<double>(end_) / FS * 1000.0; }
    bool overlaps_bad(uint64_t a, uint64_t b) const;
    void track(Channel& c);
    bool epoch(Channel& c);
    void loops(Channel& c, double T);
    void nav_bit(Channel& c, uint8_t bit, bool ok, uint64_t start_ms);
    std::map<int, Ephemeris> eph_store_;   // the last ephemeris of every PRN (kept across losses)
    void frame_search(Channel& c);
    void subframe(Channel& c, size_t at);
    void start_channel(const AcqResult& r);
    bool xcorr_suspect(const AcqResult& r) const;   // on a stronger tracked signal's cross-correlation line
    void acquisition();
    void housekeeping();
    int slot(int prn) const { return is_sbas(prn) ? prn - 120 + 33 : prn; }
    bool tracked(int prn) const;
};

}  // namespace gnss
