#pragma once

// GLONASS L1OF for gnss_gen.cpp (band G1, --rf for another window: 1598.90625 /
// 1601.15625 / 1603.40625 / 1605.09375 MHz hold k -7..-4 / -3..0 / +1..+4 / +4..+7).
// Each satellite on its FDMA carrier 1602 MHz + k 562.5 kHz with the 511-chip code
// x the 10 ms symbols of its strings (ICD 5.1 3.3.2.2: relative code + meander,
// the time mark, a string every 2 s on even seconds of the Moscow day), the real
// strings from nav_glo.cpp's encoder (Hamming): strings 1-4 = its PZ-90 state at
// tb (the 30-minute interval holding the frame's start; another interval's =
// the truth carried there by the RK4 and quantised again), clock tau / gamma, its
// slot, NT; 5 = N4 / NA / tau_c / tau_GPS; 6-15 = the almanac of all 24 slots
// (ready(): the scene's satellites from their orbits, their antipodal partners -
// same k - opposite them, the other slots a 24/3/1 Walker constellation). The
// orbit: Kepler through the asked direction at the scene's start (ORBIT_GLO),
// that state carried to tb0 by eph.cpp's RK4 and quantised - ge = what the strings
// say, so the receiver's orbit is the truth. Time: GLONASS = GPS - leap + 3 h, its
// date from gen_core's glo_date.
//   --sky R07:az:el[:cn0] (a slot: its channel from the 2026 table, nav_glo.hpp
//   glo_slot_k) or Rk+3:az:el (a channel: the table's first slot on it)
//   --glo-k SLOT:K,...   the slot sends on channel K (its almanac still gives the
//                        table's - the receiver's FDMA check), e.g. 7:+2
//   --glo-bad-tb         strings 1-4 carry a tb 2 h from the frame (a stale / replayed
//                        ephemeris: the decoder's tb check)

#include "../nav_glo.cpp"

