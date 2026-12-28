// The band monitor: interference / jamming in the 2.4 MHz around L1 (monitor.hpp)

#include "monitor.hpp"
#include "linalg.hpp"
#include "signals.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace gnss {

// a namespace of the file's own inside the anonymous one: tools/gnss_gen.cpp
// #includes plugin .cpp files into one translation unit, where every file's
// anonymous namespace is the same one (fmt / median: gnss.hpp)
namespace {
namespace monitor_impl {

double db(double x) { return 10 * std::log10(std::max(x, 1e-30)); }
// the DME stations' channels: their replies sit on whole MHz (962-1213) - "1176 MHz", "1176 / 1177 MHz"
std::string dme_carriers(const Interference& s) {
    std::string t;
    for (const auto& d : s.dmes) t += (t.empty() ? "" : " / ") + fmt("%.0f", d.mhz);
    return t.empty() ? std::string("?") : t + " MHz";
}
constexpr double CLIP = 0.98;          // |I| or |Q| of a clipped 8-bit sample (the input's +-1 scale)
constexpr double LINE_DB = 12;         // a spectrum bin this far over the floor = a line
constexpr double ENV_RATIO = 5;        // envelope spectrum peak / median = pulses (the DME test's: their pairs aren't periodic)
// a periodic LINE in the envelope's spectrum (Hann segments: its strongest bin over the median of
// its own +-40 bins, its +-3 left out) = a sweep through the band or pulses at a rate. The ratio
// above read 9-56 on real skies without a jammer (a slow power wander of the input - the roof Pi's
// tap and 8091 captures: its 1/f slope from the lowest bins, "swept (chirp) every 568.9 us" = the
// lowest bin searched, 4096 / 3 samples); this one reads <= 25 there and 170-450 for the
// generator's chirp / pulsed jammers at J/N -6..-4 dB (one antenna) - ENV_LINE between
constexpr double ENV_LINE = 60;
// the least excess (J/N, dB) a kind without a line is reported at
constexpr double JN_KIND_MIN = -6;
// One antenna: the excess of an interference without a line (wideband noise, an in-band signal)
// is the MEDIAN power of the window's 100 us blocks over the floor (BLK samples), not the mean -
// bursts don't move it, noise added to noise does. The real skies' power excesses were bursts:
// the roof Pi's 8091 capture's raised the kurtosis +0.12..+0.41 over the quiet floor's, the tap
// capture's median +0.31 (the generator's noise jammer: -0.006..+0.005). KURT_PULSE: periodic
// pulses' kurtosis rise over the quiet floor's (a real tap capture's floor sat at 2.6-2.7, over
// the old absolute 2.4)
constexpr size_t BLK = 240;
constexpr double KURT_PULSE = 0.15;
// an interference known only by the band's excess (wideband noise, an in-band signal; under the
// JAMMING level) on one antenna starts after START_N evaluations in a row (2.5 s): a real sky's
// excesses over -6 dB came in runs of at most 6 evaluations (the 20-minute tap capture: 1.5 s at
// +1.4 dB; the 8091 and 200 s tap captures: 1-2). A jammer is reported 2.5-3 s after it starts
// (before: 1 s; H2 allows 3)
constexpr int START_N = 10;
// One antenna, a power step: an interference of J/N x costs every satellite L(x) = 10 log10(1 +
// 10^(x/10)) of its C/N0; a gain change costs none (the sky and the noise are amplified alike: a
// real installation's switch from 38.6 dB to the tuner AGC raised the band power +15 dB - 0.74 to
// 4.31 LSB rms - and moved the median C/N0 43.9 -> 42.2 dB-Hz). When a kind is about to be shown
// its C/N0 loss is measured: per signal, d = its mean over GAIN_REF_S before the run began minus
// its latest value since (at least GAIN_SETTLE_S after to call it the gain: the estimate's time
// constant is 0.28 s), against
// the loss it can show, e = min(L, its mean - GAIN_CN0_LOW: a channel is lost under 25 dB-Hz);
// medians over at least GAIN_MIN_N signals. e - d > GAIN_REFUTE_DB: the gain changed - the floor
// is the run's median power from then on, nothing shown; d >= max(e - GAIN_REFUTE_DB,
// GAIN_CONFIRM_DB), or fewer than GAIN_MIN_N of the signals left: interference, shown at once;
// neither within GAIN_HOLD_S: shown as before (a jammer is reported at most GAIN_HOLD_S later than
// without the check). A step that can't be refuted (L <= GAIN_REFUTE_DB) is shown at once. Lines
// (CW, narrowband) and DME aren't checked: a gain change makes none
constexpr double GAIN_REF_S = 3;
constexpr double GAIN_SETTLE_S = 1;
constexpr int GAIN_MIN_N = 3;
constexpr double GAIN_REFUTE_DB = 3;
constexpr double GAIN_CONFIRM_DB = 2;
constexpr double GAIN_HOLD_S = 2;
constexpr double GAIN_CN0_LOW = 25;
// A smaller step (wideband noise / an in-band signal costing <= GAIN_REFUTE_DB) is decided by the
// C/N0 loss averaged over GAIN_SLOW_S: per signal its mean over GAIN_SLOW_REF_S before the run
// minus its mean since (from 1 s in), the median over at least GAIN_SLOW_N signals, against half
// the run's mean power step L (what that much interference costs every satellite). Under L / 2:
// the gain - the floor learned anew, no event; else shown. Hidden meanwhile, unless the latest
// loss already reads >= GAIN_SLOW_CONFIRM_DB (and within GAIN_REFUTE_DB of L) or L grows past
// GAIN_REFUTE_DB (the fast check then). On the clean 20-minute L1 capture (16 signals) the median
// over 10-60 s of the signals' change stayed within -0.81..+0.70 dB, on B1I (9) within
// -0.37..+0.46 - so a +1.5 dB step (half: 0.75) is told apart; with GLONASS's 3 satellites it
// swung -2.9..+2.8 dB: no decision under GAIN_SLOW_N
constexpr double GAIN_SLOW_S = 20;
constexpr double GAIN_SLOW_REF_S = 10;
constexpr int GAIN_SLOW_N = 6;
constexpr double GAIN_SLOW_CONFIRM_DB = 1.5;
// The C/N0 check is two-sided. A gain change G multiplies the sky and the noise alike: C/N0 stays
// where it was, but for what the receiver's own noise q (after the gain: the tuner's, the ADC's) took
// from it - against the antenna's noise N, the C/N0 moves G - B (B the band's step, dB): never more
// than 10 log10(1 + q/N) up, and as much as the band only with q >= sqrt(G) N (the receiver losing
// over 3 dB to its own noise before). The roof Pi's live switches 38.6 -> 44.5 -> 49.6 dB -> AGC
// raised the median C/N0 +1.4 / +0.4 / -0.2 dB settled (13 of 14 signals up together at the first,
// the band +1.7 dB over one floor: q = 1.2 N at 38.6 dB - a switch up from there can read up to ~+3.4 dB),
// so "C/N0 up" alone is no proof. More SIGNAL in the band - a stronger copy of every signal, a
// spoofer's - raises the C/N0 more than the band (the sky's signals sum to ~-6.5 dB of the noise: 17
// copies at +3 dB add +0.9 dB, at +10 dB +4.8). So a power step with the signals' median C/N0 up
// CN0_RISE_DB and at least the band's step is neither the gain nor interference: never learned as
// the gain (the floor kept: its power stays in every later J/N; none learned while it holds), shown as
// before, and Spoof's sign "rise" (rise()) while the band stays up. Found at any evaluation (any
// antenna count): the band's absolute power over the last RISE_NOW_S up RISE_BAND_DB on its median over [t -
// RISE_REF_S, t - RISE_GAP_S]; each signal's mean over the last RISE_NOW_S against the larger of its
// mean over [t - RISE_GAP_S - RISE_MEAN_S, t - RISE_GAP_S] and its median over [t - RISE_HIST_S, t -
// RISE_GAP_S] (a level that dipped - a stall, lost samples, a calibration burst - is no rise when it comes
// back; signals under GAIN_CN0_LOW left out; none without RISE_REF_S of levels), the median over
// RISE_MIN_N+ signals; and by the gain check, against the run's start. Measured (tools:
// risedet.py, the rule on the pages' per-second rows): 74 real page logs of the roof Pis (34 000 s
// with 4+ signals: cold starts, an hour's windows, starved / dropping / told gaps, calibration bursts,
// the governor's stages, 1..5 antennas, the live gain switches): with the band up >= 0.5 dB the median
// rise at most +0.67 dB (p99 +0.03), at any band +2.6 (the band falling: an interference ending); the
// takeover scenes' spoofer (every satellite replaced, 0.3 chip off) at +3 dB: +2.2..+2.7 dB with the
// band +0.85, at +10 dB: +5.3..+6.0 with the band +4.5
constexpr double CN0_RISE_DB = 2.0;
constexpr double RISE_BAND_DB = 0.5;
constexpr int RISE_MIN_N = 4;
constexpr double RISE_NOW_S = 1;
constexpr double RISE_GAP_S = 3;
constexpr double RISE_MEAN_S = 3;
constexpr double RISE_REF_S = 12;
constexpr double RISE_HIST_S = 15;
// A gain change multiplies the input by a constant: it moves the power and no statistic of the
// samples' shape. So a power step is learned as the gain only while every shape statistic of the
// run's windows stays where the SHAPE_REF windows before the run had it (their median): the
// envelope's periodic line (over ENV_LINE in any window - pulses, a sweep), the spectral flatness
// (under theirs by FLAT_SHAPE in any window - a comb, a narrow signal), and over the windows after
// the run's first (the step's own) the kurtosis (the median over theirs by KURT_SHAPE - bursts) and
// the 100 us blocks' mean-over-median power (by DUTY_SHAPE dB - a duty cycle), or by SHAPE_IQR x
// their own scatter (interquartile) where that is more - a floor of bursts reads them a window at
// a time (monitor_test's harshest: kurtosis 2-9, its gain steps' medians up to 1.5 x it). One moved:
// interference, whatever the C/N0 says (a duty-cycled or narrow jammer costs the satellites
// unevenly, not in proportion to the band's mean power: the pulsed J/N +10 dB scene's 6 signals lost
// 2-5 dB and one 24 - their median called it the gain). The gain needs SHAPE_N windows; fewer than
// SHAPE_REF_N before the run prove nothing. Measured (GNSS_MON_TRACE, tools: shapedist2.py): the
// 20-minute roof tap at every window, 3 windows against the 40 before - kurtosis <= +0.68, flatness
// <= 0.004 under, mean-over-median <= +1.58 dB, line <= 38 (the kurtosis' interquartile of 40 windows 0.08,
// at most 0.74: the fixed limits rule there); the 200 s tap with real gain steps +1..+15 dB (stepcap.py) the same or
// less; the generator's pulsed jammer at J/N +10 dB: line 16 000, flatness 0.135 (before 0.996),
// kurtosis 4.47 (2.0)
constexpr double FLAT_SHAPE = 0.05;
constexpr double KURT_SHAPE = 1.5;
// ... and the run's every window over the floor's lower quartile (by KURT_LOW, or SHAPE_IQR x the
// lower half's scatter, median - lower quartile): the floor's bursts come and go - some window of a
// gain step's run is as clean as the floor's quiet ones - a burst jammer's stay (monitor_test's random
// bursts at 10-30 % duty on a floor of 2-3 bursts / s: the run's median within the floor's
// interquartile, every window +1.3..+3 over its lower quartile). Measured (tools: shapelow.py, 3
// windows against the 40 before, at every window): the key-window tap (1100 s) p99 +0.41, max +0.80
// (110-113 s: the floor's own bursts for 3 s, mean-over-median +1 dB), the 200 s tap max +0.37
constexpr double KURT_LOW = 1.0;
constexpr double DUTY_SHAPE = 3;
constexpr double SHAPE_IQR = 2;
constexpr int SHAPE_N = 3;
constexpr size_t SHAPE_REF = 40;
constexpr size_t SHAPE_REF_N = 8;
// The antenna gone and back. The floor follows a lower power at once (a lower power is the receiver's
// own floor: an interference ending): so when the antenna's signal goes - its LNA's power (the bias
// tee) off, a cable pulled - the floor falls to the tuner's own noise and every satellite is lost,
// silently. Judged by THAT floor, the antenna coming back read as interference: the roof Pi's CH0 bias
// tee off for 30 s (16 signals before, 0 tracked from 3 s, the floor 8 dB down), on again: the band
// +8.1 dB with the satellites back at their levels (median 43.5 dB-Hz, a fix in 16 s) - "wideband
// noise, J/N +6.9 dB" for 14 minutes, decaying only with the floor's creep. So a floor that fell
// DEAD_DB (one antenna) under the one the signals were tracked on, with none of them left, is no floor
// to judge by: the step that follows is decided against the antenna's own - the floor, the signals'
// levels (their mean over GAIN_REF_S before the fall) and the band's shape (the windows' before it)
// as they were. Learned anew ("the antenna's signal came back") once GAIN_MIN_N of those signals are
// tracked again with their median C/N0 less than GAIN_CONFIRM_DB under its level then and the shape
// the antenna's (GAIN_SHAPE); interference if that loss is reached (a jammer at J/N -2.3 dB costs it)
// or the shape moved. A weaker antenna in its place (C/N0 down 2+ dB) is shown as interference. The
// levels before the fall are compared only DEAD_REF_S after it (the sky moves: after minutes the same
// satellites stand elsewhere); fewer than GAIN_MIN_N of them back (the receiver searching again: the
// gate's 30 s dropout on the real 200 s capture read "wideband noise, J/N +1.1 dB" for its last 67 s)
// - the antenna appearing's rule below
constexpr double DEAD_DB = 3;
constexpr double DEAD_REF_S = 120;
// The antenna APPEARING. Wideband noise added to a band can't make satellites appear that weren't
// trackable before it. So a step up of the band's noise (wideband noise / an in-band signal; one
// antenna) with no satellite tracked before it - none for BLIND_PRE_S while the searches ran (the bias
// tee off from the start: a new user's first minute), or every one lost with the antenna (dead_) - waits
// for the searches, BLIND_S from the step at most (the roof Pi's cold start: first satellites in 5-25
// s, 8-10 in the fix by 40-60 s): BLIND_N signals at BLIND_CN0 or more since the step = the antenna's
// signal appeared - the floor learned anew, one line, no interference; none by BLIND_S: shown as
// interference (what a jammer switched on over a blind receiver costs: BLIND_S later). The step's own
// shape can't be judged against the floor without the antenna (a real antenna's sky reads kurtosis
// 2.6-3.4 against the tuner's Gaussian 2.0): only a line in the envelope (pulses, a sweep) or a band
// not flat moves it. And the signals' power (their C/N0 over the band; their mean x at least
// BLIND_PROJ_N of them: the first ones found speak for the rest still searched) may be at most
// BLIND_SIG_DB of the step's: a step that IS signal - a spoofer's PRNs over a blind receiver, up to
// 16 of them at one power - is more signal, shown (an antenna's satellites at 43-48 dB-Hz: -7 dB of
// an +8 dB step, -3.5 of a +2 dB one; a weaker antenna's step reads as signal: shown after
// BLIND_S, as before). A jammer arriving WITH
// the antenna is learned into the floor when the third strongest signal still reaches BLIND_CN0 -
// on the roof (third strongest 43.7-48 dB-Hz) one costing up to ~4-7 dB, J/N ~+3..+6 dB. Entering the
// wait (states 4 / 5) starts the receiver's searches over (searches_again(): after a minute blind they
// were in their slow round - the real 200 s capture, antenna off 0-60 s: 7 / 10 / 17 satellites at
// +15 / +60 / +120 s with the verdict or without it, 15 / 17 / 16 started over; from its start 14 / 17 / 17)
constexpr double BLIND_PRE_S = 10;
constexpr double BLIND_S = 60;
constexpr int BLIND_N = 3;
constexpr double BLIND_CN0 = 40;
constexpr double BLIND_SIG_DB = -3;
constexpr int BLIND_PROJ_N = 8;

}  // namespace monitor_impl
}  // namespace

