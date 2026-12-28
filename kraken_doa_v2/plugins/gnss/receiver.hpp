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
// Acquisition: one search list per SigDef::acq_with (GPS + SBAS is one, the
// QZSS signals one, every other signal its own), each with its own passes and
// its share of the budget, served in turn - an expensive signal's deep pass
// doesn't hold the others back. GPS + SBAS alone run the GPS receiver's
// scheduler as it was (bit-identical); with any other list a job at a time is
// collected and searched, lists in turn (acquisition_multi), the budget shared
// by the lists with something to search. Searches of signals whose
// SigDef::acq_aid allows it are aided: a satellite whose orbit (NavCtx::eph,
// else an almanac of NavCtx::alm under 3 days old) puts it below the horizon
// of the receiver's own fix isn't searched (but every 4th time, blind - a
// wrong fix mustn't hide a system for good; from the station's location only:
// blind), one above it is searched narrowly around its predicted Doppler
// (once the oscillator's offset is known) at the deepest pass's integration -
// after two narrow misses in a row once blind - and the same satellite
// tracked on another signal gives the Doppler outright (L1C beside its C/A:
// AcqAid::ONLY). A list waiting for a blind search's credit takes an aided
// one further on that fits meanwhile. The decoder supplies where and when the
// receiver is (Receiver::aid).
//
// Cross-correlation guards: C/A-family codes (SigDef::xc_lines on both) keep
// the GPS receiver's rules (lines a whole kHz apart, fixed margins); any other
// pair is judged by the two codes' own cross-correlation at their code offset
// and frequency difference (xc_power): a candidate no stronger than a tracked
// signal's predicted cross-correlation peak (+ 6 dB) is one.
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
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gnss {

constexpr int MAX_ANT = 8;
// SBAS GEOs tracked beside the max_ch others, at most this many (never in one of the others): they
// don't range, cost little (a 1 ms code) - at 12 a GPS sky took every slot, found GEOs never got one
constexpr int GEO_SLOTS = 3;
// a satellite's second signal (L1C beside its C/A, QZSS L1S) beside them too, the satellites
// taking turns (SEC_ROTATE_MS each): with every slot ranging - any rich L1 sky - none was ever
// tracked, and the C/A-vs-L1C check never ran
constexpr int SEC_SLOTS = 1;
// a second signal's first seconds (its search, its pull-in): governed, no other is admitted meanwhile
// (the Pi's three turns in 2 s - J04-L1S, G14-L1C, J04-L1C - on top of the searches' restart: 74
// packets lost), and it is the first to go if a window then runs over real time
constexpr double SEC_YOUNG_MS = 3000;
// a find whose slot would cost a PROVEN channel its own (the share rule, a stronger one of its system,
// a 6 dB weaker GEO) waits in one of these beside the others until it is proven too (Channel::proven):
// on the roof's 45 s capture false finds took the slots of G07 / G14 in the fix and were dropped
// 0.6 s later as cross-correlations
constexpr int PROB_SLOTS = 2;
// channel slots: the cpu option's 16 at most + the GEO, second-signal and probation slots (16 alone
// left a GEO none once several systems filled the 16 at cpu = 2: an L1 sky with GPS, BeiDou, QZSS, NavIC)
constexpr int MAX_CH = 16 + GEO_SLOTS + SEC_SLOTS + PROB_SLOTS;
constexpr int64_t COAST_GRACE_MS = 3000;   // after a coast (a gap / calibration): no loss / false-lock / cross-correlation verdict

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

// a satellite a search found that got no slot (every one used, none make_room gives it): its
// per-antenna correlations at the found code phase and Doppler over the samples still in the
// antennas' rings - the spoofing checks' spatial signature of a satellite not tracked (the audit:
// Receiver, spoof.cpp)
struct AcqSig {
    int key = 0;
    Sig sig = Sig::GPS_CA;
    double t = 0;                          // Host time
    double cn0 = 0, carrier_hz = 0;        // the search's estimate, its nominal carrier
    SpatialCap cap;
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
    int fails = 0;                 // not synced: tests in a row that found no phase (a pilot at >= 28 dB-Hz: a false lock?)
};

double slow_ms();   // GNSS_SLOW_MS (0: off) - receiver.cpp

struct Channel {
    bool data_slot = false;   // given a data slot (Receiver::data_ch: an OSNMA sender beside max_ch)
    // A find is not a satellite until it shows what only a real signal shows (Receiver::proof: 1 s of
    // phase lock past its 3 s cross-correlation window, or its data's time; a GEO a message). Until
    // then it weighs nothing in the slot rules: it takes a free slot, or waits in a probation slot
    // (prob, PROB_SLOTS beside the others) for the slot it would win - never a proven channel's -,
    // and its loss is no satellite lost (no lost_ guard, no inferred gap, no re-search)
    bool proven = false;
    bool prob = false;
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
    // ... and its sums: the side correlators' and the prompt's power over SIDE_SUM_N checked epochs
    // (the run of consecutive wins never came at 1 ms epochs - QZSS L1C/B)
    double sp_p = 0, sp_e = 0, sp_l = 0;
    int sp_n = 0;
    // ... what it last found (its ms()): taken off a side peak; on its main peak (the sums:
    // the prompt over SIDE_SUM_RATIO x each side) - the spoofing check's RAIM sign asks (spoof.cpp SIDE_*)
    double side_jump_ms = -1e18, main_ok_ms = -1e18;
    // the DLL's error (samples) summed over the first epochs after a coast or a common step
    // (Receiver::coast_step: the input's timing stepped across a told burst)
    double step_err = 0;
    int step_n = 0;
    // the DLL's own steady error (samples, ~1 s mean, held through a coast and its re-convergence):
    // a first-order DLL under the common code-rate bias (rate_bias_) tracks ~0.2 samples behind -
    // a coast keeps that lag, so the first epochs after it read it again; coast_step counted it as
    // the input's step (-0.13..-0.26 after every exact cut, 48 ms to 0.7 s alike)
    double err_ss = 0;
    int64_t ss_ms = 0;   // ... ms averaged into it (coast_step uses a channel past COAST_STEP_SS_MS)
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
    // the phase lock's limit for pli: 0.6 for 10 ms sums (GPS); shorter sums read
    // lower in noise at the same lock (E[cos 2 phi] = 1 - (1 - e^-rho) / rho, rho
    // the sum's SNR), so their limit is scaled to what 10 ms would read (housekeeping)
    double pli_lock = 0.6;
    double low_ms = 0;             // ms with C/N0 under the lock limit
    int64_t locked_ms = 0;         // consecutive ms in phase lock (a geostationary satellite: for weeks)
    int64_t since_coast_ms = 1LL << 40;   // ms tracked since an epoch coasted (a gap / calibration)
    // the loops re-converging after a coast: no loss / false-lock / cross-correlation verdict on it
    // (the range itself is right from the first epoch: coast_aided), RAIM's judgement may skip it
    bool reconverging() const { return since_coast_ms < COAST_GRACE_MS; }
    uint64_t xc_ep0 = 0;           // a cross-correlation suspicion began (epoch), 0 = none
    // ms of signal its cross-correlation window (3 s: a false lock happens at the acquisition)
    // starts from - the start, and every move of its carrier by the false-lock watchdog (a move
    // can land it on a strong satellite's line: QZSS J01 on GPS G05, 80 Hz off it when found)
    uint64_t xc_from_ms = 0;
    // codes not of the C/A family: the strongest other signal's predicted cross-correlation
    // into this channel (dB-Hz, from xc_power), worked out every 100 ms while young
    double xc_pred = -99;
    uint64_t xc_ms = UINT64_MAX;
    int xc_key = 0;
    std::string acq_note;          // "acquired: ..." - an event once the pull-in succeeds
    // the navigation decoder (nullptr: a signal without one - SBAS today)
    std::unique_ptr<NavDec> nav;
    // per-antenna capture (spatial covariance)
    int cap_left = 0;
    SpatialCap cap;
    bool cap_ready = false;
    // the false-lock watchdog (Receiver::false_lock): since when (ms of signal) it shows a sign
    // of one (0 = it doesn't), when its carrier is refined next
    uint64_t fl_bad_ms = 0, fl_try_ms = 0;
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
    // A gap in the input: n samples the host dropped before the next push (kp::Decoder::gap). The
    // receiver's clock runs on over them - a stretch without data that the channels coast through
    // (code, carrier and symbol clock carried at their rates, as through calibration noise) and
    // the next acquisition block doesn't span; time_of() keeps Host::time() (which doesn't count
    // them) for the samples after it
    void gap(uint64_t n);
    // The input's gaps, told (gap()) or inferred (three or more satellites lost within one loss
    // window - a gap upstream of the host, or a host that doesn't tell): the one place the
    // decoder / monitor asks "was there a gap lately". at = the receiver's sample (end()) where
    // the data resumed; n = the samples missing (0: inferred, not known)
    struct InputGap {
        uint64_t at = 0, n = 0;
        bool told = false;
    };
    // the latest gap whose end lies within the last `seconds` of input (end()); false = none
    bool gap_within(double seconds, InputGap* g = nullptr) const;
    // a calibration burst ending within the last `seconds` of input, or going on
    bool cal_within(double seconds) const { return cal_end_ > 0 && static_cast<double>(end_ - std::min(end_, cal_end_)) <= seconds * FS; }
    // narrowband interference (Hz at baseband): notched out of every antenna
    // alike, before anything else (at most 4)
    void set_notches(const std::vector<double>& f);
    // the searches start over as at a cold start: every list's quick passes first, at its whole share,
    // with no satellite held back by an earlier miss - the band stepped up with nothing tracked (an
    // antenna appearing, monitor.cpp BLIND_*): after minutes blind the lists were in their deep
    // passes, the empty ones at a quarter share, each satellite held 20 s after every miss
    void search_again();
    int trk_ant() const { return trk_ant_; }   // the tracking stream's tuner
    int notches() const { return static_cast<int>(notch_.size()); }
    // anti-jam: the array's power-inversion nulls on interference above the noise
    bool anti_jam = true;
    bool nulling() const { return !weights_.empty(); }
    // the antennas that receive the sky (array.hpp; indices < m, ascending): the coherent J/N and
    // the power inversion work on them alone, none with fewer than 2 or without antenna 0 (the
    // tracking stream's); empty = every antenna. The captures stay on every antenna (the judgement)
    // prior: judged before a retune and not yet on this band - the nulling and the monitor use it, the
    // tracking may still go round the tuners (trk_deaf: another band's antenna on another tuner)
    void set_array(const std::vector<int>& a, bool prior = false);
    // the tuners form an array (2+ receive): the audit's searches for signatures (none without)
    bool audit_array = true;
    // the (notched) antennas' covariance per sample, the noise per antenna and
    // what is above it (the interference's power per antenna), recent
    const std::vector<std::complex<double>>& cov() const { return rcov_; }
    double noise_pw() const { return noise_; }
    double excess_pw() const { return excess_; }
    double coh_jn_db() const { return coh_jn_db_; }
    // track every channel as far as the data goes, one acquisition step
    void step(double host_t);
    // admission (the governor's): the CPU (s per s of input) a new OPTIONAL channel - a second
    // signal, or a ranging one with ADMIT_FIX_N satellites in the fix - may take; its measured
    // cost (sig_cost) over it: not searched, not started. 1e9: any (not governed)
    double admit_room = 1e9;       // (a second signal's: under the highest window load of ADMIT_PEAK_S)
    double admit_room_rng = 1e9;   // (a ranging satellite's beyond ADMIT_FIX_N: under the tracking's load alone)
    // the governor's: a second signal's first SEC_PULL_MS (governed only - admit_room set) holds the
    // searches (its pull-in is their work, not on top of a search step: the Pi's J02-L1C, acquired
    // into a search spike, overflowed the pipe and cost 7 ranging satellites); the young ones counted /
    // released (the first to go when a window after one is over real time)
    double sec_pull_until_ms = -1;
    double sec_warm_next_ms_ = -1;
    int second_young(double max_ms) const;
    int release_young_second(double max_ms);
    static constexpr int ADMIT_FIX_N = 8;
    // channels that ended inside step() with no reason given (end_ch's invariant; 0 always)
    int silent_ends = 0;
    // a channel's end with its reason (the event log when its acquisition was told; quiet: debug only)
    void end_ch(Channel& c, const std::string& why, bool quiet = false);
    // what is searched: the VFO's RF (the input's 0 Hz, NAN = assume L1) and
    // the systems turned on; the signals inside the band whose code is
    // registered. Cheap when nothing changed (call it every block)
    void set_band(double rf_hz, const std::array<bool, NUM_SYS>& sys_on);
    // signals switched off on their own (an option of the decoder: GPS / QZSS L1C, a
    // signal of a system that stays on) - set_band() drops them like a system's
    std::array<bool, NUM_SIG> sig_off{};
    const std::vector<Sig>& signals() const { return sigs_; }
    double rf_hz() const { return rf_; }
    // options
    double clock_hz = NAN;         // the receiver oscillator's offset at L1 from the fix (NAN = unknown)
    double acq_budget = 1500;      // FFTs per second of input (x6 while fewer than 4 satellites are tracked)
    int max_ch = 12;               // channels (+ up to GEO_SLOTS SBAS GEOs beside them)
    // the CPU governor's (decoder.cpp): no audit searches / no second signals - neither the
    // L1C / L1S slot nor the second-signal checks - while the decoder can't keep up
    // the CPU governor's: shed_second - no second-signal (L1C / L1S) slots (ranging surplus);
    // shed_audit - the PROTECTION work slowed by prot_slow, never off: the second-signal checks of the tracked
    // satellites (second_pick, every SECOND_EVERY_MS x prot_slow) and the audit of those with no
    // slot (one audit search per AUDIT_GAP_MS x (prot_slow - 1), each refreshed AUDIT_EVERY_MS x
    // prot_slow) - a busy machine checks slower, it doesn't stop checking (the gate's spoofer
    // scenes under load gave no verdict at all with them off)
    bool shed_audit = false, shed_second = false;
    double prot_slow = 1;
    int sec_slots() const { return shed_second ? 0 : SEC_SLOTS; }
    double second_every_s() const;   // (the Spoofing check row's "reduced" note)
    double audit_every_s() const;
    // ... and what it weighs: each signal's tracking cost, measured (this thread's CPU seconds
    // per second of signal, smoothed; 0 = not measured yet), the satellites in the last fix with
    // what each is worth to it (the HDOP without it - the HDOP; the decoder sets it), and
    // gov_trim: trim() releases by them - a satellite not in the fix first (the weakest), then
    // the one in the fix worth least per CPU second (a C/A satellite costs a quarter of a B1C one)
    std::array<double, NUM_SIG> sig_cost{};
    // ... and in a channel's first second (the pull-in: the Pi's L1C channels pushed the load to
    // 95-164 % as they started - admission's measure, with sig_cost)
    std::array<double, NUM_SIG> sig_cost0{};
    std::map<int, double> fix_worth;
    bool gov_trim = false;
    double cost_of(const Channel& c) const;   // (not measured: 10 ms/s hard-chip, 40 ms/s band-limited)
    // the regular slots in use (not the GEOs' / second signals' within theirs), of them not in the fix
    int slots_used(int* not_in_fix = nullptr) const;
    std::string worth_note(const Channel& c) const;
    // the regular channels in the order gov_trim releases them (indices into ch)
    std::vector<int> shed_order() const;
    // the fix still solvable without channel c: the fix's satellites left >= 3 + a clock per system
    // left (one alone in its system takes its clock with it) - the governor's cuts keep to it (the
    // Pi's cut to 4 slots of three systems: 5 needed, no fix for 60 s)
    bool fix_keeps_without(const Channel& c) const;
    double shed_rank(const Channel& c) const;   // (lower goes first: not in the fix -1000 + C/N0, else worth / cost)   // " (in the fix: HDOP +x without it)" or "" (the log)
    // where and when the receiver is, for the aided searches (the decoder sets it
    // once a second): the position (the fix's, else the station's) and GPS time
    // (s of week) at absolute sample n (the fix's, else a tracked satellite's
    // transmit time + a typical transit)
    struct Aid {
        bool pos_ok = false;
        bool pos_fix = false;      // the position is the receiver's own fix (not the station's - which may be wrong)
        Vec3 pos;
        bool time_ok = false;
        double t_gps = 0, n = 0;
    };
    Aid aid;
    // satellite e's elevation (deg) and Doppler (Hz, without the oscillator) on
    // carrier carrier_hz now, from aid's position and time; false: not known
    bool predict(const Eph& e, double carrier_hz, double* el, double* dop) const;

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
    int64_t near_n = 0;             // pass near-misses searched again (run_job)
    double cpu_track = 0, cpu_acq = 0;   // this thread's CPU seconds spent (the governor, the offline profile)
    double acq_units = 0;   // the searches' cost units (FFTs) taken from the credits (the governor: CPU per FFT)
    double cold_x = 6;      // the cold start's budget multiplier (the governor: what the machine is known to carry)
    // the governor's searches cut: GPS's list shares the budget like the others (beside them it kept
    // the whole of it - at 3 % its passes over the PRNs not in view took most, B1C's spoofer got
    // its satellites searched 1 in 5)
    bool acq_fair = false;
    bool cpu_tight = false;   // the governor sheds something: no satellite in the fix gives its slot to a newcomer (victim_of)
    // a satellite's DATA worth beside its ranging worth: Galileo OSNMA's DSM-KROOT / PKR blocks and
    // TESLA keys are the same on every sender, an unhealthy one's too (the roof's E14, the strongest
    // sender, dropped as useless 0.23 s after its ephemeris: the KROOT never completed in 1230 s).
    // osnma_need (the decoder, nav_inav's osnma_needs_data: 0 off, 1 the chain in force, 2 every
    // sender helps - data_slots 1 / 2, the strongest keep them), osnma_sender (nav_inav's
    // sends_osnma by key: 1 / 0 / -1 unknown - kept while it has tracked under OSNMA_UNKNOWN_MS;
    // unset: every Galileo E1 one sends): whatever their health; one found takes a slot that gives
    // the fix nothing (data_keep)
    int osnma_need = 0;
    std::function<int(int key)> osnma_sender;
    bool data_keep(int key, double cn0, double tracked_ms = 0) const;
    // an unhealthy satellite kept for its data holds a DATA slot beside max_ch (data_slots: 1, 2
    // while every sender helps) - out of no fix satellite's slot: the roof's E14 kept in a regular
    // one cost the fix a satellite (11.4 -> 10.4) and E27 its slot
    bool data_ch(const Channel& c) const {
        return c.st != ChState::IDLE && c.def->in_pvt && (c.data_slot || unhealthy(c.key)) && data_keep(c.key, c.cn0, c.ms());
    }
    bool slot_data_ = false;   // slot_for's last slot was a data slot (start_channel marks the channel)
    bool slot_prob_ = false;   // ... a probation slot
    // the evidence that channel c is a real signal (Channel::proven), and a proven probation
    // channel's slot: taken (true), or not yet (false: waiting for a victim to prove itself)
    bool proof(const Channel& c) const;
    bool settle(Channel& c);
    int data_slots() const { return osnma_need >= 2 ? 2 : osnma_need >= 1 ? 1 : 0; }
    std::array<double, NUM_SIG> sig_cpu_tot{}, sig_s_tot{};   // tracking per signal: CPU s, signal s (GPS_PROFILE)
    // second-signal (spoofing) search results: the latest findings
    struct Second {
        int key = 0;
        Sig sig = Sig::GPS_CA;
        double t = -1;              // Host time
        double dcode_chips = 0, dfreq = 0, cn0 = 0, cn0_main = 0;
        bool found = false;
    };
    std::vector<Second> seconds;    // appended; the decoder takes them
    // the audit's signatures of satellites found with no slot (AcqSig): appended, the decoder takes them
    std::vector<AcqSig> acq_sigs;
    // satellites a decoder re-keyed (GLONASS: Rk+n -> its slot): (old key, new key),
    // appended; the decoder moves its table row / talker / spoofing entry over
    std::vector<std::pair<int, int>> rekeys;
    // the slot rules' randomized self-test (GNSS_SELFTEST, receiver.cpp)
    static bool slots_selftest(std::string* why);
    // a find's Doppler (Hz, as found: the oscillator's offset in it) one a satellite of system sys
    // can have, the oscillator's offset at L1 being clock_hz (NAN: unknown - anything goes)
    static bool doppler_plausible(double found_hz, double clock_hz, double carrier_hz, Sys sys);
    static bool doppler_selftest(std::string* why);
    // per-antenna raw covariance of the latest block (for the noise correction of the captures)
    void request_capture(Channel& c, int epochs);

private:
    std::array<double, NUM_SIG> cost_cpu_{}, cost_s_{};   // sig_cost's window
    std::array<double, NUM_SIG> cost0_cpu_{}, cost0_s_{};   // sig_cost0's
    int m_ = 1;
    uint64_t end_ = 0;
    uint64_t cal_end_ = 0;
    // the DLLs' common correction of the carrier-aided code rate (fraction; coast_aided): the strong
    // settled channels' -4 bd err over the aided rate, smoothed over RATE_BIAS_MS channel-ms
    double rate_bias_ = 0;
    static constexpr double RATE_BIAS_MS = 60000, RATE_BIAS_CN0 = 33;   // the last calibration-flagged sample's end (cal_within)
    struct NotchSt {
        double f = 0;
        float r = 0.98f;           // notch width ~ (1 - r) fs / pi = 15 kHz
        cf rot;
        cf xp[MAX_ANT], yp[MAX_ANT];
    };
    std::vector<NotchSt> notch_;
    std::vector<cf> nb_[MAX_ANT];
    std::vector<std::complex<double>> racc_, rcov_;
    // the tracking stream's tuner (cov_update, set_array, acquisition: trk_order / trk_move)
    int trk_ant_ = 0;
    bool trk_said_ = false;
    double again_ms_ = -1e18;   // (search_again's last: one restart per step)
    bool arr_prior_ = false;   // (set_array's)
    // the tuner the last locked channel was tracked on: a reset (a retune) starts there - which tuner
    // receives is the antennas' and cables', not the band's (the roof Pi's L1 -> L5 -> L1: the L5
    // round left the tracking on CH1, and L1 went round four open tuners for 119 s)
    int trk_home_ = -1;
    // the evidence that the tracking tuner is deaf: counted from trk_epoch_ - bumped by a move, a
    // channel started, a pass's near-miss (sky on this tuner); trk_deaf() - every list's deep pass
    // since, with nothing found or near
    int trk_epoch_ = 0;
    bool trk_deaf() const;
    std::vector<int> trk_order() const;
    void trk_move(int a, bool say);
    double rcnt_ = 0, noise_ = 0, excess_ = 0, coh_jn_db_ = -99, pi_on_ = 0, pi_off_ = 0;
    std::vector<int> arr_;          // set_array's (empty: every antenna)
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
    std::vector<float> blri_[6];    // ... a complex replica's imaginary parts: P, E, L, D, VE, VL
    std::deque<std::pair<uint64_t, uint64_t>> bad_;   // calibration / gaps
    double audit_gate_ms_ = 0;                         // prot_slow: the next audit search not before
    double cold_t0_ = -1;                              // a cold start's first acquisition_multi (ms; COLD_PROT_DELAY_MS)
    std::deque<InputGap> gaps_;     // gap(): the last minute's (gap_within)
    // what is searched (set_band)
    double rf_ = NAN, rf_set_ = NAN;
    std::array<bool, NUM_SYS> sys_on_{};
    std::array<bool, NUM_SIG> sig_off_{};
    bool band_set_ = false;
    std::vector<Sig> sigs_;
    struct Target {
        Sig sig = Sig::GPS_CA;
        int prn = 0;                // the code (GLONASS: k)
        int key = 0;
        double carrier_hz = L1_HZ;
    };
    bool admitted(const Target& t) const;   // (admit_room's test)
    bool sec_warm(const Target& t, bool build);   // (a second signal's replicas built one per acquisition call before its search)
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
        double look_ms = -1e18;     // waiting for a blind search's credit: the last look further on for an aided one
        int empty = 0;              // passes in a row that ended with none of its satellites tracked
        int searched = 0, no_room = 0;   // this pass: searches begun / satellites skipped, no slot for them
        int audited = 0;            // ... searches of satellites with no slot (the audit)
        int audit_passes = 0;       // passes in a row with such searches (from the second: no cold-start budget)
        int pass_epoch = -1;        // trk_epoch_ when this pass began
        int deep_epoch = -1;        // ... when its last deep pass (the deepest K) began, that ended with nothing on this tuner
        void restart() {            // the state of a new run (the targets stay)
            left.clear();
            i = 0;
            pass = 0;
            pass0_next = 1;
            active = false;
            shallow_ms = -1e18;
            next_pass_ms = 0;
            credit = 0;
            look_ms = -1e18;
            empty = 0;
            searched = no_room = audited = audit_passes = 0;
            pass_epoch = deep_epoch = -1;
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
    // the mass-loss diagnosis (debug log): each lost channel's epoch grid; at 3+ lost within 2 s,
    // every satellite found again within MASS_S its code phase against that grid - an input cut
    // of N samples upstream (untold) puts all of them N off modulo their code periods, channels
    // broken in the receiver don't agree (the Pi under four busy loops: every satellite lost with
    // no drop counted - mass_note)
    struct LossRec {
        double t_epoch, Ls, ms;
    };
    std::map<int, LossRec> loss_rec_;
    double mass_ms_ = -1e18;
    bool mass_said_ = true;
    std::vector<std::pair<std::string, std::pair<double, double>>> mass_d_;   // name, (offset, period) samples
    void mass_note(double now);
    uint64_t acq_credit_end_ = 0;
    std::map<int, double> retry_at_;  // per signal + satellite: no search before this (ms)
    // a second signal's turn given: the newcomer -> (the one that gave it, when); lost within
    // SEC_TURN_PROVE_MS, the turn goes back (no SEC_AGAIN_MS wait for the one that gave it)
    std::map<int, std::pair<int, double>> turn_from_;
    struct Reacq {
        Target t;
        double fc = 0;              // its carrier when it was lost
        double until = 0;           // ms
    };
    std::vector<Reacq> reacq_;      // lost satellites: searched first, near their Doppler
    // a ranging satellite the receiver held and let go - lost (a gap, a blockage), released by the
    // governor, dropped by a slot rule: re-taken first (acquisition_multi, before every other search)
    // while a free slot is there for it - narrow around its orbit's Doppler (or where it was, moved
    // by the oscillator), the fix's satellites first by their worth (GNSS_RETAKE=0: off)
    struct Held {
        Target t;
        double fc = 0, clock_hz = 0;   // its carrier and the oscillator's offset when it went (clock: NaN unknown)
        double t_ms = 0, next_ms = 0;
        double worth = -1;          // its HDOP worth in the fix then (fix_worth), -1 not in it
        double cn0 = 0;
        int tries = 0;
        bool gov = false;           // released by the governor: held while it trims (its age from its end)
        bool rule = false;          // dropped by a slot rule (make_room): after the lost / released ones
    };
    std::map<int, Held> held_;      // per signal + satellite (tkey)
    void hold(const Channel& c, double now, double first_ms);
    int free_slots(const Target& t) const;   // room_for's free slots alone (nobody's slot taken)
    // an SBAS GEO received (its messages decoded) and lost - a blockage: it comes back where
    // it was (its Doppler barely moves), but the next deep pass reaches it only after minutes.
    // For 10 min a lost satellite's search (reacq_) around that carrier every 5 s
    struct GeoLost {
        Reacq r;                    // its target and carrier when lost
        double clock_hz = NAN;      // the oscillator's offset then (its carrier follows it)
        double t_ms = 0, next_ms = 0;
    };
    std::map<int, GeoLost> geo_lost_;   // per signal + satellite (tkey)
    // a PRN dropped for decoding nothing (false_lock: Galileo E1 without a page or an orbit):
    // per signal + satellite (tkey) its carrier then (Hz at baseband) and until when (ms) a
    // search finding it there again is refused
    std::map<int, std::pair<double, double>> nopage_;
    // aided searches that can't be trusted for good (a wrong station location, orbit
    // or clock offset): per signal + satellite (tkey) the times its orbit put it
    // below the horizon, and the narrow searches in a row that missed it - every
    // BELOW_BLIND-th / after AID_MISS_BLIND such it is searched blind instead
    std::map<int, int> below_n_, aid_miss_;
    bool second_on_ = false;        // a second-signal search of this tracked satellite is collected
    Sig second_sig_ = Sig::GPS_CA;
    int second_prn_ = 0;
    double second_next_ms_ = 0;
    size_t second_rr_ = 0;
    // a second signal found once, to be found again (run_job; key 0 = none)
    struct SecondPend {
        int key = 0;
        double dcode = 0, dfreq = 0, t_ms = 0;
    };
    SecondPend second_pend_;
    // acquisition_multi: the search whose block is being collected
    struct Job {
        enum Kind { NONE, PASS, REACQ, SECOND, AUDIT } kind = NONE;   // AUDIT: an audit_mem_ satellite found again
        Target t;
        Sig lead = Sig::GPS_CA;     // its list
        int K = 1, Kc = 1, pass = 0;
        double centre = 0, span = 0, cost = 0;
        double fc = 0, until = 0;   // REACQ: its carrier when lost, how long it is searched for
        bool held = false;          // REACQ: a held_ satellite's re-take
        bool aided = false;
        int aid = 0;                // aid_of's: 1 its orbit, 2 the same satellite on another signal
        bool wide = false;          // SECOND of an FDMA channel: its whole Doppler range (centre, span)
        bool sec = false;           // a secondary code wiped (sv_time_at aligns the blocks: K x Kc coherent)
        int extra = 0;              // periods collected beyond K x Kc (the alignment's offset)
        bool audit = false;         // PASS: a satellite with no slot (room_for), searched for its signature
        bool near = false;          // PASS: the search again of a near-miss (run_job; not again)
    };
    Job job_;
    std::vector<Job> near_;         // pass near-misses: the same search on later samples (until = ms)
    // The audit (m >= 2, several lists): a satellite a list's pass can't give a slot is searched
    // anyway, at the pass-0 integration; found, its per-antenna correlations over the rings
    // (acq_capture) go out as an AcqSig, and it is found again every AUDIT_EVERY_MS around where
    // it was (Job::AUDIT, cheap) instead of in the passes - so a spoofer of a system that gets no
    // slot (B1C beside a rich L1 sky at cpu 1, Galileo at cpu 0) still shows its PRNs' one direction.
    // A hit with a slot free by then starts the channel as a pass's would
    struct AuditMem {
        Target t;
        double fc = 0;              // its carrier when last found (Hz at baseband)
        double t_ms = -1e18, next_ms = 0;
        int hits = 0;               // times found
        int miss = 0;               // searches in a row that didn't find it there
        std::shared_ptr<const Replica> rep;   // a band-limited code's replica (kept: built once)
    };
    std::map<int, AuditMem> audit_mem_;   // per signal + satellite (tkey)
    bool audit_ok(const Target& t) const;   // t may be searched with no slot (the audit)
    void audit_hit(const Target& t, const AcqResult& r);
    // per-antenna prompts of satellite t found at r (code start in acq_buf_'s samples, carrier)
    // over the code periods still in the antennas' rings, in pieces of <= 2 ms; false: too few
    bool acq_capture(const Target& t, const AcqResult& r, const Replica* rep, SpatialCap* cap) const;
    // AcqAid::FIX: the lists all of whose signals are such (build_targets) - their satellites,
    // and the ones that are there now: only once the receiver has its own fix and an orbit
    // puts one of their satellites above the horizon (checked every second)
    struct Gated {
        Sig lead = Sig::GPS_CA;
        Target t;
    };
    std::vector<Gated> gated_;
    std::vector<Sig> gate_open_;
    double gate_check_ms_ = 0;
    bool gate_open(Sig lead) const;
    // the cross-correlation estimates' sampled codes (one period at FS, the loops' component)
    mutable std::map<long long, std::vector<float>> smp_;

    double now_ms() const { return static_cast<double>(end_) / FS * 1000.0; }
    bool overlaps_bad(uint64_t a, uint64_t b) const;
    void track(Channel& c);
    bool epoch(Channel& c);
    void correlate_hard(Channel& c, uint64_t n0, size_t len, bool want_ant);
    void correlate_bl(Channel& c, uint64_t n0, size_t len, bool want_ant);
    void capture_add(Channel& c, const std::complex<double>* pa, uint64_t n0, uint64_t n1, size_t len);
    void loops(Channel& c, double T);
    // a coasted epoch: the code rate the carrier gives (no DLL correction carried), the clock since
    // the coast restarted
    // the code's rate in a coast: the carrier's, times the receiver's common code-rate bias - carrier
    // aiding is exact only while the sample clock and the LO share one crystal: heimdall's lag servo
    // moves the sample clock alone (the resampler, ~0.3 ppm), so the DLL held a steady correction
    // that a coast by the carrier alone dropped - every channel came out of a told burst -0.53..-0.76
    // samples off, of a 5 s told gap ~-4 (coast_step measured it after the fact)
    void coast_aided(Channel& c) const {
        c.code_rate = c.chip_hz * (1 + c.doppler() / c.carrier_hz) * (1 + rate_bias_);
        c.since_coast_ms = 0;
        c.step_err = 0;
        c.step_n = 0;
        // (no evidence window straddles a coast: the C/N0, lock and coherent sums start over)
        c.s_acc = c.n_acc = c.pli_acc = 0;
        c.acc_n = c.pli_n = 0;
        c.ic = c.qc = 0;
        c.icn = 0;
    }
    void wipe(Channel& c, int64_t k);     // the secondary code / the decoder's known signs off epoch k's prompts
    void sec_test(Channel& c);            // the secondary code's synchronisation / its check
    bool start_channel(const AcqResult& r, const Target& t);   // false: no slot for it
    Channel* slot_for(const AcqResult& r, const Target& t);   // the free slot a new channel takes (nullptr: none)
    // a new channel's carrier refined before the pull-in: the prompt's second half
    // against its first half over the code periods still in the ring (no sign flips
    // inside a period: four quadrants, +-1 / T) - the search's bins are 1 / 2T apart,
    // the pull-in's two-quadrant FLL of a signal whose sign flips each epoch holds
    // only +-1 / 4T (Galileo E1 +-62 Hz, B1C +-25 Hz); a 1 ms code with symbols
    // shorter than 20 ms (SBAS, GLONASS, B1I, L1S): its search's 500 Hz bins against
    // the FLL's +-250 Hz
    double refine_freq(const Channel& c) const;
    // all slots used: a channel the new satellite (found at cn0 dB-Hz) may replace (nullptr: none;
    // never an SBAS GEO - those have their own GEO_SLOTS)
    Channel* make_room(const Target& t, double cn0, int i);
    // ... its index (-1: none), nothing dropped; ahead: asked before the search (room_for). *need_proof
    // (out): the victim is a proven channel's slot - one only a proven newcomer may take (else a channel
    // that gives the fix nothing: a second signal past its slots, useless())
    int victim_of(const Target& t, double cn0, bool ahead = false, bool* need_proof = nullptr, bool proven_only = false) const;
    // a GEO newcomer's victim (index, -1: none): a GEO silent 10 s+ (no proof needed), else one 6 dB
    // weaker than cn0 (*need_proof) - never the one whose corrections the fix uses
    int geo_victim(double cn0, bool* need_proof, bool proven_only = false) const;
    bool prob_free() const;   // a probation slot free
    int corr_geo() const;
    bool unhealthy(int key) const;            // its ephemeris (decoded lately) says unhealthy
    bool stale(const Channel& c) const;       // a find not proven in PROB_MAX_MS in a regular slot (victim_of: any find's)
    bool prob_expired(const Channel& c) const;   // a probation slot's channel past PROB_MAX_MS (housekeeping releases it)
    bool useless(const Channel& c) const;     // a ranging channel that gives the fix nothing and won't (victim_of)   // the SBAS GEO whose corrections the fix uses (sbas_corr; 0: none)
    bool room_for(const Target& t) const;   // a slot free, or one make_room would give it (else not searched)
    void step_body();
    std::vector<uint32_t> ch_ends_, ch_gen_;   // per slot: ends through end_ch, starts (start_channel)
    struct StepLive {
        bool live;
        uint32_t gen, ends;
    };
    std::vector<StepLive> step_live_;
    void trim();   // max_ch lowered (the cpu option): the least valuable channels over it released
    std::string data_slots_why() const;   // (trim's reason when the data slots shrink)
    int trim_max_ = -1;   // max_ch when trim last found nothing over it (a lower one: the cpu option; -1 not yet)
    bool trim_data_ = false;   // a data slot's satellite kept as a ranging one this round
    // a free slot isn't t's: its system has fewer than 2 satellites (tracked + being searched again)
    // while a ranging satellite of a system with 2+ waits for its re-acquisition (reacq_: every
    // satellite is lost at once at a recording's loop seam / a blockage - a lone B1C satellite, or
    // one the audit holds, took QZSS's slot there, and the fix lost a clock group's satellites)
    bool newcomer_waits(const Target& t) const;
    struct LostSat {
        Target t;
        double t_ms = 0;            // when it was lost
    };
    std::map<int, LostSat> lost_;   // ranging satellites lost from tracking lately, per signal + satellite (tkey)
    bool xcorr_suspect(const AcqResult& r, const Target& t) const;   // a stronger tracked signal's cross-correlation
    // a young channel explained by another (stronger) signal's predicted cross-correlation
    // (codes not of the C/A family; worked out every 100 ms); *by = that channel
    bool xc_computed(Channel& a, const Channel** by);
    // how much of signal a (code pa, as received) shows in a correlator of signal b
    // (code pb) whose code period starts lag samples after a's, the carriers df Hz
    // apart (a's - b's): |sum a b e^(j 2 pi df n / FS)|^2 over b's period against a
    // matched correlation's (1 = 0 dB), the most of three neighbouring samples.
    // win >= 0: summed over a search's period that starts at b's sample win (time
    // order), and also with a's sign flipped at its epoch's start inside it (data /
    // secondary-code chips: a partial correlation, up to ~2 dB over the full
    // period's for B1I) - the larger of the two
    double xc_power(Sig sa, int pa, Sig sb, int pb, double lag, double df, double win = -1) const;
    const std::vector<float>& code_samples(Sig s, int prn) const;
    // a second-signal search's peak r is another signal of channel c's PRN (not its
    // own code's sidelobe, not another signal's cross-correlation); code0 = c's code start
    bool second_real(const Channel& c, const AcqResult& r, double code0) const;
    void acquisition();
    void acquisition_multi(double now);
    void run_job();
    // the input's timing across a told burst / gap: heimdall's calibration bursts move the samples
    // (the key-window capture: every C/A channel came out of each burst 0.3 chip late, every BOC one
    // on its peak's flank - the side-peak guard moved those the wrong way, then back; the Pi's
    // satellites left the fix 2-4 s after each burst) - the tracked C/A-like channels' DLL errors
    // after it, one value for all, move every channel at once (coast_step)
    void coast_step();
    uint64_t cs_end_ = 0;   // the burst / gap the step is for (its end)
    int cs_n_ = 0;          // steps taken for it (-1: done)
    double cs_sum_ = 0;     // samples moved for it
    uint64_t cs_b0_ = 0;    // its start (spans merged: the first one's)
    bool cs_cal_ = false;   // a calibration burst (flagged samples) in it - else a told gap
    // the tracked satellite whose second-signal check is due (acquisition_multi; nullptr: none)
    const Channel* second_pick(double now) const;
    // the aid for target t (SigDef::acq_aid): 2 = the same satellite on another
    // signal, 1 = its orbit (an ephemeris / almanac), 0 = none (a blind search);
    // *below: its orbit puts it under the horizon (0 then - acquisition_multi skips
    // it or, from the station's location only / every BELOW_BLIND-th time, searches
    // it blind)
    int aid_of(const Target& t, double* centre, double* span, bool* below) const;
    // the satellite's clock time (its system's seconds of week) of the signal that
    // reaches the receiver at sample n - from the receiver's own fix (Aid::pos_fix)
    // and its orbit (an ephemeris in its fit, else an almanac): ~ us, so the code
    // epochs and a secondary code's chips are known (B1I D1's NH: 10 ms coherent
    // aided searches instead of 1 ms ones); false: not known well enough
    bool sv_time_at(const Target& t, double n, double* tsv) const;
    // the phase lock's limit of channel c for its coherent sums' length (Channel::pli_lock)
    double pli_limit(const Channel& c) const;
    void housekeeping();
    // the false-lock watchdog of a tracked channel (receiver.cpp): its carrier moved off a
    // false lock, or the channel dropped (true)
    bool false_lock(Channel& c, double now);
    void build_targets();
    AcqList* list_of(Sig s);   // the list a signal is searched in (nullptr: not searched)
    bool alone_ = false;       // GPS + SBAS alone (build_targets): the GPS receiver as it was
    // a signal refined before its pull-in and watched for a false lock as SigDef::pull_refine
    // asks - and GPS / QZSS C/A (with GPS + SBAS alone too)
    bool pull_refine(const SigDef& d) const;
    double centre_of(const Target& t) const;   // the search's centre (Hz at baseband)
    bool ranging_tracked(int key) const;       // the satellite is tracked on a signal that goes into the fix
    static int tkey(Sig s, int prn) { return sig_index(s) * 10000 + prn + 100; }
    bool retry_ok(const Target& t, double now) const {
        auto it = retry_at_.find(tkey(t.sig, t.prn));
        return it == retry_at_.end() || it->second <= now;
    }
    bool tracked(int prn, Sig s) const;   // a channel of signal s on code prn (GLONASS: channel k)
};

}  // namespace gnss
