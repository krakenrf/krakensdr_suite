// GNSS test scenes for the gnss plugin: every antenna of kraken_doa's UCA
// (clockwise, ANT0 on +x) at 2.4 MHz, cu8 sample-major (antenna 0..M-1 of sample
// 0, then sample 1 ...) + a .json sidecar of the truth - the format of the debug
// playback's wide scenes. Each system's signals come from a module
// (tools/gen_<sys>.hpp, below); this file is the scene: orbits -> delays,
// Doppler, directions, power, the receiver's oscillator, noise, jammers, spoofer.
//
//   gnss_gen OUT.cu8 --lat L --lon L [options]
//
//   --sky NAME:az:el[:cn0],...  these satellites exactly there at sample 0 (the scene's bearings known in
//                advance wherever the station is): NAME as the plugin names satellites - G05, E11, C30, J02
//                (= PRN 194), S122, R07 (GLONASS slot) or Rk+3 (channel k, slot unknown), I05, or a bare
//                number (a GPS PRN); cn0 = its C/N0 in dB-Hz (default: --cn0 by elevation). An orbit through
//                that direction with the system's constants (GEOs: the longitude of that azimuth)
//   --const SYS,...  without --sky: these systems' default constellations (GPS in L1; else every module's)
//   --band L1|B1I|G1|L5  the band (default L1; the VFO is tuned to its centre), --rf HZ the centre elsewhere
//                (the GLONASS windows: 1601.71875e6 + n 562.5e3 ...; --rf alone picks the nearest band)
//   --add NAME,...  extra signals modules add to other systems' satellites (GenAddReg: L1C ...)
//   --seconds S  --channels M (5)  --radius R (0.08 m = half-wavelength spacing at L1)
//   --heading H  (the array's ANT0 direction, compass deg; array bearing = H - azimuth)
//   --cn0 DB     (45: a satellite at 50 deg; lower ones weaker)  --sats N (10, the most kept, highest
//                first - --sky entries too: a bigger sky needs --sats)
//   --week W --tow T  (GPS time of sample 0; default week 2390, 3 s before a GPS frame)
//   --clock-ppm P (0.3)  --seed S  --format cu8|cf32
//   --jammer cw|chirp|noise|pulse --jam-bearing B --jam-jnr DB --jam-at T0 --jam-until T1
//            --jam-freq HZ (cw / pulse carrier, from the band's centre)  --jam-sweep-mhz W --jam-period-us P (chirp)
//            --jam-fade PER:LO  its J/N swings LO..--jam-jnr dB (a cosine of period PER s from --jam-at), faded
//            in / out over 10 s at --jam-at / --jam-until (a weak emitter coming and going)
//   --spoofer --spoof-bearing B --spoof-db DB (over the genuine) --spoof-north M --spoof-east M
//            --spoof-at T0 --spoof-sys SYS,... (the systems it fakes; default all) --no-genuine (the faked
//            systems' genuine signals left out) --genuine-until T1 (... from T1 s on: a takeover - the
//            receiver loses them and finds the spoofer's copies) --spoof-dt-us DT (the spoofer's clock:
//            its copies' extra delay, us; default 1.234 + its 800 m distance = 3.9025) --spoof-no-add (its
//            copies without the signals modules add - L1C: a C/A-only spoofer)
//   --phase-step NAME:T,...  a half-cycle slip: that satellite's carrier turns by 180 deg at T s (file
//            time) and stays so - every component, the data and the pilot alike (a receiver's PLL slips
//            with it; its data reads inverted until it sees the turn)
//   a module's own options: --<sys>-<name> (its header lists them)
// The sidecar's "truth" lists each satellite (azimuth, elevation, array bearing, C/N0; "signal" unless GPS
// L1 C/A, + what its module adds) and the jammer / spoofer.
//
// ---- generator modules (DESIGN.md section 15) ----
// A system's signal generation is ONE header tools/gen_<sys>.hpp + its #include line in the block below
// (each system has its own line there: a module changes only its line). The interface is gen_core.hpp:
//  - a satellite: struct XSat : gen::SatGenOf<XSat> - sets key (sat_key), sig, fc (its carrier; FDMA:
//    carrier_of), t_off (sys_offset_s: its system time - GPS time), ge (the Eph of the orbit + clock it
//    flies = its message's, encoded + decoded), real; overrides fill(t0, dt, k0, n, out) = the
//    baseband signal (code x subcarrier x symbols x secondary code of every component, power 1) at
//    the satellite clock's times t0 + k dt, k = k0 .. k0 + n - 1, in its own system time (not
//    wrapped) -> out[k - k0]; optionally truth()
//  - placement: place(env, sky entry, rng, &why) -> the satellite at that direction: orbit_through(an
//    OrbitSpec: ORBIT_GAL, ORBIT_BDS_MEO / _IGSO / _GEO, ORBIT_GLO, ORBIT_QZO, ORBIT_SBAS_GEO, ORBIT_IRN_GEO /
//    _IGSO ...) gives Kepler elements; the module builds its ephemeris and message from them
//  - registration: const gen::GenReg reg_gen_<sys>(Sys::X, "<band>", place[, constellation[, ready]]);
//    one module per system and band (BeiDou: B1C in "L1", B1I in "B1I"); a signal added to another
//    system's satellites: gen::GenAddReg(Sys::GPS, "L1", "L1C", make) + a SigCompOf<T>
//  - helpers: sys_time / glo_date (system weeks, GLONASS N4 / NT), kepler_eph, chip_at, boc11, unit_at,
//    FrameCache (the message's frames), env.opt_d / opt_s / opt_f (its --<sys>-* options), g_iu / g_week
//  The core does the rest for every satellite alike: delays (Earth rotation, ionosphere scaled to fc,
//  troposphere, its clock), the carrier and Doppler, the oscillator, the steering vectors at its
//  wavelength, C/N0, the spoofer's copies (clone()) and the jammers.
// Minimal module (NavIC L5's shape; a real one encodes the message and decodes it back for ge):
//      #pragma once
//      namespace {
//      namespace gen_irn_impl {
//      using namespace gen;
//      struct IrnSat : SatGenOf<IrnSat> {
//          std::vector<int8_t> code;   // irn_l5_code(prn)
//          void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
//              for (size_t k = k0; k < k0 + n; k++) {
//                  const double t = t0 + k * dt;   // IRNSST = GPS seconds (wrap it into the week)
//                  out[k - k0] = cd(code[static_cast<size_t>(chip_at(t, 1.023e6, 1023))] * symbol_at(t), 0);
//              }
//          }
//      };
//      std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
//          if (w.num < 1 || w.num > 14) { *why = "NavIC PRN 1-14"; return nullptr; }
//          auto s = std::make_unique<IrnSat>();
//          s->key = sat_key(Sys::IRN, w.num); s->sig = Sig::IRN_L5; s->fc = sig_def(Sig::IRN_L5).carrier_hz;
//          s->t_off = sys_offset_s(Sys::IRN, env.leap());
//          const KeplerSet k = orbit_through(w.num <= 3 ? ORBIT_IRN_GEO : ORBIT_IRN_IGSO, env.rx, w.az, w.el,
//                                            env.tow0, env.toe, rng);
//          s->ge = kepler_eph(Sys::IRN, s->key, k, env.toe);   // + clock; really: encoded + decoded
//          s->code = irn_l5_code(w.num);
//          return s;
//      }
//      const GenReg reg_gen_irn(Sys::IRN, "L5", place);
//      }  // namespace gen_irn_impl
//      }  // namespace
// Names: this is ONE translation unit - a module's names go into its namespace gen_<sys>_impl inside the
// anonymous one (as above), its registration objects are reg_gen_<sys>[_<what>]. Plugin sources: the
// shared ones are included once, below (a module never includes those again); a source only one module
// uses (its own nav_<msg>.cpp) is included at the top of its header. Test a module: build this file
// (see below), generate a short scene with --sky of its satellites, decode it with the plugin (decoder
// --file x.cu8 --channels 5 --uca 0.08 --station LAT,LON) - and the GPS scenes stay byte-identical
// (.tmp/genmod/gencmp.ps1: the generator before the modules vs now on 15 argument sets).
//
// Build: g++ -std=c++20 -O2 -march=x86-64-v3 -D_USE_MATH_DEFINES -Wall -Wextra -I.. -o build/gnss_gen gnss_gen.cpp
// (sdk/tools/make_testsignal.py compiles it with its own flags for the debug playback; plugins/Makefile
// prebuilds it on Windows into tools/build/gnss_gen.exe).

