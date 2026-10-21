// GPS L1 C/A decoder with a jamming / spoofing monitor.
//
// The VFO sits on 1575.42 MHz at 2.4 MHz (picking the decoder tunes it): the
// whole C/A main lobe. receiver.cpp acquires every PRN (GPS 1-32, SBAS
// 120-158), tracks them, decodes the LNAV message (ephemeris, clock, time,
// ionosphere / UTC); pvt.cpp solves position / velocity / time once a second.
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

#include "kraken_plugin.hpp"
#include "linalg.hpp"
#include "monitor.hpp"
#include "pvt.hpp"
#include "receiver.hpp"
#include "spoof.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <string>
#include <vector>

namespace {

using gnss::cf;

std::string fmt(const char* f, double v) {
    char b[96];
    snprintf(b, sizeof b, f, v);
    return b;
}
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
    if (c.sbas) return "tracking";
    if (c.eph_ok) return "ephemeris";
    if (c.have_time) return "frame sync";
    if (c.bit_phase >= 0) return "bit sync";
    return "tracking";
}

class GpsDecoder : public kp::Decoder {
public:
    explicit GpsDecoder(kp::Host& h) : Decoder(h) {
        host.table_columns(COLS);
        host.table_keep(600);
    }
    ~GpsDecoder() override {
        // GPS_PROFILE=1: where the time went (offline tests)
        if (getenv("GPS_PROFILE"))
            fprintf(stderr, "profile: monitor %.2f s, rings %.2f s, tracking %.2f s, acquisition %.2f s (%d searches)\n", cpu_mon_,
                    cpu_push_, rx_.cpu_track, rx_.cpu_acq, rx_.acq_stats.searched);
    }

    void reset() override {
        for (const auto& [k, r] : rows_) {
            host.table_remove(k);
            if (r.on_map) host.map_remove(k);
        }
        rows_.clear();
        if (fix_on_map_) host.map_remove("fix");
        fix_on_map_ = false;
        rx_.reset();
        mon_.reset();
        spoof_.reset();
        have_fix_ = false;
        fixes_ = 0;
        last_out_ = -1e9;
        host.table_columns(COLS);
        for (const char* f : {"Fix", "Position", "Distance from station", "Velocity", "GPS time", "PC clock", "Receiver clock",
                              "Satellites", "Accuracy"})
            host.fact(f, "");
        host.spatial_remove("");
    }

    void option(const std::string& key, const std::string& value) override {
        const bool on = value != "0";
        if (key == "sbas") rx_.sbas = value.empty() || on;
        else if (key == "anti_jam") anti_jam_ = value.empty() || on;
        else if (key == "pc_clock") pc_clock_ = value.empty() || on;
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
            rx_.acq_budget = c == 0 ? 700 : c == 1 ? 1500 : 5000;
            rx_.max_ch = c == 0 ? 8 : c == 1 ? 12 : 16;
        } else if (key == "pos_tol") {
            spoof_.pos_tol_m = value.empty() ? 300 : std::clamp(atof(value.c_str()), 20.0, 1e6);
        }
    }

    void process(const kp::cf* x, size_t n) override {
        const kp::cf* p[1] = {x};
        run(p, 1, n);
    }
    void process_multi(const kp::cf* const* x, int m, size_t n) override { run(x, m, n); }

