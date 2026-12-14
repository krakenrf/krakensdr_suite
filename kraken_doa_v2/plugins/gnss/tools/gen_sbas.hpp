#pragma once

// SBAS L1 for gnss_gen.cpp (gen_core.hpp): GEO satellites (S120-S158) with the SBAS
// message stream from the plugin's own codec (nav_sbas.cpp: sbas.hpp) - the K = 7 code
// running on across messages, 500 symbols / s on the code epochs, the preamble cycle
// 0x53 / 0x9A / 0xC6 with 0x53 on the 6 s GPS epochs, CRC-24Q. Every 24 s: MT1 PRN mask
// (the scene's GPS + SBAS satellites), MT2-5 fast corrections (MT0/2 with --sbas-mt0),
// MT6, MT7, MT9 GEO navigation (its own orbit's state), MT12, MT17 GEO almanacs (the
// scene's GEOs), MT18 / MT26 the ionosphere grid (the scene's Klobuchar ionosphere at the
// IGPs within 20 deg of latitude / 30 of longitude), MT24 / MT25 long-term corrections,
// MT63. A direction no geostationary orbit has from the station: an inclined
// geosynchronous orbit through it (stderr says so). Without --sky (--const SBAS): the
// allocated GEOs (sbas::prn_info) above 5 deg, at most 3.
// Options:
//   --sbas-err M    the GPS satellites fly orbits (along / cross track) and clocks off their
//                   broadcast ones by ~M m - the long-term (orbit + part of the clock) and
//                   fast corrections (the rest of the clock) remove it (default 0: GPS as
//                   without SBAS; only with an SBAS satellite in the scene)
//   --sbas-mt0      test mode: MT0 carrying MT2's content in place of MT2 (SouthPAN's "MT0/2")
//   --sbas-ura N    MT9's URA (default 15: no ranging, as SouthPAN; MT17 health bit 0 too)
//   --sbas-givei N  the grid's GIVEI (default 5)
//   --sbas-spid N   the service provider ID in MT17 (default 8 = SouthPAN)
//   --sbas-mt9-static  MT9 as SouthPAN fills it: the GEO's slot on the equator, no rates
//   --sbas-badcrc N every Nth message with a broken CRC (the decoder's CRC finding)
//   --sbas-dump     every message built to stderr: "SBASMSG prn tow hex" (the decoder's
//                   --opt sbas_dump=1 logs what it decoded the same way)

#include "../nav_sbas.cpp"

namespace {
namespace gen_sbas_impl {

using namespace gen;
using namespace gnss::sbas;

// what every GEO of the scene broadcasts (one provider's data)
struct Scene {
    std::vector<int> mask;                 // positions (GPS PRNs, then SBAS PRNs)
    struct Err {                           // a GPS satellite flying off its broadcast ephemeris
        Eph bc, flown;                     // what it broadcasts / flies
        double fast_m = 0;                 // the clock's part the fast corrections carry (m)
    };
    std::map<int, Err> err;                // GPS PRN -> its error (every GPS satellite of the mask)
    std::vector<const SatGen*> geos;       // the scene's SBAS satellites (MT17)
    std::vector<std::pair<int, int>> igp;  // (band, bit) of the grid's IGPs, in band / bit order
    std::vector<int> bands;                // the bands used
    int ura = 15, givei = 5, spid = 8;
    bool mt0 = false, dump = false, mt9_static = false;
    int badcrc = 0;
    int nblk() const { return std::max(1, static_cast<int>((mask.size() + 12) / 13)); }
    int slot_of(int pos) const {
        for (size_t i = 0; i < mask.size(); i++)
            if (mask[i] == pos) return static_cast<int>(i);
        return -1;
    }
};

// the 24 s schedule (fast corrections every 6 s, the rest within 24 s)
constexpr int SCHED[24] = {1, 2, 9, 26, 25, 18, 2, 26, 17, 25, 12, 26, 1, 2, 9, 26, 24, 18, 2, 26, 6, 25, 7, 63};

struct SbasSat : SatGenOf<SbasSat> {
    int prn = 0;
    std::array<float, CODE_LEN> code{};
    std::shared_ptr<Scene> sc;
    bool igso = false;
    FrameCache<std::array<uint8_t, MSG_BITS>> msgs;
    FrameCache<std::array<uint8_t, 2 * MSG_BITS>> syms;

