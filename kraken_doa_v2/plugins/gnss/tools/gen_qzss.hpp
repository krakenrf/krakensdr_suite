#pragma once

// QZSS for gnss_gen.cpp (band L1; gen_core.hpp is the interface) + the L1C of GPS
// and QZSS satellites (--add L1C):
// - a QZS's ranging signal: L1C/A (PRN 193-202: hard chips as GPS's) or L1C/B (PRN
//   203-206: the C/A-family code x BOC(1,1), band-limited) with LNAV - the plugin's
//   encoder (nav_lnav.cpp lnav_build) + QZSS's own fields (nav_qzss.hpp: health 1 on
//   an L1C/A satellite / 16 on an L1C/B one - the bit of the signal NOT sent is 1,
//   IS-QZSS-PNT-006 4.1.2.3 (4); the IODC's 2 MSBs 11 = a 2-hour fit; toe on the
//   hour after the scene's start - QZSS sends each ephemeris the hour before its toe
//   (broadcast RINEX 2022 / 2026: 60 min); AODO 11111, L2P flag 1) and its subframe
//   4 / 5 pages (data ID 3: SV ID 56 Klobuchar + UTC, 51 almanac epoch + health, the
//   scene's QZS as almanacs). Time QZSST = GPST
// - L1S (SLAS, PRN 183-186 / 189 on QZS-1 / 2 / 4 / 1R / 3): SBAS-format 250 bit/s
//   null messages (MT 63, preamble cycle 0x53 / 0x9A / 0xC6 from the GPS second, CRC-24Q,
//   the K = 7 code running on across messages - fec.cpp), 2 ms symbols, on Q, 2.5 dB
//   under the C/A (IS-QZSS-L1S-009 Table 3.1.8-1: -161.0 dBW against -158.5)
// - L1C (--add L1C, GenAddReg for GPS and QZSS): the pilot (L1CP: code x the L1CO
//   overlay, BOC(1,1) on the 29 of 33 chips, 0 on the four TMBOC BOC(6,1) chips - 0.7 %
//   of their power is in 2.4 MHz) and the data (L1CD: code x CNAV-2 symbols, BOC(1,1)),
//   in phase, band-limited, in quadrature with the C/A (IS-GPS-800J 3.2.1.6.1); in-band
//   powers against the C/A: pilot -1.07 dB, data -5.26 dB (the research's 2.1). CNAV-2
//   frames from the plugin's encoders (nav_cnav2.hpp subframe 2 = the satellite's orbit
//   + clock, subframe 3 page 1 UTC + ionosphere; ldpc.hpp cnav2_encode), frames and the
//   overlay from the week's start every 18 s
// Orbits: QZO (ORBIT_QZO) for 193-197 / 203 / 204, GEO 199 / 200 / 205 (QZS-3 / 6:
// ORBIT_QZS_GEO), QGEO 201 / 206 (QZS-7: i 5 deg). --const QZSS: the 2026 service -
// QZS-2 (194 + L1S 184), QZS-4 (195 + 185), QZS-1R (203 L1C/B + 186) on nominal QZOs
// over 140 / 137.5 / 133 E at apogee 8 h apart (not the satellites' real phases), QZS-3
// (199 + 189) at 127 E, QZS-6 (205 L1C/B) at 90.5 E.
// No SBAS module here (gen_sbas.hpp is SBAS's own); L1S carries only null messages
// until the SBAS codec is merged (nav_sbas.cpp decodes L1S's framing).
// Options: --qzss-no-l1s; --qzss-ca-off T (from T s into the scene the ranging signal -
// L1C/A / L1C/B - is off, L1S stays: a second signal tracked alone); --qzss-bw HZ (the band-limiting low-pass's cut-off,
// 1.1e6); --qzss-alert-at T (from T s into the scene every QZS sends its default
// message - TLM / HOW with the alert flag, words 3-10 1010... with zero parity,
// IS-QZSS-PNT-006 Table 4.1.1-4); --l1c-prns P,... (the GPS PRNs given L1C by --add
// L1C, default all); --l1c-orbit-err M (the CNAV-2 orbit moved M m along the track:
// a satellite whose L1C and C/A disagree)

