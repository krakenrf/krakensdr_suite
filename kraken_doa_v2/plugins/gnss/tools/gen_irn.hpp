#pragma once

// NavIC L5 SPS for gnss_gen.cpp (band L5; gen_core.hpp): the L5 codes (codes_irn.cpp),
// the real navigation message from the plugin's encoder (nav_irn.cpp: SF1 / SF2
// ephemeris + clock, SF3 / SF4 messages - MT11 ionosphere + EOP, MT26 / MT9 time
// offsets, MT7 almanacs of the scene's other NavIC satellites, MT18 text, MT0 null;
// fec.cpp: the K = 7 code, 73 x 8 interleaver, 0xEB90 sync, CRC-24Q), 50 sps on the
// 1023-chip code (20 ms symbols on code epochs), IRNSS time = GPS seconds (week - 1024).
// Orbits: the GEOs (ORBIT_IRN_GEO, at the longitude of the azimuth asked) and IGSOs
// (ORBIT_IRN_IGSO); without --sky the 2026 slots (GEO 32.5 / 83 / 129.5 E, IGSO nodes at
// 55 / 111.75 E) - whichever of them the station sees.
// The ionosphere: the core delays every satellite by GPS's Klobuchar scaled to the
// carrier; MT11 sends GPS's coefficients scaled to L5 (alpha x (f_L1 / f_L5)^2 - the
// 5 ns night term isn't scaled with them: up to ~4 ns x the obliquity off the core's).
// Options:
//   --irn-geo LIST    PRNs placed as geostationary (default 3,6,7,10; the others IGSO)
//   --irn-idle LIST   PRNs that send the idle pattern in SF1 / SF2 (no ephemeris: 2026's
//                     "messaging only" satellites)
//   --irn-text TEXT   an MT18 text message (up to 4 blocks of 25 characters)
//   --irn-irgp-ns X   the NavIC - GPS time offset MT26 broadcasts (ns; default 0: the
//                     scene's IRNSST is GPS time)

#include "../nav_irn.cpp"

namespace {
namespace gen_irn_impl {

using namespace gen;

// the scene's NavIC satellites' almanacs (MT7), filled by ready()
std::vector<IrnAlm>& alms() {
    static std::vector<IrnAlm> v;
    return v;
}

bool in_list(const std::string& list, int prn) {
    size_t a = 0;
    while (a < list.size()) {
        size_t b = list.find(',', a);
        if (b == std::string::npos) b = list.size();
        if (atoi(list.substr(a, b - a).c_str()) == prn) return true;
        a = b + 1;
    }
    return false;
}

struct IrnSat : SatGenOf<IrnSat> {
    int prn = 0;
    IrnEph eph;                              // what it broadcasts (quantised: encoded + decoded)
    bool idle = false;
    double irgp_s = 0;
    std::string text;
    std::vector<float> code;
    FrameCache<std::array<uint8_t, 600>> frames;   // subframe index -> its 600 symbols

