// GPS LNAV: parity, subframe fields, orbit / clock (IS-GPS-200 20.3)

#include "nav.hpp"

#include <algorithm>
#include <cmath>

namespace gnss {

namespace {

// IS-GPS-200 Table 20-XIV: which source bits d1..d24 enter D25..D30
// (bit 23 of the mask = d1), and whether D29* (1) or D30* (0) starts the sum
constexpr uint32_t mk(std::initializer_list<int> bits) {
    uint32_t m = 0;
    for (int b : bits) m |= 1u << (24 - b);
    return m;
}
constexpr uint32_t PMASK[6] = {
    mk({1, 2, 3, 5, 6, 10, 11, 12, 13, 14, 17, 18, 20, 23}),
    mk({2, 3, 4, 6, 7, 11, 12, 13, 14, 15, 18, 19, 21, 24}),
    mk({1, 3, 4, 5, 7, 8, 12, 13, 14, 15, 16, 19, 20, 22}),
    mk({2, 4, 5, 6, 8, 9, 13, 14, 15, 16, 17, 20, 21, 23}),
    mk({1, 3, 5, 6, 7, 9, 10, 14, 15, 16, 17, 18, 21, 22, 24}),
    mk({3, 5, 6, 8, 9, 10, 11, 13, 15, 19, 22, 23, 24}),
};
constexpr int PSTAR[6] = {1, 0, 1, 0, 0, 1};   // 1 = D29*, 0 = D30*

int par(uint32_t v) { return __builtin_popcount(v) & 1; }

// field access: IS-GPS-200 bit number b (1..300) of the subframe, n bits in one word
uint32_t get(const uint32_t d[10], int b, int n) {
    const int w = (b - 1) / 30, p = (b - 1) % 30 + 1;   // p = 1..24
    return (d[w] >> (24 - p - n + 1)) & ((1u << n) - 1);
}
int32_t sget(const uint32_t d[10], int b, int n) {
    uint32_t v = get(d, b, n);
    if (v & (1u << (n - 1))) v |= ~((1u << n) - 1);
    return static_cast<int32_t>(v);
}
// a 32-bit field of 8 MSBs at b1 + 24 LSBs at b2
uint32_t get32(const uint32_t d[10], int b1, int b2) { return (get(d, b1, 8) << 24) | get(d, b2, 24); }
void put(uint32_t d[10], int b, int n, uint32_t v) {
    const int w = (b - 1) / 30, p = (b - 1) % 30 + 1;
    const int sh = 24 - p - n + 1;
    const uint32_t m = ((1u << n) - 1) << sh;
    d[w] = (d[w] & ~m) | ((v << sh) & m);
}
void put32(uint32_t d[10], int b1, int b2, uint32_t v) {
    put(d, b1, 8, v >> 24);
    put(d, b2, 24, v & 0xFFFFFF);
}
int32_t scaled(double v, double lsb) { return static_cast<int32_t>(std::llround(v / lsb)); }

}  // namespace

uint32_t lnav_parity(uint32_t d24, unsigned prev) {
    const int d29s = (prev >> 1) & 1, d30s = prev & 1;
    uint32_t p = 0;
    for (int i = 0; i < 6; i++) p = (p << 1) | static_cast<uint32_t>((PSTAR[i] ? d29s : d30s) ^ par(d24 & PMASK[i]));
    return p;
}

uint32_t lnav_encode(uint32_t d24, unsigned prev) {
    d24 &= 0xFFFFFF;
    const uint32_t D = (prev & 1) ? (d24 ^ 0xFFFFFF) : d24;
    return (D << 6) | lnav_parity(d24, prev);
}

uint32_t lnav_encode_nib(uint32_t d24, unsigned prev) {
    for (uint32_t t = 0; t < 4; t++) {
        const uint32_t w = lnav_encode((d24 & ~3u) | t, prev);
        if ((w & 3) == 0) return w;
    }
    return lnav_encode(d24, prev);
}

bool lnav_check(uint32_t w30, unsigned prev, uint32_t* d24) {
    const uint32_t D = (w30 >> 6) & 0xFFFFFF;
    const uint32_t d = (prev & 1) ? (D ^ 0xFFFFFF) : D;
    if (lnav_parity(d, prev) != (w30 & 0x3F)) return false;
    *d24 = d;
    return true;
}

int lnav_subframe(const uint32_t d[10], Ephemeris* eph, IonoUtc* iu, int* tow, int* alert) {
    if ((d[0] >> 16) != 0x8B) return 0;
    *tow = static_cast<int>(get(d, 31, 17));
    if (alert) *alert = static_cast<int>(get(d, 48, 1));
    const int id = static_cast<int>(get(d, 50, 3));
    if (id < 1 || id > 5 || *tow >= 100800) return 0;
    const double P = PI;
    if (id == 1 && eph) {
        eph->week10 = static_cast<int>(get(d, 61, 10));
        eph->l2code = static_cast<int>(get(d, 71, 2));
        eph->ura = static_cast<int>(get(d, 73, 4));
        eph->health = static_cast<int>(get(d, 77, 6));
        eph->iodc = static_cast<int>((get(d, 83, 2) << 8) | get(d, 211, 8));
        eph->tgd = sget(d, 197, 8) * std::ldexp(1.0, -31);
        eph->toc = get(d, 219, 16) * 16.0;
        eph->af2 = sget(d, 241, 8) * std::ldexp(1.0, -55);
        eph->af1 = sget(d, 249, 16) * std::ldexp(1.0, -43);
        eph->af0 = sget(d, 271, 22) * std::ldexp(1.0, -31);
        eph->have1 = true;
    } else if (id == 2 && eph) {
        eph->iode2 = static_cast<int>(get(d, 61, 8));
        eph->crs = sget(d, 69, 16) * std::ldexp(1.0, -5);
        eph->dn = sget(d, 91, 16) * std::ldexp(1.0, -43) * P;
        eph->m0 = static_cast<int32_t>(get32(d, 107, 121)) * std::ldexp(1.0, -31) * P;
        eph->cuc = sget(d, 151, 16) * std::ldexp(1.0, -29);
        eph->e = get32(d, 167, 181) * std::ldexp(1.0, -33);
        eph->cus = sget(d, 211, 16) * std::ldexp(1.0, -29);
        eph->sqrta = get32(d, 227, 241) * std::ldexp(1.0, -19);
        eph->toe = get(d, 271, 16) * 16.0;
        eph->fit4h = get(d, 287, 1) == 0;
        eph->aodo = static_cast<int>(get(d, 288, 5));
        eph->have2 = true;
    } else if (id == 3 && eph) {
        eph->cic = sget(d, 61, 16) * std::ldexp(1.0, -29);
        eph->omega0 = static_cast<int32_t>(get32(d, 77, 91)) * std::ldexp(1.0, -31) * P;
        eph->cis = sget(d, 121, 16) * std::ldexp(1.0, -29);
        eph->i0 = static_cast<int32_t>(get32(d, 137, 151)) * std::ldexp(1.0, -31) * P;
        eph->crc = sget(d, 181, 16) * std::ldexp(1.0, -5);
        eph->omega = static_cast<int32_t>(get32(d, 197, 211)) * std::ldexp(1.0, -31) * P;
        eph->omegadot = sget(d, 241, 24) * std::ldexp(1.0, -43) * P;
        eph->iode3 = static_cast<int>(get(d, 271, 8));
        eph->idot = sget(d, 279, 14) * std::ldexp(1.0, -43) * P;
        eph->have3 = true;
    } else if (id == 4 && iu && get(d, 63, 6) == 56) {   // page 18: ionosphere + UTC
        iu->a[0] = sget(d, 69, 8) * std::ldexp(1.0, -30);
        iu->a[1] = sget(d, 77, 8) * std::ldexp(1.0, -27);
        iu->a[2] = sget(d, 91, 8) * std::ldexp(1.0, -24);
        iu->a[3] = sget(d, 99, 8) * std::ldexp(1.0, -24);
        iu->b[0] = sget(d, 107, 8) * std::ldexp(1.0, 11);
        iu->b[1] = sget(d, 121, 8) * std::ldexp(1.0, 14);
        iu->b[2] = sget(d, 129, 8) * std::ldexp(1.0, 16);
        iu->b[3] = sget(d, 137, 8) * std::ldexp(1.0, 16);
        iu->A1 = sget(d, 151, 24) * std::ldexp(1.0, -50);
        // A0: 24 MSBs in word 7, 8 LSBs in word 8 (the other way round from the ephemeris' 32-bit fields)
        iu->A0 = static_cast<int32_t>((get(d, 181, 24) << 8) | get(d, 211, 8)) * std::ldexp(1.0, -30);
        iu->tot = get(d, 219, 8) * 4096.0;
        iu->wnt = static_cast<int>(get(d, 227, 8));
        iu->dtls = sget(d, 241, 8);
        iu->wnlsf = static_cast<int>(get(d, 249, 8));
        iu->dn = static_cast<int>(get(d, 257, 8));
        iu->dtlsf = sget(d, 271, 8);
        iu->iono = iu->utc = true;
    }
    return id;
}

double sat_clock(const Ephemeris& e, double t) {
    const double dt = wrap_week(t - e.toc);
    return e.af0 + e.af1 * dt + e.af2 * dt * dt - e.tgd;
}

void sat_pos(const Ephemeris& e, double t, Vec3* p, double* dt_clk, Vec3* vel) {
    auto at = [&](double tt, Vec3* out, double* Ek) {
        const double A = e.sqrta * e.sqrta;
        const double n0 = std::sqrt(MU / (A * A * A));
        const double tk = wrap_week(tt - e.toe);
        const double n = n0 + e.dn;
        const double M = e.m0 + n * tk;
        double E = M;
        for (int i = 0; i < 20; i++) {
            const double dE = (M - (E - e.e * std::sin(E))) / (1 - e.e * std::cos(E));
            E += dE;
            if (std::fabs(dE) < 1e-14) break;
        }
        const double v = std::atan2(std::sqrt(1 - e.e * e.e) * std::sin(E), std::cos(E) - e.e);
        const double phi = v + e.omega;
        const double s2 = std::sin(2 * phi), c2 = std::cos(2 * phi);
        const double u = phi + e.cus * s2 + e.cuc * c2;
        const double r = A * (1 - e.e * std::cos(E)) + e.crs * s2 + e.crc * c2;
        const double inc = e.i0 + e.cis * s2 + e.cic * c2 + e.idot * tk;
        const double xp = r * std::cos(u), yp = r * std::sin(u);
        const double om = e.omega0 + (e.omegadot - OMEGA_E) * tk - OMEGA_E * e.toe;
        out->x = xp * std::cos(om) - yp * std::cos(inc) * std::sin(om);
        out->y = xp * std::sin(om) + yp * std::cos(inc) * std::cos(om);
        out->z = yp * std::sin(inc);
        *Ek = E;
    };
    double E = 0;
    at(t, p, &E);
    if (dt_clk) *dt_clk = sat_clock(e, t) + F_REL * e.e * e.sqrta * std::sin(E);
    if (vel) {
        Vec3 a, b;
        double E2;
        at(t - 0.5, &a, &E2);
        at(t + 0.5, &b, &E2);
        *vel = b - a;
    }
}

double klobuchar(const IonoUtc& iu, double lat, double lon, double az, double el, double t) {
    if (!iu.iono) return 0;
    // semicircles
    const double E = el / 180, phiu = lat / 180, lamu = lon / 180, A = az * M_PI / 180;
    const double psi = 0.0137 / (E + 0.11) - 0.022;
    double phii = phiu + psi * std::cos(A);
    phii = std::clamp(phii, -0.416, 0.416);
    const double lami = lamu + psi * std::sin(A) / std::cos(phii * M_PI);
    const double phim = phii + 0.064 * std::cos((lami - 1.617) * M_PI);
    double tl = 43200 * lami + t;
    tl = std::fmod(tl, 86400.0);
    if (tl < 0) tl += 86400;
    const double F = 1 + 16 * std::pow(0.53 - E, 3);
    double amp = iu.a[0] + phim * (iu.a[1] + phim * (iu.a[2] + phim * iu.a[3]));
    double per = iu.b[0] + phim * (iu.b[1] + phim * (iu.b[2] + phim * iu.b[3]));
    amp = std::max(0.0, amp);
    per = std::max(72000.0, per);
    const double x = 2 * M_PI * (tl - 50400) / per;
    if (std::fabs(x) < 1.57) return F * (5e-9 + amp * (1 - x * x / 2 + x * x * x * x / 24));
    return F * 5e-9;
}

double tropo_m(double el_deg, double h_m) {
    const double el = std::max(el_deg, 2.0) * M_PI / 180;
    const double zenith = 2.3 * std::exp(-std::max(0.0, h_m) / 8000.0);
    return zenith / std::sin(std::sqrt(el * el + 0.0019));
}

void lnav_build(int sfid, const Ephemeris& e, const IonoUtc& iu, int tow, int week, uint32_t d[10]) {
    for (int i = 0; i < 10; i++) d[i] = 0;
    put(d, 1, 8, 0x8B);
    put(d, 31, 17, static_cast<uint32_t>(tow));
    put(d, 50, 3, static_cast<uint32_t>(sfid));
    const double P = PI;
    if (sfid == 1) {
        put(d, 61, 10, static_cast<uint32_t>(week % 1024));
        put(d, 71, 2, 1);
        put(d, 73, 4, static_cast<uint32_t>(e.ura));
        put(d, 77, 6, static_cast<uint32_t>(e.health));
        put(d, 83, 2, static_cast<uint32_t>(e.iodc >> 8));
        put(d, 197, 8, static_cast<uint32_t>(scaled(e.tgd, std::ldexp(1.0, -31))));
        put(d, 211, 8, static_cast<uint32_t>(e.iodc & 0xFF));
        put(d, 219, 16, static_cast<uint32_t>(std::llround(e.toc / 16)));
        put(d, 241, 8, static_cast<uint32_t>(scaled(e.af2, std::ldexp(1.0, -55))));
        put(d, 249, 16, static_cast<uint32_t>(scaled(e.af1, std::ldexp(1.0, -43))));
        put(d, 271, 22, static_cast<uint32_t>(scaled(e.af0, std::ldexp(1.0, -31))));
    } else if (sfid == 2) {
        put(d, 61, 8, static_cast<uint32_t>(e.iode2));
        put(d, 69, 16, static_cast<uint32_t>(scaled(e.crs, std::ldexp(1.0, -5))));
        put(d, 91, 16, static_cast<uint32_t>(scaled(e.dn / P, std::ldexp(1.0, -43))));
        put32(d, 107, 121, static_cast<uint32_t>(scaled(e.m0 / P, std::ldexp(1.0, -31))));
        put(d, 151, 16, static_cast<uint32_t>(scaled(e.cuc, std::ldexp(1.0, -29))));
        put32(d, 167, 181, static_cast<uint32_t>(std::llround(e.e / std::ldexp(1.0, -33))));
        put(d, 211, 16, static_cast<uint32_t>(scaled(e.cus, std::ldexp(1.0, -29))));
        put32(d, 227, 241, static_cast<uint32_t>(std::llround(e.sqrta / std::ldexp(1.0, -19))));
        put(d, 271, 16, static_cast<uint32_t>(std::llround(e.toe / 16)));
        put(d, 287, 1, e.fit4h ? 0 : 1);
    } else if (sfid == 3) {
        put(d, 61, 16, static_cast<uint32_t>(scaled(e.cic, std::ldexp(1.0, -29))));
        put32(d, 77, 91, static_cast<uint32_t>(scaled(e.omega0 / P, std::ldexp(1.0, -31))));
        put(d, 121, 16, static_cast<uint32_t>(scaled(e.cis, std::ldexp(1.0, -29))));
        put32(d, 137, 151, static_cast<uint32_t>(scaled(e.i0 / P, std::ldexp(1.0, -31))));
        put(d, 181, 16, static_cast<uint32_t>(scaled(e.crc, std::ldexp(1.0, -5))));
        put32(d, 197, 211, static_cast<uint32_t>(scaled(e.omega / P, std::ldexp(1.0, -31))));
        put(d, 241, 24, static_cast<uint32_t>(scaled(e.omegadot / P, std::ldexp(1.0, -43))));
        put(d, 271, 8, static_cast<uint32_t>(e.iode3));
        put(d, 279, 14, static_cast<uint32_t>(scaled(e.idot / P, std::ldexp(1.0, -43))));
    } else if (sfid == 4) {
        // page 18 (SV ID 56): ionosphere + UTC
        put(d, 61, 2, 1);
        put(d, 63, 6, 56);
        put(d, 69, 8, static_cast<uint32_t>(scaled(iu.a[0], std::ldexp(1.0, -30))));
        put(d, 77, 8, static_cast<uint32_t>(scaled(iu.a[1], std::ldexp(1.0, -27))));
        put(d, 91, 8, static_cast<uint32_t>(scaled(iu.a[2], std::ldexp(1.0, -24))));
        put(d, 99, 8, static_cast<uint32_t>(scaled(iu.a[3], std::ldexp(1.0, -24))));
        put(d, 107, 8, static_cast<uint32_t>(scaled(iu.b[0], std::ldexp(1.0, 11))));
        put(d, 121, 8, static_cast<uint32_t>(scaled(iu.b[1], std::ldexp(1.0, 14))));
        put(d, 129, 8, static_cast<uint32_t>(scaled(iu.b[2], std::ldexp(1.0, 16))));
        put(d, 137, 8, static_cast<uint32_t>(scaled(iu.b[3], std::ldexp(1.0, 16))));
        put(d, 151, 24, static_cast<uint32_t>(scaled(iu.A1, std::ldexp(1.0, -50))));
        const uint32_t a0 = static_cast<uint32_t>(scaled(iu.A0, std::ldexp(1.0, -30)));
        put(d, 181, 24, a0 >> 8);
        put(d, 211, 8, a0 & 0xFF);
        put(d, 219, 8, static_cast<uint32_t>(std::llround(iu.tot / 4096)));
        put(d, 227, 8, static_cast<uint32_t>(iu.wnt & 0xFF));
        put(d, 241, 8, static_cast<uint32_t>(iu.dtls));
        put(d, 249, 8, static_cast<uint32_t>(iu.wnlsf & 0xFF));
        put(d, 257, 8, static_cast<uint32_t>(iu.dn));
        put(d, 271, 8, static_cast<uint32_t>(iu.dtlsf));
    } else {
        // subframe 5: a dummy almanac page (data ID 1, SV ID 51 = health page shape)
        put(d, 61, 2, 1);
        put(d, 63, 6, 51);
    }
}

}  // namespace gnss