private:
    const std::vector<std::string> COLS = {"Satellite", "State", "C/N0 dB-Hz", "Doppler Hz", "Az °", "El °",
                                           "Data", "Residual m", "Checks"};
    struct Row {
        bool on_map = false;
        double t_out = -1e9;
    };
    gnss::Receiver rx_;
    gnss::Monitor mon_;
    gnss::Spoof spoof_;
    std::map<std::string, Row> rows_;
    bool started_ = false;
    bool anti_jam_ = true, pc_clock_ = true, sats_map_ = true;
    std::vector<std::vector<cf>> conj_;
    double last_out_ = -1e9, last_pvt_ = -1e9;
    bool have_fix_ = false, fix_on_map_ = false;
    gnss::Fix fix_;
    double fix_n_ = 0;   // the receive sample of fix_
    int fixes_ = 0;
    std::vector<gnss::Meas> meas_;
    int week_ = -1;
    double cpu_mon_ = 0, cpu_push_ = 0;

    double now() const { return host.time(); }

    void run(const kp::cf* const* x0, int m, size_t n) {
        if (!started_) {
            rx_.t0_host = host.time() - static_cast<double>(rx_.end()) / gnss::FS;
            started_ = true;
        }
        // RF: L1's place in the input; a mirrored input is turned upright
        const double rf = host.rf_hz();
        rx_.f_off = std::isfinite(rf) ? gnss::L1_HZ - rf : 0.0;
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
        const bool cal = host.calibrating();
        const auto c0 = std::chrono::steady_clock::now();
        mon_.feed(x, m, n, cal, host.time(), rx_.end());
        const auto c1 = std::chrono::steady_clock::now();
        rx_.anti_jam = anti_jam_;
        rx_.set_notches(anti_jam_ ? mon_.notch_freqs() : std::vector<double>{});
        rx_.push(x, m, n, cal);
        const auto c2 = std::chrono::steady_clock::now();
        rx_.step(host.time());
        cpu_mon_ += std::chrono::duration<double>(c1 - c0).count();
        cpu_push_ += std::chrono::duration<double>(c2 - c1).count();
        for (const auto& s : rx_.notes) host.event(s, 0.0);
        rx_.notes.clear();
        for (const auto& s : rx_.log) host.log(s);
        rx_.log.clear();
        captures(m);
        for (const auto& s : rx_.seconds) spoof_.second_signal(s);
        rx_.seconds.clear();
        if (now() - last_pvt_ >= 1.0) {
            last_pvt_ = now();
            pvt();
            spoof_.evaluate(rx_, have_fix_ ? &fix_ : nullptr, have_fix_ ? &meas_ : nullptr, station(), mon_, now(), m);
            for (const auto& e : spoof_.events) host.event(e, 0.0);
            spoof_.events.clear();
            for (const auto& e : mon_.events) host.event(e, 0.0);
            mon_.events.clear();
            outputs(m);
        }
    }

    const double* station() const {
        static thread_local double st[2];
        if (host.station(&st[0], &st[1])) return st;
        return nullptr;
    }

    // each satellite's per-antenna prompts -> its spatial covariance (by code)
    void captures(int m) {
        if (m < 2) return;
        const std::vector<std::complex<double>>& Rin = rx_.cov();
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
            // satellite's packets over 10 s)
            if (c.cap_left == 0 && !c.cap_ready && c.cn0 > 30 && c.ms % 1000 < 20) rx_.request_capture(c, 50);
        }
    }

    void spatial_report(gnss::Channel& c, const std::vector<std::complex<double>>& Rin, int m) {
        const gnss::SpatialCap& cp = c.cap;
        if (cp.m != m || cp.epochs < 10 || static_cast<int>(Rin.size()) != m * m) return;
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
        // its covariance: the steering vector, a little noise for MUSIC's noise subspace
        std::vector<cd> R(static_cast<size_t>(m * m));
        for (int i = 0; i < m; i++)
            for (int k = 0; k < m; k++)
                R[static_cast<size_t>(i * m + k)] = a[static_cast<size_t>(i)] * std::conj(a[static_cast<size_t>(k)]) / (na * na) +
                                                    (i == k ? 0.01 : 0.0);
        spoof_.add_signature(c.prn, R, m, c.cn0, now(), clean);
        kp::Talker t;
        t.id = gnss::prn_name(c.prn);
        const auto* sv = spoof_.sat(c.prn);
        std::string lab = c.sbas ? "SBAS" : "GPS";
        if (sv && sv->have_dir) lab += fmt2(" · az %.0f° el %.0f°", sv->az, sv->el);
        lab += fmt(" · %.0f dB-Hz", c.cn0);
        t.label = lab;
        t.start_s = rx_.time_of(static_cast<double>(cp.n0));
        t.end_s = rx_.time_of(static_cast<double>(cp.n1));
        t.packet = true;
        t.avg_s = 10;
        t.keep_s = 300;
        t.m = m;
        t.cov.resize(R.size());
        for (size_t i = 0; i < R.size(); i++) t.cov[i] = kp::cf(static_cast<float>(R[i].real()), static_cast<float>(R[i].imag()));
        if (spoof_.signature_ok(c.prn)) host.talker(t);
    }

    // transmit times taken at one moment differ only by the transit times (~20
    // ms apart): satellites more than 0.1 s from the rest kept a time from
    // before a jump of the whole signal (a recording looping; a spoofer's
    // switch-over) - their frame sync too. The group confirmed by a subframe
    // most recently stays; the others are left out until their next subframe
    // (two such satellites cost the fix 20 s of every loop of the debug playback)
    void consistent_times(std::vector<gnss::Channel*>& mch) {
        if (meas_.size() < 2) return;
        std::vector<size_t> ord(meas_.size());
        for (size_t i = 0; i < ord.size(); i++) ord[i] = i;
        auto rel = [&](size_t i) { return gnss::wrap_week(meas_[i].t_tx - meas_[0].t_tx); };
        std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return rel(a) < rel(b); });
        std::vector<int> grp(meas_.size(), 0);
        int ng = 0;
        for (size_t k = 1; k < ord.size(); k++) {
            if (rel(ord[k]) - rel(ord[k - 1]) > 0.1) ng++;
            grp[ord[k]] = ng;
        }
        if (ng == 0) return;
        // each group's freshest subframe (ms since it began) and its size
        std::vector<uint64_t> fresh(static_cast<size_t>(ng) + 1, UINT64_MAX);
        std::vector<int> size(static_cast<size_t>(ng) + 1, 0);
        for (size_t i = 0; i < meas_.size(); i++) {
            const auto g = static_cast<size_t>(grp[i]);
            fresh[g] = std::min(fresh[g], mch[i]->ms - mch[i]->ms_ref);
            size[g]++;
        }
        size_t best = 0;
        for (size_t g = 1; g < fresh.size(); g++)
            if (fresh[g] < fresh[best] || (fresh[g] == fresh[best] && size[g] > size[best])) best = g;
        double tb = 0;
        for (size_t i = 0; i < meas_.size(); i++)
            if (static_cast<size_t>(grp[i]) == best) tb = rel(i);
        std::string who;
        double off = 0;
        std::vector<gnss::Meas> keep;
        for (size_t i = 0; i < meas_.size(); i++) {
            if (static_cast<size_t>(grp[i]) == best) {
                keep.push_back(meas_[i]);
                continue;
            }
            who += (who.empty() ? "" : ", ") + gnss::prn_name(meas_[i].prn);
            off = rel(i) - tb;
            mch[i]->have_time = false;
            mch[i]->frame = false;
        }
        meas_ = keep;
        host.event(who + fmt(": transmit time %+.1f s off the other satellites'", off) +
                       " - left out until the next subframe (a jump of the whole signal?)",
                   30);
    }

    void pvt() {
        // a common receive instant: the earliest epoch still to come
        double nr = 1e300;
        for (const auto& c : rx_.ch)
            if (c.st == gnss::ChState::TRACK && c.have_time) nr = std::min(nr, c.t_epoch);
        meas_.clear();
        std::vector<gnss::Channel*> mch;
        if (nr < 1e299) {
            for (auto& c : rx_.ch) {
                if (c.st != gnss::ChState::TRACK || c.sbas || !c.eph_ok || !c.have_time || c.locked_ms < 500 || c.cn0 < 28)
                    continue;
                if (c.eph.health != 0) continue;
                double t;
                if (!rx_.tx_time(c, nr, &t)) continue;
                // an ephemeris kept from before a loss: only while it is fresh
                if (std::fabs(gnss::wrap_week(t - c.eph.toe)) > (c.eph.fit4h ? 4 : 6) * 3600.0) continue;
                gnss::Meas q;
                q.prn = c.prn;
                q.t_tx = t;
                q.doppler = c.doppler_avg();
                q.cn0 = c.cn0;
                q.eph = &c.eph;
                meas_.push_back(q);
                mch.push_back(&c);
                if (c.week > 0) week_ = c.week;
            }
        }
        consistent_times(mch);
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
                d.push_back(-gnss::dot(v, u) / gnss::LAMBDA - q.doppler);
            }
            std::nth_element(d.begin(), d.begin() + static_cast<long>(d.size() / 2), d.end());
            const double c = d[d.size() / 2];
            if (std::fabs(c) < 20000) rx_.clock_hz = c;
        }
        if (meas_.size() < 4) {
            if (have_fix_ && now() - rx_.time_of(fix_n_) > 10) {
                have_fix_ = false;
                host.event("No fix: fewer than 4 satellites with an ephemeris", 0.0);
            }
            return;
        }
        double guess = 0;
        const gnss::Vec3* pg = nullptr;
        if (have_fix_) {
            const double ds = (nr - fix_n_) / gnss::FS;
            guess = gnss::wrap_week(fix_.t_rx + ds * (1 - fix_.drift_hz / gnss::L1_HZ));
            if (guess < 0) guess += gnss::WEEK_S;
            pg = &fix_.pos;
        }
        gnss::Fix f;
        if (!gnss::solve(meas_, rx_.iu, guess, pg, &f) || f.used < 4 || f.pdop > 50 || !std::isfinite(f.lat)) {
            if (have_fix_ && now() - rx_.time_of(fix_n_) > 10) have_fix_ = false;
            return;
        }
        const bool first = !have_fix_ && fixes_ == 0;
        // the clock checks compare two fixes only across a satellite tracked
        // all the while (after the whole signal was gone - a restart, a
        // recording looping - the time may start anew)
        bool cont = false;
        if (have_fix_)
            for (const auto& c : rx_.ch)
                if (c.st == gnss::ChState::TRACK && rx_.time_of(c.t_epoch) - c.ms * 1e-3 < rx_.time_of(fix_n_)) cont = true;
        spoof_.fix(f, nr / gnss::FS, cont ? &fix_ : nullptr, cont ? fix_n_ / gnss::FS : 0);
        fix_ = f;
        fix_n_ = nr;
        if (!have_fix_) {
            host.event(std::string(first ? "First fix" : "Fix again") + fmt2(": %.5f, %.5f", f.lat, f.lon) +
                           fmt(", %.0f m", f.h) + fmt(" (%.0f satellites", f.used) + fmt(", HDOP %.1f)", f.hdop),
                       0.0);
        }
        have_fix_ = true;
        fixes_++;
        // the oscillator's offset narrows the search for the other satellites
        if (f.have_vel) rx_.clock_hz = f.drift_hz;
        if (f.excluded)
            host.event("RAIM: " + gnss::prn_name(f.excluded) + fmt(" left out of the fix (residual %.0f m)", f.excluded_resid), 60);
    }

    void outputs(int m) {
        // satellites
        std::map<int, const gnss::Meas*> mm;
        for (const auto& q : meas_) mm[q.prn] = &q;
        int trk = 0, gpsn = 0, sb = 0, eph = 0;
        std::map<std::string, bool> live;
        for (const auto& c : rx_.ch) {
            if (c.st == gnss::ChState::IDLE) continue;
            trk++;
            if (c.sbas) sb++;
            else gpsn++;
            if (c.eph_ok) eph++;
            const std::string id = gnss::prn_name(c.prn);
            live[id] = true;
            const gnss::Meas* q = mm.count(c.prn) ? mm[c.prn] : nullptr;
            const auto* sv = spoof_.sat(c.prn);
            std::string az, el;
            if (sv && sv->have_dir) {
                az = fmt("%.0f", sv->az);
                el = fmt("%.0f", sv->el);
            }
            std::string data;
            if (c.eph_ok) data = "IODE " + std::to_string(c.eph.iode2) + (c.eph.health ? " UNHEALTHY" : "");
            else if (c.have_time) data = std::to_string(c.subframes) + " subframes";
            std::string state = state_name(c);
            if (q && q->used) state = "in fix";
            const std::string checks = spoof_.sat_flags(c.prn);
            host.table_row(id, {id + (c.sbas ? " (SBAS)" : ""), state, fmt("%.1f", c.cn0), fmt("%+.0f", c.doppler()), az, el,
                                data, q && q->used ? fmt("%+.1f", q->resid) : "", checks});
            std::vector<std::pair<std::string, std::string>> det;
            det.push_back({"PRN", std::to_string(c.prn) + (c.sbas ? " (SBAS geostationary)" : " (GPS)")});
            det.push_back({"Tracking", std::string(state) + fmt(", %.1f s", c.ms / 1000.0)});
            det.push_back({"C/N0", fmt("%.1f dB-Hz", c.cn0)});
            det.push_back({"Doppler", fmt("%+.1f Hz", c.doppler())});
            det.push_back({"Phase lock", fmt("%.2f", c.pli)});
            if (!c.sbas) {
                det.push_back({"Subframes", std::to_string(c.subframes) + (c.parity_fail ? fmt(" (%.0f with parity errors)", c.parity_fail) : "")});
                if (c.eph_ok) {
                    det.push_back({"Ephemeris", "IODE " + std::to_string(c.eph.iode2) + ", toe " + fmt("%.0f s", c.eph.toe) +
                                                    ", URA " + std::to_string(c.eph.ura) + (c.eph.health ? ", unhealthy" : ", healthy")});
                    det.push_back({"Orbit", fmt("sqrt(A) %.3f m^0.5", c.eph.sqrta) + fmt(", e %.5f", c.eph.e) +
                                                fmt(", i %.2f°", c.eph.i0 * 180 / M_PI)});
                }
                if (c.time_jumps) det.push_back({"⚠ Time jumps", fmt("%.0f", c.time_jumps) + fmt(" (last %+.3f s)", c.last_jump_s)});
            }
            if (q) {
                det.push_back({"Pseudorange residual", fmt("%+.1f m", q->resid) + (q->used ? "" : " (not used)")});
                det.push_back({"Doppler residual", fmt("%+.1f Hz", q->dop_resid)});
            }
            if (sv) {
                if (sv->have_dir) det.push_back({"Direction (ephemeris)", fmt2("azimuth %.1f°, elevation %.1f°", sv->az, sv->el)});
                if (sv->sig_n) det.push_back({"Spatial signature", fmt("%.0f captures", sv->sig_n) + fmt(", %.0f %% one direction", 100 * sv->sig_q)});
            }
            for (const auto& l : spoof_.sat_detail(c.prn)) det.push_back(l);
            host.table_detail(id, det);
            // its sub-satellite point: the DF panel compares the bearing with it
            Row& r = rows_[id];
            if (sats_map_ && sv && sv->have_pos) {
                kp::MapPoint p;
                p.id = id;
                p.lat = sv->sub_lat;
                p.lon = sv->sub_lon;
                p.label = id;
                p.kind = "point";
                p.altitude_m = static_cast<float>(sv->alt_m);
                p.info = "Satellite: " + id + (c.sbas ? " (SBAS)" : " (GPS)") + fmt("\nC/N0: %.1f dB-Hz", c.cn0) +
                         fmt2("\nAzimuth / elevation: %.1f° / %.1f°", sv->az, sv->el) +
                         "\nPosition: the sub-satellite point (the satellite is overhead there)";
                p.ttl_s = 60;
                host.map_point(p);
                r.on_map = true;
            }
        }
        for (auto it = rows_.begin(); it != rows_.end();) {
            if (!live.count(it->first)) {
                if (it->second.on_map) host.map_remove(it->first);
                it = rows_.erase(it);   // (its table row ages out)
            } else {
                ++it;
            }
        }
        host.fact("Satellites", fmt("%.0f tracked", trk) + fmt(" (%.0f GPS", gpsn) + fmt(", %.0f SBAS)", sb) +
                                    fmt(", %.0f with an ephemeris", eph));
        // the fix
        const double* st = station();
        if (have_fix_) {
            const gnss::Fix& f = fix_;
            host.fact("Fix", fmt("3D, %.0f satellites", f.used) + (f.excluded ? " (" + gnss::prn_name(f.excluded) + " left out)" : ""));
            host.fact("Position", fmt2("%.6f, %.6f", f.lat, f.lon) + fmt(", %.0f m (ellipsoid)", f.h));
            host.fact("Accuracy", fmt("HDOP %.1f", f.hdop) + fmt(", VDOP %.1f", f.vdop) + fmt(", residuals %.1f m rms", f.rms));
            if (f.have_vel) {
                const double sp = std::hypot(f.ve, f.vn);
                double crs = std::atan2(f.ve, f.vn) * 180 / M_PI;
                if (crs < 0) crs += 360;
                host.fact("Velocity", fmt("%.2f m/s", sp) + (sp > 0.5 ? fmt(" course %.0f°", crs) : "") + fmt(", vertical %+.2f m/s", f.vu));
                host.fact("Receiver clock", fmt("%+.3f ppm", f.drift_hz / gnss::L1_HZ * 1e6) + fmt(" (%+.0f Hz at L1)", f.drift_hz));
            }
            if (st) host.fact("Distance from station", fmt("%.0f m", gnss::ground_dist_m(st[0], st[1], f.lat, f.lon)));
            if (week_ > 0) {
                const int leap = rx_.iu.utc ? rx_.iu.dtls : gnss::LEAP_DEFAULT;
                host.fact("GPS time", gps_utc(week_, f.t_rx, leap) + " UTC" + fmt(" (week %.0f", week_) + fmt(", TOW %.1f s)", f.t_rx) +
                                          (rx_.iu.utc ? "" : " - leap seconds assumed"));
                if (pc_clock_) {
                    const double unix_gps = 315964800.0 + week_ * gnss::WEEK_S + f.t_rx - leap;
                    const double pc = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
                    spoof_.pc_clock(unix_gps - pc, now());
                    host.fact("PC clock", fmt("GPS - this computer: %+.1f s", unix_gps - pc));
                } else {
                    host.fact("PC clock", "");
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
            host.fact("Fix", trk ? "none yet: " + std::string(eph < 4 ? "waiting for ephemerides (subframes 1-3, up to 30 s per satellite)"
                                                                      : "no solution")
                                 : "none: no satellite (an active GPS antenna on the bias tee?)");
        }
        // a valid frame a second while a satellite's data is read (phase locked)
        // or there is a fix: the decoder's state, the Digital squelch (under a
        // jammer the satellites are often tracked with no fix)
        bool reading = false;
        for (const auto& c : rx_.ch) reading = reading || (c.st == gnss::ChState::TRACK && !c.sbas && c.locked_ms > 1000);
        if (have_fix_ || reading) host.valid();
        // the monitor's and the spoofing check's facts
        for (const auto& [k, v] : mon_.facts(m)) host.fact(k, v);
        {
            std::string aj;
            if (!anti_jam_) aj = "off";
            else {
                if (rx_.nulling()) aj = "ON: the array nulls the interference" + fmt(" (J/N %+.1f dB)", rx_.coh_jn_db());
                if (rx_.notches()) aj += std::string(aj.empty() ? "" : "; ") + fmt("%.0f narrowband line(s) notched", rx_.notches());
                if (aj.empty()) aj = m >= 2 ? "standby (" + std::to_string(m) + " antennas)" : "standby (notches only: one antenna)";
            }
            host.fact("Anti-jam", aj);
        }
        for (const auto& [k, v] : spoof_.facts()) host.fact(k, v);
        // jammer / spoofer talkers
        for (const auto& t : mon_.talkers()) host.talker(t);
        for (const auto& t : spoof_.talkers()) host.talker(t);
        if (mon_.plot_due()) host.plot(mon_.plot());
    }
};

}  // namespace

