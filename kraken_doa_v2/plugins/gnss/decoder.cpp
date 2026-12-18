// GNSS decoder (every constellation's signals in the VFO's band) with a
// jamming / spoofing monitor.
//
// The VFO sits on 1575.42 MHz at 2.4 MHz (picking the decoder tunes it; the
// `band` option moves it to BeiDou B1I, GLONASS G1 or NavIC L5): the main
// lobes of every signal there (signals.hpp). receiver.cpp acquires every
// satellite of every signal whose code is registered, tracks them, hands
// each channel's data to its navigation decoder (navdec.hpp: GPS LNAV -
// ephemeris, clock, time, ionosphere / UTC); pvt.cpp solves position /
// velocity / time once a second (a receiver clock per system group).
//
// With every antenna (coherent mode, DoA on) each satellite's signal is
// de-spread on every antenna: its spatial covariance goes to kraken_doa as a
// talker packet ("separation by code" - the satellites are 20 dB below the
// noise, nothing of them shows in the raw samples), so each satellite gets a
// bearing on the 🗺 Map's 📡 DF panel - and its map point (the sub-satellite
// point) gives the DF panel the direction it should come from.
//
// monitor.cpp watches the band: in-band power against the receiver's own
// floor, the antennas' coherence (receiver noise is independent per antenna,
// a jammer isn't: its J/N without a learned floor), narrowband lines, swept
// (chirp) and pulsed jammers, the C/N0 of every satellite dropping together;
// a jammer becomes a talker with its own covariance (its bearing, its heat
// map while driving), and the array nulls it for the tracking (power
// inversion). Spoofing checks (spoof.cpp): satellites that share one spatial
// signature (a terrestrial transmitter sends every PRN from one direction),
// two signals of one PRN, a position far from the station's, satellites that
// should be below the horizon, Doppler that doesn't fit the position, time /
// clock jumps, pseudorange residuals, unusual or uniform C/N0, signal levels
// that rise and fall together, ephemeris changes without a new issue of data.
// Beside other systems (xsys.cpp): each system's time against the others' and the
// offsets they broadcast, each system's own position, the time at the station's
// location when there are too few satellites for a fix, a satellite's two signals
// against each other.

#include "array.hpp"
#include "kraken_plugin.hpp"
#include "linalg.hpp"
#include "monitor.hpp"
#include "nav_inav.hpp"
#include "pvt.hpp"
#include "receiver.hpp"
#include "signals.hpp"
#include "spoof.hpp"
#include "xsys.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>
#ifdef __linux__
#include <sched.h>
#endif

namespace {

using gnss::cf;

using gnss::fmt;

std::string fmt2(const char* f, double a, double b) {
    char s[128];
    snprintf(s, sizeof s, f, a, b);
    return s;
}

// GPS week + seconds of week -> "YYYY-MM-DD HH:MM:SS" (UTC, leap seconds off)
std::string gps_utc(int week, double tow, int leap) {
    const double unix_s = 315964800.0 + week * gnss::WEEK_S + tow - leap;
    const time_t t = static_cast<time_t>(std::floor(unix_s));
    struct tm tm {};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char b[64];
    strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", &tm);
    return b;
}

const char* state_name(const gnss::Channel& c) {
    if (c.st == gnss::ChState::PULL_IN) return "pull-in";
    if (!c.nav) return "tracking";
    return c.nav->state();
}

// what a system's navigation message calls its frames (the table's details)
const char* frame_word(gnss::Sys s) {
    switch (s) {
    case gnss::Sys::GAL: return "pages";
    case gnss::Sys::GLO: return "strings";
    case gnss::Sys::SBAS: return "messages";
    default: return "subframes";
    }
}

class GnssDecoder : public kp::Decoder {
public:
    explicit GnssDecoder(kp::Host& h) : Decoder(h) {
        sys_on_.fill(true);
        host.table_columns(COLS);
        host.table_keep(600);
        // GNSS_SELFTEST=1: the codes', orbits' and tables' self-tests (offline tests)
        if (getenv("GNSS_SELFTEST")) {
            std::vector<std::string> rep;
            const int fails = gnss::run_selftests(&rep);
            for (const auto& l : rep) fprintf(stderr, "selftest: %s\n", l.c_str());
            fprintf(stderr, "selftest: %d failed\n", fails);
        }
    }
    ~GnssDecoder() override {
        // GPS_PROFILE=1: where the time went (offline tests)
        if (getenv("GPS_PROFILE"))
{
            fprintf(stderr, "profile: monitor %.2f s, rings %.2f s, tracking %.2f s, acquisition %.2f s (%d searches)", cpu_mon_,
                    cpu_push_, rx_.cpu_track, rx_.cpu_acq, rx_.acq_stats.searched);
            for (int i = 0; i < gnss::NUM_SIG; i++)
                if (rx_.sig_s_tot[static_cast<size_t>(i)] > 0)
                    fprintf(stderr, " | %s %.1f ms per s (%.0f ch-s)", gnss::sig_def(static_cast<gnss::Sig>(i)).tag,
                            1000 * rx_.sig_cpu_tot[static_cast<size_t>(i)] / rx_.sig_s_tot[static_cast<size_t>(i)], rx_.sig_s_tot[static_cast<size_t>(i)]);
            fprintf(stderr, "\ngovernor: load peak %.2f, slots shed %d (from the fix %d), given back %d, starved cuts %d, ceilings learnt %d (now %d)\n", gov_peak_, gov_sheds_, gov_shed_fix_, gov_gives_, gov_cuts_, gov_relapses_, gov_ceil_);
        }
    }

    void reset() override {
        for (const auto& [k, r] : rows_) {
            host.table_remove(k);
            trace_remove(k);
            if (r.on_map) host.map_remove(k);
        }
        rows_.clear();
        if (fix_on_map_) host.map_remove("fix");
        fix_on_map_ = false;
        rx_.reset();
        mon_.reset();
        srch_t0_ = now();
        // (the input position starts again: so does the lateness's baseline)
        late_bins_.clear();
        late_s_ = 0;
        late_wall0_ = -1;
        pc_prev_t_ = -1;
        sky_t_ = -1e9;
        spoof_.reset();
        arr_.retuned();
        xc_.reset();
        have_fix_ = false;
        fixes_ = 0;
        last_out_ = -1e9;
        zen_hidden_.clear();
        host.table_columns(COLS);
        facts_done();   // (nothing sent this pass: every fact cleared)
        if (!signals_fact_.empty()) host.fact("Signals", "");
        signals_fact_.clear();
        host.spatial_remove("");
    }

    void option(const std::string& key, const std::string& value) override {
        rx_.ctx.opt[key] = value;   // (the modules' own options: navdec.hpp NavCtx::opt)
        const bool on = value != "0";
        static const std::pair<const char*, gnss::Sys> SYS_KEYS[] = {{"gps", gnss::Sys::GPS},  {"sbas", gnss::Sys::SBAS},
                                                                     {"gal", gnss::Sys::GAL},  {"bds", gnss::Sys::BDS},
                                                                     {"qzss", gnss::Sys::QZSS}, {"glo", gnss::Sys::GLO},
                                                                     {"irn", gnss::Sys::IRN}};
        for (const auto& [k, s] : SYS_KEYS)
            if (key == k) {
                sys_on_[static_cast<size_t>(s)] = value.empty() || on;
                return;
            }
        // GPS / QZSS L1C: a signal of satellites tracked on C/A anyway (their pilot, CNAV-2
        // as a cross-check) - its own switch, GPS / QZSS stay on
        if (key == "l1c") {
            const bool v = value.empty() || on;
            for (gnss::Sig s : {gnss::Sig::GPS_L1C, gnss::Sig::QZS_L1C}) rx_.sig_off[static_cast<size_t>(gnss::sig_index(s))] = !v;
            return;
        }
        if (key == "band") {
            const std::string b = value.empty() ? "auto" : value;
            if (b != band_) tune_new();
            band_ = b;
        } else if (key == "glo_window") {
            const std::string w = value.empty() ? "auto" : value;
            if (w != glo_window_) tune_new();
            glo_window_ = w;
        } else if (key == "anti_jam") anti_jam_ = value.empty() || on;
        else if (key == "pc_clock") pc_clock_ = value.empty() || on;
        else if (key == "osnma_cold_start") osnma_cold_ = value.empty() || on;
        else if (key == "sats_map") {
            sats_map_ = value.empty() || on;
            if (!sats_map_)
                for (auto& [k, r] : rows_)
                    if (r.on_map) {
                        host.map_remove(k);
                        r.on_map = false;
                    }
        } else if (key == "cpu") {
            const int c = value.empty() ? 1 : std::clamp(atoi(value.c_str()), 0, 2);
            gov_budget_ = c == 0 ? 700 : c == 1 ? 1500 : 5000;
            gov_ch_ = c == 0 ? 8 : c == 1 ? 12 : 16;
            rx_.acq_budget = gov_budget_ * gov_scale_;
            rx_.max_ch = std::min(gov_ch_, gov_ch_now_ > 0 ? gov_ch_now_ : gov_ch_);
        } else if (key == "zenith") {
            zen_opt_ = value.empty() || value == "auto" ? -1 : std::clamp(atoi(value.c_str()), 10, 90);
        } else if (key == "pos_tol") {
            spoof_.pos_tol_m = value.empty() ? 300 : std::clamp(atof(value.c_str()), 20.0, 1e6);
            xc_.pos_tol_m = spoof_.pos_tol_m;
        } else if (key == "osnma_root") {
            // other roots beside the compiled-in operational one: the engine rebuilt with them
            // (osnma itself is read from NavCtx::opt - kept across a reset, like the engine)
            gnss::inav::osnma_root_changed(rx_.ctx);
        }
    }

    void process(const kp::cf* x, size_t n) override {
        const kp::cf* p[1] = {x};
        run(p, 1, n);
    }
    void process_multi(const kp::cf* const* x, int m, size_t n) override { run(x, m, n); }
    // samples the host dropped (its pipe was full): the receiver's clock runs on over them and the
    // channels coast through (Receiver::gap; Receiver::gap_within is where the rest asks)
    void gap(uint64_t n) override { rx_.gap(n); }

private:
    const std::vector<std::string> COLS = {"Satellite", "State", "C/N0 dB-Hz", "Doppler Hz", "Az °", "El °",
                                           "Data", "Residual m", "Checks"};
    struct Row {
        bool on_map = false;
        double t_out = -1e9;
        std::string sat;   // its satellite's name
        std::string label;   // its first column (a second signal alone: "G28-L1C", as the events name it)
        bool tracked = false;   // its channel got past the pull-in
        double lost_t = -1;     // its channel ended then (the row says "lost"; -1: live)
    };
    // a row whose channel ended says "lost" this long, then goes (the page kept such a row for its
    // 10 min table_keep as it last was - the roof's G06 "tracking 0.1 dB-Hz", G04 "tracking 48.5" with
    // no data, G10 "pull-in" for 6 minutes, all lost then); a pull-in that never locked goes at once
    static constexpr double LOST_ROW_S = 30;
    gnss::Receiver rx_;
    gnss::Monitor mon_;
    // which tuners receive the sky (array.hpp): the monitor, the nulling, the signatures and the
    // bearings work on those
    gnss::ArrayRx arr_;
    gnss::Spoof spoof_;
    gnss::XCheck xc_;
    // the band holds more than GPS C/A + SBAS (the cross-system / cross-signal checks run;
    // with those two alone everything is the GPS receiver's)
    bool multi_ = false;
    std::vector<gnss::SpoofHint> xh_;
    std::map<std::string, Row> rows_;
    bool started_ = false;
    // GNSS_TEST_RETUNE=T:BAND:RF_HZ,... (offline tests - a recording can't be retuned): at input second
    // T what the page's band choice does live - the option, the host's retune (reset()), the new RF
    double rf_test_ = NAN;
    std::vector<std::tuple<double, std::string, double>> retunes_;
    bool retunes_read_ = false;
    void test_retune() {
        if (!retunes_read_) {
            retunes_read_ = true;
            if (const char* e = getenv("GNSS_TEST_RETUNE")) {
                std::stringstream ss(e);
                std::string it;
                while (std::getline(ss, it, ',')) {
                    double t = 0, f = 0;
                    char b[16] = {0};
                    if (sscanf(it.c_str(), "%lf:%15[^:]:%lf", &t, b, &f) == 3) retunes_.emplace_back(t, b, f);
                }
            }
        }
        if (retunes_.empty() || static_cast<double>(rx_.end()) / gnss::FS < std::get<0>(retunes_.front())) return;
        const auto [t, b, f] = retunes_.front();
        retunes_.erase(retunes_.begin());
        fprintf(stderr, "RETUNE %.1f %s %.0f\n", static_cast<double>(rx_.end()) / gnss::FS, b.c_str(), f);
        option("band", b);
        reset();
        rf_test_ = f;
    }
    bool anti_jam_ = true, pc_clock_ = true, sats_map_ = true, osnma_cold_ = false;
    // no DoA talker for a satellite above the zenith limit (zen_limit): kraken_doa's MUSIC on a
    // horizontal array would show a wrong bearing there (zenith option: -1 = auto)
    int zen_opt_ = -1;
    // satellites (keys) whose talker is held back -> when last tracked: one no longer tracked is
    // forgotten after ZEN_GRACE_S (near_zenith runs only for tracked ones: a satellite lost while
    // held back stayed listed for good; the grace keeps a brief loss from flapping)
    std::map<int, double> zen_hidden_;
    static constexpr double ZEN_GRACE_S = 10;
    std::array<bool, gnss::NUM_SYS> sys_on_{};
    std::string band_ = "auto";
    std::string glo_window_ = "auto";
    bool tune_asked_ = false;
    // a retune asked for, confirmed by the RF the samples then come at (kraken_doa may refuse one:
    // 2 s after the last, or deliver_tune - WireHost::tune can't tell): asked again every
    // TUNE_RETRY_S, TUNE_TRIES times in all, then reported
    static constexpr double TUNE_RETRY_S = 5;
    static constexpr int TUNE_TRIES = 3;
    double tune_to_ = NAN, tune_t_ = 0;
    int tune_tries_ = 0;
    void tune_new() {
        tune_asked_ = false;
        tune_to_ = NAN;
        tune_tries_ = 0;
    }
    std::string signals_fact_;   // the "Signals" fact last sent
    std::vector<std::pair<std::string, std::string>> osnma_facts_;   // the OSNMA facts (nav_inav.cpp)
    std::vector<std::vector<cf>> conj_;
    double last_out_ = -1e9, last_pvt_ = -1e9;
    bool have_fix_ = false, fix_on_map_ = false;
    gnss::Fix fix_;
    double fix_n_ = 0;   // the receive sample of fix_
    int fixes_ = 0;
    std::vector<gnss::Meas> meas_;
    int week_ = -1;
    double week_t_ = NAN;   // the GPS time week_ is the week of (the decoder's time reference; NAN = unknown)
    double cpu_mon_ = 0, cpu_push_ = 0;

    double now() const { return host.time(); }

    // a fact of outputs(): those sent there each pass and missing from the next (the OSNMA ones
    // when their condition ends / osnma is off, the monitor's, a fix's lost, the zenith one with
    // one antenna ...) are cleared - the host keeps a fact until it gets ""
    std::set<std::string> facts_sent_, facts_now_;
    // GNSS_FACT_TRACE=1 (offline tests): every change of the verdict facts on stderr, "FACT t key: value"
    const bool fact_trace_ = getenv("GNSS_FACT_TRACE") != nullptr;
    uint64_t gap_seen_at_ = 0;   // the latest input gap handed to spoof_ (its receiver sample)
    bool gap_seen_told_ = false;
    double sky_t_ = -1e9;               // the monitor's last sky() (C/N0 for its power step check)
    int search_again_n_ = 0;            // the monitor's searches_again() last acted on
    bool mon_one_ = false;              // the monitor fed the tracking tuner alone (MON_ONE_S)
    std::map<std::string, std::string> fact_last_;
    void fact(const std::string& k, const std::string& v) {
        // (the Fix row only while it has no fix: its texts then carry no coordinates)
        if (fact_trace_ && (k == "Jamming" || k == "Spoofing check" || k == "Interference" || k == "Anti-jam" || k == "CPU" ||
                            (k == "Fix" && v.rfind("none", 0) == 0))) {
            std::string& o = fact_last_[k];
            if (o != v) fprintf(stderr, "FACT %.1f %s: %s\n", now(), k.c_str(), v.c_str());
            o = v;
        }
        host.fact(k, v);
        if (v.empty()) facts_sent_.erase(k);
        else facts_now_.insert(k);
    }
    void facts_done() {
        for (const auto& k : facts_sent_)
            if (!facts_now_.count(k)) host.fact(k, "");
        facts_sent_.swap(facts_now_);
        facts_now_.clear();
    }

    // a second signal of a satellite (one that doesn't go into the fix - L1C beside C/A, QZSS L1S)
    // whose ranging signal is tracked too (else it stands for the satellite: its talker)
    bool beside_ranging(const gnss::Channel& c) const {
        if (c.def->in_pvt || c.sys() == gnss::Sys::SBAS) return false;
        for (const auto& o : rx_.ch)
            if (o.st != gnss::ChState::IDLE && o.key == c.key && o.def->in_pvt) return true;
        return false;
    }
    // the satellite's id: its name (= its talker and map point); a second signal beside its
    // ranging one with the signal's tag: G05-L1C (its own table row, no talker / map point)
    std::string chan_id(const gnss::Channel& c) const {
        const std::string id = gnss::sat_name(c.key);
        return beside_ranging(c) ? id + "-" + c.def->tag : id;
    }

    // GLONASS: one 2.4 MHz VFO holds 4 of the FDMA channels; these 4 windows cover
    // k -7..+7 (carriers +-281.25 / +-843.75 kHz from the centre; glo_window 1-4).
    // auto = the G1 band's window (k -2..+1)
    const gnss::Band* glo_band() const {
        static const gnss::Band W[4] = {{"G1", "GLONASS L1OF 1598.906 MHz (channels k = -7..-4)", 1598.90625e6},
                                        {"G1", "GLONASS L1OF 1601.156 MHz (channels k = -3..0)", 1601.15625e6},
                                        {"G1", "GLONASS L1OF 1603.406 MHz (channels k = +1..+4)", 1603.40625e6},
                                        {"G1", "GLONASS L1OF 1605.094 MHz (channels k = +4..+7)", 1605.09375e6}};
        const int w = atoi(glo_window_.c_str());
        return w >= 1 && w <= 4 ? &W[w - 1] : gnss::band_by_key("G1");
    }

    // band: auto = stay on the band the VFO is in (L1 when it is in none; on
    // GLONASS the window the VFO is on - glo_window is the G1 band's, the page
    // shows it only while Band is G1); else that band - asked for once per setting
    // (flarm / cells do the same), "Tuned" only once the samples come at that RF
    void band_tune(double rf) {
        if (!std::isfinite(rf) || (tune_asked_ && !std::isfinite(tune_to_))) return;
        const gnss::Band* want = nullptr;
        if (band_ == "auto") {
            const std::vector<gnss::Sig> in = gnss::sigs_in_band(rf);
            if (in.empty()) want = gnss::band_by_key("L1");
        } else if (const gnss::Band* b = band_ == "G1" ? glo_band() : gnss::band_by_key(band_)) {
            if (std::fabs(rf - b->centre_hz) > 1e3) want = b;
        }
        if (std::isfinite(tune_to_) && std::fabs(rf - tune_to_) <= 1e3) {
            host.event(fmt("Tuned to %.3f MHz", tune_to_ / 1e6), 30.0);
            tune_to_ = NAN;
            return;
        }
        if (!want) {
            tune_to_ = NAN;   // (the band reached another way: the user's retune)
            return;
        }
        if (!tune_asked_) {
            tune_asked_ = true;
            if (!host.tune(want->centre_hz)) return;   // (this host can't retune: an offline test)
            tune_to_ = want->centre_hz;
            tune_t_ = now();
            tune_tries_ = 1;
            host.event(fmt("Retune to %.3f MHz asked: ", want->centre_hz / 1e6) + want->name, 30.0);
        } else if (std::isfinite(tune_to_) && now() - tune_t_ >= TUNE_RETRY_S) {
            if (tune_tries_ < TUNE_TRIES) {
                tune_tries_++;
                tune_t_ = now();
                host.tune(tune_to_);
            } else {
                host.event(fmt("The receiver didn't retune to %.3f MHz", tune_to_ / 1e6) + fmt(" (asked %.0f times): still on ", tune_tries_) +
                               fmt("%.3f MHz", rf / 1e6),
                           0.0);
                tune_to_ = NAN;
            }
        }
    }

    // The panel's live state of the Systems chips and the GLONASS channels (kp::Host::option_state,
    // once per outputs() pass - the SDK sends only a change): a system the band in use carries no
    // signal of is "inactive" with a note naming its bands; a system switched on shows its tracked
    // satellites as the badge (the Satellites row's count; none at 0). Nothing while the RF carries no
    // supported signal and the plugin's own retune to its band is under way (picked on 1090 MHz with
    // Band = Auto: the first second's "every system inactive" would flash before the L1 states); an RF
    // that stays foreign (no retune pending: the one asked for is spent, refused or impossible) is
    // reported as it is - every system inactive. The states stay at kraken_doa across a RESET: a retune
    // shows the old band's until the new band's first pass. (glo_window has no run-time state: the
    // page shows it exactly while Band is G1 - its `when`)
    static constexpr std::pair<const char*, gnss::Sys> SYS_OPTS[] = {
        {"gps", gnss::Sys::GPS},   {"gal", gnss::Sys::GAL}, {"bds", gnss::Sys::BDS}, {"qzss", gnss::Sys::QZSS},
        {"sbas", gnss::Sys::SBAS}, {"irn", gnss::Sys::IRN}, {"glo", gnss::Sys::GLO}};
    // the systems with a supported signal at rf_hz
    static std::array<bool, gnss::NUM_SYS> systems_at(double rf_hz) {
        std::array<bool, gnss::NUM_SYS> on{};
        for (gnss::Sig s : gnss::sigs_in_band(rf_hz))
            if (gnss::code_available(s)) on[static_cast<size_t>(gnss::sig_def(s).sys)] = true;
        return on;
    }
    // "on the G1 band", "on the L1 and B1I bands": where a system can be received (the Band option's bands)
    static std::string sys_bands_note(gnss::Sys sys) {
        std::vector<std::string> b;
        for (const gnss::Band& band : gnss::bands())
            if (systems_at(band.centre_hz)[static_cast<size_t>(sys)]) b.push_back(band.key);
        if (b.empty()) return "";
        std::string t = b[0];
        for (size_t i = 1; i < b.size(); i++) t += (i + 1 == b.size() ? " and " : ", ") + b[i];
        return "on the " + t + (b.size() > 1 ? " bands" : " band");
    }
    void option_states(const std::array<int, gnss::NUM_SYS>& nsys) {
        const double rf = rx_.rf_hz();
        if (!std::isfinite(rf)) return;
        const std::array<bool, gnss::NUM_SYS> here = systems_at(rf);
        if (std::isfinite(tune_to_) && std::none_of(here.begin(), here.end(), [](bool b) { return b; })) return;
        for (const auto& [key, sys] : SYS_OPTS) {
            const size_t s = static_cast<size_t>(sys);
            kp::OptionState st;
            if (!here[s]) {
                st.state = "inactive";
                st.note = sys_bands_note(sys);
            } else if (sys_on_[s] && nsys[s] > 0) {
                st.badge = std::to_string(nsys[s]);
            }
            host.option_state(key, st);
        }
    }

    void run(const kp::cf* const* x0, int m, size_t n) {
        const double g0 = thread_cpu_s();
        const auto w0 = std::chrono::steady_clock::now();
        note_lateness();   // (before: a stall upstream is late from the first block after it)
        run_block(x0, m, n);
        note_lateness();
        govern(thread_cpu_s() - g0, std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count(),
               static_cast<double>(n) / gnss::FS);
    }

    // how late the decoder runs behind its input (the PC clock check: GPS time behind this PC by
    // up to that is the pipeline's): the wall clock minus the input's position (told gaps
    // counted), over its least in the last hour (10 s bins). An offline file runs ahead: 0
    std::deque<std::pair<double, double>> late_bins_;
    double late_s_ = 0, late_wall0_ = -1;
    double pc_prev_t_ = -1, pc_prev_gps_ = 0;   // the PC clock check's last fix (its time must advance)
    static double wall_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    void note_lateness() {
        const double wall = wall_s();
        if (late_wall0_ < 0) late_wall0_ = wall - static_cast<double>(rx_.end()) / gnss::FS;
        const double w = wall - static_cast<double>(rx_.end()) / gnss::FS;
        if (late_bins_.empty() || wall - late_bins_.back().first >= 10) late_bins_.push_back({wall, w});
        else late_bins_.back().second = std::min(late_bins_.back().second, w);
        while (wall - late_bins_.front().first > 3600) late_bins_.pop_front();
        double lo = w;
        for (const auto& b : late_bins_) lo = std::min(lo, b.second);
        late_s_ = w - lo;
    }
    // a common forward step of every signal's time (Spoof::lost_samples): its own inferred gap
    void lost_step(double t, double step_s) {
        std::vector<int> coast;
        unsigned groups = 0;
        for (const auto& c : rx_.ch)
            if (c.st == gnss::ChState::TRACK && static_cast<double>(c.ms()) > (now() - t + 3) * 1000) {
                coast.push_back(c.key);
                groups |= 1u << gnss::clock_group(c.sys());
            }
        if (spoof_.lost_samples(t, step_s, coast) && fact_trace_)
            fprintf(stderr, "LOST %.1f step %+.3f ms = %.0f samples\n", now(), step_s * 1e3, step_s * gnss::FS);
        lost_registered();
    }
    // ... registered (here or by Spoof's own first sign): the station time's re-anchor (xsys.cpp)
    void lost_registered() {
        double t = 0, step_s = 0;
        if (!spoof_.take_registered(&t, &step_s)) return;
        unsigned groups = 0;
        for (const auto& c : rx_.ch)
            if (c.st == gnss::ChState::TRACK && static_cast<double>(c.ms()) > (now() - t + 3) * 1000) groups |= 1u << gnss::clock_group(c.sys());
        xc_.lost_step(t, groups, step_s);
        if (fact_trace_) fprintf(stderr, "LOSTREG %.1f at %.1f\n", now(), t);
    }