#include "../nav_cnav2.cpp"
#include "../nav_qzss.cpp"

namespace {
namespace gen_qzss_impl {

using namespace gen;

constexpr int OS = 32;     // table entries per chip
constexpr int HALF = 12;   // the low-pass's half length (chips)
constexpr double CHIP = 1.023e6;

// QGEO (QZS-7, PS-QZSS-005 Table 3.2-4: i ~5 deg, e ~0.008)
constexpr OrbitSpec ORBIT_QZS_QGEO = {OrbitClass::GEO, 42164000.0, 5.0, 0.007, 0.002, MU, OMEGA_E, 0, true};

// the band-limited BOC(1,1) chip (sin-phased: +1 in the first half, gen_core's boc11):
// a Blackman-windowed sinc low-pass of cut-off bw, OS points per chip over [-HALF, HALF + 1]
std::vector<double> boc_pulse(double bw) {
    const double tc = 1.0 / CHIP, T = HALF * tc;
    auto h = [&](double t) {
        if (std::fabs(t) >= T) return 0.0;
        const double x = 2 * bw * t;
        const double s = x == 0 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
        const double w = 0.42 + 0.5 * std::cos(M_PI * t / T) + 0.08 * std::cos(2 * M_PI * t / T);
        return 2 * bw * s * w;
    };
    constexpr int SUB = 64;
    std::vector<double> p(static_cast<size_t>((2 * HALF + 1) * OS + 1));
    for (size_t j = 0; j < p.size(); j++) {
        const double u = static_cast<double>(j) / OS - HALF;
        double acc = 0;
        for (int q = 0; q < SUB; q++) {
            const double v = (q + 0.5) / SUB;
            acc += (v < 0.5 ? 1.0 : -1.0) * h((u - v) * tc);
        }
        p[j] = acc * tc / SUB;
    }
    return p;
}
// one code period (chips x BOC(1,1)) through it: OS entries per chip + 1 wrap entry
std::shared_ptr<const std::vector<float>> bl_table(const std::vector<int8_t>& c, const std::vector<double>& p) {
    const int N = static_cast<int>(c.size());
    auto t = std::make_shared<std::vector<float>>(static_cast<size_t>(N * OS + 1));
    for (int i = 0; i < N * OS; i++) {
        const int n = i / OS, r = i % OS;
        double acc = 0;
        for (int m = n - HALF - 1; m <= n + HALF; m++) {
            const int j = (n - m) * OS + r + HALF * OS;
            if (j < 0 || j >= static_cast<int>(p.size())) continue;
            acc += c[static_cast<size_t>(((m % N) + N) % N)] * p[static_cast<size_t>(j)];
        }
        (*t)[static_cast<size_t>(i)] = static_cast<float>(acc);
    }
    (*t)[static_cast<size_t>(N * OS)] = (*t)[0];
    return t;
}
double rms_of(const std::vector<float>& t) {
    double s = 0;
    for (size_t i = 0; i + 1 < t.size(); i++) s += static_cast<double>(t[i]) * t[i];
    return std::sqrt(s / static_cast<double>(t.size() - 1));
}
// the table at code phase x (chips, 0 .. N)
inline double tab_at(const float* t, size_t len, double x) {
    const double ph = x * OS;
    const size_t i0 = std::min(len - 1, static_cast<size_t>(ph));
    const double w = ph - static_cast<double>(i0);
    return t[i0] + w * (t[i0 + 1] - t[i0]);
}

std::vector<double> g_pulse;
double g_pulse_bw = 0;
const std::vector<double>& pulse(const GenEnv& env) {
    const double bw = env.opt_d("--qzss-bw", 1.1e6);
    if (g_pulse.empty() || g_pulse_bw != bw) {
        g_pulse = boc_pulse(bw);
        g_pulse_bw = bw;
    }
    return g_pulse;
}

// QZSS's orbit classes by the C/A PRN of the satellite (IS-QZSS-PNT-006 Table 3.2.1-1)
const OrbitSpec& orbit_of(int ca_prn) {
    if (ca_prn == 199 || ca_prn == 200) return ORBIT_QZS_GEO;
    if (ca_prn == 201) return ORBIT_QZS_QGEO;
    return ORBIT_QZO;
}
// the satellite's L1S PRN (IS-QZSS-L1S-009 Table 3.2.2-1), 0 = none
int l1s_of(int ca_prn) {
    switch (ca_prn) {
    case 193: return 183;
    case 194: return 184;
    case 195: return 185;
    case 196: return 186;
    case 199: return 189;
    default: return 0;
    }
}

// the scene's QZS (ready()): their almanacs and 6-bit healths for the pages
struct Scene {
    std::vector<QzsAlm> alm;
    int health[10] = {};
    double toa = 0;
    int wna = 0;
};

struct QzssSat : SatGenOf<QzssSat> {
    int prn = 0;                    // the ranging signal's PRN (193-202 L1C/A, 203-206 L1C/B)
    int sat = 0;                    // the satellite's C/A PRN (its key)
    bool cb = false;
    LnavEph e;
    std::array<float, CODE_LEN> code{};
    std::shared_ptr<const std::vector<float>> tcb;   // L1C/B: band-limited code x BOC
    double acb = 1;
    int l1s = 0;
    std::array<float, CODE_LEN> l1s_code{};
    double al1s = 0;
    double alert_at = 1e300;        // GPS time (s, the scene's) from which the default message is sent
    double ca_off_at = 1e300;       // ... from which the ranging signal is off (L1S alone)
    std::shared_ptr<Scene> scene;
    std::map<long long, std::array<uint8_t, 300>> sf_cache;
    long long bit_key = -1;
    int bit_val = 0;
    FrameCache<std::array<uint8_t, 500>> l1s_msgs;   // per GPS second: the message's 500 symbols