// ---- the plugin's sources the generator and its modules use (each once in this translation unit) ----
#include "../codes_bds.cpp"
#include "../codes_ca.cpp"
#include "../codes_gal.cpp"
#include "../codes_glo.cpp"
#include "../codes_gps.cpp"
#include "../codes_irn.cpp"
#include "../codes_l1c.cpp"
#include "../codes_qzs.cpp"
#include "../crypto.cpp"
#include "../eph.cpp"
#include "../fec.cpp"
#include "../ldpc.cpp"
#include "../nav_lnav.cpp"
#include "../navdec.cpp"
#include "../osnma.cpp"
#include "../signals.cpp"

#include "gen_core.hpp"

// ---- the generator modules: one line per system (each module changes only its own line) ----
#include "gen_gps.hpp"   // GPS L1 C/A + LNAV
// Galileo E1 B/C + I/NAV + OSNMA:
#include "gen_gal.hpp"
// BeiDou B1C + B-CNAV1 (band L1):
#include "gen_bds_b1c.hpp"
// BeiDou B1I D1 / D2 (band B1I):
#include "gen_bds_b1i.hpp"
// GLONASS L1OF (band G1, its FDMA windows):
#include "gen_glo.hpp"
// QZSS C/A, L1C/B, L1S (SLAS messages) + GPS / QZSS L1C:
#include "gen_qzss.hpp"
// NavIC L5 SPS (band L5) + L1 SPS (band L1, NVS-01):
#include "gen_irn.hpp"
// SBAS L1 (GEO message streams, the GPS satellites' corrections):
#include "gen_sbas.hpp"
// ---- end of the modules ----

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace gnss;

