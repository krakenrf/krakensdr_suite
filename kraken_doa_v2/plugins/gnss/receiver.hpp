#pragma once

// The GNSS receiver: sample rings (the tracking stream + every antenna),
// acquisition scheduling over every signal the VFO holds (signals.hpp),
// tracking channels (FLL-assisted Costas PLL, carrier-aided DLL, C/N0), one
// navigation decoder per channel (navdec.hpp: bit / frame sync, ephemeris,
// the transmit time), and per-antenna prompt correlations for each
// satellite's spatial covariance ("separation by code": the satellites are
// far below the noise - only after despreading do their directions show).
//
// A channel's epoch is one code period of its signal (1 ms GPS / SBAS / QZSS
// C/A, GLONASS, NavIC, B1I; 4 ms Galileo E1; 10 ms B1C / L1C). Every count of
// the loops is in milliseconds of signal (epochs x period), so a 1 ms signal
// runs exactly the GPS receiver this was. Hard-chip signals (BPSK at <= 1.023
// Mchip/s) correlate against their chips (the GPS hot loop); band-limited
// ones (BOC(1,1), BPSK(2)) against the replica table (replica.hpp); a signal
// with a pilot tracks the pilot and gives the data component's prompt to its
// decoder. A secondary code on the loops' component (E1-C CS25, the B1C / L1C
// pilot overlays, B1I's NH) is synchronised from the prompts and wiped off:
// until then the loops' coherent sums are one epoch long (a sign may flip
// every epoch) and the FLL's discriminator two-quadrant. After it they follow
// the symbols (SigDef::sym_ms, the decoder's sym_epochs / sym_phase / wipe).
//
// Acquisition: one search list per SigDef::acq_with (the C/A family - GPS,
// QZSS, SBAS - is one; every other signal its own), each with its own passes
// and its share of the budget, served in turn - an expensive signal's deep
// pass doesn't hold the others back.
//
// Sample positions are absolute (uint64, samples since the decoder
// started); a position n is Host::time() t0 + n / FS.

#include "acq.hpp"
#include "navdec.hpp"
#include "replica.hpp"

#include <array>
#include <complex>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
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

// the secondary code of a channel's loops' component (registered with its
// primary code, signals.hpp): found from the signs of the prompts, then wiped
struct SecCode {
    std::vector<int8_t> code;      // one chip per epoch; empty = none
    bool synced = false;
    int64_t k0 = 0;                // synced: epoch k carries chip (k - k0) mod its length
    int sign = 1;                  // a pilot's polarity (Costas leaves it open; the code tells): +1 / -1
    std::deque<float> hist;        // the prompts' real parts (PLL locked) since hist_k0, for the tests
    int64_t hist_k0 = 0;
    int cand = -1, hits = 0;       // the phase the last tests agreed on, how many in a row
    int miss = 0;                  // synced: tests in a row the phase failed
};