    // subframe idx (t / 6 s of the week): QZSS LNAV, or its default message (alert)
    const std::array<uint8_t, 300>& subframe_bits(long long idx, bool alert) {
        const long long ck = idx * 2 + (alert ? 1 : 0);
        auto it = sf_cache.find(ck);
        if (it != sf_cache.end()) return it->second;
        const int sfid = static_cast<int>(idx % 5) + 1;
        const int tow = static_cast<int>((idx + 1) % 100800);
        const long long frame = idx / 5;
        uint32_t d[10];
        if (sfid <= 3) {
            lnav_build(sfid, e, g_iu, tow, g_week, d);
            qzs_lnav_patch(sfid, d);
        } else if (sfid == 4) {
            if (frame % 2 == 0 || !scene) qzs_iono_build(g_iu, 56, 4, tow, d);
            else qzs_p51_build(scene->toa, scene->wna, scene->health, 4, tow, d);
        } else {
            if (scene && !scene->alm.empty()) qzs_alm_build(scene->alm[static_cast<size_t>(frame % static_cast<long long>(scene->alm.size()))], 5, tow, d);
            else qzs_text_build("KRAKENSDR TEST SCENE", 5, tow, d);
        }
        std::array<uint8_t, 300> b{};
        unsigned prev = 0;
        for (int w = 0; w < 10; w++) {
            uint32_t word;
            if (alert && w >= 2) word = w < 9 ? 0x2AAAAA80u : 0x2AAAAA00u;   // Table 4.1.1-4: 1010..., the parity bits 0
            else if (alert && w == 1) word = lnav_encode_nib(d[w] | (1u << 6), prev);   // HOW: the alert flag (bit 48)
            else word = (w == 1 || w == 9) ? lnav_encode_nib(d[w], prev) : lnav_encode(d[w], prev);
            for (int i = 0; i < 30; i++) b[static_cast<size_t>(w * 30 + i)] = (word >> (29 - i)) & 1;
            prev = word & 3;
        }
        if (sf_cache.size() > 8) sf_cache.clear();
        return sf_cache[ck] = b;
    }
    // the bit's subframe and place from ONE floor of t_sv x 50 (the bit's index): a second
    // floor of (t - 6 idx) / 0.02 could land a bit early at an edge (4.2 / 0.02 = 209.99..)
    // and send the previous bit for the whole 20 ms (a parity error at 46 dB-Hz)
    int nav_bit(double t_sv) {
        const long long key = static_cast<long long>(std::floor(t_sv * 50));
        if (key == bit_key) return bit_val;
        bit_key = key;
        constexpr long long PER = 50LL * 604800;   // bits per week
        const long long wk = key >= 0 ? key / PER : -((-key + PER - 1) / PER);
        const long long k = key - wk * PER;
        const long long idx = k / 300;
        const int bit = static_cast<int>(k % 300);
        // (the alert from the subframe that starts at or after alert_at)
        const bool alert = static_cast<double>(wk) * WEEK_S + static_cast<double>(idx) * 6.0 >= alert_at;
        bit_val = subframe_bits(idx, alert)[static_cast<size_t>(bit)];
        return bit_val;
    }
    // L1S: the 500 symbols of the message that starts at GPS second s (week-relative, unwrapped)
    static void l1s_msg_bits(int64_t s, uint8_t m[250]) {
        for (int i = 0; i < 250; i++) m[i] = 0;
        const uint8_t pre = SBAS_PREAMBLE[static_cast<size_t>(((s % 3) + 3) % 3)];
        for (int i = 0; i < 8; i++) m[i] = (pre >> (7 - i)) & 1;
        for (int i = 0; i < 6; i++) m[8 + i] = (63 >> (5 - i)) & 1;   // MT 63: null message
        sbas_msg_put_crc(m);
    }
    int l1s_sym(double t) {
        // (the symbol and its message from one floor, as nav_bit)
        const int64_t key = static_cast<int64_t>(std::floor(t * 500));
        const int64_t s = key >= 0 ? key / 500 : -((-key + 499) / 500);
        const auto& f = l1s_msgs.get(s, [&](int64_t i, std::array<uint8_t, 500>& out) {
            // the encoder's state: the previous message's last six bits (the stream never resets)
            uint8_t prev[250], cur[250];
            l1s_msg_bits(i - 1, prev);
            l1s_msg_bits(i, cur);
            unsigned st = 0;
            for (int k = 244; k < 250; k++) st = (static_cast<unsigned>(prev[k]) << 5) | (st >> 1);
            conv_encode(cur, 250, out.data(), CONV_STD, &st);
        });
        return f[static_cast<size_t>(key - s * 500)];
    }

