// GPS L1 C/A test scenes for the gnss plugin: every antenna of kraken_doa's
// UCA (clockwise, ANT0 on +x) at 2.4 MHz, cu8 sample-major (antenna 0..M-1
// of sample 0, then sample 1 ...) + a .json sidecar - the format of the
// debug playback's wide scenes.
//
//   gnss_gen OUT.cu8 --lat L --lon L [options]
//
// A synthetic constellation (31 satellites, 6 planes, i 55 deg) with real
// LNAV: subframes 1-3 (ephemeris / clock), 4 page 18 (ionosphere / UTC),
// parity; transmit times from the satellite clock, Earth rotation during the
// transit, Klobuchar ionosphere + troposphere, the receiver oscillator's
// offset (--clock-ppm). Each satellite arrives from its direction (azimuth,
// elevation: the phases scaled by cos el). Options:
//   --seconds S  --channels M (5)  --radius R (0.08 m = half-wavelength spacing)
//   --heading H  (the array's ANT0 direction, compass deg; array bearing = H - azimuth)
//   --cn0 DB     (45: a satellite at 50 deg; lower ones weaker)  --sats N (10)
//   --week W --tow T  (GPS time of sample 0; default week 2390, 2 s before a frame)
//   --clock-ppm P (0.3)  --seed S  --format cu8|cf32
//   --jammer cw|chirp|noise|pulse --jam-bearing B --jam-jnr DB --jam-at T0 --jam-until T1
//            --jam-freq HZ (cw / pulse carrier)  --jam-sweep-mhz W --jam-period-us P (chirp)
//   --spoofer --spoof-bearing B --spoof-db DB (over the genuine) --spoof-north M --spoof-east M
//            --spoof-at T0 --no-genuine (only the counterfeit signals)
// The sidecar's "truth" lists each satellite (azimuth, elevation, array bearing,
// C/N0) and the jammer / spoofer.
//
// One translation unit (the debug playback compiles a generator alone): the
// plugin's sources are included for the LNAV encoder (nav_lnav.cpp, with the
// decoder it shares the message code with), the orbit model (eph.cpp) and
// the C/A codes (codes_gps.cpp, through the code registry of signals.cpp).

#include "../codes_gps.cpp"
#include "../eph.cpp"
#include "../nav_lnav.cpp"
#include "../navdec.cpp"
#include "../signals.cpp"
#include "eph.hpp"
#include "gnss.hpp"
#include "nav_lnav.hpp"
#include "signals.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace gnss;