Monitor::Monitor() {
    fin_ = kfft_alloc_complex(NF);
    fout_ = kfft_alloc_complex(NF);
    fft_ = kfft_plan_dft_1d(NF, fin_, fout_, KFFT_FORWARD);
    ein_ = kfft_alloc_real(NE);
    eout_ = kfft_alloc_complex(NE / 2 + 1);
    efft_ = kfft_plan_dft_r2c_1d(NE, ein_, eout_);
    win_.resize(NF);
    for (int i = 0; i < NF; i++) win_[static_cast<size_t>(i)] = static_cast<float>(0.5 - 0.5 * std::cos(2 * M_PI * (i + 0.5) / NF));
    ewin_.resize(NE);
    for (int i = 0; i < NE; i++) ewin_[static_cast<size_t>(i)] = static_cast<float>(0.5 - 0.5 * std::cos(2 * M_PI * (i + 0.5) / NE));
    reset();
}

Monitor::~Monitor() {
    kfft_destroy_plan(fft_);
    kfft_destroy_plan(efft_);
    kfft_free(fin_);
    kfft_free(fout_);
    kfft_free(ein_);
    kfft_free(eout_);
}

void Monitor::reset() {
    st_ = Interference{};
    held_.clear();
    rcov_.clear();
    have_floor_ = false;
    floor_ = -1;
    since_ = last_seen_ = -1;
    last_kind_.clear();
    jam_told_ = false;
    kurt_floor_ = -1;
    shape_ref_.clear();
    start_n_ = kind_n_ = 0;
    sky_.clear();
    run_t0_ = -1;
    run_pm_.clear();
    step_st_ = 0;
    step_t_ = -1;
    step_ref_.clear();
    pw_hist_.clear();
    rise_ref_.clear();
    rise_ = Rise{};
    rise_bref_ = 0;
    rise_bref_run_ = 1e9;
    relearns_ = 0;
    fl_hist_.clear();
    dead_ = false;
    dead_t_ = -1;
    dead_ref_.clear();
    dead_shape_.clear();
    sky_t0_ = last_trk_t_ = -1;
    run_blind_ = false;
    wait_db_ = NAN;
    wait_s_ = 0;
    line_bins_.clear();
    line_R_.clear();
    pending_.clear();
    plot_y_.clear();
    m_ = 0;
    dme_last_ = dme_prev_ = 0;
    dme_since_ = dme_seen_ = -1;
    reset_window();
}

void Monitor::reset_window() {
    psd_.assign(NF, 0.0);
    frames_ = 0;
    R_.assign(static_cast<size_t>(std::max(1, m_) * std::max(1, m_)), 0.0);
    rn_ = 0;
    p2_ = p4_ = np_ = clipn_ = 0;
    bpow_.clear();
    envs_.assign(NE / 2 + 1, 0.0);
    envh_.assign(NE / 2 + 1, 0.0);
    env_n_ = 0;
    ebuf_.clear();
    sweep_acc_ = sweep_w_ = 0;
    dme_pulses_ = dme_x_ = dme_y_ = 0;
    dme_peak_ = 0;
    dme_p_.clear();
    win_samples_ = 0;
    for (auto& R : line_R_) std::fill(R.begin(), R.end(), cd(0));
}