    // subframe i = floor(t / 12) of IRNSS time (unwrapped): TOWC = the next one's start / 12
    // (1 .. 50400, 5.9.1.2), SF1 .. SF4 in turn (a 48 s master frame from the week's start)
    void build(int64_t i, std::array<uint8_t, 600>& out) {
        IrnSub s;
        s.towc = static_cast<int>(i % 50400) + 1;
        s.sfid = static_cast<int>(i % 4) + 1;
        const int week = g_week - 1024 + static_cast<int>(i / 50400);   // IRNSS week of the subframe
        s.eph = eph;
        s.eph.wn = week & 1023;
        if (s.sfid <= 2) {
            s.idle = idle;
            s.alert = idle ? 1 : 0;
        } else {
            // SF3 / SF4: MT11, MT26 (GPS), MT7 (an almanac), MT9, MT7, MT18 / MT0, ...
            static const int SEQ[8] = {11, 26, 7, 9, 7, 18, 7, 0};
            const int64_t j = (i / 4) * 2 + (s.sfid - 3);
            int id = SEQ[j % 8];
            if (id == 18 && text.empty()) id = 0;
            if (id == 7 && alms().empty()) id = 0;
            IrnMsg& m = s.msg;
            m.id = id;
            m.prn = prn;
            IrnUtc u;
            u.a0utc = 9.4e-9;
            u.a1utc = -2.7e-15;
            u.dtls = g_iu.dtls;
            u.toutc = std::floor(std::fmod(i * 12.0, WEEK_S) / 16) * 16;
            u.wnoutc = week & 1023;
            u.wnlsf = (g_iu.wnlsf + 1024) & 1023;
            u.dn = g_iu.dn;
            u.dtlsf = g_iu.dtlsf;
            u.a0 = irgp_s;
            u.tot = u.toutc;
            u.wnot = week & 1023;
            u.id = 0;
            if (id == 26 || id == 9) m.utc = u;
            if (id == 11) {
                IrnEop& o = m.eop;
                o.teop = u.toutc;
                o.pmx = 0.15;
                o.pmy = 0.32;
                o.dut1 = -0.04;
                const double sc = (L1_HZ / L5_SPS_HZ) * (L1_HZ / L5_SPS_HZ);
                for (int k = 0; k < 4; k++) {
                    o.alpha[k] = g_iu.a[k] * sc;
                    o.beta[k] = g_iu.b[k];
                }
            }
            if (id == 7) m.alm = alms()[static_cast<size_t>((j / 8) % static_cast<int64_t>(alms().size()))];
            if (id == 18) {
                const int nb = std::min<int>(4, static_cast<int>((text.size() + 24) / 25));
                const int b = static_cast<int>((j / 8) % nb);
                m.text.id = 1;
                m.text.blocks = nb;
                m.text.block = b;
                for (int k = 0; k < 25; k++) {
                    const size_t c = static_cast<size_t>(25 * b + k);
                    m.text.ch[k] = c < text.size() ? text[c] : ' ';
                }
            }
        }
        uint8_t bits[292];
        irn_sub_build(s, bits);
        irn_l5_encode(bits, out.data());
    }

    void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
        int64_t cur = -1;
        const std::array<uint8_t, 600>* f = nullptr;
        for (size_t k = k0; k < k0 + n; k++) {
            const double t = t0 + k * dt;   // IRNSST (= GPS seconds), unwrapped
            const int64_t si = unit_at(t, 0.02);   // 20 ms symbols on code epochs (3.6)
            const int64_t i = si >= 0 ? si / 600 : (si - 599) / 600;
            if (i != cur) {
                cur = i;
                f = &frames.get(i, [&](int64_t idx, std::array<uint8_t, 600>& o) { build(idx, o); });
            }
            const int sym = (*f)[static_cast<size_t>(si - i * 600)];
            const double cv = code[static_cast<size_t>(chip_at(t, 1.023e6, 1023))] * (sym ? -1.0 : 1.0);
            out[k - k0] = cd(cv, 0.0);
        }
    }
    // + the ephemeris as broadcast (ICD units: semicircles; tgd = the broadcast TGD)
    std::string truth() const override {
        const IrnEph& n = eph;
        char b[1200];
        snprintf(b, sizeof b,
                 ", \"iodec\": %d%s, \"eph\": {\"af0\": %.17g, \"af1\": %.17g, \"af2\": %.17g, \"urai\": %d, \"toc\": %.17g, "
                 "\"tgd\": %.17g, \"dn\": %.17g, \"iodec\": %d, \"l5flag\": %d, \"sflag\": %d, \"cuc\": %.17g, \"cus\": %.17g, "
                 "\"cic\": %.17g, \"cis\": %.17g, \"crc\": %.17g, \"crs\": %.17g, \"idot\": %.17g, \"m0\": %.17g, \"toe\": %.17g, "
                 "\"e\": %.17g, \"sqrta\": %.17g, \"omega0\": %.17g, \"omega\": %.17g, \"omegadot\": %.17g, \"i0\": %.17g}",
                 n.iodec, idle ? ", \"idle\": true" : "", n.af0, n.af1, n.af2, n.urai, n.toc, n.tgd, n.dn, n.iodec, n.l5flag, n.sflag,
                 n.cuc, n.cus, n.cic, n.cis, n.crc, n.crs, n.idot, n.m0, n.toe, n.e, n.sqrta, n.omega0, n.omega, n.omegadot, n.i0);
        return b;
    }