namespace {
namespace gen {

// z * w, its rounding pinned to what the GPS generator's build (-O2 -march=x86-64-v3) made of
// `z *= zs`: GCC contracts a complex product into fused multiply-adds, and WHICH product of
// the imaginary part it fuses followed the surrounding code (after the split into modules it
// fused the other one: every phasor step an ulp off, the cf32 scenes no longer byte-identical).
// Spelled out it no longer depends on the code around it. Without FMA (no contraction) the
// plain product, as before
inline std::complex<double> cmul_pinned(const std::complex<double>& z, const std::complex<double>& w) {
#ifdef __FMA__
    return {std::fma(z.real(), w.real(), -(z.imag() * w.imag())), std::fma(z.imag(), w.real(), z.real() * w.imag())};
#else
    return z * w;
#endif
}

// a satellite the core generates (genuine or the spoofer's copy) + its added components
struct Tx {
    std::unique_ptr<SatGen> s;
    std::vector<std::unique_ptr<SigComp>> add;
};

// the signal's delay (s) from transmission to reception at GPS time t_rx for a
// receiver at rx: geometry (Earth rotation during the transit), ionosphere,
// troposphere; *t_sv = the satellite clock's reading at transmission (GPS time scale).
// L1 carriers: the GPS generator's expression as it was (its scenes byte-identical);
// delay_band(): the same with the ionosphere scaled to the carrier
double delay(const SatGen& s, const Vec3& rx, double t_rx, double* t_sv) {
    double lat, lon, h;
    ecef_to_lla(rx, &lat, &lon, &h);
    double tau = 0.075, dt = 0;
    Vec3 p;
    for (int it = 0; it < 4; it++) {
        sat_pos(s.ge, t_rx - tau + s.t_off, &p, &dt);
        const double th = OMEGA_E * tau;
        const Vec3 q{std::cos(th) * p.x + std::sin(th) * p.y, -std::sin(th) * p.x + std::cos(th) * p.y, p.z};
        double az, el;
        az_el(rx, q, &az, &el);
        tau = norm(q - rx) / C + klobuchar(g_iu, lat, lon, az, std::max(el, 0.0), t_rx) + tropo_m(el, h) / C;
    }
    *t_sv = t_rx - tau + dt;
    return tau;
}
double delay_band(const SatGen& s, const Vec3& rx, double t_rx, double* t_sv) {
    double lat, lon, h;
    ecef_to_lla(rx, &lat, &lon, &h);
    const double iono = (L1_HZ / s.fc) * (L1_HZ / s.fc);   // the ionosphere's group delay goes as 1 / f^2
    double tau = 0.075, dt = 0;
    Vec3 p;
    for (int it = 0; it < 4; it++) {
        sat_pos(s.ge, t_rx - tau + s.t_off, &p, &dt);
        const double th = OMEGA_E * tau;
        const Vec3 q{std::cos(th) * p.x + std::sin(th) * p.y, -std::sin(th) * p.x + std::cos(th) * p.y, p.z};
        double az, el;
        az_el(rx, q, &az, &el);
        tau = norm(q - rx) / C + iono * klobuchar(g_iu, lat, lon, az, std::max(el, 0.0), t_rx) + tropo_m(el, h) / C;
    }
    *t_sv = t_rx - tau + dt;
    return tau;
}
double sat_delay(const SatGen& s, const Vec3& rx, double t_rx, double* t_sv) {
    return s.fc == L1_HZ ? delay(s, rx, t_rx, t_sv) : delay_band(s, rx, t_rx, t_sv);
}

// a system list "GPS,GAL,..." (parse_sys's names) -> flags; false + *bad on an unknown one
bool sys_list(const std::string& s, std::array<bool, NUM_SYS>* on, std::string* bad) {
    on->fill(false);
    size_t a = 0;
    while (a < s.size()) {
        size_t b = s.find(',', a);
        if (b == std::string::npos) b = s.size();
        Sys sy;
        if (!parse_sys(s.substr(a, b - a), &sy)) {
            *bad = s.substr(a, b - a);
            return false;
        }
        (*on)[static_cast<size_t>(sy)] = true;
        a = b + 1;
    }
    return true;
}

}  // namespace gen
}  // namespace