struct Channel {
    int key = 0;                   // the satellite (gnss.hpp)
    Sig sig = Sig::GPS_CA;
    const SigDef* def = &sig_def(Sig::GPS_CA);
    int prn = 0;                   // the code (GLONASS: the FDMA channel k)
    int pms = 1;                   // the code period = one epoch, ms
    int chips = CODE_LEN;
    double chip_hz = CHIP_HZ;      // nominal chip rate
    double carrier_hz = L1_HZ;     // this satellite's nominal carrier (GLONASS: its FDMA channel's)
    ChState st = ChState::IDLE;
    bool hard = true;              // hard chips (code_ext) - else the band-limited replicas below
    std::vector<float> code_ext;   // chips -1 .. chips (index + 1)
    std::vector<float> noise_ext;  // the noise correlator's code, the same way
    std::shared_ptr<const Replica> rep_loop, rep_data, rep_noise;   // band-limited: the loops' component (pilot, else data), data, noise
    double dll_g = 0;              // band-limited: the E-L discriminator's gain (replica.hpp)
    double dll_d = 0;              // its E / L offset, chips
    int side_n = 0;                // BOC side-peak guard: consecutive epochs a side correlator beat the prompt (+ early, - late)
    // per-signal counts (epochs) - for a 1 ms signal the GPS numbers
    int cn0_ep = 100;              // epochs per C/N0 estimate (100 ms)
    double cn0_off = 30;           // 10 log10 (1 / period) (+ the loops' component's power share)
    int pli_ep = 10;               // epochs per phase-lock sum (10 ms)
    int sum_ep = 10;               // epochs per FLL-assist sum while tracking (fewer: within the symbols)
    SecCode sec;                   // the loops' component's secondary code (none: GPS C/A)
    // NCOs
    double t_epoch = 0;            // absolute sample (fractional) where the current code period begins
    uint64_t ep = 0;               // code periods processed since the start
    double phase = 0;              // carrier phase (cycles) at sample ceil(t_epoch)
    double fc = 0;                 // carrier, Hz at baseband
    double code_rate = CHIP_HZ;    // chips / s
    double f_int = 0;              // the carrier loop's frequency integrator
    double t_start = 0;            // ms when tracking began
    double f_off = 0;              // the nominal carrier's place at baseband (Doppler = fc - f_off)
    // the latest correlations (P: the loops' component; D: the data component's prompt - turned onto
    // the real axis for data_quad, both with the known signs wiped; VE / VL: at the BOC side peaks)
    cf E, P, L, N, D, VE, VL;
    // the FLL's prompt sums: fl_len epochs in the pull-in (5 ms for a satellite found
    // under 37 dB-Hz - 1 ms products are too noisy there), sum_ep while tracking
    cf fl_sum, fl_prev;
    int fl_n = 0, fl_len = 1;
    bool fl_have = false;
    // C/N0 + lock
    double s_acc = 0, n_acc = 0, pli_acc = 0;
    int acc_n = 0, pli_n = 0;
    double ic = 0, qc = 0;         // coherent sums (the phase lock indicator)
    int icn = 0;
    double cyc = 0;                // carrier cycles since the start
    std::deque<std::pair<double, double>> cyc_hist;   // (sample, cycles) every 100 ms
    double cn0 = 0;                // dB-Hz (smoothed)
    double pli = 0;                // phase lock indicator (cos 2 phi, smoothed)
    double low_ms = 0;             // ms with C/N0 under the lock limit
    int64_t locked_ms = 0;         // consecutive ms in phase lock (a geostationary satellite: for weeks)
    uint64_t xc_ep0 = 0;           // a cross-correlation suspicion began (epoch), 0 = none
    std::string acq_note;          // "acquired: ..." - an event once the pull-in succeeds
    // the navigation decoder (nullptr: a signal without one - SBAS today)
    std::unique_ptr<NavDec> nav;
    // per-antenna capture (spatial covariance)
    int cap_left = 0;
    SpatialCap cap;
    bool cap_ready = false;
    Sys sys() const { return sat_sys(key); }
    uint64_t ms() const { return ep * static_cast<uint64_t>(pms); }   // tracked for this long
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
    // what is searched: the VFO's RF (the input's 0 Hz, NAN = assume L1) and
    // the systems turned on; the signals inside the band whose code is
    // registered. Cheap when nothing changed (call it every block)
    void set_band(double rf_hz, const std::array<bool, NUM_SYS>& sys_on);
    const std::vector<Sig>& signals() const { return sigs_; }
    double rf_hz() const { return rf_; }
    // options
    double clock_hz = NAN;         // the receiver oscillator's offset at L1 from the fix (NAN = unknown)
    double acq_budget = 1500;      // FFTs per second of input (x6 while fewer than 4 satellites are tracked)
    int max_ch = 12;