namespace {

struct Sat {
    int prn = 0;
    LnavEph e;                                 // what it broadcasts (the LNAV encoder's)
    Eph ge;                                    // the same for the orbit model
    double az = 0, el = 0, cn0 = 0, amp = 0;
    std::vector<std::complex<double>> steer;   // per antenna
    std::array<float, CODE_LEN> code{};
    bool spoof = false;                        // the counterfeit copy
    // per-ms delay table (seconds), filled per block
    std::vector<double> tau;
    std::map<long long, std::array<uint8_t, 300>> sf_cache;
    long long bit_key = -1;
    int bit_val = 0;
};

IonoUtc g_iu;
int g_week = 2390;

// the 300 bits of subframe index idx (= floor(t_sv / 6)) of satellite s
const std::array<uint8_t, 300>& subframe_bits(Sat& s, long long idx) {
    auto it = s.sf_cache.find(idx);
    if (it != s.sf_cache.end()) return it->second;
    const int sfid = static_cast<int>(idx % 5) + 1;
    const int tow = static_cast<int>((idx + 1) % 100800);
    uint32_t d[10];
    lnav_build(sfid, s.e, g_iu, tow, g_week, d);
    std::array<uint8_t, 300> b{};
    unsigned prev = 0;
    for (int w = 0; w < 10; w++) {
        const uint32_t word = (w == 1 || w == 9) ? lnav_encode_nib(d[w], prev) : lnav_encode(d[w], prev);
        for (int i = 0; i < 30; i++) b[static_cast<size_t>(w * 30 + i)] = (word >> (29 - i)) & 1;
        prev = word & 3;
    }
    if (s.sf_cache.size() > 8) s.sf_cache.clear();
    return s.sf_cache[idx] = b;
}

// the nav bit (0/1) at satellite time t_sv (s of week)
int nav_bit(Sat& s, double t_sv) {
    const long long key = static_cast<long long>(std::floor(t_sv * 50));
    if (key == s.bit_key) return s.bit_val;
    s.bit_key = key;
    double t = std::fmod(t_sv, WEEK_S);
    if (t < 0) t += WEEK_S;
    const long long idx = static_cast<long long>(std::floor(t / 6.0));
    const int bit = static_cast<int>(std::floor((t - idx * 6.0) / 0.02));
    s.bit_val = subframe_bits(s, idx)[static_cast<size_t>(std::clamp(bit, 0, 299))];
    return s.bit_val;
}

// the signal's delay (s) from transmission to reception at GPS time t_rx for
// a receiver at rx: geometry (Earth rotation during the transit), ionosphere,
// troposphere; *t_sv = the satellite clock's reading at transmission
double delay(const Sat& s, const Vec3& rx, double t_rx, double* t_sv) {
    double lat, lon, h;
    ecef_to_lla(rx, &lat, &lon, &h);
    double tau = 0.075, dt = 0;
    Vec3 p;
    for (int it = 0; it < 4; it++) {
        sat_pos(s.ge, t_rx - tau, &p, &dt);
        const double th = OMEGA_E * tau;
        const Vec3 q{std::cos(th) * p.x + std::sin(th) * p.y, -std::sin(th) * p.x + std::cos(th) * p.y, p.z};
        double az, el;
        az_el(rx, q, &az, &el);
        tau = norm(q - rx) / C + klobuchar(g_iu, lat, lon, az, std::max(el, 0.0), t_rx) + tropo_m(el, h) / C;
    }
    *t_sv = t_rx - tau + dt;
    return tau;
}

// a GPS-like constellation (prn 1..31) with ephemerides valid around toe
std::vector<LnavEph> constellation(double toe, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(0, 1);
    std::vector<LnavEph> v;
    const double slots[6][6] = {{0, 62, 103, 183, 271, -1}, {12, 96, 147, 222, 330, -1}, {30, 105, 192, 250, 320, -1},
                                {44, 126, 173, 252, 300, -1}, {8, 79, 135, 213, 287, -1}, {55, 116, 190, 266, 343, -1}};
    int prn = 1;
    for (int pl = 0; pl < 6 && prn <= 31; pl++)
        for (int k = 0; k < 6 && slots[pl][k] >= 0 && prn <= 31; k++) {
            LnavEph e;
            e.prn = prn++;
            e.sqrta = 5153.6 + 0.2 * (U(rng) - 0.5);
            e.e = 0.001 + 0.015 * U(rng);
            e.i0 = (55.0 + 1.5 * (U(rng) - 0.5)) * PI / 180;
            e.omega0 = (pl * 60.0 + 17 + 2 * (U(rng) - 0.5)) * PI / 180;
            if (e.omega0 > PI) e.omega0 -= 2 * PI;
            e.omega = (360 * U(rng) - 180) * PI / 180;
            e.m0 = (slots[pl][k] + 10 * (U(rng) - 0.5)) * PI / 180;
            if (e.m0 > PI) e.m0 -= 2 * PI;
            e.dn = 4.5e-9 + 1e-9 * (U(rng) - 0.5);
            e.omegadot = -8.1e-9 + 0.4e-9 * (U(rng) - 0.5);
            e.idot = 2e-10 * (U(rng) - 0.5);
            e.cuc = 3e-6 * (U(rng) - 0.5);
            e.cus = 1.2e-5 * (U(rng) - 0.5);
            e.crc = 300 * (U(rng) - 0.5);
            e.crs = 150 * (U(rng) - 0.5);
            e.cic = 2e-7 * (U(rng) - 0.5);
            e.cis = 2e-7 * (U(rng) - 0.5);
            e.toe = toe;
            e.toc = toe;
            e.af0 = 4e-4 * (U(rng) - 0.5);
            e.af1 = 2e-11 * (U(rng) - 0.5);
            e.af2 = 0;
            e.tgd = -4e-9 * U(rng);
            e.ura = 0;
            e.health = 0;
            e.iodc = e.iode2 = e.iode3 = (40 + 7 * e.prn) & 0xFF;
            e.have1 = e.have2 = e.have3 = true;
            // the encoder's resolution (the satellites send exactly these values)
            uint32_t d[10];
            LnavEph r = e;
            int tow;
            for (int sf = 1; sf <= 3; sf++) {
                lnav_build(sf, e, g_iu, 1, g_week, d);
                lnav_subframe(d, &r, nullptr, &tow);
            }
            r.prn = e.prn;
            v.push_back(r);
        }
    return v;
}

// a satellite placed at azimuth / elevation (deg) from rx at GPS time t0: a
// near-circular GPS-like orbit through that point (inclination >= 55 deg,
// enough for the point's latitude), its ephemeris referenced to toe
LnavEph placed(int prn, const Vec3& rx, double az_deg, double el_deg, double t0, double toe, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(0, 1);
    const double A = 26559700.0;
    // the point at that direction at the orbit's radius: rx + d u, |rx + d u| = A
    double lat, lon, h;
    ecef_to_lla(rx, &lat, &lon, &h);
    const double la = lat * M_PI / 180, lo = lon * M_PI / 180, az = az_deg * M_PI / 180, el = el_deg * M_PI / 180;
    const Vec3 e{-std::sin(lo), std::cos(lo), 0};
    const Vec3 n{-std::sin(la) * std::cos(lo), -std::sin(la) * std::sin(lo), std::cos(la)};
    const Vec3 up{std::cos(la) * std::cos(lo), std::cos(la) * std::sin(lo), std::sin(la)};
    const Vec3 u = (std::cos(el) * std::sin(az)) * e + (std::cos(el) * std::cos(az)) * n + std::sin(el) * up;
    const double b = dot(rx, u), c = dot(rx, rx) - A * A;
    const double d = -b + std::sqrt(b * b - c);
    const Vec3 p = rx + d * u;
    // the orbit: circular-ish, argument of latitude uu and node W with p on it at t0
    LnavEph eph;
    eph.prn = prn;
    eph.e = 0.002 + 0.006 * U(rng);
    const double pz = p.z / norm(p);
    const double inc = std::max(55.0 * M_PI / 180, std::asin(std::min(0.999, std::fabs(pz))) + 0.03);
    double uu = std::asin(std::clamp(pz / std::sin(inc), -1.0, 1.0));
    if (U(rng) < 0.5) uu = M_PI - uu;   // ascending or descending pass
    const double xp = std::cos(uu), yp = std::sin(uu) * std::cos(inc);
    const double W = std::atan2(p.y, p.x) - std::atan2(yp, xp);   // the node at t0 (ECEF)
    // at t0 (tk = t0 - toe): W = omega0 + (omegadot - OMEGA_E) tk - OMEGA_E toe
    eph.omegadot = -8.1e-9;
    const double tk = wrap_week(t0 - toe);
    double om0 = W - (eph.omegadot - OMEGA_E) * tk + OMEGA_E * toe;
    om0 = std::remainder(om0, 2 * PI);
    eph.omega0 = om0;
    eph.i0 = inc;
    eph.idot = 0;
    eph.omega = (360 * U(rng) - 180) * PI / 180;
    // the anomaly at t0: true anomaly = uu - omega -> eccentric -> mean, back to toe
    const double nu = uu - eph.omega;
    const double E = 2 * std::atan(std::sqrt((1 - eph.e) / (1 + eph.e)) * std::tan(nu / 2));
    const double M = E - eph.e * std::sin(E);
    eph.sqrta = std::sqrt(A / (1 - eph.e * std::cos(E)));   // the radius at t0 = A
    eph.dn = 0;
    const double n0 = std::sqrt(MU / std::pow(eph.sqrta, 6));
    eph.m0 = std::remainder(M - n0 * tk, 2 * PI);
    eph.toe = eph.toc = toe;
    eph.af0 = 4e-4 * (U(rng) - 0.5);
    eph.af1 = 2e-11 * (U(rng) - 0.5);
    eph.tgd = -4e-9 * U(rng);
    eph.iodc = eph.iode2 = eph.iode3 = (40 + 7 * prn) & 0xFF;
    eph.have1 = eph.have2 = eph.have3 = true;
    // the encoder's resolution (the satellite sends exactly these values)
    uint32_t dd[10];
    LnavEph r = eph;
    int tow;
    for (int sf = 1; sf <= 3; sf++) {
        lnav_build(sf, eph, g_iu, 1, g_week, dd);
        lnav_subframe(dd, &r, nullptr, &tow);
    }
    r.prn = prn;
    return r;
}

double arg_d(int argc, char** argv, const char* k, double def) {
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], k)) return atof(argv[i + 1]);
    return def;
}
std::string arg_s(int argc, char** argv, const char* k, const char* def) {
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], k)) return argv[i + 1];
    return def;
}
bool arg_f(int argc, char** argv, const char* k) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], k)) return true;
    return false;
}

}  // namespace