int main(int argc, char** argv) {
    using namespace gen;
    if (argc < 2 || argv[1][0] == '-') {
        fprintf(stderr, "usage: gnss_gen OUT.cu8 --lat L --lon L [options] (see the source)\n");
        return 2;
    }
    const std::string out = argv[1];
    const double secs = arg_d(argc, argv, "--seconds", 24);
    const double lat = arg_d(argc, argv, "--lat", 0), lon = arg_d(argc, argv, "--lon", 0), alt = arg_d(argc, argv, "--alt", 30);
    const int M = std::clamp(static_cast<int>(arg_d(argc, argv, "--channels", 5)), 1, 8);
    const double R = arg_d(argc, argv, "--radius", 0.08);
    const double heading = arg_d(argc, argv, "--heading", 0);
    const double cn0_base = arg_d(argc, argv, "--cn0", 45);
    const int nsat = static_cast<int>(arg_d(argc, argv, "--sats", 10));
    g_week = static_cast<int>(arg_d(argc, argv, "--week", 2390));
    const double tow0 = arg_d(argc, argv, "--tow", 345600.0 - 3.0);
    const double ppm = arg_d(argc, argv, "--clock-ppm", 0.3);
    const unsigned seed = static_cast<unsigned>(arg_d(argc, argv, "--seed", 1));
    const std::string fmtout = arg_s(argc, argv, "--format", out.size() > 5 && out.substr(out.size() - 5) == ".cf32" ? "cf32" : "cu8");
    const std::string jam = arg_s(argc, argv, "--jammer", "");
    const double jam_b = arg_d(argc, argv, "--jam-bearing", 120), jam_jnr = arg_d(argc, argv, "--jam-jnr", 20);
    const double jam_at = arg_d(argc, argv, "--jam-at", 0), jam_until = arg_d(argc, argv, "--jam-until", 1e9);
    const double jam_f = arg_d(argc, argv, "--jam-freq", 150e3);
    double fade_per = 0, fade_lo = 0;
    {
        const std::string a = arg_s(argc, argv, "--jam-fade", "");
        if (!a.empty() && sscanf(a.c_str(), "%lf:%lf", &fade_per, &fade_lo) != 2) {
            fprintf(stderr, "--jam-fade PER:LO\n");
            return 1;
        }
    }
    const double jam_sweep = arg_d(argc, argv, "--jam-sweep-mhz", 16) * 1e6, jam_per = arg_d(argc, argv, "--jam-period-us", 9) * 1e-6;
    // --phase-step: NAME:T,... (sat_name's names)
    std::vector<std::pair<std::string, double>> psteps;
    {
        const std::string a = arg_s(argc, argv, "--phase-step", "");
        size_t i = 0;
        while (i < a.size()) {
            size_t e = a.find(',', i);
            if (e == std::string::npos) e = a.size();
            const std::string w = a.substr(i, e - i);
            const size_t c = w.find(':');
            if (c == std::string::npos) {
                fprintf(stderr, "--phase-step: NAME:T, not %s\n", w.c_str());
                return 1;
            }
            psteps.push_back({w.substr(0, c), std::stod(w.substr(c + 1))});
            i = e + 1;
        }
    }
    const bool spoofer = arg_f(argc, argv, "--spoofer");
    const double sp_b = arg_d(argc, argv, "--spoof-bearing", 300), sp_db = arg_d(argc, argv, "--spoof-db", 6);
    const double sp_n = arg_d(argc, argv, "--spoof-north", 3000), sp_e = arg_d(argc, argv, "--spoof-east", 0);
    const double sp_at = arg_d(argc, argv, "--spoof-at", 0);
    const bool genuine = !arg_f(argc, argv, "--no-genuine");
    const double gen_until = arg_d(argc, argv, "--genuine-until", 1e9);
    const double sp_dt = arg_d(argc, argv, "--spoof-dt-us", NAN) * 1e-6;
    const bool sp_noadd = arg_f(argc, argv, "--spoof-no-add");
    {
        const std::string side0 = out.substr(0, out.rfind('.')) + ".json";
        for (int i = 2; i < argc; i++)
            if (side0 == argv[i]) {
                fprintf(stderr, "the output's sidecar would overwrite %s\n", argv[i]);
                return 2;
            }
    }
    // the band: --band, else the one nearest --rf, else L1
    const std::string band_arg = arg_s(argc, argv, "--band", "");
    const double rf_arg = arg_d(argc, argv, "--rf", 0);
    const Band* band = nullptr;
    if (!band_arg.empty()) {
        band = band_by_key(band_arg);
        if (!band) {
            std::string keys;
            for (const Band& b : bands()) keys += std::string(keys.empty() ? "" : ", ") + b.key;
            fprintf(stderr, "--band %s: not a band (%s)\n", band_arg.c_str(), keys.c_str());
            return 2;
        }
    } else if (rf_arg > 0) {
        for (const Band& b : bands())
            if (!band || std::fabs(b.centre_hz - rf_arg) < std::fabs(band->centre_hz - rf_arg)) band = &b;
        if (std::fabs(band->centre_hz - rf_arg) > 30e6) {
            fprintf(stderr, "--rf %.0f: no band near it - give --band too\n", rf_arg);
            return 2;
        }
    } else {
        band = band_by_key("L1");
    }
    const double rf = rf_arg > 0 ? rf_arg : band->centre_hz;
    // one module per system and band
    for (size_t i = 0; i < gen_table().size(); i++)
        for (size_t j = i + 1; j < gen_table().size(); j++)
            if (gen_table()[i].sys == gen_table()[j].sys && !strcmp(gen_table()[i].band, gen_table()[j].band)) {
                fprintf(stderr, "two generator modules for %s in band %s\n", sys_name(gen_table()[i].sys), gen_table()[i].band);
                return 2;
            }
    // ... and one added component of a name per system and band (GenAddReg: --add picks the first)
    for (size_t i = 0; i < add_table().size(); i++)
        for (size_t j = i + 1; j < add_table().size(); j++) {
            const AddEntry &a = add_table()[i], &b = add_table()[j];
            if (a.sys == b.sys && !strcmp(a.band, b.band) && !strcmp(a.name, b.name)) {
                fprintf(stderr, "two generator modules add %s to %s in band %s\n", a.name, sys_name(a.sys), a.band);
                return 2;
            }
        }
    std::array<bool, NUM_SYS> spoof_sys;
    spoof_sys.fill(true);
    const std::string spoof_sys_arg = arg_s(argc, argv, "--spoof-sys", "");
    if (!spoof_sys_arg.empty()) {
        std::string bad;
        if (!sys_list(spoof_sys_arg, &spoof_sys, &bad)) {
            fprintf(stderr, "--spoof-sys: '%s' is not a system (GPS, SBAS, GAL, BDS, QZSS, GLO, IRN)\n", bad.c_str());
            return 2;
        }
    }

    std::mt19937 rng(seed);
    g_iu.iono = g_iu.utc = true;
    const double a[4] = {1.1176e-8, 7.4506e-9, -5.9605e-8, -5.9605e-8}, b[4] = {90112, 0, -196608, -65536};
    for (int i = 0; i < 4; i++) {
        g_iu.a[i] = a[i];
        g_iu.b[i] = b[i];
    }
    g_iu.dtls = g_iu.dtlsf = 18;
    g_iu.tot = 61440;
    g_iu.wnt = g_week & 0xFF;
    g_iu.wnlsf = (g_week - 100) & 0xFF;
    g_iu.dn = 7;
    // the ephemeris at the 2-hour boundary before the start
    const double toe = std::floor(tow0 / 7200.0) * 7200.0;
    const Vec3 rx = lla_to_ecef(lat, lon, alt);
    GenEnv env;
    env.argc = argc;
    env.argv = argv;
    env.lat = lat;
    env.lon = lon;
    env.alt = alt;
    env.rx = rx;
    env.week = g_week;
    env.tow0 = tow0;
    env.toe = toe;
    env.seconds = secs;
    env.rf = rf;
    env.band = band->key;
    // --sky NAME:az:el[:cn0],... = these satellites exactly there (the scene's
    // bearings known in advance wherever the station is); else constellations
    std::vector<std::unique_ptr<SatGen>> made;
    const std::string sky = arg_s(argc, argv, "--sky", "");
    size_t sky_n = 0;
    if (!sky.empty()) {
        size_t a0 = 0;
        while (a0 < sky.size()) {
            size_t b0 = sky.find(',', a0);
            if (b0 == std::string::npos) b0 = sky.size();
            const std::string item = sky.substr(a0, b0 - a0);
            a0 = b0 + 1;
            SkySat w;
            std::string why;
            if (!parse_sky(item, &w, &why)) {
                fprintf(stderr, "--sky %s: %s - left out\n", item.c_str(), why.c_str());
                continue;
            }
            const GenEntry* g = find_gen(w.sys, band->key);
            if (!g) {
                fprintf(stderr, "--sky %s: no generator module for %s in band %s - left out\n", item.c_str(), sys_name(w.sys), band->key);
                continue;
            }
            std::unique_ptr<SatGen> s = g->place(env, w, rng, &why);
            if (!s) {
                fprintf(stderr, "--sky %s: %s - left out\n", item.c_str(), why.c_str());
                continue;
            }
            if (std::isfinite(w.cn0)) s->cn0_set = w.cn0;
            made.push_back(std::move(s));
            sky_n++;
        }
    } else {
        std::string cl = arg_s(argc, argv, "--const", "");
        if (cl.empty()) {
            if (!strcmp(band->key, "L1")) cl = "GPS";
            else
                for (const GenEntry& g : gen_table())
                    if (!strcmp(g.band, band->key) && g.constellation) cl += std::string(cl.empty() ? "" : ",") + sys_name(g.sys);
            if (cl.empty()) fprintf(stderr, "no module has a default constellation in band %s - give --sky\n", band->key);
        }
        std::array<bool, NUM_SYS> on;
        std::string bad;
        if (!sys_list(cl, &on, &bad)) {
            fprintf(stderr, "--const: '%s' is not a system\n", bad.c_str());
            return 2;
        }
        for (int si = 0; si < NUM_SYS; si++) {
            if (!on[static_cast<size_t>(si)]) continue;
            const GenEntry* g = find_gen(static_cast<Sys>(si), band->key);
            if (!g || !g->constellation) {
                fprintf(stderr, "--const: no %s constellation in band %s - give --sky\n", sys_name(static_cast<Sys>(si)), band->key);
                continue;
            }
            for (auto& s : g->constellation(env, rng)) made.push_back(std::move(s));
        }
    }
    // a fake position for the spoofer: north / east of the true one
    const double dlat = sp_n / 6371000.0 * 180 / M_PI, dlon = sp_e / (6371000.0 * std::cos(lat * M_PI / 180)) * 180 / M_PI;
    const Vec3 rx_fake = lla_to_ecef(lat + dlat, lon + dlon, alt);

    // visible satellites inside the band, highest first
    std::vector<Tx> sats;
    for (auto& sp : made) {
        SatGen& s = *sp;
        double tsv;
        const double tau = sat_delay(s, rx, tow0, &tsv);
        Vec3 p;
        double dt;
        sat_pos(s.ge, tow0 - tau + s.t_off, &p, &dt);
        az_el(rx, p, &s.az, &s.el);
        const bool in_band = std::fabs(s.fc - rf) < FS / 2;
        if (s.el > 5 && in_band) sats.push_back({std::move(sp), {}});
        else if (sky_n)
            fprintf(stderr, "%s: %s - left out\n", sat_name(s.key).c_str(), !in_band ? "its carrier is outside the band" : "below 5 deg elevation");
    }
    std::sort(sats.begin(), sats.end(), [](const Tx& a, const Tx& b) { return a.s->el > b.s->el; });
    if (static_cast<int>(sats.size()) > nsat) {
        if (sky_n) fprintf(stderr, "--sats %d: the %zu lowest satellites left out\n", nsat, sats.size() - static_cast<size_t>(nsat));
        sats.resize(static_cast<size_t>(nsat));
    }
    // noise and signal levels: noise power 1 per complex sample before scaling
    const double sig2 = 1.0;
    auto steer = [&](double bearing_deg, double el_deg, double lambda) {
        std::vector<std::complex<double>> v(static_cast<size_t>(M));
        const double th = bearing_deg * M_PI / 180, ce = std::cos(el_deg * M_PI / 180);
        for (int k = 0; k < M; k++) {
            const double ea = -2 * M_PI * k / M;
            const double ph = 2 * M_PI * R / lambda * (std::cos(ea) * std::cos(th) + std::sin(ea) * std::sin(th)) * ce;
            v[static_cast<size_t>(k)] = std::polar(1.0, ph);
        }
        return v;
    };
    auto lambda_of = [](double f) { return f == L1_HZ ? LAMBDA : C / f; };
    auto wrap360 = [](double x) {
        x = std::fmod(x, 360.0);
        return x < 0 ? x + 360 : x;
    };
    std::uniform_real_distribution<double> Ucn(-1.5, 1.5);
    for (auto& t : sats) {
        SatGen& s = *t.s;
        // an antenna's gain falls ~10 dB from the zenith to the horizon; +-1.5 dB per satellite
        s.cn0 = cn0_base + 10 * (std::sin(s.el * M_PI / 180) - std::sin(50 * M_PI / 180)) + Ucn(rng);
        if (std::isfinite(s.cn0_set)) s.cn0 = s.cn0_set;
        s.amp = std::sqrt(std::pow(10.0, s.cn0 / 10) * sig2 / FS);
        s.steer = steer(wrap360(heading - s.az), s.el, lambda_of(s.fc));
    }
    // signals the modules add to other systems' satellites (--add NAME,...)
    const std::string add_arg = arg_s(argc, argv, "--add", "");
    if (!add_arg.empty()) {
        std::set<std::string> want, used;
        size_t a0 = 0;
        while (a0 < add_arg.size()) {
            size_t b0 = add_arg.find(',', a0);
            if (b0 == std::string::npos) b0 = add_arg.size();
            want.insert(add_arg.substr(a0, b0 - a0));
            a0 = b0 + 1;
        }
        for (auto& t : sats)
            for (const AddEntry& ae : add_table())
                if (want.count(ae.name) && ae.sys == sat_sys(t.s->key) && !strcmp(ae.band, band->key)) {
                    used.insert(ae.name);
                    if (auto c = ae.make(env, *t.s)) {
                        c->name = ae.name;
                        t.add.push_back(std::move(c));
                    }
                }
        for (const std::string& w : want)
            if (!used.count(w)) fprintf(stderr, "--add %s: no module adds it to a satellite of this scene\n", w.c_str());
    }
    // the modules' last look at the scene (almanacs, SBAS masks ...)
    {
        std::vector<SatGen*> list;
        for (auto& t : sats) list.push_back(t.s.get());
        for (const GenEntry& g : gen_table())
            if (g.ready && !strcmp(g.band, band->key)) g.ready(env, list);
    }
    // the spoofer's copies: every PRN of the systems it fakes from one direction, for the fake position
    std::vector<Tx> fakes;
    if (spoofer) {
        const auto st = steer(sp_b, 0, LAMBDA);
        for (const auto& t : sats) {
            if (!spoof_sys[static_cast<size_t>(sat_sys(t.s->key))]) continue;
            Tx f{t.s->clone(), {}};
            if (!sp_noadd)
                for (const auto& c : t.add) f.add.push_back(c->clone());
            f.s->spoof = true;
            f.s->cn0 = cn0_base + sp_db;
            f.s->amp = std::sqrt(std::pow(10.0, f.s->cn0 / 10) * sig2 / FS);
            f.s->steer = f.s->fc == L1_HZ ? st : steer(sp_b, 0, lambda_of(f.s->fc));
            fakes.push_back(std::move(f));
        }
    }
    std::vector<Tx*> all;
    for (auto& t : sats)
        if (genuine || !spoofer || !spoof_sys[static_cast<size_t>(sat_sys(t.s->key))]) all.push_back(&t);
    for (auto& f : fakes) all.push_back(&f);
    // jammer
    const bool jammed = !jam.empty();
    const double J = jammed ? std::pow(10.0, jam_jnr / 10) * sig2 : 0;
    const auto jst = steer(jam_b, 0, lambda_of(rf));
    // a chirp's power inside the band: the window's mean square over a sweep
    auto chirp_w = [](double f) {
        const double af = std::fabs(f);
        if (af < 1.0e6) return 1.0;
        if (af > 1.25e6) return 0.0;
        return 0.5 + 0.5 * std::cos(M_PI * (af - 1.0e6) / 0.25e6);
    };
    double chirp_ms = 0;
    for (int i = 0; i < 10000; i++) {
        const double f = -jam_sweep / 2 + jam_sweep * (i + 0.5) / 10000;
        chirp_ms += chirp_w(f) * chirp_w(f) / 10000;
    }
    const double pulse_duty = 0.2;
    // the output's scale: total rms ~0.25 of full scale, a pulsed jammer's
    // peaks under ~0.7 (no clipping)
    const double peak_factor = jam == "chirp" ? 1 / std::max(0.05, chirp_ms) : jam == "pulse" ? 1 / pulse_duty : 1;
    const double scale = std::min(0.25 / std::sqrt(sig2 + J), 0.7 / std::sqrt(sig2 + J * peak_factor));
    FILE* fo = fopen(out.c_str(), "wb");
    if (!fo) {
        fprintf(stderr, "cannot write %s\n", out.c_str());
        return 1;
    }
    const size_t N = static_cast<size_t>(secs * FS);
    const size_t BLK = 240000;   // 0.1 s
    std::normal_distribution<double> G(0, std::sqrt(sig2 / 2));
    std::vector<std::complex<double>> acc(BLK * static_cast<size_t>(M));
    std::vector<uint8_t> ou8;
    std::vector<float> of32;
    std::vector<cd> buf(4096), tmp(4096);   // one millisecond of a satellite's signal
    double jphase = 0;
    for (size_t b0 = 0; b0 < N; b0 += BLK) {
        const size_t n = std::min(BLK, N - b0);
        std::fill(acc.begin(), acc.end(), 0.0);
        // the receive times of this block (GPS time; the oscillator runs fast by ppm)
        const double t0 = tow0 + static_cast<double>(b0) / (FS * (1 + ppm * 1e-6));
        const double tstep = 1.0 / (FS * (1 + ppm * 1e-6));
        const double t_file0 = static_cast<double>(b0) / FS;
        for (Tx* tx : all) {
            SatGen* s = tx->s.get();
            if (s->spoof && t_file0 + n / FS < sp_at) continue;
            // (a faked system's genuine signal ends at --genuine-until: from i_to on, below)
            const bool cut = spoofer && !s->spoof && spoof_sys[static_cast<size_t>(sat_sys(s->key))] && gen_until < secs;
            if (cut && t_file0 >= gen_until) continue;
            const Vec3& pos = s->spoof ? rx_fake : rx;
            // delays every 1 ms (+ an extra point), linear in between
            const size_t nms = static_cast<size_t>(n * tstep / 1e-3) + 2;
            std::vector<double> tau(nms), tsv(nms);
            for (size_t k = 0; k < nms; k++) tau[k] = sat_delay(*s, pos, t0 + k * 1e-3, &tsv[k]);
            // the spoofer's own clock: a constant extra delay of 1.234 us + its distance
            const double extra = s->spoof ? (std::isfinite(sp_dt) ? sp_dt : 1.234e-6 + 800.0 / C) : 0.0;
            // the baseband phase: -fc tau (the carrier's delay) + (fc - rf) t (its offset from
            // the band's centre) - ppm rf t (the oscillator's error), t from sample 0
            const double fcv = s->fc;
            const double kv = ppm * 1e-6 * rf - (s->fc - rf);
            // (--phase-step: the file time its carrier turns by half a cycle)
            double pst = INFINITY;
            for (const auto& [nm, ts] : psteps)
                if (nm == sat_name(s->key)) pst = ts;
            for (size_t k = 0; k + 1 < nms; k++) {
                // the samples received in [t0 + k ms, t0 + (k + 1) ms): phase and
                // satellite time linear in the sample index
                size_t ia = static_cast<size_t>(std::ceil(k * 1e-3 / tstep - 1e-9));
                size_t ib = std::min(n, static_cast<size_t>(std::ceil((k + 1) * 1e-3 / tstep - 1e-9)));
                if (ia >= n) break;
                if (ib <= ia) continue;
                auto at = [&](size_t i, double* ta, double* ts, double* ph) {
                    const double tr = t0 + i * tstep;
                    const double fr = (tr - (t0 + k * 1e-3)) / 1e-3;
                    *ta = tau[k] + fr * (tau[k + 1] - tau[k]) + extra;
                    *ts = tsv[k] + fr * (tsv[k + 1] - tsv[k]) - extra;
                    *ph = -fcv * *ta - kv * (tr - tow0);
                };
                double ta0, ts0, ph0, ta1, ts1, ph1;
                at(ia, &ta0, &ts0, &ph0);
                at(ia + 1, &ta1, &ts1, &ph1);
                const double dts = ts1 - ts0, dph = ph1 - ph0;
                std::complex<double> z = std::polar(1.0, 2 * M_PI * (ph0 - std::floor(ph0)));
                const std::complex<double> zs = std::polar(1.0, 2 * M_PI * dph);
                // the satellite's signal over these samples (its own time: GPS + t_off) - a
                // spoofer's copy from its start on (i_from)
                size_t i_from = ia;
                while (i_from < ib && s->spoof && t_file0 + i_from / FS < sp_at) i_from++;
                size_t i_to = ib;
                while (cut && i_to > i_from && t_file0 + (i_to - 1) / FS >= gen_until) i_to--;
                const size_t len = ib - i_from;
                if (buf.size() < len) {
                    buf.resize(len);
                    tmp.resize(len);
                }
                bool real = s->real;
                if (len) {
                    s->fill(ts0 + s->t_off, dts, i_from - ia, len, buf.data());
                    for (const auto& c : tx->add) {
                        c->fill(*s, ts0 + s->t_off, dts, i_from - ia, len, tmp.data());
                        for (size_t j = 0; j < len; j++) buf[j] += c->gain * tmp[j];
                        real = real && c->real;
                    }
                }
                if (real) {
                    for (size_t i = ia; i < ib; i++) {
                        if (i < i_from || i >= i_to) {
                            z = cmul_pinned(z, zs);
                            continue;
                        }
                        const double cv = buf[i - i_from].real();
                        const std::complex<double> v = (t_file0 + i / FS >= pst ? -s->amp : s->amp) * cv * z;
                        std::complex<double>* o = &acc[i * static_cast<size_t>(M)];
                        for (int a2 = 0; a2 < M; a2++) o[a2] += v * s->steer[static_cast<size_t>(a2)];
                        z = cmul_pinned(z, zs);
                    }
                } else {
                    for (size_t i = ia; i < ib; i++) {
                        if (i < i_from || i >= i_to) {
                            z = cmul_pinned(z, zs);
                            continue;
                        }
                        const cd c = buf[i - i_from];
                        const double am = t_file0 + i / FS >= pst ? -s->amp : s->amp;
                        const cd v(am * (c.real() * z.real() - c.imag() * z.imag()), am * (c.real() * z.imag() + c.imag() * z.real()));
                        std::complex<double>* o = &acc[i * static_cast<size_t>(M)];
                        for (int a2 = 0; a2 < M; a2++) o[a2] += v * s->steer[static_cast<size_t>(a2)];
                        z = cmul_pinned(z, zs);
                    }
                }
            }
        }
        // the jammer
        if (jammed) {
            std::uniform_real_distribution<double> U(0, 1);
            for (size_t i = 0; i < n; i++) {
                const double t = t_file0 + i / FS;
                if (t < jam_at || t >= jam_until) continue;
                std::complex<double> j;
                double fade = 1;   // --jam-fade: the amplitude against --jam-jnr's
                if (fade_per > 0) {
                    const double u = t - jam_at, jn = fade_lo + (jam_jnr - fade_lo) * (0.5 - 0.5 * std::cos(2 * M_PI * u / fade_per));
                    fade = std::pow(10.0, (jn - jam_jnr) / 20) * std::clamp(std::min(u, jam_until - t) / 10.0, 0.0, 1.0);
                }
                if (jam == "cw") {
                    j = std::sqrt(J) * std::polar(1.0, 2 * M_PI * std::fmod(jam_f * t, 1.0));
                } else if (jam == "chirp") {
                    const double tt = std::fmod(t, jam_per);
                    const double f = -jam_sweep / 2 + jam_sweep * tt / jam_per;
                    jphase += 2 * M_PI * f / FS;
                    if (jphase > 1e4) jphase = std::fmod(jphase, 2 * M_PI);
                    j = std::sqrt(J / std::max(chirp_ms, 1e-3)) * chirp_w(f) * std::polar(1.0, jphase);
                } else if (jam == "pulse") {
                    const double tt = std::fmod(t, 50e-6);
                    j = tt < pulse_duty * 50e-6 ? std::sqrt(J / pulse_duty) * std::polar(1.0, 2 * M_PI * std::fmod(jam_f * t, 1.0))
                                                : std::complex<double>(0);
                } else {   // noise
                    j = std::sqrt(J) * std::complex<double>(G(rng), G(rng)) / std::sqrt(sig2);
                }
                j *= fade;
                std::complex<double>* o = &acc[i * static_cast<size_t>(M)];
                for (int a2 = 0; a2 < M; a2++) o[a2] += j * jst[static_cast<size_t>(a2)];
            }
        }
        // noise, scale, write
        const size_t cnt = n * static_cast<size_t>(M);
        if (fmtout == "cf32") {
            of32.resize(2 * cnt);
            for (size_t q = 0; q < cnt; q++) {
                const std::complex<double> v = (acc[q] + std::complex<double>(G(rng), G(rng))) * scale;
                of32[2 * q] = static_cast<float>(v.real());
                of32[2 * q + 1] = static_cast<float>(v.imag());
            }
            fwrite(of32.data(), sizeof(float), of32.size(), fo);
        } else {
            ou8.resize(2 * cnt);
            for (size_t q = 0; q < cnt; q++) {
                const std::complex<double> v = (acc[q] + std::complex<double>(G(rng), G(rng))) * scale;
                ou8[2 * q] = static_cast<uint8_t>(std::clamp(std::llround(127.5 + 127.5 * v.real()), 0LL, 255LL));
                ou8[2 * q + 1] = static_cast<uint8_t>(std::clamp(std::llround(127.5 + 127.5 * v.imag()), 0LL, 255LL));
            }
            fwrite(ou8.data(), 1, ou8.size(), fo);
        }
        fprintf(stderr, "\rPROGRESS %.0f", 100.0 * (b0 + n) / N);
    }
    fclose(fo);
    fprintf(stderr, "\n");
    // sidecar
    const std::string side = out.substr(0, out.rfind('.')) + ".json";
    FILE* fs = fopen(side.c_str(), "w");
    if (!fs) return 1;
    fprintf(fs, "{\"rate\": %.0f, \"channels\": %d, \"rf_hz\": %.1f, \"radius_m\": %.4f, \"format\": \"%s\",\n", FS, M, rf, R,
            fmtout.c_str());
    fprintf(fs, " \"station\": [%.7f, %.7f], \"alt_m\": %.1f, \"heading\": %.1f, \"week\": %d, \"tow\": %.3f, \"clock_ppm\": %.3f,\n",
            lat, lon, alt, heading, g_week, tow0, ppm);
    fprintf(fs, " \"truth\": [");
    for (size_t i = 0; i < sats.size(); i++) {
        const SatGen& s = *sats[i].s;
        fprintf(fs, "%s\n  {\"name\": \"%s\", \"azimuth\": %.2f, \"elevation\": %.2f, \"bearing\": %.2f, \"cn0\": %.1f", i ? "," : "",
                sat_name(s.key).c_str(), s.az, s.el, wrap360(heading - s.az), s.cn0);
        if (s.sig != Sig::GPS_CA) fprintf(fs, ", \"signal\": \"%s\", \"carrier_hz\": %.1f", sig_def(s.sig).name, s.fc);
        for (size_t c = 0; c < sats[i].add.size(); c++)
            fprintf(fs, "%s\"%s\"%s", c ? ", " : ", \"added\": [", sats[i].add[c]->name.c_str(), c + 1 == sats[i].add.size() ? "]" : "");
        fprintf(fs, "%s}", s.truth().c_str());
    }
    if (jammed)
        fprintf(fs, ",\n  {\"name\": \"Jammer\", \"kind\": \"%s\", \"bearing\": %.2f, \"jnr_db\": %.1f, \"at\": %.2f, \"until\": %.2f}",
                jam.c_str(), jam_b, jam_jnr, jam_at, std::min(jam_until, secs));
    if (spoofer) {
        fprintf(fs, ",\n  {\"name\": \"Spoofer\", \"bearing\": %.2f, \"db_over_genuine\": %.1f, \"fake_north_m\": %.0f, "
                    "\"fake_east_m\": %.0f, \"at\": %.2f, \"genuine\": %s",
                sp_b, sp_db, sp_n, sp_e, sp_at, genuine ? "true" : "false");
        if (!spoof_sys_arg.empty()) fprintf(fs, ", \"systems\": \"%s\"", spoof_sys_arg.c_str());
        if (gen_until < secs) fprintf(fs, ", \"genuine_until\": %.2f", gen_until);
        if (std::isfinite(sp_dt)) fprintf(fs, ", \"clock_us\": %.4f", sp_dt * 1e6);
        fprintf(fs, "}");
    }
    fprintf(fs, "\n ]}\n");
    fclose(fs);
    fprintf(stderr, "wrote %s (%zu samples x %d antennas, %zu satellites)\n", out.c_str(), N, M, sats.size());
    return 0;
}