    void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
        const size_t len = cb ? static_cast<size_t>(CODE_LEN) * OS : 0;
        for (size_t k = k0; k < k0 + n; k++) {
            const double ts = t0 + k * dt;
            const double ms = ts * 1000 - std::floor(ts * 1000);
            const double nb = nav_bit(ts) ? -1.0 : 1.0;
            double v;
            if (ts >= ca_off_at) v = 0;
            else if (cb) v = acb * tab_at(tcb->data(), len, ms * CODE_LEN) * nb;
            else v = code[static_cast<size_t>(std::min(CODE_LEN - 1, static_cast<int>(ms * CODE_LEN)))] * nb;
            double q = 0;
            if (l1s) {
                const int chip = std::min(CODE_LEN - 1, static_cast<int>(ms * CODE_LEN));
                q = al1s * l1s_code[static_cast<size_t>(chip)] * (l1s_sym(ts) ? -1.0 : 1.0);
            }
            out[k - k0] = cd(v, q);
        }
    }
    std::string truth() const override {
        const Eph& g = ge;
        char b[1200];
        snprintf(b, sizeof b,
                 ", \"prn\": %d, \"l1s\": %d, \"orbit\": \"%s\", \"eph\": {\"iode\": %d, \"iodc\": %d, \"health\": %d, \"ura\": %d, "
                 "\"toe\": %.17g, \"toc\": %.17g, \"sqrta\": %.17g, \"e\": %.17g, \"i0\": %.17g, \"omega0\": %.17g, \"omega\": %.17g, "
                 "\"m0\": %.17g, \"dn\": %.17g, \"idot\": %.17g, \"omegadot\": %.17g, \"cuc\": %.17g, \"cus\": %.17g, \"crc\": %.17g, "
                 "\"crs\": %.17g, \"cic\": %.17g, \"cis\": %.17g, \"af0\": %.17g, \"af1\": %.17g, \"af2\": %.17g, \"tgd\": %.17g}",
                 prn, l1s, &orbit_of(sat) == &ORBIT_QZO ? "QZO" : &orbit_of(sat) == &ORBIT_QZS_QGEO ? "QGEO" : "GEO", e.iode2, e.iodc,
                 e.health, e.ura, g.toe, g.toc, g.sqrta, g.e, g.i0, g.omega0, g.omega, g.m0, g.dn, g.idot, g.omegadot, g.cuc, g.cus,
                 g.crc, g.crs, g.cic, g.cis, g.af0, g.af1, g.af2, g.tgd);
        return b;
    }
};

// the elements at the LNAV encoder's resolution (QZSS's fields)
LnavEph quantised(const LnavEph& e) {
    uint32_t d[10];
    LnavEph r = e;
    int tow;
    for (int sf = 1; sf <= 3; sf++) {
        lnav_build(sf, e, g_iu, 1, g_week, d);
        qzs_lnav_patch(sf, d);
        lnav_subframe(d, &r, nullptr, &tow);
    }
    r.prn = e.prn;
    return r;
}

// a QZS with signal prn (193-206) on orbit k (elements at toe)
std::unique_ptr<SatGen> make_sat(const GenEnv& env, int prn, const KeplerSet& k, double toe, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(0, 1);
    auto s = std::make_unique<QzssSat>();
    s->prn = prn;
    s->cb = qzs_is_l1cb(prn);
    s->sat = s->cb ? qzs_ca_partner(prn) : prn;
    s->key = sat_key(Sys::QZSS, s->sat);
    s->sig = s->cb ? Sig::QZS_CB : Sig::QZS_CA;
    s->fc = L1_HZ;
    s->t_off = sys_offset_s(Sys::QZSS, env.leap());
    LnavEph& e = s->e;
    e.prn = s->sat;
    e.sqrta = k.sqrta;
    e.e = k.e;
    e.i0 = k.i0;
    e.omega0 = k.omega0;
    e.omega = k.omega;
    e.m0 = k.m0;
    e.dn = k.dn;
    e.idot = k.idot;
    e.omegadot = k.omegadot;
    e.cuc = 2e-6 * (U(rng) - 0.5);
    e.cus = 4e-6 * (U(rng) - 0.5);
    e.crc = 200 * (U(rng) - 0.5);
    e.crs = 200 * (U(rng) - 0.5);
    e.cic = 1e-7 * (U(rng) - 0.5);
    e.cis = 1e-7 * (U(rng) - 0.5);
    e.toe = e.toc = toe;
    e.af0 = 2e-4 * (U(rng) - 0.5);
    e.af1 = 1e-11 * (U(rng) - 0.5);
    e.tgd = -4e-9 * U(rng);
    e.ura = 1;
    // the 6 bits: the signal NOT sent marked unhealthy (L1C/B's on an L1C/A satellite,
    // L1C/A's on an L1C/B one - IS-QZSS-PNT-006 4.1.2.3 (4); RINEX 2026: 1 / 16)
    e.health = s->cb ? 0x10 : 0x01;
    // the IODC: 2 MSBs 11 = the 2-hour fit (Table 4.1.2-6), its 8 LSBs the IODE
    e.iode2 = e.iode3 = (13 * (s->sat - 192) + static_cast<int>(toe / 3600)) & 0xFF;
    e.iodc = 0x300 | e.iode2;
    e.fit4h = true;
    e.have1 = e.have2 = e.have3 = true;
    e = quantised(e);
    s->ge = lnav_to_eph(e, s->key);
    const auto chips = qzs_ca_code(prn);
    if (s->cb) {
        s->tcb = bl_table(chips, pulse(env));
        s->acb = 1 / rms_of(*s->tcb);   // mean power 1 inside the band: the C/N0 asked is the measured one
    } else {
        for (int i = 0; i < CODE_LEN; i++) s->code[static_cast<size_t>(i)] = chips[static_cast<size_t>(i)];
    }
    if (!env.opt_f("--qzss-no-l1s")) {
        s->l1s = l1s_of(s->sat);
        if (s->l1s) {
            const auto c = qzs_ca_code(s->l1s);
            for (int i = 0; i < CODE_LEN; i++) s->l1s_code[static_cast<size_t>(i)] = c[static_cast<size_t>(i)];
            s->al1s = std::pow(10.0, -2.5 / 20);
            s->real = false;
        }
    }
    const double al = env.opt_d("--qzss-alert-at", -1);
    if (al >= 0) s->alert_at = env.tow0 + al;
    const double co = env.opt_d("--qzss-ca-off", -1);
    if (co >= 0) s->ca_off_at = env.tow0 + co;
    return s;
}

// toe: the hour after the scene's start (each ephemeris is sent the hour before its toe)
double qzss_toe(const GenEnv& env) { return std::floor(env.tow0 / 3600.0) * 3600.0 + 3600.0; }

std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
    const int prn = w.num;
    if (!(prn >= 193 && prn <= 206) || qzs_ca_code(prn).empty() || prn == 198 || prn == 202) {
        *why = "QZSS: J01-J10 (C/A 193-202, not the non-standard 198 / 202) or the L1C/B PRNs J203-J206";
        return nullptr;
    }
    const int sat = qzs_is_l1cb(prn) ? qzs_ca_partner(prn) : prn;
    const double toe = qzss_toe(env);
    const KeplerSet k = orbit_through(orbit_of(sat), env.rx, w.az, w.el, env.tow0, toe, rng);
    return make_sat(env, prn, k, toe, rng);
}

