#pragma once

// BeiDou B1I for gnss_gen.cpp (band B1I, 1561.098 MHz; gen_core.hpp): the
// 2046-chip codes at 2.046 Mchip/s BAND-LIMITED to the receiver's +-1.2 MHz
// (the BPSK(2) main lobe is +-2.046 MHz: 83 % of the power is kept - each
// code period's waveform from its Fourier series, the harmonics within the
// band, sampled at 16 entries a chip), the NH code on the D1 satellites,
// real D1 / D2 messages from the plugin's encoder (nav_d1d2.cpp: ephemeris +
// clock + ionosphere, almanac of the scene's satellites incl. the expanded
// SV 31-63 pages, health, BDT - UTC), MEO / IGSO / GEO orbits - the GEOs in
// the broadcast GEO form (Table 5-11: the elements in a frame tilted -5 deg,
// sat_pos's `geo`), converted from the true orbit through the asked direction.
//
// The ionosphere: the core delays every satellite by GPS's Klobuchar (scaled
// to the carrier); a B1I receiver applies BeiDou's own model (other
// coefficients and shape - nav_d1d2.hpp klobuchar_bds) with the coefficients
// this module broadcasts, so each satellite's signal is moved by the
// difference (fill(): the code and the data, not the carrier) - the scene's
// ionosphere is then the one its satellites say. Off: --bds-iono gps.
//
// Options: --bds-igso LIST   the PRNs placed on IGSO orbits (default 6,7,8,9,10; GEOs are PRN 1-5 / 59-63,
//                            ICD Table 4-1; the rest MEO)
//          --bds-iono bds|gps  (above)
//          --bds-a0gps NS     BDT - GPST beyond the 14 s broadcast in D1 SF5 page 9 / D2 page 101 (default 0 =
//                            "not broadcast", as the satellites do today)
// Without --sky (--band B1I): a constellation like today's - GEOs C01-C04 at 140 / 80 / 110.5 / 160 E,
// IGSOs C06-C10 around 118 E, a 24-satellite MEO Walker shell (the scene keeps the highest --sats).

#include "../nav_d1d2.cpp"

namespace {
namespace gen_bds_b1i_impl {

using namespace gen;

constexpr int OS = 16;                         // waveform entries per chip
constexpr double BDS_MU = 3.986004418e14, BDS_WE = 7.2921150e-5;
constexpr int N_CHIPS = BDS_B1I_CODE_CHIPS;

// One code period band-limited to +-bw around the carrier: the chips (a
// rectangular pulse each) as a Fourier series over the period T = 1 ms,
// harmonics k / T with |k / T| <= bw kept; chip n is [n, n + 1) chips.
// w(x) = sum a_k e^(j 2 pi k x / N), a_k = X_k sinc(k / N) e^(-j pi k / N) / N,
// X_k = sum c_n e^(-j 2 pi k n / N). Real (the band is symmetric); entries
// x = i / OS, i = 0 .. N OS (the last = the first: interpolation wraps). Its
// mean power is the share of the chips' power inside the band (~0.83)
std::vector<float> bl_table(const std::vector<int8_t>& c, double bw_hz) {
    const int N = static_cast<int>(c.size());
    const int K = static_cast<int>(std::floor(bw_hz * 1e-3 + 1e-9));
    std::vector<cd> a(static_cast<size_t>(K) + 1);
    for (int k = 0; k <= K; k++) {
        cd X = 0;
        const cd st = std::polar(1.0, -2 * M_PI * k / N);
        cd z = 1;
        for (int n = 0; n < N; n++) {
            if ((n & 255) == 0) z = std::polar(1.0, -2 * M_PI * static_cast<double>(k) * n / N);
            X += static_cast<double>(c[static_cast<size_t>(n)]) * z;
            z *= st;
        }
        const double u = static_cast<double>(k) / N;
        const double sinc = k == 0 ? 1.0 : std::sin(M_PI * u) / (M_PI * u);
        a[static_cast<size_t>(k)] = X * sinc * std::polar(1.0, -M_PI * u) / static_cast<double>(N);
    }
    std::vector<float> t(static_cast<size_t>(N) * OS + 1);
    for (size_t i = 0; i < t.size(); i++) {
        const double x = static_cast<double>(i) / OS;
        const cd st = std::polar(1.0, 2 * M_PI * x / N);
        cd z = st;
        double v = a[0].real();
        for (int k = 1; k <= K; k++) {
            if ((k & 127) == 0) z = std::polar(1.0, 2 * M_PI * x * k / N);
            v += 2 * (a[static_cast<size_t>(k)] * z).real();
            z *= st;
        }
        t[i] = static_cast<float>(v);
    }
    return t;
}

struct B1iSat : SatGenOf<B1iSat> {
    int prn = 0;
    bool geo = false;
    std::shared_ptr<const std::vector<float>> tab;   // the band-limited code period
    std::vector<int8_t> nh;                          // D1: the NH code (+1 / -1)
    b1i::Message msg;                                // what it broadcasts
    KeplerSet truek;                                 // its true orbit (the almanac's elements: no GEO form there)
    double toe = 0;
    int week = 0;                                    // BDT week of toe
    Vec3 rx;                                         // the station (the ionosphere's difference)
    double lat = 0, lon = 0;
    bool iono_fix = true;
    // the subframe being sent (its index in the week: D1 6 s, D2 0.6 s) and its bits
    int64_t cur_i = -1;
    std::array<uint8_t, 300> cur{};