    // ---- the CPU governor ----
    // The decoder must keep up with real time on the machine it runs on: a Pi 5 with five tuners
    // at cpu Normal averaged ~75 % of its core and its cold start / reacquisition peaks overran it -
    // the host then dropped samples (the pipe holds 1 s), every channel lost lock, and the searches
    // that followed overran it again (a mass loss every 1-3 minutes, no fix kept). The load: the
    // WALL time run() takes per second of input (0.5 s windows, smoothed) - its own CPU time when
    // the core is its own, more when it is preempted (the Pi's starvation test: 4 busy loops on 4
    // cores; its thread CPU time FELL then, a governor reading that saw 56 %) - and a gap the host
    // told of (Receiver::gap_within) = it fell behind.
    // Over GOV_HIGH it sheds, one step per window: the searches' budget (x0.6 down to 10 %), the
    // second signals (L1C / L1S slot, second-signal checks), the audit searches. Over GOV_TOP then,
    // one every 2 s: a channel NOT in the fix (the weakest), then the searches altogether, then a
    // satellite IN the fix - the one worth least to the HDOP per CPU second (Receiver::gov_trim:
    // a C/A satellite costs a quarter of a B1C one, a system's lone satellite is worth ~nothing),
    // down to GOV_MIN_CH. BEHIND (the load over real time, or a told gap in 2 s) it doesn't step:
    // every 2 s it cuts at once to what the machine really gave - searches to 10 %, no second
    // signals, no audit, and channels in that order until their measured costs bring the load to
    // GOV_FIT - so a starved receiver settles on the cheapest satellites that hold the fix.
    // Under GOV_LOW (no gap in 10 s) it gives back in the opposite order every 2 s - as many slots
    // as fit with the dearest signal's cost each GOV_ROOM under GOV_HIGH (the searches at least
    // GOV_REFILL meanwhile, to fill them; under GOV_FREE 3 s after the last gap, the searches at
    // once at Normal's full). GNSS_CPU_SCALE=X multiplies the load (a slower machine on a fast one,
    // with the offline host's --cpu-pace X); GNSS_GOV_CLOCK=cpu reads the thread's CPU time instead
    // of the wall (--cpu-pace on a busy host); GNSS_GOVERNOR=0: off.
    // CEILINGS it learns: a slot shed within GOV_RELAPSE_S of a give-back (and of the shed before)
    // says what that give-back gave doesn't hold - slots, the audit, the second signals or the
    // searches' share: give-backs of it stop where that one started (slots: one lower at each
    // relapse). Retried one step up GOV_RETRY_S on, all lifted at once when the machine's measured
    // cost per signal falls under GOV_CHEAPER of what it was (a starving neighbour gone). The
    // searches' floor / refill are Normal's work at every `cpu` level (gov_min_scale). Without these
    // High at a Pi's pace shed / gave back the same satellites all the time (44 slots in 600 s, 22
    // from the fix) and fixed worse than Normal.
    static constexpr double PROT_SLOW = 4;   // (the protection checks slowed x4 while shed - never off)
    static constexpr double GOV_WIN_S = 0.5, GOV_HIGH = 0.80, GOV_TOP = 0.90, GOV_LOW = 0.65, GOV_ROOM = 0.05, GOV_MIN_SCALE = 0.1,
                            GOV_FIT = 0.70, GOV_REFILL = 0.4, GOV_RELAPSE_S = 240, GOV_RETRY_S = 600, GOV_CHEAPER = 0.7,
                            GOV_FREE = 0.35, GOV_HOLD_S = 60, GOV_LAG_S = 0.25, GOV_GAPS_S = 4;
    static constexpr int GOV_PERSIST_N = 6;   // (no longer the discriminator: the backlog is)
    // (the backlog's limits; GNSS_GOV_BUF_S / GNSS_GOV_HORIZON_S override them for a field test)
    static double env_or(const char* n, double d) { const char* v = getenv(n); return v && atof(v) > 0 ? atof(v) : d; }
    const double GOV_BUF_S = env_or("GNSS_GOV_BUF_S", 0.8), GOV_HORIZON_S = env_or("GNSS_GOV_HORIZON_S", 1.0);
    static constexpr int GOV_DRAIN_N = 8;
    const int GOV_OVF_N = static_cast<int>(env_or("GNSS_GOV_OVF_N", 2));   // (windows in a row the backlog overflows before slots go)
    int gov_ovf_n_ = 0;
    std::array<double, gnss::NUM_SIG> adm_out_t_ = [] { std::array<double, gnss::NUM_SIG> a{}; a.fill(-1); return a; }();   // (kept out by admission since)
    std::array<double, gnss::NUM_SIG> adm_in_t_ = adm_out_t_;   // (admitted since)
    std::array<bool, gnss::NUM_SIG> adm_said_{};
    // the idle share of the CPUs this process may run on, since the last call (-1: unknown - not
    // Linux, or the first call): ~0 while other work fills every gap the decoder leaves (busy loops,
    // a throttled Pi's other services) - then a slot given back costs its CPU at the share the decoder
    // got in the overload, not at the low load measured after a deep cut (the CFS scheduler runs a
    // thread that sleeps a lot at once: four channels under four busy loops read "CPU 14 %")
    unsigned long long idle_prev_ = 0, total_prev_ = 0;
    double cpu_idle_frac() {
#ifdef __linux__
        cpu_set_t set;
        CPU_ZERO(&set);
        if (sched_getaffinity(0, sizeof(set), &set) != 0) return -1;
        FILE* f = fopen("/proc/stat", "r");
        if (!f) return -1;
        char line[512];
        unsigned long long idle = 0, total = 0;
        int n = 0;
        while (fgets(line, sizeof line, f)) {
            int c;
            unsigned long long v[8] = {};
            if (sscanf(line, "cpu%d %llu %llu %llu %llu %llu %llu %llu %llu", &c, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) != 9) continue;
            if (c < 0 || c >= CPU_SETSIZE || !CPU_ISSET(c, &set)) continue;
            idle += v[3] + v[4];
            for (unsigned long long x : v) total += x;
            n++;
        }
        fclose(f);
        if (n == 0) return -1;
        const double r = total_prev_ == 0 || total <= total_prev_ ? -1.0 : static_cast<double>(idle - idle_prev_) / static_cast<double>(total - total_prev_);
        idle_prev_ = idle;
        total_prev_ = total;
        return r;
#else
        return -1;
#endif
    }
    double gov_idle_ = -1, gov_idle_t_ = -1e9, gov_lc_ = 0, gov_rec_share_ = 0, gov_share_now_ = 1, gov_win_dt_ = 0, gov_mslope_ = 0, gov_cut_need_ = 1;
    static constexpr double GOV_IDLE_MIN = 0.05, GOV_IDLE_S = 2;
    static constexpr double GOV_FAST_IN_S = 0.15, GOV_FAST = 1.3;
    bool gov_fast_ = false, gov_fast_second_ = false;
    double gov_fast_scale_ = 1;
    double last_trk_t_ = -1e9;   // (a channel tracked last - no_fix_why)
    double srch_t0_ = -1;        // (the searches' start: the first pass, a band change - no_fix_why)
    static constexpr double NO_SAT_S = 30;
    static constexpr double MON_ONE_S = 10;   // (the monitor's BLIND_PRE_S: nothing tracked this long - mon_one_)
    double gov_l_now_ = 0, gov_l_prev_ = 0;   // (the last two windows' loads: a starved cut's measure)
    // the RECOVERY after a starved cut: given back one step at a time, each held GOV_REC_HOLD_S
    // (GOV_REC_FREE_S with the load under GOV_FREE) and only where its measured cost fits under
    // GOV_HIGH - GOV_ROOM: the searches at GOV_REC_SCALE first, then the slots - one, or a few with
    // the room for twice their cost -, the checks, the searches on, the second signals. A starved cut
    // within GOV_REC_FAIL_S of a give-back backs the next off: GOV_REC_WAIT0_S, x2 ... GOV_REC_MAX_S
    static constexpr double GOV_REC_HOLD_S = 3, GOV_REC_FREE_S = 2, GOV_REC_FAIL_S = 30, GOV_REC_WAIT0_S = 10, GOV_REC_MAX_S = 320,
                            GOV_REC_SCALE = 0.25, GOV_REC_FILL_S = 8;
    bool gov_rec_ = false, gov_rec_cont_ = false;
    double gov_rec_wait_ = GOV_REC_WAIT0_S, gov_rec_next_ = -1e9, gov_rec_give_t_ = -1e9, gov_rec_done_t_ = -1e9;
    int gov_rec_fails_ = 0;
    static constexpr double GOV_PROBE_S = 10;   // (the re-probe's period: one step back with the backlog calm)
    double gov_probe_t_ = -1e9;
    bool gov_probed_ = false;   // (a starved cut with no input lost: down to here in one step)
    static constexpr double GOV_NOTE_S = 5;
    double gov_red_t_ = -1;   // prot_note: the reduction began (s)
    int gov_spare_n_ = 0;
    static constexpr int GOV_MIN_CH = 5;
    static constexpr int GOV_SURPLUS_CH = 8;   // (High: fix satellites over this are surplus - shed before the protection checks)
    double gov_budget_ = 1500, gov_scale_ = 1, gov_cpu_ = 0, gov_wall_ = 0, gov_acq_ = 0, gov_in_ = 0, gov_load_ = -1, gov_up_t_ = -1e9,
           gov_cut_t_ = -1e9, gov_acq0_ = 0;
    uint64_t gov_cut_n_ = 0;   // the input position (Receiver::end) of the last starved cut
    int gov_ch_ = 12, gov_ch_now_ = 0;   // the option's slots; the governor's (0 = the option's)
    double gov_peak_ = 0;                // the highest smoothed load (the trace / the summary)
    struct GovWin {
        double t, l, a;   // (the window's end, its load, of it the searches' CPU per input s x gov_k_)
    };
    std::deque<GovWin> gov_wins_;   // the windows of the last ADMIT_PEAK_S
    static constexpr double ADMIT_PEAK_S = 20;
    int gov_sheds_ = 0, gov_gives_ = 0, gov_shed_fix_ = 0, gov_cuts_ = 0;   // slots taken / given back; from the fix; starved cuts
    // the learnt ceilings (slots: 0 none; searches' scale: 1 none; audit / second signals kept off) and
    // the last give-back: what it gave (GIVE_*), from where, when
    enum { GIVE_SLOTS, GIVE_AUDIT, GIVE_SECOND, GIVE_SCALE };
    int gov_ceil_ = 0, gov_give_kind_ = GIVE_SLOTS, gov_give_from_ = 0, gov_relapses_ = 0;
    double gov_ceil_scale_ = 1, gov_give_scale_ = 1;
    bool gov_ceil_audit_ = false, gov_ceil_second_ = false;
    double gov_ceil_t_ = -1e9, gov_ceil_wr_ = 1, gov_give_t_ = -1e9, gov_shed_t_ = -1e9;
    double gov_unit_ = 0, gov_units0_ = 0;
    int gov_held_ = 0;
    double gov_held_t_ = -1e9;
    double gov_backlog_ = 0, gov_slope_ = 0, gov_dmin_ = 1e300, gov_share_ = 1, gov_cpu_win_ = 0, gov_wall_win_ = 0;
    std::chrono::steady_clock::time_point gov_t0_{};
    double gov_lag_ = 0;   // the input waiting for the decoder (s), as the windows' loads add it up
    int gov_over_n_ = 0;   // windows in a row over real time
    std::deque<double> gov_gap_ts_;   // when the told gaps of the last GOV_GAPS_S came
    std::deque<std::pair<double, double>> gov_gap_s_;   // ... and their input seconds lost (the cut's measured shortfall)
    // a slot cut - and the second signals' shed - is for a shortfall that PERSISTS: measured over a
    // whole window that began with the searches already stopped (gov_stop_in_: the input's time they
    // stopped; -1: running) - one spike (a page client connecting, a search's own step) costs the
    // searches alone. ab183212 cut on the spike's own window: the Pi, settled and with no load,
    // released 7 of the fix's 13 at "needs 54 %" every 40-80 s; 0f2cb56c shed the second signals on a
    // primary signal's search step (the Pi: "E29 acquired", "CPU 99 %: searches 0 %, no L1C / L1S",
    // J02-L1S released - 6.5 second-signal releases per 10 minutes, no gap, nothing dropped)
    double gov_stop_in_ = -1, gov_win_in0_ = 0, gov_wgrow_ = 0;
    static constexpr double GOV_GROW = 0.03;
    static constexpr double GOV_ACQ_QUIET = 0.05;   // (the searches' CPU per input s of a window without them)
    static constexpr double GOV_BURST_S = 5.0;   // a calibration burst's re-convergence: no slot cut on the backlog      // s per s: the backlog growing (measured)
    static constexpr double GOV_CUT_MARGIN = 0.85;   // a cut to this of what the decoder kept up with
    uint64_t gov_gap_seen_ = 0;       // the last told gap counted (InputGap::at)   // the slots in use the last time a level stood GOV_HOLD_S with no shed / give-back   // the searches' CPU s per cost unit (0: not measured yet)
    std::array<double, gnss::NUM_SIG> gov_ceil_sig_{};   // the signals' costs when the ceilings were learnt
    bool gov_ceiled() const { return gov_ceil_ > 0 || gov_ceil_scale_ < 1 || gov_ceil_audit_ || gov_ceil_second_; }
    void gov_lift() {
        gov_ceil_ = 0;
        gov_ceil_scale_ = 1;
        gov_ceil_audit_ = gov_ceil_second_ = false;
    }
    // the searches' floor and refill: the same work at every `cpu` level (Normal's 10 % / 40 % - at
    // High 10 % of its 5000 FFT/s was a third of Normal's whole budget, and 4 slots less held)
    double gov_min_scale() const { return GOV_MIN_SCALE * std::min(1.0, 1500 / gov_budget_); }
    double gov_refill() const { return GOV_REFILL * std::min(1.0, 1500 / gov_budget_); }
    double gov_free_scale() const { return std::min(1.0, 1500 / gov_budget_); }   // (a free machine's jump: Normal's full)
    const double gov_k0_ = getenv("GNSS_CPU_SCALE") ? std::max(0.1, atof(getenv("GNSS_CPU_SCALE"))) : 1.0;
    double gov_k_ = gov_k0_;
    // GNSS_CPU_WINDOW=N@T0:T1 (a test, with the offline host's --pace-window N@T0:T1): from input
    // second T0 to T1 the CPU N times dearer still - a step overload (busy loops on the core) and its end
    double gov_kw_n_ = 1, gov_kw_t0_ = 0, gov_kw_t1_ = 0;
    bool gov_kw_read_ = false;
    const bool gov_on_ = !(getenv("GNSS_GOVERNOR") && std::string(getenv("GNSS_GOVERNOR")) == "0");
    static constexpr double GOV_OFFLINE = 1.05;
    double gov_rate_ = -1, gov_rin_ = 0, gov_rel_ = 0;
    std::chrono::steady_clock::time_point gov_w0_{};
    const bool gov_wallclk_ = !(getenv("GNSS_GOV_CLOCK") && std::string(getenv("GNSS_GOV_CLOCK")) == "cpu");
    std::string gov_said_, gov_rest_;
    double gov_log_t_ = -1e9;
    static double thread_cpu_s() {
        timespec ts;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return static_cast<double>(ts.tv_sec) + ts.tv_nsec * 1e-9;
    }
    // the HDOP each satellite of the fix is worth (HDOP without it - HDOP): Receiver::fix_worth
    void set_fix_worth() {
        rx_.fix_worth.clear();
        std::vector<const gnss::Meas*> u;
        for (const auto& q : meas_)
            if (q.used) u.push_back(&q);
        auto hdop = [&](size_t skip) {
            // the geometry's rows: east / north / up unit vector, a clock per group present
            int col[gnss::NUM_CLK];
            int nu = 3;
            for (int g = 0; g < gnss::NUM_CLK; g++) col[g] = -1;
            for (size_t i = 0; i < u.size(); i++)
                if (i != skip && col[gnss::clock_group(u[i]->sys)] < 0) col[gnss::clock_group(u[i]->sys)] = nu++;
            double N[3 + gnss::NUM_CLK][3 + gnss::NUM_CLK] = {};
            for (size_t i = 0; i < u.size(); i++) {
                if (i == skip) continue;
                const double el = u[i]->el * M_PI / 180, az = u[i]->az * M_PI / 180;
                double h[3 + gnss::NUM_CLK] = {};
                h[0] = -std::cos(el) * std::sin(az);
                h[1] = -std::cos(el) * std::cos(az);
                h[2] = -std::sin(el);
                h[col[gnss::clock_group(u[i]->sys)]] = 1;
                for (int p = 0; p < nu; p++)
                    for (int q = 0; q < nu; q++) N[p][q] += h[p] * h[q];
            }
            // Gauss-Jordan: the inverse's first two diagonal entries
            double A[3 + gnss::NUM_CLK][2 * (3 + gnss::NUM_CLK)] = {};
            for (int p = 0; p < nu; p++) {
                for (int q = 0; q < nu; q++) A[p][q] = N[p][q];
                A[p][nu + p] = 1;
            }
            for (int c = 0; c < nu; c++) {
                int pv = c;
                for (int r = c + 1; r < nu; r++)
                    if (std::fabs(A[r][c]) > std::fabs(A[pv][c])) pv = r;
                if (std::fabs(A[pv][c]) < 1e-9) return 1e3;   // (no fix without it)
                for (int q = 0; q < 2 * nu; q++) std::swap(A[c][q], A[pv][q]);
                const double d = A[c][c];
                for (int q = 0; q < 2 * nu; q++) A[c][q] /= d;
                for (int r = 0; r < nu; r++)
                    if (r != c && A[r][c] != 0) {
                        const double f = A[r][c];
                        for (int q = 0; q < 2 * nu; q++) A[r][q] -= f * A[c][q];
                    }
            }
            return std::sqrt(std::max(0.0, A[0][nu] + A[1][nu + 1]));
        };
        const double h0 = hdop(SIZE_MAX);
        for (size_t i = 0; i < u.size(); i++) rx_.fix_worth[u[i]->key] = std::max(0.0, hdop(i) - h0);
    }
    // the machine's cost per signal now over when the ceilings were learnt: each tracked signal's
    // measured cost over its own then (not the mix: shedding the dear ones isn't a cheaper machine),
    // x the wall's share over the CPU (a starved thread) now over then
    double gov_contention(double lw, double lc) const { return gov_wallclk_ ? std::max(1.0, lw / std::max(1e-9, lc)) : 1.0; }
    double gov_cost_ratio(double lw, double lc) const {
        double s = 0;
        int n = 0;
        for (const auto& c : rx_.ch) {
            const size_t i = static_cast<size_t>(gnss::sig_index(c.sig));
            if (c.st != gnss::ChState::IDLE && rx_.sig_cost[i] > 0 && gov_ceil_sig_[i] > 0) {
                s += rx_.sig_cost[i] / gov_ceil_sig_[i];
                n++;
            }
        }
        return (n ? s / n : 1.0) * gov_contention(lw, lc) / gov_ceil_wr_;
    }
    // a shed from `from` slots: after a give-back and a shed both within GOV_RELAPSE_S, what that
    // give-back gave doesn't hold - its ceiling is where it started (slots: and under `from`)
    void gov_shed_at(double t, int from, double wr) {
        // (not a starving neighbour's: the wall over the CPU 1.5x - what was given back held, the
        // machine was taken)
        if (t - gov_give_t_ < GOV_RELAPSE_S && t - gov_shed_t_ < GOV_RELAPSE_S && wr < 1.5) {
            std::string what;
            if (gov_give_kind_ == GIVE_SLOTS && gov_give_from_ > 0) {
                // (what held: a level that stood GOV_HOLD_S - a give-back right after a cut started
                // low, from what the cut left, and put High's ceiling at 6 - else one under `from`)
                // (a held level of the last GOV_RELAPSE_S only: High's start, 8 slots, became a ceiling at 220 s)
                const bool held = gov_held_ > 0 && t - gov_held_t_ < GOV_RELAPSE_S;
                const int c = std::max(GOV_MIN_CH, std::min(from - 1, held ? gov_held_ : from - 1));
                if (gov_ceil_ <= 0 || c < gov_ceil_) {
                    gov_ceil_ = c;
                    what = fmt("%.0f slots", c);
                }
            } else if (gov_give_kind_ == GIVE_SCALE && gov_give_scale_ < gov_ceil_scale_) {
                gov_ceil_scale_ = std::max(gov_min_scale(), gov_give_scale_);
                what = fmt("searches at %.0f %%", 100 * gov_ceil_scale_);
            } else if (gov_give_kind_ == GIVE_SECOND && !gov_ceil_second_) {
                gov_ceil_second_ = true;
                what = "no second signals";
            }
            if (!what.empty()) {
                gov_relapses_++;
                host.log("CPU: the receiver holds " + what + " here - given back no further" + fmt(" (retried in %.0f min)", GOV_RETRY_S / 60));
            }
            gov_ceil_t_ = t;
            gov_ceil_sig_ = rx_.sig_cost;
            gov_ceil_wr_ = wr;
        }
        gov_shed_t_ = t;
    }
    // the Spoofing check row while the governor slows the checks: what is reduced, in a user's words
    // (a busy machine checks slower - never a bare "no signs" while the checks that would see it
    // run at a fraction)
    std::string prot_note() {
        // (a reduction held GOV_NOTE_S: a cold start's first windows over 80 % - its searches' 6x
        // trimmed - are no "can't keep up"; gone at once when the reduction is)
        // (only a protection check that really runs slower: the searches' share and the slots are
        // the CPU row's - the Pi's Spoofing check row carried "reduced" in most frames of an hour)
        const bool red = rx_.prot_slow > 1;
        if (!red) gov_red_t_ = -1;
        else if (gov_red_t_ < 0) gov_red_t_ = now();
        if (!red || now() - gov_red_t_ < GOV_NOTE_S) return "";
        std::vector<std::string> r;
        r.push_back(fmt("second-signal checks every %.0f s", rx_.second_every_s()) + fmt(" instead of %.1f", rx_.second_every_s() / rx_.prot_slow));
        if (arr_.array()) r.push_back(fmt("satellites without a slot checked every %.0f s", rx_.audit_every_s()) + fmt(" instead of %.0f", rx_.audit_every_s() / rx_.prot_slow));
        std::string s = " (reduced: the CPU can't keep up - ";
        for (size_t i = 0; i < r.size(); i++) s += (i ? ", " : "") + r[i];
        return s + ")";
    }
    // the CPU row: the load and what the governor holds back, steady - the load moves only in
    // 10 % steps, the searches' share is the governor's own (25 %, not "30 %")
    // (the load's 10 % steps with hysteresis - a step shown once the load is 12 points past it -; a new STAGE -
    // full / searches cut / stopped, what is shed - shown at once, the numbers within one at most
    // every CPU_ROW_HOLD_S: the Pi's row changed 371 times in 20 minutes. Until 4c7336a1 a new text
    // waited until it had held CPU_ROW_HOLD_S unchanged, and under starvation - the load 85-103 %,
    // the searches 0 / 10 / 20 % - none ever did: the row said "about 50 % - the full receiver" for
    // 180 s of cuts to 5 slots). A stage that comes and goes - a spike's shed every window, given
    // back the next - would flicker so: the row changed 1-3 times a second on the Pi's L5 at 10-30 %
    // load. A deeper stage (anything more shed) shows at once; a lighter one once the receiver has not
    // been at (or deeper than) the SHOWN stage for CPU_ROW_HOLD_S - then the current one, whatever steps
    // it went through: 56eb2c96 restarted the hold at every step, and a starvation's staircase of
    // give-backs (8 slots, 11 slots, the searches at 25 % within 10 s) froze the Pi's row 29 s at
    // "5 of 12 slots". The numbers (the load, the searches' share within a stage) keep their own
    // CPU_ROW_HOLD_S rhythm and never wait for a stage)
    int cpu_row_load_ = -1, cpu_row_sc_ = 100;
    std::string cpu_row_shown_, cpu_row_stage_, cpu_row_rest_;
    double cpu_row_at_t_ = 0, cpu_row_num_t_ = 0;
    struct RowStage {
        int lvl = 0, slots = 0;   // (searches: 0 full, 1 cut, 2 stopped; the slots in use)
        bool sec = false, prot = false;
    } cpu_row_sh_;
    std::string cpu_row_wait_;      // (the admission's clause as shown)
    double cpu_row_wait_t_ = -1;    // (since when another one has stood)
    // what the governor HOLDS: each part as the lighter of the last two windows' closes - a one-window
    // dip (a told gap's spike, a search step's) is no stage: the Pi's row read "searches at 0 %; second
    // signals not tracked" 6-9 s after a band change while the stage line said "searches 100 %"
    struct GovHeld {
        int sc = 100, slots = 0;   // (the searches' share %, the slots)
        bool sec = false, prot = false, wait = false;   // (wait: a second signal kept out by the admission)
    } gov_win_prev_, row_held_;
    std::string adm_wait_names_;   // (the second signals the admission keeps out now, by tag)
    bool gov_win_any_ = false;
    static constexpr double CPU_ROW_HOLD_S = 5;
    // a governor that alternates faster than the row's hold - its searches stopped and given back
    // again and again (CPU_ROW_DROPS of them within CPU_ROW_DROPS_S) - is shown by what the searches
    // GOT over the last CPU_ROW_MIX_S: "searches for new satellites at about 30 %", the load the
    // same window's mean, in 10 % steps with CPU_ROW_MIX_HYST (the load CPU_ROW_MIX_LHYST) points of
    // hysteresis, the numbers at most every CPU_ROW_MIX_HOLD_S; "the full receiver" from
    // CPU_ROW_MIX_FULL (kept down to CPU_ROW_MIX_FULL - CPU_ROW_MIX_HYST); it stays while one stop
    // is left in CPU_ROW_DROPS_S. The Pi (k2, eeab5648): settled, the searches tripped their own spike
    // every 25-30 s and ramped back (19.4 stop lines per 10 min); blind, a stop every 2-4 s read
    // "searches at 0 %" in 113 of 121 frames at 18-25 % load. Replayed over those frames (every text
    // change counted): settled 10.4 -> 1.8 changes a minute, blind 10.5 -> 1.5 and "about 60 %" (the
    // stage lines' 1 s grid). Not while anything else is shed (slots, the second signals, the checks:
    // a starvation's own stage) nor once the searches have stayed stopped CPU_ROW_MIX_STOP_S (a held
    // stop shows)
    struct RowWin {
        double t, sc, l;
        bool drop;
    };
    std::deque<RowWin> row_win_;
    int row_win_lvl_ = 0, cpu_row_mix_sc_ = -1, cpu_row_mix_l_ = -1;
    static constexpr double CPU_ROW_DROPS_S = 60, CPU_ROW_MIX_S = 30, CPU_ROW_MIX_STOP_S = 10, CPU_ROW_MIX_HOLD_S = 15;
    static constexpr int CPU_ROW_DROPS = 2, CPU_ROW_MIX_HYST = 15, CPU_ROW_MIX_LHYST = 12, CPU_ROW_MIX_FULL = 95;
    // (12 points of hysteresis: with 8 a settled receiver's load number alone changed the row 2.5
    // times a minute at --cpu-pace 1.7 - 50 / 60 / 70 % with the searches' steps -, 0.9 with 12)
    static int step10(double v, int shown) {
        const double p = 100 * v;
        if (shown >= 0 && std::fabs(p - shown) < 12) return shown;
        return static_cast<int>(std::lround(p / 10)) * 10;
    }
    // the band's second signals (not ranging, not SBAS: L1C / L1S on L1), by their tags - "" on a band
    // with none (L5, G1: the Pi's L5 row said "second signals (L1C / L1S) not tracked")
    std::string second_names() const {
        std::string n;
        for (gnss::Sig sg : rx_.signals()) {
            const gnss::SigDef& d = gnss::sig_def(sg);
            if (d.in_pvt || d.sys == gnss::Sys::SBAS) continue;
            const std::string tg = d.tag;
            if (("/ " + n + " /").find("/ " + tg + " /") == std::string::npos) n += (n.empty() ? "" : " / ") + tg;
        }
        return n;
    }
    std::string cpu_fact() {
        if (!gov_on_ || !host.realtime() || gov_load_ < 0 || !gov_win_any_) return "";
        std::string rest;
        // (kept off by a ceiling - came back and were shed again -: the machine's state, said as one -
        // the Pi at cpu Normal never tracked an L1C pair in 20 minutes, it read as a side effect)
        const std::string sn = second_names();
        const bool sec = row_held_.sec && !sn.empty();
        if (sec && gov_ceil_second_) rest += "; second signals (" + sn + fmt(") off: this machine can't hold them (tried again every %.0f min)", GOV_RETRY_S / 60);
        else if (sec) rest += "; second signals (" + sn + ") not tracked";
        // (kept out by the admission - no CPU room for one more -: not "the full receiver"; no stage of
        // the governor's - the admission's 20 s peak crosses the room often: a clause of its own, changed
        // once the new one has held CPU_ROW_HOLD_S, gone once it has been gone ADMIT_PEAK_S - with it in the
        // stage the row changed 7 times a minute at --cpu-pace 1.7, with a 5 s hold either way 6)
        const double t = now();
        {
            std::string wc;
            // (only while NONE is tracked: one tracked and the others taking turns is the design's
            // normal state - the Pi's row carried "no CPU room for more second signals" in every frame)
            if (!sec && row_held_.wait && !adm_wait_names_.empty() && !sn.empty() && !second_tracked())
                wc = "; second signals (" + adm_wait_names_ + ") waiting for CPU room";
            if (sec) cpu_row_wait_ = "", cpu_row_wait_t_ = -1;
            else if (wc == cpu_row_wait_) cpu_row_wait_t_ = -1;
            else if (cpu_row_wait_t_ < 0) cpu_row_wait_t_ = t;
            else if (t - cpu_row_wait_t_ >= (wc.empty() ? ADMIT_PEAK_S : CPU_ROW_HOLD_S)) cpu_row_wait_ = wc, cpu_row_wait_t_ = -1;
        }
        if (row_held_.slots < gov_ch_) rest += "; " + std::to_string(row_held_.slots) + " of " + std::to_string(gov_ch_) + " slots";
        if (row_held_.prot) rest += "; protection checks slowed (the Spoofing check row)";
        int ld = step10(gov_load_, cpu_row_load_);
        // (the share the governor holds, not 10 % steps: its 25 % read "at 30 %" on the Pi)
        int sc = row_held_.sc;
        bool mix = false;
        {
            int drops = 0, stop_n = 0, n = 0;
            double ssum = 0, lsum = 0;
            bool held_stop = true;
            for (auto it = row_win_.rbegin(); it != row_win_.rend(); ++it) {
                drops += it->drop;
                if (t - it->t <= CPU_ROW_MIX_STOP_S) {
                    stop_n++;
                    if (it->sc > 0) held_stop = false;
                }
                if (t - it->t <= CPU_ROW_MIX_S) ssum += it->sc, lsum += it->l, n++;
            }
            mix = (drops >= CPU_ROW_DROPS || (cpu_row_mix_sc_ >= 0 && drops >= 1)) && n > 0 && !(held_stop && stop_n > 0) &&
                  row_held_.slots >= gov_ch_ && !sec && !row_held_.prot;
            if (mix) {
                const double a = ssum / n;
                int m = cpu_row_mix_sc_;
                if (a >= CPU_ROW_MIX_FULL || (m >= 100 && a >= CPU_ROW_MIX_FULL - CPU_ROW_MIX_HYST)) m = 100;
                else if (m < 0 || m >= 100 || std::fabs(a - m) >= CPU_ROW_MIX_HYST) m = std::clamp(static_cast<int>(std::lround(a / 10)) * 10, 10, 90);
                cpu_row_mix_sc_ = m;
                sc = m;
                const double v = 100 * lsum / n;
                const int ref = cpu_row_mix_l_ >= 0 ? cpu_row_mix_l_ : cpu_row_load_;
                if (ref < 0 || std::fabs(v - ref) >= CPU_ROW_MIX_LHYST) cpu_row_mix_l_ = static_cast<int>(std::lround(v / 10)) * 10;
                else cpu_row_mix_l_ = ref;
                ld = cpu_row_mix_l_;
            } else {
                cpu_row_mix_sc_ = cpu_row_mix_l_ = -1;
            }
        }
        const std::string stage = (sc >= 100 ? "full" : mix ? "mixed" : sc <= 0 ? "stopped" : "cut") + rest;
        RowStage rs;
        rs.lvl = sc >= 100 ? 0 : sc > 0 || mix ? 1 : 2;
        rs.slots = row_held_.slots;
        rs.sec = sec;
        rs.prot = row_held_.prot;
        const RowStage& sh = cpu_row_sh_;
        const bool deeper = rs.lvl > sh.lvl || rs.slots < sh.slots || (rs.sec && !sh.sec) || (rs.prot && !sh.prot);
        const bool lighter = rs.lvl < sh.lvl || rs.slots > sh.slots || (!rs.sec && sh.sec) || (!rs.prot && sh.prot);
        // (a new text of the same depth - the ceiling's note - shows at once too)
        bool adopt = cpu_row_shown_.empty() || deeper || (stage != cpu_row_stage_ && !lighter);
        if (!adopt && !lighter) cpu_row_at_t_ = t;
        if (!adopt && lighter && t - cpu_row_at_t_ >= CPU_ROW_HOLD_S) adopt = true;
        if (adopt) {
            cpu_row_stage_ = stage;
            cpu_row_sh_ = rs;
            cpu_row_rest_ = rest;
            cpu_row_sc_ = sc;
            cpu_row_load_ = ld;
            cpu_row_at_t_ = cpu_row_num_t_ = t;
        } else if (t - cpu_row_num_t_ >= (cpu_row_stage_.rfind("mixed", 0) == 0 ? CPU_ROW_MIX_HOLD_S : CPU_ROW_HOLD_S)) {
            cpu_row_load_ = ld;
            if (stage == cpu_row_stage_) cpu_row_sc_ = sc;
            cpu_row_num_t_ = t;
        }
        std::string s = fmt("about %.0f %% of real time", static_cast<double>(cpu_row_load_));
        const std::string rest_all = cpu_row_wait_ + cpu_row_rest_;
        if (cpu_row_sc_ < 100 || !rest_all.empty())
            s += cpu_row_sc_ < 100 ? fmt(cpu_row_stage_.rfind("mixed", 0) == 0 ? "; searches for new satellites at about %.0f %%" : "; searches for new satellites at %.0f %%",
                                         static_cast<double>(cpu_row_sc_))
                                   : std::string("; searches in full");
        else s += " - the full receiver";
        cpu_row_shown_ = s + rest_all;
        return cpu_row_shown_;
    }
    void gov_gave(int kind, double t, int from) {
        gov_give_kind_ = kind;
        gov_give_from_ = from;
        gov_give_scale_ = gov_scale_;
        gov_give_t_ = t;
        if (kind == GIVE_SECOND) gov_sec_give_t_ = t, gov_sec_back_t_ = -1;
    }
    // the second signals given back (gov_sec_give_t_) are BACK once one is tracked again
    // (gov_sec_back_t_: when); a shed within GOV_RELAPSE_S of that give-back counts as their relapse -
    // a ceiling - only once they were held GOV_SEC_HELD_S from then, whatever was given back between
    // (the searches): the cold start's own give-back and shed 3 s apart (High's cold order sheds them
    // first, its searches spiking) learnt a 10-minute ceiling at 11 s offline, none tracked between
    double gov_sec_give_t_ = -1e9, gov_sec_back_t_ = -1;
    // a second signal started into a window over real time: released first, the admission held
    // GOV_SEC_NEW_HOLD_S; one is young for GOV_SEC_YOUNG_MS (its search, its pull-in)
    double gov_sec_hold_until_ = -1e9;
    static constexpr double GOV_SEC_NEW_HOLD_S = 60, GOV_SEC_YOUNG_MS = gnss::SEC_YOUNG_MS;
    static constexpr double GOV_SEC_HELD_S = 10;
    bool second_tracked() const {
        for (const auto& c : rx_.ch)
            if (c.st != gnss::ChState::IDLE && !c.def->in_pvt && c.def->sys != gnss::Sys::SBAS) return true;
        return false;
    }
    void govern(double cpu, double wall, double in) {
        if (!gov_kw_read_) {
            gov_kw_read_ = true;
            if (const char* e = getenv("GNSS_CPU_WINDOW")) sscanf(e, "%lf@%lf:%lf", &gov_kw_n_, &gov_kw_t0_, &gov_kw_t1_);
        }
        {
            const double ts = static_cast<double>(rx_.end()) / gnss::FS;
            gov_k_ = gov_k0_ * (ts >= gov_kw_t0_ && ts < gov_kw_t1_ ? gov_kw_n_ : 1.0);
        }
        gov_cpu_ += cpu;
        gov_wall_ += wall;
        gov_in_ += in;
        // a STEP's first sign, inside the window: its first GOV_FAST_IN_S of input over GOV_FAST x real
        // time - the searches stop at once, before the backlog's level shows it: four busy loops on a
        // hot Pi overflowed the 1 s pipe in the first 10-20 s of the step on both f68d3719 and
        // bdbddfec. At the window's end they come back unless it is behind (a stall - a page client
        // connecting - costs them half a second). The second signals stay: a search's own last step
        // trips it (an L1C search: 0.4-0.55 s of CPU per input s in its window), and shed here they
        // released the L1C channel that search had just found - the Pi's G13-L1C was acquired and
        // released in the same second, searched again 22 s later, and again, 50 times in 21 minutes:
        // the governor's own cycle. They go when a whole window with the searches stopped is still short
        // (stopped_win: a step's next window), with the slots' first cut)
        if (!gov_fast_ && gov_load_ >= 0 && gov_in_ >= GOV_FAST_IN_S && gov_scale_ > 0 && gov_on_ && host.realtime()) {
            const double lf = gov_k_ * (gov_wallclk_ ? std::max(gov_cpu_, gov_wall_) : gov_cpu_) / gov_in_;
            if (lf > GOV_FAST) {
                gov_fast_ = true;
                gov_fast_scale_ = gov_scale_;
                gov_fast_second_ = rx_.shed_second;
                gov_scale_ = 0;
                rx_.acq_budget = 0;
                if (gov_stop_in_ < 0) gov_stop_in_ = static_cast<double>(rx_.end()) / gnss::FS;
                if (fact_trace_) fprintf(stderr, "GOVFAST %.2f lf %.2f\n", now(), lf);
            }
        }
        // (a window: GOV_WIN_S of input - one bounded by the wall clock read a stall's first block,
        // 1.5 s for 0.05 s of input, as a load of 30: every page connect cut to the fix's minimum)
        if (gov_in_ < GOV_WIN_S) return;
        const double lc = gov_cpu_ / gov_in_;                      // this thread's CPU s per input s
        const double lw = std::max(gov_cpu_, gov_wall_) / gov_in_;   // ... and wall s
        const double acq = (rx_.cpu_acq - gov_acq0_) / gov_in_;      // of it the searches'
        // the searches' CPU per cost unit (FFT) - the machine's, the same on every band: what a band
        // change's cold start may take (cold_x below)
        const double du = rx_.acq_units - gov_units0_;
        if (du > 50 && acq > 0) gov_unit_ = gov_unit_ > 0 ? 0.8 * gov_unit_ + 0.2 * acq * gov_in_ / du : acq * gov_in_ / du;
        gov_acq0_ = rx_.cpu_acq;
        gov_units0_ = rx_.acq_units;
        const double l = gov_k_ * (gov_wallclk_ ? lw : lc);
        // the input's rate over the wall's, smoothed over ~30 s: live input comes at 1.00, + at most the
        // pipe's 1 s backlog drained = 1.03; over GOV_OFFLINE only a test whose input is paced by another
        // clock - the offline host's --cpu-pace (the plugin's CPU clock) or --realtime X > 1 - which the
        // backlog rules below must not read as live (whether to govern at all is Host::realtime's)
        const auto wn = std::chrono::steady_clock::now();
        if (gov_w0_ != std::chrono::steady_clock::time_point{}) {
            const double el = std::chrono::duration<double>(wn - gov_w0_).count();
            // (the input's sum over the wall's, each smoothed - not the windows' rates smoothed: a
            // window's input is fixed and its wall time jitters, and the mean of in / el reads high by
            // the jitter (Jensen) - a live decoder that stalls and then drains its pipe in bursts read
            // 1.05-1.07 with no gap at all; the first window weighs as any other)
            gov_rin_ = 0.983 * gov_rin_ + 0.017 * gov_in_;
            gov_rel_ = 0.983 * gov_rel_ + 0.017 * el;
            gov_rate_ = gov_rin_ / std::max(1e-6, gov_rel_);
            gov_win_dt_ = el;
        }
        gov_w0_ = wn;
        {
            const double ws = std::chrono::duration<double>(wn.time_since_epoch()).count();
            if (ws - gov_idle_t_ >= GOV_IDLE_S) {
                gov_idle_ = cpu_idle_frac();
                gov_idle_t_ = ws;
            }
        }
        gov_lc_ = 0.7 * gov_lc_ + 0.3 * lc;
        const double in_s = gov_in_;
        const double in_now = static_cast<double>(rx_.end()) / gnss::FS;
        // (this window measured with the searches stopped all along)
        const bool stopped_win = gov_stop_in_ >= 0 && gov_stop_in_ <= gov_win_in0_ + 1e-6;
        gov_win_in0_ = in_now;
        gov_cpu_win_ = gov_cpu_;
        gov_wall_win_ = gov_wall_;
        gov_cpu_ = gov_wall_ = gov_in_ = 0;
        gov_l_prev_ = gov_l_now_;
        gov_l_now_ = l;
        gov_load_ = gov_load_ < 0 ? l : 0.7 * gov_load_ + 0.3 * l;
        {
            const double tw = now();
            gov_wins_.push_back({tw, l, gov_k_ * acq});
            while (!gov_wins_.empty() && tw - gov_wins_.front().t > ADMIT_PEAK_S) gov_wins_.pop_front();
        }
        // the input waiting (s): what the windows over real time added, what those under it worked off
        gov_lag_ = std::max(0.0, gov_lag_ + (l - 1) * in_s);
        gov_over_n_ = l > 1 ? gov_over_n_ + 1 : 0;
        // the BACKLOG: live (input at the wall clock's rate), the wall clock since the start minus the
        // input's position (told gaps included: what was dropped waits no more), over its least - the
        // buffers' fill; else (an offline test) the windows' sum. Its slope (s per wall s, smoothed):
        // a page client's 1.5 s builds a little that drains, four busy loops build it steadily
        {
            const double el = std::chrono::duration<double>(wn - gov_t0_).count();
            if (gov_t0_ == std::chrono::steady_clock::time_point{}) gov_t0_ = wn;
            const double d = el - static_cast<double>(rx_.end()) / gnss::FS;
            gov_dmin_ = std::min(gov_dmin_, d);
            // (live: the wall clock governs and the input comes at its rate; a test on the thread's
            // CPU clock - GNSS_GOV_CLOCK=cpu, an emulated machine - or a source slower than real
            // time: the windows' sum - a generator feeding a fifo slowly read as a backlog that held
            // the searches at 10 % for 90 s)
            const bool live = gov_wallclk_ && gov_rate_ > 0 && gov_rate_ < GOV_OFFLINE;
            // (with CPU to spare for GOV_DRAIN_N windows a real backlog has drained: what remains is
            // the source's own delay - a stall upstream -, not the decoder's)
            gov_spare_n_ = gov_slope_ < -0.3 ? gov_spare_n_ + 1 : 0;
            if (gov_spare_n_ >= GOV_DRAIN_N) gov_dmin_ = d;
            const double b = live ? d - gov_dmin_ : gov_lag_;
            // the slope it heads for: this window's CPU per input second over the CPU share the
            // thread gets (its CPU over the wall clock, smoothed by WINDOWS: a stall of 1.5 s - a
            // page client connecting - closes one window, four busy loops close every one), - 1
            const double share = gov_wallclk_ && gov_wall_win_ > 1e-6 ? std::min(1.0, gov_cpu_win_ / gov_wall_win_) : 1.0;
            gov_share_ = 0.7 * gov_share_ + 0.3 * share;
            // (after a fast stop this window's share, not the smoothed one: the step's, at once)
            // (this window's share when lower: the smoothed one lagged a step by seconds - the backlog
            // overflowed while the slope read -0.07; a stall's window is one, GOV_OVF_N wants two)
            gov_slope_ = gov_k_ * lc / std::max(0.05, std::min(share, gov_share_)) - 1;
            // and the backlog's own growth (s per wall s, two windows, none across a told gap: what is
            // dropped waits no more): the model misses the decoder's time outside its calls - the host's
            // reading, the scheduler's latency -, a backlog grew 0.4 s per s while it read -0.05
            // (this window's own growth - gov_wgrow_, the cut's measure: what the window measured with
            // the searches stopped, not a smoothing that still holds the spike's)
            gov_wgrow_ = 0;
            if (live && gov_win_dt_ > 0.05 && !rx_.gap_within(1.0)) {
                gov_wgrow_ = (b - gov_backlog_) / gov_win_dt_;
                if (b >= gov_backlog_ - 0.05) {
                    gov_mslope_ = 0.5 * gov_mslope_ + 0.5 * gov_wgrow_;
                    gov_slope_ = std::max(gov_slope_, gov_mslope_);
                } else {
                    gov_mslope_ = 0;
                }
            } else {
                gov_mslope_ = 0;
            }
            gov_share_now_ = share;
            gov_backlog_ = b;
        }
        gov_peak_ = std::max(gov_peak_, gov_load_);
        // (a file read at full speed - no --realtime / --cpu-pace -: nothing to keep up with, not governed.
        // The host says so (Host::realtime); the input's rate over the wall's said it too until ce3f769c -
        // a live decoder that stalls and drains its pipe in bursts read as faster than real time, and the
        // governor stood down: the Pi, cold start, no load, 15 told gaps in 30 s (5.7 s of input dropped)
        // with no word from it, then "needs 155 %" and three satellites from the fix at once)
        if (!gov_on_ || !host.realtime()) return;
        const double t = now();
        gnss::Receiver::InputGap g;
        // (a gap the host told of since the last cut - one before it is what that cut answered - or
        // the load over real time, smoothed and in this window: not one heavy window, not the past)
        const bool gap_new = rx_.gap_within(2.0, &g) && g.told && g.at > gov_cut_n_;
        // PERSISTENTLY behind - GOV_PERSIST_N windows in a row over real time, or a told gap with the
        // overload still on - costs slots; a spike only what costs no fix (searches, second signals,
        // audit): a page client connecting preempts the plugin for a second or two - the pipe's 1 s
        // takes it - and the cut to 5 slots held the Pi's fix at 5 satellites ~25 s, three times
        // (told gaps: two within GOV_GAPS_S - the pipe overflowing again, not once)
        if (gap_new && g.at > gov_gap_seen_) {
            gov_gap_seen_ = g.at;
            gov_gap_ts_.push_back(t);
            gov_gap_s_.push_back({t, static_cast<double>(g.n) / gnss::FS});
        }
        while (!gov_gap_ts_.empty() && t - gov_gap_ts_.front() > GOV_GAPS_S) gov_gap_ts_.pop_front();
        while (!gov_gap_s_.empty() && t - gov_gap_s_.front().first > GOV_GAPS_S) gov_gap_s_.pop_front();
        double lost_rate = 0;   // input s lost per s lately (told gaps)
        for (const auto& q : gov_gap_s_) lost_rate += q.second / GOV_GAPS_S;
        // slots go when the backlog will overflow the buffers before it drains: its level + slope over
        // GOV_HORIZON_S past GOV_BUF_S (four busy loops: within 1-2 s; GOV_PERSIST_N windows in a row
        // over real time waited 6 windows - the Pi's pipe overflowed 67 times first), or told gaps
        // twice in GOV_GAPS_S; a spike - its backlog small, or draining - costs no slot
        // (in GOV_OVF_N windows in a row: the Pi's decoder 0.5 s behind its input for one window - a
        // stall, a dear L1C just found - read as an overflow and cut to 5 slots, seven satellites,
        // six of the fix's 13; the next window had drained it. A stall is the searches' to pay, a
        // starvation overflows window after window)
        const bool overflow = gov_slope_ > 0 && gov_backlog_ > GOV_LAG_S && gov_backlog_ + gov_slope_ * GOV_HORIZON_S > GOV_BUF_S;
        gov_ovf_n_ = overflow ? gov_ovf_n_ + 1 : 0;
        // (a window that began with the fast stop and still overflows: the step, not a stall - the cut
        // at once, not a window later: the pipe overflowed 1.5 s into the step meanwhile)
        // (or with the fast stop's window over real time and the backlog growing at this window's
        // share - the backlog's level read 0.05 s 3 s into the step, the pipe had overflowed twice)
        // PERSISTS: a whole window with the searches and the second signals stopped, the backlog
        // MEASURED still growing and the input at risk (past GOV_LAG_S, overflowing within the
        // horizon), or told gaps twice in GOV_GAPS_S after they stopped - never on the model's slope
        // alone, never while it drains (the need under real time)
        const double grow = gap_new ? std::max(gov_wgrow_, lost_rate) : gov_wgrow_;   // (a told gap in this window: its loss)
        // (a calibration burst in the last GOV_BURST_S of input: every channel re-converges at once -
        // wider loops, the side-peak sums, the searches of what it cost - a transient over real time
        // for a second or two, no shortfall; the Pi on ab183212, settled with no load, cut to the
        // floor ~2 s after each of its 5-minute bursts. Only input lost - the pipe overflowing twice -
        // costs slots then)
        const bool burst = rx_.cal_within(GOV_BURST_S) && !gap_new;
        // (the slots only with no second signal left - they go first, a newcomer before them: the Pi's
        // J02-L1C acquired into a search spike, the pipe overflowed, the cut took 7 of the fix's 13 in
        // one go and kept the L1C's turn; a second signal never costs a ranging satellite)
        const bool sec_left = second_tracked();
        const bool persist = stopped_win && !sec_left && grow > GOV_GROW &&
                             ((!burst && gov_backlog_ > GOV_LAG_S && gov_backlog_ + grow * GOV_HORIZON_S > GOV_BUF_S) || (gap_new && gov_gap_ts_.size() >= 2));
        (void)overflow;
        if (fact_trace_)
            fprintf(stderr, "GOVW %.2f l %.2f lc %.3f share %.2f/%.2f backlog %.2f slope %.2f/%.2f ovf %d fast %d idle %.2f acq %.3f scale %.2f sec %d\n", now(), l, lc,
                    gov_share_now_, gov_share_, gov_backlog_, gov_slope_, gov_mslope_, gov_ovf_n_, gov_fast_ ? 1 : 0, gov_idle_, gov_k_ * acq, gov_scale_,
                    rx_.shed_second ? 1 : 0);
        const bool behind = persist || gap_new || (gov_load_ > 1.0 && l > 1.0) || gov_lag_ > GOV_LAG_S || (gov_backlog_ > GOV_LAG_S && gov_slope_ > 0);
        if (gov_fast_) {   // (the fast stop's window closed: not behind - a stall - gives it back)
            gov_fast_ = false;
            if (!behind) {
                gov_scale_ = std::max(gov_scale_, gov_fast_scale_);
                rx_.shed_second = rx_.shed_second && gov_fast_second_;
            }
        }
        int& chn = gov_ch_now_;
        if (chn <= 0) chn = gov_ch_;
        // calm: the backlog at its minimum and not growing, no input lost lately (the re-probe's)
        const bool calm = gov_backlog_ < GOV_LAG_S && gov_slope_ <= 0 && !rx_.gap_within(10.0);
        if (!calm) gov_probed_ = false;
        int nf = 0;
        const int used = rx_.slots_used(&nf);
        const double cost = gov_contention(lw, lc);   // (gov_shed_at's)
        // the ceiling retried: GOV_RETRY_S on one slot up, or gone when the machine got cheaper
        const double cheaper = gov_ceiled() ? gov_cost_ratio(lw, lc) : 1.0;
        if (cheaper < GOV_CHEAPER) {
            host.log(fmt("CPU: the cost per signal fell to %.0f %% - the ceilings lifted", 100 * cheaper));
            gov_lift();
        } else if (gov_ceiled() && t - gov_ceil_t_ >= GOV_RETRY_S) {
            // (one step up: the last learnt first - the second signals, the audit, the searches, a slot)
            if (gov_ceil_second_) gov_ceil_second_ = false;
            else if (gov_ceil_audit_) gov_ceil_audit_ = false;
            else if (gov_ceil_scale_ < 1) gov_ceil_scale_ = std::min(1.0, gov_ceil_scale_ * 1.25);
            else gov_ceil_ = gov_ceil_ + 1 >= gov_ch_ ? 0 : gov_ceil_ + 1;
            gov_ceil_t_ = t;
        }
        const int top = gov_ceil_ > 0 ? std::min(gov_ch_, gov_ceil_) : gov_ch_;   // what give-backs go up to
        if (t - gov_shed_t_ >= GOV_HOLD_S) {   // (no shed for a minute: what is in use held)
            gov_held_ = used;
            gov_held_t_ = t;
        }
        if (gov_sec_give_t_ > -1e8 && gov_sec_back_t_ < 0 && !rx_.shed_second && second_tracked()) gov_sec_back_t_ = t;
        // (over real time with a second signal just started: that one goes first, and no other is
        // admitted for GOV_SEC_NEW_HOLD_S)
        bool released_new = false;
        // (over real time without the window's searches - its own search was one of them, and the searches'
        // own spike is theirs to stop -, a told gap, or the backlog growing)
        if ((l - gov_k_ * acq > 1.0 || gap_new || (gov_backlog_ > GOV_LAG_S && grow > GOV_GROW)) && rx_.second_young(GOV_SEC_YOUNG_MS) > 0) {
            rx_.release_young_second(GOV_SEC_YOUNG_MS);
            released_new = true;
            gov_sec_hold_until_ = t + GOV_SEC_NEW_HOLD_S;
            host.log(fmt("CPU: a second signal just started was released - none admitted for %.0f s", GOV_SEC_NEW_HOLD_S));
        }
        if (behind && !persist) {
            // (a spike: what costs no fix - the second signals and the audit -, and the searches in
            // proportion to the overload, not to the floor: every signal keeps its turn, slower - the
            // QZSS sky's J04 (L1C/B, its narrow search once J02's almanac gives its Doppler) was never
            // found at "searches 0 %" / 40 %, 331 searches instead of 556 in 120 s)
            gov_up_t_ = t;
            const double over = std::max(l, gov_load_);
            if (over > 1) gov_scale_ = std::max(std::min(gov_scale_, gov_min_scale()), gov_scale_ * (GOV_HIGH - GOV_ROOM) / over);
            // (the backlog at risk and growing: the searches stop whole - the first step before any slot)
            if (gov_backlog_ > GOV_LAG_S && grow > GOV_GROW) gov_scale_ = 0;
            // (the protection checks keep their rate through a spike: the shed order is what is not
            // in the fix, the fix's surplus, protection, the fix's own - the Pi's row said "spoofing
            // checks x1/4" with 12-13 satellites in the fix, every spike setting it again)
            // (the second signals only once stopping the searches did not suffice: a whole window with
            // them stopped still over real time, or its backlog still growing - a search step's spike,
            // a primary signal's as an L1C's, made a backlog that drains by itself once they stop; shed
            // on it, the second signal just found was released, every 20-30 s on the Pi. A step already
            // running when they stopped finishes in the next window - its CPU is still the searches':
            // that window is not yet one without them - the Pi's 471.3 s: acq 0.60, the backlog +0.19,
            // then falling by itself)
            if (stopped_win && !released_new && gov_k_ * acq < GOV_ACQ_QUIET && rx_.second_young(GOV_SEC_YOUNG_MS) == 0 &&
                (l > 1.0 || (gov_backlog_ > GOV_LAG_S && grow > GOV_GROW)))
                rx_.shed_second = true;
        } else if (behind) {
            gov_up_t_ = t;
            if (t - gov_cut_t_ >= 2) {
                // cut to what the machine gave: the load (wall per input second, x the scale) is
                // proportional to the CPU the receiver needs - shed until that need is GOV_FIT / l of it
                gov_cut_t_ = t;
                gov_cut_n_ = rx_.end();
                gov_cuts_++;
                // sized by what is still missing with the searches and the second signals stopped,
                // MEASURED: the decoder works off 1 - grow input s per s (the backlog's own growth, or
                // the told gaps' loss) - the cut leaves GOV_CUT_MARGIN of what it kept up with. One cut
                // every 2 s at most, each measured anew: it converges on what the machine gives, the
                // floor (GOV_MIN_CH, the fix's satellites) the last resort. ab183212 sized it from the
                // spike's own window - "CPU 73 %" cut to 5 slots at once, 6 of the fix; with 5 slots
                // one loss of lock is no fix
                const double kept = std::clamp(1 - grow, 0.1, 1.0);
                gov_cut_need_ = 1 / kept;
                const double need = lc, want = lc * kept * GOV_CUT_MARGIN;
                double saved = gov_scale_ > 0 ? acq : 0;
                gov_scale_ = 0;   // (the searches stay stopped while slots go - the recovery gives them back first)
                // (the second signals shed now are saved too: trim releases them first - the newcomer
                // whose cost tipped it, G20-L1C at 90 ms per s, goes before any satellite of the fix)
                if (!rx_.shed_second)
                    for (const auto& c : rx_.ch)
                        if (c.st != gnss::ChState::IDLE && !c.def->in_pvt && c.def->sys != gnss::Sys::SBAS) saved += rx_.cost_of(c);
                rx_.shed_second = rx_.shed_audit = true;
                // (trim's order: the slots' channels - `used`, not the data slots' too: counted with
                // them the Pi's cut left 3-4 slots -, never under GOV_MIN_CH, and none the fix can't
                // do without once the ones before it are gone: the fix's satellites per clock group)
                const auto order = rx_.shed_order();
                int keep = used, cut = 0;
                std::array<int, gnss::NUM_CLK> grp{};
                int inf = 0;
                for (const auto& c : rx_.ch)
                    if (c.st != gnss::ChState::IDLE && c.def->in_pvt && rx_.fix_worth.count(c.key)) {
                        grp[static_cast<size_t>(gnss::clock_group(c.sys()))]++;
                        inf++;
                    }
                for (int i : order) {
                    if (need - saved <= want || keep <= GOV_MIN_CH) break;
                    const auto& c = rx_.ch[static_cast<size_t>(i)];
                    if (rx_.fix_worth.count(c.key)) {
                        const size_t g = static_cast<size_t>(gnss::clock_group(c.sys()));
                        int ng = 0;
                        for (size_t q = 0; q < grp.size(); q++) ng += (q == g ? grp[q] - 1 : grp[q]) > 0;
                        if (inf - 1 < 3 + std::max(1, ng)) continue;
                        grp[g]--;
                        inf--;
                        gov_shed_fix_++;
                    }
                    saved += rx_.cost_of(c);
                    keep--;
                    cut++;
                }
                if (fact_trace_)
                    fprintf(stderr, "GOVCUT %.2f l %.2f load %.2f lc %.2f share %.2f backlog %.2f slope %.2f ovf %d gap %d cut %d\n", t, l, gov_load_, lc,
                            gov_share_, gov_backlog_, gov_slope_, gov_ovf_n_, gap_new ? 1 : 0, cut);
                if (cut > 0) {
                    gov_shed_at(t, std::min(chn, used), cost);
                    chn = std::min(chn, used) - cut;
                    gov_sheds_ += cut;
                }
                if (need - saved > want && keep <= GOV_MIN_CH) gov_scale_ = 0;   // (the fix's own satellites first)
                // (the recovery: a cut right after a give-back - that step did not fit - waits twice as
                // long for the next; a cut long after the last recovery ended starts from GOV_REC_WAIT0_S)
                if (!gov_rec_ && t - gov_rec_done_t_ > GOV_HOLD_S) gov_rec_wait_ = GOV_REC_WAIT0_S;
                if (t - gov_rec_give_t_ < GOV_REC_FAIL_S) {
                    gov_rec_wait_ = std::min(GOV_REC_MAX_S, 2 * gov_rec_wait_);
                    gov_rec_fails_++;
                    host.log(fmt("CPU: what was given back did not fit - the next step in %.0f s", gov_rec_wait_));
                }
                // (the CPU per input second the machine carried at the cut: this window's CPU over the
                // load it needed - the share alone left out the time outside the decoder's calls)
                {
                    const double cap = std::min(std::min(gov_share_now_, gov_share_), gov_k_ * lc / std::max(1.0, gov_cut_need_));
                    gov_rec_share_ = !gov_rec_ || gov_rec_share_ <= 0 ? cap : std::min(gov_rec_share_, cap);
                }
                gov_rec_ = true;
                gov_rec_next_ = t + gov_rec_wait_;
                gov_rec_give_t_ = -1e9;
            }
        } else if (gov_rec_ && gov_load_ <= GOV_HIGH) {
            // the recovery (GOV_REC_*): the load measured right after a deep cut says nothing of the
            // room there is with the channels back - the re-probe and the Low rule gave everything
            // back at once ("CPU 13-46 %: searches 100 %") and the Pi under four busy loops cycled:
            // overload, input lost, cut, every 20-30 s for 180 s
            // (the CPUs never idle - other work fills the decoder's gaps -: the room is what the share
            // it got in the overload gives, in CPU - the load measured after a deep cut is a
            // sleeping thread's, run at once: 3 slots given back at "CPU 33 %" took it to 90 %)
            const bool contended = gov_wallclk_ && gov_idle_ >= 0 && gov_idle_ < GOV_IDLE_MIN && gov_rec_share_ > 0;
            const double hold = gov_load_ < GOV_FREE && !contended ? GOV_REC_FREE_S : GOV_REC_HOLD_S;
            const bool settled = gov_backlog_ < GOV_LAG_S && gov_slope_ <= 0 && !rx_.gap_within(3.0);
            // (the other work gone - the CPUs idle again after a contended overload -: the back-off is
            // the overload's, not this machine's; the next step now - it waited 40 s after the loops ended)
            if (contended) gov_rec_cont_ = true;
            else if (gov_rec_cont_ && gov_idle_ >= 2 * GOV_IDLE_MIN) {
                gov_rec_cont_ = false;
                gov_rec_next_ = std::min(gov_rec_next_, t);
                gov_rec_wait_ = GOV_REC_WAIT0_S;
            }
            if (settled && t >= gov_rec_next_ && t - gov_rec_give_t_ >= hold) {
                const double room = contended ? (GOV_HIGH - GOV_ROOM) - gov_k_ * gov_lc_ / gov_rec_share_ : GOV_HIGH - GOV_ROOM - gov_load_;
                const double wl = contended ? 1.0 / gov_rec_share_ : gov_wallclk_ ? std::max(1.0, lw / std::max(1e-9, lc)) : 1.0;
                // a slot's cost: the dearest signal tracked, in its first second too (a pull-in)
                double dear = 0.010;
                for (const auto& c : rx_.ch)
                    if (c.st != gnss::ChState::IDLE && c.def->in_pvt) {
                        const size_t i = static_cast<size_t>(gnss::sig_index(c.sig));
                        dear = std::max({dear, rx_.cost_of(c), rx_.sig_cost0[i]});
                    }
                const double slot_cost = gov_k_ * dear * wl;
                const double al = gov_k_ * acq * (contended ? wl : cost);   // (the searches' share of the load now)
                auto scale_cost = [&](double to) {
                    return gov_scale_ > 1e-9 && al > 0 ? al * (to / gov_scale_ - 1) : gov_k_ * gov_unit_ * cost * gov_budget_ * to;
                };
                const double stop = gov_ceil_scale_;
                const double low = std::min(stop, std::max(gov_min_scale(), GOV_REC_SCALE * gov_free_scale()));
                const double sec_cost = std::max({dear, rx_.sig_cost[static_cast<size_t>(gnss::Sig::GPS_L1C)], 0.034});
                // (the last slots given still filling - re-taken, searched -: their cost not seen yet)
                const bool filling = used < std::min(chn, top) && t - gov_rec_give_t_ < GOV_REC_FILL_S;
                int kind = -1, from = chn;
                if (gov_scale_ < low - 1e-9 && scale_cost(low) <= room) {
                    kind = GIVE_SCALE;
                    gov_scale_ = low;
                } else if (chn < top && !filling) {
                    if (slot_cost <= room) {
                        kind = GIVE_SLOTS;
                        from = std::min(chn, used);
                        // (contended: one at a time - three at once with their re-acquisitions and pull-ins
                        // took the load from 20 % to 135 % in half a second)
                        const int n = contended ? 1 : std::clamp(static_cast<int>(room / (2 * slot_cost)), 1, 3);
                        chn = std::min(top, std::max(chn, used) + n);
                        gov_gives_++;
                    }
                } else if (chn < top) {
                    // (waiting for the slots given to fill)
                } else if (rx_.shed_audit) {
                    kind = GIVE_AUDIT;
                    rx_.shed_audit = false;
                } else if (gov_scale_ < stop - 1e-9) {
                    const double nx = std::min(stop, std::max(low, gov_scale_ * 1.5));
                    if (scale_cost(nx) <= room) {
                        kind = GIVE_SCALE;
                        gov_scale_ = nx;
                    }
                } else if (rx_.shed_second && !gov_ceil_second_) {
                    if (gov_k_ * sec_cost * wl * gnss::SEC_SLOTS <= room) {
                        kind = GIVE_SECOND;
                        rx_.shed_second = false;
                    }
                } else {
                    gov_rec_ = false;
                    gov_rec_done_t_ = t;
                }
                if (kind >= 0) {
                    gov_gave(kind, t, from);
                    gov_rec_give_t_ = t;
                    gov_up_t_ = t;
                }
                if (fact_trace_)
                    fprintf(stderr, "GOVREC %.2f kind %d load %.2f room %.2f slot %.3f scale %.2f ch %d used %d rec %d contended %d share %.2f\n", t, kind,
                            gov_load_, room, slot_cost, gov_scale_, chn, used, gov_rec_ ? 1 : 0, contended ? 1 : 0, gov_rec_share_);
            }
        } else if (calm && gov_load_ >= GOV_LOW && t - gov_probe_t_ >= GOV_PROBE_S && t - gov_shed_t_ >= GOV_PROBE_S &&
                   (rx_.shed_audit || gov_scale_ < std::min(1.0, gov_ceil_scale_) - 1e-9 || (rx_.shed_second && !gov_ceil_second_))) {
            // the re-probe: with the backlog at its minimum the load's level is no shortfall - one
            // step back every GOV_PROBE_S (the checks, the searches x1.5, the second signals); the
            // High rule waits while it stays calm, and sheds again as soon as the backlog grows (the
            // gate's QZSS sky at machine load 20+ held the searches at 30 % for its whole 79 s from
            // one window at 2 s: J04 at 74 s, its L1C never)
            gov_probe_t_ = t;
            gov_probed_ = true;
            if (rx_.shed_audit) {
                gov_gave(GIVE_AUDIT, t, chn);
                rx_.shed_audit = false;
            } else if (gov_scale_ < std::min(1.0, gov_ceil_scale_) - 1e-9) {
                gov_gave(GIVE_SCALE, t, chn);
                gov_scale_ = std::min({1.0, gov_ceil_scale_, std::max(gov_min_scale(), gov_scale_ * 1.5)});
            } else {
                gov_gave(GIVE_SECOND, t, chn);
                rx_.shed_second = false;
            }
        } else if (gov_load_ > GOV_HIGH && !(calm && gov_probed_)) {
            // (High: the searches down to Normal's whole budget, then the second signals and the
            // audit, then the searches on - its searches at 3 % of 5000 FFT/s fed 16 slots of
            // tracking a fix of 9.4 satellites beside Normal's 10.9)
            // (a cold start - no fix yet -: the second signals and the audit first, the searches are
            // what brings the fix)
            const double nf_scale = gov_free_scale();
            const double first = nf_scale < 1 ? nf_scale : gov_min_scale();   // (Low / Normal: as before)
            const bool cold = rx_.fix_worth.empty();
            // (the second signals / the checks shed again within GOV_RELAPSE_S of their give-back: a
            // ceiling - the Pi's L1C came and went every 15-75 s, a search and a pull-in each)
            auto relapse = [&](int kind) {
                if (kind == GIVE_SECOND) return t - gov_sec_give_t_ < GOV_RELAPSE_S && gov_sec_back_t_ >= 0 && t - gov_sec_back_t_ >= GOV_SEC_HELD_S;
                return gov_give_kind_ == kind && t - gov_give_t_ < GOV_RELAPSE_S;
            };
            auto shed2 = [&]() {
                if (relapse(GIVE_SECOND) && !gov_ceil_second_ && !second_names().empty()) {   // (none on this band: nothing came back)
                    gov_ceil_second_ = true;
                    gov_ceil_t_ = t;
                    host.log("CPU: the second signals (" + second_names() + ") came back and were shed again - kept off here (retried in 10 min)");
                }
                rx_.shed_second = true;
            };
            // (the protection checks: no learnt ceiling - slowed while the load lasts, back as soon
            // as it is gone: the Pi's row said "reduced" two minutes after a starvation ended)
            auto shed_a = [&]() { rx_.shed_audit = true; };
            // (the order: the searches to Normal's, to their floor, then - with second signals tracked -
            // stopped, the second signals only when a window with them stopped is still over GOV_HIGH
            // (until 9b11a460 the second signals went before the searches' floor: a search step's
            // load shed them, and the admission then counted the searches' steps against them); then
            // over GOV_TOP one satellite not in the fix at a time, and only with none left the
            // protection checks - between GOV_HIGH and GOV_TOP nothing more: a little short, the
            // checks at their rate - then the searches off, then the fix's own)
            // (a cold start's second signals only with THIS window over GOV_HIGH: the smoothed load stays
            // over it for windows after a search step's spike - the Pi's "CPU 88 %: searches 0 %, no
            // L1C / L1S" 2 s after "E04 acquired", G01-L1C released)
            if (cold && !rx_.shed_second) {
                // (judged without the window's searches: a cold start's search step at 1.35 x real
                // time, 0.75 of it the searches', learnt the ceiling at 31 s at --cpu-pace 1.7)
                if (l - gov_k_ * acq > GOV_HIGH) shed2();
            }
            else if (cold && !rx_.shed_audit) shed_a();
            else if (gov_scale_ > first + 1e-9) gov_scale_ = std::max(first, gov_scale_ * 0.6);
            else if (gov_scale_ > gov_min_scale() + 1e-9) gov_scale_ = std::max(gov_min_scale(), gov_scale_ * 0.6);
            else if (!rx_.shed_second && second_tracked()) {
                // (the second signals paid by the searches: stopped first; the second signals only when a
                // window with the searches stopped - no search CPU in it - is still over GOV_HIGH)
                if (gov_scale_ > 0) gov_scale_ = 0;
                else if (stopped_win && gov_k_ * acq < GOV_ACQ_QUIET && rx_.second_young(GOV_SEC_YOUNG_MS) == 0 && l > GOV_HIGH) shed2();
            }
            else if (gov_load_ > GOV_TOP && l > GOV_TOP && t - gov_cut_t_ >= 2) {   // (this window too: not a spike's tail)
                gov_cut_t_ = t;
                if (nf > 0 && used > GOV_MIN_CH) {   // (trim: one not in the fix)
                    gov_shed_at(t, std::min(chn, used), cost);
                    chn = std::min(chn, used) - 1;
                    gov_sheds_++;
                } else if (used > GOV_SURPLUS_CH) {   // (the fix's surplus: its least worth per CPU)
                    gov_shed_at(t, std::min(chn, used), cost);
                    chn = std::min(chn, used) - 1;
                    gov_sheds_++;
                    gov_shed_fix_++;
                } else if (!rx_.shed_audit) {
                    shed_a();
                } else if (gov_scale_ > 0) {
                    gov_scale_ = 0;
                } else if (used > GOV_MIN_CH) {
                    gov_shed_at(t, std::min(chn, used), cost);
                    chn = std::min(chn, used) - 1;
                    gov_sheds_++;
                    gov_shed_fix_++;
                }
            }
            gov_up_t_ = t;
        } else if (gov_load_ >= GOV_LOW && gov_scale_ > 0 && gov_scale_ < gov_ceil_scale_ && t - gov_up_t_ >= 1 && !rx_.gap_within(10.0)) {
            // between GOV_LOW and GOV_HIGH the searches take the room left up to GOV_HIGH - GOV_ROOM,
            // in proportion to their own measured load (it held them at 3-6 % with the load at 60 %:
            // a spoofer's satellites found 4x later, or not in 90 s - the searches are protection
            // too, slower is all the CPU may make them)
            const double room = GOV_HIGH - GOV_ROOM - gov_load_;
            const double al = gov_k_ * acq * cost;   // (the searches' share of the load)
            if (room > 0.02) {
                gov_up_t_ = t;
                gov_scale_ = std::min(gov_ceil_scale_, gov_scale_ * std::min(1.25, 1 + room / std::max(al, 0.02)));
            }
        } else if (gov_load_ < GOV_LOW && t - gov_up_t_ >= 2 && !rx_.gap_within(gov_load_ < GOV_FREE ? 3.0 : 10.0)) {
            // (a machine plainly free again - the load under GOV_FREE - gives back 3 s after the last
            // gap, not 10, and its searches at once at Normal's full: after a starvation the 10 s wait and the
            // searches' ramp were 18 of the 30 s back to the fix's size)
            gov_up_t_ = t;
            const bool free = gov_load_ < GOV_FREE;
            // the dearest signal tracked now (a slot given back may well get one)
            double dear = 0.010;
            for (const auto& c : rx_.ch)
                if (c.st != gnss::ChState::IDLE) dear = std::max(dear, rx_.cost_of(c));
            const double wl = gov_wallclk_ ? std::max(1.0, lw / std::max(1e-9, lc)) : 1.0;
            const int fit = static_cast<int>((GOV_HIGH - GOV_ROOM - gov_load_) / (gov_k_ * dear * wl));
            const double sec_cost = std::max({dear, rx_.sig_cost[static_cast<size_t>(gnss::Sig::GPS_L1C)], 0.034});
            const int sec_fit = static_cast<int>((GOV_HIGH - GOV_ROOM - gov_load_) / (gov_k_ * sec_cost * wl));
            const double stop = gov_ceil_scale_;   // (the searches' ceiling)
            // (the checks first: shed after the ranging surplus, back before it)
            if (rx_.shed_audit) {
                gov_gave(GIVE_AUDIT, t, chn);
                rx_.shed_audit = false;
            } else if (chn < top && fit >= 1) {
                gov_gave(GIVE_SLOTS, t, std::min(chn, used));
                chn = std::min(top, std::max(chn, used) + fit);   // (slots the receiver could fill now)
                gov_gives_++;
                gov_scale_ = std::max(gov_scale_, std::min(stop, free ? gov_free_scale() : gov_refill()));
            } else if (gov_scale_ <= 0) {
                gov_scale_ = std::min(stop, free ? gov_free_scale() : gov_min_scale());
            } else if (chn < top) {
                // (held: a slot more could tip it over)
            } else if (gov_free_scale() < 1 && gov_scale_ < std::min(stop, gov_free_scale()) - 1e-9) {
                // (the searches back to Normal's whole budget before the audit and second signals)
                gov_gave(GIVE_SCALE, t, chn);
                gov_scale_ = std::min({stop, gov_free_scale(), std::max(free ? gov_free_scale() : 0.0, gov_scale_ * 1.25)});
            } else if (rx_.shed_second && !gov_ceil_second_ && sec_fit >= gnss::SEC_SLOTS) {
                // (only with room for the second signals' slots at THEIR measured cost - an L1C
                // channel ~75 ms per s on the Pi, dearer than any signal tracked meanwhile: G11-L1C
                // was given back, acquired and shed again 11 times in a starvation run)
                gov_gave(GIVE_SECOND, t, chn);
                rx_.shed_second = false;
            } else if (gov_scale_ < stop) {
                gov_gave(GIVE_SCALE, t, chn);
                gov_scale_ = std::min(stop, std::max(free ? gov_free_scale() : 0.0, gov_scale_ * 1.25));
            }
        }
        rx_.acq_budget = gov_budget_ * gov_scale_;
        // a cold start's 6x - after a band / window change, a reset - only as far as the machine is
        // known to carry it: what the tracking leaves under GOV_HIGH, at the measured CPU per FFT
        // (a warm switch back to L1 at 6x cost the Pi 3.9 M samples dropped, "needs 103-108 %")
        if (gov_unit_ > 0 && rx_.acq_budget > 0) {
            const double per = gov_k_ * gov_unit_ * cost * rx_.acq_budget;   // the load of 1x
            const double track = std::max(0.0, gov_load_ - gov_k_ * acq * cost);
            rx_.cold_x = std::clamp((GOV_HIGH - track) / std::max(1e-9, per), 1.0, 6.0);
        }
        chn = std::max(chn, std::min(gov_ch_, GOV_MIN_CH));   // (the fix's floor: every cut's)
        rx_.max_ch = std::min(gov_ch_, chn);
        // admission: what an optional new channel may cost - the headroom under GOV_HIGH, in the
        // receiver's CPU (the load over gov_k_ and the contention); none while the backlog grows
        // (+ the searches' CPU over their floor: they are paid first - with the headroom alone the
        // 200 s capture at 2x pace held 10-11 satellites instead of 13-14)
        // (a second signal: under the highest window load of the last ADMIT_PEAK_S WITHOUT the
        // searches' share - they give way to it (High's ladder holds them down, the second signals go
        // only when a window with them stopped is still over); with the searches' steps counted the
        // Pi at a 50-60 % base kept every L1C / L1S out for 12 minutes: 9b11a460, a second signal in
        // 4 of 16 settled minutes)
        double room_plain = 1e9;   // (the load's room alone: the CPU row and the "no CPU room" event)
        {
            const double track = std::max(0.0, gov_load_ - gov_k_ * acq * cost);
            double peak = track;
            for (const auto& w : gov_wins_) peak = std::max(peak, w.l - w.a * cost);
            const bool growing = gov_slope_ > 0 && gov_backlog_ > GOV_LAG_S;
            rx_.admit_room = growing ? 0.0 : std::max(0.0, (GOV_HIGH - peak) / (gov_k_ * cost));
            room_plain = rx_.admit_room;
            // (and only into a calm moment: the searches running, this window and the last under
            // GOV_HIGH with them, no backlog, no newcomer's hold - not on top of a search spike)
            if (gov_scale_ <= 0 || gov_fast_ || l > GOV_HIGH || gov_l_prev_ > GOV_HIGH || gov_backlog_ > GOV_LAG_S || t < gov_sec_hold_until_)
                rx_.admit_room = 0;
            rx_.admit_room_rng = growing ? 0.0 : std::max(0.0, (GOV_HIGH - track) / (gov_k_ * cost));
        }
        // a second signal admission keeps out for a minute: said once (the Pi acquired an L1C and
        // shed it in the same second 13 times in 20 minutes), again only after it was admitted
        // (kept out in the plain sense - the load leaves no room - with a candidate: a satellite of its
        // system tracked; not the admission's own care - the calm-moment wait, the 60 s after a
        // newcomer went, the youth - the Pi's blind row said "second signals (L1C / L1S) waiting for CPU
        // room" with nothing tracked, and at 40 % load in the hold after a newcomer's release)
        std::string adm_wn;
        for (gnss::Sig sg : rx_.signals()) {
            const gnss::SigDef& d = gnss::sig_def(sg);
            if (d.in_pvt || d.sys == gnss::Sys::SBAS) continue;
            const size_t i = static_cast<size_t>(gnss::sig_index(sg));
            const double c = std::max(rx_.sig_cost[i], rx_.sig_cost0[i]);
            bool cand = false;
            for (const auto& q : rx_.ch)
                if (q.st != gnss::ChState::IDLE && q.def->in_pvt && q.def->sys == d.sys) cand = true;
            if (!cand) {
                adm_out_t_[i] = -1;
                continue;
            }
            if ((c > 0) && c > room_plain) {
                const std::string tg = d.tag;
                if (("/ " + adm_wn + " /").find("/ " + tg + " /") == std::string::npos) adm_wn += (adm_wn.empty() ? "" : " / ") + tg;
            }
            if (!(c > 0) || c <= room_plain) {
                if (adm_in_t_[i] < 0) adm_in_t_[i] = t;
                if (t - adm_in_t_[i] >= 60) adm_said_[i] = false;
                adm_out_t_[i] = -1;
                continue;
            }
            adm_in_t_[i] = -1;
            if (adm_out_t_[i] < 0) adm_out_t_[i] = t;
            if (!adm_said_[i] && t - adm_out_t_[i] >= 60) {
                adm_said_[i] = true;
                host.event(std::string(d.tag) + fmt2(": not tracked - no CPU room at this cpu setting (a channel costs %.0f ms per s, %.0f ms per s in its first second)",
                                                     1e3 * rx_.sig_cost[i], 1e3 * rx_.sig_cost0[i]),
                           0.0);
            }
        }
        // (the searches stopped since when - persist's whole window)
        if (gov_scale_ > 0) gov_stop_in_ = -1;
        else if (gov_stop_in_ < 0) gov_stop_in_ = static_cast<double>(rx_.end()) / gnss::FS;
        rx_.gov_trim = chn < gov_ch_;
        rx_.acq_fair = gov_scale_ < 1;
        // (the protection work slowed, never off - said in the Spoofing check row: prot_note)
        rx_.prot_slow = rx_.shed_audit ? PROT_SLOW : 1.0;   // (shed_second: the L1C / L1S slots alone - ranging surplus)
        {   // (the CPU row's: what this window closed with, and what the last two held)
            GovHeld w;
            w.sc = gov_scale_ >= 1 ? 100 : std::min(99, static_cast<int>(std::lround(100 * gov_scale_)));
            w.slots = std::min(rx_.max_ch, gov_ch_);
            w.sec = rx_.shed_second;
            w.prot = rx_.prot_slow > 1;
            w.wait = !rx_.shed_second && !adm_wn.empty();
            if (!adm_wn.empty()) adm_wait_names_ = adm_wn;
            const GovHeld& p = gov_win_any_ ? gov_win_prev_ : w;
            row_held_.sc = std::max(p.sc, w.sc);
            row_held_.slots = std::max(p.slots, w.slots);
            row_held_.sec = p.sec && w.sec;
            row_held_.prot = p.prot && w.prot;
            row_held_.wait = p.wait && w.wait;
            gov_win_prev_ = w;
            gov_win_any_ = true;
            const int lvl = w.sc >= 100 ? 0 : w.sc > 0 ? 1 : 2;
            row_win_.push_back({t, static_cast<double>(w.sc), l, lvl > row_win_lvl_});
            row_win_lvl_ = lvl;
            while (!row_win_.empty() && t - row_win_.front().t > CPU_ROW_DROPS_S) row_win_.pop_front();
        }
        rx_.cpu_tight = gov_scale_ < 1 || chn < gov_ch_ || rx_.shed_second || rx_.shed_audit;
        // (said when the level changes: the debug log; the event log once shedding starts / ends)
        // (the second signals named only on a band that has them)
        const std::string sn = second_names();
        const bool sec = rx_.shed_second && !sn.empty();
        const std::string lv = gov_scale_ >= 1 && !sec && !rx_.shed_audit && chn >= gov_ch_
                                   ? ""
                                   : fmt("searches %.0f %%", 100 * gov_scale_) + (sec ? ", no " + sn : std::string()) +
                                         (rx_.shed_audit ? ", spoofing checks x1/4" : "") + (chn < gov_ch_ ? fmt(", %.0f slots", chn) : "");
        // (the searches' share moves often - ~10 times a minute at a Pi's pace: the debug log only
        // when the STAGE changes - what is shed besides the searches -; the field counted 87 lines
        // in 10 minutes with the 30 s repeat. The share is the CPU row's)
        const std::string rest = lv.empty() ? "" : lv.substr(lv.find('%'));
        if (lv != gov_said_ && (rest != gov_rest_ || lv.empty() != gov_said_.empty())) {
            if (gov_said_.empty()) host.event(fmt("CPU: the decoder needs %.0f %% of real time - it sheds work to keep up (", 100 * gov_load_) + lv + ")", 60.0);
            else if (lv.empty()) host.event("CPU: back to the full receiver", 60.0);
            host.log(fmt("CPU %.0f %%: ", 100 * gov_load_) + (lv.empty() ? std::string("full") : lv));
            gov_said_ = lv;
            gov_rest_ = rest;
            gov_log_t_ = t;
        }
    }