void Monitor::feed(const cf* const* x, int m, size_t n, bool cal, double t, uint64_t abs) {
    using namespace monitor_impl;
    t_now_ = t + static_cast<double>(n) / FS;
    abs_end_ = abs + n;
    st_.cal = cal;
    if (m != m_) {
        m_ = std::clamp(m, 1, 8);
        line_bins_.clear();
        line_R_.clear();
        rcov_.clear();
        for (auto& b : xbuf_) b.assign(NF, cf(0));
        fill_ = since_frame_ = 0;
        reset_window();
    }
    if (cal) {   // heimdall's noise source, not the antennas: nothing learned from it
        reset_window();
        fill_ = since_frame_ = 0;
        return;
    }
    if (win_samples_ == 0) {
        abs_win0_ = abs;
        t_win_ = t;
    }
    const cf* x0 = x[0];
    // power, kurtosis, clipping (antenna 0; 8 lanes of float partial sums -
    // a block is a few thousand samples); covariance every 8th sample
    {
        constexpr size_t LN = 8;
        float s2[LN] = {}, s4[LN] = {}, sc[LN] = {};
        const float* __restrict xf = reinterpret_cast<const float*>(x0);
        size_t i = 0;
        for (; i + LN <= n; i += LN)
            for (size_t l = 0; l < LN; l++) {
                const float re = xf[2 * (i + l)], im = xf[2 * (i + l) + 1];
                const float p = re * re + im * im;
                s2[l] += p;
                s4[l] += p * p;
                sc[l] += (std::fabs(re) >= static_cast<float>(CLIP) || std::fabs(im) >= static_cast<float>(CLIP)) ? 1.0f : 0.0f;
            }
        for (; i < n; i++) {
            const float re = xf[2 * i], im = xf[2 * i + 1];
            const float p = re * re + im * im;
            s2[0] += p;
            s4[0] += p * p;
            if (std::fabs(re) >= static_cast<float>(CLIP) || std::fabs(im) >= static_cast<float>(CLIP)) sc[0] += 1;
        }
        for (size_t l = 0; l < LN; l++) {
            p2_ += s2[l];
            p4_ += s4[l];
            clipn_ += sc[l];
        }
    }
    np_ += static_cast<double>(n);
    // 100 us blocks' power (antenna 0): their median, the excess bursts don't move
    for (size_t i = 0; i < n; i++) {
        bacc_ += std::norm(x0[i]);
        if (++bcnt_ == BLK) {
            bpow_.push_back(bacc_ / BLK);
            bacc_ = 0;
            bcnt_ = 0;
        }
    }
    for (size_t i = (8 - (abs & 7)) & 7; i < n; i += 8) {
        for (int a = 0; a < m_; a++) {
            const cf va = x[a][i];
            for (int b = a; b < m_; b++) {
                const cf vb = x[b][i];
                R_[static_cast<size_t>(a * m_ + b)] += cd(va.real() * vb.real() + va.imag() * vb.imag(),
                                                         va.imag() * vb.real() - va.real() * vb.imag());
            }
        }
        rn_++;
    }
    // envelope samples (antenna 0): up to 8 segments of NE per evaluation window
    for (size_t i = 0; i < n && env_n_ < 8; i++) {
        ebuf_.push_back(std::norm(x0[i]));
        if (ebuf_.size() == static_cast<size_t>(NE)) {
            double mean = 0;
            for (float v : ebuf_) mean += v;
            mean /= NE;
            for (int k = 0; k < NE; k++) ein_[k] = static_cast<float>(ebuf_[static_cast<size_t>(k)] - mean);
            kfft_execute(efft_);
            for (int k = 0; k <= NE / 2; k++) envs_[static_cast<size_t>(k)] += eout_[k][0] * eout_[k][0] + eout_[k][1] * eout_[k][1];
            for (int k = 0; k < NE; k++) ein_[k] = static_cast<float>(ebuf_[static_cast<size_t>(k)] - mean) * ewin_[static_cast<size_t>(k)];
            kfft_execute(efft_);
            for (int k = 0; k <= NE / 2; k++) envh_[static_cast<size_t>(k)] += eout_[k][0] * eout_[k][0] + eout_[k][1] * eout_[k][1];
            env_n_++;
            ebuf_.clear();
        }
    }
    // the chirp rate: runs of strong samples in this block, phase steps fitted
    // against time (only once the envelope showed pulses)
    if (dme_band() ? st_.env_ratio > ENV_RATIO : st_.env_line > ENV_LINE) {
        const double mean = np_ > 0 ? p2_ / np_ : 0;
        size_t i = 1;
        while (i < n) {
            if (std::norm(x0[i]) < 8 * mean || mean <= 0) {
                i++;
                continue;
            }
            size_t j = i;
            while (j < n && std::norm(x0[j]) >= 3 * mean) j++;
            const size_t len = j - i;
            if (len >= 6 && len < 2000) {
                // phase step per sample, then its slope (Hz / s)
                double st = 0, sf = 0, stt = 0, stf = 0;
                int k = 0;
                for (size_t q = i + 1; q < j; q++, k++) {
                    const cf d = cmul(x0[q], std::conj(x0[q - 1]));
                    const double f = std::arg(d) / (2 * M_PI) * FS;
                    const double tt = k / FS;
                    st += tt;
                    sf += f;
                    stt += tt * tt;
                    stf += tt * f;
                }
                const double den = k * stt - st * st;
                if (k >= 5 && den > 0) {
                    const double slope = (k * stf - st * sf) / den;   // Hz / s
                    sweep_acc_ += slope * len;
                    sweep_w_ += static_cast<double>(len);
                }
            }
            i = j + 1;
        }
    }
    // DME / TACAN pulse pairs (ICAO Annex 10 Vol I 3.5: Gaussian pulses of 3.5 us
    // half-amplitude width - a strong one stays over 3x the mean power for < 8 us - 12 us
    // apart in X mode, 30 us in Y; a pair stands apart from the pulse before it): the
    // strong pulses of antenna 0 and how many of them pair so (evaluate() decides)
    // (only where the band holds DME: 962-1213 MHz)
    if (dme_band()) {
        const double mean = np_ > 0 ? p2_ / np_ : 0;
        for (size_t i = 0; i < n && mean > 0; i++) {
            if (std::norm(x0[i]) < 8 * mean) continue;
            size_t j = i, pk = i;
            for (; j < n && std::norm(x0[j]) >= 3 * mean; j++)
                if (std::norm(x0[j]) > std::norm(x0[pk])) pk = j;
            if (j - i <= 20) {
                // its carrier and every antenna's covariance from its strong core (samples over 8x
                // the mean): a DME station is told apart by its carrier, its bearing from the cores
                if (dme_p_.size() < 8000) {
                    DmePulse p;
                    p.R.assign(static_cast<size_t>(m_ * m_), 0.0);
                    cd rot = 0;
                    for (size_t q = i; q < j; q++) {
                        if (std::norm(x0[q]) < 8 * mean) continue;
                        if (q > i) rot += cd(cmul(x0[q], std::conj(x0[q - 1])));
                        for (int a = 0; a < m_; a++)
                            for (int b = 0; b < m_; b++) p.R[static_cast<size_t>(a * m_ + b)] += cd(x[a][q]) * std::conj(cd(x[b][q]));
                    }
                    p.f = std::arg(rot) / (2 * M_PI) * FS;
                    dme_p_.push_back(std::move(p));
                }
                const uint64_t pa = abs + pk;
                const double sp = static_cast<double>(pa - dme_last_), before = static_cast<double>(dme_last_ - dme_prev_);
                if (dme_last_ && before > 2.2 * sp) {
                    if (std::fabs(sp - 12e-6 * FS) <= 3) dme_x_++;
                    else if (std::fabs(sp - 30e-6 * FS) <= 3) dme_y_++;
                }
                dme_pulses_++;
                dme_peak_ = std::max(dme_peak_, std::norm(x0[pk]) / mean);
                dme_prev_ = dme_last_;
                dme_last_ = pa;
            }
            i = j;
        }
    }
    // spectrum frames (NF points every 4 NF samples): antenna 0, the others
    // only while lines are watched (their cross spectra)
    const int mk = line_bins_.empty() ? 1 : m_;
    for (size_t i = 0; i < n; i++) {
        for (int k = 0; k < mk; k++) xbuf_[k][fill_] = x[k][i];
        fill_ = (fill_ + 1) & (NF - 1);
        if (++since_frame_ >= 4 * NF) {
            since_frame_ = 0;
            frame(m_);
        }
    }
    win_samples_ += n;
    if (static_cast<double>(win_samples_) >= EVAL_S * FS) evaluate();
}

void Monitor::frame(int m) {
    // antenna 0's spectrum (Hann); every antenna's at the line bins (cross spectra)
    std::vector<cf> bins(static_cast<size_t>(line_bins_.size()) * static_cast<size_t>(m));
    const int mk = line_bins_.empty() ? 1 : m;
    for (int k = 0; k < mk; k++) {
        const std::vector<cf>& b = xbuf_[k];
        for (int i = 0; i < NF; i++) {
            const cf v = b[(fill_ + static_cast<size_t>(i)) & (NF - 1)] * win_[static_cast<size_t>(i)];
            fin_[i][0] = v.real();
            fin_[i][1] = v.imag();
        }
        kfft_execute(fft_);
        if (k == 0)
            for (int i = 0; i < NF; i++) {
                const int s = (i + NF / 2) % NF;   // fftshift: index 0 = -1.2 MHz
                psd_[static_cast<size_t>(i)] += fout_[s][0] * fout_[s][0] + fout_[s][1] * fout_[s][1];
            }
        for (size_t l = 0; l < line_bins_.size(); l++) {
            const int s = (line_bins_[l] + NF / 2) % NF;
            bins[l * static_cast<size_t>(m) + static_cast<size_t>(k)] = cf(fout_[s][0], fout_[s][1]);
        }
    }
    for (size_t l = 0; l < line_bins_.size() && mk == m; l++) {
        std::vector<cd>& R = line_R_[l];
        for (int a = 0; a < m; a++)
            for (int b = 0; b < m; b++) {
                const cf va = bins[l * static_cast<size_t>(m) + static_cast<size_t>(a)];
                const cf vb = bins[l * static_cast<size_t>(m) + static_cast<size_t>(b)];
                R[static_cast<size_t>(a * m + b)] += cd(va) * std::conj(cd(vb));
            }
    }
    frames_++;
}

std::vector<std::pair<int, double>> Monitor::sky_mean(double lo, double hi) const {
    // each signal's mean C/N0 over [lo, hi] (2+ samples)
    std::vector<std::pair<int, double>> acc;   // id, sum (count in cnt)
    std::vector<int> cnt;
    for (const auto& [ts, v] : sky_) {
        if (ts < lo || ts > hi) continue;
        for (const auto& [id, c] : v) {
            size_t i = 0;
            while (i < acc.size() && acc[i].first != id) i++;
            if (i == acc.size()) {
                acc.push_back({id, 0.0});
                cnt.push_back(0);
            }
            acc[i].second += c;
            cnt[i]++;
        }
    }
    std::vector<std::pair<int, double>> out;
    for (size_t i = 0; i < acc.size(); i++)
        if (cnt[i] >= 2) out.push_back({acc[i].first, acc[i].second / cnt[i]});
    return out;
}

int Monitor::appeared(double step_lin, int* n, double* share_db) const {
    using namespace monitor_impl;
    *n = 0;
    *share_db = -99;
    if (sky_.empty() || sky_.back().first <= run_t0_) return 0;
    double sum = 0;
    for (const auto& [id, c] : sky_.back().second) {
        if (c >= BLIND_CN0) (*n)++;
        sum += std::pow(10.0, c / 10);
    }
    // (their power over the band's noise after the step, as a share of the step: C/N0 / FS x r / (r - 1);
    // their mean x at least BLIND_PROJ_N of them)
    const size_t k = sky_.back().second.size();
    if (sum > 0 && step_lin > 1)
        *share_db = 10 * std::log10(sum / static_cast<double>(k) * std::max<double>(static_cast<double>(k), BLIND_PROJ_N) / FS * step_lin / (step_lin - 1));
    if (*n < BLIND_N) return 0;
    return step_lin <= 1 || *share_db <= BLIND_SIG_DB ? 1 : -1;
}

std::vector<std::pair<int, double>> Monitor::rise_ref_at(double t1) const {
    using namespace monitor_impl;
    std::vector<std::pair<int, double>> out;
    if (sky_.empty() || sky_.front().first > t1 - RISE_REF_S + 0.5) return out;   // (RISE_REF_S of levels: none after a start)
    auto ref = sky_mean(t1 - RISE_MEAN_S, t1);
    for (auto [id, r] : ref) {
        std::vector<double> v;
        for (const auto& [ts, sk] : sky_)
            if (ts >= t1 - RISE_HIST_S && ts <= t1)
                for (const auto& [id2, c] : sk)
                    if (id2 == id) v.push_back(c);
        if (!v.empty()) r = std::max(r, median(v));
        if (r >= GAIN_CN0_LOW) out.push_back({id, r});
    }
    return out;
}

double Monitor::rise_of(const std::vector<std::pair<int, double>>& ref, const std::vector<std::pair<int, double>>& now, int* n) {
    using namespace monitor_impl;
    std::vector<double> d;
    for (const auto& [id, r] : ref)
        for (const auto& [id2, c] : now)
            if (id2 == id) d.push_back(c - r);
    if (n) *n = static_cast<int>(d.size());
    return static_cast<int>(d.size()) >= RISE_MIN_N ? median(d) : -99;
}