    // BeiDou's model minus the core's (GPS Klobuchar scaled to B1I) at the
    // satellite's direction now (s): the extra delay its signal gets
    double iono_delta(double t_bdt) const {
        Vec3 p;
        double dtc;
        sat_pos(ge, t_bdt, &p, &dtc);
        double az, el;
        az_el(rx, p, &az, &el);
        if (!std::isfinite(az) || el < -5) return 0;
        const double s = (L1_HZ / fc) * (L1_HZ / fc);
        return b1i::klobuchar_bds(msg.iono, lat, lon, az, std::max(el, 0.0), t_bdt) -
               s * klobuchar(g_iu, lat, lon, az, std::max(el, 0.0), t_bdt + 14.0 + 0.075);
    }

    const std::array<uint8_t, 300>& subframe(int64_t i) {
        if (i == cur_i) return cur;
        cur_i = i;
        uint8_t L[300];
        if (!geo) {
            const int sow = static_cast<int>(i * 6), fraid = static_cast<int>(i % 5) + 1;
            const int amid = static_cast<int>((sow / 720) % 3) + 1;
            b1i::d1_layout(msg, fraid, sow, b1i::d1_page(sow), amid, L);
        } else {
            const int fraid = static_cast<int>(i % 5) + 1, sow = static_cast<int>((i / 5) * 3);
            const int amid = static_cast<int>((sow / 360) % 3) + 1;
            b1i::d2_layout(msg, fraid, sow, b1i::d2_page(fraid, sow), amid, L);
        }
        bds_subframe_encode(L, cur.data());
        return cur;
    }