// --const QZSS: the 2026 service on nominal orbits (QZO: a 42164 km, e 0.075, i 41 deg,
// perigee in the south - omega 270 deg; at apogee over its central longitude at toe +
// 0 / 8 / 16 h; GEOs on the equator)
std::vector<std::unique_ptr<SatGen>> constellation(const GenEnv& env, std::mt19937& rng) {
    std::vector<std::unique_ptr<SatGen>> v;
    const double toe = qzss_toe(env);
    const double A = std::cbrt(MU / (OMEGA_E * OMEGA_E)), n = std::sqrt(MU / (A * A * A));
    struct Q {
        int prn;
        double lon, t_apo_h;   // QZO: the apogee's longitude and when (h after toe); GEO: t_apo_h < 0
        double inc, e;
    };
    static const Q list[] = {{194, 140.0, 0, 41, 0.075}, {195, 137.5, 8, 41, 0.075}, {203, 133.0, 16, 41, 0.075},
                             {199, 127.0, -1, 0.07, 0.0002}, {205, 90.5, -1, 0.07, 0.0002}};
    for (const Q& q : list) {
        KeplerSet k;
        k.sqrta = std::sqrt(A);
        k.e = q.e;
        k.i0 = q.inc * PI / 180;
        if (q.t_apo_h >= 0) {
            // apogee = argument of latitude 90 deg: the point lies 90 deg past the node
            const double ta = toe + q.t_apo_h * 3600;
            k.omega = -PI / 2;
            k.omegadot = ORBIT_QZO.omegadot;
            const double node = (q.lon - 90) * PI / 180;   // the node's ECEF longitude at ta
            k.omega0 = std::remainder(node - (k.omegadot - OMEGA_E) * (ta - toe) + OMEGA_E * toe, 2 * PI);
            k.m0 = std::remainder(PI - n * (ta - toe), 2 * PI);
        } else {
            k.omega = 0;
            k.omega0 = std::remainder(q.lon * PI / 180 + OMEGA_E * toe, 2 * PI);
            k.m0 = 0;
        }
        v.push_back(make_sat(env, q.prn, k, toe, rng));
    }
    return v;
}

