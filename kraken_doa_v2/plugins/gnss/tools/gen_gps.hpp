#pragma once

// GPS L1 C/A for gnss_gen.cpp (the first generator module - gen_core.hpp): the
// C/A codes (codes_gps.cpp through the code registry), real LNAV from the
// plugin's encoder (nav_lnav.cpp: subframes 1-3 ephemeris / clock, 4 page 18
// ionosphere / UTC, parity), a synthetic constellation (31 satellites, 6 planes,
// i 55 deg) or satellites placed at given directions. The code is the generator's
// before it was split into modules, operation for operation: its scenes are byte
// for byte what they were (the code-shape rule, DESIGN 14.11 - leave it so).

namespace {
namespace gen_gps_impl {

using namespace gen;

struct GpsSat : SatGenOf<GpsSat> {
    int prn = 0;
    LnavEph e;                                 // what it broadcasts (the LNAV encoder's)
    std::array<float, CODE_LEN> code{};
    std::map<long long, std::array<uint8_t, 300>> sf_cache;
    long long bit_key = -1;
    int bit_val = 0;

    // the 300 bits of subframe index idx (= floor(t_sv / 6))
    const std::array<uint8_t, 300>& subframe_bits(long long idx) {
        auto it = sf_cache.find(idx);
        if (it != sf_cache.end()) return it->second;
        const int sfid = static_cast<int>(idx % 5) + 1;
        const int tow = static_cast<int>((idx + 1) % 100800);
        uint32_t d[10];
        lnav_build(sfid, e, g_iu, tow, g_week, d);
        std::array<uint8_t, 300> b{};
        unsigned prev = 0;
        for (int w = 0; w < 10; w++) {
            const uint32_t word = (w == 1 || w == 9) ? lnav_encode_nib(d[w], prev) : lnav_encode(d[w], prev);
            for (int i = 0; i < 30; i++) b[static_cast<size_t>(w * 30 + i)] = (word >> (29 - i)) & 1;
            prev = word & 3;
        }
        if (sf_cache.size() > 8) sf_cache.clear();
        return sf_cache[idx] = b;
    }

    // the nav bit (0/1) at satellite time t_sv (s of week)
    int nav_bit(double t_sv) {
        const long long key = static_cast<long long>(std::floor(t_sv * 50));
        if (key == bit_key) return bit_val;
        bit_key = key;
        double t = std::fmod(t_sv, WEEK_S);
        if (t < 0) t += WEEK_S;
        const long long idx = static_cast<long long>(std::floor(t / 6.0));
        const int bit = static_cast<int>(std::floor((t - idx * 6.0) / 0.02));
        bit_val = subframe_bits(idx)[static_cast<size_t>(std::clamp(bit, 0, 299))];
        return bit_val;
    }

    void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
        for (size_t k = k0; k < k0 + n; k++) {
            const double ts = t0 + k * dt;
            const double ms = ts * 1000 - std::floor(ts * 1000);
            const int chip = std::min(CODE_LEN - 1, static_cast<int>(ms * CODE_LEN));
            const double cv = code[static_cast<size_t>(chip)] * (nav_bit(ts) ? -1.0 : 1.0);
            out[k - k0] = cd(cv, 0.0);
        }
    }
};

std::unique_ptr<SatGen> make_sat(const LnavEph& e) {
    auto s = std::make_unique<GpsSat>();
    s->prn = e.prn;
    s->e = e;
    s->key = sat_key(Sys::GPS, e.prn);
    s->sig = Sig::GPS_CA;
    s->fc = L1_HZ;
    s->t_off = 0;
    s->ge = lnav_to_eph(e, s->key);
    const auto chips = primary_code(Sig::GPS_CA, s->prn);
    for (int i = 0; i < CODE_LEN; i++) s->code[static_cast<size_t>(i)] = chips[static_cast<size_t>(i)];
    return s;
}

// the elements at the LNAV encoder's resolution (the satellites send exactly these values)
LnavEph quantised(const LnavEph& e) {
    uint32_t d[10];
    LnavEph r = e;
    int tow;
    for (int sf = 1; sf <= 3; sf++) {
        lnav_build(sf, e, g_iu, 1, g_week, d);
        lnav_subframe(d, &r, nullptr, &tow);
    }
    r.prn = e.prn;
    return r;
}

// a GPS-like constellation (prn 1..31) with ephemerides valid around toe
std::vector<std::unique_ptr<SatGen>> constellation(const GenEnv& env, std::mt19937& rng) {
    const double toe = env.toe;
    std::uniform_real_distribution<double> U(0, 1);
    std::vector<std::unique_ptr<SatGen>> v;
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
            v.push_back(make_sat(quantised(e)));
        }
    return v;
}

// a satellite placed at the sky entry's direction from the station at sample 0: a
// near-circular GPS-like orbit through that point (gen_core's orbit_through), its
// ephemeris referenced to toe
std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
    if (w.num < 1 || w.num > 32) {
        *why = "GPS PRN 1-32";
        return nullptr;
    }
    std::uniform_real_distribution<double> U(0, 1);
    const KeplerSet k = orbit_through(ORBIT_GPS, env.rx, w.az, w.el, env.tow0, env.toe, rng);
    LnavEph eph;
    eph.prn = w.num;
    eph.e = k.e;
    eph.omegadot = k.omegadot;
    eph.omega0 = k.omega0;
    eph.i0 = k.i0;
    eph.idot = k.idot;
    eph.omega = k.omega;
    eph.sqrta = k.sqrta;
    eph.dn = k.dn;
    eph.m0 = k.m0;
    eph.toe = eph.toc = env.toe;
    eph.af0 = 4e-4 * (U(rng) - 0.5);
    eph.af1 = 2e-11 * (U(rng) - 0.5);
    eph.tgd = -4e-9 * U(rng);
    eph.iodc = eph.iode2 = eph.iode3 = (40 + 7 * w.num) & 0xFF;
    eph.have1 = eph.have2 = eph.have3 = true;
    return make_sat(quantised(eph));
}

const GenReg reg_gen_gps(Sys::GPS, "L1", place, constellation);

}  // namespace gen_gps_impl
}  // namespace