    // GPS second of week of the second i (the satellite's time, not wrapped)
    static double tow_of(int64_t i) {
        const double t = std::fmod(static_cast<double>(i), WEEK_S);
        return t < 0 ? t + WEEK_S : t;
    }
    // a satellite's ECEF state at GPS time t (s of week): position, velocity (central differences)
    static void state(const Eph& e, double t, Vec3* p, Vec3* v, Vec3* a) {
        double dt;
        Vec3 pm, pp;
        sat_pos(e, t, p, &dt);
        sat_pos(e, t - 1, &pm, &dt);
        sat_pos(e, t + 1, &pp, &dt);
        *v = 0.5 * (pp - pm);
        *a = (pp - *p) + (-1.0) * (*p - pm);
    }

    // the message of GPS second i: its type by the schedule, its content from the scene
    void build(int64_t i, std::array<uint8_t, MSG_BITS>& out) {
        uint8_t* b = out.data();
        const double tow = tow_of(i);
        const double tod = std::fmod(tow, 86400.0);
        const int64_t cyc = i / 24, at = i % 24;
        int occ = 0;   // this type's occurrence in the cycle
        for (int64_t j = 0; j < at; j++) occ += SCHED[j] == SCHED[at];
        const Scene& s = *sc;
        switch (SCHED[at]) {
        case 1: {
            MaskMsg m;
            m.pos = s.mask;
            m.iodp = 2;
            encode(m, b);
            break;
        }
        case 2: {
            const int blk = occ % s.nblk();
            FastMsg f;
            f.type = blk == 0 && s.mt0 ? 0 : 2 + blk;
            f.iodp = 2;
            f.iodf = 0;
            for (int k = 0; k < 13; k++) {
                const size_t j = static_cast<size_t>(blk * 13 + k);
                if (j >= s.mask.size()) {
                    f.udrei[k] = 15;
                    continue;
                }
                const int pos = s.mask[j];
                auto it = s.err.find(pos);
                f.prc[k] = it != s.err.end() ? it->second.fast_m : 0;
                f.udrei[k] = pos <= 37 ? 5 : 14;   // the GEOs: not monitored
            }
            encode(f, b);
            break;
        }
        case 6: {
            IntegMsg q;
            for (size_t j = 0; j < s.mask.size() && j < static_cast<size_t>(MAX_SLOTS); j++) q.udrei[j] = s.mask[j] <= 37 ? 5 : 14;
            for (size_t j = s.mask.size(); j < static_cast<size_t>(MAX_SLOTS); j++) q.udrei[j] = 15;
            encode(q, b);
            break;
        }
        case 7: {
            DegrMsg q;
            q.iodp = 2;
            q.t_lat = 0;
            encode(q, b);
            break;
        }
        case 9: {
            if (igso && !s.mt9_static) {   // (MT9 holds no orbit that far off the equator - |Z| <= 6711 km: a null message)
                encode_null(b, 63);
                break;
            }
            GeoNav g;
            g.t0 = std::floor(tod / 16) * 16;
            g.ura = s.ura;
            Vec3 p, v, a;
            state(ge, tow - (tod - g.t0), &p, &v, &a);
            if (s.mt9_static) {   // SouthPAN's: its slot on the equator, no rates (the research's 5.5)
                const double r = std::hypot(p.x, p.y);
                p = {p.x * 42164e3 / r, p.y * 42164e3 / r, 0};
                v = a = Vec3{};
            }
            g.x = p.x;
            g.y = p.y;
            g.z = p.z;
            g.vx = v.x;
            g.vy = v.y;
            g.vz = v.z;
            g.ax = a.x;
            g.ay = a.y;
            g.az = a.z;
            g.af0 = ge.af0;
            g.af1 = ge.af1;
            encode(g, b);
            break;
        }
        case 12: {
            UtcMsg u;
            u.A0 = g_iu.A0;
            u.A1 = g_iu.A1;
            u.tot = g_iu.tot;
            u.wnt = g_iu.wnt;
            u.dtls = g_iu.dtls;
            u.wnlsf = g_iu.wnlsf;
            u.dn = g_iu.dn;
            u.dtlsf = g_iu.dtlsf;
            u.utc_id = 0;
            u.tow = static_cast<int>(tow);
            u.wn = (g_week + static_cast<int>(std::floor(static_cast<double>(i) / WEEK_S))) & 0x3FF;
            encode(u, b);
            break;
        }
        case 17: {
            AlmMsg a;
            a.t0 = std::floor(tod / 64) * 64;
            const size_t ng = s.geos.size(), first = ng > 3 ? static_cast<size_t>(cyc % static_cast<int64_t>((ng + 2) / 3)) * 3 : 0;
            for (size_t k = 0; k < 3 && first + k < ng; k++) {
                const SatGen* gs = s.geos[first + k];
                Vec3 p, v, acc;
                state(gs->ge, tow - (tod - a.t0), &p, &v, &acc);
                a.e[k] = {0, sat_num(gs->key), (s.spid << 4) | (s.ura == 15 ? 1 : 0), p.x, p.y, p.z, v.x, v.y, v.z};
            }
            encode(a, b);
            break;
        }
        case 18: {
            IgpMaskMsg m;
            if (s.bands.empty()) {
                encode_null(b, 63);
                break;
            }
            m.nbands = static_cast<int>(s.bands.size());
            m.band = s.bands[static_cast<size_t>((cyc * 2 + occ) % static_cast<int64_t>(s.bands.size()))];
            m.iodi = 1;
            for (const auto& [bd, bit] : s.igp)
                if (bd == m.band) m.mask[bit - 1] = 1;
            encode(m, b);
            break;
        }
        case 26: {
            // the (band, block)s in turn
            std::vector<std::pair<int, int>> blocks;
            for (int bd : s.bands) {
                int n = 0;
                for (const auto& q : s.igp) n += q.first == bd;
                for (int k = 0; k * 15 < n; k++) blocks.push_back({bd, k});
            }
            if (blocks.empty()) {
                encode_null(b, 63);
                break;
            }
            const auto [bd, blk] = blocks[static_cast<size_t>((cyc * 5 + occ) % static_cast<int64_t>(blocks.size()))];   // (5 a cycle)
            IonoMsg m;
            m.band = bd;
            m.block = blk;
            m.iodi = 1;
            int n = 0;
            for (const auto& [b2, bit] : s.igp) {
                if (b2 != bd) continue;
                const int j = n++ - blk * 15;
                if (j < 0 || j >= 15) continue;
                int lat, lon;
                igp_of(b2, bit, &lat, &lon);
                // the scene's ionosphere (gen_core's delay: GPS's Klobuchar) vertically at the IGP:
                // Klobuchar's pierce point for a zenith look lies 0.0826 deg north (psi = 0.000459 sc)
                const double kl = klobuchar(g_iu, lat - 0.0826, lon, 0, 90, tow) / (1 + 16 * std::pow(0.03, 3));
                m.delay[j] = kl * C;
                m.givei[j] = s.givei;
            }
            for (int j = std::max(0, n - blk * 15); j < 15; j++) m.dnu[j] = true;
            encode(m, b);
            break;
        }
        case 24:
        case 25: {
            // long-term corrections: the satellites of the mask in turn, velocity code 1
            std::vector<int> gps;
            for (int pos : s.mask)
                if (pos <= 37 && s.err.count(pos)) gps.push_back(pos);
            auto half = [&](int idx, LongHalf* h) {
                h->vcode = 1;
                h->iodp = 2;
                if (gps.empty()) return;
                const int pos = gps[static_cast<size_t>(idx % static_cast<int>(gps.size()))];
                const Scene::Err& e = s.err.at(pos);
                h->t0 = std::floor(tod / 16) * 16;
                const double t0 = tow - (tod - h->t0);
                Vec3 pf, vf, af, pb, vb, ab;
                state(e.flown, t0, &pf, &vf, &af);
                state(e.bc, t0, &pb, &vb, &ab);
                double cf, cb;
                Vec3 tmp;
                sat_pos(e.flown, t0, &tmp, &cf);
                sat_pos(e.bc, t0, &tmp, &cb);
                h->s[0].slot = s.slot_of(pos) + 1;
                h->s[0].iode = e.bc.iode & 0xFF;
                h->s[0].dx = pf.x - pb.x;
                h->s[0].dy = pf.y - pb.y;
                h->s[0].dz = pf.z - pb.z;
                h->dvx = vf.x - vb.x;
                h->dvy = vf.y - vb.y;
                h->dvz = vf.z - vb.z;
                // the clock's long-term part (the fast corrections carry the rest)
                h->s[0].daf0 = cf - cb - e.fast_m / C;
                h->daf1 = e.flown.af1 - e.bc.af1;
            };
            if (SCHED[at] == 24) {
                MixedMsg m;
                m.iodp = 2;
                m.blk = 0;
                for (int k = 0; k < 6; k++) {
                    if (static_cast<size_t>(k) >= s.mask.size()) {
                        m.udrei[k] = 15;
                        continue;
                    }
                    auto it = s.err.find(s.mask[static_cast<size_t>(k)]);
                    m.prc[k] = it != s.err.end() ? it->second.fast_m : 0;
                    m.udrei[k] = s.mask[static_cast<size_t>(k)] <= 37 ? 5 : 14;
                }
                half(static_cast<int>(cyc * 7 + 6), &m.lt);
                encode(m, b);
            } else {
                LongMsg m;
                half(static_cast<int>(cyc * 7 + 2 * occ), &m.h[0]);
                half(static_cast<int>(cyc * 7 + 2 * occ + 1), &m.h[1]);
                encode(m, b);
            }
            break;
        }
        default: encode_null(b, 63); break;
        }
        frame(b, static_cast<int>(((i % 3) + 3) % 3));
        // --sbas-badcrc N: every Nth message's CRC broken (a stream that isn't what it should be)
        if (s.badcrc > 0 && i % s.badcrc == 0) b[MSG_BITS - 1] ^= 1;
        if (sc->dump) {   // --sbas-dump: every message (PRN, GPS second of week, the bits as hex)
            std::string hx;
            for (int q = 0; q < MSG_BITS + 6; q += 4) {
                int v = 0;
                for (int j = 0; j < 4; j++) v = (v << 1) | (q + j < MSG_BITS ? b[q + j] : 0);
                hx += "0123456789abcdef"[v];
            }
            fprintf(stderr, "SBASMSG %d %.0f %s\n", prn, tow, hx.c_str());
        }
    }