// every QZS of the scene into every QZS's pages: almanacs (toa = the 4096 s step at the
// scene's start), SV ID 51's healths
void ready(const GenEnv& env, const std::vector<SatGen*>& sats) {
    auto sc = std::make_shared<Scene>();
    sc->toa = std::floor(env.tow0 / 4096.0) * 4096.0;
    sc->wna = env.week & 0xFF;
    for (int& h : sc->health) h = 0x3F;   // (a PRN no satellite of the scene sends: every signal unusable)
    for (SatGen* p : sats) {
        auto* s = dynamic_cast<QzssSat*>(p);
        if (!s) continue;
        const Eph& g = s->ge;
        const double dt = sc->toa - g.toe;
        QzsAlm a;
        a.svid = s->sat - 192;
        a.toa = sc->toa;
        a.e = g.e;
        a.i0 = g.i0 + g.idot * dt;
        a.omegadot = g.omegadot;
        a.sqrta = g.sqrta;
        a.omega0 = std::remainder(g.omega0 + g.omegadot * dt, 2 * PI);
        a.omega = g.omega;
        const double n = std::sqrt(MU / std::pow(g.sqrta, 6)) + g.dn;
        a.m0 = std::remainder(g.m0 + n * dt, 2 * PI);
        a.af0 = g.af0 + g.af1 * dt;
        a.af1 = g.af1;
        a.health = s->e.health;
        sc->alm.push_back(a);
        if (a.svid >= 1 && a.svid <= 10) sc->health[a.svid - 1] = s->e.health;
    }
    for (SatGen* p : sats)
        if (auto* s = dynamic_cast<QzssSat*>(p)) s->scene = sc;
}