void Monitor::rise_found(double db, double band_db, int n, double bref) {
    rise_ = Rise{true, t_now_, db, band_db, n};
    rise_bref_ = bref;
    static const bool tr = getenv("GNSS_MON_TRACE") != nullptr;
    if (tr) fprintf(stderr, "RISE t %.2f db %+.2f band %+.2f n %d\n", t_now_, db, band_db, n);
}

void Monitor::sky(double t, const std::vector<std::pair<int, double>>& cn0) {
    sky_.push_back({t, cn0});
    if (sky_t0_ < 0) sky_t0_ = t;
    if (!cn0.empty()) last_trk_t_ = t;
    static const bool tr = getenv("GNSS_MON_TRACE") != nullptr;
    if (tr) {
        fprintf(stderr, "SKY t %.2f", t);
        for (const auto& [id, c] : cn0) fprintf(stderr, " %d:%.2f", id, c);
        fprintf(stderr, "\n");
    }
    while (!sky_.empty() && t - sky_.front().first > 15) sky_.pop_front();
}

void Monitor::evaluate() {
    using namespace monitor_impl;
    const int m = m_;
    Interference s;
    s.valid = true;
    s.cal = false;
    // covariance per sample (Hermitian fill)
    std::vector<cd> R(static_cast<size_t>(m * m));
    for (int a = 0; a < m; a++)
        for (int b = a; b < m; b++) {
            const cd v = rn_ > 0 ? R_[static_cast<size_t>(a * m + b)] / rn_ : cd(0);
            R[static_cast<size_t>(a * m + b)] = v;
            R[static_cast<size_t>(b * m + a)] = std::conj(v);
        }
    if (rcov_.size() != R.size()) rcov_ = R;
    else
        for (size_t i = 0; i < R.size(); i++) rcov_[i] = 0.5 * rcov_[i] + 0.5 * R[i];
    s.cov = R;
    s.m = m;
    const double P = np_ > 0 ? p2_ / np_ : 0;
    s.kurt = P > 0 ? (p4_ / np_) / (P * P) : 2;
    s.clip = np_ > 0 ? clipn_ / np_ : 0;
    s.saturated = s.clip > SATURATED;
    // coherence: eigenvalues of R normalised by the antennas' noise
    double sig2 = P;
    if (m >= 2) {
        // normalised by each antenna's own power: antennas whose floors differ are no coherent
        // source (an open tuner's floor 8-9 dB under an amplified antenna's read +1.7 dB J/N);
        // for equal floors the J/N is the raw covariance's
        std::vector<cd> Cn(R.size());
        for (int a = 0; a < m; a++)
            for (int b = 0; b < m; b++)
                Cn[static_cast<size_t>(a * m + b)] =
                    R[static_cast<size_t>(a * m + b)] / std::sqrt(std::max(R[static_cast<size_t>(a * m + a)].real(), 1e-30) *
                                                                  std::max(R[static_cast<size_t>(b * m + b)].real(), 1e-30));
        std::vector<double> lam;
        std::vector<cd> V;
        herm_eig(Cn, m, &lam, &V);   // ascending
        double noise = 0;
        const int nn = m >= 3 ? m - 1 : 1;
        for (int i = 0; i < nn; i++) noise += lam[static_cast<size_t>(i)];
        noise /= nn;
        // a single source leaves m - 1 eigenvalues at the noise; with more
        // sources the smallest one is the better estimate
        if (m >= 3 && lam[static_cast<size_t>(m - 2)] > 1.3 * lam[0]) noise = lam[0];
        sig2 = std::max(noise, 1e-30);
        const double l1 = lam[static_cast<size_t>(m - 1)];
        // (capped: an ADC saturated by one signal has no noise left - +302 dB was read)
        s.coh_jn_db = std::min(JN_MAX, db((l1 - sig2) / (m * sig2)));
        int src = 0;
        for (int i = 0; i < m; i++)
            if (lam[static_cast<size_t>(i)] > 1.25 * sig2) src++;
        s.sources = src;
    }
    // one antenna: the 100 us blocks' median power (BLK) - the floor and the excess of noise
    // without a line come from it, bursts move neither
    const double Pm = m < 2 && !bpow_.empty() ? median(std::vector<double>(bpow_.begin(), bpow_.end())) : P;
    // the receiver's own floor: follows a lower power at once; a higher one
    // only while the antennas see no coherent source (or slowly with one antenna)
    if (!have_floor_ || Pm < floor_) {
        floor_ = have_floor_ ? 0.5 * floor_ + 0.5 * Pm : Pm;
        have_floor_ = true;
    } else if (m >= 2 && s.coh_jn_db < -12) {
        floor_ *= std::pow(10.0, 0.05 / 10);   // 0.2 dB / s while it is noise
    } else if (m < 2 && step_st_ != 4 && step_st_ != 5) {
        floor_ *= std::pow(10.0, 0.002 / 10);  // 0.5 dB / min (not while a step waits for the searches:
                                               // its verdict is the step's - a jammer over a blind
                                               // receiver read J/N +3.9 for a +5.8 dB step after 60 s)
    }
    s.power_db = db(P / std::max(floor_, 1e-30));
    // the antenna gone (ANT_*): the floor fell DEAD_DB under the one the signals were tracked on, none left
    {
        const size_t sky_n = !sky_.empty() && t_now_ - sky_.back().first < 1.0 ? sky_.back().second.size() : 0;
        fl_hist_.push_back({t_now_, db(std::max(floor_, 1e-30)), sky_n});
        while (!fl_hist_.empty() && t_now_ - fl_hist_.front().t > RISE_HIST_S) fl_hist_.pop_front();
        if (m < 2 && !dead_ && sky_n == 0 && !sky_.empty()) {
            double fmax = -1e9, t_live = -1;
            for (const auto& f : fl_hist_)
                if (f.n >= static_cast<size_t>(GAIN_MIN_N)) fmax = std::max(fmax, f.floor_db);
            for (const auto& f : fl_hist_)
                if (f.n >= static_cast<size_t>(GAIN_MIN_N) && f.floor_db >= fmax - 1) t_live = f.t;
            if (t_live >= 0 && fmax - db(std::max(floor_, 1e-30)) >= DEAD_DB) {
                dead_ref_ = sky_mean(t_live - GAIN_REF_S, t_live);
                dead_ = static_cast<int>(dead_ref_.size()) >= GAIN_MIN_N;
                dead_t_ = t_live;
                dead_shape_.clear();
                for (const auto& w : shape_ref_)
                    if (w.t <= t_live) dead_shape_.push_back(w);
            }
        }
        // (the signals back with no step of the band: it was no antenna's)
        if (dead_ && sky_n >= static_cast<size_t>(GAIN_MIN_N) && start_n_ == 0) dead_ = false;
    }
    // spectrum: floor = median bin, lines = bins LINE_DB over it
    std::vector<double> ps = psd_;
    std::vector<double> srt(ps.begin() + NF / 16, ps.end() - NF / 16);   // the band edges roll off
    const double med = std::max(median(std::move(srt)), 1e-30);
    {
        double lg = 0, ar = 0;
        int k = 0;
        for (int i = NF / 16; i < NF - NF / 16; i++) {
            lg += std::log(std::max(ps[static_cast<size_t>(i)], 1e-30));
            ar += ps[static_cast<size_t>(i)];
            k++;
        }
        s.flatness = std::exp(lg / k) / std::max(ar / k, 1e-30);
    }
    const double noise_band = med * (NF - NF / 8) * 1.0;   // the noise's share of the band (median x bins)
    std::vector<int> new_bins;
    for (int i = NF / 16; i < NF - NF / 16;) {
        if (ps[static_cast<size_t>(i)] < med * std::pow(10.0, LINE_DB / 10)) {
            i++;
            continue;
        }
        int j = i, pk = i;
        double pw = 0;
        while (j < NF - NF / 16 && ps[static_cast<size_t>(j)] >= med * std::pow(10.0, (LINE_DB - 6) / 10)) {
            if (ps[static_cast<size_t>(j)] > ps[static_cast<size_t>(pk)]) pk = j;
            pw += ps[static_cast<size_t>(j)] - med;
            j++;
        }
        // its width: the bins within 25 dB of its peak (a strong CW's Hann
        // sidelobes reach far over the floor)
        int wa = pk, wb = pk;
        const double wlim = std::max(med * std::pow(10.0, (LINE_DB - 6) / 10), ps[static_cast<size_t>(pk)] * std::pow(10.0, -2.5));
        while (wa > i && ps[static_cast<size_t>(wa - 1)] >= wlim) wa--;
        while (wb < j - 1 && ps[static_cast<size_t>(wb + 1)] >= wlim) wb++;
        if (wb - wa + 1 <= 40) {   // narrower than ~94 kHz: a line
            Line L;
            // the peak between bins (a parabola on the dB values; a notch needs it to ~0.1 bin)
            double dpk = 0;
            if (pk > 0 && pk < NF - 1) {
                const double ym = db(ps[static_cast<size_t>(pk - 1)]), y0 = db(ps[static_cast<size_t>(pk)]),
                             yp = db(ps[static_cast<size_t>(pk + 1)]);
                const double den = ym - 2 * y0 + yp;
                if (den < 0) dpk = std::clamp(0.5 * (ym - yp) / den, -0.5, 0.5);
            }
            L.f_hz = (pk + dpk - NF / 2) * FS / NF;
            L.bw_hz = (wb - wa + 1) * FS / NF;
            L.jn_db = std::min(JN_MAX, db(pw / noise_band));
            L.peak_db = db(ps[static_cast<size_t>(pk)] / med);
            char id[40];
            snprintf(id, sizeof id, "CW %+.0f kHz", std::round(L.f_hz / 1e3));
            L.id = id;
            // in a GLONASS window: by the FDMA channel it hits (its carrier within half the
            // channels' spacing of it) - "CW on GLONASS k=+1"
            int glo_lo, glo_hi;
            if (glo_window(&glo_lo, &glo_hi)) {
                const double fa = rf_ + L.f_hz;
                const int k = static_cast<int>(std::llround((fa - 1602e6) / 562.5e3));
                if (k >= -7 && k <= 7 && std::fabs(fa - (1602e6 + 562.5e3 * k)) <= 281.25e3) {
                    int same = 0;
                    char g[40];
                    snprintf(g, sizeof g, "CW on GLONASS k=%+d", k);
                    for (const auto& o : s.lines) same += o.id.rfind(g, 0) == 0;
                    if (same) snprintf(id, sizeof id, "%s #%d", g, same + 1);
                    else snprintf(id, sizeof id, "%s", g);
                    L.id = id;
                }
            }
            // its covariance from the previous window's bins, when that bin was watched
            for (size_t l = 0; l < line_bins_.size(); l++)
                if (std::abs(line_bins_[l] - pk) <= 1 && m >= 2 && frames_ > 0) L.cov = line_R_[l];
            s.lines.push_back(L);
            new_bins.push_back(pk);
        }
        i = j + 1;
    }
    std::sort(s.lines.begin(), s.lines.end(), [](const Line& a, const Line& b) { return a.jn_db > b.jn_db; });
    // the envelope's spectrum: periodic pulses (a sweep through the band, or pulses)
    if (env_n_ > 0) {
        const int k0 = static_cast<int>(2000.0 / (FS / NE)), k1 = static_cast<int>(400000.0 / (FS / NE));
        std::vector<double> e(envs_.begin() + k0, envs_.begin() + k1);
        const double emed = std::max(median(e), 1e-30);
        size_t bi = 0;
        for (size_t i = 1; i < e.size(); i++)
            if (e[i] > e[bi]) bi = i;
        s.env_ratio = e[bi] / emed;
        // the fundamental: the lowest strong line (harmonics are at its multiples)
        size_t fi = bi;
        for (size_t i = 0; i < bi; i++)
            if (e[i] > 0.4 * e[bi] && e[i] > ENV_RATIO * emed) {
                fi = i;
                break;
            }
        s.env_f_hz = (static_cast<double>(fi) + k0) * FS / NE;
        // a periodic line (ENV_LINE): against its own neighbourhood, not the whole range
        std::vector<double> h(envh_.begin() + k0, envh_.begin() + k1);
        size_t hi = 0;
        for (size_t i = 1; i < h.size(); i++)
            if (h[i] > h[hi]) hi = i;
        std::vector<double> nb;
        for (size_t i = hi >= 40 ? hi - 40 : 0; i < std::min(h.size(), hi + 41); i++)
            if (i + 3 < hi || i > hi + 3) nb.push_back(h[i]);
        s.env_line = nb.empty() ? 0 : h[hi] / std::max(median(std::move(nb)), 1e-30);
    }
    if (sweep_w_ > 0) s.sweep_mhz_us = sweep_acc_ / sweep_w_ / 1e12;
    // classification
    const double excess_db = m >= 2 ? s.coh_jn_db : db(std::pow(10.0, s.power_db / 10) - 1);
    // (one antenna: the blocks' median over the floor - BLK)
    const double rob_db = db(Pm / std::max(floor_, 1e-30));
    const double excess_rob = m >= 2 ? excess_db : db(std::pow(10.0, rob_db / 10) - 1);
    // (DME's pulse pairs come at random: their envelope has no line - the old test there)
    const bool periodic = dme_band() ? s.env_ratio > ENV_RATIO : s.env_line > ENV_LINE;
    // (the quiet floor's kurtosis: learned while the band holds no excess)
    if (s.power_db < 0.4 && s.power_db > -0.4) kurt_floor_ = kurt_floor_ < 0 ? s.kurt : kurt_floor_ + (s.kurt - kurt_floor_) * 0.25 / 30;
    const double kurt_rise = kurt_floor_ > 0 ? s.kurt - kurt_floor_ : 0.0;
    const bool pulses = periodic && (s.kurt > 2.4 || kurt_rise > KURT_PULSE || excess_db > -3);
    // a periodic pulse train's spectrum is a comb at the pulse rate: lines
    // weaker than the whole interference are its own, not CW jammers. Spread
    // over the band (a sweep through it) = swept; bunched around one carrier
    // = pulsed
    double comb_span = 0;
    if (pulses && !s.lines.empty()) {
        std::vector<Line> keep;
        double lo = 1e9, hi = -1e9;
        int n = 0;
        for (const auto& L : s.lines) {
            if (L.jn_db < excess_db - 3) {
                lo = std::min(lo, L.f_hz);
                hi = std::max(hi, L.f_hz);
                n++;
            } else {
                keep.push_back(L);
            }
        }
        if (n >= 2) comb_span = hi - lo;
        s.lines = keep;
    }
    // the pulses are DME / TACAN ground replies: most strong pulses in pairs 12 / 30 us
    // apart, and the VFO's band within their 962-1213 MHz (NavIC L5's window holds 89X /
    // 90X at 1176 / 1177 MHz, 88X / 91X just outside; on L1 such pairs are a jammer's).
    // Aeronautical, not a jammer: the kind DME_KIND, its J/N the average power's (a CW
    // line beside them still is one - not their own carrier's line, the pulses' spectrum
    // peaks there: a CW talker 450 kHz under L5 was the DME)
    const int dme_pairs = dme_x_ + dme_y_;
    const bool dme = dme_band() && pulses && dme_pairs >= 20 && 2.0 * dme_pairs >= 0.6 * dme_pulses_;
    if (dme) {
        // the stations: the pulses' carriers in groups (within 20 kHz of the next; a group of
        // >= 15 % of them is one), their cores' covariances summed - two channels in the band
        // at once (89X + 90X) are two stations with their own bearings
        std::vector<size_t> ix(dme_p_.size());
        for (size_t i = 0; i < ix.size(); i++) ix[i] = i;
        std::sort(ix.begin(), ix.end(), [&](size_t a, size_t b) { return dme_p_[a].f < dme_p_[b].f; });
        const int need = std::max(10, static_cast<int>(0.15 * static_cast<double>(ix.size())));
        for (size_t a = 0; a < ix.size();) {
            size_t b = a + 1;
            while (b < ix.size() && dme_p_[ix[b]].f - dme_p_[ix[b - 1]].f < 20e3) b++;
            if (static_cast<int>(b - a) >= need) {
                Interference::Dme d;
                d.pulses = static_cast<int>(b - a);
                d.cov.assign(static_cast<size_t>(m * m), 0.0);
                double fs = 0;
                for (size_t k = a; k < b; k++) {
                    fs += dme_p_[ix[k]].f;
                    for (size_t q = 0; q < d.cov.size() && q < dme_p_[ix[k]].R.size(); q++) d.cov[q] += dme_p_[ix[k]].R[q];
                }
                d.f_hz = fs / static_cast<double>(b - a);
                d.mhz = std::round((rf_ + d.f_hz) / 1e6);
                // (one channel's pulses split in two groups: one station)
                bool merged = false;
                for (auto& o : s.dmes)
                    if (o.mhz == d.mhz) {
                        o.f_hz = (o.f_hz * o.pulses + d.f_hz * d.pulses) / (o.pulses + d.pulses);
                        o.pulses += d.pulses;
                        for (size_t q = 0; q < o.cov.size(); q++) o.cov[q] += d.cov[q];
                        merged = true;
                    }
                if (!merged) s.dmes.push_back(d);
            }
            a = b;
        }
        std::sort(s.dmes.begin(), s.dmes.end(), [](const Interference::Dme& a, const Interference::Dme& b) { return a.pulses > b.pulses; });
        if (s.dmes.size() > 3) s.dmes.resize(3);
        if (!s.dmes.empty()) s.dme_f_hz = s.dmes[0].f_hz;
        // (their own carriers' lines: the pulses' spectrum peaks there - no CW)
        s.lines.erase(std::remove_if(s.lines.begin(), s.lines.end(),
                                     [&](const Line& L) {
                                         for (const auto& d : s.dmes)
                                             if (std::fabs(L.f_hz - d.f_hz) < 50e3) return true;
                                         return false;
                                     }),
                      s.lines.end());
    }
    if (s.lines.size() > 8) s.lines.resize(8);
    double line_jn = -99;
    for (const auto& L : s.lines) line_jn = std::max(line_jn, L.jn_db);
    if (dme) {
        s.dme_pairs = dme_pairs;
        s.dme_mode = dme_x_ >= dme_y_ ? 'X' : 'Y';
        s.dme_rate = dme_pairs / std::max(1e-3, static_cast<double>(win_samples_) / FS);
        s.dme_peak_db = db(dme_peak_);
        if (!s.lines.empty() && line_jn > excess_db - 3 && line_jn > -15) s.kind = s.lines[0].bw_hz <= 5 * FS / NF ? "CW" : "narrowband";
        else s.kind = DME_KIND;
    } else if (pulses && (std::fabs(s.sweep_mhz_us) > 0.02 || comb_span > 0.8e6 || (comb_span == 0 && s.flatness > 0.4)))
        s.kind = "swept (chirp)";
    else if (pulses) s.kind = "pulsed";
    // (a saturated ADC: the J/N readings are capped, the lines' own their clipping's harmonics -
    // a line is what saturates it: a clipped CW read as an "in-band signal")
    else if (!s.lines.empty() && ((line_jn > excess_db - 3 && line_jn > -15) || s.saturated))
        s.kind = s.lines[0].bw_hz <= 5 * FS / NF ? "CW" : "narrowband";
    else if (excess_rob > 0 && s.flatness > 0.5) s.kind = "wideband noise";
    else if (excess_rob > -6) s.kind = "in-band signal";
    // a kind without a line is the band's excess: none under JN_KIND_MIN (kurtosis and the envelope
    // alone named "swept (chirp), J/N -99.0 dB" - nothing over the floor at all - on a real sky)
    const bool slow = s.kind == "wideband noise" || s.kind == "in-band signal";
    if (!s.kind.empty() && s.kind != "CW" && s.kind != "narrowband" && !dme && (slow ? excess_rob : excess_db) < JN_KIND_MIN) s.kind.clear();
    // one antenna: an interference of the band's excess alone starts after START_N evaluations (an
    // array's coherent J/N is no power excess: bursts and a wandering floor don't move it)
    start_n_ = s.kind.empty() ? 0 : start_n_ + 1;
    if (start_n_ == 1) {
        run_t0_ = t_now_ - EVAL_S;
        run_pm_.clear();
        run_shape_.clear();
        // (BLIND_*: the searches ran BLIND_PRE_S before it and found nothing)
        run_blind_ = sky_t0_ >= 0 && run_t0_ - std::max(sky_t0_, last_trk_t_) >= BLIND_PRE_S;
    }
    // (the window's shape: the run's, or the reference's - GAIN_SHAPE)
    const Shape shp{t_now_, s.kurt, s.flatness, s.power_db - rob_db, s.env_line};
    if (start_n_ > 0) {
        run_pm_.push_back(Pm);
        run_shape_.push_back(shp);
    } else {
        shape_ref_.push_back(shp);
        while (shape_ref_.size() > SHAPE_REF) shape_ref_.pop_front();
    }
    if (slow && m < 2 && excess_rob < 10 && since_ < 0 && start_n_ < START_N) s.kind.clear();
    // the rise (CN0_RISE_*): the band's step and the signals' C/N0 against the seconds before (the
    // band's power absolute, dB: a floor learned anew moves no step of it)
    double rise_bnow = 0;
    {
        pw_hist_.push_back({t_now_, s.power_db + db(std::max(floor_, 1e-30))});
        while (!pw_hist_.empty() && t_now_ - pw_hist_.front().first > RISE_HIST_S) pw_hist_.pop_front();
        double bnow = 0;
        int nn = 0;
        std::vector<double> bref;
        for (const auto& [tp, p] : pw_hist_) {
            if (tp >= t_now_ - RISE_NOW_S - 1e-6) bnow += p, nn++;
            if (tp >= t_now_ - RISE_REF_S - 1e-6 && tp <= t_now_ - RISE_GAP_S + 1e-6) bref.push_back(p);
        }
        bnow /= std::max(1, nn);
        rise_bnow = bnow;
        if (rise_.on && bnow < rise_bref_ + RISE_BAND_DB / 2) rise_.on = false;
        if (!rise_.on && bref.size() >= 4 && bnow - median(bref) >= RISE_BAND_DB) {
            int n = 0;
            const double R = rise_of(rise_ref_at(t_now_ - RISE_GAP_S), sky_mean(t_now_ - RISE_NOW_S, t_now_), &n);
            if (R >= std::max(CN0_RISE_DB, bnow - median(bref))) rise_found(R, bnow - median(bref), n, median(bref));
        }
    }
    // one antenna: a power step with no C/N0 loss is the receiver's gain (GAIN_*)
    if (start_n_ == 0 && since_ < 0) step_st_ = 0;
    wait_db_ = NAN;
    if (m < 2 && since_ < 0 && !s.kind.empty() && s.kind != "CW" && s.kind != "narrowband" && !dme && step_st_ != 2) {
        const double L_now = 10 * std::log10(1 + std::pow(10.0, (slow ? excess_rob : excess_db) / 10));
        // the run's shape against the floor's (GAIN_SHAPE): 1 moved, -1 the floor's (SHAPE_N windows), 0 not yet
        // (BLIND_*, state 5: against the floor without the antenna only a line or a band not flat moves it)
        auto shape = [&]() {
            if (shape_ref_.size() < SHAPE_REF_N && step_st_ != 5) return 1;
            std::vector<double> rk, rf, rd, k, d;
            for (const auto& w : shape_ref_) rk.push_back(w.kurt), rf.push_back(w.flat), rd.push_back(w.duty);
            const double flat0 = step_st_ == 5 || rf.empty() ? 1.0 : median(rf);
            for (const auto& w : run_shape_) {
                if (w.line > ENV_LINE || w.flat < flat0 - FLAT_SHAPE) return 1;
                if (w.t >= run_t0_ + 2 * EVAL_S - 1e-6) k.push_back(w.kurt), d.push_back(w.duty);
            }
            if (static_cast<int>(k.size()) < SHAPE_N) return 0;
            if (step_st_ == 5) return -1;
            auto q = [](std::vector<double> v, int num) {
                std::sort(v.begin(), v.end());
                return v[static_cast<size_t>(num) * v.size() / 4];
            };
            auto iqr = [&q](const std::vector<double>& v) { return q(v, 3) - q(v, 1); };
            if (median(k) > median(rk) + std::max(KURT_SHAPE, SHAPE_IQR * iqr(rk)) ||
                median(d) > median(rd) + std::max(DUTY_SHAPE, SHAPE_IQR * iqr(rd)) ||
                *std::min_element(k.begin(), k.end()) > q(rk, 1) + std::max(KURT_LOW, SHAPE_IQR * (q(rk, 2) - q(rk, 1))))
                return 1;
            return -1;
        };
        int sh = shape();
        if (step_st_ == 0) {
            // the reference: each signal's mean over GAIN_REF_S before the run (the slow check's:
            // GAIN_SLOW_REF_S)
            step_ref_ = sky_mean(run_t0_ - GAIN_REF_S, run_t0_);
            step_st_ = static_cast<int>(step_ref_.size()) >= GAIN_MIN_N ? 1 : 2;
            if (step_st_ == 2 && dead_) {
                step_st_ = 4;   // (the antenna back? ANT_*: against the antenna's floor, levels and shape)
                shape_ref_ = dead_shape_;
            } else if (step_st_ == 2 && run_blind_ && slow) {
                step_st_ = 5;   // (the antenna appearing? BLIND_*: the searches decide)
            }
            if (step_st_ == 4 || step_st_ == 5) search_again_++;
            rise_ref_ = rise_ref_at(run_t0_);   // (the two-sided check: CN0_RISE_DB)
            {
                // the band's power before the run (absolute): the lower of its mean over RISE_MEAN_S and
                // its median over the levels kept (none: 1e9, no step)
                std::vector<double> v3, v15;
                for (const auto& [tp, p] : pw_hist_)
                    if (tp <= run_t0_ + 1e-6) {
                        v15.push_back(p);
                        if (tp >= run_t0_ - RISE_MEAN_S - 1e-6) v3.push_back(p);
                    }
                double m3 = 0;
                for (double v : v3) m3 += v;
                rise_bref_run_ = v15.size() < 4 ? 1e9 : v3.empty() ? median(v15) : std::min(m3 / static_cast<double>(v3.size()), median(v15));
            }
            if (step_st_ == 1 && slow && L_now <= GAIN_REFUTE_DB) {
                slow_ref_ = sky_mean(run_t0_ - GAIN_SLOW_REF_S, run_t0_);
                if (static_cast<int>(slow_ref_.size()) >= GAIN_SLOW_N) step_st_ = 3;
            }
            step_t_ = t_now_;
            // (states 4 / 5 judge the shape against another reference than the one just read: the
            // windows without the antenna - the real 200 s capture's 30 s dropout, its quantized noise at
            // kurtosis 1.45 against the sky's 3.0, read "moved" at the step's first evaluation)
            if (step_st_ == 4 || step_st_ == 5) sh = shape();
        }
        if (step_st_ == 4) {
            // the antenna back (ANT_*): its signals' levels against theirs before the fall
            std::vector<double> d;
            if (!sky_.empty() && sky_.back().first > run_t0_)
                for (const auto& [id, r] : dead_ref_)
                    for (const auto& [id2, c] : sky_.back().second)
                        if (id2 == id) d.push_back(r - c);
            double pm = 0;
            for (double v : run_pm_) pm += v;
            pm /= std::max<size_t>(1, run_pm_.size());
            // (the levels before the fall: only DEAD_REF_S after it)
            const double D = static_cast<int>(d.size()) >= GAIN_MIN_N && run_t0_ - dead_t_ <= DEAD_REF_S ? median(d) : 99.0;
            int decided = 0;   // 1 interference, -1 the antenna, -2 the antenna by the signals appeared (BLIND_*)
            int na = 0;
            double share = -99;
            const int app = appeared(pm / std::max(floor_, 1e-30), &na, &share);
            if (sh == 1 || (D < 99 && D >= GAIN_CONFIRM_DB)) decided = 1;
            else if (D < 99 && sh == -1) decided = -1;
            else if (D >= 99 && app == -1) decided = 1;   // (the step is signal)
            else if (D >= 99 && app == 1 && sh == -1) decided = -2;
            else if (t_now_ - run_t0_ >= BLIND_S) decided = 1;   // (from the step)
            static const bool tr = getenv("GNSS_MON_TRACE") != nullptr;
            if (tr) fprintf(stderr, "ANT t %.2f run %.2f n %zu of %zu D %+.2f appeared %d share %+.1f shape %d -> %d\n", t_now_, run_t0_, d.size(), dead_ref_.size(), D < 99 ? D : -99.0, na, share, sh, decided);
            if (decided == -2) {
                const double up = 10 * std::log10(std::max(pm, 1e-30) / std::max(floor_, 1e-30));
                floor_ = median(std::vector<double>(run_pm_));
                kurt_floor_ = -1;
                relearns_++;
                char b[300];
                snprintf(b, sizeof b, "The antenna's signal came back: band power up %.1f dB after every satellite was lost, then %d signals at %.0f dB-Hz "
                                      "or more (noise can't bring satellites) - its noise floor learned anew",
                         up, na, BLIND_CN0);
                events.push_back(b);
                s.kind.clear();
                start_n_ = 0;
                step_st_ = 0;
                dead_ = false;
            } else if (decided == -1) {
                const double up = 10 * std::log10(std::max(pm, 1e-30) / std::max(floor_, 1e-30));
                floor_ = median(std::vector<double>(run_pm_));
                kurt_floor_ = -1;
                relearns_++;
                char b[300];
                snprintf(b, sizeof b, "The antenna's signal came back: band power up %.1f dB with the satellites at their levels before (C/N0 %s %.1f dB, "
                                      "median of %zu signals) - its noise floor learned anew",
                         up, D < -0.05 ? "up" : "down", std::fabs(D), d.size());
                events.push_back(b);
                s.kind.clear();
                start_n_ = 0;
                step_st_ = 0;
                dead_ = false;
            } else if (decided == 1) {
                step_st_ = 2;
                dead_ = false;
            } else {
                s.kind.clear();
                wait_db_ = 10 * std::log10(std::max(pm, 1e-30) / std::max(floor_, 1e-30));
                wait_s_ = t_now_ - run_t0_;
                wait_lost_ = true;
            }
        }
        if (step_st_ == 5) {
            // the antenna appearing (BLIND_*): satellites found since the step
            double pm = 0;
            for (double v : run_pm_) pm += v;
            pm /= std::max<size_t>(1, run_pm_.size());
            int na = 0;
            double share = -99;
            const int app = appeared(pm / std::max(floor_, 1e-30), &na, &share);
            const int decided = sh == 1 || app == -1 ? 1 : app == 1 && sh == -1 ? -1 : t_now_ - run_t0_ >= BLIND_S ? 1 : 0;
            static const bool tr = getenv("GNSS_MON_TRACE") != nullptr;
            if (tr) fprintf(stderr, "BLIND t %.2f run %.2f appeared %d share %+.1f shape %d -> %d\n", t_now_, run_t0_, na, share, sh, decided);
            const double up = 10 * std::log10(std::max(pm, 1e-30) / std::max(floor_, 1e-30));
            if (decided == -1) {
                floor_ = median(std::vector<double>(run_pm_));
                kurt_floor_ = -1;
                relearns_++;
                char b[300];
                snprintf(b, sizeof b, "The antenna's signal appeared: band power up %.1f dB with no satellite tracked before it, then %d signals at %.0f dB-Hz "
                                      "or more (noise can't bring satellites) - its noise floor learned anew",
                         up, na, BLIND_CN0);
                events.push_back(b);
                s.kind.clear();
                start_n_ = 0;
                step_st_ = 0;
            } else if (decided == 1) {
                step_st_ = 2;
            } else {
                s.kind.clear();
                wait_db_ = up;
                wait_s_ = t_now_ - run_t0_;
                wait_lost_ = false;
            }
        }
        if (step_st_ == 3) {
            // the slow check (a step costing <= GAIN_REFUTE_DB)
            std::vector<double> d1;
            if (!sky_.empty() && sky_.back().first > run_t0_)
                for (const auto& [id, r] : step_ref_)
                    for (const auto& [id2, c] : sky_.back().second)
                        if (id2 == id) d1.push_back(r - c);
            const double D1 = static_cast<int>(d1.size()) >= GAIN_MIN_N ? median(d1) : 0.0;
            if (L_now > GAIN_REFUTE_DB) {
                step_st_ = 1;   // (grown: the fast check)
            } else if (rise_.on || sh == 1 || (D1 >= GAIN_SLOW_CONFIRM_DB && D1 >= L_now - GAIN_REFUTE_DB)) {
                step_st_ = 2;   // (a rise: more signal - shown, never the gain)
            } else if (t_now_ - run_t0_ >= GAIN_SLOW_S) {
                const auto now = sky_mean(run_t0_ + GAIN_SETTLE_S, t_now_);
                std::vector<double> d;
                for (const auto& [id, r] : slow_ref_)
                    for (const auto& [id2, c] : now)
                        if (id2 == id) d.push_back(r - c);
                double pm = 0;
                for (double v : run_pm_) pm += v;
                pm /= std::max<size_t>(1, run_pm_.size());
                const double L = 10 * std::log10(std::max(pm, 1e-30) / std::max(floor_, 1e-30));
                const double D = static_cast<int>(d.size()) >= GAIN_SLOW_N ? median(d) : L;
                // (two-sided: the C/N0 up together over the run - a slow rise - is more signal, never the gain)
                int rn = 0;
                // (the band's step: over the floor, at least the absolute one since the run's start - a floor
                // learned anew within the C/N0's reference moves the one, not the other)
                const double R = rise_of(rise_ref_, now, &rn), B = std::max(L, rise_bnow - rise_bref_run_);
                if (B >= RISE_BAND_DB && R >= std::max(CN0_RISE_DB, B)) rise_found(R, B, rn, rise_bnow - B);
                static const bool tr = getenv("GNSS_MON_TRACE") != nullptr;
                if (tr) fprintf(stderr, "SLOW t %.2f run %.2f n %zu L %.2f D %+.2f rise %+.2f shape %d -> %s\n", t_now_, run_t0_, d.size(), L, D, R, sh, D < L / 2 && sh == -1 && !rise_.on ? "gain" : "shown");
                if (D < L / 2 && sh == -1 && !rise_.on) {
                    floor_ = median(std::vector<double>(run_pm_));
                    kurt_floor_ = -1;
                    relearns_++;
                    s.kind.clear();
                    start_n_ = 0;
                    step_st_ = 0;
                } else {
                    step_st_ = 2;
                }
            }
            if (step_st_ == 3) s.kind.clear();
        }
        if (step_st_ == 1) {
            // (the latest sample since the run began: a loss confirms at once, the gain needs the
            // estimates settled)
            const auto* now = !sky_.empty() && sky_.back().first > run_t0_ ? &sky_.back().second : nullptr;
            const bool settled = now && sky_.back().first >= run_t0_ + GAIN_SETTLE_S;
            int decided = 0;   // 1 interference, -1 the gain
            double D = 0, E = 0, R = -99;
            const double L = L_now;
            if (L <= GAIN_REFUTE_DB || sh == 1) {
                decided = 1;   // (a step that can't be refuted, or the shape moved: never the gain)
            } else if (now) {
                std::vector<double> d, e, ed;
                for (const auto& [id, r] : step_ref_)
                    for (const auto& [id2, c] : *now)
                        if (id2 == id) {
                            d.push_back(r - c);
                            e.push_back(std::min(L, std::max(0.0, r - GAIN_CN0_LOW)));
                            ed.push_back(e.back() - d.back());
                        }
                if (static_cast<int>(d.size()) < GAIN_MIN_N) {
                    decided = 1;
                } else {
                    D = median(d);
                    E = median(e);
                    // (two-sided: the C/N0 up together against the run's start - more signal, never the gain)
                    int rn = 0;
                    if (settled && !rise_.on) R = rise_of(rise_ref_, sky_mean(t_now_ - RISE_NOW_S, t_now_), &rn);
                    const double B = std::max(L, rise_bnow - rise_bref_run_);   // (as the slow check's)
                    if (B >= RISE_BAND_DB && R >= std::max(CN0_RISE_DB, B)) rise_found(R, B, rn, rise_bnow - B);
                    decided = D >= std::max(E - GAIN_REFUTE_DB, GAIN_CONFIRM_DB) || rise_.on ? 1
                              : settled && sh == -1 && median(ed) > GAIN_REFUTE_DB ? -1
                                                                                   : 0;
                }
                static const bool tr = getenv("GNSS_MON_TRACE") != nullptr;
                if (tr) fprintf(stderr, "STEP t %.2f run %.2f n %zu of %zu jn %+.1f L %.1f E %.1f D %+.2f rise %+.2f%s shape %d -> %d\n", t_now_, run_t0_, d.size(), step_ref_.size(), slow ? excess_rob : excess_db, L, E, D, R, rise_.on ? " (on)" : "", sh, decided);
            }
            if (decided == -1) {
                floor_ = median(std::vector<double>(run_pm_));
                kurt_floor_ = -1;
                relearns_++;
                // (a C/N0 up - what a gain change can give back, CN0_RISE_DB - is told as up, never as a negative "down")
                char b[300];
                snprintf(b, sizeof b, "Band power up %.1f dB, %s %.1f dB (median of %zu signals; interference that strong would "
                                      "cost them %.1f): the receiver's gain changed - its noise floor learned anew",
                         L, D < -0.05 ? "C/N0 up" : "but C/N0 down only", std::fabs(D), step_ref_.size(), E);
                events.push_back(b);
                s.kind.clear();
                start_n_ = 0;
                step_st_ = 0;
            } else if (decided == 1 || t_now_ - step_t_ >= GAIN_HOLD_S) {
                step_st_ = 2;
            } else {
                s.kind.clear();
            }
        }
    }
    s.jn_db = std::max(slow ? excess_rob : excess_db, line_jn);
    if (s.kind.empty()) s.jn_db = std::max(excess_db, -99.0);
    // (GNSS_MON_TRACE=1: every evaluation's readings on stderr - the thresholds' evidence)
    static const bool trace = getenv("GNSS_MON_TRACE") != nullptr;
    if (trace)
        fprintf(stderr,
                "MON t %.2f m %d pow %+.2f rob %+.2f excess %+.1f coh %+.1f kurt %.3f env %.2f line %.1f envf %.0f sweep %.3f comb %.0f flat %.3f lines %zu "
                "linejn %+.1f kind '%s' jn %+.1f\n",
                t_now_, m, s.power_db, rob_db, excess_db, s.coh_jn_db, s.kurt, s.env_ratio, s.env_line, s.env_f_hz, s.sweep_mhz_us, comb_span, s.flatness,
                s.lines.size(), line_jn, s.kind.c_str(), s.jn_db);
    // a change of kind (not to / from none) only after 3 evaluations in a row
    if (!s.kind.empty() && !last_kind_.empty() && s.kind != last_kind_) {
        if (s.kind == kind_cand_) kind_n_++;
        else {
            kind_cand_ = s.kind;
            kind_n_ = 1;
        }
        if (kind_n_ < 3) s.kind = last_kind_;
    } else {
        kind_n_ = 0;
    }
    // events: start / end of the interference (DME: one event, below); "⚠ JAMMING" once per
    // interference, when its J/N first reaches +10 dB - a jammer switched on inside the
    // 0.25 s window was first seen weak ("narrowband, J/N +0.2 dB"), then only "Interference
    // now CW, J/N +25.2 dB" followed (the debug playback's GLONASS CW entry, 1 run of 2)
    const std::string band = band_name();
    if (!s.kind.empty()) {
        const bool jam = s.kind != DME_KIND && s.jn_db >= 10;
        auto headline = [&](const char* what) {
            char b[260];
            snprintf(b, sizeof b, "%s in the %s: %s, J/N %+.1f dB%s%s", what, band.c_str(), s.kind.c_str(), s.jn_db,
                     s.lines.empty() ? "" : (" (" + s.lines[0].id + ")").c_str(),
                     s.saturated ? " - the receiver is SATURATED (lower the gain): the J/N is a lower bound" : "");
            events.push_back(b);
        };
        if (since_ < 0) {
            since_ = t_now_;
            if (s.kind != DME_KIND) {
                headline(jam ? "⚠ JAMMING" : "Interference");
            } else {
                char b[260];
                snprintf(b, sizeof b, "Interference in the %s: DME/TACAN pulses (%c channel%s %s: pairs %d us apart, ~%.0f pairs / s, up to "
                                      "%+.0f dB, J/N %+.1f dB averaged) - aeronautical replies, not a jammer",
                         band.c_str(), s.dme_mode, s.dmes.size() > 1 ? "s" : "", dme_carriers(s).c_str(), s.dme_mode == 'X' ? 12 : 30,
                         s.dme_rate, s.dme_peak_db, s.jn_db);
                events.push_back(b);
            }
            jam_told_ = jam;
        } else if (jam && !jam_told_) {
            headline("⚠ JAMMING");
            jam_told_ = true;
        } else if (s.kind != last_kind_ && !last_kind_.empty()) {
            events.push_back("Interference now " + s.kind + fmt(", J/N %+.1f dB", s.jn_db));
        }
        last_seen_ = t_now_;
        last_kind_ = s.kind;
    } else if (since_ >= 0 && t_now_ - last_seen_ > 3) {
        events.push_back(fmt("Interference ended after %.0f s", last_seen_ - since_));
        since_ = -1;
        last_kind_.clear();
        jam_told_ = false;
    }
    // (DME beside a CW line - the kind is the line's: the pulses told once on their own)
    if (dme) {
        if (dme_since_ < 0 && s.kind != DME_KIND) {
            char b[200];
            snprintf(b, sizeof b, "DME/TACAN pulses in the %s (%c channel%s %s: pairs %d us apart, ~%.0f pairs / s, up to %+.0f dB) - "
                                  "aeronautical replies, not a jammer",
                     band.c_str(), s.dme_mode, s.dmes.size() > 1 ? "s" : "", dme_carriers(s).c_str(), s.dme_mode == 'X' ? 12 : 30,
                     s.dme_rate, s.dme_peak_db);
            events.push_back(b);
        }
        if (dme_since_ < 0) dme_since_ = t_now_;
        dme_seen_ = t_now_;
    } else if (dme_since_ >= 0 && t_now_ - dme_seen_ > 10) {
        dme_since_ = -1;
    }
    // talkers: the coherent source (its covariance), and each line with one
    if (m >= 2) {
        const double a = std::max(t_win_, t_now_ - 0.24), e = t_now_;
        // each DME station's bearing (by its channel: "DME/TACAN 1176 MHz"), from its pulses' cores
        for (const auto& d : s.dmes) {
            if (!dme || d.cov.size() != R.size()) continue;
            kp::Talker t;
            t.id = fmt("DME/TACAN %.0f MHz", d.mhz);
            t.label = std::string("DME/TACAN ") + s.dme_mode + fmt(" · peaks %+.0f dB", s.dme_peak_db);
            t.start_s = a;
            t.end_s = e;
            t.packet = true;
            t.freq_hz = d.f_hz;
            t.bw_hz = 300e3;
            t.avg_s = 3;
            t.keep_s = 1800;
            t.m = m;
            t.cov.resize(d.cov.size());
            for (size_t i = 0; i < d.cov.size(); i++) t.cov[i] = kp::cf(static_cast<float>(d.cov[i].real()), static_cast<float>(d.cov[i].imag()));
            pending_.push_back(t);
        }
        if (s.coh_jn_db > -10 && (s.kind == "swept (chirp)" || s.kind == "pulsed" || s.kind == "wideband noise" ||
                                  s.kind == "in-band signal")) {
            kp::Talker t;
            // a weak one (under the noise, no jammer's shape) is often a spoofer's PRNs together
            t.id = s.kind == "in-band signal" ? "In-band signal" : "Jammer";
            t.label = s.kind + fmt(" · J/N %+.0f dB", s.coh_jn_db);
            t.start_s = a;
            t.end_s = e;
            t.packet = true;
            t.avg_s = 3;
            t.keep_s = 1800;
            t.m = m;
            t.cov.resize(R.size());
            for (size_t i = 0; i < R.size(); i++) t.cov[i] = kp::cf(static_cast<float>(R[i].real()), static_cast<float>(R[i].imag()));
            pending_.push_back(t);
        }
        for (const auto& L : s.lines) {
            if (L.cov.empty() || L.jn_db < -15) continue;
            kp::Talker t;
            t.id = L.id;
            t.label = (L.bw_hz <= 5 * FS / NF ? std::string("CW") : std::string("narrowband")) + fmt(" · J/N %+.0f dB", L.jn_db);
            t.start_s = a;
            t.end_s = e;
            t.packet = true;
            t.freq_hz = L.f_hz;
            t.bw_hz = L.bw_hz + 5000;
            t.avg_s = 3;
            t.keep_s = 1800;
            t.m = m;
            t.cov.resize(L.cov.size());
            for (size_t i = 0; i < L.cov.size(); i++)
                t.cov[i] = kp::cf(static_cast<float>(L.cov[i].real()), static_cast<float>(L.cov[i].imag()));
            pending_.push_back(t);
        }
    }
    // lines that matter (J/N > -8 dB, narrower than 30 kHz) are notched; kept 2 s after they were last seen
    for (const auto& L : s.lines) {
        if (L.jn_db < -8 || L.bw_hz > 30e3) continue;
        bool f = false;
        for (auto& h : held_)
            if (std::fabs(h.f - L.f_hz) < 2500) {
                h.f = 0.7 * h.f + 0.3 * L.f_hz;
                h.last = t_now_;
                f = true;
            }
        if (!f && held_.size() < 4) held_.push_back({L.f_hz, t_now_});
    }
    held_.erase(std::remove_if(held_.begin(), held_.end(), [&](const Held& h) { return t_now_ - h.last > 2; }), held_.end());
    // the line bins to watch next window
    line_bins_ = new_bins;
    if (line_bins_.size() > 8) line_bins_.resize(8);
    line_R_.assign(line_bins_.size(), std::vector<cd>(static_cast<size_t>(m * m), 0.0));
    // the plot: the spectrum over the floor, 512 points (max of pairs)
    plot_y_.resize(NF / 2);
    for (int i = 0; i < NF / 2; i++)
        plot_y_[static_cast<size_t>(i)] =
            static_cast<float>(db(std::max(ps[static_cast<size_t>(2 * i)], ps[static_cast<size_t>(2 * i + 1)]) / med));
    st_ = s;
    reset_window();
}

