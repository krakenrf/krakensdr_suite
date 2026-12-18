// The GNSS receiver: rings, tracking, acquisition scheduling (receiver.hpp)

#include "receiver.hpp"
#include "linalg.hpp"
#include "pvt.hpp"
#include "sbas.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <random>

namespace gnss {

namespace {

constexpr double CN0_LOCK = 25.0;      // dB-Hz: under this for LOSS_MS = lost
constexpr double LOSS_MS = 1500;
constexpr double PULL_IN_MS = 300;     // FLL alone, then the PLL
constexpr double PULL_IN_MAX_MS = 2500;
constexpr double ACQ_MAX_AGE_S = 0.8;  // a collected block is searched for at most this long
constexpr double SECOND_EVERY_MS = 2500;
constexpr double SECOND_PEAK_RATIO = 1.15;   // a second signal's peak over its best elsewhere (the passes' hits): at most = a line
constexpr double ROW_LINE = 1.2;       // ... its Doppler row's mean over the grid's: more = a line (second_real)
constexpr double SECOND_MAIN_DB = 4;   // ... the tracked one in the same block within this of its C/N0
constexpr double SECOND_MAIN_BOC_DB = 4;   // ... + this for a BOC code (its peak on the sample grid)
constexpr double SECOND_MAIN_MIN = 30; // ... and at least this (dB-Hz)
constexpr double SIDE_EVERY_MS = 20;   // ... checked this often (every epoch while one is above)
constexpr double SIDE_GUARD_MS = 50;   // BOC: a side correlator above the prompt this long = on a side peak
// ... or its power summed over SIDE_SUM_N checked epochs over SIDE_SUM_RATIO x the prompt's (the
// channel's C/N0 at least SIDE_SUM_CN0 - a side peak reads ~6 dB under the signal; noise alone 1:1);
// GNSS_SIDE_SUM=0: the run alone (as before)
constexpr int SIDE_SUM_N = 40;
constexpr double SIDE_SUM_RATIO = 1.6, SIDE_SUM_CN0 = 27;
constexpr double SIDE_MIN_CN0 = 20;   // ... the run's rule: its channel's C/N0 at least this
// ... and at least SIDE_RUN_MIN wins in a row (SIDE_GUARD_MS alone was 5 at 10 ms epochs: L1C / B1C
// at 30 dB-Hz moved off the main peak and back within 0.2 s); none while a channel re-converges
// after a coast (COAST_GRACE_MS)
constexpr int SIDE_RUN_MIN = 10;
// coast_step: the C/A-like channels' first COAST_STEP_EP epochs after a burst (at least
// COAST_STEP_CN0, three channels at least, within COAST_STEP_MS of its end), their median moved
// every channel when over COAST_STEP_MIN samples and the channels agree within COAST_STEP_MAD; at
// most COAST_STEP_N times (the discriminator reads short past half a chip: the rest the next time);
// bursts / gaps up to COAST_STEP_SPAN_S (a long coast's errors are each satellite's own). Only
// channels whose steady lag is known (COAST_STEP_SS_MS of settled tracking: err_ss), a move only
// past what the median resolves (3 x its spread / sqrt n; the Pi's channels under 90 s old moved
// -0.13 / +0.15 / -0.05 after a plain gap - noise), a span within COAST_STEP_MERGE_S of the last
// one's end counted with it (one line per event)
constexpr double COAST_STEP_MS = 400;
constexpr int COAST_STEP_EP = 3;
constexpr double COAST_STEP_CN0 = 33;
constexpr double COAST_STEP_MIN = 0.12, COAST_STEP_MAD = 0.3;
constexpr int COAST_STEP_N = 3;
constexpr double COAST_STEP_SS_MS = 5000, COAST_STEP_MERGE_S = 1.0;
constexpr double COAST_STEP_SPAN_S = 2.5;
bool side_sum_on() {
    static const bool on = !(getenv("GNSS_SIDE_SUM") && std::string(getenv("GNSS_SIDE_SUM")) == "0");
    return on;
}
constexpr double FDMA_KEY_S = 7200;    // a channel k's satellite (a decoder named it) is assumed on it this long
constexpr int SEC_TEST_EP = 50;        // the secondary code is tested every this many epochs
constexpr double SEC_SYNC_M = 0.6;     // ... found: this share of the prompts' magnitudes fits one phase ...
constexpr double SEC_LOST_M = 0.3;     // ... lost: under this three tests in a row

constexpr double XC_MARGIN_DB = 6;     // a candidate this close to a predicted cross-correlation peak is one
constexpr double AID_EPH_HZ = 300;     // an aided search's span: around a Doppler from an ephemeris ...
constexpr double AID_ALM_HZ = 1000;    // ... an almanac
constexpr double AID_SAME_HZ = 100;    // ... the same satellite tracked on another signal
constexpr double BELOW_DEG = -5;       // an orbit this far under the horizon: not searched
constexpr double BELOW_RETRY_MS = 60000;
constexpr int BELOW_BLIND = 4;         // ... but every 4th time searched blind (a wrong / spoofed fix)
constexpr int AID_MISS_BLIND = 2;      // narrow searches in a row that missed: then once blind
constexpr double ALM_MAX_S = 3 * 86400.0;   // an almanac older than this isn't used (toe: seconds of week)
constexpr double REPLACE_DB = 3;       // every slot used: a satellite this much stronger takes one without an ephemeris ...
constexpr uint64_t REPLACE_MIN_MS = 2000;   // ... tracked at least this long (its C/N0 measured)
constexpr int KEEP_SYS = 6;            // several systems: one keeps this many slots of its satellites (make_room)
constexpr int KEEP_MIN = 4;            // ... and no system is taken below this many for one without an ephemeris
constexpr uint64_t ON_WAY_MS = 60000;  // ... nor a satellite with bit / frame sync and no ephemeris yet, tracked under this
constexpr double STRONG_DB = 6;        // ... nor one this much stronger than the one found
constexpr uint64_t SEC_ROTATE_MS = 60000;   // a second signal in its SEC_SLOTS: tracked this long, it gives its turn ...
constexpr double SEC_AGAIN_MS = 300000;     // ... and waits this long for the next (receiver.hpp) ...
constexpr double SEC_PULL_MS = 1000;        // a new second signal's first second: no searches beside it (governed)
// a second signal's search, governed: at most SEC_ACQ_K_GOV blocks - the aided deep pass's 16 x 10 ms
// of L1C was ONE call of 163 ms CPU on the x86 at --cpu-pace 1.7 (0.28 s paced: its window at 1.1-1.3 x
// real time in 10 of 19 acquisitions over 20 minutes, at pace 3 2.1-2.3 x with a 0.6 s backlog) - the
// Pi's three overflows came within 0-2 s of one. 40 ms coherent: ~16 dB after correlation at 30 dB-Hz
// (the Pi's L1C / L1S were 35-46 dB-Hz; a weaker one isn't worth the CPU on a governed machine)
constexpr int SEC_ACQ_K_GOV = 4;
constexpr double SEC_WARM_MS = 500;   // (sec_warm: one replica built at most this often)
constexpr double SEC_TURN_PROVE_MS = 20000; // ... unless the newcomer ends within this: the turn back (9b11a460 on the Pi:
                                            // J03-L1S gave its turn to G08-L1C at 25 dB-Hz, lost 2 s later; J03-L1S
                                            // then sat out the whole run)
constexpr double EMPTY_SHARE = 0.25;   // ... a list none of whose satellites two passes found: this part of its share
constexpr uint64_t FALSE_LOCK_MS = 3000;     // a sign of a false lock this long: the carrier refined (false_lock) ...
constexpr uint64_t FALSE_LOCK_AGAIN_MS = 2000;   // ... and again every this long while it stays
constexpr uint64_t NOPAGE_MS = 30000;  // Galileo E1 without an orbit of its satellite: no I/NAV page this long = no satellite ...
constexpr double NOPAGE_CN0 = 36;      // ... under this C/N0 (dB-Hz) ...
constexpr double NOPAGE_KEEP_MS = 600000;   // ... its carrier remembered this long ...
// A find's Doppler with the oscillator's offset taken out (once a fix knows it) beyond what a
// satellite can show is a false one (the roof: G10 at -10060 Hz, S140 at -5047 Hz - the search
// range's edge, a GEO 4 kHz from every real one). A static receiver sees a MEO / IGSO satellite's
// range rate up to ~930 m/s = 4.9 kHz at L1 (GLONASS 5.0 kHz at 1602 MHz), a GEO's (SBAS: an
// inclination of a few degrees) under ~30 m/s = 150 Hz; + a vehicle's 30 m/s (160 Hz), the fix's
// oscillator estimate (~50 Hz) and the search's frequency step (<= 300 Hz). Measured on the roof's
// 200 s and 20-minute captures (1481 finds; the oscillator +1150 Hz, where the GEOs sat): every
// find that decoded within 515 Hz (168 GEO finds) / 4.68 kHz (892 others) of it; the 33 beyond
// the bound never decoded (GPS -8.3 ... +11.2 kHz, QZSS +7.0 kHz, GEOs 1.3-11 kHz off).
// Self-test "Doppler bound".
constexpr double DOP_MEO_HZ = 5500, DOP_GEO_HZ = 600;   // at L1 (scaled by the carrier)
constexpr double NOPAGE_HZ = 150;      // ... and a search finding the PRN within this of it again refused
// the audit (receiver.hpp AuditMem): a satellite found with no slot is found again this often
// (its first AUDIT_FAST finds: the one-direction test wants 3 signatures), then every AUDIT_SLOW_MS ...
constexpr double AUDIT_EVERY_MS = 2000;
constexpr double AUDIT_GAP_MS = 1000;   // prot_slow: x (prot_slow - 1) between two audit searches
constexpr double NEAR_MT = 0.85, NEAR_SR = 1.2, NEAR_MS = 1500;   // run_job: a pass's near-miss searched again
constexpr double COLD_PROT_DELAY_MS = 8000;   // acquisition_multi: a cold start's first passes before the second signals / audit
constexpr double COLD_PROT_SLOW = 2;   // acquisition_multi: the second signals / audit before the first fix, the searches cut
constexpr int FIX_MIN_KEEP = 5;   // shed_rank: the fix's own, shed last
constexpr int PROT_PER_SYS = 4;   // shed_rank: protection - of a system with none in the fix, its strongest
// a second signal (L1C, L1S) past its SEC_SLOTS borrows a free ranging slot only while SEC_BORROW_FREE
// more stay free - trim releases it when the ranging satellites need the slot: borrowing the last
// free one made a loop (the Pi's G11-L1C acquired and "released: fewer channels" 15 times in 20
// minutes, every 15-75 s, a search and a pull-in each)
constexpr int SEC_BORROW_FREE = 1;
constexpr int AUDIT_FAST = 3;
constexpr double AUDIT_SLOW_MS = 5000;
constexpr double AUDIT_SPAN_HZ = 150;  // ... within this of its last carrier (+ 1 / 4T) ...
constexpr double AUDIT_INT_MS = 8;     // ... over this much signal (pass 1's coherent blocks) ...
constexpr int AUDIT_MISS = 3;          // ... until it is missed this many times in a row (the passes look again)
constexpr double AUDIT_KEEP_MS = 60000;   // (not found for this long: forgotten)
constexpr size_t AUDIT_MAX = 16;       // satellites remembered at once
constexpr int AUDIT_PIECE_MS = 2;      // its prompts in pieces of at most this (a Doppler off by a bin's half: <= 0.2 dB)
// a ranging satellite lost from tracking keeps a free slot from a satellite whose clock group has
// fewer than 2 this long (newcomer_waits; reacq_'s 4 s didn't always find QZSS again - its list's
// quarter share waited for credit - and a lone B1C satellite took its slot for the rest of the loop)
constexpr double LOST_GUARD_MS = 20000;
// a ranging channel whose decoder found no time (frame sync) in this long gives its slot to a
// ranging newcomer first (victim_of; useless) ...
constexpr uint64_t DEAD_MS = 60000;
// A find's probation (Channel::proven, Receiver::proof): PROVE_LOCK_MS of phase lock in a row, its
// young cross-correlation tests passed (the first 3 s: xc_from_ms), not reconverging - or its data's
// time; an SBAS GEO / L1S channel a message. The roof's captures (45 s x 20 starts, 200 s, 20 min):
// every channel that went on to decode had 1 s of lock 1.0-2.2 s after its start, so proof came
// 3.2-3.5 s after it (p99 3.5 s; 28-34 dB-Hz weak scenes the same); no false find ever held 0.5 s of
// lock (they died in 0.1-3.0 s, or held a free slot 8-18 s at 26-28 dB-Hz with no lock). Not proven
// in PROB_MAX_MS a probation slot's channel is released; one in a regular slot stays - the loss
// tests decide, as for any channel - but any find may take its slot (victim_of: stale). A release
// of one in a free slot under 32 dB-Hz cost the weak-GPS sky with a +3 ppm oscillator its G05 (29-31
// dB-Hz, no phase lock for 8 s, then frame sync): first fix 70 s, not 52. A find on a whole-kHz line (C/A family: the same Doppler for SBAS / QZSS)
// of a XC_PROVE_DB stronger proven channel proves only by its data (a cross-correlation locks and
// carries the strong one's bits: lock is no proof there)
constexpr int64_t PROVE_LOCK_MS = 1000;
constexpr uint64_t PROVE_XC_MS = 3000;
constexpr uint64_t PROB_MAX_MS = 8000;
constexpr double XC_PROVE_DB = 15;
// the re-take (held_): HELD_MS long; searched every HELD_FAST_MS the first HELD_FAST_FOR_MS, then
// every HELD_SLOW_MS; without its orbit HELD_SPAN_HZ around where it was + HELD_DRIFT_HZ_S a second
// since (a satellite's Doppler moves < 1 Hz/s at L1), at most HELD_SPAN_MAX_HZ
constexpr double HELD_MS = 60000, HELD_FAST_MS = 1000, HELD_FAST_FOR_MS = 15000, HELD_SLOW_MS = 3000;
constexpr double HELD_SPAN_HZ = 400, HELD_DRIFT_HZ_S = 4, HELD_SPAN_MAX_HZ = 1000;
constexpr int HELD_FRESH = 3;
static bool retake_on() {
    static const bool on = !(getenv("GNSS_RETAKE") && std::string(getenv("GNSS_RETAKE")) == "0");
    return on;
}
// GNSS_PROBATION=0: no probation (every find proven at once, takes a slot as before - an A/B switch)
static bool probation_on() {
    static const bool on = !(getenv("GNSS_PROBATION") && std::string(getenv("GNSS_PROBATION")) == "0");
    return on;
}
constexpr double OSNMA_UNKNOWN_MS = 30000;   // (an OSNMA sender not known yet: kept this long - data_keep)
// ... as one whose ephemeris says unhealthy (decoded within this long; such a satellite takes
// only a free slot)
constexpr double UNHEALTHY_KEEP_S = 4 * 3600.0;

// The C/A family's cross-correlation guards (SigDef::xc_lines on both signals:
// 1023-chip codes of 1 ms - GPS, SBAS, QZSS, NavIC L5): a strong signal's code
// correlates with another of the family at -21..-24 dB on lines 1 kHz apart -
// within tol of such a line from a signal margin dB stronger is suspect (the
// GPS receiver's rules). Every other pair: xc_power
bool on_line(double df, double tol) { return std::fabs(df - 1000.0 * std::round(df / 1000.0)) < tol; }
bool line_pair(const SigDef& a, const SigDef& b) { return a.xc_lines && b.xc_lines; }

// a satellite's second signal (not ranging, not SBAS: L1C beside its C/A, QZSS L1S): SEC_SLOTS of
// them beside the others (receiver.hpp), the satellites taking turns - the one tracked longest,
// SEC_ROTATE_MS or more, gives its slot (its index; -1 none)
bool second_sig(const SigDef& d) { return !d.in_pvt && d.sys != Sys::SBAS; }
int sec_turn(const std::vector<Channel>& ch) {
    int v = -1;
    for (size_t i = 0; i < ch.size(); i++)
        if (ch[i].st != ChState::IDLE && second_sig(*ch[i].def) && ch[i].ms() >= SEC_ROTATE_MS && (v < 0 || ch[i].ms() > ch[static_cast<size_t>(v)].ms()))
            v = static_cast<int>(i);
    return v;
}

// a satellite's name in the events: a second signal of it (not its ranging one:
// L1C beside C/A, L1S) with its tag - "G05-L1C" (decoder.cpp's chan_id)
std::string sig_name(int key, const SigDef& d) { return !d.in_pvt && d.sys != Sys::SBAS ? sat_name(key) + "-" + d.tag : sat_name(key); }

// a pass's search of signal d: 8 blocks x 1 ms, x 4 ms, then x 10 ms of coherent
// integration for a 1 ms code (the GPS passes); a longer code takes as many of
// its periods (at most acq_kc_max coherent) as give the same integration time -
// B1C's pass 0 is one 10 ms period, not eight
void pass_params(int pass, const SigDef& d, int* K, int* Kc) {
    const int kc_ms = pass == 0 ? 1 : pass == 1 ? 4 : 10;
    *Kc = std::clamp(kc_ms / d.period_ms, 1, d.acq_kc_max);
    if (pass >= 1 && d.acq_blocks_deep) *K = d.acq_blocks_deep;
    else *K = std::max(1, static_cast<int>(std::llround(8.0 * kc_ms / (d.period_ms * *Kc))));
}

// the secondary code's test window: four periods, 100 .. 400 epochs
size_t sec_window(const SecCode& s) { return std::clamp<size_t>(4 * s.code.size(), 100, 400); }

// how far refine_freq's estimate holds (Hz): 0.75 / T, a pilot with a secondary code 0.95 / T
// (start_channel says why)
double refine_max_hz(const Channel& c) { return (c.def->pilot && !c.sec.code.empty() ? 950.0 : 750.0) / c.pms; }

// the code with one chip either side (index + 1); a code shorter than chips
// (the noise correlator's of another family) is repeated
void make_ext(const std::vector<int8_t>& code, int chips, std::vector<float>& ext) {
    const int n = static_cast<int>(code.size());
    ext.assign(static_cast<size_t>(chips) + 3, 0.0f);
    if (n == 0) return;
    auto at = [&](int i) { return static_cast<float>(code[static_cast<size_t>(((i % n) + n) % n)]); };
    ext[0] = at(chips - 1);
    for (int i = 0; i < chips; i++) ext[static_cast<size_t>(i) + 1] = at(i);
    ext[static_cast<size_t>(chips) + 1] = at(0);
    ext[static_cast<size_t>(chips) + 2] = at(1);
}

// a regional satellite's sub-satellite points over its whole orbit, generously: longitudes
// lo .. hi (deg E), latitudes within +-lat - QZSS (QZS-3, PRN 199: the GEO at 127 E; the others
// QZO / GEO 90.5-140 E at up to 41 deg), BeiDou's GEOs (PRN 1-5, 59-63: 58.75-160 E), NavIC
// (GEOs 32.5-131.5 E, IGSOs 55 / 111.75 E at 29 deg); false: anywhere (MEO, IGSO PRNs not fixed)
bool region_of(Sys s, int n, double* lo, double* hi, double* lat) {
    switch (s) {
    case Sys::QZSS:
        if (n == 199) *lo = 125, *hi = 129, *lat = 2;
        else *lo = 85, *hi = 165, *lat = 45;
        return true;
    case Sys::BDS:
        if (n > 5 && n < 59) return false;
        *lo = 55, *hi = 165, *lat = 3;
        return true;
    case Sys::IRN:
        *lo = 25, *hi = 140, *lat = 32;
        return true;
    default: return false;
    }
}
// ... never above REGION_EL_DEG anywhere in that box (at the geostationary height) from P
constexpr double REGION_EL_DEG = -5;
bool out_of_region(Sys s, int n, const Vec3& P) {
    double lo, hi, lat;
    if (!region_of(s, n, &lo, &hi, &lat)) return false;
    for (double la = -lat; la <= lat + 1e-9; la += std::max(1.0, lat / 9))
        for (double lon = lo; lon <= hi + 1e-9; lon += 2.5) {
            double az, el;
            az_el(P, lla_to_ecef(la, lon, 35786e3), &az, &el);
            if (el > REGION_EL_DEG) return false;
        }
    return true;
}

}  // namespace

Receiver::Receiver() { reset(); }

void Receiver::reset() {
    ch.clear();
    ch.resize(MAX_CH);
    ctx.reset();
    clock_hz = NAN;
    bad_.clear();
    gaps_.clear();
    acq_want_ = 0;
    acq_buf_.clear();
    for (auto& L : lists_) L.restart();
    cold_t0_ = -1;
    turn_ = 0;
    loss_ms_.clear();
    acq_credit_end_ = end_;
    retry_at_.clear();
    turn_from_.clear();
    sec_pull_until_ms = sec_warm_next_ms_ = -1;
    geo_lost_.clear();
    nopage_.clear();
    second_on_ = false;
    second_next_ms_ = 0;
    second_pend_ = SecondPend{};
    seconds.clear();
    acq_sigs.clear();
    audit_mem_.clear();
    lost_.clear();
    rekeys.clear();
    reacq_.clear();
    held_.clear();
    near_.clear();
    below_n_.clear();
    aid_miss_.clear();
    // (the fix's satellites are the last band's: kept, the admission took a new band's satellites as
    // past ADMIT_FIX_N in the fix - "found with no slot to track it" with every slot free - and the
    // cold start's protections were off)
    fix_worth.clear();
    // the tracking tuner: where the last locked channel was (trk_home_), the deaf evidence anew
    if (trk_home_ >= 0 && trk_home_ < m_ && trk_home_ != trk_ant_) {
        trk_ant_ = trk_home_;
        acq_buf_.clear();
    }
    trk_epoch_++;
    trk_said_ = false;
    job_ = Job{};
    aid = Aid{};
    acq_stats = AcqStats{};
    gate_check_ms_ = 0;
}

void Receiver::set_band(double rf_hz, const std::array<bool, NUM_SYS>& on) {
    const double rf = std::isfinite(rf_hz) ? rf_hz : L1_HZ;   // unknown: the plugin's fixed frequency
    if (band_set_ && rf == rf_set_ && on == sys_on_ && sig_off == sig_off_) return;
    band_set_ = true;
    rf_set_ = rf;
    rf_ = rf;
    sys_on_ = on;
    sig_off_ = sig_off;
    sigs_.clear();
    for (Sig s : sigs_in_band(rf))
        if (code_available(s) && on[static_cast<size_t>(sig_def(s).sys)] && !sig_off[static_cast<size_t>(sig_index(s))]) sigs_.push_back(s);
    // a signal no longer searched (its system or itself turned off): its channels and searches go
    auto searched = [&](Sig s) { return std::find(sigs_.begin(), sigs_.end(), s) != sigs_.end(); };
    int dropped = 0;
    for (auto& c : ch)
        if (c.st != ChState::IDLE && !searched(c.sig)) {
            c.st = ChState::IDLE;
            dropped++;
        }
    if (dropped) {
        char b[96];
        snprintf(b, sizeof b, "%d satellite(s) dropped: their system or signal is turned off", dropped);
        ctx.notes.push_back(b);
    }
    reacq_.erase(std::remove_if(reacq_.begin(), reacq_.end(), [&](const Reacq& r) { return !searched(r.t.sig); }), reacq_.end());
    for (auto it = held_.begin(); it != held_.end();) it = searched(it->second.t.sig) ? std::next(it) : held_.erase(it);
    if (second_on_ && !searched(second_sig_)) second_on_ = false;
    if (job_.kind != Job::NONE && !searched(job_.t.sig)) {
        job_ = Job{};
        acq_want_ = 0;
    }
    build_targets();
}

void Receiver::build_targets() {
    // one list per SigDef::acq_with present, in Sig order of the leaders (the
    // C/A family first); in each the ranging signals' satellites first in Sig
    // order, then the others (SBAS: geostationary, few, seldom weak). A PRN
    // whose code generator gives no code isn't searched (a module limiting a
    // signal to the satellites that send it)
    std::vector<AcqList> old;
    old.swap(lists_);
    for (Sig s : sigs_) {
        const Sig lead = sig_def(s).acq_with;
        bool have = false;
        for (const auto& L : lists_) have = have || L.lead == lead;
        if (have) continue;
        AcqList L;
        L.lead = lead;
        L.share = sig_def(lead).acq_share;
        lists_.push_back(L);
    }
    std::sort(lists_.begin(), lists_.end(), [](const AcqList& a, const AcqList& b) { return sig_index(a.lead) < sig_index(b.lead); });
    for (auto& L : lists_) {
        for (int last = 0; last < 2; last++)
            for (Sig s : sigs_) {
                const SigDef& d = sig_def(s);
                if (d.acq_with != L.lead || d.in_pvt == (last == 1)) continue;
                if (d.fdma_step_hz != 0) {
                    for (int k : fdma_in_band(d, rf_)) L.targets.push_back({s, k, key_of(d, k), carrier_of(d, k)});
                } else {
                    for (int p = d.prn_lo; p <= d.prn_hi; p++)
                        if (!primary_code(s, p, d.pilot && !d.data).empty()) L.targets.push_back({s, p, key_of(d, p), d.carrier_hz});
                }
            }
        // its costliest search (the deepest pass, the clock unknown): the credit it may save up
        for (Sig s : sigs_) {
            const SigDef& d = sig_def(s);
            if (d.acq_with != L.lead) continue;
            for (int pass = 0; pass <= 2; pass++) {
                int K, Kc;
                pass_params(pass, d, &K, &Kc);
                L.max_cost = std::max(L.max_cost, Acquirer::cost(K, 10000, Kc, period_samples(d), Acquirer::components(s)));
            }
        }
        // a list that was there (a system turned on / off beside it) keeps its
        // passes and credit, and of its pass the satellites still searched
        for (auto& o : old) {
            if (o.lead != L.lead) continue;
            const std::vector<Target> left(o.left.begin() + static_cast<long>(std::min(o.i, o.left.size())), o.left.end());
            AcqList keep = std::move(o);
            keep.targets = std::move(L.targets);
            keep.max_cost = L.max_cost;
            keep.share = L.share;
            keep.left.clear();
            keep.i = 0;
            for (const Target& t : left)
                for (const Target& u : keep.targets)
                    if (u.sig == t.sig && u.prn == t.prn) keep.left.push_back(t);
            L = std::move(keep);
        }
    }
    // a list all of whose signals are AcqAid::FIX is there only while gate_open: before the
    // receiver's own fix the GPS receiver's scheduler runs as it was (gated_: their satellites,
    // for acquisition()'s check every second)
    gated_.clear();
    gate_open_.clear();
    for (size_t j = 0; j < lists_.size();) {
        bool fix = true;
        for (Sig s : sigs_)
            if (sig_def(s).acq_with == lists_[j].lead && sig_def(s).acq_aid != AcqAid::FIX) fix = false;
        if (!fix) {
            j++;
            continue;
        }
        for (const Target& t : lists_[j].targets) gated_.push_back({lists_[j].lead, t});
        if (gate_open(lists_[j].lead)) {
            gate_open_.push_back(lists_[j].lead);
            j++;
        } else {
            lists_.erase(lists_.begin() + static_cast<long>(j));
        }
    }
    if (turn_ >= lists_.size()) turn_ = 0;
    alone_ = lists_.size() == 1 && lists_[0].lead == Sig::GPS_CA;
}

bool Receiver::pull_refine(const SigDef& d) const {
    // GPS / QZSS C/A too: the C/A family's 1 ms code with 20 ms bits, found in the same coarse
    // bins, false-locks the same way - 50 Hz (the tracking FLL's alias) off for good (Tokyo: J07
    // at 43 dB-Hz 53 Hz off its own L1S, G32 at 37; 6 such channels in 16 runs). Beside other
    // lists since the integration; with GPS + SBAS alone too since (the GPS regression's scenes
    // before / after: README, "GPS alone: the pull-in refine")
    return d.pull_refine || (d.xc_lines && !d.pilot && d.sym_ms >= 20);
}

bool Receiver::gate_open(Sig lead) const {
    if (!aid.pos_fix) return false;
    for (const Gated& g : gated_) {
        double centre, span;
        bool below;
        if (g.lead == lead && aid_of(g.t, &centre, &span, &below)) return true;   // (below: 0)
    }
    return false;
}

Receiver::AcqList* Receiver::list_of(Sig s) {
    for (auto& L : lists_)
        if (L.lead == sig_def(s).acq_with) return &L;
    return nullptr;
}

double Receiver::centre_of(const Target& t) const {
    const double fo = t.carrier_hz - rf_;
    if (!std::isfinite(clock_hz)) return fo;
    // the oscillator's offset scales with the carrier (clock_hz is at L1)
    return fo - (t.carrier_hz == L1_HZ ? clock_hz : clock_hz * (t.carrier_hz / L1_HZ));
}

bool Receiver::tracked(int prn, Sig s) const {
    for (const auto& c : ch)
        if (c.st != ChState::IDLE && c.sig == s && c.prn == prn) return true;
    return false;
}

bool Receiver::ranging_tracked(int key) const {
    for (const auto& c : ch)
        if (c.st != ChState::IDLE && c.key == key && c.def->in_pvt) return true;
    return false;
}

bool Receiver::predict(const Eph& e, double carrier_hz, double* el, double* dop) const {
    if (!aid.pos_ok || !aid.time_ok) return false;
    const double tg = aid.t_gps + (static_cast<double>(end_) - aid.n) / FS;
    // (a GLONASS almanac in Kepler form counts GPS seconds of week - eph.hpp)
    const double ts = e.sys == Sys::GLO && e.kind == Eph::Kind::KEPLER ? wrap_mod(tg - 0.075, WEEK_S) : gpst_to_sys(e.sys, tg - 0.075, ctx.tr);
    if (!std::isfinite(ts)) return false;
    Vec3 p, v;
    double dt;
    sat_pos(e, ts, &p, &dt, &v);
    const Vec3 d = p - aid.pos;
    const double r = norm(d);
    if (!std::isfinite(r) || r < 1e6) return false;
    double az;
    az_el(aid.pos, p, &az, el);
    *dop = -dot(v, (1.0 / r) * d) * carrier_hz / C;
    return std::isfinite(*el) && std::isfinite(*dop);
}

int Receiver::aid_of(const Target& t, double* centre, double* span, bool* below) const {
    *below = false;
    const SigDef& d = sig_def(t.sig);
    if (d.acq_aid == AcqAid::NO) return 0;
    // the same satellite tracked on another signal (one oscillator: its Doppler
    // scaled to this carrier); FDMA: once its key is a slot
    if (!glo_is_fcn(t.key))
        for (const auto& c : ch)
            if (c.st == ChState::TRACK && c.key == t.key && c.sig != t.sig) {
                *centre = (t.carrier_hz - rf_) + c.doppler() * (t.carrier_hz / c.carrier_hz);
                *span = AID_SAME_HZ;
                return 2;
            }
    if (d.acq_aid == AcqAid::ONLY) return 0;
    // narrow searches by its orbit missed it twice in a row: this one blind (the
    // station's location, the orbit or the oscillator's offset may be wrong)
    // (AcqAid::FIX: never blind)
    if (auto im = aid_miss_.find(tkey(t.sig, t.prn)); d.acq_aid != AcqAid::FIX && im != aid_miss_.end() && im->second >= AID_MISS_BLIND)
        return 0;
    // its orbit: an ephemeris still in its fit, else an almanac under ALM_MAX_S old
    // (host time since it came; its toe alone can't tell a week); FDMA: the
    // satellites they put on channel k (antipodal pairs share one - the higher)
    bool any = false, from_eph = false;
    double best_el = -90, best_dop = 0;
    auto consider = [&](const Eph& e, bool is_eph) {
        double el, dop;
        if (!predict(e, t.carrier_hz, &el, &dop)) return;
        if (!any || el > best_el) {
            best_el = el;
            best_dop = dop;
            from_eph = is_eph;
        }
        any = true;
    };
    const double tg = aid.t_gps + (static_cast<double>(end_) - aid.n) / FS;
    // (an ephemeris over 8 h old is stale in every system - and GLONASS's tb, a time
    // of day, can't tell a day-old one from a fresh one)
    auto fresh = [&](const Eph& e) {
        return !eph_stale(e, gpst_to_sys(e.sys, tg, ctx.tr)) && (e.t_complete < 0 || ctx.host_t - e.t_complete <= 8 * 3600.0);
    };
    auto alm_ok = [&](const Eph& e) { return e.t_complete < 0 || ctx.host_t - e.t_complete <= ALM_MAX_S; };
    if (d.fdma_step_hz != 0) {
        for (const auto& [k, e] : ctx.eph)
            if (e.sys == d.sys && e.k == t.prn && fresh(e)) consider(e, true);
        for (const auto& [k, e] : ctx.alm)
            if (e.sys == d.sys && e.k == t.prn && !ctx.eph.count(k) && alm_ok(e)) consider(e, false);
    } else {
        auto it = ctx.eph.find(t.key);
        if (it != ctx.eph.end() && fresh(it->second)) consider(it->second, true);
        else if (auto ia = ctx.alm.find(t.key); ia != ctx.alm.end() && alm_ok(ia->second)) consider(ia->second, false);
    }
    // nothing of it decoded yet: its nominal orbit (a GEO's slot, SigDef::nominal) with the
    // Doppler uncertainty it states
    double nom_hz = 0;
    if (!any && d.nominal && d.fdma_step_hz == 0) {
        Eph e;
        nom_hz = d.nominal(t.prn, &e);
        if (nom_hz > 0) consider(e, false);
    }
    if (!any) return 0;
    if (best_el < BELOW_DEG) {   // (the caller decides: skipped or blind)
        *below = true;
        return 0;
    }
    // (the oscillator's offset unknown: a Doppler alone doesn't narrow the search)
    if (!std::isfinite(clock_hz)) return 0;
    *centre = (t.carrier_hz - rf_) + best_dop - clock_hz * (t.carrier_hz / L1_HZ);
    *span = from_eph ? AID_EPH_HZ : nom_hz > 0 ? nom_hz : AID_ALM_HZ;
    return 1;
}

bool Receiver::sv_time_at(const Target& t, double n, double* tsv) const {
    // (the station's location and a satellite's time + a typical transit - the aid
    // before a fix - are off by up to tens of ms: only the receiver's own fix)
    if (!aid.pos_fix || !aid.time_ok || glo_is_fcn(t.key)) return false;
    const double tg = aid.t_gps + (n - aid.n) / FS;
    const Eph* e = nullptr;
    if (auto it = ctx.eph.find(t.key); it != ctx.eph.end() && !eph_stale(it->second, gpst_to_sys(it->second.sys, tg, ctx.tr)))
        e = &it->second;
    else if (auto ia = ctx.alm.find(t.key); ia != ctx.alm.end() && (ia->second.t_complete < 0 || ctx.host_t - ia->second.t_complete <= ALM_MAX_S))
        e = &ia->second;
    if (!e) return false;
    const double ts = gpst_to_sys(e->sys, tg, ctx.tr);
    if (!std::isfinite(ts)) return false;
    // the transit (Earth's rotation during it: < 0.2 us - under a sample)
    double tau = 0.075, dt = 0;
    for (int i = 0; i < 3; i++) {
        Vec3 p;
        sat_pos(*e, ts - tau, &p, &dt);
        const double r = norm(p - aid.pos);
        if (!std::isfinite(r) || r < 1e6) return false;
        tau = r / C;
    }
    *tsv = wrap_mod(ts - tau + dt, WEEK_S);   // t_sv = t + its clock's offset: the code epochs run on its clock
    return std::isfinite(*tsv);
}

const std::vector<float>& Receiver::code_samples(Sig s, int prn) const {
    const long long key = static_cast<long long>(sig_index(s)) * 4096 + prn + 2048;
    auto it = smp_.find(key);
    if (it != smp_.end()) return it->second;
    if (smp_.size() >= 96) smp_.clear();
    const SigDef& d = sig_def(s);
    const int ns = period_samples(d);
    std::vector<float> v(static_cast<size_t>(ns), 0.0f);
    if (d.bandlimit) {
        // (the symmetric band's: an estimate is all this is for)
        if (const auto rep = get_replica(s, prn, d.pilot)) v = rep->sampled(ns);
    } else {
        const auto code = primary_code(s, prn, d.pilot);
        const int n = static_cast<int>(code.size());
        if (n)
            for (int i = 0; i < ns; i++) v[static_cast<size_t>(i)] = code[static_cast<size_t>(static_cast<int64_t>(i) * n / ns)];
    }
    return smp_[key] = std::move(v);
}

double Receiver::xc_power(Sig sa, int pa, Sig sb, int pb, double lag, double df, double win) const {
    const std::vector<float>& A = code_samples(sa, pa);
    const std::vector<float>& B = code_samples(sb, pb);
    const int64_t na = static_cast<int64_t>(A.size()), nb = static_cast<int64_t>(B.size());
    if (!na || !nb) return 0;
    double ea = 0, eb = 0;
    for (float v : A) ea += static_cast<double>(v) * v;
    for (float v : B) eb += static_cast<double>(v) * v;
    ea *= static_cast<double>(nb) / static_cast<double>(na);   // a's energy over b's period
    if (ea <= 0 || eb <= 0 || !std::isfinite(lag) || !std::isfinite(df)) return 0;
    const double w = 2 * M_PI * df / FS;
    const int64_t l0 = std::llround(lag);
    double best = 0;
    if (win >= 0 && std::isfinite(win)) {
        // the search's period in time order from b's sample i0; a's samples before
        // its epoch's start (j wrapping to 0) belong to its previous epoch - the sign
        // may differ there (the strong signal's data / NH chip)
        const int64_t i0 = std::llround(win) % nb;
        const cd st = std::polar(1.0, w);
        for (int64_t dl = -1; dl <= 1; dl++) {
            int64_t i = i0, j = (((i0 + l0 + dl) % na) + na) % na;
            cd z(1, 0), pre = 0, post = 0;
            bool after = false;
            for (int64_t t = 0; t < nb; t++) {
                if ((t & 1023) == 0) z = std::polar(1.0, w * static_cast<double>(t));   // (no drift)
                if (j == 0 && t > 0) after = true;
                const double v = static_cast<double>(A[static_cast<size_t>(j)]) * B[static_cast<size_t>(i)];
                (after ? post : pre) += v * z;
                z *= st;
                if (++i == nb) i = 0;
                if (++j == na) j = 0;
            }
            best = std::max(best, std::max(std::norm(pre + post), std::norm(post - pre)) / (ea * eb));
        }
        return best;
    }
    for (int64_t dl = -1; dl <= 1; dl++) {
        // b's sample i meets a's sample (i + lag) mod na
        int64_t j = ((l0 + dl) % na + na) % na;
        double sr = 0, si = 0;
        cd z(1, 0);
        const cd st = std::polar(1.0, w);
        for (int64_t i = 0; i < nb; i++) {
            if ((i & 1023) == 0) z = std::polar(1.0, w * static_cast<double>(i));   // (no drift)
            const double v = static_cast<double>(A[static_cast<size_t>(j)]) * B[static_cast<size_t>(i)];
            sr += v * z.real();
            si += v * z.imag();
            z *= st;
            if (++j == na) j = 0;
        }
        best = std::max(best, (sr * sr + si * si) / (ea * eb));
    }
    return best;
}

void Receiver::push(const cf* const* x, int m, size_t n, bool cal) {
    if (m != m_) {
        m_ = std::clamp(m, 1, MAX_ANT);
        ant_.clear();
        if (m_ >= 2) ant_.resize(static_cast<size_t>(m_));
        weights_.clear();
        racc_.clear();
        rcov_.clear();
        trk_ant_ = 0;
        trk_home_ = -1;   // (other tuners: what tracked before is no evidence)
        rcnt_ = 0;
        excess_ = 0;
        coh_jn_db_ = -99;
        for (auto& c : ch) c.cap_left = 0;
    }
    // narrowband interference: notched out of every antenna with the same
    // filter (the satellites' phases across the array stay as they were)
    const cf* xs[MAX_ANT];
    for (int k = 0; k < m_; k++) xs[k] = x[k];
    if (!notch_.empty()) {
        for (int k = 0; k < m_; k++) {
            std::vector<cf>& b = nb_[k];
            b.assign(x[k], x[k] + n);
            for (auto& nt : notch_) {
                cf xp = nt.xp[k], yp = nt.yp[k];
                const cf rot = nt.rot, rr = nt.rot * nt.r;
                for (size_t i = 0; i < n; i++) {
                    const cf v = b[i];
                    const cf y = v - cmul(rot, xp) + cmul(rr, yp);
                    xp = v;
                    yp = y;
                    b[i] = y;
                }
                nt.xp[k] = xp;
                nt.yp[k] = yp;
            }
            xs[k] = b.data();
        }
    }
    // the antennas' covariance (every 8th sample): interference above the
    // noise, the power-inversion weights, the captures' noise correction
    if (!cal && m_ >= 2) {
        if (racc_.size() != static_cast<size_t>(m_ * m_)) {
            racc_.assign(static_cast<size_t>(m_ * m_), 0.0);
            rcnt_ = 0;
        }
        for (size_t i = (8 - (end_ & 7)) & 7; i < n; i += 8) {
            for (int a = 0; a < m_; a++) {
                const cf va = xs[a][i];
                for (int b = a; b < m_; b++) {
                    const cf vb = xs[b][i];
                    racc_[static_cast<size_t>(a * m_ + b)] +=
                        cd(va.real() * vb.real() + va.imag() * vb.imag(), va.imag() * vb.real() - va.real() * vb.imag());
                }
            }
            rcnt_++;
        }
        if (rcnt_ >= 0.25 * FS / 8) cov_update();
    }
    const bool pi = m_ >= 2 && static_cast<int>(weights_.size()) == m_;
    cf w[MAX_ANT];
    if (pi)
        for (int k = 0; k < m_; k++) w[k] = std::conj(weights_[static_cast<size_t>(k)]);
    for (size_t i = 0; i < n; i++) {
        const size_t p = static_cast<size_t>((end_ + i) & Ring::MASK);
        cf y;
        if (pi) {
            y = 0;
            for (int k = 0; k < m_; k++) y += cmul(w[k], xs[k][i]);
        } else {
            y = xs[trk_ant_][i];
        }
        trk_.b[p] = y;
    }
    if (m_ >= 2)
        for (int k = 0; k < m_; k++) {
            Ring& r = ant_[static_cast<size_t>(k)];
            for (size_t i = 0; i < n; i++) r.b[static_cast<size_t>((end_ + i) & Ring::MASK)] = xs[k][i];
        }
    if (cal) {
        cal_end_ = end_ + n;
        if (!bad_.empty() && bad_.back().second == end_) bad_.back().second = end_ + n;
        else bad_.push_back({end_, end_ + n});
    }
    while (!bad_.empty() && bad_.front().second + Ring::SZ < end_) bad_.pop_front();
    // acquisition block collection (calibration noise restarts it)
    if (acq_want_ > 0 && acq_buf_.size() < acq_want_) {
        if (cal) {
            acq_buf_.clear();
        } else {
            if (acq_buf_.empty()) acq_t0_ = end_;
            const size_t take = std::min(n, acq_want_ - acq_buf_.size());
            for (size_t i = 0; i < take; i++) acq_buf_.push_back(trk_.b[static_cast<size_t>((end_ + i) & Ring::MASK)]);
        }
    }
    end_ += n;
}

void Receiver::cov_update() {
    const int m = m_;
    std::vector<cd> R(static_cast<size_t>(m * m));
    for (int a = 0; a < m; a++)
        for (int b = a; b < m; b++) {
            const cd v = racc_[static_cast<size_t>(a * m + b)] / std::max(1.0, rcnt_);
            R[static_cast<size_t>(a * m + b)] = v;
            R[static_cast<size_t>(b * m + a)] = std::conj(v);
        }
    std::fill(racc_.begin(), racc_.end(), cd(0));
    rcnt_ = 0;
    if (rcov_.size() != R.size()) {
        rcov_ = R;
        // the tracking stream: CH0 unless another tuner is 3 dB stronger (an active antenna's
        // amplifier shows 8-9 dB of noise over an open tuner: a dead CH0 tracked nothing at all)
        const int b = trk_order().front();
        if (R[static_cast<size_t>(b * m + b)].real() > 2 * R[0].real()) trk_move(b, false);
    }
    else {
        for (size_t i = 0; i < R.size(); i++) rcov_[i] = 0.5 * rcov_[i] + 0.5 * R[i];
        // nothing tracked and no array judged: a tuner 3 dB over the tracking one takes the tracking at
        // once and the searches start over there, as at a cold start - an antenna's amplifier appearing
        // (the bias tee switched on: +8.6 dB on the roof Pi's CH0 while the round robin below sat on CH2
        // for its whole deep pass - the first satellite 90 s after the switch instead of 6 s)
        bool idle = true;
        for (const auto& c : ch) idle = idle && c.st == ChState::IDLE;
        const int b = trk_order().front();
        if (idle && m >= 2 && (arr_.empty() || arr_prior_) && b != trk_ant_ &&
            rcov_[static_cast<size_t>(b * m + b)].real() > 2 * rcov_[static_cast<size_t>(trk_ant_ * m + trk_ant_)].real()) {
            char t[160];
            snprintf(t, sizeof t, "tracking: CH%d's band power %.1f dB over CH%d's with nothing tracked (an antenna there?) - on to it, the searches start over", b,
                     10 * std::log10(rcov_[static_cast<size_t>(b * m + b)].real() / std::max(rcov_[static_cast<size_t>(trk_ant_ * m + trk_ant_)].real(), 1e-30)),
                     trk_ant_);
            ctx.log.push_back(t);
            trk_move(b, false);
            search_again();
        }
    }
    // the array's antennas (set_array): a tuner that receives no sky carries only its own noise -
    // its lower floor (an open tuner's is 8-9 dB under an amplified antenna's) read as a coherent
    // source of +1.7 dB J/N and turned the nulling on (the roof Pi: one antenna on CH0 of five)
    std::vector<int> ix;
    if (arr_.empty())
        for (int i = 0; i < m; i++) ix.push_back(i);
    else
        for (int a : arr_)
            if (a >= 0 && a < m) ix.push_back(a);
    const int q = static_cast<int>(ix.size());
    const int k0 = static_cast<int>(std::find(ix.begin(), ix.end(), trk_ant_) - ix.begin());   // (the tracking stream's)
    if (q < 2 || k0 == q) {   // no array (or not the tracking stream's antenna in it): no nulling
        noise_ = std::max(rcov_[static_cast<size_t>(trk_ant_ * m + trk_ant_)].real(), 1e-30);
        excess_ = 0;
        coh_jn_db_ = -99;
        pi_on_ = 0;
        pi_off_ = 2;
        if (!weights_.empty()) {
            weights_.clear();
            ctx.notes.push_back("Anti-jam off (no array: fewer than 2 antennas receive)");
        }
        return;
    }
    std::vector<cd> S(static_cast<size_t>(q * q)), Cn(static_cast<size_t>(q * q));
    for (int a = 0; a < q; a++)
        for (int b = 0; b < q; b++) S[static_cast<size_t>(a * q + b)] = rcov_[static_cast<size_t>(ix[static_cast<size_t>(a)] * m + ix[static_cast<size_t>(b)])];
    // the coherence: normalised by each antenna's own power (antennas whose floors differ - an
    // antenna weaker than the others, another amplifier - are no coherent source; for equal
    // floors the J/N below is the raw covariance's)
    for (int a = 0; a < q; a++)
        for (int b = 0; b < q; b++) {
            const double d = std::sqrt(std::max(S[static_cast<size_t>(a * q + a)].real(), 1e-30) * std::max(S[static_cast<size_t>(b * q + b)].real(), 1e-30));
            Cn[static_cast<size_t>(a * q + b)] = S[static_cast<size_t>(a * q + b)] / d;
        }
    auto noise_of = [q](const std::vector<double>& lam) {
        double noise = 0;
        const int nn = q >= 3 ? q - 1 : 1;
        for (int i = 0; i < nn; i++) noise += lam[static_cast<size_t>(i)];
        noise /= nn;
        if (q >= 3 && lam[static_cast<size_t>(q - 2)] > 1.3 * lam[0]) noise = lam[0];   // more than one source
        return std::max(noise, 1e-30);
    };
    std::vector<double> lam, lamc;
    std::vector<cd> V;
    herm_eig(S, q, &lam, &V);
    noise_ = noise_of(lam);   // (the nulling's diagonal loading)
    double tr = 0;
    for (int i = 0; i < q; i++) tr += S[static_cast<size_t>(i * q + i)].real();
    excess_ = std::max(0.0, tr / q - noise_);
    herm_eig(Cn, q, &lamc, &V);
    const double nc = noise_of(lamc);
    // (capped as the monitor's JN_MAX: an ADC saturated by one signal has no noise left - +108 dB was read)
    coh_jn_db_ = std::min(60.0, 10 * std::log10(std::max(1e-6, (lamc[static_cast<size_t>(q - 1)] - nc) / (q * nc))));
    // power inversion: on above +3 dB coherent J/N for 1 s, off under -3 dB for 2 s
    if (coh_jn_db_ > 3) {
        pi_on_ += 0.25;
        pi_off_ = 0;
    } else if (coh_jn_db_ < -3) {
        pi_off_ += 0.25;
        pi_on_ = 0;
    }
    // (on after 1 s: a narrowband line is notched within ~0.5 s and needs no null)
    const bool want = anti_jam && (weights_.empty() ? pi_on_ >= 1.0 : pi_off_ < 2);
    if (want) {
        // (on the array's antennas; the others weigh 0)
        std::vector<cd> Rl = S;
        for (int i = 0; i < q; i++) Rl[static_cast<size_t>(i * q + i)] += 0.1 * noise_;
        std::vector<cd> e0(static_cast<size_t>(q), 0.0), wq, w(static_cast<size_t>(m), 0.0);
        e0[static_cast<size_t>(k0)] = 1;
        const bool ok = herm_solve(Rl, q, e0, &wq);
        if (ok)
            for (int a = 0; a < q; a++) w[static_cast<size_t>(ix[static_cast<size_t>(a)])] = wq[static_cast<size_t>(a)];
        if (ok && std::abs(w[static_cast<size_t>(trk_ant_)]) > 0) {
            if (weights_.empty()) {
                char b[128];
                snprintf(b, sizeof b, "Anti-jam on: the array nulls the interference (J/N %+.1f dB)", coh_jn_db_);
                ctx.notes.push_back(b);
            }
            const cd s0 = w[static_cast<size_t>(trk_ant_)];
            weights_.resize(static_cast<size_t>(m));
            for (int i = 0; i < m; i++) {
                const cd v = w[static_cast<size_t>(i)] / s0;   // the tracking antenna's gain and phase kept
                weights_[static_cast<size_t>(i)] = cf(static_cast<float>(v.real()), static_cast<float>(v.imag()));
            }
        }
    } else if (!weights_.empty()) {
        weights_.clear();
        ctx.notes.push_back("Anti-jam off (no interference above the noise)");
    }
}

void Receiver::set_array(const std::vector<int>& a, bool prior) {
    if (a == arr_ && prior == arr_prior_) return;
    const bool was_prior = arr_prior_;
    arr_prior_ = prior;
    if (a == arr_) return;
    arr_ = a;
    if (prior || was_prior) {   // (a prior's tuners: the tracking stays where trk_home_ / the round put it)
        pi_on_ = 0;
        return;
    }
    // (the array judged: the tracking tuner stays while it receives; off one that doesn't, to the
    // strongest that does - its satellites re-acquired)
    if (!a.empty() && std::find(a.begin(), a.end(), trk_ant_) == a.end())
        for (int b : trk_order())
            if (std::find(a.begin(), a.end(), b) != a.end()) {
                trk_move(b, true);
                break;
            }
    // the covariance's eigenvalues of the old set are another array's: the nulling decided anew
    pi_on_ = 0;
}

void Receiver::set_notches(const std::vector<double>& f) {
    std::vector<NotchSt> keep;
    for (double fz : f) {
        bool found = false;
        for (auto& nt : notch_)
            if (std::fabs(nt.f - fz) < 600) {
                keep.push_back(nt);
                found = true;
                break;
            }
        if (found || keep.size() >= 4) continue;
        NotchSt nt;
        nt.f = fz;
        nt.rot = std::polar(1.0f, static_cast<float>(2 * M_PI * fz / FS));
        for (int k = 0; k < MAX_ANT; k++) nt.xp[k] = nt.yp[k] = 0;
        keep.push_back(nt);
        char b[96];
        snprintf(b, sizeof b, "Notch on at %+.1f kHz (every antenna alike)", fz / 1e3);
        ctx.notes.push_back(b);
    }
    bool changed = keep.size() != notch_.size();
    for (const auto& nt : notch_) {
        bool still = false;
        for (const auto& k : keep) still = still || std::fabs(k.f - nt.f) < 1;
        if (!still) {
            changed = true;
            char b[96];
            snprintf(b, sizeof b, "Notch off at %+.1f kHz", nt.f / 1e3);
            ctx.notes.push_back(b);
        }
    }
    notch_ = keep;
    // the antennas' covariance from before is another signal: started anew
    // (else its average would call for a null the notch made needless)
    if (changed) {
        rcov_.clear();
        std::fill(racc_.begin(), racc_.end(), cd(0));
        rcnt_ = 0;
        pi_on_ = 0;
    }
}

void Receiver::gap(uint64_t n) {
    if (n == 0) return;
    if (!bad_.empty() && bad_.back().second == end_) bad_.back().second = end_ + n;
    else bad_.push_back({end_, end_ + n});
    acq_buf_.clear();   // (an acquisition block never spans a cut)
    end_ += n;
    acq_credit_end_ += n;   // (no search credit for samples that never came)
    t0_host -= static_cast<double>(n) / FS;   // time_of(end_) stays Host::time()
    gaps_.push_back({end_, n, true});
    while (gaps_.size() > 1 && gaps_.front().at + static_cast<uint64_t>(60 * FS) < end_) gaps_.pop_front();
}

bool Receiver::gap_within(double seconds, InputGap* g) const {
    for (auto it = gaps_.rbegin(); it != gaps_.rend(); ++it)
        if (static_cast<double>(end_ - std::min(end_, it->at)) <= seconds * FS) {
            if (g) *g = *it;
            return true;
        }
    return false;
}

bool Receiver::overlaps_bad(uint64_t a, uint64_t b) const {
    for (const auto& r : bad_)
        if (r.first < b && a < r.second) return true;
    return false;
}

namespace {
double thread_cpu_s() {
    timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}
}  // namespace

double Receiver::cost_of(const Channel& c) const {
    const double k = sig_cost[static_cast<size_t>(sig_index(c.sig))];
    return k > 0 ? k : c.hard ? 0.010 : 0.040;
}

std::string Receiver::worth_note(const Channel& c) const {
    // (a second signal - L1C / L1S beside the C/A - shares the satellite's key: not the one in the fix)
    auto it = fix_worth.find(c.key);
    if (it == fix_worth.end() || !c.def->in_pvt || second_sig(*c.def)) return "";
    char b[64];
    snprintf(b, sizeof b, " (in the fix: HDOP +%.2f without it)", it->second);
    return b;
}

double Receiver::shed_rank(const Channel& c) const {
    // the governor's order, first shed first: (1) not in the fix, weakest first (an OSNMA sender
    // whose data is wanted last of them); (2) the fix's surplus - beyond its FIX_MIN_KEEP worth
    // most -, least HDOP worth per CPU second first; (3) PROTECTION: one of the first
    // PROT_PER_SYS of a system with no satellite in the fix - the only view of it, where a spoofer
    // shows (the B1C spoofer's C07, not in the fix yet, was the governor's first cut at 3x load:
    // the one-direction check lost its satellites); (4) the fix's own FIX_MIN_KEEP
    auto it = fix_worth.find(c.key);
    if (it == fix_worth.end()) {
        if (c.def->in_pvt && !useless(c)) {
            bool sys_in_fix = false;
            int stronger = 0;
            for (const auto& q : ch) {
                if (q.st == ChState::IDLE || !q.def->in_pvt || q.sys() != c.sys()) continue;
                sys_in_fix = sys_in_fix || fix_worth.count(q.key);
                stronger += &q != &c && !fix_worth.count(q.key) && q.cn0 > c.cn0;
            }
            if (!sys_in_fix && stronger < PROT_PER_SYS) return 1e5 + c.cn0;
        }
        return (data_keep(c.key, c.cn0, c.ms()) ? -500 : -1000) + c.cn0;
    }
    const double r = it->second / std::max(1e-4, cost_of(c));
    int better = 0;
    for (const auto& [k, w] : fix_worth) {
        if (k == c.key) continue;
        const Channel* q = nullptr;
        for (const auto& x : ch)
            if (x.st != ChState::IDLE && x.key == k && x.def->in_pvt && !second_sig(*x.def)) q = &x;
        if (q && w / std::max(1e-4, cost_of(*q)) > r) better++;
    }
    return better < FIX_MIN_KEEP ? 1e6 + r : r;
}

bool Receiver::fix_keeps_without(const Channel& c) const {
    if (!fix_worth.count(c.key)) return true;
    std::array<int, NUM_CLK> grp{};
    int n = 0;
    for (const auto& q : ch)
        if (q.st != ChState::IDLE && q.def->in_pvt && !second_sig(*q.def) && fix_worth.count(q.key)) {
            grp[static_cast<size_t>(clock_group(q.sys()))]++;
            n++;
        }
    const size_t g0 = static_cast<size_t>(clock_group(c.sys()));
    grp[g0]--;
    int ng = 0;
    for (int x : grp) ng += x > 0;
    return n - 1 >= 3 + std::max(1, ng);
}

std::vector<int> Receiver::shed_order() const {
    // (trim's governor victims: no data-slot channel - their slots are the data slots' -, and one the
    // fix can't do without after the others)
    std::vector<std::pair<double, int>> v;
    for (size_t i = 0; i < ch.size(); i++) {
        const Channel& c = ch[i];
        if (c.st == ChState::IDLE || c.prob || !c.def->in_pvt || second_sig(*c.def) || (c.def->sys == Sys::SBAS && !c.def->in_pvt) || data_ch(c)) continue;
        v.push_back({shed_rank(c) + (fix_keeps_without(c) ? 0.0 : 1e7), static_cast<int>(i)});
    }
    std::stable_sort(v.begin(), v.end());
    std::vector<int> r;
    for (const auto& p : v) r.push_back(p.second);
    return r;
}

int Receiver::slots_used(int* not_in_fix) const {
    int used = 0, nf = 0;
    for (const auto& c : ch) {
        if (c.st == ChState::IDLE || c.prob || (c.def->sys == Sys::SBAS && !c.def->in_pvt) || second_sig(*c.def) || data_ch(c)) continue;   // (trim's count)
        used++;
        if (!fix_worth.count(c.key)) nf++;
    }
    if (not_in_fix) *not_in_fix = nf;
    return used;
}

// a channel's end, with its reason: in the event log when its acquisition was told there (the page's
// row then says "lost"), else the debug log; `quiet`: the debug log always (its satellite stays
// tracked). The ONLY way a channel ends inside step() - checked there (silent_ends: a governor's
// releases went to the debug log alone, and the page showed seven satellites "lost" with no event)
void Receiver::end_ch(Channel& c, const std::string& why, bool quiet) {
    // (released by a rule - the governor, a slot, a turn - in its pull-in: the acquisition was real, its
    // row on the page: both told - the Pi's J02-L1C / J03-L1C rows vanished with no event; a pull-in
    // that fails, a false alarm, stays out of the event log)
    if (!quiet && !c.acq_note.empty() && (why.find(" released: ") != std::string::npos || why.find(" gives its turn to ") != std::string::npos)) {
        ctx.notes.push_back(c.acq_note);
        c.acq_note.clear();
    }
    (c.acq_note.empty() && !quiet ? ctx.notes : ctx.log).push_back(why);
    if (second_sig(*c.def)) {
        auto it = turn_from_.find(tkey(c.sig, c.prn));
        if (it != turn_from_.end()) {
            if (now_ms() - it->second.second < SEC_TURN_PROVE_MS) retry_at_.erase(it->second.first);
            turn_from_.erase(it);
        }
    }
    c.st = ChState::IDLE;
    const size_t i = static_cast<size_t>(&c - ch.data());
    if (i < ch.size()) {
        if (ch_ends_.size() < ch.size()) ch_ends_.resize(ch.size(), 0);
        ch_ends_[i]++;
    }
}

void Receiver::step(double host_t) {
    (void)host_t;
    // (the invariant: a channel live before step() that is free after it - or holds a new start -
    // ended through end_ch)
    if (ch_ends_.size() < ch.size()) ch_ends_.resize(ch.size(), 0);
    if (ch_gen_.size() < ch.size()) ch_gen_.resize(ch.size(), 0);
    step_live_.resize(ch.size());
    for (size_t i = 0; i < ch.size(); i++) step_live_[i] = {ch[i].st != ChState::IDLE, ch_gen_[i], ch_ends_[i]};
    step_body();
    for (size_t i = 0; i < ch.size(); i++) {
        const auto& [live, gen, ends] = step_live_[i];
        if (!live || ch_ends_[i] != ends) continue;
        if (ch[i].st == ChState::IDLE || ch_gen_[i] != gen) {
            silent_ends++;
            ctx.log.push_back(sat_name(ch[i].key) + ": its channel ended with no reason given (a receiver fault)");
        }
    }
}

// GNSS_SLOW_MS=N (a test): every call over N ms of CPU on stderr, "SLOW t what ms" - the Pi's decoder
// stood still 1-2 s once, ~7.7 minutes after a start
double slow_ms() {
    static const double v = getenv("GNSS_SLOW_MS") ? atof(getenv("GNSS_SLOW_MS")) : 0;
    return v;
}

void Receiver::search_again() {
    // (one restart per step: the tuner's power step here, the monitor's verdict on it seconds later)
    if (now_ms() - again_ms_ < 5000) return;
    again_ms_ = now_ms();
    retry_at_.clear();
    for (auto& L : lists_) {
        L.pass = 0;
        L.pass0_next = 1;
        L.active = false;
        L.next_pass_ms = 0;
        L.empty = 0;
        L.audit_passes = 0;
    }
    acq_want_ = 0;
}

void Receiver::mass_note(double now) {
    for (auto it = loss_rec_.begin(); it != loss_rec_.end();)
        it = now - it->second.ms > 10000 ? loss_rec_.erase(it) : std::next(it);
    if (mass_said_ || now - mass_ms_ < 5000) return;
    mass_said_ = true;
    std::string b = fmt("mass loss at %.1f s: ", mass_ms_ / 1000);
    if (mass_d_.empty()) {
        ctx.log.push_back(b + "none found again within 5 s");
        fprintf(stderr, "MASSLOSS %s\n", ctx.log.back().c_str());
        return;
    }
    // N: the samples cut, from the longest code period's offset (d = -N modulo each period)
    size_t L = 0;
    for (size_t i = 1; i < mass_d_.size(); i++)
        if (mass_d_[i].second.second > mass_d_[L].second.second) L = i;
    // (known modulo that period: the multiple most of them agree on, the smallest such)
    auto fits = [&](double n) {
        int a = 0;
        for (const auto& q : mass_d_) a += std::fabs(std::remainder(-q.second.first - n, q.second.second)) <= 5;
        return a;
    };
    double N = -mass_d_[L].second.first;
    int agree = fits(N);
    for (int k = 1; k <= 8; k++)
        for (int sg : {1, -1}) {
            const double n = -mass_d_[L].second.first + sg * k * mass_d_[L].second.second;
            const int a = fits(n);
            if (a > agree) {
                agree = a;
                N = n;
            }
        }
    std::string each;
    for (const auto& [name, dp] : mass_d_) {
        char e[96];
        snprintf(e, sizeof e, " %s %+.1f (of %.0f)", name.c_str(), dp.first, dp.second);
        each += e;
    }
    char e[160];
    snprintf(e, sizeof e, "%zu found again within 5 s, their code phase against the lost channel's (samples):", mass_d_.size());
    b += e + each;
    snprintf(e, sizeof e, "; one cut of N = %+.1f samples fits %d of %zu", N, agree, mass_d_.size());
    b += e;
    b += agree == static_cast<int>(mass_d_.size()) && mass_d_.size() >= 2 ? " - an input cut upstream (untold)" : " - no common cut: the channels themselves";
    ctx.log.push_back(b);
    fprintf(stderr, "MASSLOSS %s\n", b.c_str());
}

// (see cs_end_ in receiver.hpp)
void Receiver::coast_step() {
    if (bad_.empty()) return;
    const uint64_t b0 = bad_.back().first, b1 = bad_.back().second;
    if (b1 >= end_) return;   // (inside it still)
    if (b1 != cs_end_) {
        const bool near = cs_end_ > 0 && static_cast<double>(b0) < static_cast<double>(cs_end_) + COAST_STEP_MERGE_S * FS;
        cs_end_ = b1;
        const bool cal = cal_end_ > b0 && cal_end_ <= b1;
        if (near) {   // (the same event: measured on with the last span - or, that one done, not again)
            cs_cal_ = cs_cal_ || cal;
            if (cs_n_ >= 0 && static_cast<double>(b1 - cs_b0_) / FS > COAST_STEP_SPAN_S) cs_n_ = -1;
        } else {
            cs_b0_ = b0;
            cs_cal_ = cal;
            cs_sum_ = 0;
            cs_n_ = static_cast<double>(b1 - b0) / FS <= COAST_STEP_SPAN_S ? 0 : -1;
        }
    }
    if (cs_n_ < 0) return;
    const bool late = static_cast<double>(end_ - b1) / FS * 1e3 > COAST_STEP_MS;
    std::vector<double> v;
    int waiting = 0;
    for (const auto& c : ch) {
        if (c.st != ChState::TRACK || !c.hard || c.cn0 < COAST_STEP_CN0 || c.since_coast_ms >= COAST_STEP_MS || c.ss_ms < COAST_STEP_SS_MS) continue;
        if (c.step_n >= COAST_STEP_EP) v.push_back(c.step_err / c.step_n);
        else waiting++;
    }
    auto done = [&] {
        if (std::fabs(cs_sum_) >= COAST_STEP_MIN) {
            char b[160];
            snprintf(b, sizeof b, "the input's timing stepped %+.2f samples across the %s of %.*f s (every channel moved with it)", cs_sum_,
                     cs_cal_ ? "calibration burst" : "input gap", cs_cal_ ? 1 : 2, static_cast<double>(b1 - cs_b0_) / FS);
            ctx.log.push_back(b);
        }
        cs_n_ = -1;
    };
    if (v.size() < 3 || (waiting > 0 && !late)) {
        if (late) done();
        return;
    }
    std::sort(v.begin(), v.end());
    const size_t h = v.size() / 2;
    const double med = v.size() % 2 ? v[h] : 0.5 * (v[h - 1] + v[h]);
    std::vector<double> dev;
    for (double x : v) dev.push_back(std::fabs(x - med));
    std::sort(dev.begin(), dev.end());
    const double mad = dev[dev.size() / 2];
    if (std::fabs(med) < std::max(COAST_STEP_MIN, 3 * 1.4826 * mad / std::sqrt(static_cast<double>(v.size()))) || mad > COAST_STEP_MAD) {
        done();
        return;
    }
    for (auto& c : ch) {
        if (c.st == ChState::IDLE) continue;
        c.t_epoch += med;
        c.step_err = 0;
        c.step_n = 0;
        c.side_n = 0;
        c.sp_p = c.sp_e = c.sp_l = 0;
        c.sp_n = 0;
    }
    cs_sum_ += med;
    if (++cs_n_ >= COAST_STEP_N) done();
}

void Receiver::step_body() {
    ctx.host_t = time_of(static_cast<double>(end_));
    const double t0 = thread_cpu_s();
    trim();
    // each channel's tracking timed: what a signal costs (sig_cost, the governor's)
    double ta = t0;
    for (auto& c : ch)
        if (c.st != ChState::IDLE) {
            const uint64_t e0 = c.ep;
            track(c);
            const double tb = thread_cpu_s();
            const size_t k = static_cast<size_t>(sig_index(c.sig));
            const double s = static_cast<double>(c.ep - e0) * c.pms * 1e-3;
            cost_cpu_[k] += tb - ta;
            cost_s_[k] += s;
            sig_cpu_tot[k] += tb - ta;
            sig_s_tot[k] += s;
            if (slow_ms() > 0 && (tb - ta) * 1e3 > slow_ms())
                fprintf(stderr, "SLOW %.3f track %s %.0f ms (%llu epochs)\n", static_cast<double>(end_) / FS, sig_name(c.key, *c.def).c_str(), (tb - ta) * 1e3,
                        static_cast<unsigned long long>(c.ep - e0));
            if (c.ms() <= 1000 + 10) {   // (its first second)
                cost0_cpu_[k] += tb - ta;
                cost0_s_[k] += s;
                if (cost0_s_[k] >= 1) {
                    const double v = cost0_cpu_[k] / cost0_s_[k];
                    sig_cost0[k] = sig_cost0[k] > 0 ? 0.7 * sig_cost0[k] + 0.3 * v : v;
                    cost0_cpu_[k] = cost0_s_[k] = 0;
                }
            }
            if (cost_s_[k] >= 2) {   // (2 s of a signal: smoothed)
                const double v = cost_cpu_[k] / cost_s_[k];
                sig_cost[k] = sig_cost[k] > 0 ? 0.7 * sig_cost[k] + 0.3 * v : v;
                cost_cpu_[k] = cost_s_[k] = 0;
            }
            ta = tb;
        }
    coast_step();
    housekeeping();
    const double t1 = thread_cpu_s();
    acquisition();
    const double t2 = thread_cpu_s();
    if (slow_ms() > 0 && (t1 - ta) * 1e3 > slow_ms()) fprintf(stderr, "SLOW %.3f housekeeping %.0f ms\n", static_cast<double>(end_) / FS, (t1 - ta) * 1e3);
    if (slow_ms() > 0 && (t2 - t1) * 1e3 > slow_ms()) fprintf(stderr, "SLOW %.3f acquisition %.0f ms\n", static_cast<double>(end_) / FS, (t2 - t1) * 1e3);
    cpu_track += t1 - t0;
    cpu_acq += t2 - t1;
}

void Receiver::track(Channel& c) {
    for (int guard = 0; guard < 200 && c.st != ChState::IDLE; guard++)
        if (!epoch(c)) break;
}

bool Receiver::epoch(Channel& c) {
    double Ls = c.chips / c.code_rate * FS;
    const double ce = std::ceil(c.t_epoch);
    if (ce < 0) {   // (never: a channel starts inside the ring)
        end_ch(c, sat_name(c.key) + ": dropped (its epoch before the input's start)");
        return false;
    }
    // inside a gap the host told of (gap()): the epochs it holds whole are carried at once - code
    // by its rate, carrier by its frequency, the symbol clock by its epochs (a 5 s gap of 1 ms
    // epochs is 5000; one by one they took 25 steps, and the channel fell out of the ring)
    for (const InputGap& g : gaps_) {
        if (!g.told || c.t_epoch + Ls <= static_cast<double>(g.at - g.n) || c.t_epoch >= static_cast<double>(g.at)) continue;
        // (the code by the carrier alone: the DLL's last correction - its noise, or the burst's
        // edge - carried over the gap is a range error until it pulls back in: coast_aided)
        coast_aided(c);
        Ls = c.chips / c.code_rate * FS;
        const double whole = std::floor((static_cast<double>(g.at) - c.t_epoch) / Ls) - 1;
        if (whole < 1) break;
        const uint64_t k = static_cast<uint64_t>(whole);
        if (c.nav)
            for (uint64_t i = 0; i < k; i++) c.nav->gap(static_cast<int64_t>(c.ep + i));
        const double dn = static_cast<double>(k) * Ls;
        c.ep += k;
        c.t_epoch += dn;
        c.phase = wrap_mod(c.phase + c.fc * dn / FS, 1.0);
        c.cyc += c.fc * dn / FS;
        c.fl_have = false;
        c.fl_n = 0;
        c.fl_sum = 0;
        c.cap_left = 0;
        c.cap.epochs = 0;
        return true;
    }
    const uint64_t n0 = static_cast<uint64_t>(ce);
    const uint64_t n1 = static_cast<uint64_t>(std::ceil(c.t_epoch + Ls));
    if (n1 > end_) return false;
    const bool coast = overlaps_bad(n0, n1);
    // (an epoch coasted reads nothing: one across a gap's edge is older than the ring holds)
    if (!coast && n0 + Ring::SZ < end_ + 16) {   // fell out of the ring (a stall)
        end_ch(c, sat_name(c.key) + ": dropped (fell behind the input)");
        return false;
    }
    const size_t len = static_cast<size_t>(n1 - n0);
    const bool want_ant = !coast && c.cap_left > 0 && m_ >= 2;
    if (!coast) {
        if (c.hard) correlate_hard(c, n0, len, want_ant);
        else correlate_bl(c, n0, len, want_ant);
    } else if (c.cap_left > 0) {   // a capture broken by calibration noise: dropped
        c.cap_left = 0;
        c.cap.epochs = 0;
    }
    c.ep++;
    c.t_epoch += Ls;
    c.phase = wrap_mod(c.phase + c.fc * static_cast<double>(len) / FS, 1.0);
    // the carrier's cycles (the Doppler averaged over a second: the velocity)
    c.cyc += c.fc * static_cast<double>(len) / FS;
    if (c.ms() % 100 == 0) {
        c.cyc_hist.push_back({c.t_epoch, c.cyc});
        if (c.cyc_hist.size() > 11) c.cyc_hist.pop_front();
    }
    if (coast) {
        coast_aided(c);
        c.fl_have = false;
        c.fl_n = 0;
        c.fl_sum = 0;
        // the symbol clock keeps running through the gap
        if (c.nav) c.nav->gap(static_cast<int64_t>(c.ep - 1));
        return true;
    }
    loops(c, static_cast<double>(len) / FS);
    return true;
}

// carrier wipe-off + E / P / L / N against hard chips (the GPS C/A hot loop)
void Receiver::correlate_hard(Channel& c, uint64_t n0, size_t len, bool want_ant) {
    // code replicas for samples n0 - 1 .. n1 (prompt at [i + 1], early [i + 2], late [i])
    pc_.resize(len + 2);
    nc_.resize(len + 2);
    const double r = c.code_rate / FS;
    int64_t acc = std::llround((static_cast<double>(n0) - 1 - c.t_epoch) * r * 4294967296.0);
    const int64_t stp = std::llround(r * 4294967296.0);
    const float* __restrict ce_ = c.code_ext.data();
    const float* __restrict ne_ = c.noise_ext.data();
    float* __restrict pcw = pc_.data();
    float* __restrict ncw = nc_.data();
    const int imax = c.chips + 2;
    // the chip index (acc >> 32) + 1 only rises: clamped to 0..imax at the
    // ends (the epoch begins inside chip 0, so in practice never), the run
    // between without the clamp - this loop is most of the tracking time
    const size_t nrep = len + 2;
    size_t ir = 0;
    for (; ir < nrep && (acc >> 32) + 1 < 0; ir++, acc += stp) {
        pcw[ir] = ce_[0];
        ncw[ir] = ne_[0];
    }
    const int64_t lim = static_cast<int64_t>(imax) << 32;   // idx <= imax  <=>  acc < imax << 32
    size_t run = 0;
    if (stp > 0 && acc < lim) run = static_cast<size_t>((lim - acc + stp - 1) / stp);
    const size_t ir_end = std::min(nrep, ir + run);
    for (; ir < ir_end; ir++) {
        const int idx = static_cast<int>(acc >> 32) + 1;
        pcw[ir] = ce_[idx];
        ncw[ir] = ne_[idx];
        acc += stp;
    }
    for (; ir < nrep; ir++, acc += stp) {
        const int idx = std::clamp(static_cast<int>(acc >> 32) + 1, 0, imax);
        pcw[ir] = ce_[idx];
        ncw[ir] = ne_[idx];
    }
    // carrier: z[i] = exp(-j 2 pi (phase + fc i / FS)), 16 at a time
    zr_.resize(len + 16);
    zi_.resize(len + 16);
    float tr[16], ti[16];
    for (int j = 0; j < 16; j++) {
        const double a = -2 * M_PI * c.fc * j / FS;
        tr[j] = static_cast<float>(std::cos(a));
        ti[j] = static_cast<float>(std::sin(a));
    }
    const std::complex<double> s16 = std::polar(1.0, -2 * M_PI * c.fc * 16 / FS);
    std::complex<double> base = std::polar(1.0, -2 * M_PI * c.phase);
    float* __restrict zr = zr_.data();
    float* __restrict zi = zi_.data();
    for (size_t b = 0; b < len; b += 16) {
        const float br = static_cast<float>(base.real()), bi = static_cast<float>(base.imag());
        for (int j = 0; j < 16; j++) {
            zr[b + static_cast<size_t>(j)] = br * tr[j] - bi * ti[j];
            zi[b + static_cast<size_t>(j)] = br * ti[j] + bi * tr[j];
        }
        base = base * s16;
    }
    const float* __restrict xf = reinterpret_cast<const float*>(trk_.get(n0, len, tmp_));
    float er = 0, ei = 0, pr = 0, pim = 0, lr = 0, li = 0, nr = 0, ni = 0;
    const float* __restrict pcp = pc_.data();
    const float* __restrict ncp = nc_.data();
    // 8 lanes of partial sums: each lane's order is fixed, so the compiler
    // vectorises it without -ffast-math's reassociation
    constexpr size_t LN = 8;
    float lane[8][LN] = {};
    size_t i = 0;
    for (; i + LN <= len; i += LN)
        for (size_t l = 0; l < LN; l++) {
            const size_t q = i + l;
            const float xr = xf[2 * q], xi = xf[2 * q + 1];
            const float a = xr * zr[q] - xi * zi[q], bq = xr * zi[q] + xi * zr[q];
            const float p = pcp[q + 1], e = pcp[q + 2], lt = pcp[q], nn = ncp[q + 1];
            lane[0][l] += a * p;
            lane[1][l] += bq * p;
            lane[2][l] += a * e;
            lane[3][l] += bq * e;
            lane[4][l] += a * lt;
            lane[5][l] += bq * lt;
            lane[6][l] += a * nn;
            lane[7][l] += bq * nn;
        }
    for (; i < len; i++) {
        const float xr = xf[2 * i], xi = xf[2 * i + 1];
        const float a = xr * zr[i] - xi * zi[i], bq = xr * zi[i] + xi * zr[i];
        pr += a * pcp[i + 1];
        pim += bq * pcp[i + 1];
        er += a * pcp[i + 2];
        ei += bq * pcp[i + 2];
        lr += a * pcp[i];
        li += bq * pcp[i];
        nr += a * ncp[i + 1];
        ni += bq * ncp[i + 1];
    }
    for (size_t l = 0; l < LN; l++) {
        pr += lane[0][l];
        pim += lane[1][l];
        er += lane[2][l];
        ei += lane[3][l];
        lr += lane[4][l];
        li += lane[5][l];
        nr += lane[6][l];
        ni += lane[7][l];
    }
    c.E = {er, ei};
    c.P = {pr, pim};
    c.L = {lr, li};
    c.N = {nr, ni};
    c.D = c.P;
    if (want_ant) {
        std::complex<double> pa[MAX_ANT];
        for (int k = 0; k < m_; k++) {
            const float* __restrict xa = reinterpret_cast<const float*>(ant_[static_cast<size_t>(k)].get(n0, len, tmp2_[k]));
            float sr = 0, si = 0;
            float ar[LN] = {}, ai[LN] = {};
            size_t q0 = 0;
            for (; q0 + LN <= len; q0 += LN)
                for (size_t l = 0; l < LN; l++) {
                    const size_t q = q0 + l;
                    const float xr = xa[2 * q], xi = xa[2 * q + 1];
                    ar[l] += (xr * zr[q] - xi * zi[q]) * pcp[q + 1];
                    ai[l] += (xr * zi[q] + xi * zr[q]) * pcp[q + 1];
                }
            for (; q0 < len; q0++) {
                const float xr = xa[2 * q0], xi = xa[2 * q0 + 1];
                sr += (xr * zr[q0] - xi * zi[q0]) * pcp[q0 + 1];
                si += (xr * zi[q0] + xi * zr[q0]) * pcp[q0 + 1];
            }
            for (size_t l = 0; l < LN; l++) {
                sr += ar[l];
                si += ai[l];
            }
            pa[k] = {sr, si};
        }
        capture_add(c, pa, n0, n0 + len, len);
    }
}

namespace {

// sum over the samples of (x z) w_k for NR real replicas w_k (out: re, im per
// replica) - the hard path's 8 fixed lanes, so it vectorises without
// -ffast-math's reassociation
template <int NR>
void corr_lanes(const float* __restrict xf, const float* __restrict zr, const float* __restrict zi, const float* const* w, size_t len,
                float* out) {
    constexpr size_t LN = 8;
    const float* __restrict wk[NR];
    for (int k = 0; k < NR; k++) wk[k] = w[k];
    float lane[2 * NR][LN] = {};
    size_t i = 0;
    for (; i + LN <= len; i += LN)
        for (size_t l = 0; l < LN; l++) {
            const size_t q = i + l;
            const float xr = xf[2 * q], xi = xf[2 * q + 1];
            const float a = xr * zr[q] - xi * zi[q], b = xr * zi[q] + xi * zr[q];
            for (int k = 0; k < NR; k++) {
                lane[2 * k][l] += a * wk[k][q];
                lane[2 * k + 1][l] += b * wk[k][q];
            }
        }
    float s[2 * NR] = {};
    for (; i < len; i++) {
        const float xr = xf[2 * i], xi = xf[2 * i + 1];
        const float a = xr * zr[i] - xi * zi[i], b = xr * zi[i] + xi * zr[i];
        for (int k = 0; k < NR; k++) {
            s[2 * k] += a * wk[k][i];
            s[2 * k + 1] += b * wk[k][i];
        }
    }
    for (int k = 0; k < 2 * NR; k++)
        for (size_t l = 0; l < LN; l++) s[k] += lane[k][l];
    for (int k = 0; k < 2 * NR; k++) out[k] = s[k];
}

}  // namespace

// the same against the band-limited replica table (BOC(1,1), BPSK(2)): the
// loops' component E / P / L at +-dll_d chips and VE / VL at its side peaks
// (+-0.625 chip at +-1.2 MHz: the side-peak guard, BOC only), the data
// component's prompt D (signals with a pilot), the noise correlator N
void Receiver::correlate_bl(Channel& c, uint64_t n0, size_t len, bool want_ant) {
    const Replica& rl = *c.rep_loop;
    const Replica* rd = c.rep_data ? c.rep_data.get() : nullptr;
    const Replica* rn = c.rep_noise ? c.rep_noise.get() : nullptr;
    const int os = rl.os();
    const int32_t dE = static_cast<int32_t>(std::llround(c.dll_d * os));
    // the side-peak correlators (BOC: 2 of the 7) every SIDE_EVERY_MS of signal, every epoch once
    // one beat the prompt (side_n: the guard counts epochs in a row as ever) - a BOC channel's
    // tracking costs ~1 / 5 less (a side peak found up to one check late: <= 16 ms of 50)
    const int side_k = std::max(1, static_cast<int>(SIDE_EVERY_MS / c.pms));
    const bool boc_side = c.def->mod == Mod::BOC11 && rl.side_peak() > 0;
    const bool side = boc_side && (c.side_n != 0 || c.ep % static_cast<uint64_t>(side_k) == 0);
    const int32_t dV = boc_side ? static_cast<int32_t>(std::llround(rl.side_peak() * os)) : 0;   // (the clamp: as ever)
    // the prompt's table index per sample (nearest, 1 / os chip), 32.32 fixed
    // point: the epoch begins inside chip 0 and ends inside the next period's
    // first chip, so with the offsets it stays inside the table's margin (kept
    // there anyway)
    const int32_t lo = -rl.margin() + std::max(dE, dV), hi = static_cast<int32_t>(rl.size()) + rl.margin() - 1 - std::max(dE, dV);
    const double r = c.code_rate / FS * os;
    int64_t acc = std::llround((static_cast<double>(n0) - c.t_epoch) * r * 4294967296.0) + (int64_t(1) << 31);
    const int64_t stp = std::llround(r * 4294967296.0);
    for (auto& v : blr_) v.resize(len);
    bi_.resize(len);
    for (size_t i = 0; i < len; i++) {
        bi_[i] = std::clamp(static_cast<int32_t>(acc >> 32), lo, hi);
        acc += stp;
    }
    // the replicas: 0 P, 1 E, 2 L, 3 N, 4 D, 5 VE, 6 VL
    const float* __restrict tl = rl.table();
    const int32_t* __restrict bi = bi_.data();
    float* __restrict wp = blr_[0].data();
    float* __restrict we = blr_[1].data();
    float* __restrict wl = blr_[2].data();
    for (size_t i = 0; i < len; i++) {
        const int32_t j = bi[i];
        wp[i] = tl[j];
        we[i] = tl[j + dE];
        wl[i] = tl[j - dE];
    }
    if (rn) {
        const float* __restrict tn = rn->table();
        float* __restrict wn = blr_[3].data();
        for (size_t i = 0; i < len; i++) wn[i] = tn[bi[i]];
    } else {
        std::fill(blr_[3].begin(), blr_[3].end(), 0.0f);
    }
    if (rd) {
        const float* __restrict td = rd->table();
        float* __restrict wd = blr_[4].data();
        for (size_t i = 0; i < len; i++) wd[i] = td[bi[i]];
    }
    if (side) {
        float* __restrict wve = blr_[5].data();
        float* __restrict wvl = blr_[6].data();
        for (size_t i = 0; i < len; i++) {
            wve[i] = tl[bi[i] + dV];
            wvl[i] = tl[bi[i] - dV];
        }
    }
    // carrier: z[i] = exp(-j 2 pi (phase + fc i / FS)), 16 at a time
    zr_.resize(len + 16);
    zi_.resize(len + 16);
    float tr[16], ti[16];
    for (int j = 0; j < 16; j++) {
        const double a = -2 * M_PI * c.fc * j / FS;
        tr[j] = static_cast<float>(std::cos(a));
        ti[j] = static_cast<float>(std::sin(a));
    }
    const std::complex<double> s16 = std::polar(1.0, -2 * M_PI * c.fc * 16 / FS);
    std::complex<double> base = std::polar(1.0, -2 * M_PI * c.phase);
    for (size_t b = 0; b < len; b += 16) {
        const float br = static_cast<float>(base.real()), bim = static_cast<float>(base.imag());
        for (int j = 0; j < 16; j++) {
            zr_[b + static_cast<size_t>(j)] = br * tr[j] - bim * ti[j];
            zi_[b + static_cast<size_t>(j)] = br * ti[j] + bim * tr[j];
        }
        base = base * s16;
    }
    const float* xf = reinterpret_cast<const float*>(trk_.get(n0, len, tmp_));
    float s[8], s2[6] = {};
    const float* w4[4] = {wp, we, wl, blr_[3].data()};
    corr_lanes<4>(xf, zr_.data(), zi_.data(), w4, len, s);
    if (rd && side) {
        const float* w3[3] = {blr_[4].data(), blr_[5].data(), blr_[6].data()};
        corr_lanes<3>(xf, zr_.data(), zi_.data(), w3, len, s2);
    } else if (rd) {
        const float* w1[1] = {blr_[4].data()};
        corr_lanes<1>(xf, zr_.data(), zi_.data(), w1, len, s2);
    } else if (side) {
        const float* w2[2] = {blr_[5].data(), blr_[6].data()};
        corr_lanes<2>(xf, zr_.data(), zi_.data(), w2, len, s2 + 2);
    }
    // a carrier off the VFO's centre: the replicas are complex (replica.hpp) -
    // their imaginary parts' sums too, then each correlator = S_re - j S_im
    // (the noise correlator stays real: it only measures the noise)
    const float* til = rl.table_im();
    const float* tdi = rd ? rd->table_im() : nullptr;
    float si[6] = {}, si2[6] = {};
    if (til) {
        for (auto& v : blri_) v.resize(len);
        float* __restrict ip = blri_[0].data();
        float* __restrict ie = blri_[1].data();
        float* __restrict il = blri_[2].data();
        for (size_t i = 0; i < len; i++) {
            const int32_t j = bi[i];
            ip[i] = til[j];
            ie[i] = til[j + dE];
            il[i] = til[j - dE];
        }
        const float* w3[3] = {ip, ie, il};
        corr_lanes<3>(xf, zr_.data(), zi_.data(), w3, len, si);
        if (tdi) {
            float* __restrict id = blri_[3].data();
            for (size_t i = 0; i < len; i++) id[i] = tdi[bi[i]];
        }
        if (side) {
            float* __restrict ive = blri_[4].data();
            float* __restrict ivl = blri_[5].data();
            for (size_t i = 0; i < len; i++) {
                ive[i] = til[bi[i] + dV];
                ivl[i] = til[bi[i] - dV];
            }
        }
        if (tdi && side) {
            const float* w3b[3] = {blri_[3].data(), blri_[4].data(), blri_[5].data()};
            corr_lanes<3>(xf, zr_.data(), zi_.data(), w3b, len, si2);
        } else if (tdi) {
            const float* w1[1] = {blri_[3].data()};
            corr_lanes<1>(xf, zr_.data(), zi_.data(), w1, len, si2);
        } else if (side) {
            const float* w2[2] = {blri_[4].data(), blri_[5].data()};
            corr_lanes<2>(xf, zr_.data(), zi_.data(), w2, len, si2 + 2);
        }
    }
    // the table's power is below 1 (the band keeps part of it): scaled so that
    // C/N0 and the captures compare with the hard-chip signals'
    const float g = static_cast<float>(1.0 / std::max(1e-6, rl.rms()));
    const float gn = static_cast<float>(1.0 / std::max(1e-6, rn ? rn->rms() : 1.0));
    const float gd = static_cast<float>(1.0 / std::max(1e-6, rd ? rd->rms() : 1.0));
    if (til) {
        c.P = {(s[0] + si[1]) * g, (s[1] - si[0]) * g};
        c.E = {(s[2] + si[3]) * g, (s[3] - si[2]) * g};
        c.L = {(s[4] + si[5]) * g, (s[5] - si[4]) * g};
    } else {
        c.P = {s[0] * g, s[1] * g};
        c.E = {s[2] * g, s[3] * g};
        c.L = {s[4] * g, s[5] * g};
    }
    c.N = {s[6] * gn, s[7] * gn};
    c.D = rd ? cf((s2[0] + si2[1]) * gd, (s2[1] - si2[0]) * gd) : c.P;
    // B1C / NavIC L1: the data in quadrature with the pilot the PLL holds on the real axis - turned back (x -j)
    if (rd && c.def->data_quad) c.D = cf(c.D.imag(), -c.D.real());
    c.VE = {(s2[2] + si2[3]) * g, (s2[3] - si2[2]) * g};
    c.VL = {(s2[4] + si2[5]) * g, (s2[5] - si2[4]) * g};
    if (want_ant) {
        std::complex<double> pa[MAX_ANT];
        const float* w1[1] = {wp};
        const float* w1i[1] = {til ? blri_[0].data() : nullptr};
        for (int k = 0; k < m_; k++) {
            const float* xa = reinterpret_cast<const float*>(ant_[static_cast<size_t>(k)].get(n0, len, tmp2_[k]));
            float sa[2], sb[2] = {};
            corr_lanes<1>(xa, zr_.data(), zi_.data(), w1, len, sa);
            if (til) corr_lanes<1>(xa, zr_.data(), zi_.data(), w1i, len, sb);
            pa[k] = {(sa[0] + sb[1]) * g, (sa[1] - sb[0]) * g};
        }
        capture_add(c, pa, n0, n0 + len, len);
    }
}

void Receiver::capture_add(Channel& c, const std::complex<double>* pa, uint64_t n0, uint64_t n1, size_t len) {
    if (c.cap.epochs == 0) {
        c.cap.m = m_;
        c.cap.R.assign(static_cast<size_t>(m_ * m_), 0.0);
        c.cap.n0 = n0;
        c.cap.sig = c.cap.noise = c.cap.samples = 0;
    }
    for (int a = 0; a < m_; a++)
        for (int b = 0; b < m_; b++) c.cap.R[static_cast<size_t>(a * m_ + b)] += pa[a] * std::conj(pa[b]);
    c.cap.epochs++;
    c.cap.n1 = n1;
    c.cap.sig += std::norm(c.P);
    c.cap.noise += std::norm(c.N);
    c.cap.samples += static_cast<double>(len);
    if (--c.cap_left == 0) c.cap_ready = true;
}

void Receiver::wipe(Channel& c, int64_t k) {
    SecCode& s = c.sec;
    int w = 1;
    if (!s.code.empty()) {
        if (c.st == ChState::TRACK) {
            // the prompts' real parts (as received) for the tests; a short gap
            // (calibration noise: no correlation) is held as zeros
            const int64_t nxt = s.hist_k0 + static_cast<int64_t>(s.hist.size());
            if (s.hist.empty() || k < nxt || k - nxt > SEC_TEST_EP) {
                s.hist.clear();
                s.hist_k0 = k;
            }
            while (s.hist_k0 + static_cast<int64_t>(s.hist.size()) < k) s.hist.push_back(0.0f);
            s.hist.push_back(c.P.real());
            const size_t W = sec_window(s);
            while (s.hist.size() > W) {
                s.hist.pop_front();
                s.hist_k0++;
            }
            if (s.hist.size() == W && k % SEC_TEST_EP == 0) sec_test(c);
        }
        if (s.synced) {
            const int64_t n = static_cast<int64_t>(s.code.size());
            w = s.code[static_cast<size_t>(((k - s.k0) % n + n) % n)] * s.sign;
        }
    }
    // the decoder's own known signs (the GLONASS meander), a signal without a pilot
    if (!c.def->pilot && c.nav && c.nav->wipe(k) < 0) w = -w;
    if (w < 0) c.P = -c.P;
    if (c.def->pilot) {
        if (s.synced && s.sign < 0) c.D = -c.D;   // the data: only the pilot's polarity
    } else if (w < 0) {
        c.D = -c.D;
    }
}

void Receiver::sec_test(Channel& c) {
    SecCode& s = c.sec;
    const int n = static_cast<int>(s.code.size());
    const int W = static_cast<int>(s.hist.size());
    double tot = 0;
    for (float v : s.hist) tot += std::fabs(v);
    if (n == 0 || tot <= 0) return;
    // m(phi): the window cut where the code starts (on a signal without a pilot
    // a data bit edge: the NH code is one bit long), each piece's |sum of the
    // prompts x the chips| added up, over sum |prompts| - 1 when every sign fits
    auto metric = [&](int phi, double* sum_out) {
        double m = 0, piece = 0, sum = 0;
        int ci = static_cast<int>(((s.hist_k0 - phi) % n + n) % n);
        for (int i = 0; i < W; i++) {
            if (ci == 0 && i > 0) {
                m += std::fabs(piece);
                piece = 0;
            }
            const double v = static_cast<double>(s.hist[static_cast<size_t>(i)]) * s.code[static_cast<size_t>(ci)];
            piece += v;
            sum += v;
            if (++ci == n) ci = 0;
        }
        *sum_out = sum;
        return (m + std::fabs(piece)) / tot;
    };
    char b[160];
    if (!s.synced) {
        // the phase that fits clearly better than any other, twice in a row
        int best = -1;
        double mb = 0, m2 = 0, sb = 0;
        for (int phi = 0; phi < n; phi++) {
            double sum;
            const double m = metric(phi, &sum);
            if (m > mb) {
                m2 = mb;
                mb = m;
                best = phi;
                sb = sum;
            } else if (m > m2) {
                m2 = m;
            }
        }
        if (best < 0 || mb < SEC_SYNC_M || m2 >= SEC_SYNC_M * mb) {
            s.hits = 0;
            // a pilot strong enough to sync (>= 28 dB-Hz as read) but no phase fits: one sign
            // of a false lock (the watchdog, false_lock(), acts on it)
            s.fails = c.def->pilot && c.cn0 >= 28 ? s.fails + 1 : 0;
            return;
        }
        s.fails = 0;
        if (best == s.cand) s.hits++;
        else {
            s.cand = best;
            s.hits = 1;
        }
        if (s.hits < 2) return;
        s.synced = true;
        s.k0 = best;
        s.miss = 0;
        s.sign = c.def->pilot && sb < 0 ? -1 : 1;
        if (c.nav) c.nav->secondary_sync(s.k0, n);
        snprintf(b, sizeof b, "%s: secondary code found (%d chips, %.0f %% of the prompts fit, the next phase %.0f %%)", sat_name(c.key).c_str(), n,
                 100 * mb, 100 * m2);
        ctx.log.push_back(b);
        return;
    }
    double sum;
    const double m = metric(static_cast<int>(s.k0 % n), &sum);
    if (m < SEC_LOST_M) {
        if (++s.miss >= 3) {
            s.synced = false;
            s.cand = -1;
            s.hits = 0;
            s.sign = 1;
            if (c.nav) c.nav->secondary_sync(-1, n);
            ctx.log.push_back(sat_name(c.key) + ": secondary code lost");
        }
        return;
    }
    s.miss = 0;
    // a pilot's sign turned over: the PLL slipped half a cycle
    if (c.def->pilot && m >= 0.5 && (sum < 0) != (s.sign < 0)) {
        s.sign = -s.sign;
        ctx.log.push_back(sat_name(c.key) + ": pilot polarity turned (a half-cycle slip of the PLL)");
    }
}

void Receiver::loops(Channel& c, double T) {
    const int64_t k = static_cast<int64_t>(c.ep) - 1;   // this epoch
    wipe(c, k);
    const double ms_track = static_cast<double>(c.ms()) - c.t_start;
    // the coherent sums (FLL assist, phase lock): one epoch while a secondary
    // code isn't wiped yet (its chips may flip the sign every epoch), then
    // within the symbols of a signal without a pilot - its decoder's, before
    // one SigDef's (a pilot has none), aligned to their edges once known
    const bool sec_wait = !c.sec.code.empty() && !c.sec.synced;
    uint64_t sym = 0;
    if (!c.def->pilot) sym = static_cast<uint64_t>(std::max(1, c.nav ? c.nav->sym_epochs() : c.def->sym_ms / c.pms));
    // the sign may change between neighbouring epochs more often than at GPS's
    // 20 ms bit edges: a two-quadrant FLL, phase-lock sums kept to the symbols
    const bool flips = sec_wait || (sym > 0 && sym < 20);
    uint64_t fe_n = static_cast<uint64_t>(c.sum_ep), off = 0;
    if (sec_wait) {
        fe_n = 1;
    } else if (sym > 0) {
        fe_n = std::min(fe_n, sym);
        while (sym % fe_n) fe_n--;   // a divisor of the symbol
        const int sp = c.nav ? c.nav->sym_phase() : -1;
        off = sp >= 0 ? static_cast<uint64_t>(sp) : 0;
    }
    // C/N0 and phase lock (every cn0_ep epochs = 100 ms)
    const double I = c.P.real(), Q = c.P.imag();
    c.s_acc += std::norm(c.P);
    c.n_acc += std::norm(c.N);
    // phase lock: cos 2 phi from 10 ms coherent sums (a 1 ms one is too noisy
    // under ~40 dB-Hz; a bit edge inside 10 ms only shortens the sum)
    c.ic += I;
    c.qc += Q;
    // (kept to the symbols once tracking - in the pull-in only while a secondary
    // code flips every epoch: before, the indicator only seeds its average)
    bool pdone;
    if (!sec_wait && (!flips || c.st != ChState::TRACK)) {
        pdone = ++c.icn == c.pli_ep;
    } else {
        c.icn++;
        pdone = (c.ep + fe_n * (off / fe_n + 1) - off) % fe_n == 0;
        if (pdone && c.icn != static_cast<int>(fe_n)) {   // (re)aligned: start over
            c.ic = c.qc = 0;
            c.icn = 0;
            pdone = false;
        }
    }
    if (pdone) {
        const double ip = c.ic * c.ic + c.qc * c.qc;
        c.pli_acc += ip > 0 ? (c.ic * c.ic - c.qc * c.qc) / ip : 0;
        c.pli_n++;
        c.ic = c.qc = 0;
        c.icn = 0;
    }
    if (++c.acc_n >= c.cn0_ep) {
        const double snr = (c.s_acc - c.n_acc) / std::max(1e-30, c.n_acc);
        const double cn0 = 10 * std::log10(std::max(1e-4, snr)) + c.cn0_off;
        const double pli = c.pli_n ? c.pli_acc / c.pli_n : 0;
        c.pli_n = 0;
        if (c.cn0 == 0) {
            c.cn0 = cn0;
            c.pli = pli;
        } else {
            c.cn0 = 0.7 * c.cn0 + 0.3 * cn0;
            c.pli = 0.7 * c.pli + 0.3 * pli;
        }
        c.s_acc = c.n_acc = c.pli_acc = 0;
        c.acc_n = 0;
        // (re-converging after a coast - COAST_GRACE_MS -: a low C/N0 is the loops pulling back in,
        // not a loss; a train of gaps restarted this, and the Pi's 3 s of drops in 8 s lost 17)
        if (c.cn0 >= CN0_LOCK) c.low_ms = 0;
        else if (c.since_coast_ms >= COAST_GRACE_MS) c.low_ms += c.cn0_ep * c.pms;
    }
    // carrier: FLL (pull-in), then the FLL-assisted Costas PLL. The FLL's
    // discriminator compares sums of fl_len epochs (atan: a data bit's sign flip
    // between two sums doesn't matter; four quadrants for 1 ms in the pull-in,
    // unless the sign may flip from one epoch to the next - a secondary code,
    // short symbols: each flip read as 1 / 2T would kick the loop).
    // While tracking the sums of sum_ep epochs (10 ms) keep to the symbol edges
    // once they are known (1 ms products at 34 dB-Hz left ~7 Hz rms in the FLL
    // assist: the PLL never locked under ~35 dB-Hz)
    double fe = 0, Tf = 0;
    c.fl_sum += c.P;
    c.fl_n++;
    bool fdone;
    const int fl_len = sec_wait ? 1 : c.fl_len;
    if (c.st == ChState::PULL_IN) {
        fdone = c.fl_n >= fl_len;
    } else {
        fdone = (c.ep + fe_n * (off / fe_n + 1) - off) % fe_n == 0;
        if (fdone && c.fl_n != static_cast<int>(fe_n)) {   // (re)aligned to the symbols: start over
            c.fl_sum = 0;
            c.fl_n = 0;
            c.fl_have = false;
            fdone = false;
        }
    }
    if (fdone) {
        if (c.fl_have) {
            const cf d = c.fl_sum * std::conj(c.fl_prev);
            Tf = c.fl_n * T;
            if (c.fl_n == 1 && !flips) fe = std::atan2(d.imag(), d.real()) / (2 * M_PI * Tf);
            else if (d.real() != 0) fe = std::atan(d.imag() / d.real()) / (2 * M_PI * Tf);
        }
        c.fl_prev = c.fl_sum;
        c.fl_have = true;
        c.fl_sum = 0;
        c.fl_n = 0;
    }
    if (c.st == ChState::PULL_IN) {
        const double bf = fl_len * c.pms > 1 ? 8.0 : ms_track < 100 ? 40.0 : 15.0;
        c.f_int += 4 * bf * Tf * fe;
        c.fc = c.f_int;
        if (ms_track >= PULL_IN_MS && c.cn0 >= CN0_LOCK + 1) {
            c.st = ChState::TRACK;
            if (!c.acq_note.empty()) ctx.notes.push_back(c.acq_note);
            c.acq_note.clear();
            c.fl_sum = 0;
            c.fl_n = 0;
            c.fl_have = false;
        }
        // never pulled in - or nothing there at all after half a second (a false
        // alarm of the search, a cross-correlation of strong signals)
        else if (ms_track > PULL_IN_MAX_MS || (ms_track >= 500 && c.cn0 < CN0_LOCK - 5)) c.low_ms = LOSS_MS + 1;
    } else {
        const double pe = (I != 0 ? std::atan(Q / I) : (Q > 0 ? M_PI / 2 : -M_PI / 2)) / (2 * M_PI);   // cycles
        const double bp = ms_track < 2000 ? 15.0 : 10.0;
        const double wp = bp / 0.53, wf = 4 * 1.0;
        c.f_int += T * wp * wp * pe + Tf * wf * fe;
        c.fc = c.f_int + 1.414 * wp * pe;
    }
    // code: early-minus-late envelope, carrier aided
    const double eE = std::abs(c.E), eL = std::abs(c.L);
    const double D = eE + eL > 0 ? (eE - eL) / (eE + eL) : 0;
    double err;                          // true minus local delay, chips
    if (c.hard) {
        const double d = c.code_rate / FS;   // the E / L offset in chips (one sample)
        err = -(1 - d) * D;
    } else {
        err = c.dll_g != 0 ? D / c.dll_g : 0;
        // BOC: the prompt on a side peak shows as a side correlator above it -
        // the replica jumps that far (the table's side-peak offset) that way
        if (c.def->mod == Mod::BOC11 && c.rep_loop->side_peak() > 0) {
            const double p = std::abs(c.P), ve = std::abs(c.VE), vl = std::abs(c.VL);
            if (ve > p && ve >= vl) c.side_n = std::max(0, c.side_n) + 1;
            else if (vl > p) c.side_n = std::min(0, c.side_n) - 1;
            else c.side_n = 0;
            // (the sums: each checked epoch's powers - on a side peak the main peak's correlator holds
            // ~4x the prompt's power, on the main peak the side correlators ~1/4, noise alone 1; a run of
            // SIDE_GUARD_MS needs 50 wins in a row at 1 ms epochs, ~0.8^50 at 35 dB-Hz: QZSS J04's L1C/B
            // sat 142-172 m off for minutes, RAIM objecting)
            // (neither under SIDE_MIN_CN0: an untold calibration burst - noise in every correlator,
            // C/N0 -4 dB-Hz - gave C37 a run of 5 and a jump there and back)
            int jump = 0;
            if (std::abs(c.side_n) * c.pms >= SIDE_GUARD_MS && std::abs(c.side_n) >= SIDE_RUN_MIN && c.cn0 >= SIDE_MIN_CN0)
                jump = c.side_n > 0 ? 1 : -1;
            // (GNSS_SIDE_SLIP=<sat>:<s>[:<ms>][,<sat>:<s>[:<ms>]...] (up to 4), a test: that satellite's
            // channel put on its early side peak at <s> s of the stream and the guard held off for <ms>
            // (2000) - a side-peak lock the fix sees, as the roof's E28 at ~31 dB-Hz, or several in a row
            // as the Pi's E06; spoof.cpp SIDE_*)
            struct Slip {
                std::string sat;
                double s = 0, ms = 2000;
            };
            static const std::vector<Slip> slips = [] {
                std::vector<Slip> r;
                const char* e = getenv("GNSS_SIDE_SLIP");
                if (!e) return r;
                std::string all = e;
                while (!all.empty() && r.size() < 4) {
                    const size_t k = all.find(',');
                    const std::string v = all.substr(0, k);
                    all = k == std::string::npos ? "" : all.substr(k + 1);
                    Slip x;
                    const size_t a = v.find(':'), b = a == std::string::npos ? a : v.find(':', a + 1);
                    x.sat = v.substr(0, a);
                    if (a != std::string::npos) x.s = atof(v.c_str() + a + 1);
                    if (b != std::string::npos) x.ms = atof(v.c_str() + b + 1);
                    r.push_back(x);
                }
                return r;
            }();
            static std::atomic<bool> slip_done[4] = {false, false, false, false};
            for (size_t k = 0; k < slips.size(); k++) {
                const Slip& slip = slips[k];
                const double t_ms = now_ms();
                if (sat_name(c.key) == slip.sat && t_ms >= slip.s * 1000 && t_ms < slip.s * 1000 + slip.ms) {
                    if (!slip_done[k].exchange(true)) {
                        c.t_epoch += c.rep_loop->side_peak() * FS / c.code_rate;
                        c.side_n = 0;
                        c.sp_p = c.sp_e = c.sp_l = 0;
                        c.sp_n = 0;
                        ctx.log.push_back(sig_name(c.key, *c.def) + std::string(": put on a side peak (GNSS_SIDE_SLIP)"));
                    }
                    jump = 0;
                    c.side_n = 0;
                    c.sp_p = c.sp_e = c.sp_l = 0;
                    c.sp_n = 0;
                }
            }
            if (c.reconverging()) {   // (after a coast: the loops' own to pull back - no decision)
                jump = 0;
                c.side_n = 0;
                c.sp_p = c.sp_e = c.sp_l = 0;
                c.sp_n = 0;
            } else if (side_sum_on() && ve + vl > 0) {
                c.sp_p += p * p;
                c.sp_e += ve * ve;
                c.sp_l += vl * vl;
                if (++c.sp_n >= SIDE_SUM_N) {
                    static const bool sd_trace = getenv("GNSS_SIDE_TRACE") != nullptr;
                    if (sd_trace)
                        fprintf(stderr, "SIDE %.3f %s e/p %.2f l/p %.2f cn0 %.1f\n", static_cast<double>(end_) / FS, sat_name(c.key).c_str(),
                                c.sp_e / std::max(1e-30, c.sp_p), c.sp_l / std::max(1e-30, c.sp_p), c.cn0);
                    if (!jump && c.cn0 >= SIDE_SUM_CN0 && c.sp_p > 0) {
                        // (and over the other side correlator - it sits a chip from the main peak, where
                        // BOC(1,1) has none: an untold calibration burst lifted all three alike and C37
                        // jumped there and back twice)
                        if (c.sp_e > SIDE_SUM_RATIO * c.sp_p && c.sp_e > SIDE_SUM_RATIO * c.sp_l) jump = 1;
                        else if (c.sp_l > SIDE_SUM_RATIO * c.sp_p && c.sp_l > SIDE_SUM_RATIO * c.sp_e) jump = -1;
                        else if (c.sp_p > SIDE_SUM_RATIO * c.sp_e && c.sp_p > SIDE_SUM_RATIO * c.sp_l) c.main_ok_ms = static_cast<double>(c.ms());
                    }
                    c.sp_p = c.sp_e = c.sp_l = 0;
                    c.sp_n = 0;
                }
            }
            if (jump) {
                c.t_epoch += -jump * c.rep_loop->side_peak() * FS / c.code_rate;
                c.side_n = 0;
                c.sp_p = c.sp_e = c.sp_l = 0;
                c.sp_n = 0;
                c.side_jump_ms = static_cast<double>(c.ms());
                ctx.log.push_back(sig_name(c.key, *c.def) + std::string(": off a BOC side peak"));
            }
        }
    }
    if (c.since_coast_ms < COAST_STEP_MS && c.step_n < COAST_STEP_EP) {   // (coast_step's: the change from the steady lag)
        c.step_err += err * FS / c.code_rate - c.err_ss;
        c.step_n++;
    } else if (c.st == ChState::TRACK && !c.reconverging() && ms_track >= 3000) {   // (at the settled bandwidth)
        c.err_ss += (err * FS / c.code_rate - c.err_ss) * std::min(1.0, c.pms / 1000.0);
        c.ss_ms += c.pms;
    }
    const double bd = c.st == ChState::PULL_IN ? 3.0 : (ms_track < 3000 ? 1.0 : 0.5);
    const double aided = c.chip_hz * (1 + c.doppler() / c.carrier_hz);
    c.code_rate = aided - 4 * bd * err;
    // (the DLLs' common correction: coast_aided's rate bias - settled, strong, not re-converging)
    if (c.st == ChState::TRACK && c.hard && ms_track >= 3000 && c.cn0 >= RATE_BIAS_CN0 && !c.reconverging() && c.locked_ms > 0)
        rate_bias_ += (-4 * bd * err / aided - rate_bias_) * std::min(1.0, c.pms / RATE_BIAS_MS);
    // phase lock (for the symbols)
    c.since_coast_ms += c.pms;
    if (c.st == ChState::TRACK && c.pli > c.pli_lock && c.cn0 >= CN0_LOCK + 2) {
        c.locked_ms += c.pms;
        if (c.locked_ms >= 1000) trk_home_ = trk_ant_;
    }
    else c.locked_ms = 0;
    // the navigation decoder: the data component's prompt of every phase-tracked epoch
    if (!c.nav || c.st != ChState::TRACK) return;
    c.nav->epoch(k, c.D, c.cn0 >= CN0_LOCK, c.locked_ms);
    if (c.nav->key != c.key) {
        // a GLONASS slot learnt: the decoder moves its outputs over; the next
        // channel on this k starts with that key (its ephemeris moves with it:
        // housekeeping, outside this hot path - see the code-shape rule)
        rekeys.push_back({c.key, c.nav->key});
        if (c.def->fdma_step_hz != 0) ctx.fdma_key[c.prn] = {c.nav->key, ctx.host_t};
        c.key = c.nav->key;
    }
}

bool Receiver::tx_time(const Channel& c, double n, double* t) const {
    double t0;
    if (c.st != ChState::TRACK || !c.nav || !c.nav->time_at(static_cast<int64_t>(c.ep), &t0)) return false;
    const double tt = t0 + (n - c.t_epoch) * c.code_rate / FS / c.chip_hz;
    *t = wrap_mod(tt, sys_period_s(c.sys()));
    return true;
}

void Receiver::request_capture(Channel& c, int epochs) {
    if (m_ < 2 || c.cap_left > 0 || c.cap_ready) return;
    c.cap = SpatialCap{};
    c.cap_left = epochs;
}

Channel* Receiver::slot_for(const AcqResult& r, const Target& t) {
    // an SBAS GEO (not ranging) in its own GEO_SLOTS only, never one of the max_ch others (a GEO
    // past them had taken a free one and kept it: victim_of spared every GEO while any of the
    // MAX_CH slots was idle - always at cpu 0 / 1 -, and the roof's 7 GEOs held 4 of the 12 for
    // hours while G04 at 47 dB-Hz, three Galileo and six B1C satellites waited); a second signal
    // (L1C, L1S) beside them, SEC_SLOTS - past those it counts as the others (and gives way)
    auto geo = [](const SigDef& d) { return d.sys == Sys::SBAS && !d.in_pvt; };
    Channel* slotp = nullptr;
    int used = 0, geos = 0, secs = 0, datas = 0;
    for (auto& c : ch) {
        if (c.st != ChState::IDLE) {
            if (!c.prob) (geo(*c.def) ? geos : second_sig(*c.def) ? secs : data_ch(c) ? datas : used)++;
        } else if (!slotp) {
            slotp = &c;
        }
    }
    used += std::max(0, geos - GEO_SLOTS) + std::max(0, secs - sec_slots()) + std::max(0, datas - data_slots());
    const bool is_geo = geo(sig_def(t.sig)), is_sec = second_sig(sig_def(t.sig));
    // (a data slot: an unhealthy OSNMA sender's first; a healthy one's while every sender helps and
    // no regular slot is free - the share rule left the roof's E27 unsearched, and the KROOT waited)
    const bool unh = unhealthy(t.key);
    const bool is_data = sig_def(t.sig).in_pvt && (unh || osnma_need >= 2) && data_keep(t.key, r.cn0);
    slot_data_ = slot_prob_ = false;
    if (slotp && unh && is_data && datas < data_slots()) return slot_data_ = true, slotp;
    if (slotp && ((!is_geo && used < max_ch - (is_sec ? SEC_BORROW_FREE : 0)) || (is_geo && geos < GEO_SLOTS) || (is_sec && secs < sec_slots())))
        return !is_geo && !is_sec && newcomer_waits(t) ? nullptr : slotp;
    if (slotp && is_data && datas < data_slots()) return slot_data_ = true, slotp;
    // a second signal with no room: the satellites take turns - the one tracked SEC_ROTATE_MS
    // gives way, and waits SEC_AGAIN_MS
    if (is_sec) {
        const int i = sec_turn(ch);
        Channel* v = i >= 0 ? &ch[static_cast<size_t>(i)] : nullptr;
        if (v) {
            retry_at_[tkey(v->sig, v->prn)] = now_ms() + SEC_AGAIN_MS;
            turn_from_[tkey(t.sig, t.prn)] = {tkey(v->sig, v->prn), now_ms()};
            end_ch(*v, sig_name(v->key, *v->def) + " gives its turn to " + sig_name(t.key, sig_def(t.sig)));
        }
        return v;
    }
    // (the GEOs in their own GEO_SLOTS aren't the others' to take - also with every slot
    // busy: at cpu = 2 the 16 + 3 fill MAX_CH, and the GEOs gave theirs to ranging ones)
    // A find is unproven: it takes a slot that gives the fix nothing (a second signal past its
    // slots, a useless one, a silent GEO) at once; one a proven channel holds only once it is proven
    // itself - meanwhile in a probation slot (settle() decides then, with its tracked C/N0)
    bool need_proof = false;
    const int i = is_geo ? geo_victim(r.cn0, &need_proof) : victim_of(t, r.cn0, false, &need_proof);
    if (i >= 0 && (!need_proof || !probation_on())) return make_room(t, r.cn0, i);
    if (i >= 0 && prob_free()) return slot_prob_ = true, slotp;
    return nullptr;
}

int Receiver::geo_victim(double cn0, bool* need_proof, bool proven_only) const {
    // a GEO with no room: it replaces one tracked 10 s+ without a message (a false lock - a strong
    // satellite's cross-correlation) or, proven, one 6 dB weaker than it - never the one whose
    // corrections the fix uses (sbas_corr), never one on probation
    const int corr = corr_geo();
    int v = -1;
    bool silent_v = false;
    for (size_t i = 0; i < ch.size(); i++) {
        const Channel& c = ch[i];
        if (c.st == ChState::IDLE || c.prob || c.sys() != Sys::SBAS || c.def->in_pvt || c.key == corr) continue;
        const bool silent = c.nav && c.nav->frames == 0 && c.ms() > 10000;
        if (!silent && !((c.proven || !proven_only) && c.cn0 < cn0 - 6)) continue;
        // (a silent one first, then the weakest)
        if (v < 0 || (silent && !silent_v) || (silent == silent_v && c.cn0 < ch[static_cast<size_t>(v)].cn0)) {
            v = static_cast<int>(i);
            silent_v = silent;
        }
    }
    *need_proof = v >= 0 && !silent_v;
    return v;
}

bool Receiver::prob_free() const {
    int n = 0;
    bool idle = false;
    for (const auto& c : ch) {
        n += c.st != ChState::IDLE && c.prob;
        idle = idle || c.st == ChState::IDLE;
    }
    return idle && n < PROB_SLOTS;
}

bool Receiver::proof(const Channel& c) const {
    if (c.st != ChState::TRACK || c.reconverging() || c.ms() < c.xc_from_ms + PROVE_XC_MS) return false;
    const bool data = c.nav && c.nav->time_known();
    // (an SBAS GEO / QZSS L1S: a message - the symbols' stand-in decoder has no time)
    if (c.sys() == Sys::SBAS || c.sig == Sig::QZS_L1S) return c.nav && c.nav->frames > 0;
    if (data) return true;
    if (c.locked_ms < PROVE_LOCK_MS) return false;
    // on a whole-kHz line of a much stronger proven one of its family: its data, not its lock
    for (const auto& o : ch)
        if (&o != &c && o.st == ChState::TRACK && o.proven && line_pair(*o.def, *c.def) && o.cn0 >= c.cn0 + XC_PROVE_DB && on_line(c.fc - o.fc, 40))
            return false;
    return true;
}

bool Receiver::settle(Channel& c) {
    // a proven probation channel: a free slot, else the one it may take now (its tracked C/N0) from a
    // proven channel; one that may be its victim but isn't proven yet is waited for (it proves itself
    // or dies) - false: still waiting (housekeeping releases it PROB_MAX_MS after its start)
    c.prob = false;
    const Target t{c.sig, c.prn, c.key, c.carrier_hz};
    const bool is_geo = c.sys() == Sys::SBAS && !c.def->in_pvt;
    // (slot_for's count: a GEO / second signal / data channel past its own slots counts as the others)
    int used = 0, geos = 0, secs = 0, datas = 0;
    for (const auto& q : ch)
        if (q.st != ChState::IDLE && !q.prob && &q != &c) {
            if (q.sys() == Sys::SBAS && !q.def->in_pvt) geos++;
            else if (second_sig(*q.def)) secs++;
            else if (data_ch(q)) datas++;
            else used++;
        }
    used += std::max(0, geos - GEO_SLOTS) + std::max(0, secs - sec_slots()) + std::max(0, datas - data_slots());
    if (is_geo ? geos < GEO_SLOTS : used < max_ch) return true;
    c.prob = true;   // (not counted while its victim is chosen)
    bool need_proof = false;
    const int i = is_geo ? geo_victim(c.cn0, &need_proof, true) : victim_of(t, c.cn0, false, &need_proof, true);
    if (i < 0) return false;
    c.prob = false;
    make_room(t, c.cn0, i);
    return true;
}

bool Receiver::start_channel(const AcqResult& r, const Target& t) {
    if (!admitted(t)) return false;
    Channel* slotp = slot_for(r, t);
    if (!slotp) return false;
    Channel& c = *slotp;
    c = Channel{};
    {
        const size_t i = static_cast<size_t>(&c - ch.data());
        if (ch_gen_.size() < ch.size()) ch_gen_.resize(ch.size(), 0);
        if (i < ch_gen_.size()) ch_gen_[i]++;
    }
    c.data_slot = slot_data_;
    c.prob = slot_prob_;
    c.proven = !probation_on();
    trk_epoch_++;   // (something heard on the tracking tuner: trk_deaf counts again)
    const SigDef& d = sig_def(t.sig);
    // FDMA: a channel k a decoder named lately starts with that satellite's
    // key (and its kept ephemeris) - unless its orbit has it below the horizon
    // by now (its antipode, on the same k, rose); its decoder re-keys it if
    // another came
    int key = t.key;
    if (d.fdma_step_hz != 0) {
        auto it = ctx.fdma_key.find(t.prn);
        if (it != ctx.fdma_key.end() && ctx.host_t - it->second.t < FDMA_KEY_S) {
            const auto ie = ctx.eph.find(it->second.key), ia = ctx.alm.find(it->second.key);
            const Eph* e = ie != ctx.eph.end() ? &ie->second : ia != ctx.alm.end() ? &ia->second : nullptr;
            double el = 90, dop = 0;
            if (!e || !predict(*e, t.carrier_hz, &el, &dop) || el >= BELOW_DEG) key = it->second.key;
        }
    }
    c.key = key;
    c.sig = t.sig;
    c.def = &d;
    c.prn = t.prn;
    c.pms = d.period_ms;
    c.chips = d.chips;
    c.chip_hz = d.chip_hz;
    c.carrier_hz = t.carrier_hz;
    c.hard = !d.bandlimit;
    if (c.hard) {
        make_ext(primary_code(t.sig, t.prn, d.pilot), c.chips, c.code_ext);
        make_ext(primary_code(d.noise_sig, d.noise_prn), c.chips, c.noise_ext);
    } else {
        // a carrier off the VFO's centre sees the band asymmetric: complex
        // replicas, the waveform the receiver really gets (replica.hpp)
        const double f_off = t.carrier_hz - rf_;
        const double centre = std::fabs(f_off) >= 1000 ? -f_off : 0.0;
        c.rep_loop = get_replica(t.sig, t.prn, d.pilot, centre);
        if (d.pilot && d.data) c.rep_data = get_replica(t.sig, t.prn, false, centre);
        c.rep_noise = get_replica(d.noise_sig, d.noise_prn, false);
        if (!c.rep_loop) return false;
        // the tables are read at the loops' table's index: one of another length
        // (a module's noise code of another family) is not used
        if (c.rep_data && c.rep_data->size() != c.rep_loop->size()) {
            ctx.log.push_back(sig_name(key, d) + ": its data code's length differs from the pilot's - data not read");
            c.rep_data = nullptr;
        }
        if (!c.rep_noise || c.rep_noise->size() != c.rep_loop->size()) c.rep_noise = get_replica(t.sig, 0, false);
        if (c.rep_noise && c.rep_noise->size() != c.rep_loop->size()) c.rep_noise = nullptr;
        // E / L at whole table entries: the gain for the offset actually used
        const int os = c.rep_loop->os();
        c.dll_d = static_cast<double>(std::llround(d.dll_d_chips * os)) / os;
        c.dll_g = c.rep_loop->dll_gain(c.dll_d);
    }
    // the counts in ms of signal: 100 ms C/N0 windows, 10 ms coherent sums
    c.cn0_ep = std::max(1, 100 / c.pms);
    c.cn0_off = c.pms == 1 ? 30.0 : 10 * std::log10(1000.0 / c.pms);
    // a pilot carries part of the signal's power: C/N0 is the whole signal's
    if (d.loop_share < 1) c.cn0_off += 10 * std::log10(1 / d.loop_share);
    // (the phase lock's free-running 10 ms - a signal whose sign flips more often
    // than GPS's keeps its sums to the symbols instead once tracking, see loops)
    c.pli_ep = std::max(1, 10 / c.pms);
    c.sum_ep = std::max(1, std::min(10 / c.pms, d.sum_epochs));
    c.sec.code = secondary_code(t.sig, t.prn, d.pilot);   // the loops' component's (the pilot's, if any)
    c.f_off = t.carrier_hz - rf_;
    c.fc = c.f_int = r.freq;
    // a signal without a pilot whose symbols are shorter than GPS's 20 ms bits
    // (SBAS / L1S / B1I D2 2 ms, the GLONASS meander 10 ms): its sign may flip from
    // one epoch to the next at edges not known yet - the pull-in's FLL compares
    // single epochs (5 ms sums across those edges held only +-50 Hz and false-locked)
    const bool short_sym = !d.pilot && d.sym_ms / d.period_ms < 20;
    c.fl_len = r.cn0 >= 37 || short_sym ? 1 : std::max(1, 5 / c.pms);
    c.code_rate = c.chip_hz * (1 + c.doppler() / c.carrier_hz);
    const double Ls = c.chips / c.code_rate * FS;
    // the latest code period that starts with its samples still in the ring
    const double first = static_cast<double>(acq_t0_) + r.code_start;
    const double target = static_cast<double>(end_) - 2.0 * period_samples(d);
    const double k = std::max(0.0, std::floor((target - first) / Ls));
    c.t_epoch = first + k * Ls;
    {
        // (mass_note's: the code phase found against the lost channel's grid)
        const double nm = now_ms();
        const auto it = loss_rec_.find(tkey(t.sig, t.prn));
        if (nm - mass_ms_ < 5000 && it != loss_rec_.end() && nm - it->second.ms < 8000 && it->second.Ls > 0) {
            const LossRec& q = it->second;
            const double pred = q.t_epoch + std::round((c.t_epoch - q.t_epoch) / q.Ls) * q.Ls;
            mass_d_.push_back({sig_name(t.key, d), {c.t_epoch - pred, q.Ls}});
        }
    }
    // (GNSS_SIDE_START=+-1, a test: a BOC channel started on its early / late side peak - the
    // side-peak guard's time to take it off)
    static const int side_start = getenv("GNSS_SIDE_START") ? atoi(getenv("GNSS_SIDE_START")) : 0;
    if (side_start && d.mod == Mod::BOC11 && c.rep_loop && c.rep_loop->side_peak() > 0)
        c.t_epoch += (side_start > 0 ? 1 : -1) * c.rep_loop->side_peak() * FS / c.code_rate;
    // the carrier refined first where the search's bins are wider than the pull-in's
    // two-quadrant FLL holds: a 4 / 10 ms band-limited code (bins 1 / 2T apart, the
    // FLL +-1 / 4T), a 1 ms code with short symbols (500 Hz bins, +-250 Hz: SBAS /
    // GLONASS found 100-250 Hz off false-locked on a multiple of 1 / 2T at 33-38 dB-Hz), and
    // SigDef::pull_refine's 1 ms code found in a search's coarse 500 Hz bins (its peak's
    // interpolation up to ~60 Hz off, the 5 ms FLL's +-50 Hz: NavIC L5 at 33-37 dB-Hz sat
    // 100 Hz off, in 9 of 60 channels; a deep search's 25 Hz bins are more exact than this)
    const bool coarse = pull_refine(d) && c.hard && r.bin_hz > 100;
    if ((!c.hard && c.pms >= 4) || short_sym || coarse) {
        // (a correction past 1.5 of the search's bin spacing, 1 / 2T - the search may
        // pick the bin next to the signal's, but not one further - is the estimate's
        // noise: the search's frequency kept; a third of a bin, 94 Hz for E1, refused
        // a right correction of a 38 dB-Hz E1 found a bin off, which then false-locked.
        // A pilot with a secondary code: 0.95 / T - the search's block isn't aligned to
        // the code's epoch, a chip of the overlay turning inside it splits the peak, up to
        // 0.74 / T off (B1C found 73-89 Hz off, refined to within 6 Hz, refused at 75 Hz:
        // then held on an alias); its halves' estimate holds +-1 / T)
        const double f = refine_freq(c);
        if (std::fabs(f - c.fc) <= refine_max_hz(c)) {
            c.fc = c.f_int = f;
            c.code_rate = c.chip_hz * (1 + c.doppler() / c.carrier_hz);
        }
    }
    c.st = ChState::PULL_IN;
    c.t_start = 0;
    c.ep = 0;
    c.nav = make_navdec(t.sig, key, t.prn, &ctx);
    // no decoder to tell the symbols' phase: the loops' sums would be cut at k %
    // sym_ms, across the symbol edges half the time (SBAS at 44 dB-Hz: PLI 0.32,
    // never locked) - a stand-in finds it (navdec.hpp make_symsync)
    if (!c.nav && short_sym) c.nav = make_symsync(t.sig, key, t.prn, &ctx);
    char b[160];
    snprintf(b, sizeof b, "%s acquired: %+.0f Hz Doppler, ~%.0f dB-Hz (peak %.1f x the mean)%s", sig_name(key, d).c_str(),
             r.freq - c.f_off, r.cn0, r.metric, c.prob ? " - on probation" : "");
    c.acq_note = b;   // told once the pull-in succeeded (a false alarm leaves no trace in the event log)
    ctx.log.push_back(b);
    if (second_sig(sig_def(t.sig)) && admit_room < 1e8) sec_pull_until_ms = now_ms() + SEC_PULL_MS;
    return true;
}

bool Receiver::newcomer_waits(const Target& t) const {
    if (alone_ || !sig_def(t.sig).in_pvt) return false;
    const double now = now_ms();
    auto waiting = [&](const LostSat& l) { return now - l.t_ms <= LOST_GUARD_MS && !tracked(l.t.prn, l.t.sig) && !ranging_tracked(l.t.key); };
    // a clock group's ranging satellites tracked + lost lately (a satellite adds to the fix only
    // with another of its clock - QZSS beside GPS does, a lone B1C satellite doesn't)
    auto count = [&](int g) {
        int n = 0;
        for (const auto& c : ch) n += c.st != ChState::IDLE && c.def->in_pvt && clock_group(c.sys()) == g;
        for (const auto& [k, l] : lost_) n += waiting(l) && clock_group(sig_def(l.t.sig).sys) == g;
        return n;
    };
    const int gt = clock_group(sig_def(t.sig).sys);
    if (count(gt) >= 2) return false;
    for (const auto& [k, l] : lost_)
        if (l.t.key != t.key && waiting(l) && clock_group(sig_def(l.t.sig).sys) != gt && count(clock_group(sig_def(l.t.sig).sys)) >= 2) return true;
    return false;
}

bool Receiver::audit_ok(const Target& t) const {
    if (m_ < 2 || !audit_array || alone_ || !sig_def(t.sig).in_pvt) return false;
    // its list with fewer than KEEP_MIN satellites tracked (none in a sky that fills the slots before
    // it gets one): with more, the tracked ones carry the checks, and its PRNs not in view would be
    // searched for nothing at every pass (the clean 10-min loop at cpu High: 22 s of searches, 7 before)
    const Sig lead = sig_def(t.sig).acq_with;
    int n = 0;
    for (const auto& c : ch) n += c.st != ChState::IDLE && c.def->in_pvt && c.def->acq_with == lead;
    return n < KEEP_MIN;
}

void Receiver::audit_hit(const Target& t, const AcqResult& r) {
    const int k = tkey(t.sig, t.prn);
    if (!audit_mem_.count(k) && audit_mem_.size() >= AUDIT_MAX) return;
    AuditMem& e = audit_mem_[k];
    const SigDef& d = sig_def(t.sig);
    trk_epoch_++;   // (sky on this tuner: trk_deaf counts again - the roof Pi left CH0 in the second its audit found G28 there)
    if (d.bandlimit && !e.rep) {
        const double f_off = t.carrier_hz - rf_;
        e.rep = get_replica(t.sig, t.prn, d.pilot, std::fabs(f_off) >= 1000 ? -f_off : 0.0);
    }
    if (e.t_ms < -1e17) {
        char b[160];
        snprintf(b, sizeof b, "%s found (%+.0f Hz Doppler, ~%.0f dB-Hz) with no slot to track it: its spatial signature taken (the audit)",
                 sig_name(t.key, d).c_str(), r.freq - (t.carrier_hz - rf_), r.cn0);
        ctx.log.push_back(b);
    }
    e.t = t;
    e.fc = r.freq;
    e.t_ms = now_ms();
    e.hits++;
    e.next_ms = e.t_ms + (e.hits < AUDIT_FAST ? AUDIT_EVERY_MS : AUDIT_SLOW_MS) * prot_slow;
    e.miss = 0;
    AcqSig a;
    if (!acq_capture(t, r, e.rep.get(), &a.cap)) return;
    a.key = t.key;
    a.sig = t.sig;
    a.t = time_of(static_cast<double>(end_));
    a.cn0 = r.cn0;
    a.carrier_hz = t.carrier_hz;
    acq_sigs.push_back(std::move(a));
}

bool Receiver::acq_capture(const Target& t, const AcqResult& r, const Replica* rep, SpatialCap* cap) const {
    const SigDef& d = sig_def(t.sig);
    if (m_ < 2 || static_cast<int>(ant_.size()) != m_ || (d.bandlimit && !rep)) return false;
    std::vector<int8_t> code;
    if (!rep) {
        code = primary_code(t.sig, t.prn, d.pilot);
        if (code.empty()) return false;
    }
    const int nch = static_cast<int>(code.size());
    const double rate = d.chip_hz * (1 + (r.freq - (t.carrier_hz - rf_)) / t.carrier_hz);   // chips / s
    const double Ls = d.chips / rate * FS;   // a code period, samples
    // (the ring's oldest usable sample, never before the stream's start: a period before it
    // would be cast to uint64_t from a negative position)
    const double lo = std::max(0.0, static_cast<double>(end_) - static_cast<double>(Ring::SZ) + 64), hi = static_cast<double>(end_);
    const double first = static_cast<double>(acq_t0_) + r.code_start;
    // the code periods still in the rings (none with calibration noise)
    struct Span {
        uint64_t n0;
        size_t len;
        double s;
    };
    std::vector<Span> sp;
    for (double k = std::ceil((lo - first) / Ls); first + (k + 1) * Ls <= hi; k++) {
        const double s = first + k * Ls;
        const uint64_t n0 = static_cast<uint64_t>(std::ceil(s));
        const size_t len = static_cast<size_t>(std::ceil(s + Ls) - std::ceil(s));
        if (n0 + len <= end_ && !overlaps_bad(n0, n0 + len)) sp.push_back({n0, len, s});
    }
    if (sp.empty()) return false;
    // a period's replica x the carrier wipe (dt: the code start moved by dt samples); a band-limited
    // table scaled to unit power per sample like the channels' (correlate_bl), complex conjugated
    const bool cplx = rep && rep->is_complex();
    const double g = rep ? 1.0 / std::max(1e-6, rep->rms()) : 1.0;
    std::vector<cd> w;
    std::vector<cf> tmp;
    auto make = [&](const Span& p, double dt) {
        w.resize(p.len);
        cd z = std::polar(1.0, -2 * M_PI * std::fmod(r.freq * static_cast<double>(p.n0) / FS, 1.0));
        const cd st = std::polar(1.0, -2 * M_PI * r.freq / FS);
        for (size_t i = 0; i < p.len; i++) {
            const double ph = (static_cast<double>(p.n0 + i) - p.s - dt) * rate / FS;
            cd v;
            if (rep) {
                v = cplx ? cd(rep->at(ph), -rep->at_im(ph)) : cd(rep->at(ph), 0.0);
            } else {
                int ci = static_cast<int>(std::floor(ph)) % nch;
                if (ci < 0) ci += nch;
                v = code[static_cast<size_t>(ci)];
            }
            w[i] = g * v * z;
            z *= st;
            if ((i & 1023) == 1023) z /= std::abs(z);
        }
    };
    auto corr = [&](const Ring& ring, const Span& p, size_t a0, size_t a1) {
        const cf* x = ring.get(p.n0 + a0, a1 - a0, tmp);
        cd acc = 0;
        for (size_t i = a0; i < a1; i++) acc += cd(x[i - a0]) * w[i];
        return acc;
    };
    // the code start refined on the tracking stream (the search's is a sub-sample parabola - a BOC
    // peak loses ~2 dB 0.25 sample off): the power 0.3 sample either side, a parabola
    double pw[3] = {0, 0, 0};
    for (int j = 0; j < 3; j++)
        for (const Span& p : sp) {
            make(p, 0.3 * (j - 1));
            pw[j] += std::norm(corr(trk_, p, 0, p.len));
        }
    const int jb = pw[0] > pw[1] && pw[0] >= pw[2] ? 0 : pw[2] > pw[1] ? 2 : 1;
    const double den = pw[0] - 2 * pw[1] + pw[2];
    const double dt = jb == 1 && den < 0 ? 0.15 * (pw[0] - pw[2]) / den : 0.3 * (jb - 1);
    // every antenna's prompts, each period in pieces of <= AUDIT_PIECE_MS (no sign flips inside a
    // period: the data / secondary-code chips turn at its edges)
    const int pieces = std::max(1, d.period_ms / AUDIT_PIECE_MS);
    *cap = SpatialCap{};
    cap->m = m_;
    cap->R.assign(static_cast<size_t>(m_ * m_), 0.0);
    cap->n0 = sp.front().n0;
    for (const Span& p : sp) {
        make(p, dt);
        for (int q = 0; q < pieces; q++) {
            const size_t a0 = p.len * static_cast<size_t>(q) / static_cast<size_t>(pieces);
            const size_t a1 = p.len * static_cast<size_t>(q + 1) / static_cast<size_t>(pieces);
            cd pa[MAX_ANT];
            for (int a = 0; a < m_; a++) pa[a] = corr(ant_[static_cast<size_t>(a)], p, a0, a1);
            for (int a = 0; a < m_; a++)
                for (int b = 0; b < m_; b++) cap->R[static_cast<size_t>(a * m_ + b)] += pa[a] * std::conj(pa[b]);
            cap->epochs++;
            cap->samples += static_cast<double>(a1 - a0);
        }
        cap->n1 = p.n0 + p.len;
    }
    return cap->epochs >= std::max(10, 2 * m_);
}

double Receiver::refine_freq(const Channel& c) const {
    const double Ls = c.chips / c.code_rate * FS;
    // the ring's oldest usable sample - not before the stream's start (a negative position cast to
    // uint64_t: UB; on aarch64 every period before it read samples 0.. and biased the estimate)
    const double lo = std::max(0.0, static_cast<double>(end_) - static_cast<double>(Ring::SZ) + 64);
    const double r = c.code_rate / FS;   // chips per sample
    cd acc = 0;
    int used = 0;
    std::vector<cf> tmp;
    // the replica: hard chips, else the table - a complex one (an off-centre
    // carrier: the band the receiver really sees) conjugated, as correlate_bl does
    const Replica* rep = c.hard ? nullptr : c.rep_loop.get();
    const bool cplx = rep && rep->is_complex();
    const int imax = c.chips + 2;
    // the channel's code periods back from its first epoch, as many as the ring
    // holds (<= 40; a 1 ms code: <= 100, the halves' products are noisier)
    const int jmax = std::max(40, 100 / c.pms);
    // SigDef::pull_refine's 1 ms code with 20 ms symbols: neighbouring whole periods' prompts,
    // 1 ms apart (+-500 Hz holds the coarse bins' error) - a symbol edge between two turns one
    // product in 20 over, which only shortens the sum; ~3x less noise than the halves
    const bool whole = pull_refine(*c.def) && c.hard && !c.def->pilot && c.def->sym_ms / c.pms >= 20;
    cd later = 0;
    bool have_later = false;
    for (int j = 1; j <= jmax; j++) {
        const double s = c.t_epoch - j * Ls;
        if (s < lo) break;
        const uint64_t n0 = static_cast<uint64_t>(std::ceil(s));
        const size_t len = static_cast<size_t>(std::ceil(s + Ls) - std::ceil(s));
        if (n0 + len > end_ || overlaps_bad(n0, n0 + len)) {
            have_later = false;
            continue;
        }
        const cf* x = trk_.get(n0, len, tmp);
        const size_t h = len / 2;
        // the carrier wiped at fc (the phase reference cancels in the product)
        cd z = std::polar(1.0, -2 * M_PI * std::fmod(c.fc * static_cast<double>(n0) / FS, 1.0));
        const cd st = std::polar(1.0, -2 * M_PI * c.fc / FS);
        cd p1 = 0, p2 = 0;
        for (size_t i = 0; i < len; i++) {
            const double ph = (static_cast<double>(n0 + i) - s) * r;
            cd v = 0;
            if (rep) v = cplx ? cd(rep->at(ph), -rep->at_im(ph)) : cd(rep->at(ph), 0);
            else if (c.hard && !c.code_ext.empty()) v = c.code_ext[static_cast<size_t>(std::clamp(static_cast<int>(std::floor(ph)) + 1, 0, imax))];
            (i < h ? p1 : p2) += cd(x[i]) * z * v;
            z *= st;
        }
        if (whole) {
            // (j runs back in time: the period after this one is `later`)
            if (have_later) {
                acc += later * std::conj(p1 + p2);
                used++;
            }
            later = p1 + p2;
            have_later = true;
            continue;
        }
        acc += p2 * std::conj(p1);
        used++;
    }
    if (!used || !(std::abs(acc) > 0)) return c.fc;
    // the halves' centres are half a period apart (whole periods: one)
    return c.fc + std::arg(acc) / (2 * M_PI * (whole ? Ls : Ls / 2) / FS);
}

// The false-lock watchdog (from housekeeping): C/N0 without the lock the signal itself
// would show. The sign of it by what the signal carries:
//  - a pilot with a secondary code: no phase of the code fits the prompts' signs at >= 28
//    dB-Hz as read (sec_test: SecCode::fails) - the Costas loop's other stable point, an odd
//    multiple of 1 / 2T off, the prompts' sign turning every epoch (B1C: 7 % of its
//    acquisitions held 50 Hz off for good, C/N0 4 dB low, never decoded)
//  - SigDef::pull_refine (data only; and GPS / QZSS C/A - Receiver::pull_refine): C/N0 >=
//    CN0_LOCK + 3 but no phase lock - a multiple
//    of 1 / 2T of the FLL's sums off (the pull-in's 5 ms: 100 Hz, tracking's 10 ms: 50 Hz;
//    NavIC L5 found ~60 Hz off at 33-37 dB-Hz, kicked by DME pulses)
// either for FALSE_LOCK_MS (then every FALSE_LOCK_AGAIN_MS): the carrier refined from the
// ring (refine_freq) and moved where that finds it more than 0.6 of the loop's alias (1 / 2T
// of its sums) off - a weak or jammed one in lock reads near 0 - within what the estimate
// holds (refine_max_hz). One move for both: the NCO and the loop's integrator by the
// offset, the FLL's sums and the secondary-code test started over - the PLL locks from
// there (the NavIC watchdog pulled its channel in again instead: with the coarse refine
// switched off, 8 NavIC L5 + 8 B1C scenes, the same 19 moves and 104 ephemerides either way,
// re-pulling every kind 102). And:
//  - an SBAS GEO (or a QZSS L1S channel: the same messages and code family) under 32 dB-Hz
//    that decoded no message in 30 s (they decode down to ~28 dB-Hz): a strong GPS
//    satellite's cross-correlation a few Hz off its line, tracked at ~27 dB-Hz for good -
//    nothing to move: dropped, searched again in a minute (a stronger one without messages
//    stays: its decoder's finding, nav_sbas.cpp). Not one lost anyway (the loss is handled
//    after this)
// true: c was dropped
static bool fl_nolock_on() {
    static const bool on = !(getenv("GNSS_FL_NOLOCK") && std::string(getenv("GNSS_FL_NOLOCK")) == "0");
    return on;
}

bool Receiver::false_lock(Channel& c, double now) {
    if (c.st != ChState::TRACK) {
        c.fl_bad_ms = 0;
        return false;
    }
    // (by the signal: QZSS L1S - the same messages on a C/A code - is keyed to its satellite)
    const bool sbas_msg = c.sig == Sig::SBAS_L1 || c.sig == Sig::QZS_L1S;
    // a Galileo E1 channel of a satellite no orbit speaks for (no ephemeris, no almanac) that
    // decoded no I/NAV page in NOPAGE_MS under NOPAGE_CN0: no satellite - the research's E20,
    // found at +1.2 kHz in two unrelated recordings (28-33 dB-Hz, never an ephemeris; the same raw
    // baseband Doppler and code phase in both: an artefact). Dropped, its carrier remembered
    // NOPAGE_KEEP_MS (run_job refuses that PRN within NOPAGE_HZ of it), searched again in a minute
    if (c.sig == Sig::GAL_E1 && c.low_ms <= LOSS_MS && c.nav && navdec_available(c.sig) && c.nav->frames == 0 && c.ms() > NOPAGE_MS &&
        c.cn0 < NOPAGE_CN0 && !ctx.eph.count(c.key) && !ctx.alm.count(c.key)) {
        char b[160];
        snprintf(b, sizeof b, "%s dropped: no I/NAV page in %.0f s and no orbit of it (%.0f dB-Hz at %+.0f Hz - not a satellite)",
                 sig_name(c.key, *c.def).c_str(), NOPAGE_MS / 1000.0, c.cn0, c.doppler());
        nopage_[tkey(c.sig, c.prn)] = {c.fc, now + NOPAGE_KEEP_MS};
        retry_at_[tkey(c.sig, c.prn)] = now + 60000;
        end_ch(c, b);
        return true;
    }
    if (sbas_msg && c.low_ms <= LOSS_MS && c.nav && navdec_available(c.sig) && c.nav->frames == 0 && c.ms() > 30000 && c.cn0 < 32) {
        retry_at_[tkey(c.sig, c.prn)] = now + 60000;
        end_ch(c, sig_name(c.key, *c.def) + " dropped: no message in 30 s (a false lock)");
        return true;
    }
    const bool sec = c.def->pilot && !c.sec.code.empty();
    const char* why = nullptr;
    if (sec && !c.sec.synced && c.sec.fails > 0 && c.cn0 >= 28) why = "secondary code not found";
    // (or no 1 s of lock in a row: the weak-GPS sky's G05 with a +3 ppm oscillator sat 50 Hz off
    // (the 20 ms bits' false lock) at 30 dB-Hz with its PLI bouncing 0.26-0.62 - each bounce over
    // half the lock level started the watch again: moved after 23 s, its frame sync 30 s late)
    else if (pull_refine(*c.def) && c.cn0 >= CN0_LOCK + 3 && (c.pli < 0.5 * c.pli_lock || (fl_nolock_on() && c.locked_ms < PROVE_LOCK_MS)))
        why = "no phase lock";
    if (!why) {
        c.fl_bad_ms = 0;
        return false;
    }
    if (c.since_coast_ms < COAST_GRACE_MS) {   // (no verdict on loops re-converging after a coast)
        c.fl_bad_ms = 0;
        return false;
    }
    const uint64_t ms = c.ms();
    if (!c.fl_bad_ms) {
        c.fl_bad_ms = ms;
        c.fl_try_ms = ms + FALSE_LOCK_MS;
    }
    if (ms < c.fl_try_ms) return false;
    c.fl_try_ms = ms + FALSE_LOCK_AGAIN_MS;
    const double f = refine_freq(c), df = f - c.fc;
    const double alias = 1000.0 / (2.0 * c.pms * c.sum_ep);
    if (std::fabs(df) < 0.6 * alias || std::fabs(df) > refine_max_hz(c)) return false;
    char b[160];
    snprintf(b, sizeof b, "%s: %s at %.0f dB-Hz - its carrier %+.1f Hz off, moved (a false lock)", sig_name(c.key, *c.def).c_str(), why, c.cn0, df);
    ctx.log.push_back(b);
    c.f_int += df;
    c.fc = f;
    c.xc_from_ms = ms;   // (judged as a young channel again)
    c.fl_sum = 0;
    c.fl_n = 0;
    c.fl_have = false;
    c.sec.hist.clear();
    c.sec.fails = 0;
    c.fl_bad_ms = 0;
    return false;
}

double Receiver::pli_limit(const Channel& c) const {
    // the phase-lock sum's length while tracking - loops()' rules: 10 ms (pli_ep),
    // or within the symbols when the sign may flip sooner (one epoch while a
    // secondary code isn't wiped yet)
    const bool sec_wait = !c.sec.code.empty() && !c.sec.synced;
    int sym = 0;
    if (!c.def->pilot) sym = std::max(1, c.nav ? c.nav->sym_epochs() : c.def->sym_ms / c.pms);
    const bool flips = sec_wait || (sym > 0 && sym < 20);
    int n = c.pli_ep;
    if (sec_wait) {
        n = 1;
    } else if (flips) {
        n = std::max(1, std::min(c.sum_ep, sym));
        while (sym % n) n--;
    }
    const double ms = static_cast<double>(n) * c.pms;
    if (ms >= 10 || !(c.cn0 > 0)) return 0.6;   // (GPS: always - its threshold as it was)
    // a locked carrier reads E[cos 2 phi] = 1 - (1 - e^-rho) / rho over a sum of SNR
    // rho (the loops' component's C/N0 x its length): the limit is 0.6 x what this
    // sum reads against what 10 ms would - 1 ms sums at 35 dB-Hz read ~0.6 locked
    const double cn = std::pow(10.0, (c.cn0 + 10 * std::log10(c.def->loop_share)) / 10);
    auto f = [](double rho) { return rho > 1e-9 ? 1 - (1 - std::exp(-rho)) / rho : 0.5 * rho; };
    const double f10 = f(cn * 0.010);
    return f10 > 0 ? 0.6 * f(cn * ms / 1000) / f10 : 0.6;
}

int Receiver::corr_geo() const {
    const auto* s = ctx.find_state<sbas::State>();
    return s ? s->corr_geo : 0;
}

Channel* Receiver::make_room(const Target& t, double cn0, int i) {
    (void)cn0;
    if (i < 0) return nullptr;
    Channel* v = &ch[static_cast<size_t>(i)];
    const std::string why = sig_name(v->key, *v->def) + " dropped: its slot goes to " + sig_name(t.key, sig_def(t.sig)) +
                            (stale(*v) ? std::string(" (not proven in 8 s)") : worth_note(*v));
    // a signal that doesn't range gave its slot to one found a moment ago, which may be a false
    // alarm (G02 at 26 dB-Hz, lost 0.5 s later, took J02's L1S for good): it is searched again
    // first, as a lost one is, while a slot is there for it (acquisition_multi; the GPS
    // receiver alone as it was)
    // A ranging one too (real ION 2017: G28, the strongest, dropped in its pull-in for QZSS J07 - not
    // in view there, a cross-correlation dropped 1.8 s later - was never found again)
    // (not a GEO: one that gave way to a GEO 6 dB stronger has no slot to come back to)
    if (!alone_ && v->st == ChState::TRACK && v->proven && !(v->sys() == Sys::SBAS && !v->def->in_pvt))
        reacq_.push_back({{v->sig, v->prn, v->key, v->carrier_hz}, v->fc, now_ms() + 4000});
    if (v->st == ChState::TRACK) {
        hold(*v, now_ms(), 4000);
        auto hh = held_.find(tkey(v->sig, v->prn));
        if (hh != held_.end()) hh->second.rule = true;
    }
    end_ch(*v, why);
    return v;
}

void Receiver::hold(const Channel& c, double now, double first_ms) {
    if (!retake_on() || alone_ || !c.def->in_pvt || second_sig(*c.def) || !c.proven) return;
    Held h;
    h.t = {c.sig, c.prn, c.key, c.carrier_hz};
    h.fc = c.fc;
    h.clock_hz = clock_hz;
    h.t_ms = now;
    h.next_ms = now + first_ms;
    auto it = fix_worth.find(c.key);
    h.worth = it != fix_worth.end() ? it->second : -1;
    h.cn0 = c.cn0;
    held_[tkey(c.sig, c.prn)] = h;
}

int Receiver::free_slots(const Target& t) const {
    // (room_for's first rule: regular slots free under max_ch - the GEOs / second signals / data
    // channels past their own slots counted in)
    int used = 0, geos = 0, secs = 0, datas = 0;
    bool idle = false;
    for (const auto& c : ch) {
        if (c.st == ChState::IDLE) idle = true;
        else if (!c.prob) ((c.sys() == Sys::SBAS && !c.def->in_pvt) ? geos : second_sig(*c.def) ? secs : data_ch(c) ? datas : used)++;
    }
    used += std::max(0, geos - GEO_SLOTS) + std::max(0, secs - sec_slots()) + std::max(0, datas - data_slots());
    return idle && !newcomer_waits(t) ? std::max(0, max_ch - used) : 0;
}

bool Receiver::unhealthy(int key) const {
    // (an ephemeris decoded within UNHEALTHY_KEEP_S: health changes with an upload, seldom)
    auto it = ctx.eph.find(key);
    return it != ctx.eph.end() && it->second.health != 0 && it->second.t_complete >= 0 && ctx.host_t - it->second.t_complete < UNHEALTHY_KEEP_S;
}

bool Receiver::data_keep(int key, double cn0, double tracked_ms) const {
    if (osnma_need <= 0 || sat_sys(key) != Sys::GAL) return false;
    const int s = osnma_sender ? osnma_sender(key) : 1;
    if (s < 0) return tracked_ms < OSNMA_UNKNOWN_MS;   // (not known yet: its first pages decide)
    (void)cn0;   // (which ones: the data slots, the strongest - trim drops the weakest past them)
    return s > 0;
}

bool Receiver::prob_expired(const Channel& c) const {
    // (only a probation slot's: one in a regular slot is the loss tests' - and any find's, stale)
    return c.prob && c.ms() > PROB_MAX_MS;
}

bool Receiver::stale(const Channel& c) const {
    // a ranging find in a regular slot, not proven in PROB_MAX_MS: it keeps the slot until a find
    // wants it (a GEO's: geo_victim's silent one; a second signal's: its turn)
    return c.st != ChState::IDLE && c.def->in_pvt && !c.proven && !c.prob && c.ms() > PROB_MAX_MS;
}

bool Receiver::useless(const Channel& c) const {
    if (c.st != ChState::TRACK || !c.def->in_pvt) return false;
    // (one kept for its data - data_ch - never: a sender known decodes pages, so it isn't a false
    // lock, and one not known yet is kept OSNMA_UNKNOWN_MS only)
    if (data_ch(c)) return false;
    const Eph* e = eph_of(c);
    if (e) return unhealthy(c.key);   // (unhealthy: no fix part)
    return c.nav && navdec_available(c.sig) && !c.nav->time_known() && c.ms() >= DEAD_MS;
}

int Receiver::victim_of(const Target& t, double cn0, bool ahead, bool* need_proof, bool proven_only) const {
    if (need_proof) *need_proof = false;
    // (a satellite whose ephemeris says it is unhealthy: a free slot only - it doesn't go into the fix -
    // unless its data is wanted (data_keep: an OSNMA sender): then a slot that gives the fix nothing)
    if (!sig_def(t.sig).in_pvt) return -1;
    const bool data_only = unhealthy(t.key);
    if (data_only && !data_keep(t.key, cn0)) return -1;
    // a satellite that isn't ranging (L1C, L1S) gives way to one that is: the weakest (not a
    // second signal in its own SEC_SLOTS, nor an SBAS GEO - in its own GEO_SLOTS, never past them)
    int v = -1, secs = 0;
    for (const auto& c : ch) secs += c.st != ChState::IDLE && second_sig(*c.def);
    auto weaker = [&](size_t i) { return v < 0 || ch[i].cn0 < ch[static_cast<size_t>(v)].cn0; };
    for (size_t i = 0; i < ch.size(); i++)
        if (ch[i].st != ChState::IDLE && !ch[i].prob && !ch[i].def->in_pvt && ch[i].sys() != Sys::SBAS &&
            !(secs <= sec_slots() && second_sig(*ch[i].def)) && weaker(i))
            v = static_cast<int>(i);
    // else a ranging satellite that gives the fix nothing and won't (useless): its ephemeris says
    // unhealthy (the roof's E14 at 52 dB-Hz held a slot while G04 at 47 waited), or its decoder found
    // no time in DEAD_MS of tracking (no frame sync: a false lock) - the weakest
    if (v < 0)
        for (size_t i = 0; i < ch.size(); i++)
            if ((useless(ch[i]) || stale(ch[i])) && !ch[i].prob && !data_ch(ch[i]) && weaker(i)) v = static_cast<int>(i);
    if (data_only || v >= 0) return v;   // (never a satellite the fix has or will have)
    // From here on the victim holds a slot the fix has or will have: only a PROVEN newcomer takes it
    // (slot_for: a find waits in a probation slot until then - the roof's false J08 / J09 took the
    // slots of G07 / G14 in the fix and were dropped 0.6 s later), and only from a proven channel
    // (proven_only: settle - an unproven one is waited for, it proves itself or dies in ~3 s)
    auto proven = [&](const Channel& c) { return c.st != ChState::IDLE && !c.prob && (c.proven || !proven_only); };
    auto counted = [&](const Channel& c) { return c.st != ChState::IDLE && !c.prob; };
    if (need_proof) *need_proof = true;
    // else, with several systems, a system short of its share of the slots
    // takes one from a system over its share: its weakest satellite without
    // an ephemeris (it gives the fix nothing yet). The systems sharing them: those with a
    // satellite tracked, and the new one's (every system searched counted, QZSS and NavIC
    // where none are in view gave GPS + BeiDou a share of 3 of 12: 9 + 3 - the B1C report's
    // 6 + 6, its clean sky's 12 in the fix, became 10)
    if (v < 0) {
        std::array<bool, NUM_SYS> sys{};
        int systems = 0;
        auto count = [&](Sys s) {
            if (sys[static_cast<size_t>(s)]) return;
            sys[static_cast<size_t>(s)] = true;
            systems++;
        };
        for (const auto& c : ch)
            if (counted(c) && c.def->in_pvt && !data_ch(c)) count(c.sys());
        count(sig_def(t.sig).sys);
        if (systems > 1) {
            std::array<int, NUM_SYS> n{};   // (a data slot's beside the shares)
            for (const auto& c : ch)
                if (counted(c) && c.def->in_pvt && !data_ch(c)) n[static_cast<size_t>(c.sys())]++;
            const int share = max_ch / systems;
            // a satellite without an ephemeris on its way to one (bit / frame sync, tracked under
            // ON_WAY_MS) isn't taken: the every-system sky's first Galileo satellites took four GPS
            // ones 4-20 s in (G22 1.3 s before its ephemeris; the "lowest" rule below took the first
            // channels, every elevation 90 without an orbit), and the first fix had 7 satellites, HDOP
            // 2.6, instead of 12 / 1.1 - the newcomers get their share once those have ephemerides
            auto on_way = [&](const Channel& c) {
                return !eph_of(c) && c.nav && c.ms() < ON_WAY_MS && (c.nav->time_known() || c.nav->sym_phase() >= 0);
            };
            // (never one STRONG_DB stronger than the one found: the ION recording's strongest, G28 at
            // 49 dB-Hz in its pull-in - not "on its way" yet -, went to a cross-correlation; ahead:
            // its C/N0 not known before the search - make_room decides with it)
            auto strong = [&](const Channel& c) { return !ahead && c.cn0 > cn0 + STRONG_DB; };
            // (nor one kept for its data - an OSNMA sender in a data slot: the share rule's lowest
            // elevation took the roof's E14 for G04 at 82 s)
            auto data = [&](const Channel& c) { return data_ch(c); };
            if (n[static_cast<size_t>(sig_def(t.sig).sys)] < share) {
                // (nor below KEEP_MIN of a system: under four it adds its clock and little else)
                for (size_t i = 0; i < ch.size(); i++) {
                    const Channel& c = ch[i];
                    if (proven(c) && c.def->in_pvt && n[static_cast<size_t>(c.sys())] > std::max(share, KEEP_MIN) && !eph_of(c) &&
                        !on_way(c) && !strong(c) && !data(c) && weaker(i))
                        v = static_cast<int>(i);
                }
                // ... else from a system over its share AND over KEEP_SYS satellites: one without an
                // ephemeris (the weakest), else its lowest one (8 GPS kept 4 slots of 12 for BeiDou's
                // 10 for good - every B1C satellite found beyond them dropped unseen: their fix was
                // enough; ION's G24 / G18 / G08 in the fix went to Galileo ones that got no ephemeris)
                double low = 91;
                int lv = -1, nv = -1;
                for (size_t i = 0; v < 0 && i < ch.size(); i++) {
                    const Channel& c = ch[i];
                    if (!proven(c) || !c.def->in_pvt || n[static_cast<size_t>(c.sys())] <= std::max(share, KEEP_SYS) || on_way(c) ||
                        strong(c) || data(c))
                        continue;
                    double el = 90, dop = 0;
                    const Eph* e = eph_of(c);
                    if (!e) {
                        if (nv < 0 || c.cn0 < ch[static_cast<size_t>(nv)].cn0) nv = static_cast<int>(i);
                        continue;
                    }
                    if (!predict(*e, c.carrier_hz, &el, &dop)) el = 90;
                    if (el < low) {
                        low = el;
                        lv = static_cast<int>(i);
                    }
                }
                // (not while the CPU is tight: High's G08, in the fix, gave its slot to C23 and the
                // governor released C23 0.1 s later - its 36 ms per s the dearest not in the fix)
                if (v < 0) v = nv >= 0 ? nv : cpu_tight ? -1 : lv;
            }
        }
    }
    // else its own system's weakest satellite without an ephemeris (it gives the
    // fix nothing yet), tracked a while, REPLACE_DB under the new one: the slots
    // went first come first served in PRN order, and with more satellites in view
    // than slots (BeiDou B1I: 15-20 in Asia) stronger ones found later never got
    // one - real B1I recording at 12 slots: C59 / C41 (45 dB-Hz) left out beside
    // 38-40 dB-Hz ones. (The one that gave way was the weakest: it takes no slot back.)
    // ahead (room_for, before the search): its tracking time not yet - it is by the time
    // the search ends (C59's pass came 0.3 s before C03 had its 2 s: never searched)
    if (v < 0) {
        const Sys sy = sig_def(t.sig).sys;
        for (size_t i = 0; i < ch.size(); i++) {
            const Channel& c = ch[i];
            if (proven(c) && c.st == ChState::TRACK && c.def->in_pvt && c.sys() == sy && (ahead || c.ms() >= REPLACE_MIN_MS) && !eph_of(c) &&
                c.cn0 + REPLACE_DB <= cn0 && !data_ch(c) && weaker(i))
                v = static_cast<int>(i);
        }
    }
    return v;
}

void Receiver::trim() {
    // slot_for's count (a GEO / second signal past its own slots counts as the others): never over
    // max_ch but when the cpu option lowered it - then released one by one, the least valuable first:
    // a GEO / second signal past its slots (the weakest), else from the system most over its share
    // (max_ch / systems, victim_of's) its weakest without an ephemeris, else its lowest
    auto geo = [](const SigDef& d) { return d.sys == Sys::SBAS && !d.in_pvt; };
    // (a probation channel is beside the slots - the governor's cut releases it first)
    if (gov_trim)
        for (auto& c : ch)
            if (c.st != ChState::IDLE && c.prob) {
                end_ch(c, sig_name(c.key, *c.def) + " released: the CPU can't keep up (on probation)");
            }
    for (;;) {
        int used = 0, geos = 0, secs = 0, datas = 0;
        std::array<int, NUM_SYS> n{};
        int systems = 0;
        for (const auto& c : ch) {
            if (c.st == ChState::IDLE || c.prob) continue;
            (geo(*c.def) ? geos : second_sig(*c.def) ? secs : data_ch(c) ? datas : used)++;
            if (c.def->in_pvt && !data_ch(c) && !n[static_cast<size_t>(c.sys())]++) systems++;
        }
        if (used + std::max(0, geos - GEO_SLOTS) + std::max(0, secs - sec_slots()) + std::max(0, datas - data_slots()) <= max_ch) {
            trim_max_ = max_ch;
            trim_data_ = false;
            return;
        }
        const int share = max_ch / std::max(1, systems);
        int v = -1, over = 0;
        double low = 91;
        bool v_eph = true, v_snd = false, v_inf = false;
        double v_worth = 0;
        // the governor's: by cost (gov_trim) - one not in the fix (the weakest), else the one in
        // the fix worth least (HDOP lost) per CPU second (a GEO / second signal past its slots first)
        int gv = -1;
        double gk = 1e300;
        if (gov_trim)
            for (size_t i = 0; i < ch.size(); i++) {
                const Channel& c = ch[i];
                if (c.st == ChState::IDLE || c.prob || !c.def->in_pvt || geo(*c.def) || second_sig(*c.def) || data_ch(c)) continue;
                const double k = shed_rank(c) + (fix_keeps_without(c) ? 0.0 : 1e7);   // (shed_order's)
                if (k < gk) gk = k, gv = static_cast<int>(i);
            }
        for (size_t i = 0; i < ch.size(); i++) {
            const Channel& c = ch[i];
            if (c.st == ChState::IDLE || c.prob) continue;
            const bool g = geo(*c.def), s = !g && second_sig(*c.def), dc = !g && !s && data_ch(c);
            // (a data slot's guest whose data is no longer wanted - not an OSNMA sender after all -,
            // not in the fix: it goes, not a ranging satellite that had its slot first - the OSNMA
            // scene's E08 came in on a data slot, turned out a non-sender and pushed G30 out: the
            // first fix 9 satellites, not 10)
            const bool guest = !g && !s && !dc && c.data_slot && c.def->in_pvt && !fix_worth.count(c.key);
            if (g || s || dc || guest) {
                if (!((g && geos > GEO_SLOTS) || (s && secs > sec_slots()) || (dc && datas > data_slots()) || guest)) continue;
                if (v < 0 || over < 1000 || c.cn0 < ch[static_cast<size_t>(v)].cn0) v = static_cast<int>(i), over = 1000;
                continue;
            }
            if (!c.def->in_pvt || over >= 1000) continue;
            // (an OSNMA sender while its data is wanted: only when no other ranging channel is left to go
            // - the key-window capture's E27, 45 dB-Hz, authenticated 0.3 s before, went for a weak one)
            const bool snd = osnma_need > 0 && sat_sys(c.key) == Sys::GAL && (!osnma_sender || osnma_sender(c.key) > 0);
            if (v >= 0 && snd && !v_snd) continue;
            if (v >= 0 && !snd && v_snd) v = -1;
            // (then one the fix doesn't use before one it does - of those the one worth least to the
            // HDOP: the key-window capture's shrink took G14, 44 dB-Hz, from the fix - HDOP 1.54 -> 1.85)
            const auto fw = fix_worth.find(c.key);
            const bool inf = fw != fix_worth.end();
            if (v >= 0 && inf && !v_inf) continue;
            if (v >= 0 && !inf && v_inf) v = -1;
            if (inf) {
                if (v < 0 || fw->second < v_worth) v = static_cast<int>(i), over = 0, v_snd = snd, v_inf = true, v_worth = fw->second;
                continue;
            }
            const int o = n[static_cast<size_t>(c.sys())] - share;
            const Eph* e = eph_of(c);
            double el = 90, dop = 0;
            if (e && !predict(*e, c.carrier_hz, &el, &dop)) el = 90;
            // (more over its share; then without an ephemeris before with one; then the weakest / lowest)
            const bool better = v < 0 || o > over ||
                                (o == over && ((!e && v_eph) || ((e != nullptr) == v_eph && (e ? el < low : c.cn0 < ch[static_cast<size_t>(v)].cn0))));
            if (better) v = static_cast<int>(i), over = o, low = el, v_eph = e != nullptr, v_snd = snd, v_inf = false;
        }
        if (over < 1000 && gv >= 0) v = gv;
        if (v < 0) return;
        Channel& c = ch[static_cast<size_t>(v)];
        // a data slot fewer (OSNMA's key chain held: data_slots 2 -> 1) and its surplus satellite healthy:
        // it stays as a ranging channel on its merits - judged with the others in the next round, the
        // least valuable of them goes (the key-window capture: E27 / E26, 45 dB-Hz OSNMA senders just
        // authenticated, released and never tracked again)
        const bool data_over = over >= 1000 && !geo(*c.def) && !second_sig(*c.def) && data_ch(c) && datas > data_slots();
        if (data_over && c.data_slot && c.def->in_pvt && !unhealthy(c.key)) {
            c.data_slot = false;
            trim_data_ = true;
            ctx.log.push_back(sig_name(c.key, *c.def) + ": its data slot closed (" + data_slots_why() + ") - kept as a ranging channel");
            continue;
        }
        if (gov_trim) {
            char b[96];
            snprintf(b, sizeof b, " released: the CPU can't keep up (%.0f ms per s", 1000 * cost_of(c));
            const std::string w = worth_note(c);
            hold(c, now_ms(), 0);
            auto hh = held_.find(tkey(c.sig, c.prn));
            if (hh != held_.end()) hh->second.gov = true;
            end_ch(c, sig_name(c.key, *c.def) + b + (w.empty() ? std::string(", not in the fix)") : ", " + w.substr(2)));
        } else if (shed_second && second_sig(*c.def)) {
            end_ch(c, sig_name(c.key, *c.def) + " released: the CPU can't keep up (second signals shed)");
        } else {
            // (the real cause: the cpu option only when it lowered max_ch)
            std::string why;
            if (geo(*c.def)) why = "more SBAS GEOs than their slots";
            else if (second_sig(*c.def)) why = "more second signals than their slots";
            else if (data_over) why = data_slots_why();
            else if (over >= 1000) why = "its data slot is no longer needed (no OSNMA data from it)";
            else if (max_ch < trim_max_) why = "fewer channels (cpu option)";
            else if (trim_data_) why = "a data slot's satellite kept for ranging - the least valuable goes";
            else why = "more channels than slots";
            // (held for the re-take as a slot rule's: tracked again when a slot is free for it - the
            // key-window capture's E27 / E26, released here, were never tracked again)
            if (c.st == ChState::TRACK) {
                hold(c, now_ms(), 0);
                auto hh = held_.find(tkey(c.sig, c.prn));
                if (hh != held_.end()) hh->second.rule = true;
            }
            end_ch(c, sig_name(c.key, *c.def) + " released: " + why);
        }
    }
}

std::string Receiver::data_slots_why() const {
    return osnma_need >= 1 ? "the OSNMA key chain is held: one data slot fewer" : "OSNMA needs no more data: no data slot";
}

bool Receiver::admitted(const Target& t) const {
    // (the Pi admitted G20-L1C at 90 ms per s at ~95 % load: the next window was 118 %, and the cut
    // took seven satellites; an unmeasured signal is admitted - its first channel measures it)
    // a second signal: under the highest window load of the last ADMIT_PEAK_S (the Pi's L1C pairs:
    // admitted by the smoothed load, shed 0-2 s later in the window of a search job - 8 tries in 20
    // minutes, none tracked for good, never announced as not tracked); a ranging satellite past
    // ADMIT_FIX_N in the fix: under what the TRACKING leaves (the searches give way to it - the Pi's
    // cold start held 8 / 10 / 10 in the fix in its first minutes at a 50-60 % steady load)
    if (admit_room >= 1e8 && admit_room_rng >= 1e8) return true;
    if (std::all_of(ch.begin(), ch.end(), [](const Channel& c) { return c.st == ChState::IDLE; })) return true;   // (nothing tracked: room_for)
    const SigDef& d = sig_def(t.sig);
    const bool sec = second_sig(d);
    const bool optional = sec || (d.in_pvt && static_cast<int>(fix_worth.size()) >= ADMIT_FIX_N);
    if (!optional) return true;
    if (sec && second_young(SEC_YOUNG_MS) > 0) return false;   // (one newcomer at a time: governed only)
    // (closed - not a calm moment, a newcomer released -: even an unmeasured one waits; QZSS L1C,
    // never tracked before, came back 1.3 s after its release while "none admitted for 60 s")
    if (sec && !(admit_room > 0)) return false;
    const size_t i = static_cast<size_t>(sig_index(t.sig));
    const double k = std::max(sig_cost[i], sig_cost0[i]);
    return !(k > 0) || k <= (sec ? admit_room : admit_room_rng);
}

bool Receiver::room_for(const Target& t) const {
    if (!admitted(t)) return false;
    // slot_for's rules, nothing dropped: an SBAS GEO beside the max_ch others (GEO_SLOTS of
    // them), a free slot under max_ch, else a channel make_room would give it - its C/N0
    // isn't known before the search: taken as its system's strongest tracked one (one found
    // later rarely beats it; "any C/N0" searched on for stronger ones beside a weak sky -
    // B1C's one-antenna weak scene found C07 28 s later); a GEO with no room: any GEO it
    // could replace (one without a message, or 6 dB weaker)
    // (a second signal: its SEC_SLOTS, or the turn of the one tracked longest)
    auto geo = [](const SigDef& d) { return d.sys == Sys::SBAS && !d.in_pvt; };
    int used = 0, geos = 0, secs = 0, datas = 0;
    bool idle = false;
    for (const auto& c : ch) {
        if (c.st == ChState::IDLE) idle = true;
        else if (!c.prob) (geo(*c.def) ? geos : second_sig(*c.def) ? secs : data_ch(c) ? datas : used)++;
    }
    used += std::max(0, geos - GEO_SLOTS) + std::max(0, secs - sec_slots()) + std::max(0, datas - data_slots());
    const bool is_geo = geo(sig_def(t.sig)), is_sec = second_sig(sig_def(t.sig));
    // (a second signal while the governor sheds them: not searched - it would be released at once;
    // the search decision is the keep decision)
    if (is_sec && shed_second) return false;
    // nothing tracked: any satellite found is tracked (the admission's CPU rules are for one more
    // channel beside others - with none, the searches are the whole load)
    if (!is_sec && used + geos + secs + datas == 0 && idle) return !is_geo || geos < GEO_SLOTS;
    // (an unhealthy satellite whose data is wanted: a data slot - its C/N0 unknown before the search)
    if (idle && sig_def(t.sig).in_pvt && (unhealthy(t.key) || osnma_need >= 2) && data_keep(t.key, 99) && datas < data_slots()) return true;
    if (idle && ((!is_geo && used < max_ch - (is_sec ? SEC_BORROW_FREE : 0)) || (is_geo && geos < GEO_SLOTS) || (is_sec && secs < sec_slots())))
        return is_geo || is_sec || !newcomer_waits(t);
    if (is_sec) return sec_turn(ch) >= 0;
    if (!is_geo) {
        double best = 0;
        for (const auto& c : ch)
            if (c.st == ChState::TRACK && c.def->in_pvt && c.sys() == sig_def(t.sig).sys) best = std::max(best, c.cn0);
        bool need_proof = false;
        return victim_of(t, best, true, &need_proof) >= 0 && (!need_proof || !probation_on() || prob_free());
    }
    // (a GEO: one it might replace - a silent one, or (proven, on probation first) any but the one
    // whose corrections the fix uses)
    bool need_proof = false;
    return geo_victim(99, &need_proof) >= 0 && (!need_proof || !probation_on() || prob_free());
}

bool Receiver::doppler_plausible(double found_hz, double clock_hz, double carrier_hz, Sys sys) {
    if (!std::isfinite(clock_hz)) return true;
    const double k = carrier_hz / L1_HZ;
    return std::fabs(found_hz + clock_hz * k) <= (sys == Sys::SBAS ? DOP_GEO_HZ : DOP_MEO_HZ) * k;
}

bool Receiver::doppler_selftest(std::string* why) {
    // the envelope: a static / slow receiver, oscillators up to +-3 ppm, the fix's estimate of it
    // +-50 Hz off, the search's frequency +-300 Hz off; true satellites: MEO / IGSO up to the
    // physical 4.95 kHz, GEOs 150 Hz; false finds anywhere in the +-10 kHz search
    std::mt19937 g(20261216);
    std::uniform_real_distribution<double> u(-1, 1);
    int refused_false = 0, falses = 0;
    char b[160];
    for (int i = 0; i < 200000; i++) {
        const bool geo = i % 4 == 0;
        const double carrier = i % 3 == 0 ? 1602e6 : i % 3 == 1 ? 1561.098e6 : L1_HZ;
        const double k = carrier / L1_HZ;
        const double clk = 3e-6 * L1_HZ * u(g);
        const double sat = (geo ? 150 : 4950) * k * u(g);
        const double found = sat - clk * k + 300 * u(g);
        const double est = clk + 50 * u(g);
        const Sys sys = geo ? Sys::SBAS : Sys::GPS;
        if (!doppler_plausible(found, est, carrier, sys)) {
            snprintf(b, sizeof b, "a true %s at %+.0f Hz (oscillator %+.0f Hz, found %+.0f) refused", geo ? "GEO" : "MEO", sat, clk, found);
            *why = b;
            return false;
        }
        const double fake = 10000 * u(g);   // (around the nominal carrier, as the blind searches)
        falses++;
        if (!doppler_plausible(fake, est, carrier, sys)) refused_false++;
    }
    // (MEO: ~45 % of a +-10 kHz range lies outside +-5.5 kHz around the oscillator, GEO ~94 %)
    const double frac = static_cast<double>(refused_false) / falses;
    snprintf(b, sizeof b, "no true satellite refused, %.0f %% of the false finds", 100 * frac);
    *why = b;
    return frac > 0.4 && doppler_plausible(1e5, NAN, L1_HZ, Sys::GPS);
}

bool Receiver::xcorr_suspect(const AcqResult& r, const Target& t) const {
    // (first: a Doppler no satellite has - not a cross-correlation, a false find all the same)
    if (!doppler_plausible(r.freq - (t.carrier_hz - rf_), clock_hz, t.carrier_hz, sig_def(t.sig).sys)) return true;
    // a strong signal's code correlates with another code of its family at
    // -21..-24 dB on lines a whole code-rate apart (1 kHz for 1 ms): a deep
    // search finds them (under ~30 dB-Hz); other codes: their predicted
    // cross-correlation at the found code phase and frequency
    const SigDef& d = sig_def(t.sig);
    for (const auto& o : ch) {
        if (o.st == ChState::IDLE || (o.sig == t.sig && o.prn == t.prn)) continue;
        if (line_pair(*o.def, d)) {
            if (o.cn0 < r.cn0 + 10) continue;
            if (on_line(r.freq - o.fc, 30)) return true;
        } else if (o.cn0 > r.cn0 + 10) {
            // (both code starts in absolute samples: xc_power takes the offset modulo o's period)
            const double lag = static_cast<double>(acq_t0_) + r.code_start - o.t_epoch;
            const double xc = xc_power(o.sig, o.prn, t.sig, t.prn, lag, o.fc - r.freq);
            if (r.cn0 < o.cn0 + 10 * std::log10(std::max(xc, 1e-12)) + XC_MARGIN_DB) return true;
        }
    }
    return false;
}

bool Receiver::xc_computed(Channel& a, const Channel** by) {
    *by = nullptr;
    if (a.xc_ms == UINT64_MAX || a.ms() >= a.xc_ms + 100) {
        a.xc_ms = a.ms();
        a.xc_pred = -99;
        a.xc_key = 0;
        for (const auto& b : ch) {
            if (&a == &b || b.st == ChState::IDLE || b.cn0 < a.cn0 + 10 || line_pair(*a.def, *b.def)) continue;
            const double xc = xc_power(b.sig, b.prn, a.sig, a.prn, a.t_epoch - b.t_epoch, b.fc - a.fc);
            const double p = b.cn0 + 10 * std::log10(std::max(xc, 1e-12));
            if (p > a.xc_pred) {
                a.xc_pred = p;
                a.xc_key = b.key;
            }
        }
    }
    if (a.cn0 >= a.xc_pred + XC_MARGIN_DB) return false;
    for (const auto& b : ch)
        if (b.st != ChState::IDLE && b.key == a.xc_key && &b != &a) *by = &b;
    return *by != nullptr;
}

void Receiver::housekeeping() {
    const double now = now_ms();
    // a satellite a decoder named (GLONASS: its slot, loops): its ephemeris, kept
    // under the channel's name till now, moves along (here, not in loops: the
    // code-shape rule of the GPS hot path)
    // (idempotent: the list is the decoder's to take). Only one kept under a
    // channel's name (Rk+n: the decoder had no slot yet) moves - one under a
    // satellite's own key stays its own (the channel began as a wrong guess of
    // who was on k: the antipode) - and only over an older one under the new key
    for (const auto& [ok, nk] : rekeys) {
        if (!glo_is_fcn(ok)) continue;
        auto it = ctx.eph.find(ok);
        if (it == ctx.eph.end()) continue;
        auto in = ctx.eph.find(nk);
        if (in == ctx.eph.end() || in->second.t_complete < it->second.t_complete) {
            Eph e = it->second;
            e.key = nk;
            ctx.eph[nk] = e;
        }
        ctx.eph.erase(ok);
    }
    for (auto& c : ch) {
        if (c.st == ChState::IDLE) continue;
        c.pli_lock = pli_limit(c);
        if (false_lock(c, now)) continue;
        if (c.low_ms > LOSS_MS) {
            char b[96];
            // (the estimator reads under its floor once the signal is gone - "E16 lost (C/N0 -3 dB-Hz)")
            if (c.cn0 < 10) snprintf(b, sizeof b, "%s lost (C/N0 under 10 dB-Hz)", sig_name(c.key, *c.def).c_str());
            else snprintf(b, sizeof b, "%s lost (C/N0 %.0f dB-Hz)", sig_name(c.key, *c.def).c_str(), c.cn0);
            retry_at_[tkey(c.sig, c.prn)] = now + 500;
            // a satellite that was tracked is searched for first, around its
            // Doppler, for 4 s (dozens of tries; while any such is waiting the
            // passes don't run - 30 s held back the satellites a new signal
            // brought at other Dopplers: the debug playback switching scenes)
            // (a proven one: an unproven find lost is a false alarm ending - the roof's false G06,
            // lost at 3.5 s, kept the first Galileo satellites out for 20 s as a "lost" GPS one -
            // newcomer_waits - and three of them within 2 s read as a gap of the whole signal)
            if (c.st == ChState::TRACK && c.proven) {
                // (a ranging one: the re-take's narrower, deeper search instead - reacq_'s +-1 kHz
                // of 10 ms took the roof's G16, lost in a gap train, at -3435 Hz - it was at -3800 -
                // and it was not searched again for 70 s)
                if (retake_on() && !alone_ && c.def->in_pvt && !second_sig(*c.def)) hold(c, now, 100);
                else reacq_.push_back({{c.sig, c.prn, c.key, c.carrier_hz}, c.fc, now + 4000});
                if (c.def->in_pvt) loss_ms_.push_back(now);
                loss_rec_[tkey(c.sig, c.prn)] = {c.t_epoch, c.chips / c.code_rate * FS, now};
                if (c.def->in_pvt && !alone_) lost_[tkey(c.sig, c.prn)] = {{c.sig, c.prn, c.key, c.carrier_hz}, now};
            }
            if (c.sys() == Sys::SBAS && c.nav && c.nav->frames > 0)
                geo_lost_[tkey(c.sig, c.prn)] = {{{c.sig, c.prn, c.key, c.carrier_hz}, c.fc, 0}, clock_hz, now, now + 5000};
            end_ch(c, b);
        }
    }
    for (auto it = lost_.begin(); it != lost_.end();) {
        if (now - it->second.t_ms > LOST_GUARD_MS || tracked(it->second.t.prn, it->second.t.sig)) it = lost_.erase(it);
        else ++it;
    }
    // a GEO lost lately (geo_lost_): a lost satellite's search for 100 ms (a search or a
    // few) around its carrier - moved by the oscillator's offset since - every 5 s
    for (auto it = geo_lost_.begin(); it != geo_lost_.end();) {
        GeoLost& g = it->second;
        if (now - g.t_ms > 600000 || tracked(g.r.t.prn, g.r.t.sig)) {
            it = geo_lost_.erase(it);
            continue;
        }
        if (now >= g.next_ms) {
            g.next_ms = now + 5000;
            bool queued = false;
            for (const auto& r : reacq_) queued = queued || (r.t.sig == g.r.t.sig && r.t.prn == g.r.t.prn);
            const double fc = g.r.fc - (std::isfinite(clock_hz) && std::isfinite(g.clock_hz) ? clock_hz - g.clock_hz : 0.0);
            if (!queued) reacq_.push_back({g.r.t, fc, now + 100});
        }
        ++it;
    }
    // three or more satellites lost within 2 s (a gap of the whole signal: a
    // blockage, a recording looping, the debug playback switching scenes):
    // the passes start over with the quick ones - the deep pass alone took
    // ~100 s over the PRNs, and a satellite whose Doppler moved waited for it
    while (!loss_ms_.empty() && now - loss_ms_.front() > 2000) loss_ms_.pop_front();
    mass_note(now);
    if (loss_ms_.size() >= 3) {
        loss_ms_.clear();
        if (mass_said_) {
            mass_ms_ = now;
            mass_d_.clear();
            mass_said_ = false;
        }
        // (a gap of the whole signal, inferred: none told just before - gap_within)
        if (!gap_within(LOSS_MS / 1000.0 + 2.5)) {
            gaps_.push_back({end_ - std::min<uint64_t>(end_, static_cast<uint64_t>(LOSS_MS / 1000.0 * FS)), 0, false});
            while (gaps_.size() > 1 && gaps_.front().at + static_cast<uint64_t>(60 * FS) < end_) gaps_.pop_front();
        }
        bool any = false;
        for (auto& L : lists_)
            if (L.pass >= 1) {
                L.pass = 0;
                L.pass0_next = 1;
                L.active = false;
                L.next_pass_ms = now;
                any = true;
            }
        if (any) acq_want_ = 0;
    }
    // the same satellite twice, and cross-correlation: a channel 18 dB under
    // another whose Doppler is a whole number of code rates (1 kHz) away, for
    // half a second (a jammer switching on dents C/N0 for a moment); codes not
    // of the C/A family: no stronger than another's predicted cross-correlation
    // into it (xc_computed)
    for (auto& a : ch) {
        if (a.st == ChState::IDLE) continue;
        bool xc = false;
        const Channel* by = nullptr;
        // (a channel re-converging after a coast is judged by nobody's cross-correlation, nor judges:
        // its C/N0 dented for the pull-in - the Pi dropped G12 / E26 / G05 / G19 "a cross-correlation
        // of E33" right after a gap train)
        if (a.since_coast_ms < COAST_GRACE_MS) {
            a.xc_ep0 = 0;
            continue;
        }
        for (auto& b : ch) {
            if (&a == &b || b.st == ChState::IDLE || b.cn0 == 0 || a.cn0 == 0 || b.since_coast_ms < COAST_GRACE_MS) continue;
            if (a.sig == b.sig && a.prn == b.prn && a.cn0 < b.cn0) {
                // (its satellite stays tracked by the other: no row ends - the debug log)
                end_ch(a, sig_name(a.key, *a.def) + " dropped: tracked twice (the stronger channel kept)", true);
                break;
            }
            if (!line_pair(*a.def, *b.def)) continue;
            // (a false lock happens at the acquisition - or a watchdog's move: only young channels)
            if (a.ms() < a.xc_from_ms + 3000 && on_line(a.fc - b.fc, 40) && a.cn0 < b.cn0 - 18) {
                xc = true;
                by = &b;
                break;
            }
        }
        if (!xc && a.st != ChState::IDLE && a.ms() < a.xc_from_ms + 3000 && a.cn0 != 0) xc = xc_computed(a, &by);
        if (xc) {
            if (a.xc_ep0 == 0) a.xc_ep0 = a.ep;
            if ((a.ep - a.xc_ep0) * static_cast<uint64_t>(a.pms) >= 500) {
                retry_at_[tkey(a.sig, a.prn)] = now + 20000;
                end_ch(a, sig_name(a.key, *a.def) + " dropped: a cross-correlation of " + sig_name(by->key, *by->def));
            }
        }
        if (!xc) a.xc_ep0 = 0;
    }
    // ... and at any age by its data (navdec.hpp): an orbit its system doesn't fly, or another
    // satellite's clock / orbit subframe bit for bit - the weaker of the two dropped (>= 18 dB:
    // a cross-correlation; closer, both kept - the spoofing checks judge them)
    for (auto& a : ch) {
        if (a.st == ChState::IDLE || !a.nav) continue;
        const int dk = a.nav->dup_key;
        a.nav->dup_key = 0;
        if (a.nav->foreign_orbit) {
            retry_at_[tkey(a.sig, a.prn)] = now + 20000;
            end_ch(a, sig_name(a.key, *a.def) + " dropped: its data names an orbit not of its system (another satellite's: a cross-correlation)");
            continue;
        }
        if (!dk) continue;
        for (auto& b : ch) {
            if (&a == &b || b.st == ChState::IDLE || b.key != dk) continue;
            Channel& w = a.cn0 < b.cn0 ? a : b;
            const Channel& s = &w == &a ? b : a;
            if (w.cn0 >= s.cn0 - 18) break;
            char t[200];
            snprintf(t, sizeof t, "%s dropped: a cross-correlation of %s (its data, %.0f dB weaker)", sig_name(w.key, *w.def).c_str(),
                     sig_name(s.key, *s.def).c_str(), s.cn0 - w.cn0);
            retry_at_[tkey(w.sig, w.prn)] = now + 20000;
            end_ch(w, t);
            break;
        }
    }
    // probation (Channel::proven): the evidence, once; a probation slot's channel then takes the slot
    // it would win (settle), or is released - not proven in PROB_MAX_MS it goes. One in a regular slot
    // nobody wanted stays: the loss tests decide (a false find held a free slot 8.6 / 17.9 s at 26-28
    // dB-Hz - any find takes such a slot: victim_of's stale)
    for (auto& c : ch) {
        if (c.st == ChState::IDLE) continue;
        if (!c.proven && proof(c)) c.proven = true;
        if (c.prob && c.proven && settle(c)) continue;
        if (!prob_expired(c)) continue;
        char b[96];
        snprintf(b, sizeof b, " released: %s (%.0f dB-Hz)%s", c.proven ? "no slot it may take" : "not proven", c.cn0, c.prob ? " on probation" : "");
        retry_at_[tkey(c.sig, c.prn)] = now + (c.proven ? 30000 : 20000);
        end_ch(c, sig_name(c.key, *c.def) + b);
    }
}

// the tuners by their noise power, strongest first (CH0 alone until the covariance is known)
std::vector<int> Receiver::trk_order() const {
    std::vector<int> o;
    const int m = rcov_.size() == static_cast<size_t>(m_ * m_) ? m_ : 1;
    for (int a = 0; a < m; a++) o.push_back(a);
    std::stable_sort(o.begin(), o.end(), [&](int x, int y) {
        return rcov_[static_cast<size_t>(x * m + x)].real() > rcov_[static_cast<size_t>(y * m + y)].real();
    });
    return o;
}

void Receiver::trk_move(int a, bool say) {
    if (a == trk_ant_) return;
    if (say)
        ctx.notes.push_back("Tracking moves from CH" + std::to_string(trk_ant_) + " to CH" + std::to_string(a) + " (CH" + std::to_string(trk_ant_) +
                            " doesn't receive the satellites): they are acquired again");
    trk_ant_ = a;
    trk_epoch_++;
    acq_buf_.clear();
}

bool Receiver::trk_deaf() const {
    // this tuner hears nothing: no channel (tracked or on probation), no near-miss waiting, and the
    // first list's deepest pass (the C/A family's: the most satellites, the longest integration)
    // ran on it with nothing found or near anywhere (each bumps trk_epoch_). One empty pass of any
    // depth was the rule (8fc2266c): a weak sky (28-33 dB-Hz, every antenna alike) lost the tuner at
    // 4.3 s - its collected samples and the deep passes with it - and the first fix came at 110 s
    // instead of 46 s. Every list's deep pass (GNSS_TRK_ALL=1) is > 180 s with 5 systems sharing
    // the budget (BeiDou's: not even its 4 ms pass by then); the C/A family's takes ~45 s. A deaf
    // tuner beside receiving ones moves at once by their power (cov_update): this is the rule for
    // tuners alike in power
    static const bool all = getenv("GNSS_TRK_ALL") && std::string(getenv("GNSS_TRK_ALL")) == "1";
    if (!near_.empty() || lists_.empty()) return false;
    for (const auto& c : ch)
        if (c.st != ChState::IDLE) return false;
    for (const auto& L : lists_) {
        if (L.deep_epoch != trk_epoch_) return false;
        if (!all) break;
    }
    return true;
}

int Receiver::second_young(double max_ms) const {
    int n = 0;
    for (const auto& c : ch) n += c.st != ChState::IDLE && second_sig(*c.def) && static_cast<double>(c.ms()) < max_ms;
    return n;
}

int Receiver::release_young_second(double max_ms) {
    int n = 0;
    for (auto& c : ch)
        if (c.st != ChState::IDLE && second_sig(*c.def) && static_cast<double>(c.ms()) < max_ms) {
            end_ch(c, sig_name(c.key, *c.def) + " released: the CPU can't keep up (just started - the second signals wait)");
            n++;
        }
    return n;
}

// a second signal's channel replicas (band-limited: L1C's pilot, data and noise tables - each two
// Bluestein FFTs of 10230 x 16 points, 55 ms on the x86) built ahead, governed, ONE per acquisition
// call, before its search: start_channel then finds them in the cache (pinned: replica.cpp) and the
// start is no 110 ms block in one window. false = one missing (built now with `build`: the searches'
// time, this call's)
bool Receiver::sec_warm(const Target& t, bool build) {
    const SigDef& d = sig_def(t.sig);
    if (!d.bandlimit) return true;
    const double f_off = t.carrier_hz - rf_;
    const double centre = std::fabs(f_off) >= 1000 ? -f_off : 0.0;
    struct W {
        Sig s;
        int prn;
        bool pilot;
        double c;
    };
    const W w[3] = {{t.sig, t.prn, d.pilot, centre}, {t.sig, t.prn, false, centre}, {d.noise_sig, d.noise_prn, false, 0.0}};
    for (int i = 0; i < 3; i++) {
        if (i == 1 && !(d.pilot && d.data)) continue;
        if (replica_cached(w[i].s, w[i].prn, w[i].pilot, w[i].c)) continue;
        if (build) get_replica(w[i].s, w[i].prn, w[i].pilot, w[i].c);
        return false;
    }
    return true;
}

void Receiver::acquisition() {
    const double now = now_ms();
    if (now < sec_pull_until_ms) return;   // (a new second signal's pull-in: the searches wait)
    // nothing found on the tracking tuner - a deep pass, nothing near (trk_deaf) - and no
    // array judged: the next tuner by power, round robin - at the passes' own pace, said once
    // (among the tuners within 3 dB of the strongest: one 3 dB+ under it has no antenna's amplifier - an
    // open tuner beside an antenna's, never worth a deep pass; cov_update moves to the strongest)
    std::vector<int> o;
    if (m_ >= 2 && (arr_.empty() || arr_prior_) && trk_deaf()) {
        o = trk_order();
        const int m = rcov_.size() == static_cast<size_t>(m_ * m_) ? m_ : 1;
        if (m == m_) {
            const double top = rcov_[static_cast<size_t>(o.front() * m + o.front())].real();
            o.erase(std::remove_if(o.begin(), o.end(), [&](int a) { return a != trk_ant_ && rcov_[static_cast<size_t>(a * m + a)].real() * 2 < top; }), o.end());
        }
    }
    if (o.size() >= 2) {
        const size_t i = static_cast<size_t>(std::find(o.begin(), o.end(), trk_ant_) - o.begin());
        if (!trk_said_) ctx.notes.push_back("No satellite found on CH" + std::to_string(trk_ant_) + ": tracking tries the other tuners in turn");
        trk_said_ = true;
        ctx.log.push_back("tracking: CH" + std::to_string(trk_ant_) + " heard nothing in every list's deep pass - on to CH" +
                          std::to_string(o[(i + 1) % o.size()]));
        trk_move(o[(i + 1) % o.size()], false);
    }
    // the AcqAid::FIX lists come and go with the receiver's own fix and their orbits
    if (!gated_.empty() && now >= gate_check_ms_) {
        gate_check_ms_ = now + 1000;
        std::vector<Sig> open;
        for (const Gated& g : gated_)
            if (std::find(open.begin(), open.end(), g.lead) == open.end() && gate_open(g.lead)) open.push_back(g.lead);
        if (open != gate_open_) {
            // (a search being collected: its credit - and a lost satellite's search - back)
            if (job_.kind != Job::NONE) {
                if (AcqList* L = list_of(job_.t.sig)) L->credit += job_.cost;
                if (job_.kind == Job::REACQ && !job_.held) reacq_.push_back({job_.t, job_.fc, job_.until});
            }
            job_ = Job{};
            acq_want_ = 0;
            second_on_ = false;
            build_targets();
        }
    }
    if (lists_.empty()) {   // nothing searchable in the VFO's band
        acq_credit_end_ = end_;
        acq_want_ = 0;
        return;
    }
    // the CPU budget, in FFTs per second of input: 6x (cold_x) for a list's first two
    // passes and while fewer than 4 satellites are tracked (a cold start: the
    // sooner a satellite is tracked, the sooner its subframe 1 comes). Several
    // lists share it by their acq_share, each saving up its own credit - the
    // lists with something to search now: one between its passes, or whose
    // satellites can't be searched now (L1C beside a C/A not tracked) gives its
    // share to the others - GPS's list aside: it keeps the whole (below)
    int ntrk = 0;
    for (const auto& c : ch) ntrk += c.st != ChState::IDLE && c.def->in_pvt;
    const bool solo = lists_.size() == 1;
    std::array<char, NUM_SIG> wants;
    wants.fill(1);
    double shares = 0;
    // (a list none of whose satellites its last two passes found - a system not in the sky
    // here, an antenna that can't see it: a quarter of its share - B1C's blind search took a
    // third of the budget for good beside GPS with no BeiDou in the sky)
    // (one of its satellites tracked, or found by the audit: the system is in the sky)
    auto list_has = [&](const AcqList& L) {
        bool any = false;
        for (const auto& c : ch) any = any || (c.st != ChState::IDLE && c.def->acq_with == L.lead);
        for (const auto& [k, e] : audit_mem_) any = any || sig_def(e.t.sig).acq_with == L.lead;
        return any;
    };
    auto share_of = [&](const AcqList& L) { return L.empty >= 2 && !list_has(L) ? L.share * EMPTY_SHARE : L.share; };
    if (!solo) {
        // (the list of the satellite whose second-signal check is due - acquisition_multi's pick)
        const Channel* sc = second_pick(now);
        for (size_t j = 0; j < lists_.size(); j++) {
            const AcqList& L = lists_[j];
            bool w = (L.active && L.i < L.left.size()) || (sc && sc->def->acq_with == L.lead);
            for (const auto& r : reacq_) w = w || sig_def(r.t.sig).acq_with == L.lead;
            for (const auto& [k, e] : audit_mem_) w = w || (now >= e.next_ms && sig_def(e.t.sig).acq_with == L.lead);
            wants[j] = w;
            if (w) shares += share_of(L);
        }
    }
    const double dt = static_cast<double>(end_ - acq_credit_end_) / FS;
    acq_credit_end_ = end_;
    // GPS's own list keeps the GPS receiver's whole budget beside the others (they get their
    // shares of it on top): at its share, B1C / QZSS / L1C searched where none are in view cost
    // GPS its cold start - 10 one-antenna skies at 47 N: 40 instead of GPS alone's 53 satellites
    // found in 3 s, 39 instead of 50 ephemerides by 30 s, 6 fixes at 22 s instead of 8; now 52 /
    // 52 / 9, and 26 weak skies 26 fixed (22). (B1C's earlier try of a cold-start budget of its
    // own for GPS, 81 % fixed, failed on the C/A false locks from more coarse finds - refined
    // away now, pull_refine.) CPU +1-2 %
    for (size_t j = 0; j < lists_.size(); j++) {
        AcqList& L = lists_[j];
        if (!wants[j] || (!solo && !(shares > 0))) continue;
        // (a list whose passes are the audit's - no slot for its satellites -: the cold start's 6x for
        // its first such pass only; every quick sweep at 6x would hold the budget 6x for good)
        double budget = (ntrk < 4 || (L.pass < 2 && L.audit_passes == 0)) ? cold_x * acq_budget : acq_budget;
        if (!solo && (L.lead != Sig::GPS_CA || acq_fair)) budget *= share_of(L) / shares;
        L.credit += dt * budget;
        L.credit = std::min(L.credit, std::max(2 * budget, std::max(12000.0, 1.1 * L.max_cost)));   // (its largest search fits)
    }
    // each list's passes over its satellites not tracked (SBAS from the second
    // pass); between the deep ones a quick sweep at least every 30 s (a
    // satellite rising: found in a second, not after the next ~100 s deep pass)
    for (auto& L : lists_) {
        if (!L.active && now >= L.next_pass_ms) {
            if (L.pass >= 2 && now - L.shallow_ms >= 30000) {
                L.pass = 0;
                L.pass0_next = 2;
            }
            if (L.pass == 0) L.shallow_ms = now;
            L.left.clear();
            for (const Target& t : L.targets)
                if (L.pass >= sig_def(t.sig).acq_from_pass && !tracked(t.prn, t.sig) && retry_ok(t, now)) L.left.push_back(t);
            L.i = 0;
            L.active = true;
            L.pass_epoch = trk_epoch_;
            L.searched = L.no_room = L.audited = 0;
        }
        if (L.active && L.i >= L.left.size() && L.searched == 0 && L.no_room > 0) {
            // a pass with no search: no slot for any of its satellites (the others' on their way
            // to an ephemeris - victim_of) - not counted; the same pass again in a second. It
            // moved on to the deep passes at a quarter of its share (EMPTY_SHARE): the every-
            // system sky with Galileo off found no BeiDou satellite in 60 s - 31-36 s before
            L.active = false;
            L.next_pass_ms = now + 1000;
            continue;
        }
        if (L.active && L.i >= L.left.size()) {
            L.active = false;
            acq_stats.passes++;
            if (L.pass >= 2 && L.pass_epoch == trk_epoch_) L.deep_epoch = trk_epoch_;
            L.empty = list_has(L) ? 0 : L.empty + 1;
            L.audit_passes = L.audited > 0 ? L.audit_passes + 1 : 0;
            L.next_pass_ms = now + (L.pass == 0 ? 200 : L.pass == 1 ? 1000 : 3000);
            L.pass = L.pass == 0 ? L.pass0_next : std::min(L.pass + 1, 2);
        }
    }
    // GPS + SBAS alone: the GPS receiver's scheduler below, as it was; anything
    // else: one job at a time, the lists in turn
    if (!solo || lists_[0].lead != Sig::GPS_CA) {
        acquisition_multi(now);
        return;
    }
    // the band the satellites can be in: +-10 kHz, or +-5 kHz (a static
    // receiver's Doppler) around the receiver oscillator's offset once a fix
    // or a satellite's ephemeris gave it
    const bool clk = std::isfinite(clock_hz);
    const double span = clk ? 5000 : 10000;
    // first the satellites lost a moment ago: 10 ms, +-1 kHz around their Doppler
    reacq_.erase(std::remove_if(reacq_.begin(), reacq_.end(), [&](const Reacq& r) { return r.until < now || tracked(r.t.prn, r.t.sig); }),
                 reacq_.end());
    if (!reacq_.empty()) {
        const Reacq r = reacq_.front();
        AcqList* LR = list_of(r.t.sig);
        if (!LR) {
            reacq_.erase(reacq_.begin());
            return;
        }
        const SigDef& d = sig_def(r.t.sig);
        const int ns = period_samples(d);
        const int KR = std::max(1, 10 / d.period_ms);
        const size_t want = static_cast<size_t>(KR) * static_cast<size_t>(ns);
        const double age_r = static_cast<double>(end_ - acq_t0_) / FS;
        if (acq_want_ != want || (acq_buf_.size() >= acq_want_ && age_r > ACQ_MAX_AGE_S)) {
            acq_want_ = want;
            acq_buf_.clear();
            acq_buf_.reserve(want);
            return;
        }
        if (acq_buf_.size() < acq_want_) return;
        const double cost = Acquirer::cost(KR, 1000, 1, ns, Acquirer::components(r.t.sig));
        if (LR->credit < cost) return;
        LR->credit -= cost;
        acq_units += cost;
        reacq_.erase(reacq_.begin());
        AcqResult a;
        acq_.search(r.t.sig, r.t.prn, acq_buf_.data(), KR, r.fc, 1000, &a);
        acq_stats.searched++;
        if (a.found && a.second_ratio > 1.15 && !xcorr_suspect(a, r.t)) {
            acq_stats.found++;
            start_channel(a, r.t);
        } else {
            reacq_.push_back(r);   // again, until it expires
        }
        return;
    }
    // between the first list's passes: a second-signal search of a tracked
    // ranging satellite (spoofing check)
    const AcqList& L0 = lists_[0];
    if (!L0.active && !second_on_ && now >= second_next_ms_ && L0.pass >= 2) {
        std::vector<const Channel*> cand;
        for (const auto& c : ch)
            if (c.st == ChState::TRACK && c.def->in_pvt && c.cn0 > 30) cand.push_back(&c);
        if (!cand.empty()) {
            const Channel* c = cand[second_rr_++ % cand.size()];
            second_on_ = true;
            second_prn_ = c->prn;
            second_sig_ = c->sig;
            second_next_ms_ = now + SECOND_EVERY_MS * prot_slow;
        }
    }
    // the next satellite of a pass and its search (SBAS - geostationary,
    // seldom weak - keeps the 1 ms one); its block is only collected once the
    // credit for its search is there (it is searched right after). Several
    // lists: in turn, one whose credit isn't there yet waits without holding
    // the others back; one list: as the GPS receiver this was (it waits, and
    // the second-signal search only runs between its passes)
    AcqList* L = nullptr;
    size_t Lj = 0;
    Target tg;
    int Kp = 20, Kcp = 1, ns = NS, comps = 1;
    for (size_t q = 0; q < lists_.size() && !L; q++) {
        const size_t j = (turn_ + q) % lists_.size();
        AcqList& A = lists_[j];
        if (!A.active) continue;
        while (A.i < A.left.size() && tracked(A.left[A.i].prn, A.left[A.i].sig)) A.i++;
        if (A.i >= A.left.size()) {
            if (solo) return;
            continue;
        }
        const Target& t = A.left[A.i];
        const SigDef& d = sig_def(t.sig);
        int k, kc;
        pass_params(A.pass, d, &k, &kc);
        const int n = period_samples(d), nc = Acquirer::components(t.sig);
        if (A.credit < Acquirer::cost(k, span, kc, n, nc)) {
            if (solo) {
                acq_want_ = 0;
                return;
            }
            continue;
        }
        L = &A;
        Lj = j;
        tg = t;
        Kp = k;
        Kcp = kc;
        ns = n;
        comps = nc;
    }
    if (!L && !second_on_) {
        acq_want_ = 0;
        return;
    }
    if (!L) {
        ns = period_samples(sig_def(second_sig_));
        comps = Acquirer::components(second_sig_);
    }
    // collect a block of Kw code periods (searched for at most ACQ_MAX_AGE_S)
    const int Kw = L ? Kp * Kcp : std::max(1, 20 / sig_def(second_sig_).period_ms);
    const size_t want = static_cast<size_t>(Kw) * static_cast<size_t>(ns);
    const double age_s = static_cast<double>(end_ - acq_t0_) / FS;
    if (acq_want_ != want || (acq_buf_.size() >= acq_want_ && age_s > ACQ_MAX_AGE_S)) {
        acq_want_ = want;
        acq_buf_.clear();
        acq_buf_.reserve(want);
        return;
    }
    if (acq_buf_.size() < acq_want_) return;
    if (L) {
        const double cost = Acquirer::cost(Kp, span, Kcp, ns, comps);
        if (L->credit < cost) return;
        L->i++;
        L->credit -= cost;
        acq_units += cost;
        turn_ = (Lj + 1) % lists_.size();
        AcqResult r;
        acq_.search(tg.sig, tg.prn, acq_buf_.data(), Kp, centre_of(tg), span, &r, -1, 3.5, Kcp);
        acq_stats.searched++;
        if (r.found && r.second_ratio > 1.15 && !xcorr_suspect(r, tg)) {
            acq_stats.found++;
            start_channel(r, tg);
        } else if (L->pass >= 2) {
            retry_at_[tkey(tg.sig, tg.prn)] = now + sig_def(tg.sig).retry_ms;
        }
        return;
    }
    // the second-signal search: the tracked signal's code phase masked out
    const Channel* c = nullptr;
    for (const auto& q : ch)
        if (q.st == ChState::TRACK && q.sig == second_sig_ && q.prn == second_prn_) c = &q;
    AcqList* L2 = list_of(second_sig_);
    if (!c || !L2) {
        second_on_ = false;
        return;
    }
    const double span2 = 1500;
    const double cost = Acquirer::cost(Kw, span2, 1, ns, comps);
    if (L2->credit < cost) return;
    L2->credit -= cost;
    acq_units += cost;
    const double Ls = c->chips / c->code_rate * FS;
    const double x = c->t_epoch - static_cast<double>(acq_t0_);
    const double code0 = x - std::floor(x / Ls) * Ls;
    AcqResult r;
    acq_.search(c->sig, c->prn, acq_buf_.data(), Kw, c->fc, span2, &r, code0, 4.0);
    Second s;
    s.key = c->key;
    s.sig = c->sig;
    s.t = time_of(static_cast<double>(end_));
    s.cn0 = r.cn0;
    s.cn0_main = c->cn0;
    double dc = r.code_start - code0;
    dc -= ns * std::round(dc / ns);
    s.dcode_chips = dc * c->chips / ns;
    s.dfreq = r.freq - c->fc;
    s.found = second_real(*c, r, code0);
    seconds.push_back(s);
    second_on_ = false;
}

bool Receiver::second_real(const Channel& c, const AcqResult& r, double code0) const {
    if (!r.found) return false;
    // a peak, as a pass's hit - not a narrowband line in the block (a CW in the band,
    // switched on and not notched yet, or notched and leaking): a line lifts a whole
    // Doppler row, every code phase alike, so its best is barely above its best
    // elsewhere (second_ratio 1.00-1.06 under a +25 dB CW; a copy of the code 1.6-17)
    // and its row's mean stands over the grid's (row_ratio > ROW_LINE; a signal
    // raises one peak, ~1 + metric / ns - B1I: C04's check 20-40 ms after a +25 dB CW
    // came on read 7x the mean). One test, the line's two signatures: either = a line
    if (r.second_ratio <= SECOND_PEAK_RATIO || r.row_ratio > ROW_LINE) return false;
    // and beside the tracked signal in the same block: without it there (a loop seam of a
    // recording, the signal blocked) the search found what replaced it, not a second one
    // (the mask's own noise reads 25-29 dB-Hz; second_pick searches only those over 30).
    // A BOC code's narrow peak loses more on the search's sample grid: the tracked one read
    // 1.0-7.5 dB under its loop's C/N0 in B1C's spoofer scenes (C/A, B1I, GLONASS: -2.7..+2.9)
    const double main_db = SECOND_MAIN_DB + (c.def->mod == Mod::BOC11 ? SECOND_MAIN_BOC_DB : 0);
    if (r.masked_cn0 < std::max(c.cn0 - main_db, SECOND_MAIN_MIN)) return false;
    // within 18 dB of the tracked one (its own correlation sidelobes are -24 dB);
    // other codes: above their own sidelobe at that offset and frequency - over the
    // search's 1 ms periods, which a signal's data / secondary-code sign flip cuts
    // into partial correlations (win: the search's period starts at b's sample
    // ns - code_start; B1I next to 52-55 dB-Hz GEOs: a "second signal" of a 33
    // dB-Hz satellite the full period's prediction let through)
    const SigDef& cd0 = *c.def;
    const double win = wrap_mod(static_cast<double>(period_samples(cd0)) - r.code_start, period_samples(cd0));
    if (c.def->xc_lines) {
        if (r.cn0 < c.cn0 - 18) return false;
    } else {
        const double xc = xc_power(c.sig, c.prn, c.sig, c.prn, r.code_start - code0, c.fc - r.freq, win);
        if (r.cn0 < c.cn0 + 10 * std::log10(std::max(xc, 1e-12)) + XC_MARGIN_DB) return false;
    }
    // and not a cross-correlation of the far stronger signals - other codes: their
    // predicted powers summed (two GEOs at one Doppler both leak into a code: 24 + 23
    // dB-Hz, each under the 33 dB-Hz peak by itself), at the search's frequency within
    // half a bin (a peak in its edge bin: the cross-correlation may lie past it)
    bool found = true;
    double xp = 0;
    const double hb = FS / (2.0 * period_samples(cd0));
    for (const auto& o : ch) {
        if (o.st == ChState::IDLE || (o.sig == c.sig && o.prn == c.prn)) continue;
        if (line_pair(*o.def, *c.def)) {
            if (on_line(r.freq - o.fc, 60) && o.cn0 > r.cn0 + 15) found = false;
            // the SBAS GEOs share one Doppler (the oscillator's): a GPS satellite's search
            // across it gets all their leakage at once - a peak just over the threshold
            // there (~33 dB-Hz) is that, not a second signal (Tokyo, three GEOs at 42 dB-Hz)
            if (o.sys() == Sys::SBAS && on_line(r.freq - o.fc, 60) && o.cn0 > r.cn0 + 6) found = false;
        } else if (o.cn0 > r.cn0 + 10) {
            const double lag = static_cast<double>(acq_t0_) + r.code_start - o.t_epoch;
            double xc = 0;
            for (double e : {-0.5, 0.0, 0.5}) xc = std::max(xc, xc_power(o.sig, o.prn, c.sig, c.prn, lag, o.fc - r.freq + e * hb, win));
            xp += std::pow(10.0, (o.cn0 + 10 * std::log10(std::max(xc, 1e-12))) / 10);
        }
    }
    if (xp > 0 && r.cn0 < 10 * std::log10(xp) + XC_MARGIN_DB) found = false;
    return found;
}

// several lists, or one other than GPS + SBAS: one job at a time - a lost
// satellite around its Doppler, a second-signal check, a pass's next satellite -
// its credit taken from its own list when it is chosen (a list short of credit
// waits without holding the others back), its block collected, then searched
void Receiver::acquisition_multi(double now) {
    if (job_.kind != Job::NONE) {
        const size_t want = static_cast<size_t>(job_.K * job_.Kc + job_.extra) * static_cast<size_t>(period_samples(sig_def(job_.t.sig)));
        const double age_s = static_cast<double>(end_ - acq_t0_) / FS;
        if (acq_want_ != want || (acq_buf_.size() >= acq_want_ && age_s > ACQ_MAX_AGE_S)) {   // (re)collect
            acq_want_ = want;
            acq_buf_.clear();
            acq_buf_.reserve(want);
            return;
        }
        if (acq_buf_.size() < acq_want_) return;
        run_job();
        job_ = Job{};
        acq_want_ = 0;
        return;
    }
    const bool clk = std::isfinite(clock_hz);
    const double span0 = clk ? 5000 : 10000;
    auto take = [&](AcqList& L, double cost) {
        if (L.credit < cost) return false;
        L.credit -= cost;
        acq_units += cost;
        return true;
    };
    // 0. the re-take (held_): due, a free slot for it - the fix's first (by its worth), then the strongest
    if (retake_on() && !held_.empty()) {
        for (auto it = held_.begin(); it != held_.end();) {
            Held& h = it->second;
            if (h.gov && gov_trim) h.t_ms = now, h.next_ms = std::max(h.next_ms, now);
            it = (now - h.t_ms > HELD_MS || tracked(h.t.prn, h.t.sig) || ranging_tracked(h.t.key)) ? held_.erase(it) : std::next(it);
        }
        // (the order: the fix's first by their worth, then the strongest; one a slot rule dropped
        // after the lost / released ones - the rule judged it, a gap didn't - and it takes a free
        // slot only beside one for each lost / released one in its first HELD_FRESH tries: the
        // roof's G16, lost in a gap train, saw G02 - dropped 16 s before - take the slot it left.
        // Not one place per rank: C06, fading after a loss, kept E02 - lost in the same second,
        // there - from its one search for 15 s)
        std::vector<Held*> rank;
        int fresh = 0;
        for (auto& [k, h] : held_)
            if (list_of(h.t.sig)) {
                rank.push_back(&h);
                fresh += !h.rule && h.tries < HELD_FRESH && now < h.next_ms;
            }
        std::sort(rank.begin(), rank.end(), [](const Held* a, const Held* b) {
            return a->rule != b->rule ? b->rule : a->worth != b->worth ? a->worth > b->worth : a->cn0 > b->cn0;
        });
        Held* best = nullptr;
        for (Held* h : rank) {
            if (now < h->next_ms || !admitted(h->t)) continue;
            const int nf = free_slots(h->t);
            if (nf > (h->rule ? fresh : 0)) {
                best = h;
                break;
            }
        }
        if (best) {
            Held& h = *best;
            AcqList* LH = list_of(h.t.sig);
            const SigDef& d = sig_def(h.t.sig);
            double centre = 0, span = 0;
            bool below = false;
            if (aid_of(h.t, &centre, &span, &below) != 1 || below) {
                centre = h.fc - (std::isfinite(clock_hz) && std::isfinite(h.clock_hz) ? (clock_hz - h.clock_hz) * (h.t.carrier_hz / L1_HZ) : 0.0);
                span = std::min(HELD_SPAN_MAX_HZ, HELD_SPAN_HZ + HELD_DRIFT_HZ_S * (now - h.t_ms) / 1000);
            }
            int K, Kc;
            pass_params(h.cn0 < 36 ? 1 : 0, d, &K, &Kc);
            const double cost = Acquirer::cost(K, span, Kc, period_samples(d), Acquirer::components(h.t.sig));
            if (take(*LH, cost)) {
                h.tries++;
                h.next_ms = now + (now - h.t_ms < HELD_FAST_FOR_MS ? HELD_FAST_MS : HELD_SLOW_MS);
                job_ = Job{};
                job_.kind = Job::REACQ;
                job_.held = true;
                job_.t = h.t;
                job_.lead = LH->lead;
                job_.K = K;
                job_.Kc = Kc;
                job_.pass = 1;
                job_.centre = centre;
                job_.span = span;
                job_.cost = cost;
                job_.fc = h.fc;
                job_.until = h.t_ms + HELD_MS;
                return;
            }
            // (its list's credit kept for it - the passes waiting, as for reacq_: the Galileo pass
            // spent it first and E02, lost on the 200 s capture, was searched once in 15 s)
            return;
        }
    }
    // 1. a satellite lost a moment ago: 10 ms, +-1 kHz around its Doppler (its list's credit) -
    // while a slot is there for it (one that gave its slot waits: make_room)
    reacq_.erase(std::remove_if(reacq_.begin(), reacq_.end(), [&](const Reacq& r) { return r.until < now || tracked(r.t.prn, r.t.sig); }),
                 reacq_.end());
    for (size_t i = 0; i < reacq_.size(); i++) {
        const Reacq r = reacq_[i];
        AcqList* LR = list_of(r.t.sig);
        if (!LR || !room_for(r.t)) continue;
        const SigDef& d = sig_def(r.t.sig);
        const int K = std::max(1, 10 / d.period_ms);
        const double cost = Acquirer::cost(K, 1000, 1, period_samples(d), Acquirer::components(r.t.sig));
        if (!take(*LR, cost)) continue;
        reacq_.erase(reacq_.begin() + static_cast<long>(i));
        job_ = Job{};
        job_.kind = Job::REACQ;
        job_.t = r.t;
        job_.lead = LR->lead;
        job_.K = K;
        job_.centre = r.fc;
        job_.span = 1000;
        job_.cost = cost;
        job_.fc = r.fc;
        job_.until = r.until;
        return;
    }
    // 1b. a pass's near-miss, the same search again (run_job; NEAR_MS, its list's credit)
    near_.erase(std::remove_if(near_.begin(), near_.end(), [&](const Job& j) { return j.until < now || tracked(j.t.prn, j.t.sig); }),
                near_.end());
    for (size_t i = 0; i < near_.size(); i++) {
        AcqList* LN = list_of(near_[i].t.sig);
        if (!LN || !room_for(near_[i].t) || !take(*LN, near_[i].cost)) continue;
        job_ = near_[i];
        near_.erase(near_.begin() + static_cast<long>(i));
        return;
    }
    // 2. a second-signal search of a tracked ranging satellite (spoofing check), every
    // 2.5 s - one short of its list's credit waits for it (the list counts as wanting
    // the budget meanwhile: acquisition())
    // (a cold start - no fix yet - with the searches cut (acq_fair: the governor): the second
    // signals and the audit at a share, COLD_PROT_SLOW x their interval - a gate on "a fix exists"
    // put the QZSS spoofer's second J03 from 18 s to 45 s with no governor at all, and a spoofed
    // receiver may never get a true first fix; never off)
    const double cold_slow = fix_worth.empty() && acq_fair ? COLD_PROT_SLOW : 1.0;
    // (not in a cold start's first COLD_PROT_DELAY_MS: the first passes find the strong
    // satellites first - their cross-correlations then refused - as before; second searches among
    // them put the roof's 45 s capture's passes off: G01 / G05 / G06 "acquired" at G14's Doppler,
    // S133 / S135 / S137 at S139's, the fix 8 / HDOP 1.6 instead of 10 / 1.1. Waiting for a first
    // fix instead put the QZSS spoofer's second J03 from 18 s to 45 s)
    if (cold_t0_ < 0) cold_t0_ = now;
    const bool first_pass = fix_worth.empty() && now - cold_t0_ < COLD_PROT_DELAY_MS;
    if (now >= second_next_ms_ && !first_pass) {
        const Channel* c = second_pick(now);
        AcqList* L2 = c ? list_of(c->sig) : nullptr;
        if (!c || !L2) {
            second_rr_ += c != nullptr;
            second_next_ms_ = now + SECOND_EVERY_MS * prot_slow * cold_slow;
        } else {
            // an FDMA channel (GLONASS: every satellite the same code, k shared by antipodal
            // satellites that are never in view together - a second signal on k at any Doppler
            // is a spoofer's): every other round its whole Doppler range, as the passes search
            // it, in 10 ms (about the narrow search's cost)
            size_t n = 0;
            for (const auto& q : ch) n += q.st == ChState::TRACK && q.def->in_pvt && q.cn0 > 30;
            const bool wide = c->def->fdma_step_hz != 0 && n && (second_rr_ / n) % 2 == 1;
            const Target tc{c->sig, c->prn, c->key, c->carrier_hz};
            const int K = std::max(1, (wide ? 10 : 20) / c->pms);
            const double span = wide ? span0 : 1500;
            const double cost = Acquirer::cost(K, span, 1, period_samples(*c->def), Acquirer::components(c->sig));
            if (take(*L2, cost)) {
                second_rr_++;
                second_next_ms_ = now + SECOND_EVERY_MS * prot_slow * cold_slow;
                job_ = Job{};
                job_.kind = Job::SECOND;
                job_.t = tc;
                job_.lead = L2->lead;
                job_.K = K;
                job_.cost = cost;
                job_.wide = wide;
                if (wide) {
                    job_.centre = centre_of(tc);
                    job_.span = span;
                }
                return;
            }
        }
    }
    // 2b. the audit's satellites (audit_mem_): each found again every AUDIT_EVERY_MS around its
    // last carrier - its signature kept fresh (its list's credit); one with a slot by then is tracked
    if (!first_pass) {
        AuditMem* due = nullptr;
        for (auto it = audit_mem_.begin(); it != audit_mem_.end();) {
            AuditMem& e = it->second;
            if (tracked(e.t.prn, e.t.sig) || ranging_tracked(e.t.key) || now - e.t_ms > AUDIT_KEEP_MS || !list_of(e.t.sig)) {
                it = audit_mem_.erase(it);
                continue;
            }
            if (now >= e.next_ms && (!due || e.next_ms < due->next_ms)) due = &e;
            ++it;
        }
        if (due) {
            AcqList* LA = list_of(due->t.sig);
            const SigDef& d = sig_def(due->t.sig);
            int K, Kc;
            pass_params(1, d, &K, &Kc);
            K = std::max(1, static_cast<int>(std::ceil(AUDIT_INT_MS / (Kc * d.period_ms))));
            const double cost = Acquirer::cost(K, AUDIT_SPAN_HZ, Kc, period_samples(d), Acquirer::components(due->t.sig));
            if (take(*LA, cost)) {
                job_ = Job{};
                job_.kind = Job::AUDIT;
                job_.t = due->t;
                job_.lead = LA->lead;
                job_.K = K;
                job_.Kc = Kc;
                job_.centre = due->fc;
                job_.span = AUDIT_SPAN_HZ;
                job_.cost = cost;
                due->next_ms = now + AUDIT_EVERY_MS * prot_slow * cold_slow;
                return;
            }
        }
    }
    // 3. the lists' passes, in turn: each one's next satellite that can be searched now
    for (size_t q = 0; q < lists_.size(); q++) {
        const size_t j = (turn_ + q) % lists_.size();
        AcqList& A = lists_[j];
        if (!A.active) continue;
        while (A.i < A.left.size()) {
            const Target& t = A.left[A.i];
            const SigDef& d = sig_def(t.sig);
            // tracked; or the satellite tracked on another ranging signal already
            // (QZSS L1C/A or L1C/B - never both); or one the audit finds again (2b)
            if (tracked(t.prn, t.sig) || (d.in_pvt && ranging_tracked(t.key)) || audit_mem_.count(tkey(t.sig, t.prn))) {
                A.i++;
                continue;
            }
            // a regional satellite whose whole orbit stays under the horizon here (the station's
            // location / the fix): not searched - real ION 2017 (52 N 4.5 E) gave a slot to "QZSS
            // J07" (the GEO at 127 E), a cross-correlation, for the strongest GPS satellite's
            if (aid.pos_ok && out_of_region(d.sys, sat_num(t.key), aid.pos)) {
                retry_at_[tkey(t.sig, t.prn)] = now + BELOW_RETRY_MS;
                A.i++;
                continue;
            }
            // no slot it could get (all used, none make_room gives it): not searched - B1C
            // beside 8 GPS found the same 5 satellites 9 times in 300 s, each dropped unseen -
            // but with an array the audit's: at the pass-0 integration, for its spatial signature
            const bool no_room = !room_for(t);
            if (no_room) {
                A.no_room++;
                if (!audit_ok(t) || now < audit_gate_ms_) {
                    A.i++;
                    continue;
                }
            }
            double centre = 0, span = 0;
            bool below = false;
            const int aided = aid_of(t, &centre, &span, &below);
            int* blind_n = nullptr;   // its blind turn, counted once the search is taken
            if (below) {
                // under the horizon of the receiver's own fix: not searched - but every
                // BELOW_BLIND-th time blind (a wrong fix mustn't hide a system for good);
                // of the station's location only (it may be wrong): blind
                // (AcqAid::FIX: never searched under the horizon)
                int& nb = below_n_[tkey(t.sig, t.prn)];
                const bool skip = d.acq_aid == AcqAid::FIX || (aid.pos_fix && nb % BELOW_BLIND != BELOW_BLIND - 1);
                if (skip) {
                    nb++;
                    retry_at_[tkey(t.sig, t.prn)] = now + BELOW_RETRY_MS;
                    A.i++;
                    continue;
                }
                blind_n = &nb;   // (a list short of credit comes back to it: still its blind turn)
            }
            // (AcqAid::FIX: only aided, by the receiver's own fix - its list's next pass looks again)
            if ((d.acq_aid == AcqAid::ONLY && aided != 2) || (d.acq_aid == AcqAid::FIX && (!aided || !aid.pos_fix))) {
                A.i++;
                continue;
            }
            // (governed: a second signal about to be searched - past every skip - its replicas first, at
            // most one every SEC_WARM_MS, the searches waiting meanwhile; a blind receiver's L1C list -
            // aided only, never searched - warmed every PRN's at first: 3-6 s of CPU in one window)
            if (!no_room && second_sig(d) && admit_room < 1e8 && d.bandlimit) {
                if (!sec_warm(t, false)) {
                    if (now >= sec_warm_next_ms_) {
                        sec_warm(t, true);
                        sec_warm_next_ms_ = now + SEC_WARM_MS;
                    }
                    return;
                }
            }
            // aided: narrow, so the deepest pass's integration costs little (a 10 ms code:
            // twice its blocks - B1C's 8 x 10 ms found nothing under 31 dB-Hz, 16-24 found 28-30)
            int K, Kc;
            pass_params(aided ? 2 : no_room ? 0 : A.pass, d, &K, &Kc);
            if (aided && d.period_ms >= 10) K *= 2;
            if (second_sig(d) && admit_room < 1e8) K = std::min(K, std::max(1, SEC_ACQ_K_GOV * 10 / d.period_ms / Kc));
            // (the audit's blind search: half pass 0's blocks - a spoofer outshines the satellites it
            // replaces, and the sweep over a system's PRNs is twice as fast: Galileo's at cpu 0)
            if (no_room && !aided) K = std::max(1, K / 2);
            if (!aided) {
                centre = centre_of(t);
                span = span0;
            }
            // by its orbit, with the receiver's own fix, a secondary code whose chips
            // span the data bits (B1I D1's NH): its time known to ~us, the blocks are
            // aligned to its code epochs and bit halves and the code wiped - 8 x 10 ms
            // coherent instead of 80 x 1 ms (blind D1 searches found ~35 dB-Hz)
            bool sec = false;
            if (aided == 1 && !d.pilot && aid.pos_fix) {
                const size_t nsec = secondary_code(t.sig, t.prn, false).size();
                double tsv;
                if (nsec >= 2 * static_cast<size_t>(KC_MAX) && nsec % KC_MAX == 0 && sv_time_at(t, static_cast<double>(end_), &tsv)) {
                    sec = true;
                    K = 8;
                    Kc = KC_MAX;
                }
            }
            const double cost = Acquirer::cost(K, span, Kc, period_samples(d), Acquirer::components(t.sig));
            if (!take(A, cost)) {
                // this list waits for its credit - unless an aided (narrow, cheap)
                // search further on fits now (a blind B1C deep search costs ~83k:
                // minutes of credit the aided ones behind it needn't wait); looked
                // for at most every 200 ms (each look predicts the orbits)
                if (now - A.look_ms < 200) break;
                A.look_ms = now;
                size_t pick = A.left.size();
                for (size_t u = A.i + 1; u < A.left.size() && pick == A.left.size(); u++) {
                    const Target& v = A.left[u];
                    const SigDef& dv = sig_def(v.sig);
                    if (tracked(v.prn, v.sig) || (dv.in_pvt && ranging_tracked(v.key)) || audit_mem_.count(tkey(v.sig, v.prn)) ||
                        (!room_for(v) && !audit_ok(v)))
                        continue;
                    double cv = 0, sv = 0;
                    bool bv = false;
                    if (!aid_of(v, &cv, &sv, &bv) || bv) continue;
                    int Kv, Kcv;
                    pass_params(2, dv, &Kv, &Kcv);
                    if (dv.period_ms >= 10) Kv *= 2;
                    if (A.credit >= Acquirer::cost(Kv, sv, Kcv, period_samples(dv), Acquirer::components(v.sig))) pick = u;
                }
                if (pick == A.left.size()) break;
                std::swap(A.left[A.i], A.left[pick]);   // (the blind one comes again later in the pass)
                continue;
            }
            if (blind_n) ++*blind_n;
            A.i++;
            A.searched++;
            A.audited += no_room;
            if (no_room && prot_slow > 1) audit_gate_ms_ = now + AUDIT_GAP_MS * (prot_slow - 1);
            turn_ = (j + 1) % lists_.size();
            job_ = Job{};
            job_.kind = Job::PASS;
            job_.audit = no_room;
            job_.t = t;
            job_.lead = A.lead;
            job_.K = K;
            job_.Kc = Kc;
            job_.pass = A.pass;
            job_.centre = centre;
            job_.span = span;
            job_.cost = cost;
            job_.aided = aided != 0;
            job_.aid = aided;
            job_.sec = sec;
            job_.extra = sec ? KC_MAX + 2 : 0;   // (to the next bit half: <= 10 ms, + an epoch)
            return;
        }
    }
    acq_want_ = 0;
}

double Receiver::second_every_s() const { return SECOND_EVERY_MS * prot_slow / 1000; }
double Receiver::audit_every_s() const { return AUDIT_EVERY_MS * prot_slow / 1000; }

const Channel* Receiver::second_pick(double now) const {
    if (now < second_next_ms_) return nullptr;   // (shed_second: slower - prot_slow -, never off)
    // (a second signal found once - that satellite again first: run_job)
    if (second_pend_.key)
        for (const auto& c : ch)
            if (c.st == ChState::TRACK && c.key == second_pend_.key && c.def->in_pvt && c.cn0 > 30) return &c;
    // the tracked ranging satellites in slot order, in turn (second_rr_)
    size_t n = 0;
    for (const auto& c : ch) n += c.st == ChState::TRACK && c.def->in_pvt && c.cn0 > 30;
    if (!n) return nullptr;
    size_t k = second_rr_ % n;
    for (const auto& c : ch)
        if (c.st == ChState::TRACK && c.def->in_pvt && c.cn0 > 30 && k-- == 0) return &c;
    return nullptr;
}

void Receiver::run_job() {
    const double now = now_ms();
    const Target& t = job_.t;
    AcqList* L = list_of(t.sig);
    if (job_.kind == Job::SECOND) {
        const Channel* c = nullptr;
        for (const auto& q : ch)
            if (q.st == ChState::TRACK && q.sig == t.sig && q.prn == t.prn) c = &q;
        if (!c) return;
        const int ns = period_samples(*c->def);
        const double Ls = c->chips / c->code_rate * FS;
        const double x = c->t_epoch - static_cast<double>(acq_t0_);
        const double code0 = x - std::floor(x / Ls) * Ls;
        AcqResult r;
        if (job_.wide) acq_.search(c->sig, c->prn, acq_buf_.data(), job_.K, job_.centre, job_.span, &r, code0, 4.0);
        else acq_.search(c->sig, c->prn, acq_buf_.data(), job_.K, c->fc, 1500, &r, code0, 4.0);
        Second s;
        s.key = c->key;
        s.sig = c->sig;
        s.t = time_of(static_cast<double>(end_));
        s.cn0 = r.cn0;
        s.cn0_main = c->cn0;
        double dc = r.code_start - code0;
        dc -= ns * std::round(dc / ns);
        s.dcode_chips = dc * c->chips / ns;
        s.dfreq = r.freq - c->fc;
        s.found = second_real(*c, r, code0);
        // found once = searched again at once; it counts when that search finds it where this
        // one did (its code offset may drift by its relative Doppler) - every signal beside other
        // lists (GPS + SBAS alone keep the one search, acquisition()): the satellites' summed
        // cross-correlations give one-off peaks just over the threshold - NavIC's GEO / IGSO
        // inside each other's +-1.5 kHz (3 in 900 s of a clean sky, 6 PRNs on a real 2019
        // recording), GPS beside the other systems' signals (the real ION recording's G21 at
        // +480.8 chips, 34 dB-Hz; Tokyo's G03 at +263.1 chips, 33 dB-Hz). A spoofer's copy stays:
        // flagged one search (2.5 s) later. Its frequency within 150 Hz - 2 / T for a code longer
        // than 1 ms: two 10 ms periods read a 40 dB-Hz copy up to ~80 Hz off either way (B1C's
        // +3 dB spoofer: C07 at -2.5 chips -82, then +79 Hz); the code phase within 1.5 of its
        // chips is the test there
        if (s.found) {
            const SecondPend& p = second_pend_;
            const double dt = (now - p.t_ms) / 1000;
            double dd = std::fmod(s.dcode_chips - p.dcode, c->chips);
            if (dd > c->chips / 2.0) dd -= c->chips;
            if (dd < -c->chips / 2.0) dd += c->chips;
            const double tol_hz = c->pms > 1 ? std::max(150.0, 2000.0 / c->pms) : 150.0;
            const bool again = dt < 60 && std::fabs(s.dfreq - p.dfreq) <= tol_hz &&
                               std::fabs(dd) <= 1.5 + std::fabs(s.dfreq) / c->carrier_hz * c->chip_hz * dt;
            if (p.key != c->key) {
                second_pend_ = {c->key, s.dcode_chips, s.dfreq, now};
                ctx.log.push_back(sig_name(c->key, *c->def) + ": a second signal? searched again");
                s.found = false;
            } else {
                // (the search again: found elsewhere - both one-offs)
                if (!again) s.found = false;
                second_pend_ = SecondPend{};
            }
        } else if (second_pend_.key == c->key) {
            second_pend_ = SecondPend{};   // (not there again: a one-off)
        }
        seconds.push_back(s);
        return;
    }
    // the satellite was found meanwhile (a lost one's search, another list): its credit back
    if (tracked(t.prn, t.sig) || (job_.kind == Job::AUDIT && ranging_tracked(t.key))) {
        if (L) L->credit += job_.cost;
        return;
    }
    AcqResult r;
    bool searched = false;
    if (job_.sec) {
        // the block from the first code epoch at a bit half (its satellite time a
        // multiple of 10 ms): every period one chip of the secondary code, every
        // block within one data bit; the found code start back in acq_buf_'s samples
        const std::vector<int8_t> sec = secondary_code(t.sig, t.prn, false);
        const int ns = period_samples(sig_def(t.sig));
        const double half = static_cast<double>(job_.Kc) * ns / FS;   // s (the secondary code's chips: one per period)
        double tsv;
        if (!sec.empty() && sv_time_at(t, static_cast<double>(acq_t0_), &tsv)) {
            const double tb = std::ceil(tsv / half - 1e-9) * half;
            const int64_t off = std::llround((tb - tsv) * FS);
            const int c0 = static_cast<int>(std::llround(std::fmod(tb, sec.size() * (static_cast<double>(ns) / FS)) * FS / ns)) %
                           static_cast<int>(sec.size());
            if (off >= 0 && static_cast<size_t>(off) + static_cast<size_t>(job_.K * job_.Kc) * ns <= acq_buf_.size()) {
                acq_.search(t.sig, t.prn, acq_buf_.data() + off, job_.K, job_.centre, job_.span, &r, -1, 3.5, job_.Kc, sec.data(),
                            static_cast<int>(sec.size()), c0);
                r.code_start += static_cast<double>(off);
                searched = true;
            }
        }
        // (not known now after all: the same samples 1 ms coherent)
        if (!searched) {
            acq_.search(t.sig, t.prn, acq_buf_.data(), job_.K * job_.Kc, job_.centre, job_.span, &r);
            searched = true;
        }
    }
    if (!searched) acq_.search(t.sig, t.prn, acq_buf_.data(), job_.K, job_.centre, job_.span, &r, -1, 3.5, job_.Kc);
    acq_stats.searched++;
    bool hit = r.found && r.second_ratio > 1.15 && !xcorr_suspect(r, t);
    // (a PRN dropped for decoding nothing - false_lock's NOPAGE rule - found again where it was)
    if (hit && !nopage_.empty()) {
        auto it = nopage_.find(tkey(t.sig, t.prn));
        if (it != nopage_.end() && it->second.second < now) nopage_.erase(it);
        else if (it != nopage_.end() && std::fabs(r.freq - it->second.first) <= NOPAGE_HZ) hit = false;
    }
    // the narrow searches by its orbit that missed in a row (aid_of then searches
    // it once blind - which starts the count over)
    if (job_.kind == Job::PASS) {
        if (hit) aid_miss_.erase(tkey(t.sig, t.prn));
        else if (job_.aid == 1) aid_miss_[tkey(t.sig, t.prn)]++;
        else if (job_.aid == 0) aid_miss_.erase(tkey(t.sig, t.prn));
    }
    if (hit) {
        acq_stats.found++;
        // no slot for it after all (the audit's satellite, or the slot it was searched for taken
        // meanwhile): its signature, and the audit finds it again
        if (start_channel(r, t)) audit_mem_.erase(tkey(t.sig, t.prn));
        else if (audit_ok(t)) audit_hit(t, r);
    } else if (job_.kind == Job::AUDIT) {
        // missed AUDIT_MISS times in a row: forgotten (the passes look for it again)
        auto it = audit_mem_.find(tkey(t.sig, t.prn));
        if (it != audit_mem_.end() && ++it->second.miss >= AUDIT_MISS) audit_mem_.erase(it);
    } else if (job_.kind == Job::REACQ && job_.held) {
        // (the re-take: again at its next_ms while held_ keeps it)
    } else if (job_.kind == Job::REACQ) {
        // again, until it expires
        for (auto& q : reacq_)
            if (q.t.sig == t.sig && q.t.prn == t.prn) return;
        if (job_.until >= now) reacq_.push_back({t, job_.fc, job_.until});
    } else {
        // a NEAR-MISS of a pass (under the threshold, its peak standing out of the rest): searched
        // again within NEAR_MS on other samples - a block whose start puts a secondary-code / data
        // sign change inside the coherent sum halves the peak, and the list comes round again only
        // a pass later (the Galileo spoofer scene's E07, 41-43 dB-Hz, missed at 10.38 s with
        // metric / threshold 0.94, second ratio 1.34 - next searched 47 s later, after the
        // takeover). Empty PRNs: 1-4 % of their misses qualify (the roof's 45 s capture, three
        // generated skies: metric / threshold p99 0.88-0.99, second ratio p99 1.25-1.34 - each
        // alone no test, both together)
        if (job_.kind == Job::PASS && !r.found && r.thresh > 0 && r.metric >= NEAR_MT * r.thresh && r.second_ratio >= NEAR_SR &&
            !xcorr_suspect(r, t)) {
            trk_epoch_++;   // (sky on this tuner: trk_deaf counts again)
            // (the same search - its span, integration, alignment rule - on later samples: a narrow
            // one around the near-miss's peak found noise there: 4 false finds in 45 s on the roof)
            static const bool near_on = !(getenv("GNSS_NEAR") && std::string(getenv("GNSS_NEAR")) == "0");   // (a test switch)
            if (near_on && !job_.near && near_.size() < 8) {
                Job n = job_;
                n.near = true;
                n.until = now + NEAR_MS;
                near_.push_back(n);
                near_n++;
            }
        }
        if (job_.pass >= 2 || job_.aided) retry_at_[tkey(t.sig, t.prn)] = now + sig_def(t.sig).retry_ms;
    }
}

// ---- the slot rules' self-test (GNSS_SELFTEST=1): randomized skies ----
// Skies drawn from envelopes of real ones - the roof (New Zealand, a patch with a good view,
// 2026-12-15: GPS 8-10 at 33-48 dB-Hz, Galileo 6-8 at 33-52, BeiDou B1C 6-7 at 33-40, QZSS 2-4
// at 38-44, SBAS 3-7 GEOs at 35-50, now and then one satellite whose ephemeris says unhealthy),
// a poor sky (5 satellites, 28-40), GPS + SBAS alone (8-11), an outage (every channel lost at once
// and the sky found again) and a jammer (every C/N0 10 dB down for a while). Satellites are
// "found" in random order at random ages, with an ephemeris or none, some without their data's
// time for a minute and more; each found one goes through room_for (asked before its search) and
// slot_for (after it, with its C/N0) as the receiver's own calls do. Invariants after each:
//  S1 SBAS GEOs never hold more than GEO_SLOTS slots, ranging + second signals past their slots
//     never more than max_ch
//  S2 a ranging satellite found while a slot is held by a ranging one that gives the fix nothing
//     (unhealthy, or no data's time in DEAD_MS) or a second signal past its slots gets a slot - and
//     never by dropping a healthy satellite with an ephemeris then
//  S3 a satellite whose ephemeris says unhealthy takes no one's slot - unless its data is wanted
//     (data_keep: an OSNMA sender), and then only one that gives the fix nothing
//  S6 a satellite whose data is wanted (unhealthy, among the osnma_want strongest Galileo E1 ones -
//     the roof's E14 / E18 pair) never gives its slot to a newcomer; one found gets a slot while
//     one gives the fix nothing
//  S4 a GEO never takes a ranging satellite's slot, nor the one whose corrections the fix uses
//  S5 a satellite slot_for gives a slot was searched: room_for said so before
//  S7 a FALSE find (drawn from the roof's false-find envelope: an acquisition estimate of 31-38
//     dB-Hz, a PRN not in view; it never proves itself and dies some finds later) never costs a
//     proven channel its slot - only one that gives the fix nothing; probation channels never more
//     than PROB_SLOTS
//  S8 a real find that waited on probation, proven, takes the slot the rules give it with its
//     tracked C/N0 (the checks S2-S6 above apply to that) - a free one if there is one (the
//     probation channels hold none), else a PROVEN channel's or one that gives the fix nothing;
//     with none to take it waits
//  S9 a find in a slot nobody contested (a false one, from S7's envelope, alive 8-28 s unproven) is
//     not released for being unproven - the loss tests decide; any later find takes its slot before
//     a channel that gives the fix something
bool Receiver::slots_selftest(std::string* why) {
    std::mt19937 rng(20261216);
    auto U = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    auto I = [&](int a, int b) { return std::uniform_int_distribution<int>(a, b)(rng); };
    struct Sat {
        Sig sig;
        int prn;
        double cn0;
        bool unhealthy;
    };
    int checks = 0, trials = 0, s11_n = 0;
    char b[256];
    for (int trial = 0; trial < 1200; trial++, trials++) {
        const int kind = trial % 5;   // 0 roof, 1 poor, 2 GPS + SBAS alone, 3 outage, 4 jammer
        Receiver rx;
        rx.osnma_need = (trial / 15) % 3;   // (0 osnma off, 1 the chain in force, 2 every sender helps)
        rx.max_ch = kind == 1 ? 8 : (trial / 5) % 3 == 0 ? 8 : (trial / 5) % 3 == 1 ? 12 : 16;
        std::array<bool, NUM_SYS> on{};
        on.fill(kind != 2);
        on[static_cast<size_t>(Sys::GPS)] = on[static_cast<size_t>(Sys::SBAS)] = true;
        rx.set_band(L1_HZ, on);
        rx.ctx.host_t = 10000;
        std::vector<Sat> sky;
        auto add = [&](Sig sig, int lo, int hi, int n, double c0, double c1) {
            std::vector<int> prns;
            for (int p = lo; p <= hi; p++) prns.push_back(p);
            std::shuffle(prns.begin(), prns.end(), rng);
            for (int k = 0; k < n && k < static_cast<int>(prns.size()); k++) sky.push_back({sig, prns[static_cast<size_t>(k)], U(c0, c1), false});
        };
        if (kind == 1) {
            add(Sig::GPS_CA, 1, 32, 3, 28, 40);
            add(Sig::GAL_E1, 1, 36, 2, 28, 40);
        } else if (kind == 2) {
            add(Sig::GPS_CA, 1, 32, I(8, 11), 33, 48);
            add(Sig::SBAS_L1, 120, 158, I(3, 7), 35, 50);
        } else {
            add(Sig::GPS_CA, 1, 32, I(8, 10), 33, 48);
            add(Sig::GAL_E1, 1, 36, I(6, 8), 33, 52);
            add(Sig::BDS_B1C, 19, 46, I(6, 7), 33, 40);
            add(Sig::QZS_CA, 193, 199, I(2, 4), 38, 44);
            add(Sig::SBAS_L1, 120, 158, I(3, 7), 35, 50);
        }
        if (I(0, 2) == 0) {   // (a ranging satellite: a GEO's health isn't the slot rules')
            Sat& u = sky[static_cast<size_t>(I(0, static_cast<int>(sky.size()) - 1))];
            u.unhealthy = sig_def(u.sig).in_pvt;
        }
        if (rx.osnma_need > 0 && I(0, 1) == 0)   // (the roof's unhealthy Galileo pair, strong ones)
            for (Sat& x : sky)
                if (x.sig == Sig::GAL_E1 && I(0, 2) == 0) {
                    x.unhealthy = true;
                    x.cn0 = U(40, 52);
                }
        // the GEO whose corrections the fix uses (one of the sky's, or none)
        int corr = 0;
        for (const Sat& x : sky)
            if (x.sig == Sig::SBAS_L1 && I(0, 2) == 0) corr = key_of(sig_def(x.sig), x.prn);
        rx.ctx.state<sbas::State>().corr_geo = corr;
        // (an unhealthy satellite's ephemeris: put back before each step - a decoder made for a
        // channel claims the key for its own message type, eph_claim, and drops a test's)
        auto unhealthy_ephs = [&]() {
            for (const Sat& x : sky)
                if (x.unhealthy) {
                    Eph e;
                    e.health = 1;
                    e.t_complete = rx.ctx.host_t - 100;
                    rx.ctx.eph[key_of(sig_def(x.sig), x.prn)] = e;
                }
        };
        auto geo = [](const Channel& c) { return c.st != ChState::IDLE && c.sys() == Sys::SBAS; };
        std::vector<std::pair<Channel*, int>> falses;   // (S7's false finds on probation, alive until they die)
        const int rounds = kind == 3 ? 2 : 1;
        for (int round = 0; round < rounds; round++) {
            std::shuffle(sky.begin(), sky.end(), rng);
            for (size_t si = 0; si < sky.size(); si++) {
                const Sat& x = sky[si];
                if (rx.tracked(x.prn, x.sig)) continue;
                unhealthy_ephs();
                const SigDef& d = sig_def(x.sig);
                const Target t{x.sig, x.prn, key_of(d, x.prn), d.carrier_hz};
                const double cn0 = x.cn0 - (kind == 4 && si >= sky.size() / 2 ? 10 : 0);
                // the state before: slots held, what could give way
                int secs = 0;
                bool spare = false;
                for (const auto& c : rx.ch) {
                    if (c.st == ChState::IDLE) continue;
                    secs += !geo(c) && !c.def->in_pvt;
                    spare = spare || rx.useless(c);
                }
                spare = spare || secs > SEC_SLOTS;
                struct Snap {
                    ChState st;
                    int key;
                    const SigDef* def;
                    bool healthy_eph, spare;   // (spare: gives the fix nothing - useless, or not ranging)
                    bool data;                 // its data wanted (data_keep), unhealthy
                    bool proven, prob;
                    bool stale;                // (S9: unproven past PROB_MAX_MS in a regular slot)
                };
                auto snap = [&]() {
                    std::vector<Snap> v;
                    for (const auto& q : rx.ch)
                        v.push_back({q.st, q.key, q.def, q.st != ChState::IDLE && rx.eph_of(q) && !rx.unhealthy(q.key),
                                     q.st != ChState::IDLE && (rx.useless(q) || rx.stale(q) || !q.def->in_pvt ||
                                                               (q.sys() == Sys::SBAS && q.nav && q.nav->frames == 0 && q.ms() > 10000)),
                                     rx.data_ch(q), q.proven, q.prob, rx.stale(q)});
                    return v;
                };
                // a false find on probation dies some finds after its own (unproven, PROB_MAX_MS)
                for (auto& [f, fk] : falses)
                    if (f && (f->st == ChState::IDLE || f->key != fk || !f->prob || I(0, 3) == 0)) {
                        if (f->st != ChState::IDLE && f->key == fk && f->prob) f->st = ChState::IDLE;
                        f = nullptr;
                    }
                // S7: false finds first, before every other find - up to PROB_SLOTS + 1 in a row (each
                // dies unproven: never a proven channel's slot)
                for (int nf = I(0, 1) == 0 ? I(1, PROB_SLOTS + 1) : 0; nf > 0; nf--) {
                    const Sig fs = sky[static_cast<size_t>(I(0, static_cast<int>(sky.size()) - 1))].sig;
                    const SigDef& fd = sig_def(fs);
                    int fp = fs == Sig::SBAS_L1 ? I(120, 158) : fs == Sig::QZS_CA ? I(193, 202) : I(1, 32);
                    bool inview = false;
                    for (const Sat& y : sky) inview = inview || (y.sig == fs && y.prn == fp);
                    if (!inview && !rx.tracked(fp, fs)) {
                        const Target ft{fs, fp, key_of(fd, fp), fd.carrier_hz};
                        const auto fb = snap();
                        if (rx.room_for(ft)) {
                            AcqResult fr;
                            fr.sig = fs;
                            fr.prn = fp;
                            fr.cn0 = U(31, 38);
                            Channel* fc = rx.slot_for(fr, ft);
                            for (size_t i = 0; i < rx.ch.size(); i++)
                                if (fb[i].st != ChState::IDLE && rx.ch[i].st == ChState::IDLE && !fb[i].spare) {
                                    snprintf(b, sizeof b, "trial %d: a false find %s took the slot of %s (S7)", trial, sig_name(ft.key, fd).c_str(),
                                             sig_name(fb[i].key, *fb[i].def).c_str());
                                    *why = b;
                                    return false;
                                }
                            if (fc && rx.slot_prob_) {   // (tracked, unproven, until it dies)
                                *fc = Channel{};
                                fc->key = ft.key;
                                fc->sig = fs;
                                fc->def = &fd;
                                fc->prn = fp;
                                fc->pms = fd.period_ms;
                                fc->carrier_hz = ft.carrier_hz;
                                fc->st = ChState::TRACK;
                                fc->prob = true;
                                fc->cn0 = U(20, 30);
                                falses.push_back({fc, ft.key});
                            } else if (fc && I(0, 1) == 0) {
                                fc->st = ChState::IDLE;   // (in a spare slot: it dies unproven)
                            } else if (fc) {
                                // S9: in a slot nobody contested it lives on unproven - 8-28 s; the
                                // probation's clock doesn't release it, a later find may take the slot
                                *fc = Channel{};
                                fc->key = ft.key;
                                fc->sig = fs;
                                fc->def = &fd;
                                fc->prn = fp;
                                fc->pms = fd.period_ms;
                                fc->carrier_hz = ft.carrier_hz;
                                fc->st = ChState::TRACK;
                                fc->data_slot = rx.slot_data_;
                                fc->cn0 = U(20, 30);
                                fc->ep = static_cast<uint64_t>(U(PROB_MAX_MS + 1, 28000)) / static_cast<uint64_t>(fd.period_ms);
                                if (rx.prob_expired(*fc)) {
                                    snprintf(b, sizeof b, "trial %d: %s, unproven in a slot nobody contested, released by the clock (S9)", trial,
                                             sig_name(ft.key, fd).c_str());
                                    *why = b;
                                    return false;
                                }
                            }
                            int probs = 0;
                            for (const auto& q : rx.ch) probs += q.st != ChState::IDLE && q.prob;
                            if (probs > PROB_SLOTS) {
                                snprintf(b, sizeof b, "trial %d: %d probation channels (S7)", trial, probs);
                                *why = b;
                                return false;
                            }
                        }
                    }
                }
                const std::vector<Snap> before = snap();
                const bool keep_new = x.unhealthy && rx.data_keep(t.key, cn0);
                const bool ahead = rx.room_for(t);
                AcqResult r;
                r.sig = x.sig;
                r.prn = x.prn;
                r.cn0 = cn0;
                Channel* c = rx.slot_for(r, t);
                const bool on_prob = c && rx.slot_prob_;
                // S9: a slot that gives the fix something taken while an unproven one held a slot past its time
                {
                    bool had_stale = false;
                    for (const auto& q : before) had_stale = had_stale || (q.st != ChState::IDLE && q.stale);
                    for (size_t i = 0; had_stale && i < rx.ch.size(); i++)
                        if (before[i].st != ChState::IDLE && rx.ch[i].st == ChState::IDLE && !before[i].spare && !before[i].stale && !before[i].prob) {
                            snprintf(b, sizeof b, "trial %d: %s took the slot of %s with an unproven one past its time there (S9)", trial,
                                     sig_name(t.key, d).c_str(), sig_name(before[i].key, *before[i].def).c_str());
                            *why = b;
                            return false;
                        }
                }
                size_t lost_i = SIZE_MAX;   // (a channel lost while it waited on probation)
                checks++;
                if (c) {
                    // the channel as tracking: an age, maybe an ephemeris, a decoder without the time yet
                    *c = Channel{};
                    c->key = t.key;
                    c->sig = t.sig;
                    c->def = &d;
                    c->prn = t.prn;
                    c->pms = d.period_ms;
                    c->carrier_hz = t.carrier_hz;
                    c->st = ChState::TRACK;
                    c->data_slot = rx.slot_data_;
                    c->cn0 = cn0;
                    c->ep = static_cast<uint64_t>(U(0, 150000)) / static_cast<uint64_t>(d.period_ms);
                    c->nav = make_navdec(t.sig, t.key, t.prn, &rx.ctx);
                    // (a real satellite proves itself: at once here; a young one now and then not yet)
                    c->proven = c->ms() >= 3000 || I(0, 1) == 0;
                    if (d.in_pvt && !x.unhealthy && I(0, 1) == 0) {
                        Eph e;
                        e.t_complete = rx.ctx.host_t;
                        rx.ctx.eph[t.key] = e;
                    }
                    // S8: on probation - proven now (its tracked C/N0 within 3 dB of the estimate), it
                    // takes the slot the rules give it, or none; what it took is checked as any slot
                    if (on_prob) {
                        c->prob = true;
                        c->proven = true;
                        c->cn0 = cn0 + U(-3, 3);
                        if (I(0, 2) == 0) {   // meanwhile a channel was lost: its slot is free
                            std::vector<size_t> held;
                            for (size_t i = 0; i < rx.ch.size(); i++)
                                if (rx.ch[i].st != ChState::IDLE && !rx.ch[i].prob && &rx.ch[i] != c) held.push_back(i);
                            if (!held.empty()) {
                                lost_i = held[static_cast<size_t>(I(0, static_cast<int>(held.size()) - 1))];
                                rx.ch[lost_i].st = ChState::IDLE;
                            }
                        }
                        // (waiting for an unproven victim to prove itself: it times out here)
                        if (!rx.settle(*c)) {
                            if (!c->prob) {
                                snprintf(b, sizeof b, "trial %d: %s waits off probation (S8)", trial, sig_name(t.key, d).c_str());
                                *why = b;
                                return false;
                            }
                            c->st = ChState::IDLE;
                        }
                    }
                }
                // what was dropped for it (by slot_for, or by its settling)
                std::vector<size_t> gone;
                for (size_t i = 0; i < rx.ch.size(); i++)
                    if (before[i].st != ChState::IDLE && rx.ch[i].st == ChState::IDLE && (!c || &rx.ch[i] != c) && i != lost_i) gone.push_back(i);
                if (on_prob && !gone.empty()) {
                    // S8: a free slot before (the probation channels hold none): nobody's taken
                    int gg = 0, uu = 0, ss = 0, dd = 0;
                    for (size_t i = 0; i < before.size(); i++) {
                        const Snap& v = before[i];
                        if (v.st == ChState::IDLE || v.prob || i == lost_i) continue;
                        if (v.def->sys == Sys::SBAS && !v.def->in_pvt) gg++;
                        else if (second_sig(*v.def)) ss++;
                        else if (v.data) dd++;
                        else uu++;
                    }
                    uu += std::max(0, gg - GEO_SLOTS) + std::max(0, ss - rx.sec_slots()) + std::max(0, dd - rx.data_slots());
                    if (d.sys == Sys::SBAS && !d.in_pvt ? gg < GEO_SLOTS : uu < rx.max_ch) {
                        snprintf(b, sizeof b, "trial %d: %s, proven, took %s's slot with one free (S8)", trial, sig_name(t.key, d).c_str(),
                                 sig_name(before[gone[0]].key, *before[gone[0]].def).c_str());
                        *why = b;
                        return false;
                    }
                    // S8: only a proven channel's slot, or one that gives the fix nothing
                    for (size_t i : gone)
                        if (!before[i].proven && !before[i].spare) {
                            snprintf(b, sizeof b, "trial %d: %s took the slot of %s, not proven yet (S8)", trial, sig_name(t.key, d).c_str(),
                                     sig_name(before[i].key, *before[i].def).c_str());
                            *why = b;
                            return false;
                        }
                }
                if (c) {
                    // S5 (a free slot, or one that gives the fix nothing: before the search too - a slot
                    // of a weaker satellite of its system is judged ahead by its system's strongest
                    // C/N0, the rule's own choice: room_for)
                    // (or a probation slot: the same judgement by its C/N0, made when it is proven)
                    bool by_cn0 = on_prob;
                    for (size_t i : gone) by_cn0 = by_cn0 || !before[i].spare;
                    if (!ahead && !by_cn0) {
                        snprintf(b, sizeof b, "trial %d: %s got a slot that room_for denied it (it wouldn't be searched)", trial, sig_name(t.key, d).c_str());
                        *why = b;
                        return false;
                    }
                    for (size_t i : gone) {
                        const Snap& v = before[i];
                        // S4
                        if (d.sys == Sys::SBAS && (v.def->sys != Sys::SBAS || v.key == corr)) {
                            snprintf(b, sizeof b, "trial %d: GEO %s took %s's slot", trial, sig_name(t.key, d).c_str(), sig_name(v.key, *v.def).c_str());
                            *why = b;
                            return false;
                        }
                        // S6
                        if (v.data) {
                            snprintf(b, sizeof b, "trial %d: %s took the slot of %s, whose data is wanted (OSNMA)", trial, sig_name(t.key, d).c_str(),
                                     sig_name(v.key, *v.def).c_str());
                            *why = b;
                            return false;
                        }
                        // S3
                        if (x.unhealthy && (!keep_new || !v.spare)) {
                            snprintf(b, sizeof b, "trial %d: unhealthy %s took %s's slot", trial, sig_name(t.key, d).c_str(), sig_name(v.key, *v.def).c_str());
                            *why = b;
                            return false;
                        }
                        // S2 (the victim when a useless channel / a second signal past its slots was there)
                        if (spare && d.in_pvt && v.def->in_pvt && v.st == ChState::TRACK && v.healthy_eph) {
                            snprintf(b, sizeof b, "trial %d: %s dropped %s (healthy, ephemeris) while a useless channel held a slot", trial,
                                     sig_name(t.key, d).c_str(), sig_name(v.key, *v.def).c_str());
                            *why = b;
                            return false;
                        }
                    }
                } else if (d.in_pvt && keep_new && spare && !rx.newcomer_waits(t)) {
                    // S6: an OSNMA sender whose data is wanted refused while a slot gives the fix nothing
                    snprintf(b, sizeof b, "trial %d: %s (unhealthy, OSNMA wanted) got no slot while one gives the fix nothing", trial, sig_name(t.key, d).c_str());
                    *why = b;
                    return false;
                } else if (d.in_pvt && !x.unhealthy && spare && !rx.newcomer_waits(t)) {
                    // S2: a ranging newcomer refused while a useless channel / a spare second signal held a slot
                    snprintf(b, sizeof b, "trial %d: %s (%.0f dB-Hz) got no slot while one gives the fix nothing", trial, sig_name(t.key, d).c_str(), cn0);
                    *why = b;
                    return false;
                }
                // S1
                int g = 0, u = 0, sc = 0, dt = 0, pb = 0;
                for (const auto& q : rx.ch) {
                    if (q.st == ChState::IDLE) continue;
                    if (q.prob) pb++;
                    else if (geo(q)) g++;
                    else if (!q.def->in_pvt) sc++;
                    else if (rx.data_ch(q)) dt++;
                    else u++;
                }
                if (g > GEO_SLOTS || pb > PROB_SLOTS || u + std::max(0, sc - SEC_SLOTS) + std::max(0, dt - rx.data_slots()) > rx.max_ch) {
                    snprintf(b, sizeof b, "trial %d: %d GEOs, %d others, %d data, %d on probation (max_ch %d, data slots %d)", trial, g, u + std::max(0, sc - SEC_SLOTS), dt, pb,
                             rx.max_ch, rx.data_slots());
                    *why = b;
                    return false;
                }
            }
            if (kind == 3 && round == 0) {   // the outage: every channel lost at once
                for (auto& q : rx.ch) q.st = ChState::IDLE;
                falses.clear();
            }
        }
        // S11: the data slots shrink (OSNMA's key chain held: every sender helped, now one data slot):
        // a healthy satellite in the surplus data slot stays as a ranging one unless only senders are
        // left to give way, nothing released says "cpu option", and the slots add up after
        // (not in S10's trials: it draws no random numbers, the skies after stay S1-S10's)
        if (rx.osnma_need == 2 && trial % 4 != 0) {
            std::vector<int> healthy_data;
            for (const auto& q : rx.ch)
                if (q.st != ChState::IDLE && q.data_slot && q.def->in_pvt && !rx.unhealthy(q.key) && rx.data_ch(q)) healthy_data.push_back(q.key);
            if (!healthy_data.empty()) {
                s11_n++;
                const size_t n0 = rx.ctx.notes.size(), l0 = rx.ctx.log.size();
                rx.osnma_need = 1;
                rx.trim();
                bool other_kept = false, gone = false;
                for (const auto& q : rx.ch)
                    if (q.st != ChState::IDLE && q.def->in_pvt && q.sys() != Sys::GAL && !rx.data_ch(q)) other_kept = true;
                for (int k : healthy_data) {
                    bool alive = false;
                    for (const auto& q : rx.ch) alive = alive || (q.st != ChState::IDLE && q.key == k);
                    gone = gone || !alive;
                }
                bool cpu_text = false;
                for (size_t i = n0; i < rx.ctx.notes.size(); i++) cpu_text = cpu_text || rx.ctx.notes[i].find("cpu option") != std::string::npos;
                for (size_t i = l0; i < rx.ctx.log.size(); i++) cpu_text = cpu_text || rx.ctx.log[i].find("cpu option") != std::string::npos;
                int u = 0, g = 0, sc = 0, dt = 0;
                for (const auto& q : rx.ch) {
                    if (q.st == ChState::IDLE || q.prob) continue;
                    if (geo(q)) g++;
                    else if (!q.def->in_pvt) sc++;
                    else if (rx.data_ch(q)) dt++;
                    else u++;
                }
                const bool over = u + std::max(0, g - GEO_SLOTS) + std::max(0, sc - rx.sec_slots()) + std::max(0, dt - rx.data_slots()) > rx.max_ch;
                if ((gone && other_kept) || cpu_text || over) {
                    if (getenv("GNSS_S11_DEBUG")) {
                        for (size_t i = n0; i < rx.ctx.notes.size(); i++) fprintf(stderr, "S11 note: %s\n", rx.ctx.notes[i].c_str());
                        for (size_t i = l0; i < rx.ctx.log.size(); i++) fprintf(stderr, "S11 log: %s\n", rx.ctx.log[i].c_str());
                    }
                    snprintf(b, sizeof b, "trial %d: data slots 2 -> 1: %s (S11)", trial,
                             gone && other_kept ? "a healthy sender released while a non-sender ranging channel stayed"
                             : cpu_text         ? "a release said \"cpu option\" with no option change"
                                                : "the slots over max_ch after the trim");
                    *why = b;
                    return false;
                }
            }
        }
        // S10: every channel that ends inside step() says why (end_ch) - the governor's trim to 5
        // slots, then the clock run on with no input (the loss tests); one in four a channel's
        // acquisition told, its end then in the event log (notes)
        if (trial % 4 == 0) {
            int live = 0, told = 0;
            for (auto& q : rx.ch)
                if (q.st != ChState::IDLE) {
                    live++;
                    if (I(0, 3) == 0) q.acq_note.clear();
                    else if (q.acq_note.empty()) q.acq_note = "x";
                    if (q.acq_note.empty()) told++;
                }
            rx.max_ch = 5;
            rx.gov_trim = true;
            const size_t n0 = rx.ctx.notes.size(), l0 = rx.ctx.log.size();
            for (int k = 0; k < 40; k++) rx.step(rx.ctx.host_t);
            int left = 0, left_told = 0;
            for (const auto& q : rx.ch)
                if (q.st != ChState::IDLE) {
                    left++;
                    if (q.acq_note.empty()) left_told++;
                }
            const int notes = static_cast<int>(rx.ctx.notes.size() - n0), logs = static_cast<int>(rx.ctx.log.size() - l0);
            if (rx.silent_ends > 0 || notes < told - left_told || notes + logs < live - left) {
                snprintf(b, sizeof b, "trial %d: %d of %d channels ended (%d told), %d events, %d debug lines, %d silent (S10)", trial, live - left, live,
                         told - left_told, notes, logs, rx.silent_ends);
                *why = b;
                return false;
            }
        }
    }
    snprintf(b, sizeof b, "%d skies, %d satellites found, %d data-slot shrinks", trials, checks, s11_n);
    *why = b;
    return true;
}

namespace {
const SelftestReg slots_test("receiver: slot rules (randomized skies, S1-S11)", &Receiver::slots_selftest);
const SelftestReg doppler_test("receiver: Doppler bound (randomized skies and oscillators)", &Receiver::doppler_selftest);
}

}  // namespace gnss