namespace {
namespace gen_glo_impl {

using namespace gen;

// a slot's orbit when the scene doesn't place it: 24 / 3 / 1 Walker, i 64.8 deg,
// a 25508 km (the 11 h 15 min 44 s orbit), planes 120 deg apart, 45 deg along each
KeplerSet walker(int slot, double toe) {
    const int p = (slot - 1) / 8, j = (slot - 1) % 8;
    KeplerSet k;
    k.sqrta = std::sqrt(25508000.0);
    k.e = 0.0005;
    k.i0 = 64.8 * PI / 180;
    k.omegadot = -6.7e-9;
    k.omega0 = std::remainder(p * 2 * PI / 3 + 0.7 + OMEGA_E * toe, 2 * PI);
    k.omega = 0;
    k.m0 = std::remainder(j * PI / 4 + p * PI / 12, 2 * PI);
    return k;
}

// the first ascending node of the Moscow day holding GPS time `tg` (s of week) of an
// orbit (Kepler elements at toe) -> its almanac (ICD 4.5 / A.3.2: lambda = the node's
// Greenwich longitude, t_lambda its Moscow time, the draconic period = node to node,
// e / omega / i osculating at the node), the J2 field of eph.cpp's RK4 (no luni-solar
// terms over a day)
GloAlmSat almanac_of(const KeplerSet& kp, double toe, double tg, int leap, int slot, int k, double tau) {
    Eph ke = kepler_eph(Sys::GLO, 0, kp, toe);
    Vec3 p0, v0;
    double dt;
    sat_pos(ke, tg, &p0, &dt, &v0);
    Eph g;
    g.kind = Eph::Kind::GLO;
    g.sys = Sys::GLO;
    g.x = p0.x;
    g.y = p0.y;
    g.z = p0.z;
    g.vx = v0.x;
    g.vy = v0.y;
    g.vz = v0.z;
    g.tb = 0;
    const double tod = std::fmod(std::fmod(tg - leap + 10800.0, 86400.0) + 86400.0, 86400.0);
    auto st_at = [&](double s, double out[6]) { glo_propagate(g, s, out); };   // s = seconds from tg
    // node crossings from the day's start: z from - to +, 60 s steps, then bisection
    std::vector<double> nodes;
    double prev[6];
    st_at(-tod, prev);
    for (double s = -tod + 60; s <= -tod + 86400 + 44000 && nodes.size() < 2; s += 60) {
        double cur[6];
        st_at(s, cur);
        if (prev[2] < 0 && cur[2] >= 0) {
            double a = s - 60, b = s;
            for (int it = 0; it < 40; it++) {
                double m[6];
                st_at((a + b) / 2, m);
                (m[2] < 0 ? a : b) = (a + b) / 2;
            }
            nodes.push_back((a + b) / 2);
        }
        std::copy(cur, cur + 6, prev);
    }
    GloAlmSat al;
    al.slot = slot;
    al.cn = 1;
    al.m = 1;
    al.h = glo_k_to_h(k);
    al.tau = tau;
    if (nodes.size() < 2) return al;
    double s0[6];
    st_at(nodes[0], s0);
    const Vec3 r{s0[0], s0[1], s0[2]};
    // inertial axes = ECEF at that instant: v + w x r
    constexpr double W = 7.292115e-5, GM = 398600.4418e9;
    const Vec3 v{s0[3] - W * s0[1], s0[4] + W * s0[0], s0[5]};
    const Vec3 h{r.y * v.z - r.z * v.y, r.z * v.x - r.x * v.z, r.x * v.y - r.y * v.x};
    const double hn = norm(h), rn = norm(r);
    const Vec3 vxh{v.y * h.z - v.z * h.y, v.z * h.x - v.x * h.z, v.x * h.y - v.y * h.x};
    const Vec3 ev = (1 / GM) * vxh - (1 / rn) * r;
    const Vec3 nhat = (1 / rn) * r, hhat = (1 / hn) * h;
    const Vec3 q{hhat.y * nhat.z - hhat.z * nhat.y, hhat.z * nhat.x - hhat.x * nhat.z, hhat.x * nhat.y - hhat.y * nhat.x};
    al.ecc = norm(ev);
    al.omega = std::atan2(dot(ev, q), dot(ev, nhat)) / PI;
    al.di = std::acos(hhat.z) / PI - 63.0 / 180.0;
    al.lambda = std::atan2(r.y, r.x) / PI;
    al.t_lambda = tod + nodes[0];
    al.dt = nodes[1] - nodes[0] - 43200.0;
    al.dtdot = 0;
    return al;
}

struct GloSat : SatGenOf<GloSat> {
    int slot = 0, k = 0, alm_k = 0;
    int week = 0, leap = 18;
    KeplerSet kep;                     // the orbit placed (at the scene's start) - the almanac's source
    double kep_toe = 0;
    GloImm imm0;                       // the strings 1-4 at tb0 (ge = this, decoded)
    double tb0_abs = 0;                // tb0 as GLONASS seconds of this generator's count (GPS s of week + t_off)
    bool bad_tb = false;
    GloStr5 s5;
    GloStr14 s14;
    std::shared_ptr<const std::vector<GloAlmSat>> alm;   // slots 1..24 (ready())
    std::vector<int8_t> code;
    FrameCache<std::array<uint8_t, 200>> strs;            // by string index (2 s)
    std::map<int64_t, GloImm> imm_cache;                  // by tb (absolute s): the state carried there
    int64_t sk = INT64_MIN;
    const std::array<uint8_t, 200>* sp = nullptr;