KRAKEN_PLUGIN(GpsDecoder, {.id = "gnss",
                           .name = "GNSS (+ jamming / spoofing monitor)",
                           .description = "GPS L1 C/A on 1575.42 MHz: satellites, navigation data, position / time fix; "
                                          "a DoA per satellite and per jammer with the array; jamming (power, coherence, "
                                          "CW / swept / pulsed / noise) and spoofing checks (one direction for all "
                                          "satellites, two signals of one PRN, position / time / Doppler / C/N0 "
                                          "consistency). Needs an active GPS antenna (bias tee). Picking it tunes the VFO "
                                          "to 1575.42 MHz at 2.4 MHz",
                           .version = "1.0",
                           .sample_rate = gnss::FS,
                           .min_vfo_rate = 2.0e6,
                           .author = "KrakenSDR",
                           .options = {{"anti_jam", "Anti-jam", "1", "0=Off|1=On",
                                        "With every antenna: the array nulls jammers before the satellites are tracked "
                                        "(power inversion, only while a jammer is there)"},
                                       {"sbas", "SBAS satellites", "1", "0=Off|1=On",
                                        "Also look for the SBAS geostationary satellites (PRN 120-158: WAAS, EGNOS, "
                                        "SouthPAN, MSAS ...) - their bearings are fixed"},
                                       {"pc_clock", "Compare with this PC's clock", "1", "0=Off|1=On",
                                        "Compare GPS time with this computer's clock (a spoofer's time may be off) - turn "
                                        "it off when playing recordings"},
                                       {"sats_map", "Satellites on the map", "1", "0=Off|1=On",
                                        "Each satellite's sub-satellite point on the 🗺 Map (with Plot on map): the DF "
                                        "panel then compares its bearing with the direction it should come from"},
                                       {"pos_tol", "Position check", "300", "100=100 m|300=300 m|1000=1 km|10000=10 km",
                                        "A fix farther than this from the station's location (Station Information) "
                                        "counts as a spoofing sign"},
                                       {"cpu", "CPU use", "1", "0=Low (8 satellites)|1=Normal (12)|2=High (16)",
                                        "How many satellites are tracked and how fast new ones are searched for"}},
                           .map = true,
                           .manual_only = true,
                           .fixed_freq_hz = gnss::L1_HZ,
                           .talkers = true,
                           .multichannel = true})