    // the state for the decoder
    std::vector<Channel> ch;        // MAX_CH slots (st IDLE = free)
    NavCtx ctx;                     // ephemerides, ionosphere / UTC, time relations, events (navdec.hpp)
    uint64_t end() const { return end_; }
    int m() const { return m_; }
    double t0_host = 0;             // Host::time() of sample 0
    double time_of(double n) const { return t0_host + n / FS; }
    // transmit time (its system's time) of channel c's signal at absolute sample n
    bool tx_time(const Channel& c, double n, double* t) const;
    // the ephemeris in use for channel c's satellite (nullptr: none yet)
    const Eph* eph_of(const Channel& c) const {
        auto it = ctx.eph.find(c.key);
        return it == ctx.eph.end() ? nullptr : &it->second;
    }
    AcqStats acq_stats;
    double cpu_track = 0, cpu_acq = 0;   // seconds spent (the offline profile)
    // second-signal (spoofing) search results: the latest findings
    struct Second {
        int key = 0;
        Sig sig = Sig::GPS_CA;
        double t = -1;              // Host time
        double dcode_chips = 0, dfreq = 0, cn0 = 0, cn0_main = 0;
        bool found = false;
    };
    std::vector<Second> seconds;    // appended; the decoder takes them
    // satellites a decoder re-keyed (GLONASS: Rk+n -> its slot): (old key, new key),
    // appended; the decoder moves its table row / talker / spoofing entry over
    std::vector<std::pair<int, int>> rekeys;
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
    std::vector<int32_t> bi_;       // band-limited: per sample, the prompt's table index
    std::vector<float> blr_[7];     // band-limited: per sample, the replicas P, E, L, N, D, VE, VL
    std::deque<std::pair<uint64_t, uint64_t>> bad_;   // calibration / gaps
    // what is searched (set_band)
    double rf_ = NAN, rf_set_ = NAN;
    std::array<bool, NUM_SYS> sys_on_{};
    bool band_set_ = false;
    std::vector<Sig> sigs_;
    struct Target {
        Sig sig = Sig::GPS_CA;
        int prn = 0;                // the code (GLONASS: k)
        int key = 0;
        double carrier_hz = L1_HZ;
    };
    // one acquisition list: its signals' satellites, its passes, its credit
    struct AcqList {
        Sig lead = Sig::GPS_CA;     // SigDef::acq_with of its signals
        double share = 1;           // its part of the budget (of the lists present)
        double max_cost = 0;        // its costliest search (the credit it may save up)
        std::vector<Target> targets;   // every satellite of its signals, in search order
        std::vector<Target> left;   // left in this pass
        size_t i = 0;
        int pass = 0;
        int pass0_next = 1;         // the pass after a pass 0 (2: a quick sweep between deep ones)
        bool active = false;
        double shallow_ms = -1e18;  // the last pass 0 began (ms)
        double next_pass_ms = 0;
        double credit = 0;
        void restart() {            // the state of a new run (the targets stay)
            left.clear();
            i = 0;
            pass = 0;
            pass0_next = 1;
            active = false;
            shallow_ms = -1e18;
            next_pass_ms = 0;
            credit = 0;
        }
    };
    std::vector<AcqList> lists_;    // in Sig order of their leaders (the C/A family first)
    size_t turn_ = 0;               // the list served next (several lists: in turn)
    // acquisition
    Acquirer acq_;
    std::vector<cf> acq_buf_;
    size_t acq_want_ = 0;           // samples wanted
    uint64_t acq_t0_ = 0;           // absolute sample of acq_buf_[0]
    std::deque<double> loss_ms_;    // satellites lost in the last 2 s (ms)
    uint64_t acq_credit_end_ = 0;
    std::map<int, double> retry_at_;  // per signal + satellite: no search before this (ms)
    struct Reacq {
        Target t;
        double fc = 0;              // its carrier when it was lost
        double until = 0;           // ms
    };
    std::vector<Reacq> reacq_;      // lost satellites: searched first, near their Doppler
    bool second_on_ = false;        // a second-signal search of this tracked satellite is collected
    Sig second_sig_ = Sig::GPS_CA;
    int second_prn_ = 0;
    double second_next_ms_ = 0;
    size_t second_rr_ = 0;

    double now_ms() const { return static_cast<double>(end_) / FS * 1000.0; }
    bool overlaps_bad(uint64_t a, uint64_t b) const;
    void track(Channel& c);
    bool epoch(Channel& c);
    void correlate_hard(Channel& c, uint64_t n0, size_t len, bool want_ant);
    void correlate_bl(Channel& c, uint64_t n0, size_t len, bool want_ant);
    void capture_add(Channel& c, const std::complex<double>* pa, uint64_t n0, uint64_t n1, size_t len);
    void loops(Channel& c, double T);
    void wipe(Channel& c, int64_t k);     // the secondary code / the decoder's known signs off epoch k's prompts
    void sec_test(Channel& c);            // the secondary code's synchronisation / its check
    void start_channel(const AcqResult& r, const Target& t);
    Channel* make_room(const Target& t);  // all slots used: a channel the new satellite may replace (nullptr: none)
    bool xcorr_suspect(const AcqResult& r, const Target& t) const;   // on a stronger tracked signal's cross-correlation line
    void acquisition();
    void housekeeping();
    void build_targets();
    AcqList* list_of(Sig s);   // the list a signal is searched in (nullptr: not searched)
    double centre_of(const Target& t) const;   // the search's centre (Hz at baseband)
    static int tkey(Sig s, int prn) { return sig_index(s) * 10000 + prn + 100; }
    bool retry_ok(const Target& t, double now) const {
        auto it = retry_at_.find(tkey(t.sig, t.prn));
        return it == retry_at_.end() || it->second <= now;
    }
    bool tracked(int prn, Sig s) const;   // a channel of signal s on code prn (GLONASS: channel k)
};

}  // namespace gnss