    // the immediate data of the tb interval holding absolute GLONASS time t (P1 = 30 min:
    // tb = hh:15 / hh:45 for [hh:00, hh:30) / [hh:30, hh+1)) - ge carried there + quantised
    const GloImm& imm_at(double t) {
        const double day = std::floor(t / 86400.0), tod = t - day * 86400.0;
        const int tb = static_cast<int>(tod / 1800.0) * 2 + 1;
        const double tb_abs = day * 86400.0 + tb * 900.0;
        const int64_t key_tb = static_cast<int64_t>(std::llround(tb_abs));
        auto it = imm_cache.find(key_tb);
        if (it != imm_cache.end()) return it->second;
        if (imm_cache.size() > 16) imm_cache.clear();
        GloImm g = imm0;
        const double d = tb_abs - tb0_abs;
        if (std::fabs(d) > 0.5) {
            double st[6];
            glo_propagate(ge, d, st);
            g.x = st[0];
            g.y = st[1];
            g.z = st[2];
            g.vx = st[3];
            g.vy = st[4];
            g.vz = st[5];
            g.tau = imm0.tau - imm0.gamma * d;   // (dt_sv = -tau + gamma (t - tb) stays the same clock)
        }
        g.tb = tb;
        g.p2 = tb & 1;
        GloImm q = g;
        for (int m = 1; m <= 4; m++) {
            uint8_t s[85];
            glo_encode_imm(m, g, s);
            glo_decode_imm(m, s, &q);
        }
        if (bad_tb) q.tb = (tb + 8) % 96;   // (2 h off the frame: --glo-bad-tb)
        return imm_cache[key_tb] = q;
    }

    const std::array<uint8_t, 200>& string_syms(int64_t si) {
        return strs.get(si, [&](int64_t i, std::array<uint8_t, 200>& out) {
            const double ts = 2.0 * static_cast<double>(i);    // absolute GLONASS seconds
            const double tods = ts - std::floor(ts / 86400.0) * 86400.0;
            const double tk_abs = ts - (tods - 30.0 * std::floor(tods / 30.0));
            GloImm g = imm_at(tk_abs);
            g.tk = static_cast<int>(std::llround(tk_abs - std::floor(tk_abs / 86400.0) * 86400.0));
            int n4, nt;
            double td;
            glo_date(week, tk_abs - t_off, leap, &n4, &nt, &td);
            g.nt = nt;
            GloStr5 t5 = s5;
            t5.na = nt;
            t5.n4 = n4;
            uint8_t str[85];
            static const std::vector<GloAlmSat> none(24);
            glo_build_string(glo_frame_of(tods), glo_string_of(tods), g, t5, (alm ? *alm : none).data(), s14, str);
            glo_string_stream(str, out.data());
        });
    }