    // the calibration burst's TAIL: heimdall sets the noise-source flag of a set when it broadcasts it,
    // so the sets still in its pipeline (USB, L1, L2-raw, the conversion) when the source switches off
    // go out flagged clean - 0-1 packets of 6.8 ms on an idle rig, up to 16 (109 ms) on a loaded Pi,
    // and kraken_doa's decimator smears the edge: pure noise +30 dB over the band, unflagged. The
    // loops released from the coast into it moved: satellites out of the fix 2-4 s after a burst,
    // BOC channels on a side peak. So after a flagged span the burst lasts while the block's power
    // stays over CAL_TAIL_DB above the band's learnt power (no signal change makes +10 dB within a
    // block; the noise source makes +30), and at least CAL_TAIL_MIN_S for the smear - never over
    // CAL_TAIL_MAX_S past the flag: after that it is not the burst's (a jammer starting inside a
    // burst goes to the normal paths). heimdall's flag travelling with its sets makes this a no-op
    static constexpr double CAL_TAIL_DB = 10, CAL_TAIL_MIN_S = 0.014, CAL_TAIL_MAX_S = 0.3;
    double tail_pw_ = -1;          // the band's block power outside the bursts (slow, follows a lower at once)
    double tail_fall_ = -1;        // input second the flag fell; < 0: no burst behind
    double tail_held_ = 0;         // seconds held past the flag (the debug line's)
    bool cal_guard(bool flag, const kp::cf* x, size_t n) {
        const double t = static_cast<double>(rx_.end()) / gnss::FS;
        if (flag) {
            tail_fall_ = -2;   // (in a burst: the fall's time is the next clean block's)
            return true;
        }
        double p = 0;
        if (n > 0) {
            float s = 0;
            const float* f = reinterpret_cast<const float*>(x);
            for (size_t i = 0; i < 2 * n; i++) s += f[i] * f[i];
            p = s / static_cast<double>(n);
        }
        if (tail_fall_ == -2) tail_fall_ = t;
        if (tail_fall_ >= 0) {
            const double since = t - tail_fall_;
            const bool loud = tail_pw_ > 0 && p > tail_pw_ * std::pow(10.0, CAL_TAIL_DB / 10);
            if (since < CAL_TAIL_MAX_S && (since < CAL_TAIL_MIN_S || loud)) {
                tail_held_ = since + static_cast<double>(n) / gnss::FS;
                return true;
            }
            if (tail_held_ > CAL_TAIL_MIN_S + 0.005)
                host.log(fmt("calibration burst: its noise went on %.0f ms past the flag - held as calibration", 1000 * tail_held_) +
                         (since >= CAL_TAIL_MAX_S ? " (the limit: the rest is not the burst's)" : ""));
            tail_fall_ = -1;
            tail_held_ = 0;
        }
        if (p > 0) tail_pw_ = tail_pw_ < 0 || p < tail_pw_ ? p : tail_pw_ + (p - tail_pw_) * 0.002;
        return false;
    }