std::vector<std::pair<std::string, std::string>> Monitor::facts(int m) const {
    using namespace monitor_impl;
    std::vector<std::pair<std::string, std::string>> f;
    const Interference& s = st_;
    if (!s.valid) return f;
    std::string intf;
    if (s.kind.empty()) {
        intf = "none";
        // (BLIND_*: a step waiting for the searches - what is known, no more)
        if (std::isfinite(wait_db_))
            intf = fmt("band power up %.1f dB", wait_db_) +
                   (wait_lost_ ? " after every satellite was lost" : " with no satellite tracked before it") +
                   ": judged when the searches have had their time" +
                   fmt(" (%.0f", wait_s_) + fmt(" of %.0f s)", BLIND_S);
    } else {
        intf = s.kind + fmt(", J/N %+.1f dB", s.jn_db);
        if (s.dme_pairs) {
            char b[200];
            snprintf(b, sizeof b, " (DME/TACAN pulses: %c channel%s %s, ~%.0f pairs / s, up to %+.0f dB - aeronautical, not a jammer)",
                     s.dme_mode, s.dmes.size() > 1 ? "s" : "", dme_carriers(s).c_str(), s.dme_rate, s.dme_peak_db);
            intf += b;
        }
        if (s.saturated) intf += " - the receiver is SATURATED (lower the gain): the J/N is a lower bound";
        if (s.kind == "swept (chirp)" || s.kind == "pulsed") {
            intf += fmt(", every %.1f us", 1e6 / std::max(1.0, s.env_f_hz));
            if (s.kind == "swept (chirp)" && std::fabs(s.sweep_mhz_us) > 0.02) intf += fmt(" (sweep %.2f MHz/us)", s.sweep_mhz_us);
        }
        if (!s.lines.empty())
            intf += ", lines at " + [&] {
                std::string l;
                for (size_t i = 0; i < s.lines.size() && i < 4; i++) l += (i ? ", " : "") + fmt("%+.1f kHz", s.lines[i].f_hz / 1e3);
                return l;
            }();
        if (since_ >= 0) intf += fmt(" (for %.0f s)", t_now_ - since_);
    }
    f.push_back({"Interference", intf});
    std::string fl = fmt("band power %+.1f dB over the receiver's floor", s.power_db);
    // (the antennas it was measured on - the tracking tuner alone while blind on several tuners - and
    // none measurable said in words: "-99.0 dB J/N" read as a measurement in the Pi's blind frames)
    if (s.m >= 2) fl += s.coh_jn_db > -60 ? fmt(", coherent source %+.1f dB J/N", s.coh_jn_db) : std::string(", no coherent source");
    fl += fmt(", kurtosis %.2f", s.kurt);
    if (s.clip > 0.001) fl += fmt(", %.1f %% clipped", 100 * s.clip);
    f.push_back({"Noise floor", fl});
    (void)m;
    return f;
}