    void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
        for (size_t kk = k0; kk < k0 + n; kk++) {
            const double t = t0 + kk * dt;   // GLONASS time of the satellite's clock (GPS s of week + t_off)
            const int chip = chip_at(t, GLO_CHIP_HZ, GLO_CODE_CHIPS);
            const int64_t si = unit_at(t, 2.0);
            if (si != sk) {
                sp = &string_syms(si);
                sk = si;
            }
            const int j = std::min(GLO_STRING_SYMBOLS - 1, static_cast<int>((t - 2.0 * static_cast<double>(si)) * 100));
            out[kk - k0] = cd(code[static_cast<size_t>(chip)] * ((*sp)[static_cast<size_t>(j)] ? -1.0 : 1.0), 0.0);
        }
    }
    // + every tb interval's immediate data sent (the decoder's ephemeris must be one of them)
    std::string truth() const override {
        char b[700];
        snprintf(b, sizeof b, ", \"slot\": %d, \"k\": %d, \"almanac_k\": %d, \"sent\": [", slot, k, alm_k);
        std::string s = b;
        bool first = true;
        for (const auto& [tb_abs, g] : imm_cache) {
            snprintf(b, sizeof b,
                     "%s{\"tb\": %d, \"x\": %.17g, \"y\": %.17g, \"z\": %.17g, \"vx\": %.17g, \"vy\": %.17g, \"vz\": %.17g, \"ax\": %.17g, "
                     "\"ay\": %.17g, \"az\": %.17g, \"tau\": %.17g, \"gamma\": %.17g, \"dtau\": %.17g, \"n\": %d, \"m\": %d, \"bn\": %d, "
                     "\"ln\": %d, \"ft\": %d, \"p1\": %d, \"p2\": %d, \"p3\": %d, \"p4\": %d, \"en\": %d}",
                     first ? "" : ", ", g.tb, g.x, g.y, g.z, g.vx, g.vy, g.vz, g.ax, g.ay, g.az, g.tau, g.gamma, g.dtau, g.n, g.m, g.bn, g.ln,
                     g.ft, g.p1, g.p2, g.p3, g.p4, g.en);
            s += b;
            first = false;
            (void)tb_abs;
        }
        return s + "]";
    }
};

// a slot -> its channel: --glo-k overrides, else the table
std::map<int, int> k_override(const GenEnv& env) {
    std::map<int, int> m;
    const std::string s = env.opt_s("--glo-k", "");
    size_t a = 0;
    while (a < s.size()) {
        size_t b = s.find(',', a);
        if (b == std::string::npos) b = s.size();
        const std::string it = s.substr(a, b - a);
        const size_t c = it.find(':');
        if (c != std::string::npos) m[atoi(it.substr(0, c).c_str())] = atoi(it.substr(c + 1).c_str());
        a = b + 1;
    }
    return m;
}

std::unique_ptr<SatGen> make_sat(const GenEnv& env, int slot, int k, const KeplerSet& kp, double toe, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(-1, 1);
    auto s = std::make_unique<GloSat>();
    s->slot = slot;
    s->k = k;
    s->alm_k = glo_slot_k(slot);
    s->key = sat_key(Sys::GLO, slot);
    s->sig = Sig::GLO_G1;
    s->fc = carrier_of(sig_def(Sig::GLO_G1), k);
    s->t_off = sys_offset_s(Sys::GLO, env.leap());
    s->week = env.week;
    s->leap = env.leap();
    s->kep = kp;
    s->kep_toe = toe;
    s->bad_tb = env.opt_f("--glo-bad-tb");
    s->code = glo_l1of_code();
    // the clock and the luni-solar terms (drawn here only - the noise follows rng)
    GloImm g;
    g.tau = 2.5e-4 * U(rng);
    g.gamma = 1.5e-12 * U(rng);
    g.dtau = 3e-9 * U(rng);
    g.ax = 2.8e-6 * U(rng);
    g.ay = 2.8e-6 * U(rng);
    g.az = 2.8e-6 * U(rng);
    s->s5.tau_c = 4e-8 * U(rng);
    s->s5.tau_gps = 2e-8 * U(rng);
    s->s14.b1 = 0.05 * U(rng);
    s->s14.b2 = 3e-4 * U(rng);
    g.p1 = 1;
    g.p3 = 1;
    g.ft = 2;
    g.m = 1;
    g.n = slot;
    // the orbit through the asked place at the scene's start (Kepler), its state there
    // carried to tb0 (the interval holding the start) by the RK4 the receiver uses
    const Eph ke = kepler_eph(Sys::GLO, s->key, kp, toe);
    Vec3 p, v;
    double dtc;
    sat_pos(ke, env.tow0, &p, &dtc, &v);
    const double t0 = env.tow0 + s->t_off;   // absolute GLONASS seconds
    const double day = std::floor(t0 / 86400.0), tod0 = t0 - day * 86400.0;
    const int tb0 = static_cast<int>(tod0 / 1800.0) * 2 + 1;
    s->tb0_abs = day * 86400.0 + tb0 * 900.0;
    Eph e0;
    e0.kind = Eph::Kind::GLO;
    e0.sys = Sys::GLO;
    e0.x = p.x;
    e0.y = p.y;
    e0.z = p.z;
    e0.vx = v.x;
    e0.vy = v.y;
    e0.vz = v.z;
    e0.ax = g.ax;
    e0.ay = g.ay;
    e0.az = g.az;
    double st[6];
    glo_propagate(e0, s->tb0_abs - t0, st);
    g.x = st[0];
    g.y = st[1];
    g.z = st[2];
    g.vx = st[3];
    g.vy = st[4];
    g.vz = st[5];
    g.tb = tb0;
    g.p2 = tb0 & 1;
    // what the strings carry = what it flies
    GloImm q = g;
    for (int m = 1; m <= 4; m++) {
        uint8_t str[85];
        glo_encode_imm(m, g, str);
        glo_decode_imm(m, str, &q);
    }
    s->imm0 = q;
    int n4, nt;
    double td;
    glo_date(env.week, env.tow0, env.leap(), &n4, &nt, &td);
    s->ge = glo_imm_to_eph(q, s->key, k, n4);
    return s;
}

// the first slot of the table on channel k (Rk+n given without a slot)
int slot_of_k(int k) {
    for (int s = 1; s <= 29; s++)
        if (glo_slot_k(s) == k) return s;
    return 0;
}

std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
    int slot = w.num;
    if (slot == 0) {
        if (w.k < -7 || w.k > 7) {
            *why = "GLONASS channel k -7..+7";
            return nullptr;
        }
        slot = slot_of_k(w.k);
    }
    if (slot < 1 || slot > 29) {
        *why = "GLONASS slot 1-29";
        return nullptr;
    }
    const auto ov = k_override(env);
    int k = w.num == 0 ? w.k : glo_slot_k(slot);
    if (ov.count(slot)) k = ov.at(slot);
    if (k < -7 || k > 7) {
        *why = "no channel for that slot (give --glo-k SLOT:K)";
        return nullptr;
    }
    const KeplerSet kp = orbit_through(ORBIT_GLO, env.rx, w.az, w.el, env.tow0, env.tow0, rng);
    return make_sat(env, slot, k, kp, env.tow0, rng);
}