    void run_block(const kp::cf* const* x0, int m, size_t n) {
        if (!started_) {
            rx_.t0_host = host.time() - static_cast<double>(rx_.end()) / gnss::FS;
            started_ = true;
        }
        test_retune();
        // RF: every signal's place in the input; a mirrored input is turned upright
        const double rf = std::isfinite(rf_test_) ? rf_test_ : host.rf_hz();
        rx_.set_band(rf, sys_on_);
        band_tune(rf);
        mon_.set_rf(rf);   // (the band its texts name; DME pulses only within 962-1213 MHz)
        update_multi();
        const kp::cf* const* x = x0;
        std::vector<const kp::cf*> ptrs;
        if (host.rf_inverted()) {
            conj_.resize(static_cast<size_t>(m));
            ptrs.resize(static_cast<size_t>(m));
            for (int k = 0; k < m; k++) {
                conj_[static_cast<size_t>(k)].resize(n);
                for (size_t i = 0; i < n; i++) conj_[static_cast<size_t>(k)][i] = std::conj(x0[k][i]);
                ptrs[static_cast<size_t>(k)] = conj_[static_cast<size_t>(k)].data();
            }
            x = ptrs.data();
        }
        const bool cal = cal_guard(host.calibrating(), x[0], n);
        const auto c0 = std::chrono::steady_clock::now();
        // the monitor sees the antennas that receive the sky (every one until that is known)
        const std::vector<int>& ants = arr_.ants();
        std::vector<const kp::cf*> xa;
        for (int a : ants)
            if (a < m) xa.push_back(x[a]);
        if (xa.empty())
            for (int a = 0; a < m; a++) xa.push_back(x[a]);
        // (no array judged and nothing tracked for BLIND_PRE_S: the monitor reads the tracking tuner alone,
        // as one antenna, until the array is judged - the antennas' covariance knows no antenna appearing
        // on one tuner (the bias tee switched on: CH0's amplifier +8.6 dB beside four open tuners is no
        // coherent source) and its floor followed the step up in 60 s, unjudged; the receiver moves the
        // tracking to a tuner whose power stepped (Receiver::cov_update), so this one sees the step; a
        // wait on such a step ends on this tuner)
        if (m < 2 || (arr_.known() && !arr_.prior() && !mon_.step_waits())) mon_one_ = false;
        else if (!mon_one_ && srch_t0_ >= 0 && now() - std::max(srch_t0_, last_trk_t_) >= MON_ONE_S) mon_one_ = true;
        if (mon_one_) xa.assign(1, x[std::clamp(rx_.trk_ant(), 0, m - 1)]);
        if (host.time() - sky_t_ >= 0.25) {
            // (the tracked signals' C/N0: the monitor's power step check - a gain change or interference)
            sky_t_ = host.time();
            std::vector<std::pair<int, double>> sk;
            for (const auto& c : rx_.ch)
                if (c.st == gnss::ChState::TRACK && c.cn0 > 0 && c.ms() > 2000) sk.push_back({c.key * 64 + static_cast<int>(c.sig), c.cn0});
            mon_.sky(sky_t_, sk);
        }
        mon_.feed(xa.data(), static_cast<int>(xa.size()), n, cal, host.time(), rx_.end());
        // (the band stepped up with no satellite tracked - an antenna appearing?: the searches start over)
        if (mon_.searches_again() != search_again_n_) {
            search_again_n_ = mon_.searches_again();
            rx_.search_again();
        }
        rx_.set_array(arr_.known() ? ants : std::vector<int>{}, arr_.prior());
        rx_.audit_array = !arr_.known() || arr_.array();
        const auto c1 = std::chrono::steady_clock::now();
        rx_.anti_jam = anti_jam_;
        rx_.set_notches(anti_jam_ ? mon_.notch_freqs() : std::vector<double>{});
        rx_.push(x, m, n, cal);
        const auto c2 = std::chrono::steady_clock::now();
        rx_.step(host.time());
        if (gnss::slow_ms() > 0) {
            const auto c3 = std::chrono::steady_clock::now();
            slow("monitor", c0, c1);
            slow("push", c1, c2);
            slow("step", c2, c3);
        }
        cpu_mon_ += std::chrono::duration<double>(c1 - c0).count();
        cpu_push_ += std::chrono::duration<double>(c2 - c1).count();
        for (const auto& s : rx_.ctx.notes) host.event(s, 0.0);
        rx_.ctx.notes.clear();
        for (const auto& s : rx_.ctx.log) host.log(s);
        rx_.ctx.log.clear();
        for (const auto& [o, nk] : rx_.rekeys) rekey(o, nk);
        rx_.rekeys.clear();
        for (const auto& h : rx_.ctx.hints) spoof_.hint(h, now());
        rx_.ctx.hints.clear();
        captures(m);
        for (const auto& a : rx_.acq_sigs) acq_report(a, m);
        rx_.acq_sigs.clear();
        for (const auto& s : rx_.seconds) spoof_.second_signal(s);
        rx_.seconds.clear();
        if (now() - last_pvt_ >= 1.0) {
            last_pvt_ = now();
            if (srch_t0_ < 0) srch_t0_ = now();
            for (const auto& c : rx_.ch)
                if (c.st != gnss::ChState::IDLE) last_trk_t_ = now();
            const auto p0 = std::chrono::steady_clock::now();
            pvt();
            slow("pvt", p0, std::chrono::steady_clock::now());
            update_osnma_time();
            bool gal = false;
            for (const auto& c : rx_.ch)
                if (c.st != gnss::ChState::IDLE && c.sys() == gnss::Sys::GAL) gal = true;
            {
                const auto o0 = std::chrono::steady_clock::now();
                gnss::inav::osnma_tick(rx_.ctx, gal, &osnma_facts_);
                slow("osnma_tick", o0, std::chrono::steady_clock::now());
            }
            for (const auto& s : rx_.ctx.notes) host.event(s, 0.0);
            rx_.ctx.notes.clear();
            for (const auto& s : rx_.ctx.log) host.log(s);
            rx_.ctx.log.clear();
            // a gap in the input (told by the host, or inferred): the spoofing / jamming checks
            // that compare across time leave it out (Spoof::input_gap)
            {
                gnss::Receiver::InputGap g;
                if (rx_.gap_within(60, &g) && (g.at != gap_seen_at_ || g.told != gap_seen_told_)) {
                    gap_seen_at_ = g.at;
                    gap_seen_told_ = g.told;
                    const double gt = now() - static_cast<double>(rx_.end() - std::min(g.at, rx_.end())) / gnss::FS;
                    // (the channels that coasted through it: tracked since before it)
                    std::vector<int> coast;
                    unsigned groups = 0;
                    for (const auto& c : rx_.ch)
                        if (c.st == gnss::ChState::TRACK && static_cast<double>(c.ms()) > (now() - gt + 3) * 1000) {
                            coast.push_back(c.key);
                            groups |= 1u << gnss::clock_group(c.sys());
                        }
                    spoof_.input_gap(gt, g.told, coast);
                    xc_.input_gap(gt, g.told, groups);
                    if (fact_trace_) fprintf(stderr, "GAP %.1f at %.2f told %d n %.0f\n", now(), gt, g.told ? 1 : 0, static_cast<double>(g.n));
                }
            }
            for (const auto& h : rx_.ctx.hints) spoof_.hint(h, now());
            rx_.ctx.hints.clear();
            const auto x0 = std::chrono::steady_clock::now();
            if (multi_) {
                xh_.clear();
                xc_.signals(rx_, spoof_, now(), &xh_);
                for (const auto& h : xh_) spoof_.hint(h, now());
            }
            // which tuners receive (a change: every signature is another array's)
            if (arr_.update(m, now())) spoof_.array_changed();
            spoof_.array_on = arr_.array();
            const auto x1 = std::chrono::steady_clock::now();
            spoof_.evaluate(rx_, have_fix_ ? &fix_ : nullptr, have_fix_ ? &meas_ : nullptr, station(), mon_, now(), arr_m(m));
            const auto x2 = std::chrono::steady_clock::now();
            slow("xsys+array", x0, x1);
            slow("spoof.evaluate", x1, x2);
            lost_registered();
            for (const auto& e : spoof_.events) host.event(e, 0.0);
            spoof_.events.clear();
            for (const auto& e : mon_.events) host.event(e, 0.0);
            mon_.events.clear();
            const auto u0 = std::chrono::steady_clock::now();
            outputs(m);
            slow("outputs", u0, std::chrono::steady_clock::now());
        }
    }