std::vector<double> Monitor::notch_freqs() const {
    std::vector<double> f;
    for (const auto& h : held_) f.push_back(h.f);
    return f;
}

std::vector<kp::Talker> Monitor::talkers() {
    std::vector<kp::Talker> t;
    t.swap(pending_);
    return t;
}

bool Monitor::plot_due() {
    if (plot_y_.empty() || t_now_ - last_plot_ < 2) return false;
    last_plot_ = t_now_;
    return true;
}

const Band* Monitor::band() const {
    if (!std::isfinite(rf_)) return nullptr;
    const Band* best = nullptr;
    for (const Band& b : bands())
        if (std::fabs(rf_ - b.centre_hz) < FS / 2 && (!best || std::fabs(rf_ - b.centre_hz) < std::fabs(rf_ - best->centre_hz))) best = &b;
    // (a GLONASS window off the G1 band's centre - windows 1, 3, 4 sit 1.7-3.4 MHz from it: G1
    // when an FDMA carrier k -7..+7 lies within 0.9 MHz)
    if (!best)
        for (int k = -7; k <= 7 && !best; k++)
            if (std::fabs(1602e6 + 562.5e3 * k - rf_) <= 0.9e6) best = band_by_key("G1");
    return best;
}

bool Monitor::glo_window(int* lo, int* hi) const {
    const Band* b = band();
    if (!b || std::string(b->key) != "G1") return false;
    *lo = 99;
    *hi = -99;
    for (int k = -7; k <= 7; k++)
        if (std::fabs(1602e6 + 562.5e3 * k - rf_) <= 0.9e6) {
            *lo = std::min(*lo, k);
            *hi = std::max(*hi, k);
        }
    return *lo <= *hi;
}