    void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
        const double extra = iono_fix ? iono_delta(t0) : 0.0;
        const float* tb = tab->data();
        for (size_t k = k0; k < k0 + n; k++) {
            double t = t0 + k * dt - extra;
            t -= std::floor(t / WEEK_S) * WEEK_S;   // BDT seconds of week
            const double msf = t * 1000;
            const int64_t ms = static_cast<int64_t>(std::floor(msf));
            const double x = (msf - static_cast<double>(ms)) * N_CHIPS * OS;
            const int64_t xi = std::min<int64_t>(static_cast<int64_t>(x), static_cast<int64_t>(N_CHIPS) * OS - 1);
            const double fr = x - static_cast<double>(xi);
            const double cv = tb[xi] + fr * (tb[xi + 1] - tb[xi]);
            int bit;
            double s = 1;
            if (!geo) {
                bit = subframe(ms / 6000)[static_cast<size_t>((ms % 6000) / 20)];
                s = nh[static_cast<size_t>(ms % 20)];
            } else {
                bit = subframe(ms / 600)[static_cast<size_t>((ms % 600) / 2)];
            }
            out[k - k0] = cd(cv * s * (bit ? -1.0 : 1.0), 0.0);
        }
    }
    std::string truth() const override {
        return std::string(", \"message\": \"") + (geo ? "D2\", \"geo\": true" : "D1\"") + ", \"prn\": " + std::to_string(prn) +
               ", \"eph\": \"" + b1i::fields_text(msg.eph, msg.iono) + "\"";
    }
};

// the GEO form of a true orbit (Table 5-11): its state at toe in the frame
// that is ECEF at toe (inertial: the node of the true elements there is
// omega0 - we toe), turned into the frame tilted +5 deg about x (the GEO
// algorithm puts R_X(-5 deg) back), its elements there; omega0 + we toe
// again. (The GEO spec's node doesn't drift: omegadot 0 in both forms)
KeplerSet geo_form(const KeplerSet& k, double toe) {
    const double a = k.sqrta * k.sqrta, e = k.e;
    double E = k.m0;
    for (int i = 0; i < 30; i++) E -= (E - e * std::sin(E) - k.m0) / (1 - e * std::cos(E));
    const double nu = std::atan2(std::sqrt(1 - e * e) * std::sin(E), std::cos(E) - e);
    const double p = a * (1 - e * e), r = a * (1 - e * std::cos(E));
    const double W = k.omega0 - BDS_WE * toe, I = k.i0, w = k.omega;
    // perifocal -> frame: R3(-W) R1(-I) R3(-w)
    auto rot = [&](double px, double py) {
        const double cw = std::cos(w), sw = std::sin(w), ci = std::cos(I), si = std::sin(I), cW = std::cos(W), sW = std::sin(W);
        const double x1 = cw * px - sw * py, y1 = sw * px + cw * py;   // R3(-w)
        const double y2 = ci * y1, z2 = si * y1;                          // R1(-I)
        return Vec3{cW * x1 - sW * y2, sW * x1 + cW * y2, z2};            // R3(-W)
    };
    const Vec3 P = rot(r * std::cos(nu), r * std::sin(nu));
    const double vs = std::sqrt(BDS_MU / p);
    const Vec3 V = rot(-vs * std::sin(nu), vs * (e + std::cos(nu)));
    const double f = 5.0 * PI / 180, cf = std::cos(f), sf = std::sin(f);
    auto rx5 = [&](const Vec3& v) { return Vec3{v.x, cf * v.y + sf * v.z, -sf * v.y + cf * v.z}; };   // R_X(+5 deg)
    const Vec3 Pg = rx5(P), Vg = rx5(V);
    // its elements
    const Vec3 h{Pg.y * Vg.z - Pg.z * Vg.y, Pg.z * Vg.x - Pg.x * Vg.z, Pg.x * Vg.y - Pg.y * Vg.x};
    const double hn = norm(h), rn = norm(Pg);
    const double Ig = std::acos(std::clamp(h.z / hn, -1.0, 1.0));
    const double Wg = std::atan2(h.x, -h.y);
    const Vec3 nodev{std::cos(Wg), std::sin(Wg), 0};
    const double vv = dot(Vg, Vg), rv = dot(Pg, Vg);
    const Vec3 ev = (1.0 / BDS_MU) * ((vv - BDS_MU / rn) * Pg - rv * Vg);
    const double eg = norm(ev);
    // argument of latitude, argument of perigee (u - nu), true -> eccentric -> mean anomaly
    const Vec3 hu = (1.0 / hn) * h;
    const Vec3 nxh{hu.y * nodev.z - hu.z * nodev.y, hu.z * nodev.x - hu.x * nodev.z, hu.x * nodev.y - hu.y * nodev.x};
    const double u = std::atan2(dot(Pg, nxh), dot(Pg, nodev));
    // (e sin nu = (r.v) h / (mu r), e cos nu = h^2 / (mu r) - 1)
    const double nug = std::atan2(rv * hn, hn * hn - BDS_MU * rn);
    const double wg = u - nug;
    const double Eg = 2 * std::atan2(std::sqrt(1 - eg) * std::sin(nug / 2), std::sqrt(1 + eg) * std::cos(nug / 2));
    KeplerSet g = k;
    g.e = eg;
    g.i0 = Ig;
    g.omega = std::remainder(wg, 2 * PI);
    g.m0 = std::remainder(Eg - eg * std::sin(Eg), 2 * PI);
    g.omega0 = std::remainder(Wg + BDS_WE * toe, 2 * PI);
    g.omegadot = 0;
    g.idot = 0;
    return g;
}

std::vector<int> g_igso = {6, 7, 8, 9, 10};
bool g_iono_fix = true;
double g_a0gps = 0;
bool g_opts = false;
void read_opts(const GenEnv& env) {
    if (g_opts) return;
    g_opts = true;
    const std::string l = env.opt_s("--bds-igso", "");
    if (!l.empty()) {
        g_igso.clear();
        size_t a = 0;
        while (a < l.size()) {
            size_t b = l.find(',', a);
            if (b == std::string::npos) b = l.size();
            g_igso.push_back(atoi(l.substr(a, b - a).c_str()));
            a = b + 1;
        }
    }
    g_iono_fix = env.opt_s("--bds-iono", "bds") != "gps";
    g_a0gps = env.opt_d("--bds-a0gps", 0) * 1e-9;
}

std::shared_ptr<const std::vector<float>> table_of(int prn) {
    static std::map<int, std::shared_ptr<const std::vector<float>>> cache;
    auto& p = cache[prn];
    if (!p) p = std::make_shared<const std::vector<float>>(bl_table(bds_b1i_code(prn), 1.2e6));
    return p;
}

// a satellite flying k (true elements; harmonics / clock as given) - its ephemeris
// as the message carries it, quantised; GEOs in the GEO form
std::unique_ptr<SatGen> make_sat(const GenEnv& env, int prn, const KeplerSet& k, double toe, int week, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(0, 1);
    auto s = std::make_unique<B1iSat>();
    s->prn = prn;
    s->geo = bds_b1i_is_geo(prn);
    s->key = sat_key(Sys::BDS, prn);
    s->sig = Sig::BDS_B1I;
    s->fc = sig_def(Sig::BDS_B1I).carrier_hz;
    s->t_off = sys_offset_s(Sys::BDS, env.leap());
    s->truek = k;
    s->toe = toe;
    s->week = week;
    s->rx = env.rx;
    s->lat = env.lat;
    s->lon = env.lon;
    s->iono_fix = g_iono_fix;
    s->tab = table_of(prn);
    for (int8_t c : bds_b1i_nh_code()) s->nh.push_back(c);
    const KeplerSet b = s->geo ? geo_form(k, toe) : k;
    b1i::Ephem e;
    e.week = week;
    e.toe = e.toc = toe;
    e.sqrta = b.sqrta;
    e.e = b.e;
    e.i0 = b.i0;
    e.omega0 = b.omega0;
    e.omega = b.omega;
    e.m0 = b.m0;
    e.dn = b.dn;
    e.idot = b.idot;
    e.omegadot = b.omegadot;
    // small harmonic terms and a clock, drawn here (never in fill: the noise follows rng)
    e.cuc = 3e-6 * (U(rng) - 0.5);
    e.cus = 1.2e-5 * (U(rng) - 0.5);
    e.crc = 300 * (U(rng) - 0.5);
    e.crs = 150 * (U(rng) - 0.5);
    e.cic = 2e-7 * (U(rng) - 0.5);
    e.cis = 2e-7 * (U(rng) - 0.5);
    e.a0 = 1e-3 * (U(rng) - 0.5);
    e.a1 = 2e-11 * (U(rng) - 0.5);
    e.tgd1 = 2e-8 * (U(rng) - 0.5);
    e.tgd2 = 2e-8 * (U(rng) - 0.5);
    e.aode = e.aodc = 1;
    e.urai = 2;
    s->msg.eph = b1i::quantised(e);
    // the ionosphere coefficients: the DLR merged broadcast's BDSA / BDSB of 2026-10-20
    b1i::Iono io;
    io.ok = true;
    const double a[4] = {3.3528e-08, 6.7055e-08, -1.0133e-06, 1.6093e-06}, bb[4] = {1.1878e+05, 3.2768e+04, 7.8643e+05, -7.8643e+05};
    for (int i = 0; i < 4; i++) {
        io.a[i] = a[i];
        io.b[i] = bb[i];
    }
    s->msg.iono = b1i::quantised(io);
    // BDT - UTC: GPS - UTC less the 14 s (ICD 3.3)
    s->msg.utc.ok = true;
    s->msg.utc.dtls = s->msg.utc.dtlsf = env.leap() - 14;
    s->msg.utc.wnlsf = (week - 100) & 0xFF;
    s->msg.gnss.a0gps = g_a0gps;
    s->ge = b1i::to_eph(s->msg.eph, s->key, s->geo);
    if (s->geo) {
        // the GEO form must fly the true orbit (to a few mm, the quantisation's metres aside)
        Eph tr = kepler_eph(Sys::BDS, s->key, k, toe);
        Eph gf = kepler_eph(Sys::BDS, s->key, b, toe);
        gf.geo = true;
        for (double dt : {0.0, 1800.0, -1800.0}) {
            Vec3 p1, p2;
            double c1, c2;
            sat_pos(tr, toe + dt, &p1, &c1);
            sat_pos(gf, toe + dt, &p2, &c2);
            if (norm(p1 - p2) > 0.01) fprintf(stderr, "C%02d: the GEO form is %.3f m off its true orbit\n", prn, norm(p1 - p2));
        }
    }
    return s;
}

bool is_igso(int prn) { return std::find(g_igso.begin(), g_igso.end(), prn) != g_igso.end(); }

std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
    read_opts(env);
    if (w.num < 1 || w.num > 63) {
        *why = "BeiDou PRN 1-63";
        return nullptr;
    }
    int week;
    double t0;
    sys_time(Sys::BDS, env.week, env.tow0, env.leap(), &week, &t0);
    const double toe = std::floor(t0 / 3600.0) * 3600.0;   // the BDT hour (5.2.4.12)
    const OrbitSpec& o = bds_b1i_is_geo(w.num) ? ORBIT_BDS_GEO : is_igso(w.num) ? ORBIT_BDS_IGSO : ORBIT_BDS_MEO;
    KeplerSet k = orbit_through(o, env.rx, w.az, w.el, t0, toe, rng);
    return make_sat(env, w.num, k, toe, week, rng);
}