    // (GNSS_SLOW_MS: a call over it on stderr - wall time)
    void slow(const char* what, std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
        const double ms = std::chrono::duration<double>(b - a).count() * 1e3;
        if (gnss::slow_ms() > 0 && ms > gnss::slow_ms()) fprintf(stderr, "SLOW %.3f %s %.0f ms\n", now(), what, ms);
    }
    const double* station() const {
        static thread_local double st[2];
        if (host.station(&st[0], &st[1])) return st;
        return nullptr;
    }

    // the band's signals hold more than GPS C/A + SBAS: the checks across systems and signals
    // run (xsys.cpp), the monitor's texts name the L1 band's systems, the jamming verdict gives
    // each system's C/N0 drop. With GPS + SBAS alone none of it: the GPS receiver's outputs
    void update_multi() {
        bool other = false;
        std::array<bool, gnss::NUM_SIG> on{};
        for (gnss::Sig s : rx_.signals()) {
            other = other || (s != gnss::Sig::GPS_CA && s != gnss::Sig::SBAS_L1);
            on[static_cast<size_t>(gnss::sig_index(s))] = true;
        }
        multi_ = other;
        spoof_.multi = other;
        std::string lab;
        if (other) {
            using S = gnss::Sig;
            struct Name {
                const char* nm;
                S s[4];
            };
            static const Name L1[] = {{"GPS", {S::GPS_CA, S::GPS_L1C, S::COUNT, S::COUNT}},
                                      {"Galileo", {S::GAL_E1, S::COUNT, S::COUNT, S::COUNT}},
                                      {"BeiDou B1C", {S::BDS_B1C, S::COUNT, S::COUNT, S::COUNT}},
                                      {"QZSS", {S::QZS_CA, S::QZS_CB, S::QZS_L1S, S::QZS_L1C}},
                                      {"SBAS", {S::SBAS_L1, S::COUNT, S::COUNT, S::COUNT}},
                                      {"NavIC L1", {S::IRN_L1, S::COUNT, S::COUNT, S::COUNT}}};
            for (const Name& n : L1) {
                bool any = false;
                for (S s : n.s) any = any || (s != S::COUNT && on[static_cast<size_t>(gnss::sig_index(s))]);
                if (any) lab += (lab.empty() ? "" : " / ") + std::string(n.nm);
            }
        }
        mon_.set_systems(lab);
    }

    // the clock groups' broadcast offsets to GPS time (system - GPS, s) for xsys.cpp: Galileo's
    // GGTO, BeiDou's BGTO (B-CNAV1) / A0GPS (D1 / D2), NavIC's MT26 / MT17. (GLONASS's tau_GPS
    // isn't used: GLONASS is never in a fix with GPS here - its own band)
    void set_bcast(double t_gps) {
        xc_.bcast.fill(NAN);
        double g;
        if (ggto_at(t_gps, &g)) xc_.bcast[1] = g;
        const gnss::TimeRefs& tr = rx_.ctx.tr;
        if (tr.bdgp) xc_.bcast[2] = tr.bdgp_a0;
        if (tr.irgp) xc_.bcast[4] = tr.irgp_a0;
        // a BeiDou - GPS offset far from what it is (tens of ns): NavIC's own check does the same
        if (tr.bdgp && std::fabs(tr.bdgp_a0) > 1e-6)
            spoof_.hint({"bds_bgto", 0, 1, fmt("BeiDou - GPS time offset broadcast %+.0f ns (normally tens of ns)", tr.bdgp_a0 * 1e9)}, now());
    }
    static bool enough(const std::vector<gnss::Meas>& v) { return static_cast<int>(v.size()) >= std::max(4, gnss::unknowns(v)); }

    // a decoder learnt who a satellite is (GLONASS: Rk+n -> its slot): its
    // table row, talker, map point and spoofing entry move to the new name
    void rekey(int old_key, int new_key) {
        const std::string a = gnss::sat_name(old_key);
        host.table_remove(a);
        trace_remove(a);
        host.talker_forget(a);
        auto it = rows_.find(a);
        if (it != rows_.end()) {
            if (it->second.on_map) host.map_remove(a);
            rows_.erase(it);
        }
        spoof_.rekey(old_key, new_key);
        if (auto nh = zen_hidden_.extract(old_key)) {
            nh.key() = new_key;
            zen_hidden_.insert(std::move(nh));
        }
    }

    // the array's antennas (array.hpp): the receiving ones once known, else every one
    std::vector<int> arr_ix(int m) const {
        std::vector<int> ix;
        if (arr_.known())
            for (int a : arr_.ants())
                if (a < m) ix.push_back(a);
        if (ix.empty() && !arr_.known())
            for (int a = 0; a < m; a++) ix.push_back(a);
        return ix;
    }
    int arr_m(int m) const { return static_cast<int>(arr_ix(m).size()); }
    // an m x m matrix's rows / columns of antennas ix
    static std::vector<std::complex<double>> sub_mat(const std::vector<std::complex<double>>& R, int m, const std::vector<int>& ix) {
        const size_t q = ix.size();
        std::vector<std::complex<double>> S(q * q);
        for (size_t a = 0; a < q; a++)
            for (size_t b = 0; b < q; b++) S[a * q + b] = R[static_cast<size_t>(ix[a] * m + ix[b])];
        return S;
    }
    // a capture of the array's antennas only
    static gnss::SpatialCap sub_cap(const gnss::SpatialCap& cp, int m, const std::vector<int>& ix) {
        gnss::SpatialCap s = cp;
        if (static_cast<int>(ix.size()) == m) return s;
        s.m = static_cast<int>(ix.size());
        s.R = sub_mat(cp.R, m, ix);
        return s;
    }
    // a talker of the array's antennas (t.m = q) as every tuner's: the others hold no signal, a
    // little noise (kraken_doa's MUSIC takes the VFO's antennas)
    void pad_talker(kp::Talker& t, int m) const {
        const std::vector<int> ix = arr_ix(m);
        const int q = static_cast<int>(ix.size());
        if (t.m != q || q == m || static_cast<int>(t.cov.size()) != q * q) return;
        std::vector<kp::cf> P(static_cast<size_t>(m * m), kp::cf(0, 0));
        double tr = 0;
        for (int a = 0; a < q; a++) {
            tr += t.cov[static_cast<size_t>(a * q + a)].real();
            for (int b = 0; b < q; b++) P[static_cast<size_t>(ix[static_cast<size_t>(a)] * m + ix[static_cast<size_t>(b)])] = t.cov[static_cast<size_t>(a * q + b)];
        }
        for (int k = 0; k < m; k++)
            if (std::find(ix.begin(), ix.end(), k) == ix.end()) P[static_cast<size_t>(k * m + k)] = kp::cf(static_cast<float>(0.01 * tr / std::max(1, q)), 0);
        t.m = m;
        t.cov = std::move(P);
    }