    static constexpr double L5_SPS_HZ = 1176.45e6;
};

// the ephemeris + clock as SF1 / SF2 carry them: encoded and decoded back (the
// satellite flies exactly what it sends)
IrnEph quantised(const IrnEph& e) {
    IrnSub s;
    s.towc = 1;
    s.eph = e;
    uint8_t b[292];
    IrnSub r;
    IrnEph q = e;
    s.sfid = 1;
    irn_sub_build(s, b);
    if (irn_sub_parse(b, &r)) {
        q.af0 = r.eph.af0;
        q.af1 = r.eph.af1;
        q.af2 = r.eph.af2;
        q.toc = r.eph.toc;
        q.tgd = r.eph.tgd;
        q.dn = r.eph.dn;
        q.cuc = r.eph.cuc;
        q.cus = r.eph.cus;
        q.cic = r.eph.cic;
        q.cis = r.eph.cis;
        q.crc = r.eph.crc;
        q.crs = r.eph.crs;
        q.idot = r.eph.idot;
    }
    s.sfid = 2;
    irn_sub_build(s, b);
    if (irn_sub_parse(b, &r)) {
        q.m0 = r.eph.m0;
        q.toe = r.eph.toe;
        q.e = r.eph.e;
        q.sqrta = r.eph.sqrta;
        q.omega0 = r.eph.omega0;
        q.omega = r.eph.omega;
        q.omegadot = r.eph.omegadot;
        q.i0 = r.eph.i0;
    }
    return q;
}

std::unique_ptr<IrnSat> make_sat(const GenEnv& env, int prn, const KeplerSet& k, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(0, 1);
    auto s = std::make_unique<IrnSat>();
    s->prn = prn;
    s->key = sat_key(Sys::IRN, prn);
    s->sig = Sig::IRN_L5;
    s->fc = sig_def(Sig::IRN_L5).carrier_hz;
    s->t_off = sys_offset_s(Sys::IRN, env.leap());
    IrnEph e;
    const double P = PI;   // semicircles
    e.wn = (env.week - 1024) & 1023;
    e.toe = e.toc = env.toe;
    e.sqrta = k.sqrta;
    e.e = k.e;
    e.i0 = k.i0 / P;
    e.omega0 = k.omega0 / P;
    e.omega = k.omega / P;
    e.m0 = k.m0 / P;
    e.dn = k.dn / P;
    e.idot = k.idot / P;
    e.omegadot = k.omegadot / P;
    // clock and harmonics of the real ones' size (2026-10-20 broadcasts: af0 ~5e-4 s, TGD -3 ns ...)
    e.af0 = 8e-4 * (U(rng) - 0.5);
    e.af1 = 4e-11 * (U(rng) - 0.5);
    e.tgd = -6e-9 * U(rng);
    e.cuc = 4e-6 * (U(rng) - 0.5);
    e.cus = 1.6e-5 * (U(rng) - 0.5);
    e.cic = 3e-7 * (U(rng) - 0.5);
    e.cis = 3e-7 * (U(rng) - 0.5);
    e.crc = 500 * (U(rng) - 0.5);
    e.crs = 200 * (U(rng) - 0.5);
    e.urai = 0;
    e.iodec = static_cast<int>(env.toe / 7200) % 12;   // 0-11: the nominal 2 h sets (Table 22)
    s->eph = quantised(e);
    s->ge = irn_to_eph(s->eph, s->key);
    s->idle = in_list(env.opt_s("--irn-idle", ""), prn);
    s->irgp_s = env.opt_d("--irn-irgp-ns", 0) * 1e-9;
    s->text = env.opt_s("--irn-text", "");
    const auto chips = irn_l5_code(prn);
    s->code.assign(chips.begin(), chips.end());
    return s;
}

bool is_geo(const GenEnv& env, int prn) { return in_list(env.opt_s("--irn-geo", "3,6,7,10"), prn); }

std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
    if (w.num < 1 || w.num > IRN_L5_PRN_MAX) {
        *why = "NavIC PRN 1-14";
        return nullptr;
    }
    const KeplerSet k = orbit_through(is_geo(env, w.num) ? ORBIT_IRN_GEO : ORBIT_IRN_IGSO, env.rx, w.az, w.el, env.tow0, env.toe, rng);
    return make_sat(env, w.num, k, rng);
}