// a constellation like 2026's (nav_d1d2.hpp's research table): GEO C01-C04, IGSO
// C06-C10 (one ground track around 118 E), 24 MEOs in a Walker 24/3/1 shell
std::vector<std::unique_ptr<SatGen>> constellation(const GenEnv& env, std::mt19937& rng) {
    read_opts(env);
    std::uniform_real_distribution<double> U(0, 1);
    int week;
    double t0;
    sys_time(Sys::BDS, env.week, env.tow0, env.leap(), &week, &t0);
    const double toe = std::floor(t0 / 3600.0) * 3600.0;
    std::vector<std::unique_ptr<SatGen>> v;
    auto deg = [](double d) { return d * PI / 180; };
    const double ageo = std::cbrt(BDS_MU / (BDS_WE * BDS_WE));
    const double lons[4] = {140.0, 80.0, 110.5, 160.0};
    for (int i = 0; i < 4; i++) {
        KeplerSet k;
        k.sqrta = std::sqrt(ageo);
        k.e = 0.0002 + 0.0003 * U(rng);
        k.i0 = deg(0.5 + 1.5 * U(rng));
        k.omega = 0;
        k.m0 = 0;
        k.omega0 = std::remainder(deg(lons[i]) + BDS_WE * toe, 2 * PI);   // the node at the longitude at toe (u = 0)
        v.push_back(make_sat(env, i + 1, k, toe, week, rng));
    }
    for (int j = 0; j < 5; j++) {
        KeplerSet k;
        k.sqrta = std::sqrt(42164170.0);
        k.e = 0.002 + 0.002 * U(rng);
        k.i0 = deg(55);
        k.omega = deg(360 * U(rng) - 180);
        const double u = 2 * PI * j / 5;
        k.m0 = std::remainder(u - k.omega, 2 * PI);
        k.omegadot = -1.6e-9;
        k.omega0 = std::remainder(deg(118) + BDS_WE * toe - u, 2 * PI);   // crosses the equator northbound at 118 E
        v.push_back(make_sat(env, 6 + j, k, toe, week, rng));
    }
    const int meo[24] = {11, 12, 13, 14, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 32, 33, 34, 35, 36, 37, 41, 42};
    for (int i = 0; i < 24; i++) {
        const int plane = i / 8, slot = i % 8;
        KeplerSet k;
        k.sqrta = std::sqrt(27906100.0);
        k.e = 0.0005 + 0.001 * U(rng);
        k.i0 = deg(55 + 0.5 * (U(rng) - 0.5));
        k.omega = deg(360 * U(rng) - 180);
        k.m0 = std::remainder(deg(45.0 * slot + 15.0 * plane) - k.omega, 2 * PI);
        k.omegadot = -6.6e-9;
        k.dn = 4e-9 * (U(rng) - 0.5);
        k.omega0 = std::remainder(deg(120.0 * plane + 15) + BDS_WE * toe, 2 * PI);
        v.push_back(make_sat(env, meo[i], k, toe, week, rng));
    }
    return v;
}