    // the 500 symbols of second i: the code runs on from second i - 1's last six bits
    void symbols(int64_t i, std::array<uint8_t, 2 * MSG_BITS>& out) {
        const auto& prev = msgs.get(i - 1, [&](int64_t j, std::array<uint8_t, MSG_BITS>& f) { build(j, f); });
        unsigned reg = 0;
        for (int j = 0; j < 6; j++) reg |= static_cast<unsigned>(prev[static_cast<size_t>(MSG_BITS - 1 - j)]) << (5 - j);
        const auto& cur = msgs.get(i, [&](int64_t j, std::array<uint8_t, MSG_BITS>& f) { build(j, f); });
        conv_encode(cur.data(), MSG_BITS, out.data(), CONV_STD, &reg);
    }

    void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
        for (size_t k = k0; k < k0 + n; k++) {
            const double t = t0 + k * dt;
            const int64_t si = static_cast<int64_t>(std::floor(t * 500));
            const int64_t sec = si >= 0 ? si / 500 : (si - 499) / 500;
            const auto& sy = syms.get(sec, [&](int64_t j, std::array<uint8_t, 2 * MSG_BITS>& f) { symbols(j, f); });
            const int chip = chip_at(t, CHIP_HZ, CODE_LEN);
            const double cv = code[static_cast<size_t>(chip)] * (sy[static_cast<size_t>(si - sec * 500)] ? -1.0 : 1.0);
            out[k - k0] = cd(cv, 0.0);
        }
    }