    // each satellite's per-antenna prompts -> its spatial covariance (by code)
    void captures(int m) {
        if (m < 2) return;
        const std::vector<std::complex<double>>& Rin = rx_.cov();
        // no array (one tuner receives): a capture every 10 s per satellite only - which tuners
        // receive is still judged (an antenna plugged in later), nothing else uses them
        const uint64_t every = arr_.known() && !arr_.array() ? 10000 : 1000;
        for (auto& c : rx_.ch) {
            if (c.st != gnss::ChState::TRACK) {
                c.cap_left = 0;
                c.cap_ready = false;
                continue;
            }
            if (c.cap_ready) {
                c.cap_ready = false;
                spatial_report(c, Rin, m);
            }
            // the next capture: 50 ms of every second (kraken_doa averages each
            // satellite's packets over 10 s) - at least 10 epochs (a 10 ms code:
            // 100 ms) and the 2 m spatial_report takes
            if (c.cap_left == 0 && !c.cap_ready && c.cn0 > 30 && c.ms() % every < 20)
                rx_.request_capture(c, std::max({10, 2 * m, 50 / c.pms}));
        }
    }

    // a satellite the audit found with no slot (Receiver::acq_sigs): its signature for the
    // spoofing checks (no talker: its direction from its orbit isn't known to be right)
    void acq_report(const gnss::AcqSig& a, int m) {
        if (arr_.known() && !arr_.array()) return;   // (no array: no signature)
        const std::vector<int> ix = arr_ix(m);
        const int q = static_cast<int>(ix.size());
        if (q < 2 || static_cast<int>(rx_.cov().size()) != m * m || a.cap.m != m) return;
        std::vector<std::complex<double>> R;
        bool clean = false;
        if (steering(sub_cap(a.cap, m, ix), sub_mat(rx_.cov(), m, ix), q, &R, &clean))
            spoof_.add_signature_acq(a.key, R, q, a.cn0, now(), clean, a.carrier_hz);
    }

    void spatial_report(gnss::Channel& c, const std::vector<std::complex<double>>& Rin, int m) {
        using cd = std::complex<double>;
        // which tuners receive: every antenna's SNR of this satellite
        if (static_cast<int>(Rin.size()) == m * m) arr_.add(c.cap, Rin, m, c.cn0, now());
        if (arr_.known() && !arr_.array()) return;   // (no array: no signature, no bearing)
        const std::vector<int> ix = arr_ix(m);
        const int q = static_cast<int>(ix.size());
        if (q < 2 || static_cast<int>(Rin.size()) != m * m) return;
        const gnss::SpatialCap cp = sub_cap(c.cap, m, ix);
        std::vector<cd> R;
        bool clean = false;
        if (!steering(cp, sub_mat(Rin, m, ix), q, &R, &clean)) return;
        // a satellite tracked on two signals reports its ranging one's (the other's signature is
        // kept beside it: xsys.cpp compares the two)
        if (beside_ranging(c)) {
            if (multi_) spoof_.add_signature_alt(c.key, R, q, c.cn0, now(), clean);
            return;
        }
        spoof_.add_signature(c.key, R, q, c.cn0, now(), clean);
        kp::Talker t;
        t.id = gnss::sat_name(c.key);
        const auto* sv = spoof_.sat(c.key);
        std::string lab = gnss::sys_name(c.sys());
        if (sv && sv->have_dir) lab += fmt2(" · az %.0f° el %.0f°", sv->az, sv->el);
        lab += fmt(" · %.0f dB-Hz", c.cn0);
        t.label = lab;
        t.start_s = rx_.time_of(static_cast<double>(cp.n0));
        t.end_s = rx_.time_of(static_cast<double>(cp.n1));
        t.packet = true;
        t.avg_s = 10;
        t.keep_s = 300;
        t.m = q;
        t.cov.resize(R.size());
        for (size_t i = 0; i < R.size(); i++) t.cov[i] = kp::cf(static_cast<float>(R[i].real()), static_cast<float>(R[i].imag()));
        pad_talker(t, m);
        // (a bearing only from an array known to receive: before that, one antenna and open
        // tuners would give every satellite one)
        if (arr_.array() && spoof_.signature_ok(c.key) && !zen_unsure(sv) && !near_zenith(c.key, sv)) host.talker(t);
    }
    // a satellite whose direction isn't known yet (no ephemeris / almanac) can't be judged by the
    // zenith rule: its talker waits when its signature is nearly in phase on every antenna -
    // |sum u|^2 / (M sum |u|^2) >= ZEN_INPHASE, a source near the zenith of a planar array (the
    // phases shrink with cos el; heimdall calibrates the antennas' phases): ~65 deg on the 0.08 m
    // UCA, whose limit is 66 (the placed sky's G14 at 75 deg was published 170 deg wrong for its
    // first 21 s, the Tokyo sky's J02 for 20 s). A line array's broadside satellites wait too (in
    // phase at any elevation). The others are published unjudged - holding every one back left the
    // 10 s jammer playbacks (no ephemeris in a loop) without a satellite bearing
    static constexpr double ZEN_INPHASE = 0.5;
    static double in_phase(const gnss::SatInfo& v) {
        std::complex<double> s = 0;
        double p = 0;
        for (const auto& q : v.u) {
            s += q;
            p += std::norm(q);
        }
        return v.u.empty() || p <= 0 ? 0 : std::norm(s) / (static_cast<double>(v.u.size()) * p);
    }
    bool zen_unsure(const gnss::SatInfo* sv) const {
        if (zen_opt_ >= 90 || !sv || sv->have_dir || sv->have_alm_el) return false;
        return in_phase(*sv) >= ZEN_INPHASE;
    }

    // the zenith rule's limit for the facts: the zenith option, else the array's own
    // (Spoof::zenith_of on the geometry fitted on the satellites: every azimuth right up to it;
    // the last good fit kept 5 min), else 70 deg. *why: where it came from
    double zen_limit(std::string* why = nullptr) const {
        if (zen_opt_ >= 0) {
            if (why) *why = zen_opt_ >= 90 ? "the zenith option off" : "the zenith option";
            return zen_opt_;
        }
        int n = 0;
        const double f = spoof_.zenith_fit(&n);
        if (f >= 0) {
            if (why) *why = fmt("the array fitted on %.0f satellites", n);
            return f;
        }
        if (why) *why = "the default: the array not fitted on the satellites yet";
        return 70;
    }
    // a satellite held back (2 deg / 3 deg of hysteresis; forgotten in kraken_doa when it crosses):
    // with the zenith option, above it; auto with the array fitted, where this array's
    // azimuth-only bearing of its direction would be > 10 deg off (Spoof::azimuth_error - a line
    // array's satellites near its axis too), or above 80 deg; auto without a fit, above 70 deg -
    // unless its signal comes from low down after all (a spoofer's copy: its bearing is the
    // spoofer's; Spoof::horizon_fit). *err: the error it would have (-1 = by elevation only)
    bool zen_holds(int key, const gnss::SatInfo* sv, bool hid, double* err = nullptr) const {
        if (err) *err = -1;
        // (its direction from its ephemeris, else an almanac; unknown: not judged)
        if (!sv || !(sv->have_dir || sv->have_alm_el)) return false;
        const double az = sv->have_dir ? sv->az : sv->alm_az, el = sv->have_dir ? sv->el : sv->alm_el;
        bool hold;
        if (zen_opt_ >= 0) hold = zen_opt_ < 90 && el > (hid ? zen_opt_ - 2 : zen_opt_);
        else if (spoof_.zenith_fit() >= 0) {
            const double e = spoof_.azimuth_error(az, el);
            if (err) *err = e;
            hold = el > (hid ? 78 : 80) || e > (hid ? 7 : 10);
        } else hold = el > (hid ? 68 : 70);
        return hold && spoof_.horizon_fit(key) < (hid ? 0.85 : 0.8);
    }
    bool near_zenith(int key, const gnss::SatInfo* sv) {
        const bool hid = zen_hidden_.count(key) > 0;
        if (!zen_holds(key, sv, hid)) {
            zen_hidden_.erase(key);
            return false;
        }
        zen_hidden_[key] = now();
        if (!hid) {
            host.talker_forget(gnss::sat_name(key));
        }
        return true;
    }

    // a capture's steering vector as a covariance (*R, m x m) and whether the satellite stands
    // clear of the noise and interference in it (*clean); false: not enough epochs / no Rin
    static bool steering(const gnss::SpatialCap& cp, const std::vector<std::complex<double>>& Rin, int m, std::vector<std::complex<double>>* Rout,
                         bool* clean_out) {
        // (at least 2 m snapshots: the m x m covariance of fewer is rank-deficient)
        if (cp.m != m || cp.epochs < std::max(10, 2 * m) || static_cast<int>(Rin.size()) != m * m) return false;
        using cd = std::complex<double>;
        // sum P P^H per epoch = the antennas' noise + jammer covariance per
        // sample x the samples (Rin: a jammer de-spread leaks into every
        // correlator from its own direction) + the satellite. Whitened by it,
        // the noise and the jammer are white and the satellite is the one
        // eigenvalue above 1; its eigenvector de-whitened is the satellite's
        // steering vector, whatever the jammer.
        // Not solved: a satellite inside the array's beam around a strong
        // SWEPT jammer comes out pulled towards it (30 deg from a +20 dB chirp
        // with the 0.08 m test array, whose beam is ~70 deg wide: 6-8 deg; a
        // noise jammer there: 0.5 deg) - the prompts hold a satellite x jammer
        // cross term. Tried without effect: whitening by the same code 511
        // chips off its peak (a "far" correlator - it also caught the other
        // spoofed PRNs' code sidelobes and pulled a spoofed satellite 6 deg
        // off), averaging the captures before the eigenvector, fitting the
        // jammer's power in the prompts themselves
        std::vector<cd> Rn(static_cast<size_t>(m * m)), Rp(static_cast<size_t>(m * m));
        for (size_t i = 0; i < Rn.size(); i++) {
            Rn[i] = Rin[i] * (cp.samples / cp.epochs);
            Rp[i] = cp.R[i] / static_cast<double>(cp.epochs);
        }
        const double neff = cp.epochs;
        std::vector<double> lr;
        std::vector<cd> Vr;
        gnss::herm_eig(Rn, m, &lr, &Vr);
        std::vector<cd> W(static_cast<size_t>(m * m), 0.0), Wi(static_cast<size_t>(m * m), 0.0);
        for (int a = 0; a < m; a++)
            for (int b = 0; b < m; b++)
                for (int k = 0; k < m; k++) {
                    const double l = std::max(lr[static_cast<size_t>(k)], 1e-30);
                    const cd v = Vr[static_cast<size_t>(a * m + k)] * std::conj(Vr[static_cast<size_t>(b * m + k)]);
                    W[static_cast<size_t>(a * m + b)] += v / std::sqrt(l);
                    Wi[static_cast<size_t>(a * m + b)] += v * std::sqrt(l);
                }
        std::vector<cd> T(static_cast<size_t>(m * m), 0.0), Rt(static_cast<size_t>(m * m), 0.0);
        for (int a = 0; a < m; a++)
            for (int b = 0; b < m; b++)
                for (int k = 0; k < m; k++) T[static_cast<size_t>(a * m + b)] += W[static_cast<size_t>(a * m + k)] * Rp[static_cast<size_t>(k * m + b)];
        for (int a = 0; a < m; a++)
            for (int b = 0; b < m; b++)
                for (int k = 0; k < m; k++)
                    Rt[static_cast<size_t>(a * m + b)] += T[static_cast<size_t>(a * m + k)] * std::conj(W[static_cast<size_t>(b * m + k)]);
        std::vector<double> lt;
        std::vector<cd> Vt;
        gnss::herm_eig(Rt, m, &lt, &Vt);
        double rest = 0;
        for (int k = 0; k < m - 1; k++) rest += lt[static_cast<size_t>(k)];
        rest /= m - 1;
        const double sig = lt[static_cast<size_t>(m - 1)] - rest;
        // well above the eigenvalues' own scatter over this many epochs
        const double scat = 1 / std::sqrt(neff);
        const bool clean = sig > 6 * scat && lt[static_cast<size_t>(m - 1)] - lt[static_cast<size_t>(m - 2)] > 4 * scat;
        std::vector<cd> a(static_cast<size_t>(m), 0.0);
        double na = 0;
        for (int i = 0; i < m; i++) {
            for (int k = 0; k < m; k++) a[static_cast<size_t>(i)] += Wi[static_cast<size_t>(i * m + k)] * Vt[static_cast<size_t>(k * m + m - 1)];
            na += std::norm(a[static_cast<size_t>(i)]);
        }
        na = std::sqrt(std::max(na, 1e-300));
        // its covariance: the steering vector, a little noise for MUSIC's noise
        // subspace (the diagonal real by construction: a a* left a rounding
        // residue in its imaginary part that depended on how the compiler fused it)
        std::vector<cd>& R = *Rout;
        R.assign(static_cast<size_t>(m * m), 0.0);
        for (int i = 0; i < m; i++)
            for (int k = 0; k < m; k++)
                R[static_cast<size_t>(i * m + k)] = i == k ? cd(std::norm(a[static_cast<size_t>(i)]) / (na * na) + 0.01, 0.0)
                                                           : a[static_cast<size_t>(i)] * std::conj(a[static_cast<size_t>(k)]) / (na * na);
        *clean_out = clean;
        return true;
    }

    // transmit times taken at one moment differ only by the transit times (~20
    // ms apart): satellites more than 0.1 s from the rest kept a time from
    // before a jump of the whole signal (a recording looping; a spoofer's
    // switch-over) - their frame sync too. The group confirmed by a frame
    // most recently stays; the others are left out until their next frame
    // (two such satellites cost the fix 20 s of every loop of the debug playback).
    // Within each clock group: its satellites' frames come at its system's pace
    // (GPS 6 s, Galileo / GLONASS 2 s, B1C 18 s) - across systems the freshest
    // frame would always be the fastest system's
    void consistent_times(std::vector<gnss::Channel*>& mch) {
        if (meas_.size() < 2) return;
        std::vector<char> keep(meas_.size(), 1);
        for (int g = 0; g < gnss::NUM_CLK; g++) {
            std::vector<size_t> idx;
            for (size_t i = 0; i < meas_.size(); i++)
                if (gnss::clock_group(meas_[i].sys) == g) idx.push_back(i);
            if (idx.size() >= 2) group_times(idx, mch, keep);
        }
        system_times(keep, mch);
        std::vector<gnss::Meas> kept;
        for (size_t i = 0; i < meas_.size(); i++)
            if (keep[i]) kept.push_back(meas_[i]);
        meas_ = kept;
    }