std::string Monitor::band_name() const {
    // (L1 - or not known - keeps the GPS receiver's texts; beside other systems it names them)
    if (!std::isfinite(rf_) || std::fabs(rf_ - L1_HZ) < FS / 2) return sys_label_.empty() ? "GPS band" : sys_label_ + " band";
    const Band* best = band();
    if (best && std::string(best->key) == "L5") return "NavIC L5 band";
    if (best && std::string(best->key) == "B1I") return "BeiDou B1I band";
    int lo, hi;
    if (glo_window(&lo, &hi)) {
        char b[64];
        snprintf(b, sizeof b, "GLONASS window k %+d..%+d", lo, hi);
        return b;
    }
    if (best && std::string(best->key) == "G1") return "GLONASS G1 band";
    return gnss::fmt("%.3f MHz band", rf_ / 1e6);
}

kp::Plot Monitor::plot() const {
    using namespace monitor_impl;
    kp::Plot p;
    p.title = band_name() + " spectrum (2.4 MHz around the VFO)";
    p.x_unit = "kHz";
    p.y_unit = "dB over the floor";
    p.x0 = -FS / 2 / 1e3;
    p.dx = 2 * FS / NF / 1e3;
    p.y = plot_y_;
    p.y_min = -6;
    p.threshold = LINE_DB;
    for (const auto& L : st_.lines) {
        kp::PlotMarker mk;
        mk.x = L.f_hz / 1e3;
        mk.label = L.bw_hz <= 5 * FS / NF ? "CW" : "NB";
        mk.talker = L.cov.empty() ? "" : L.id;
        p.markers.push_back(mk);
    }
    return p;
}