    std::string truth() const override {
        double la, lo, h;
        Vec3 p;
        double dt;
        sat_pos(ge, ge.toe, &p, &dt);
        ecef_to_lla(p, &la, &lo, &h);
        char b[160];
        snprintf(b, sizeof b, ", \"orbit\": \"%s\", \"lon\": %.2f, \"ura\": %d%s", igso ? "inclined geosynchronous" : "geostationary", lo, sc ? sc->ura : 15,
                 sc && sc->mt0 ? ", \"test_mode\": true" : "");
        return b;
    }
};

constexpr OrbitSpec ORBIT_SBAS_IGSO = {OrbitClass::IGSO, 42164000.0, 0.0, 0.0001, 0.0004, MU, OMEGA_E, 0, true};

std::unique_ptr<SatGen> make_geo(const GenEnv& env, int prn, double az, double el, std::mt19937& rng, bool exact) {
    std::uniform_real_distribution<double> U(0, 1);
    auto s = std::make_unique<SbasSat>();
    s->prn = prn;
    s->key = sat_key(Sys::SBAS, prn);
    s->sig = Sig::SBAS_L1;
    s->fc = sig_def(Sig::SBAS_L1).carrier_hz;
    s->t_off = 0;
    KeplerSet k = orbit_through(ORBIT_SBAS_GEO, env.rx, az, el, env.tow0, env.toe, rng);
    s->ge = kepler_eph(Sys::SBAS, s->key, k, env.toe);
    // no geostationary orbit at that azimuth from here: an inclined geosynchronous one through it
    Vec3 p;
    double dt, a2, e2;
    sat_pos(s->ge, env.tow0, &p, &dt);
    az_el(env.rx, p, &a2, &e2);
    if (exact && (std::fabs(std::remainder(a2 - az, 360.0)) > 0.5 || e2 < 5)) {
        fprintf(stderr, "%s: no geostationary orbit at azimuth %.1f from here (the nearest: az %.1f el %.1f) - an inclined geosynchronous one through "
                        "az %.1f el %.1f (no MT9 / MT17 of it: their fields hold no such orbit)\n",
                sat_name(s->key).c_str(), az, a2, e2, az, el);
        k = orbit_through(ORBIT_SBAS_IGSO, env.rx, az, el, env.tow0, env.toe, rng);
        s->ge = kepler_eph(Sys::SBAS, s->key, k, env.toe);
        s->igso = true;
    }
    s->ge.af0 = 2e-7 * (U(rng) - 0.5);
    s->ge.af1 = 2e-12 * (U(rng) - 0.5);
    s->ge.ura = 15;
    const auto chips = primary_code(Sig::SBAS_L1, prn);
    for (int i = 0; i < CODE_LEN; i++) s->code[static_cast<size_t>(i)] = chips[static_cast<size_t>(i)];
    return s;
}

std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
    if (w.num < 120 || w.num > 158 || primary_code(Sig::SBAS_L1, w.num).empty()) {
        *why = "SBAS PRN 120-158";
        return nullptr;
    }
    return make_geo(env, w.num, w.az, w.el, rng, true);
}