    // one clock group's satellites (meas_ indexes idx): the test above
    void group_times(const std::vector<size_t>& idx, std::vector<gnss::Channel*>& mch, std::vector<char>& keep) {
        std::vector<size_t> ord = idx;
        auto rel = [&](size_t i) { return gnss::wrap_week(meas_[i].t_gps() - meas_[idx[0]].t_gps()); };
        std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return rel(a) < rel(b); });
        std::vector<int> grp(meas_.size(), 0);
        int ng = 0;
        for (size_t k = 1; k < ord.size(); k++) {
            if (rel(ord[k]) - rel(ord[k - 1]) > 0.1) ng++;
            grp[ord[k]] = ng;
        }
        if (ng == 0) return;
        // each group's freshest frame (ms since it began) and its size
        std::vector<uint64_t> fresh(static_cast<size_t>(ng) + 1, UINT64_MAX);
        std::vector<int> size(static_cast<size_t>(ng) + 1, 0);
        for (size_t i : idx) {
            const auto g = static_cast<size_t>(grp[i]);
            const gnss::Channel& c = *mch[i];
            const uint64_t age = (c.ep - static_cast<uint64_t>(c.nav->ref_epoch())) * static_cast<uint64_t>(c.pms);
            fresh[g] = std::min(fresh[g], age);
            size[g]++;
        }
        size_t best = 0;
        for (size_t g = 1; g < fresh.size(); g++)
            if (fresh[g] < fresh[best] || (fresh[g] == fresh[best] && size[g] > size[best])) best = g;
        double tb = 0;
        for (size_t i : idx)
            if (static_cast<size_t>(grp[i]) == best) tb = rel(i);
        std::string who;
        double off = 0;
        for (size_t i : idx) {
            if (static_cast<size_t>(grp[i]) == best) continue;
            keep[i] = 0;
            who += (who.empty() ? "" : ", ") + gnss::sat_name(meas_[i].key);
            off = rel(i) - tb;
            mch[i]->nav->drop_time();
        }
        host.event(who + fmt(": transmit time %+.1f s off the other satellites'", off) +
                       " - left out until the next subframe (a jump of the whole signal?)",
                   30);
    }

    // between the clock groups the times agree to the inter-system biases (ns ..
    // us): a group more than 0.1 s from the one with the most satellites (GPS on
    // a tie) has one system's time wrong - faked, or misread - and is left out of
    // this fix; which one isn't known, so no satellite's time is dropped: it goes
    // to the spoofing checks. A faked (or misread) system time moves all its
    // satellites alike: only two or more off by the same (within SYSTIME_ALIKE_S: their
    // ranges differ, up to ~55 ms between a GEO's and a MEO's; 1 ms took a -0.5 s Galileo
    // spoofer's four satellites, 2-5 ms apart, for four misreads) say so.
    // A satellite off on its own says nothing of its system - its own frame misread
    // (a noise burst over B-CNAV1's subframe 1 left 2 of its 72 symbols: its CRC-less
    // SOH put C30 1782 s off, C29 810 s): its time is dropped (its next frames give it
    // again), no spoofing finding
    static constexpr double SYSTIME_ALIKE_S = 0.1;
    void system_times(std::vector<char>& keep, std::vector<gnss::Channel*>& mch) {
        std::array<int, gnss::NUM_CLK> n{};
        std::array<std::vector<double>, gnss::NUM_CLK> rel;
        std::vector<double> rel_i(meas_.size(), 0.0);
        size_t anchor = meas_.size();
        for (size_t i = 0; i < meas_.size(); i++)
            if (keep[i]) {
                if (anchor == meas_.size()) anchor = i;
                const int g = gnss::clock_group(meas_[i].sys);
                n[static_cast<size_t>(g)]++;
                rel_i[i] = gnss::wrap_week(meas_[i].t_gps() - meas_[anchor].t_gps());
                rel[static_cast<size_t>(g)].push_back(rel_i[i]);
            }
        int ref = 0, groups = 0;
        for (int g = 0; g < gnss::NUM_CLK; g++) {
            groups += n[static_cast<size_t>(g)] > 0;
            if (n[static_cast<size_t>(g)] > n[static_cast<size_t>(ref)]) ref = g;
        }
        if (groups < 2) return;
        const double tr = gnss::median(rel[static_cast<size_t>(ref)]);
        for (int g = 0; g < gnss::NUM_CLK; g++) {
            if (g == ref || !n[static_cast<size_t>(g)]) continue;
            const double off = gnss::median(rel[static_cast<size_t>(g)]) - tr;
            if (std::fabs(off) <= 0.1) continue;
            int alike = 0;
            for (double r : rel[static_cast<size_t>(g)]) alike += std::fabs(r - tr - off) <= SYSTIME_ALIKE_S;
            if (alike < 2) {
                for (size_t i = 0; i < meas_.size(); i++)
                    if (keep[i] && gnss::clock_group(meas_[i].sys) == g && std::fabs(rel_i[i] - tr) > 0.1) {
                        keep[i] = 0;
                        if (mch[i]->nav) mch[i]->nav->drop_time();
                        host.event(gnss::sat_name(meas_[i].key) + fmt(": transmit time %+.3f s off ", rel_i[i] - tr) +
                                       gnss::clock_group_name(ref) + "'s, no other satellite of its system with it - left out until its next frames (its time misread?)",
                                   30);
                    }
                continue;
            }
            for (size_t i = 0; i < meas_.size(); i++)
                if (keep[i] && gnss::clock_group(meas_[i].sys) == g) keep[i] = 0;
            const std::string txt = std::string(gnss::clock_group_name(g)) + fmt(" transmit times %+.3f s off ", off) +
                                    gnss::clock_group_name(ref) + "'s";
            host.event(txt + " - left out of the fix (one system's time faked or misread?)", 30);
            spoof_.system_time(txt, now());
        }
    }

    // the satellites the spatial test found arriving from ONE direction (spoof.cpp: a
    // spoofer's) leave a fix of several systems when the others still make one - a
    // spoofer of one system (BeiDou only, +6 dB) put the GPS + BeiDou fix 2.4 km off and
    // 2.3 km under the ground; GPS alone was right. One system alone keeps its fix (flagged).
    // So does a system two or more of whose PRNs show a second signal (the "two signals of one
    // PRN" finding: a spoofer's copies beside the genuine signals - which of the two a channel
    // holds isn't known, and the copies pull it): a GPS-only spoofer at +6 dB kept every GPS
    // satellite in the GPS + BeiDou + QZSS fix, residuals 13 m rms, the height 65 m off and
    // BeiDou - GPS -68 ns (one satellite left out by RAIM)
    void drop_alike() {
        std::array<bool, gnss::NUM_CLK> grp{};
        std::array<int, gnss::NUM_SYS> sec{};
        int groups = 0, alike = 0;
        std::vector<gnss::Meas> rest;
        // (counted over the tracked satellites: a channel the copy took over is left out of
        // this fix for its time - consistent_times - and would hide the system's finding)
        for (const auto& c : rx_.ch)
            if (c.st == gnss::ChState::TRACK && c.def->in_pvt && spoof_.second_now(c.key)) sec[static_cast<size_t>(c.sys())]++;
        for (const auto& q : meas_) {
            const auto g = static_cast<size_t>(gnss::clock_group(q.sys));
            groups += !grp[g];
            grp[g] = true;
            const gnss::SatInfo* sv = spoof_.sat(q.key);
            if (sv && sv->alike) alike++;
            else rest.push_back(q);
        }
        if (groups < 2) return;
        if (alike && enough(rest)) {
            meas_ = rest;
            host.event(fmt("%.0f satellite(s) arriving from one direction left out of the fix (spoofed?)", alike), 60);
        }
        std::vector<gnss::Meas> keep;
        std::string who;
        for (const auto& q : meas_)
            if (sec[static_cast<size_t>(q.sys)] < 2) keep.push_back(q);
        for (int s = 0; s < gnss::NUM_SYS; s++)
            if (sec[static_cast<size_t>(s)] >= 2) who += (who.empty() ? "" : ", ") + std::string(gnss::sys_name(static_cast<gnss::Sys>(s)));
        if (who.empty() || keep.size() == meas_.size() || !enough(keep)) return;
        meas_ = keep;
        host.event(who + " left out of the fix: two signals of several of its PRNs (spoofed?)", 60);
    }

    // where and when the receiver is, for the receiver's aided searches (signals
    // whose SigDef::acq_aid allows them - not GPS C/A or SBAS): the fix, else the
    // station's location and a tracked satellite's transmit time + a typical transit
    void update_aid() {
        gnss::Receiver::Aid a;
        const double* st = station();
        if (have_fix_) {
            a.pos_ok = true;
            a.pos_fix = true;
            a.pos = fix_.pos;
            a.time_ok = true;
            a.t_gps = fix_.t_rx;
            a.n = fix_n_;
        } else {
            if (st) {
                a.pos_ok = true;
                a.pos = gnss::lla_to_ecef(st[0], st[1], 0);
            }
            for (const auto& c : rx_.ch) {
                double t;
                if (c.st != gnss::ChState::TRACK || !rx_.tx_time(c, c.t_epoch, &t)) continue;
                const double g = gnss::sys_to_gpst(c.sys(), t, rx_.ctx.tr);
                if (!std::isfinite(g)) continue;
                a.time_ok = true;
                a.t_gps = g + 0.075;
                a.n = c.t_epoch;
                if (gnss::clock_group(c.sys()) == 0) break;   // (GPS time itself, else go on looking)
            }
        }
        rx_.aid = a;
    }

    // an unambiguous GPS week for the 10-bit LNAV / NavIC L5 weeks (gnss::week_near; D6 of the
    // real-data check: a 2013 recording was dated 2032 - the 2019-2038 era is assumed without one):
    // a system whose week is unambiguous - Galileo's 12 bits, BeiDou's 13, GLONASS's date - else
    // this PC's clock while it is trusted (pc_clock)
    void update_full_week() {
        int w = -1;
        for (const auto& c : rx_.ch) {
            if (c.st != gnss::ChState::TRACK || !c.nav) continue;
            const gnss::Sys s = c.sys();
            if (s != gnss::Sys::GAL && s != gnss::Sys::BDS && s != gnss::Sys::GLO) continue;
            const int g = c.nav->gps_week();
            if (g > 0) {
                w = g;
                break;
            }
        }
        gnss::TimeRefs& tr = rx_.ctx.tr;
        tr.full_week = w;
        tr.full_week_pc = false;
        if (w < 0 && pc_clock_) {
            const double u = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
            const int leap = tr.leap_known ? tr.leap : gnss::LEAP_DEFAULT;
            tr.full_week = static_cast<int>((u - 315964800.0 + leap) / gnss::WEEK_S);
            tr.full_week_pc = true;
        }
    }

    // the Fix row without a fix: what is missing - satellites with an ephemeris against the 3 + one
    // clock per system a fix needs (G1 with every tracked one's ephemeris and no fix said "waiting
    // for ephemerides": a 2.4 MHz window holds 4 of GLONASS's channels, 3 satellites in it), or with
    // nothing tracked what the band's signals need
    std::string no_fix_why(bool gps_only) const {
        int trk = 0, ok = 0, noeph = 0;
        int use = 0, relock = 0, notime = 0, weak = 0;   // (of ok: the fix's admission - measure())
        std::string unh;   // (with an ephemeris that flags them unhealthy: named - the Pi's G1 window 3 said
                           // "3 of 4 satellites have an ephemeris" with all 4 having one, R17 unhealthy)
        std::array<bool, gnss::NUM_CLK> grp{};
        bool glo = false;
        for (const auto& c : rx_.ch) {
            if (c.st == gnss::ChState::IDLE || !c.def->in_pvt) continue;
            trk++;
            glo = glo || c.sys() == gnss::Sys::GLO;
            const gnss::Eph* e = rx_.eph_of(c);
            noeph += !e;
            if (e && e->health != 0) unh += (unh.empty() ? "" : ", ") + gnss::sat_name(c.key);
            if (!e || e->health != 0) continue;
            ok++;
            grp[static_cast<size_t>(gnss::clock_group(c.sys()))] = true;
            if (c.st != gnss::ChState::TRACK || c.locked_ms < 500 || c.reconverging() || spoof_.coasting(c.key)) relock++;
            else if (!c.nav || !c.nav->time_known()) notime++;
            else if (c.cn0 < 28) weak++;
            else use++;
        }
        // (nothing tracked since the searches started - a cold start, a band change - and they have run
        // under NO_SAT_S: no antenna's text yet - the Pi's L1 said "no satellite (an active GNSS antenna
        // on the bias tee?)" 0-4 s after a band change, its first satellites at 6 s)
        if (trk == 0 && last_trk_t_ < srch_t0_ && now() - srch_t0_ < NO_SAT_S) return "none yet: searching for satellites";
        if (trk == 0 && (now() - last_trk_t_ < NO_SAT_S || rx_.gov_trim || rx_.gap_within(NO_SAT_S))) {
            // (the antenna's text only when the INPUT shows no satellite - searches that ran for
            // NO_SAT_S and found nothing -, not with satellites a moment ago: the Pi's Fix row said
            // "no satellite (an active GNSS antenna on the bias tee?)" for 11 frames of a CPU
            // starvation, its channels released by the governor and locking again)
            // (the CPU named only for a shortfall the governor measured - over GOV_HIGH, or the backlog
            // growing -, never for its cuts alone: a told gap - a retune's, heimdall's, kraken_doa's - cuts
            // the searches at once, and the Pi's Fix row flapped to "the CPU can't keep up" for 30 s after a
            // band switch at "CPU 9 %")
            // (the backlog counts only overflowing GOV_OVF_N windows in a row: an offline run after a
            // band change read 0 / 0.27 s window by window - one over GOV_LAG_S and growing, the next
            // at 0 - and named the CPU at "CPU 6 %")
            const bool short_cpu = gov_load_ > GOV_HIGH || gov_ovf_n_ >= GOV_OVF_N;
            if ((rx_.gov_trim || gov_scale_ < 1) && short_cpu) return "none: no satellite tracked now - the CPU can't keep up (the CPU row): locking again";
            return "none: no satellite tracked now - locking again";
        }
        if (trk == 0) {
            const std::vector<gnss::Sig>& sg = rx_.signals();
            const bool l1 = std::find(sg.begin(), sg.end(), gnss::Sig::GPS_CA) != sg.end();
            if (l1 || sg.empty())
                return gps_only ? "none: no satellite (an active GPS antenna on the bias tee?)" : "none: no satellite (an active GNSS antenna on the bias tee?)";
            std::string names;
            bool regional = true;
            for (gnss::Sig s : sg) {
                names += (names.empty() ? "" : ", ") + std::string(gnss::sig_def(s).name);
                regional = regional && gnss::sig_def(s).sys == gnss::Sys::IRN;
            }
            return "none: no satellite (an active antenna for " + names + " on the bias tee?" +
                   (regional ? " NavIC is a regional system, in view over India and around it)" : ")");
        }
        int ng = 0;
        for (bool g : grp) ng += g;
        const int need = 3 + std::max(1, ng);
        // (it goes inside the row's brackets: none of its own - "2 of 3 usable, 4 needed; R17 flagged
        // unhealthy by its own message")
        const std::string n = fmt("%.0f", ok) + fmt(unh.empty() ? " of %.0f satellites have an ephemeris, " : " of %.0f usable, ", trk) +
                              fmt("%.0f needed", need) + (ng > 1 ? ": 3 + a clock per system" : "") +
                              (unh.empty() ? std::string() : "; " + unh + " flagged unhealthy by " + (unh.find(',') == std::string::npos ? "its" : "their") + " own message");
        // (the field's "no solution (8 of 9 satellites have an ephemeris)" after input gaps: they had,
        // but the fix takes only those locked, with their time, at 28 dB-Hz or more)
        if (ok >= need && use < need) {
            std::string w;
            auto add = [&](int k, const char* what) {
                if (k > 0) w += (w.empty() ? "" : ", ") + fmt("%.0f ", k) + what;
            };
            add(relock, "locking again");
            add(notime, "waiting for their time");
            add(weak, "under 28 dB-Hz");
            return "none yet: " + fmt("%.0f of ", use) + fmt("%.0f satellites usable, ", ok) + fmt("%.0f needed", need) + " (" + w + ")";
        }
        if (ok >= need) return "none yet: no solution (" + n + ")";
        if (noeph > 0) return "none yet: waiting for ephemerides (" + n + "; up to 30 s per satellite)";
        // every one tracked has its ephemeris: too few satellites, not too little time
        if (glo)
            return "none: too few satellites (" + n + ") - a 2.4 MHz window holds 4 of GLONASS's frequency channels: another window (glo_window) may hold more";
        return "none: too few satellites (" + n + ")";
    }

    void pvt() {
        // the receiver's data worth: the strongest OSNMA sender keeps its slot whatever its health,
        // two while the key / KROOT is missing (one page lost in a sub-frame loses that block)
        rx_.osnma_need = gnss::inav::osnma_needs_data(rx_.ctx);
        if (!rx_.osnma_sender)
            rx_.osnma_sender = [this](int key) { return gnss::sat_sys(key) == gnss::Sys::GAL ? gnss::inav::sends_osnma(rx_.ctx, gnss::sat_num(key)) : 0; };
        // (samples lost upstream, seen first as channels' times jumping alike: before the fix
        // takes their ranges - Spoof::first_sign / coasting)
        spoof_.first_sign(rx_, now());
        lost_registered();
        update_full_week();
        update_aid();
        // a common receive instant: the earliest epoch still to come
        double nr = 1e300;
        for (const auto& c : rx_.ch)
            if (c.st == gnss::ChState::TRACK && c.nav && c.nav->time_known()) nr = std::min(nr, c.t_epoch);
        meas_.clear();
        std::vector<gnss::Channel*> mch;
        // the corrections' receiver position (pierce points): the last fix, before
        // one the station's location (a first BeiDou fix lacked its ionosphere: 5-11 m off)
        const double* stp = station();
        const gnss::Vec3 st_pos = stp ? gnss::lla_to_ecef(stp[0], stp[1], 0) : gnss::Vec3{};
        const gnss::Vec3* corr_pos = have_fix_ ? &fix_.pos : stp ? &st_pos : nullptr;
        if (nr < 1e299) {
            for (auto& c : rx_.ch) {
                if (c.st != gnss::ChState::TRACK || !c.def->in_pvt || !c.nav || !c.nav->time_known() || c.locked_ms < 500 || c.cn0 < 28)
                    continue;
                if (spoof_.coasting(c.key)) continue;   // (its time from before samples were lost: Spoof::coasting)
                const gnss::Eph* eph = rx_.eph_of(c);
                if (!eph || eph->health != 0) continue;
                double t;
                if (!rx_.tx_time(c, nr, &t)) continue;
                // an ephemeris kept from before a loss: only while it is fresh
                if (gnss::eph_stale(*eph, t)) continue;
                // the system's time -> GPS time (GLONASS: by its date, else near the last fix)
                const double tg = gnss::sys_to_gpst(c.sys(), t, rx_.ctx.tr, have_fix_ ? fix_.t_rx : NAN);
                if (!std::isfinite(tg)) continue;
                gnss::Meas q;
                q.key = c.key;
                q.sys = c.sys();
                q.t_tx = t;
                q.to_gpst = tg - t;
                q.doppler = c.doppler_avg();
                q.cn0 = c.cn0;
                q.lambda = gnss::C / c.carrier_hz;
                q.iono_scale = (gnss::L1_HZ / c.carrier_hz) * (gnss::L1_HZ / c.carrier_hz);
                q.eph = eph;
                // corrections a module registered (SBAS ...: none so far)
                gnss::correct_meas(rx_.ctx, q, corr_pos);
                meas_.push_back(q);
                mch.push_back(&c);
                if (c.nav->gps_week() > 0) {
                    // the week is its time reference's (the frame's start): the fix
                    // may lie past the week's turn since (week_t_)
                    week_ = c.nav->gps_week();
                    double tr;
                    week_t_ = NAN;
                    if (c.nav->ref_epoch() >= 0 && c.nav->time_at(c.nav->ref_epoch(), &tr)) {
                        const double per = gnss::sys_period_s(c.sys());
                        tr = std::fmod(tr, per);
                        week_t_ = gnss::sys_to_gpst(c.sys(), tr < 0 ? tr + per : tr, rx_.ctx.tr, have_fix_ ? fix_.t_rx : NAN);
                    }
                }
            }
        }
        consistent_times(mch);
        // (every system's satellites, for the checks across systems: before the one-direction
        // PRNs and the second-signal systems leave the fix)
        const std::vector<gnss::Meas> all = multi_ ? meas_ : std::vector<gnss::Meas>{};
        drop_alike();
        // the start of the fix's iteration: the last fix carried on (nr: none without a time)
        double guess = 0;
        const gnss::Vec3* pg = nullptr;
        if (have_fix_ && nr < 1e299) {
            const double ds = (nr - fix_n_) / gnss::FS;
            guess = gnss::wrap_week(fix_.t_rx + ds * (1 - fix_.drift_hz / gnss::L1_HZ));
            if (guess < 0) guess += gnss::WEEK_S;
            pg = &fix_.pos;
        }
        // beside other systems: each system's own position (a system far from the station's /
        // the others' leaves the fix) - xsys.cpp
        if (multi_) {
            xh_.clear();
            xc_.positions(all, rx_.ctx.iu, guess, pg, station(), fixes_ == 0);
            std::vector<gnss::Meas> keep;
            for (const auto& q : meas_)
                if (!xc_.left_out(q.sys)) keep.push_back(q);
            const bool applied = keep.size() < meas_.size() && enough(keep);
            if (applied) {
                meas_ = keep;
                host.event(xc_.left_out_names() + " left out of the fix: its own position / time disagrees with the others' (spoofed?)", 60);
            }
            xc_.position_hints(station(), meas_, &xh_);
            for (const auto& h : xh_) spoof_.hint(h, now());
        }
        // before a fix: the receiver oscillator's offset from the satellites
        // with an ephemeris and the station's location (their Doppler is known
        // there) - the acquisition then searches +-5 kHz instead of +-10
        const double* st = station();
        if (!have_fix_ && st && !meas_.empty()) {
            const gnss::Vec3 pos = gnss::lla_to_ecef(st[0], st[1], 0);
            std::vector<double> d;
            for (const auto& q : meas_) {
                gnss::Vec3 p, v;
                double dtc;
                gnss::sat_pos(*q.eph, q.t_tx, &p, &dtc, &v);
                const gnss::Vec3 u = (1.0 / gnss::norm(p - pos)) * (p - pos);
                const double dc = -gnss::dot(v, u) / q.lambda - q.doppler;
                d.push_back(q.lambda == gnss::LAMBDA ? dc : dc * (q.lambda / gnss::LAMBDA));   // (at L1)
            }
            const double c = gnss::median(std::move(d));   // (one per measurement: never empty)
            if (std::fabs(c) < 20000) rx_.clock_hz = c;
        }
        // 3 + a receiver clock per system group present
        const int need = std::max(4, gnss::unknowns(meas_));
        if (static_cast<int>(meas_.size()) < need) {
            if (have_fix_ && now() - rx_.time_of(fix_n_) > 10) {
                have_fix_ = false;
                host.event(need > 4 ? fmt("No fix: fewer than %.0f satellites with an ephemeris (3 + a receiver clock per system)", need)
                                    : std::string("No fix: fewer than 4 satellites with an ephemeris"),
                           0.0);
            }
            // beside other systems / in a band of its own: the time at the station's location from
            // the satellites there are, their ranges against each other there - xsys.cpp
            if (multi_ && st && !meas_.empty() && nr < 1e299) {
                set_bcast(meas_[0].t_gps());
                xh_.clear();
                xc_.timing(meas_, rx_.ctx.iu, st, nr, now(), need, &xh_);
                double lt = 0, ls = 0;
                if (xc_.take_lost(&lt, &ls)) lost_step(lt, ls);
                for (const auto& h : xh_) spoof_.hint(h, now());
            } else {
                xc_.no_timing();
            }
            return;
        }
        gnss::Fix f;
        if (!gnss::solve(meas_, rx_.ctx.iu, guess, pg, &f) || f.used < 4 || f.pdop > 50 || !std::isfinite(f.lat)) {
            if (have_fix_ && now() - rx_.time_of(fix_n_) > 10) {
                have_fix_ = false;
                rx_.fix_worth.clear();
            }
            xc_.no_timing();
            return;
        }
        const bool first = !have_fix_ && fixes_ == 0;
        // the clock checks compare two fixes only across a satellite tracked
        // all the while (after the whole signal was gone - a restart, a
        // recording looping - the time may start anew)
        bool cont = false;
        if (have_fix_)
            for (const auto& c : rx_.ch)
                if (c.st == gnss::ChState::TRACK && rx_.time_of(c.t_epoch) - c.ms() * 1e-3 < rx_.time_of(fix_n_)) cont = true;
        spoof_.fix(f, nr / gnss::FS, cont ? &fix_ : nullptr, cont ? fix_n_ / gnss::FS : 0);
        {
            double lt = 0, ls = 0;
            if (spoof_.take_lost(&lt, &ls)) lost_step(lt, ls);
        }
        fix_ = f;
        fix_n_ = nr;
        if (!have_fix_) {
            host.event(std::string(first ? "First fix" : "Fix again") + fmt2(": %.5f, %.5f", f.lat, f.lon) +
                           fmt(", %.0f m", f.h) + fmt(" (%.0f satellites", f.used) + fmt(", HDOP %.1f)", f.hdop),
                       0.0);
        }
        have_fix_ = true;
        fixes_++;
        set_fix_worth();
        // the oscillator's offset narrows the search for the other satellites
        if (f.have_vel) rx_.clock_hz = f.drift_hz;
        if (f.excluded)
            host.event("RAIM: " + gnss::sat_name(f.excluded) + fmt(" left out of the fix (residual %.0f m)", f.excluded_resid), 60);
        // beside other systems: each system's time against the others' and the broadcast offsets
        if (multi_) {
            set_bcast(f.t_rx);
            xh_.clear();
            xc_.times(f, meas_, all, rx_.ctx.iu, station(), now(), &xh_);
            for (const auto& h : xh_) spoof_.hint(h, now());
        }
    }

    // the broadcast GST - GPST (GGTO, I/NAV word 10: A0G + A1G (t - t0G), WN0G its 6 week LSBs) at
    // GPS time t (s of week, the fix's week); false when none was decoded
    bool ggto_at(double t, double* out) const {
        const gnss::TimeRefs& tr = rx_.ctx.tr;
        if (!tr.ggto || week_ <= 0) return false;
        const int wk = week_ + (std::isfinite(week_t_) && t < week_t_ - gnss::WEEK_S / 2 ? 1 : 0) - gnss::inav::GAL_GPS_WEEK_OFF;
        int dw = ((wk - tr.ggto_wn) % 64 + 64) % 64;
        if (dw >= 32) dw -= 64;
        *out = tr.ggto_a0 + tr.ggto_a1 * (t - tr.ggto_t0 + static_cast<double>(dw) * gnss::WEEK_S);
        return true;
    }
    // (the measured offsets against the broadcast ones - GGTO's among them: xsys.cpp, XCheck::times)

    // the receiver's GST estimate for the OSNMA time-synchronisation rule: the PC clock (when
    // pc_clock is on) or an AUTHENTICATED Galileo fix, else unknown (NaN). GST = GPS time minus
    // the 1024-week epoch offset, with the leap seconds (GPS - UTC) for the PC clock
    void update_osnma_time() {
        double gst = NAN, at = now();
        const int leap = rx_.ctx.tr.leap_known ? rx_.ctx.tr.leap : gnss::LEAP_DEFAULT;
        if (pc_clock_) {
            const double u = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
            gst = u - 315964800.0 + leap - static_cast<double>(gnss::inav::GAL_GPS_WEEK_OFF) * gnss::WEEK_S;
        } else if (have_fix_ && week_ > 0) {
            const auto* os = gnss::inav::find_osnma(rx_.ctx);
            bool gal_in_fix = false;
            for (const auto& q : meas_)
                if (q.sys == gnss::Sys::GAL) gal_in_fix = true;
            // normally only an already-AUTHENTICATED fix seeds the coarse time (a plain fix's time
            // could be spoofed, defeating replay detection). osnma_cold_start takes the receiver's
            // OWN decoded GNSS time instead - the cold-start coarse time of a receiver with no PC
            // clock / NTP (and the only way to test OSNMA on an offline recording, whose scene time
            // is not the wall clock): a replayed signal is then not caught until a trusted clock is
            // available. The fix's time is that of ITS receive sample (up to 10 s old): at = then, so
            // rx_gst runs on with host.time() from there (it was paired with now: behind by the fix's
            // age - the unsafe direction for TESLA). The fix past the week's turn: the next week
            // (cold start: any fix's time - a GPS / QZSS-only fix gave "no receiver time" on a recording)
            if ((gal_in_fix && os && os->authenticated) || osnma_cold_) {
                const int wk = week_ + (std::isfinite(week_t_) && fix_.t_rx < week_t_ - gnss::WEEK_S / 2 ? 1 : 0);
                gst = static_cast<double>(wk - gnss::inav::GAL_GPS_WEEK_OFF) * gnss::WEEK_S + fix_.t_rx;
                at = rx_.time_of(fix_n_);
            }
        }
        rx_.ctx.rx_gst = gst;
        rx_.ctx.rx_gst_host = at;
    }

    void outputs(int m) {
        for (auto it = zen_hidden_.begin(); it != zen_hidden_.end();) {
            bool tracked = false;
            for (const auto& c : rx_.ch) tracked = tracked || (c.st != gnss::ChState::IDLE && c.key == it->first);
            if (tracked) it->second = now();
            if (now() - it->second > ZEN_GRACE_S) it = zen_hidden_.erase(it);
            else ++it;
        }
        // satellites
        std::map<int, const gnss::Meas*> mm;
        for (const auto& q : meas_) mm[q.key] = &q;
        int trk = 0, eph = 0;
        std::array<int, gnss::NUM_SYS> nsys{};
        std::map<std::string, bool> live;
        for (const auto& c : rx_.ch) {
            if (c.st == gnss::ChState::IDLE) continue;
            trk++;
            nsys[static_cast<size_t>(c.sys())]++;
            const gnss::Eph* e = rx_.eph_of(c);
            if (e) eph++;
            const std::string id = chan_id(c);
            // (a pull-in shows no row - nor keeps one of its satellite's alive -: its row comes at
            // TRACK. One that never locked, a search's false alarm, ended with no event: the Pi's J05 /
            // G23 rows vanished in pull-in, E36's "lost" row came back as a pull-in and went "lost"
            // again with nothing in the log)
            if (c.st == gnss::ChState::PULL_IN) continue;
            live[id] = true;
            const gnss::Meas* q = mm.count(c.key) && c.def->in_pvt ? mm[c.key] : nullptr;
            const auto* sv = spoof_.sat(c.key);
            std::string az, el;
            if (sv && sv->have_dir) {
                az = fmt("%.0f", sv->az);
                el = fmt("%.0f", sv->el);
            }
            std::string data;
            if (e) data = "IODE " + std::to_string(e->iode) + (e->health ? " UNHEALTHY" : "");
            else if (c.nav && c.nav->time_known()) data = std::to_string(c.nav->frames) + " " + frame_word(c.sys());
            std::string state = state_name(c);
            if (q && q->used) state = "in fix";
            const std::string checks = spoof_.sat_flags(c.key);
            const bool sb = c.sys() == gnss::Sys::SBAS;
            // (a second signal holding its satellite's row alone - G28's L1C with no L1 C/A - shows its
            // tag: the events name it G28-L1C, and the Pi's "G28 ... overlay sync" row read as the C/A one)
            const std::string label = sb ? id + " (SBAS)" : (!c.def->in_pvt && id == gnss::sat_name(c.key) ? id + "-" + c.def->tag : id);
            host.table_row(id, {label, state, fmt("%.1f", c.cn0), fmt("%+.0f", c.doppler()), az, el, data,
                                q && q->used ? fmt("%+.1f", q->resid) : "", checks});
            trace_row(id, state, c.cn0, data);
            // (GNSS_RES_TRACE=1, a test: each measurement's residual per fix - a BOC side peak is
            // +-146.5 m, half a chip)
            static const bool res_trace = getenv("GNSS_RES_TRACE") != nullptr;
            if (res_trace && q) fprintf(stderr, "RES %.1f %s %+.1f %d %.1f\n", now(), id.c_str(), q->resid, q->used ? 1 : 0, c.cn0);
            std::vector<std::pair<std::string, std::string>> det;
            if (c.sys() == gnss::Sys::GPS && c.sig == gnss::Sig::GPS_CA) det.push_back({"PRN", std::to_string(c.prn) + " (GPS)"});
            else if (sb) det.push_back({"PRN", std::to_string(c.prn) + " (SBAS geostationary)"});
            else if (c.sys() == gnss::Sys::GLO) det.push_back({"Channel", fmt("k %+.0f", c.prn) + " (" + c.def->name + ")"});
            else det.push_back({"PRN", std::to_string(c.prn) + " (" + c.def->name + ")"});
            det.push_back({"Tracking", std::string(state) + fmt(", %.1f s", c.ms() / 1000.0)});
            det.push_back({"C/N0", fmt("%.1f dB-Hz", c.cn0)});
            det.push_back({"Doppler", fmt("%+.1f Hz", c.doppler())});
            det.push_back({"Phase lock", fmt("%.2f", c.pli)});
            if (c.nav && gnss::navdec_available(c.sig)) {   // (not the symbol-sync stand-in: it decodes nothing)
                std::string fw = frame_word(c.sys());
                fw[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(fw[0])));
                det.push_back({fw, std::to_string(c.nav->frames) + (c.nav->frame_fail ? fmt(" (%.0f with parity errors)", c.nav->frame_fail) : "")});
                if (e) {
                    det.push_back({"Ephemeris", "IODE " + std::to_string(e->iode) + ", toe " + fmt("%.0f s", e->toe) + ", URA " +
                                                    std::to_string(e->ura) + (e->health ? ", unhealthy" : ", healthy")});
                    if (e->kind == gnss::Eph::Kind::KEPLER)
                        det.push_back({"Orbit", fmt("sqrt(A) %.3f m^0.5", e->sqrta) + fmt(", e %.5f", e->e) + fmt(", i %.2f°", e->i0 * 180 / M_PI)});
                }
                if (c.nav->time_jumps)
                    det.push_back({"⚠ Time jumps", fmt("%.0f", c.nav->time_jumps) + fmt(" (last %+.3f s)", c.nav->last_jump_s)});
                if (c.nav->auth)
                    det.push_back({c.nav->auth > 0 ? "Authentication" : "⚠ Authentication",
                                   std::string(*c.nav->auth_by ? c.nav->auth_by : "navigation data") +
                                       (c.nav->auth > 0 ? ": authenticated" : ": FAILED")});
                for (const auto& l : c.nav->details()) det.push_back(l);
            }
            if (q) {
                det.push_back({"Pseudorange residual", fmt("%+.1f m", q->resid) + (q->used ? "" : " (not used)")});
                det.push_back({"Doppler residual", fmt("%+.1f Hz", q->dop_resid)});
            }
            if (sv) {
                if (sv->have_dir) det.push_back({"Direction (ephemeris)", fmt2("azimuth %.1f°, elevation %.1f°", sv->az, sv->el)});
                if (sv->sig_n) det.push_back({"Spatial signature", fmt("%.0f captures", sv->sig_n) + fmt(", %.0f %% one direction", 100 * sv->sig_q)});
            }
            if (zen_hidden_.count(c.key) && sv) {
                double e;
                zen_holds(c.key, sv, true, &e);
                det.push_back({"Bearing (DoA)", fmt("none: at %.0f° elevation", sv->have_dir ? sv->el : sv->alm_el) +
                                                    (e >= 0 ? fmt(", this array's azimuth-only bearing would be %.0f° off", e)
                                                            : fmt(", above %.0f°", zen_limit()) + " - the array's azimuth-only bearing isn't usable there")});
            } else if (sv && sv->sig_n && zen_unsure(sv))
                det.push_back({"Bearing (DoA)", fmt("none yet: in phase on every antenna (%.2f - near the zenith?) and its direction ", in_phase(*sv)) +
                                                    "(ephemeris / almanac) not known yet"});
            for (const auto& l : spoof_.sat_detail(c.key)) det.push_back(l);
            host.table_detail(id, det);
            // its sub-satellite point: the DF panel compares the bearing with it
            Row& r = rows_[id];
            r.sat = gnss::sat_name(c.key);
            r.label = label;
            r.tracked = r.tracked || c.st == gnss::ChState::TRACK;
            r.lost_t = -1;
            if (sats_map_ && sv && sv->have_pos && !beside_ranging(c)) {   // (one point per satellite)
                kp::MapPoint p;
                p.id = id;
                p.lat = sv->sub_lat;
                p.lon = sv->sub_lon;
                p.label = id;
                p.kind = "point";
                p.altitude_m = static_cast<float>(sv->alt_m);
                p.info = "Satellite: " + id + " (" + gnss::sys_name(c.sys()) + ")" + fmt("\nC/N0: %.1f dB-Hz", c.cn0) +
                         fmt2("\nAzimuth / elevation: %.1f° / %.1f°", sv->az, sv->el) +
                         "\nPosition: the sub-satellite point (the satellite is overhead there)";
                p.ttl_s = 60;
                host.map_point(p);
                r.on_map = true;
            } else if (r.on_map && beside_ranging(c)) {   // (its satellite's own point is there now)
                host.map_remove(id);
                r.on_map = false;
            }
        }
        for (auto it = rows_.begin(); it != rows_.end();) {
            Row& r = it->second;
            if (live.count(it->first)) {
                ++it;
                continue;
            }
            if (r.on_map) host.map_remove(it->first);
            r.on_map = false;
            // a second signal's row renamed (its satellite's ranging signal lost / back: J02-L1S <->
            // J02), a pull-in that never locked (a false alarm of the search) and a lost row's time
            // over: gone now; else the row says "lost" (searched again - the event log tells if found)
            if (live.count(r.sat) || !r.tracked || (r.lost_t >= 0 && now() - r.lost_t >= LOST_ROW_S)) {
                host.table_remove(it->first);
                trace_remove(it->first);
                it = rows_.erase(it);
                continue;
            }
            if (r.lost_t < 0) {
                r.lost_t = now();
                host.table_row(it->first, {r.label.empty() ? it->first : r.label, "lost", "", "", "", "", "", "", ""});
                host.table_detail(it->first, {{"Tracking", "lost - searched again"}});
                trace_row(it->first, "lost", 0, "");
            }
            ++it;
        }
        // per system: the band's own (searched: on L1 GPS and SBAS; on L5 NavIC alone - "0 GPS, 0
        // SBAS" there named systems it never searches), the others when tracked
        std::array<bool, gnss::NUM_SYS> band_sys{};
        for (gnss::Sig s : rx_.signals()) band_sys[static_cast<size_t>(gnss::sig_def(s).sys)] = true;
        std::string per;
        for (gnss::Sys s : {gnss::Sys::GPS, gnss::Sys::SBAS, gnss::Sys::GAL, gnss::Sys::BDS, gnss::Sys::QZSS, gnss::Sys::GLO, gnss::Sys::IRN})
            if (nsys[static_cast<size_t>(s)] || band_sys[static_cast<size_t>(s)])
                per += (per.empty() ? " (" : ", ") + fmt("%.0f ", nsys[static_cast<size_t>(s)]) + gnss::sys_name(s);
        fact("Satellites", fmt("%.0f tracked", trk) + (per.empty() ? "" : per + ")") + fmt(", %.0f with an ephemeris", eph));
        option_states(nsys);
        // the signals searched, when it is more than GPS L1 C/A + SBAS (or none:
        // why - the band's signals not supported yet, or their systems off)
        bool gps_only = true;
        {
            std::string sl;
            bool other = rx_.signals().empty();
            for (gnss::Sig s : rx_.signals()) {
                sl += (sl.empty() ? "" : ", ") + std::string(gnss::sig_def(s).name);
                other = other || (s != gnss::Sig::GPS_CA && s != gnss::Sig::SBAS_L1);
            }
            gps_only = !other;
            std::string why = "none - no signal of a system turned on is in the VFO's band";
            if (sl.empty()) {
                std::string ns;
                for (gnss::Sig s : gnss::sigs_in_band(rx_.rf_hz()))
                    if (!gnss::code_available(s) && sys_on_[static_cast<size_t>(gnss::sig_def(s).sys)])
                        ns += (ns.empty() ? "" : ", ") + std::string(gnss::sig_def(s).name);
                if (!ns.empty()) why = "none - " + ns + ": not supported yet";
            }
            // (sent only when it changes: GPS alone never sends it, as before)
            const std::string v = !other ? "" : sl.empty() ? why : sl;
            if (v != signals_fact_) host.fact("Signals", v);
            signals_fact_ = v;
        }
        // the fix
        const double* st = station();
        if (have_fix_) {
            const gnss::Fix& f = fix_;
            int nsy = 0;
            std::string per_sys;
            for (int s = 0; s < gnss::NUM_SYS; s++)
                if (f.used_sys[static_cast<size_t>(s)]) {
                    nsy++;
                    per_sys += (per_sys.empty() ? "" : ", ") + fmt("%.0f ", f.used_sys[static_cast<size_t>(s)]) + gnss::sys_name(static_cast<gnss::Sys>(s));
                }
            fact("Fix", fmt("3D, %.0f satellites", f.used) + (nsy > 1 ? " (" + per_sys + ")" : "") +
                                 (f.excluded ? " (" + gnss::sat_name(f.excluded) + " left out)" : ""));
            fact("Position", fmt2("%.6f, %.6f", f.lat, f.lon) + fmt(", %.0f m (ellipsoid)", f.h));
            fact("Accuracy", fmt("HDOP %.1f", f.hdop) + fmt(", VDOP %.1f", f.vdop) + fmt(", residuals %.1f m rms", f.rms));
            if (f.have_vel) {
                const double sp = std::hypot(f.ve, f.vn);
                double crs = std::atan2(f.ve, f.vn) * 180 / M_PI;
                if (crs < 0) crs += 360;
                fact("Velocity", fmt("%.2f m/s", sp) + (sp > 0.5 ? fmt(" course %.0f°", crs) : "") + fmt(", vertical %+.2f m/s", f.vu));
                // the systems' time offsets as measured (beyond their whole seconds, + the receiver's
                // group delay differences): a system's clock unknown is the receiver clock MINUS its
                // time's offset, so system - reference time = -isb (shown as +isb it had GGTO's
                // opposite sign); Galileo's beside the broadcast GGTO (word 10)
                std::string isb;
                for (int g = 0; g < gnss::NUM_CLK; g++)
                    if (f.group_on[static_cast<size_t>(g)] && g != f.ref_group) {
                        const double off_ns = -f.isb_s[static_cast<size_t>(g)] * 1e9;
                        isb += std::string("; ") + gnss::clock_group_name(g) + " - " + gnss::clock_group_name(f.ref_group) +
                               fmt(" time %+.1f ns", off_ns);
                        if (g == gnss::clock_group(gnss::Sys::GAL) && f.ref_group == 0) {
                            double ggto = NAN;
                            if (ggto_at(f.t_rx, &ggto)) isb += fmt(" (GGTO broadcast %+.1f ns)", ggto * 1e9);
                        } else if (f.ref_group == 0 && (g == 2 || g == 4)) {
                            // (BeiDou's BGTO / A0GPS, NavIC's MT26 / MT17)
                            const gnss::TimeRefs& tr = rx_.ctx.tr;
                            if (g == 2 && tr.bdgp) isb += fmt(" (broadcast %+.1f ns)", tr.bdgp_a0 * 1e9);
                            if (g == 4 && tr.irgp) isb += fmt(" (broadcast %+.1f ns)", tr.irgp_a0 * 1e9);
                        }
                    }
                fact("Receiver clock", fmt("%+.3f ppm", f.drift_hz / gnss::L1_HZ * 1e6) + fmt(" (%+.0f Hz at L1)", f.drift_hz) + isb);
            }
            if (st) fact("Distance from station", fmt("%.0f m", gnss::ground_dist_m(st[0], st[1], f.lat, f.lon)));
            if (week_ > 0) {
                // (the fix past the week's turn since the decoder's frame: the next week)
                const int wk = week_ + (std::isfinite(week_t_) && f.t_rx < week_t_ - gnss::WEEK_S / 2 ? 1 : 0);
                // (GPS's page 18; else another system's UTC parameters in TimeRefs - BeiDou's BDT - UTC +
                // 14 s, NavIC MT9 / MT26, QZSS's page ...)
                const bool lk = rx_.ctx.iu.utc || rx_.ctx.tr.leap_known;
                const int leap = rx_.ctx.iu.utc ? rx_.ctx.iu.dtls : lk ? rx_.ctx.tr.leap : gnss::LEAP_DEFAULT;
                fact("GPS time", gps_utc(wk, f.t_rx, leap) + " UTC" + fmt(" (week %.0f", wk) + fmt(", TOW %.1f s)", f.t_rx) +
                                          (lk ? "" : " - leap seconds assumed"));
                if (pc_clock_) {
                    const double unix_gps = 315964800.0 + wk * gnss::WEEK_S + f.t_rx - leap;
                    // (offline tests: GNSS_PC_T0 = the scene's Unix time at Host time 0 - a PC clock that
                    // runs with the samples, not the wall; with GNSS_PC_WALL=1 it runs with the wall
                    // from the first input on: a paced feed's lateness counts as a live one's)
                    static const char* pc_t0 = getenv("GNSS_PC_T0");
                    static const bool pc_wall = pc_t0 && getenv("GNSS_PC_WALL") && atoi(getenv("GNSS_PC_WALL")) == 1;
                    const bool sample_clk = pc_t0 && !pc_wall;
                    const double pc = pc_wall  ? atof(pc_t0) + (wall_s() - late_wall0_)
                                      : pc_t0 ? atof(pc_t0) + now()
                                              : std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
                    // (a fix whose time ADVANCES with the samples since the last one: a fix that
                    // stands still - held, or coasted through an outage - says nothing about GPS
                    // time; it read -1 s a second after a takeover and -13.5 s after a burst
                    // under load)
                    const bool fresh = pc_prev_t_ >= 0 && now() - pc_prev_t_ <= 2.5 &&
                                       std::fabs((unix_gps - pc_prev_gps_) - (now() - pc_prev_t_)) <= 0.5;
                    pc_prev_t_ = now();
                    pc_prev_gps_ = unix_gps;
                    if (fresh) spoof_.pc_clock(unix_gps - pc, now(), sample_clk ? 0.0 : late_s_);
                    fact("PC clock", fmt("GPS - this computer: %+.1f s", unix_gps - pc) +
                                         (!sample_clk && late_s_ >= 0.5 ? fmt(" (this decoder %.1f s behind its input)", late_s_) : std::string()));
                } else {
                    fact("PC clock", "");
                }
            }
            kp::MapPoint p;
            p.id = "fix";
            p.lat = f.lat;
            p.lon = f.lon;
            p.label = "GPS fix";
            p.kind = "point";
            p.altitude_m = static_cast<float>(f.h);
            if (f.have_vel) p.speed_kmh = static_cast<float>(std::hypot(f.ve, f.vn) * 3.6);
            p.info = fmt("Satellites: %.0f", f.used) + fmt("\nHDOP: %.1f", f.hdop) + fmt("\nHeight: %.0f m (ellipsoid)", f.h) +
                     (st ? fmt("\nFrom the station: %.0f m", gnss::ground_dist_m(st[0], st[1], f.lat, f.lon)) : std::string()) +
                     "\nSpoofing check: " + spoof_.verdict();
            p.ttl_s = 60;
            host.map_point(p);
            fix_on_map_ = true;
        } else {
            fact("Fix", no_fix_why(gps_only));
        }
        // a valid frame a second while a satellite's data is read (phase locked)
        // or there is a fix: the decoder's state, the Digital squelch (under a
        // jammer the satellites are often tracked with no fix)
        bool reading = false;
        for (const auto& c : rx_.ch) reading = reading || (c.st == gnss::ChState::TRACK && c.def->in_pvt && c.locked_ms > 1000);
        if (have_fix_ || reading) host.valid();
        // the monitor's and the spoofing check's facts
        const int q = arr_m(m);
        for (const auto& [k, v] : mon_.facts(q)) fact(k, v);
        if (const std::string a = arr_.fact(m); !a.empty()) fact("Array", a);   // (facts_done clears it)
        {
            std::string aj;
            if (!anti_jam_) aj = "off";
            else {
                if (rx_.nulling()) aj = "ON: the array nulls the interference" + fmt(" (J/N %+.1f dB)", rx_.coh_jn_db());
                if (rx_.notches()) aj += std::string(aj.empty() ? "" : "; ") + fmt("%.0f narrowband line(s) notched", rx_.notches());
                // (before any satellite is tracked the tuners that receive aren't known: arr_m counts
                // every one then - L5 with nothing received read "standby (5 antennas)")
                if (aj.empty())
                    aj = m >= 2 && !arr_.known() ? "standby (which tuners receive is not known yet)"
                         : q >= 2                ? "standby (" + std::to_string(q) + " antennas)"
                         : m >= 2                ? "standby (notches only: one antenna receives)"
                                                 : "standby (notches only: one antenna)";
            }
            fact("Anti-jam", aj);
        }
        for (const auto& [k, v] : spoof_.facts()) fact(k, k == "Spoofing check" ? v + prot_note() : v);
        fact("CPU", cpu_fact());
        if (arr_.array()) {
            std::string why;
            const double lim = zen_limit(&why);
            std::string v = lim >= 90 ? "every satellite gets a bearing (" + why + ")"
                            : zen_opt_ < 0 && spoof_.zenith_fit() >= 0
                                ? "no bearing where this array's would be > 10° off" + fmt(" (every azimuth right up to %.0f° elevation; ", lim) +
                                      why + ")"
                                : fmt("no bearing above %.0f° elevation (", lim) + why + ")";
            std::string hid;
            for (const auto& [k, t] : zen_hidden_) hid += (hid.empty() ? "" : ", ") + gnss::sat_name(k);
            if (!hid.empty()) v += "; held back: " + hid;
            fact("DoA near the zenith", v);
        }
        // the cross-system / cross-signal checks' (beside other systems)
        if (multi_)
            for (const auto& [k, v] : xc_.facts()) fact(k, v);
        for (const auto& [k, v] : osnma_facts_) fact(k, v);   // Galileo OSNMA (nav_inav.cpp)
        facts_done();
        // jammer / spoofer talkers
        for (auto t : mon_.talkers()) {
            pad_talker(t, m);
            host.talker(t);
        }
        for (auto t : spoof_.talkers()) {
            pad_talker(t, m);
            host.talker(t);
        }
        if (mon_.plot_due()) host.plot(mon_.plot());
        if (trace_) trace_line(st);
    }

    // GNSS_TRACE=1 (offline tests): a line a second on stderr - the fix (satellites per system,
    // HDOP, distance from the station), every table row as the page holds it (rows sent and not
    // removed, their age as the page's "Seen": a row not updated is the page's stale row) and the
    // channels' count - what the scheduler's tests count per minute. No coordinates
    const bool trace_ = getenv("GNSS_TRACE") != nullptr;
    std::map<std::string, std::pair<double, std::string>> trace_rows_;   // row -> (last sent, "state|C/N0|data")
    void trace_line(const double* st) {
        std::string s = fmt("trace %.1f", now() - rx_.t0_host);
        if (have_fix_) {
            s += fmt(" fix %.0f", fix_.used);
            for (int k = 0; k < gnss::NUM_SYS; k++)
                if (fix_.used_sys[static_cast<size_t>(k)])
                    s += " " + std::string(1, "GSECJRI"[k]) + fmt("%.0f", fix_.used_sys[static_cast<size_t>(k)]);
            s += fmt(" hdop %.2f", fix_.hdop);
            if (st) s += fmt(" dist %.0f", gnss::ground_dist_m(st[0], st[1], fix_.lat, fix_.lon));
        } else {
            s += " fix 0";
        }
        int used = 0;
        for (const auto& c : rx_.ch) used += c.st != gnss::ChState::IDLE;
        s += fmt(" ch %.0f", used);
        if (gov_load_ >= 0) s += fmt(" cpu %.2f", gov_load_) + fmt(" scale %.2f", gov_scale_) + fmt(" slots %.0f", rx_.max_ch) + fmt(" cold %.1f", rx_.cold_x);
        s += " |";
        for (auto it = trace_rows_.begin(); it != trace_rows_.end();) {
            if (now() - it->second.first > 600) {   // (the page's table_keep)
                it = trace_rows_.erase(it);
                continue;
            }
            s += " " + it->first + fmt(":%.0f:", now() - it->second.first) + it->second.second;
            ++it;
        }
        fprintf(stderr, "%s\n", s.c_str());
    }
    void trace_row(const std::string& id, const std::string& state, double cn0, const std::string& data) {
        if (!trace_) return;
        std::string s = state;
        std::replace(s.begin(), s.end(), ' ', '_');
        trace_rows_[id] = {now(), s + "|" + fmt("%.1f", cn0) + "|" + (data.empty() ? "-" : "data")};
    }
    void trace_remove(const std::string& id) {
        if (trace_) trace_rows_.erase(id);
    }
};

}  // namespace