// every GLONASS window (decoder.cpp glo_band: 1-4) and auto named by its channels, the other
// bands by name
namespace {
bool band_selftest(std::string* why) {
    struct C {
        double rf;
        const char* want;
    };
    const C cs[] = {{1598.90625e6, "GLONASS window k -7..-4"}, {1601.15625e6, "GLONASS window k -3..+0"},
                    {1603.40625e6, "GLONASS window k +1..+4"}, {1605.09375e6, "GLONASS window k +4..+7"},
                    {1601.71875e6, "GLONASS window k -2..+1"}, {1561.098e6, "BeiDou B1I band"},
                    {1176.45e6, "NavIC L5 band"},          {1575.42e6, "GPS band"}};
    int bad = 0;
    std::string w;
    for (const C& c : cs) {
        Monitor m;
        m.set_rf(c.rf);
        const std::string n = m.band_name();
        if (n != c.want) {
            bad++;
            w += fmt(" %.3f MHz: ", c.rf / 1e6) + n;
        }
    }
    *why = "band names (4 GLONASS windows, auto, B1I, L5, L1): " + std::to_string(bad) + " wrong" + w;
    return bad == 0;
}
const SelftestReg st_monitor_band("monitor_band", band_selftest);
}  // namespace

}  // namespace gnss