// the 2026 constellation's slots (research SPEC 3, 6.1): GEOs at their longitude, IGSOs
// (29 deg) with their figure-eight centred on the node's longitude, spread in phase -
// whichever the station sees is kept by the core
std::vector<std::unique_ptr<SatGen>> constellation(const GenEnv& env, std::mt19937& rng) {
    struct Slot {
        int prn;
        bool geo;
        double lon, phase;   // deg: the GEO's / the node's longitude; IGSO: the argument of latitude at TOW 0
    };
    static const Slot SL[] = {{3, true, 83.0, 0},     {6, true, 32.5, 0},    {10, true, 129.5, 0}, {1, false, 55.0, 90},
                              {2, false, 55.0, 0},    {9, false, 55.0, 180}, {5, false, 111.75, 45}};
    std::vector<std::unique_ptr<SatGen>> v;
    std::uniform_real_distribution<double> U(0, 1);
    for (const Slot& s : SL) {
        const OrbitSpec& o = s.geo ? ORBIT_IRN_GEO : ORBIT_IRN_IGSO;
        KeplerSet k;
        k.e = o.e0 + o.e_span * U(rng);
        k.i0 = (s.geo ? o.inc_deg : 29.0) * M_PI / 180;
        k.omegadot = o.omegadot;
        k.omega = (360 * U(rng) - 180) * PI / 180;
        const double A = std::cbrt(o.mu / (o.omega_e * o.omega_e));
        k.sqrta = std::sqrt(A);
        // the argument of latitude at tow0; the node's ECEF longitude then = lon - u (a
        // geosynchronous orbit: n = Omega_e - the track's centre stays at lon)
        const double u = (s.phase + 360.0 * std::fmod(env.tow0, 86164.0905) / 86164.0905) * M_PI / 180;
        const double tk = wrap_week(env.tow0 - env.toe);
        const double W = s.lon * M_PI / 180 - (s.geo ? 0.0 : u);
        k.omega0 = std::remainder(W - (k.omegadot - o.omega_e) * tk + o.omega_e * env.toe, 2 * PI);
        const double uu = s.geo ? 0.0 : u;
        const double nu = uu - k.omega;
        const double E = 2 * std::atan(std::sqrt((1 - k.e) / (1 + k.e)) * std::tan(nu / 2));
        const double M = E - k.e * std::sin(E);
        k.m0 = std::remainder(M - std::sqrt(o.mu / (A * A * A)) * tk, 2 * PI);
        v.push_back(make_sat(env, s.prn, k, rng));
    }
    return v;
}

// the almanac (MT7) every satellite sends of the scene's NavIC satellites
void ready(const GenEnv& env, const std::vector<SatGen*>& sats) {
    alms().clear();
    for (const SatGen* g : sats) {
        if (sat_sys(g->key) != Sys::IRN) continue;
        const Eph& e = g->ge;
        IrnAlm a;
        const double P = PI;
        a.wna = (env.week - 1024) & 1023;
        a.toa = e.toe;
        a.e = e.e;
        a.i0 = e.i0 / P;
        a.omegadot = e.omegadot / P;
        a.sqrta = e.sqrta;
        a.omega0 = e.omega0 / P;
        a.omega = e.omega / P;
        a.m0 = e.m0 / P;
        a.af0 = e.af0;
        a.af1 = e.af1;
        a.prn = sat_num(g->key);
        alms().push_back(a);
    }
}

const GenReg reg_gen_irn(Sys::IRN, "L5", place, constellation, ready);

}  // namespace gen_irn_impl
}  // namespace