// the almanac (every B1I satellite of the scene, at toa = the 4096 s step at or
// before the start) + health into each satellite's message
void ready(const GenEnv& env, const std::vector<SatGen*>& sats) {
    (void)env;
    std::vector<B1iSat*> b;
    for (SatGen* s : sats)
        if (auto* x = dynamic_cast<B1iSat*>(s)) b.push_back(x);
    if (b.empty()) return;
    const double toa = std::floor(b[0]->toe / 4096.0) * 4096.0;
    b1i::Alm alm[64];
    for (const B1iSat* s : b) {
        const KeplerSet& k = s->truek;
        const double dt = toa - s->toe;
        const double n = std::sqrt(BDS_MU / std::pow(k.sqrta, 6)) + k.dn;
        b1i::Alm a;
        a.ok = true;
        a.sqrta = k.sqrta;
        a.e = k.e;
        a.di = k.i0 - (s->geo ? 0.0 : 0.30 * PI);
        a.omega0 = std::remainder(k.omega0 + k.omegadot * dt, 2 * PI);
        a.omega = k.omega;
        a.m0 = std::remainder(k.m0 + n * dt, 2 * PI);
        a.omegadot = k.omegadot;
        a.a0 = s->msg.eph.a0 + s->msg.eph.a1 * dt;
        a.a1 = s->msg.eph.a1;
        a.toa = toa;
        alm[s->prn] = b1i::quantised(a);
    }
    for (B1iSat* s : b) {
        for (int i = 0; i < 64; i++) s->msg.alm[i] = alm[i];
        s->msg.toa = static_cast<int>(toa);
        s->msg.wna = s->week & 0xFF;
        s->cur_i = -1;
    }
}

const GenReg reg_gen_bds_b1i(Sys::BDS, "B1I", place, constellation, ready);

}  // namespace gen_bds_b1i_impl
}  // namespace