const GenReg reg_gen_qzss(Sys::QZSS, "L1", place, constellation, ready);

// ---- L1C (GPS and QZSS satellites, --add L1C) ----
struct Cnav2Frame {
    std::array<uint8_t, 1800> sym{};
};
struct L1cComp : SigCompOf<L1cComp> {
    Sys sys = Sys::GPS;
    int prn = 0;
    std::shared_ptr<const std::vector<float>> td, tp;
    std::vector<int8_t> ov;
    double ad = 0, ap = 0;
    Eph orbit;                       // what its CNAV-2 says (the satellite's own, or moved: --l1c-orbit-err)
    FrameCache<Cnav2Frame> frames;

    void build(int64_t fi, Cnav2Frame& f) const {
        // frame fi of 18 s since the scene's GPS week began (fill()'s t is not wrapped)
        const int64_t t18 = fi * 18;
        const int wn = g_week + static_cast<int>(t18 / 604800);
        const int64_t sow = t18 % 604800;
        const int itow = static_cast<int>(sow / 7200);
        const int toi = static_cast<int>(((sow + 18) % 7200) / 18);   // the NEXT frame's 18 s epoch in its interval
        uint8_t b2[576], b3[250];
        cnav2_sf2_encode(cnav2_sf2_of(orbit, sys, wn, itow), b2);
        Cnav2Utc u;
        u.prn = prn;
        u.dtls = u.dtlsf = g_iu.dtls;
        u.tot = g_iu.tot;
        u.wnot = g_week;
        u.wnlsf = g_week;
        u.dn = g_iu.dn;
        for (int i = 0; i < 4; i++) {
            u.alpha[i] = g_iu.a[i];
            u.beta[i] = g_iu.b[i];
        }
        cnav2_sf3p1_encode(u, b3);
        cnav2_encode(toi, b2, b3, f.sym.data());
    }
    void fill(const SatGen&, double t0, double dt, size_t k0, size_t n, cd* out) override {
        const size_t len = static_cast<size_t>(L1C_CODE_CHIPS) * OS;
        for (size_t k = k0; k < k0 + n; k++) {
            const double t = t0 + k * dt;
            const double x = t * 100;   // 10 ms epochs since the week's start
            const double xf = std::floor(x);
            const int64_t ep = static_cast<int64_t>(xf);
            const int64_t fi = ep >= 0 ? ep / 1800 : -((-ep + 1799) / 1800);
            const int s = static_cast<int>(ep - fi * 1800);
            const auto& f = frames.get(fi, [&](int64_t i, Cnav2Frame& o) { build(i, o); });
            const double ds = f.sym[static_cast<size_t>(s)] ? -1.0 : 1.0;
            const double ph = (x - xf) * L1C_CODE_CHIPS;
            const double vd = tab_at(td->data(), len, ph), vp = tab_at(tp->data(), len, ph);
            // in quadrature with the C/A (IS-GPS-800J 3.2.1.6.1): on Q
            out[k - k0] = cd(0, ad * ds * vd + ap * ov[static_cast<size_t>(s)] * vp);
        }
    }
};