KRAKEN_PLUGIN(GnssDecoder,
              {.id = "gnss",
               .name = "GNSS (GPS, Galileo, BeiDou, GLONASS, QZSS, SBAS, NavIC + jamming / spoofing monitor)",
               .category = "Telemetry & tracking",
               .description = "Satellite navigation receiver on one band at a time (the Band option). L1 1575.42 MHz: GPS "
                              "L1 C/A + L1C (CNAV-2), QZSS L1 C/A, L1C/B, L1S (SLAS) and L1C, SBAS L1 messages (their "
                              "corrections in the fix on request), Galileo E1 (I/NAV + OSNMA authentication), BeiDou "
                              "B1C (B-CNAV1), NavIC L1 SPS (NVS-01, searched "
                              "once there is a fix); BeiDou B1I 1561.098 MHz (D1 / D2); GLONASS L1OF 1601.719 MHz (four "
                              "FDMA channels per window); NavIC L5 1176.45 MHz. Navigation data, a "
                              "position / time fix with a receiver clock per system; a DoA per satellite and per jammer "
                              "with the array; jamming (power, coherence, CW / swept / pulsed / noise; notches, nulling) "
                              "and spoofing checks (one direction for all satellites, two signals of one PRN, position / "
                              "time / Doppler / C/N0 consistency, each system's message checks). Needs an active GNSS "
                              "antenna (bias tee). Picking it tunes the VFO to 1575.42 MHz at 2.4 MHz",
               .version = "2.0",
               .sample_rate = gnss::FS,
               .min_vfo_rate = 2.0e6,
               .author = "KrakenSDR",
               // the row: Band, GLONASS channels (while Band is G1), the Systems chips; the rest in the Settings panel (advanced)
               .options = {{"band", "Band", "auto",
                            "auto=Auto (the VFO's band)|L1=L1 · 1575.42 MHz|B1I=B1I · 1561.098 MHz (BeiDou)|"
                            "G1=G1 · 1601.719 MHz (GLONASS)|L5=L5 · 1176.45 MHz (NavIC)",
                            "The band the receiver listens on (one at a time: the VFO's 2.4 MHz). L1 carries GPS, "
                            "Galileo, BeiDou B1C, QZSS, SBAS and NavIC L1; B1I BeiDou B1I; G1 GLONASS L1OF; L5 NavIC L5 "
                            "(the Systems a band can't carry are dimmed). Picking a band retunes the receiver there "
                            "once; Auto stays on the band the VFO is tuned to (L1 when it is on none)"},
                           {"glo_window", "Channels", "auto", "auto=Auto (k -2..+1)|1=k -7..-4|2=k -3..0|3=k +1..+4|4=k +4..+7",
                            "GLONASS sends each satellite on its own frequency channel k (-7..+7); the VFO's 2.4 MHz "
                            "hold 4 of them (~2 satellites in view on average): k -2..+1 at 1601.719 MHz (Auto), "
                            "-7..-4 at 1598.906, -3..0 at 1601.156, +1..+4 at 1603.406, +4..+7 at 1605.094 MHz. Shown "
                            "while Band is G1: picking a window retunes there once (with Band = Auto on a GLONASS "
                            "frequency the window is the one the VFO is on)", false, false, "", false, "band=G1"},
                           {"gps", "GPS", "1", "0=Off|1=On", "Search for the GPS satellites (PRN 1-32)", false, false, "Systems"},
                           {"gal", "Galileo", "1", "0=Off|1=On", "Search for the Galileo satellites (E1, L1 band)", false, false, "Systems"},
                           {"bds", "BeiDou", "1", "0=Off|1=On", "Search for the BeiDou satellites (B1C on L1, B1I on its own band)", false, false, "Systems"},
                           {"qzss", "QZSS", "1", "0=Off|1=On", "Search for the QZSS satellites (Japan's: L1 C/A or L1C/B, L1C, L1S)", false, false, "Systems"},
                           {"sbas", "SBAS", "1", "0=Off|1=On",
                            "Also look for the SBAS geostationary satellites (PRN 120-158: WAAS, EGNOS, "
                            "SouthPAN, MSAS ...) - their bearings are fixed", false, false, "Systems"},
                           {"irn", "NavIC", "1", "0=Off|1=On", "Search for the NavIC satellites (India's: L5 band; NVS-01's L1 SPS)", false, false, "Systems"},
                           {"glo", "GLONASS", "1", "0=Off|1=On", "Search for the GLONASS satellites (G1 band)", false, false, "Systems"},
                           {"l1c", "L1C signals", "1", "0=Off|1=On",
                            "Also track the L1C signal (pilot + CNAV-2 data) of the GPS III and QZSS satellites "
                            "tracked on C/A: a second signal of each, its orbit checked against the C/A's (spoofing) - "
                            "more CPU", false, false, "Signals", true},
                           {"sbas_corr", "SBAS corrections", "0", "0=Off|1=On|2=On, also in test mode (MT0)",
                            "Correct the GPS satellites with an SBAS satellite's fast / long-term corrections and its "
                            "ionosphere grid (sbas_corr.cpp). Test mode: a GEO sending MT0 ('do not use for "
                            "safety-of-life') - SouthPAN does so in its early open service; 2 uses its corrections anyway", false, false, "Signals", true},
                           {"osnma", "OSNMA", "1", "0=Off|1=On",
                            "Authenticate the Galileo navigation data with OSNMA (the open-service message "
                            "authentication): the broadcast ephemerides / clock / time of each satellite are "
                            "checked cryptographically against the compiled-in operational Merkle root. A failed "
                            "tag or key is a strong spoofing sign", false, false, "Galileo OSNMA", true},
                           {"osnma_root", "More Merkle roots (hex)", "", "",
                            "More OSNMA trust anchors beside the compiled-in operational Galileo root: 64-hex-digit "
                            "Merkle roots, comma-separated - the next tree's root the GSC publishes before a Merkle "
                            "tree renewal (else OSNMA stops at the renewal), or a test chain's (the generator prints "
                            "its test root in the scene's sidecar)", false, false, "Galileo OSNMA", true},
                           {"osnma_cold_start", "Without a PC clock", "0", "0=Off|1=On",
                            "Seed the OSNMA time from the receiver's OWN decoded GNSS time instead of the PC clock "
                            "(a cold start with no NTP, and the only way to authenticate an offline recording whose "
                            "time is not the wall clock). A replayed signal is then not caught until a trusted clock "
                            "is available. Needs pc_clock off", false, false, "Galileo OSNMA", true},
                           {"anti_jam", "Anti-jam", "1", "0=Off|1=On",
                            "With every antenna: the array nulls jammers before the satellites are tracked "
                            "(power inversion, only while a jammer is there)", false, false, "Protection", true},
                           {"pc_clock", "Compare with this PC's clock", "1", "0=Off|1=On",
                            "Compare GPS time with this computer's clock (a spoofer's time may be off) - turn "
                            "it off when playing recordings", false, false, "Protection", true},
                           {"pos_tol", "Position check", "300", "100=100 m|300=300 m|1000=1 km|10000=10 km",
                            "A fix farther than this from the station's location (Station Information) "
                            "counts as a spoofing sign", false, false, "Protection", true},
                           {"sats_map", "Satellites on the map", "1", "0=Off|1=On",
                            "Each satellite's sub-satellite point on the 🗺 Map (with Plot on map): the DF "
                            "panel then compares its bearing with the direction it should come from", false, false, "Display", true},
                           {"zenith", "No bearing above", "auto", "auto=Auto (where this array's would be wrong, else 70°)|40=40°|50=50°|60=60°|70=70°|80=80°|90=Off",
                            "A satellite too near the zenith gets no DoA in the 📡 DF list: kraken_doa's MUSIC steers a "
                            "horizontal array in azimuth only, and near the zenith that puts a satellite at a wrong "
                            "(often the opposite) bearing. Auto: where this array's bearing of the satellite's direction "
                            "would be > 10° off - from the array's geometry fitted on the satellites (6+ above 10°); above "
                            "70° until then. A number: above that elevation", false, false, "Display", true},
                           {"cpu", "CPU use", "1", "0=Low (8 satellites)|1=Normal (12)|2=High (16)",
                            "How many satellites are tracked and how fast new ones are searched for", false, false, "Performance", true}},
               .map = true,
               .manual_only = true,
               .fixed_freq_hz = gnss::L1_HZ,
               .talkers = true,
               .multichannel = true,
               .tunes = true,
               .gaps = true})