// without --sky: the Walker constellation's 24 slots (the core keeps those in the band, up)
std::vector<std::unique_ptr<SatGen>> constellation(const GenEnv& env, std::mt19937& rng) {
    std::vector<std::unique_ptr<SatGen>> v;
    const auto ov = k_override(env);
    for (int slot = 1; slot <= 24; slot++) {
        const int k = ov.count(slot) ? ov.at(slot) : glo_slot_k(slot);
        v.push_back(make_sat(env, slot, k, walker(slot, env.tow0), env.tow0, rng));
    }
    return v;
}

// the almanac every satellite sends: the scene's own orbits, their antipodal partners
// (the other slot on the same channel, half an orbit on), the rest Walker's
void ready(const GenEnv& env, const std::vector<SatGen*>& sats) {
    std::map<int, const GloSat*> mine;
    for (SatGen* s : sats)
        if (auto* g = dynamic_cast<GloSat*>(s)) mine[g->slot] = g;
    if (mine.empty()) return;
    auto alm = std::make_shared<std::vector<GloAlmSat>>(24);
    for (int slot = 1; slot <= 24; slot++) {
        KeplerSet kp = walker(slot, env.tow0);
        double tau = 0;
        if (auto it = mine.find(slot); it != mine.end()) {
            kp = it->second->kep;
            tau = it->second->imm0.tau;
        } else {
            for (const auto& [s2, g] : mine)
                if (s2 != slot && glo_slot_k(s2) == glo_slot_k(slot)) {
                    kp = g->kep;
                    kp.m0 = std::remainder(kp.m0 + PI, 2 * PI);
                }
        }
        (*alm)[static_cast<size_t>(slot - 1)] = almanac_of(kp, env.tow0, env.tow0, env.leap(), slot, glo_slot_k(slot), tau);
    }
    for (SatGen* s : sats)
        if (auto* g = dynamic_cast<GloSat*>(s)) g->alm = alm;
}

const GenReg reg_gen_glo(Sys::GLO, "G1", place, constellation, ready);

}  // namespace gen_glo_impl
}  // namespace