std::unique_ptr<SigComp> make_l1c(const GenEnv& env, const SatGen& sat) {
    const Sys sys = sat_sys(sat.key);
    const int prn = sat_num(sat.key);
    if (!l1c_prn_known(prn) || prn == 198 || prn == 202) return nullptr;
    const std::string only = env.opt_s("--l1c-prns", "");
    if (sys == Sys::GPS && !only.empty() && ("," + only + ",").find("," + std::to_string(prn) + ",") == std::string::npos) return nullptr;
    // the code tables per PRN, shared by the satellite's spoofed copy
    static std::map<int, std::pair<std::shared_ptr<const std::vector<float>>, std::shared_ptr<const std::vector<float>>>> cache;
    auto& tt = cache[prn];
    if (!tt.first) {
        std::vector<int8_t> p = l1c_pilot_code(prn);
        if (prn != 193)   // QZS-1: plain BOC(1,1) on every pilot chip (IS-QZSS-PNT-005)
            for (size_t i = 0; i < p.size(); i++)
                if (l1cp_boc61_chip(static_cast<int>(i))) p[i] = 0;
        tt.first = bl_table(l1c_data_code(prn), pulse(env));
        tt.second = bl_table(p, pulse(env));
    }
    auto c = std::make_unique<L1cComp>();
    c->sys = sys;
    c->prn = prn;
    c->td = tt.first;
    c->tp = tt.second;
    c->ov = l1c_overlay_code(prn);
    // in-band powers against the C/A's (power 1): data -5.26 dB, pilot -1.07 dB
    c->ad = std::sqrt(std::pow(10.0, -0.526)) / rms_of(*c->td);
    c->ap = std::sqrt(std::pow(10.0, -0.107)) / rms_of(*c->tp);
    c->real = false;
    c->gain = 1;
    // its CNAV-2 orbit: the satellite's (quantised by the message, encode + decode), or moved
    // along the track by --l1c-orbit-err metres
    Eph o = sat.ge;
    const double err = env.opt_d("--l1c-orbit-err", 0);
    if (err != 0) o.m0 += err / (o.sqrta * o.sqrta);
    // (CNAV-2's A - A_REF is 26 bits of 2^-9 m: +-65.5 km - the placed GPS orbits' A may lie
    // further off: their radius AT the point is 26559.7 km, eccentricities up to 0.008)
    if (std::fabs(o.sqrta * o.sqrta - cnav2_aref(sys)) >= 65536.0) {
        fprintf(stderr, "--add L1C: %s's orbit (A %.1f km) is outside CNAV-2's A_REF +- 65.5 km - no L1C\n", sat_name(sat.key).c_str(),
                o.sqrta * o.sqrta / 1e3);
        return nullptr;
    }
    uint8_t b[576];
    Cnav2Sf2 s;
    cnav2_sf2_encode(cnav2_sf2_of(o, sys, g_week, 0), b);
    cnav2_sf2_decode(b, &s);
    c->orbit = cnav2_eph(s, sys, sat.key);
    return c;
}

const GenAddReg add_gen_qzss_l1c_gps(Sys::GPS, "L1", "L1C", make_l1c);
const GenAddReg add_gen_qzss_l1c_qzss(Sys::QZSS, "L1", "L1C", make_l1c);

}  // namespace gen_qzss_impl
}  // namespace