// the allocated GEOs above 5 deg from the station, the highest 3
std::vector<std::unique_ptr<SatGen>> constellation(const GenEnv& env, std::mt19937& rng) {
    struct C {
        int prn;
        double az, el;
    };
    std::vector<C> c;
    for (int prn = 120; prn <= 158; prn++) {
        const PrnInfo* pi = prn_info(prn);
        if (!pi || !std::isfinite(pi->lon)) continue;
        const Vec3 p{42164e3 * std::cos(pi->lon * M_PI / 180), 42164e3 * std::sin(pi->lon * M_PI / 180), 0};
        double az, el;
        az_el(env.rx, p, &az, &el);
        if (el > 5) c.push_back({prn, az, el});
    }
    std::sort(c.begin(), c.end(), [](const C& a, const C& b) { return a.el > b.el; });
    std::vector<std::unique_ptr<SatGen>> v;
    for (size_t i = 0; i < c.size() && i < 3; i++) v.push_back(make_geo(env, c[i].prn, c[i].az, c[i].el, rng, false));
    return v;
}

// the scene's SBAS content, once every satellite is made: the mask, the GPS satellites'
// errors (--sbas-err), the IGP grid around the station
void ready(const GenEnv& env, const std::vector<SatGen*>& sats) {
    std::vector<SbasSat*> geos;
    std::vector<SatGen*> gps;
    for (SatGen* s : sats) {
        if (auto* g = dynamic_cast<SbasSat*>(s)) geos.push_back(g);
        else if (sat_sys(s->key) == Sys::GPS) gps.push_back(s);
    }
    if (geos.empty()) return;   // (a scene without SBAS: nothing touched)
    auto sc = std::make_shared<Scene>();
    sc->ura = std::clamp(static_cast<int>(env.opt_d("--sbas-ura", 15)), 0, 15);
    sc->givei = std::clamp(static_cast<int>(env.opt_d("--sbas-givei", 5)), 0, 15);
    sc->spid = std::clamp(static_cast<int>(env.opt_d("--sbas-spid", 8)), 0, 15);
    sc->mt0 = env.opt_f("--sbas-mt0");
    sc->dump = env.opt_f("--sbas-dump");
    sc->mt9_static = env.opt_f("--sbas-mt9-static");
    sc->badcrc = std::max(0, static_cast<int>(env.opt_d("--sbas-badcrc", 0)));
    const double err = env.opt_d("--sbas-err", 0);
    std::vector<int> prns;
    for (SatGen* s : gps) prns.push_back(sat_num(s->key));
    std::sort(prns.begin(), prns.end());
    for (int p : prns) sc->mask.push_back(p);
    std::vector<int> sp;
    for (SbasSat* g : geos) sp.push_back(g->prn);
    std::sort(sp.begin(), sp.end());
    for (int p : sp) sc->mask.push_back(p);
    if (sc->mask.size() > static_cast<size_t>(MAX_SLOTS)) sc->mask.resize(static_cast<size_t>(MAX_SLOTS));
    // the GPS satellites' errors: along / cross track (the mean anomaly, the node, the
    // inclination) and the clock, ~err m each, from a generator of their own (the scene's
    // rng stays the noise's)
    const unsigned seed = static_cast<unsigned>(env.opt_d("--seed", 1));
    for (SatGen* s : gps) {
        Scene::Err e;
        e.bc = s->ge;
        e.flown = s->ge;
        if (err > 0) {
            std::mt19937 r(seed * 7919u + static_cast<unsigned>(s->key));
            std::uniform_real_distribution<double> U(-1, 1);
            const double A = e.bc.sqrta * e.bc.sqrta;
            e.flown.m0 += err * U(r) / A;
            e.flown.omega0 += err * U(r) / A;
            e.flown.i0 += err * U(r) / A;
            const double clk_lt = err * U(r), clk_fast = 0.5 * err * U(r);
            e.flown.af0 += (clk_lt + clk_fast) / C;
            e.fast_m = clk_fast;
            s->ge = e.flown;   // what it flies from now on (its LNAV still says e.bc)
        }
        sc->err[sat_num(s->key)] = e;
    }
    // the grid: the 5 deg IGPs within 20 deg of latitude and 30 of longitude (|lat| <= 55)
    const int la0 = static_cast<int>(std::round(env.lat / 5)) * 5, lo0 = static_cast<int>(std::round(env.lon / 5)) * 5;
    for (int la = la0 - 20; la <= la0 + 20; la += 5) {
        if (la < -55 || la > 55) continue;
        for (int lo = lo0 - 30; lo <= lo0 + 30; lo += 5) {
            const int l = static_cast<int>(std::remainder(lo, 360.0));
            int bd, bit;
            if (igp_bit(la, l == 180 ? -180 : l, &bd, &bit)) sc->igp.push_back({bd, bit});
        }
    }
    std::sort(sc->igp.begin(), sc->igp.end());
    for (const auto& q : sc->igp)
        if (sc->bands.empty() || sc->bands.back() != q.first) sc->bands.push_back(q.first);
    for (SbasSat* g : geos) {
        g->sc = sc;
        if (!g->igso) sc->geos.push_back(g);   // (MT17 can't hold an inclined orbit either)
    }
    fprintf(stderr, "SBAS: %zu GEO(s), mask %zu satellites, %zu IGPs in %zu band(s)%s%s\n", geos.size(), sc->mask.size(), sc->igp.size(),
            sc->bands.size(), sc->mt0 ? ", test mode (MT0/2)" : "", err > 0 ? ", GPS orbit / clock errors (--sbas-err)" : "");
}

const GenReg reg_gen_sbas(Sys::SBAS, "L1", place, constellation, ready);

}  // namespace gen_sbas_impl
}  // namespace