int main(int argc, char** argv) {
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
    const double jam_sweep = arg_d(argc, argv, "--jam-sweep-mhz", 16) * 1e6, jam_per = arg_d(argc, argv, "--jam-period-us", 9) * 1e-6;
    const bool spoofer = arg_f(argc, argv, "--spoofer");
    const double sp_b = arg_d(argc, argv, "--spoof-bearing", 300), sp_db = arg_d(argc, argv, "--spoof-db", 6);
    const double sp_n = arg_d(argc, argv, "--spoof-north", 3000), sp_e = arg_d(argc, argv, "--spoof-east", 0);
    const double sp_at = arg_d(argc, argv, "--spoof-at", 0);
    const bool genuine = !arg_f(argc, argv, "--no-genuine");
    {
        const std::string side0 = out.substr(0, out.rfind('.')) + ".json";
        for (int i = 2; i < argc; i++)
            if (side0 == argv[i]) {
                fprintf(stderr, "the output's sidecar would overwrite %s\n", argv[i]);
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
    // --sky PRN:az:el,... = these satellites exactly there (the scene's
    // bearings known in advance wherever the station is); else a constellation
    std::vector<LnavEph> eph;
    const std::string sky = arg_s(argc, argv, "--sky", "");
    if (!sky.empty()) {
        size_t a0 = 0;
        while (a0 < sky.size()) {
            size_t b0 = sky.find(',', a0);
            if (b0 == std::string::npos) b0 = sky.size();
            int prn = 0;
            double az = 0, el = 0;
            if (sscanf(sky.substr(a0, b0 - a0).c_str(), "%d:%lf:%lf", &prn, &az, &el) == 3 && prn >= 1 && prn <= 32)
                eph.push_back(placed(prn, rx, az, el, tow0, toe, rng));
            a0 = b0 + 1;
        }
    } else {
        eph = constellation(toe, rng);
    }
    // a fake position for the spoofer: north / east of the true one
    const double dlat = sp_n / 6371000.0 * 180 / M_PI, dlon = sp_e / (6371000.0 * std::cos(lat * M_PI / 180)) * 180 / M_PI;
    const Vec3 rx_fake = lla_to_ecef(lat + dlat, lon + dlon, alt);

    // visible satellites, highest first
    std::vector<Sat> sats;
    for (const auto& e : eph) {
        Sat s;
        s.prn = e.prn;
        s.e = e;
        s.ge = lnav_to_eph(e, sat_key(Sys::GPS, e.prn));
        double tsv;
        const double tau = delay(s, rx, tow0, &tsv);
        Vec3 p;
        double dt;
        sat_pos(s.ge, tow0 - tau, &p, &dt);
        az_el(rx, p, &s.az, &s.el);
        if (s.el > 5) sats.push_back(s);
    }
    std::sort(sats.begin(), sats.end(), [](const Sat& a, const Sat& b) { return a.el > b.el; });
    if (static_cast<int>(sats.size()) > nsat) sats.resize(static_cast<size_t>(nsat));
    // noise and signal levels: noise power 1 per complex sample before scaling
    const double sig2 = 1.0;
    auto steer = [&](double bearing_deg, double el_deg) {
        std::vector<std::complex<double>> v(static_cast<size_t>(M));
        const double th = bearing_deg * M_PI / 180, ce = std::cos(el_deg * M_PI / 180);
        for (int k = 0; k < M; k++) {
            const double ea = -2 * M_PI * k / M;
            const double ph = 2 * M_PI * R / LAMBDA * (std::cos(ea) * std::cos(th) + std::sin(ea) * std::sin(th)) * ce;
            v[static_cast<size_t>(k)] = std::polar(1.0, ph);
        }
        return v;
    };
    auto wrap360 = [](double x) {
        x = std::fmod(x, 360.0);
        return x < 0 ? x + 360 : x;
    };
    std::uniform_real_distribution<double> Ucn(-1.5, 1.5);
    for (auto& s : sats) {
        // an antenna's gain falls ~10 dB from the zenith to the horizon; +-1.5 dB per satellite
        s.cn0 = cn0_base + 10 * (std::sin(s.el * M_PI / 180) - std::sin(50 * M_PI / 180)) + Ucn(rng);
        s.amp = std::sqrt(std::pow(10.0, s.cn0 / 10) * sig2 / FS);
        s.steer = steer(wrap360(heading - s.az), s.el);
        const auto chips = primary_code(Sig::GPS_CA, s.prn);
        for (int i = 0; i < CODE_LEN; i++) s.code[static_cast<size_t>(i)] = chips[static_cast<size_t>(i)];
    }
    // the spoofer's copies: every PRN from one direction, for the fake position
    std::vector<Sat> fakes;
    if (spoofer) {
        const auto st = steer(sp_b, 0);
        for (const auto& s : sats) {
            Sat f = s;
            f.spoof = true;
            f.cn0 = cn0_base + sp_db;
            f.amp = std::sqrt(std::pow(10.0, f.cn0 / 10) * sig2 / FS);
            f.steer = st;
            f.sf_cache.clear();
            fakes.push_back(f);
        }
    }
    std::vector<Sat*> all;
    if (genuine || !spoofer)
        for (auto& s : sats) all.push_back(&s);
    for (auto& f : fakes) all.push_back(&f);
    // jammer
    const bool jammed = !jam.empty();
    const double J = jammed ? std::pow(10.0, jam_jnr / 10) * sig2 : 0;
    const auto jst = steer(jam_b, 0);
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
    // the output's scale: total rms ~0.25 full scale (no clipping by the jammer)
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
    double jphase = 0;
    for (size_t b0 = 0; b0 < N; b0 += BLK) {
        const size_t n = std::min(BLK, N - b0);
        std::fill(acc.begin(), acc.end(), 0.0);
        // the receive times of this block (GPS time; the oscillator runs fast by ppm)
        const double t0 = tow0 + static_cast<double>(b0) / (FS * (1 + ppm * 1e-6));
        const double tstep = 1.0 / (FS * (1 + ppm * 1e-6));
        const double t_file0 = static_cast<double>(b0) / FS;
        for (Sat* s : all) {
            if (s->spoof && t_file0 + n / FS < sp_at) continue;
            const Vec3& pos = s->spoof ? rx_fake : rx;
            // delays every 1 ms (+ an extra point), linear in between
            const size_t nms = static_cast<size_t>(n * tstep / 1e-3) + 2;
            std::vector<double> tau(nms), tsv(nms);
            for (size_t k = 0; k < nms; k++) tau[k] = delay(*s, pos, t0 + k * 1e-3, &tsv[k]);
            // the spoofer's own clock: a constant extra delay of 1.234 us + its distance
            const double extra = s->spoof ? 1.234e-6 + 800.0 / C : 0.0;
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
                    *ph = -L1_HZ * *ta - ppm * 1e-6 * L1_HZ * (tr - tow0);
                };
                double ta0, ts0, ph0, ta1, ts1, ph1;
                at(ia, &ta0, &ts0, &ph0);
                at(ia + 1, &ta1, &ts1, &ph1);
                const double dts = ts1 - ts0, dph = ph1 - ph0;
                std::complex<double> z = std::polar(1.0, 2 * M_PI * (ph0 - std::floor(ph0)));
                const std::complex<double> zs = std::polar(1.0, 2 * M_PI * dph);
                for (size_t i = ia; i < ib; i++) {
                    if (s->spoof && t_file0 + i / FS < sp_at) {
                        z *= zs;
                        continue;
                    }
                    const double ts = ts0 + (i - ia) * dts;
                    const double ms = ts * 1000 - std::floor(ts * 1000);
                    const int chip = std::min(CODE_LEN - 1, static_cast<int>(ms * CODE_LEN));
                    const double cv = s->code[static_cast<size_t>(chip)] * (nav_bit(*s, ts) ? -1.0 : 1.0);
                    const std::complex<double> v = (s->amp * cv) * z;
                    std::complex<double>* o = &acc[i * static_cast<size_t>(M)];
                    for (int a2 = 0; a2 < M; a2++) o[a2] += v * s->steer[static_cast<size_t>(a2)];
                    z *= zs;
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
                ou8[2 * q] = static_cast<uint8_t>(std::clamp(std::lround(127.5 + 127.5 * v.real()), 0L, 255L));
                ou8[2 * q + 1] = static_cast<uint8_t>(std::clamp(std::lround(127.5 + 127.5 * v.imag()), 0L, 255L));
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
    fprintf(fs, "{\"rate\": %.0f, \"channels\": %d, \"rf_hz\": %.1f, \"radius_m\": %.4f, \"format\": \"%s\",\n", FS, M, L1_HZ, R,
            fmtout.c_str());
    fprintf(fs, " \"station\": [%.7f, %.7f], \"alt_m\": %.1f, \"heading\": %.1f, \"week\": %d, \"tow\": %.3f, \"clock_ppm\": %.3f,\n",
            lat, lon, alt, heading, g_week, tow0, ppm);
    fprintf(fs, " \"truth\": [");
    for (size_t i = 0; i < sats.size(); i++) {
        const Sat& s = sats[i];
        fprintf(fs, "%s\n  {\"name\": \"%s\", \"azimuth\": %.2f, \"elevation\": %.2f, \"bearing\": %.2f, \"cn0\": %.1f}", i ? "," : "",
                sat_name(sat_key(Sys::GPS, s.prn)).c_str(), s.az, s.el, wrap360(heading - s.az), s.cn0);
    }
    if (jammed)
        fprintf(fs, ",\n  {\"name\": \"Jammer\", \"kind\": \"%s\", \"bearing\": %.2f, \"jnr_db\": %.1f, \"at\": %.2f, \"until\": %.2f}",
                jam.c_str(), jam_b, jam_jnr, jam_at, std::min(jam_until, secs));
    if (spoofer)
        fprintf(fs, ",\n  {\"name\": \"Spoofer\", \"bearing\": %.2f, \"db_over_genuine\": %.1f, \"fake_north_m\": %.0f, "
                    "\"fake_east_m\": %.0f, \"at\": %.2f, \"genuine\": %s}",
                sp_b, sp_db, sp_n, sp_e, sp_at, genuine ? "true" : "false");
    fprintf(fs, "\n ]}\n");
    fclose(fs);
    fprintf(stderr, "wrote %s (%zu samples x %d antennas, %zu satellites)\n", out.c_str(), N, M, sats.size());
    return 0;
}
