// GLONASS L1OF navigation: the string codec (nav_glo.hpp) and the decoder of
// Sig::GLO_G1 - the 10 ms symbol phase, the time mark, the meander and time
// mark wiped off the prompts (NavDec::wipe), 20 ms relative-coded bits -> 85-bit
// strings (fec.hpp glo_string_decode: Hamming), strings 1-5 (ephemeris, clock,
// time, date), the almanac of strings 6-15 (-> NavCtx::alm), the satellite's
// slot from string 4 (the channel Rk+n re-keyed to Rnn). ICD GLONASS L1, L2
// ed. 5.1 (2008) 3.3.2.2, 4.3-4.5, 4.7, App. A.3; layouts checked by the
// research against RTKLIB (BSD-2) and 1366 real broadcast records.

#include "nav_glo.hpp"

#include "codes_glo.hpp"
#include "fec.hpp"
#include "navdec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <random>

namespace gnss {

namespace {
namespace nav_glo_impl {

// ---- string bits: str[85 - b] = string bit b (b = 85 .. 1), fields MSB first ----
void put(uint8_t* s, int msb, int w, uint64_t v) {
    for (int i = 0; i < w; i++) s[85 - (msb - i)] = static_cast<uint8_t>((v >> (w - 1 - i)) & 1u);
}
uint64_t get(const uint8_t* s, int msb, int w) {
    uint64_t v = 0;
    for (int i = 0; i < w; i++) v = (v << 1) | (s[85 - (msb - i)] & 1u);
    return v;
}
// sign-magnitude (ICD 4.4, Table 4.5 note 2): the MSB the sign
void put_sm(uint8_t* s, int msb, int w, double v, double lsb) {
    const int64_t mag_max = (int64_t{1} << (w - 1)) - 1;
    const int64_t q = std::min<int64_t>(mag_max, std::llround(std::fabs(v) / lsb));
    put(s, msb, w, (v < 0 && q ? uint64_t{1} << (w - 1) : 0) | static_cast<uint64_t>(q));
}
double get_sm(const uint8_t* s, int msb, int w, double lsb) {
    const uint64_t v = get(s, msb, w);
    const double mag = static_cast<double>(v & ((uint64_t{1} << (w - 1)) - 1)) * lsb;
    return (v >> (w - 1)) & 1u ? -mag : mag;
}
void put_u(uint8_t* s, int msb, int w, double v, double lsb) {
    const int64_t q = std::clamp<int64_t>(std::llround(v / lsb), 0, (int64_t{1} << w) - 1);
    put(s, msb, w, static_cast<uint64_t>(q));
}
// a new string: all 0 but its number (bits 84-81); bit 85 = the idle 0
void begin(uint8_t* s, int m) {
    std::fill(s, s + 85, uint8_t{0});
    put(s, 84, 4, static_cast<uint64_t>(m));
}

constexpr double P2_11 = 1.0 / 2048.0, P2_20 = 1.0 / 1048576.0, P2_30 = 1.0 / 1073741824.0;
constexpr double P2_31 = P2_30 / 2, P2_40 = P2_30 / 1024, P2_18 = 1.0 / 262144.0, P2_15 = 1.0 / 32768.0;
constexpr double P2_5 = 1.0 / 32.0, P2_9 = 1.0 / 512.0, P2_14 = 1.0 / 16384.0, P2_10 = 1.0 / 1024.0, P2_16 = 1.0 / 65536.0;

// strings 1-3 share the coordinate layout: rate 64-41 (24 S, 2^-20 km/s), acceleration
// 40-36 (5 S, 2^-30 km/s^2), position 35-9 (27 S, 2^-11 km) - Tables 4.5 / 4.6
void put_axis(uint8_t* s, double p, double v, double a) {
    put_sm(s, 64, 24, v / 1000, P2_20);
    put_sm(s, 40, 5, a / 1000, P2_30);
    put_sm(s, 35, 27, p / 1000, P2_11);
}
void get_axis(const uint8_t* s, double* p, double* v, double* a) {
    *v = get_sm(s, 64, 24, P2_20) * 1000;
    *a = get_sm(s, 40, 5, P2_30) * 1000;
    *p = get_sm(s, 35, 27, P2_11) * 1000;
}

// string 1's t_k in range (Table 4.5: hours 0-23, minutes 0-59 - the fields hold up to 31 / 63)
bool str1_time_ok(const uint8_t* s) { return get(s, 76, 5) <= 23 && get(s, 71, 6) <= 59; }

// another satellite's transmit time stands in for this one's within this (s): transits
// differ by <= ~25 ms, the satellites' clocks by ~1 ms, the host's blocks by a few ms
constexpr double OTHERS_TOL_S = 0.15;

// A string failing its Hamming check is a spoofing sign only where noise can't fail it: its own soft
// bits' Eb/N0 (each relative bit's 20 ms: the C/N0 - 17 dB) at least GLO_HAM_EBN0_DB - there one
// relative bit in ~1300 is wrong, a string with two of them (the code corrects one, Chase more) <1 in
// 1000. The roof Pi's G1 band round (an L1 patch 26 MHz off the band: 3 satellites fading, C/N0
// 20-29 dB-Hz while they failed, lost between) read "suspicious: R16: 6..11 of its last 20 strings
// failed the Hamming check" for 25 s and R24's for 35 s - strings erased or cut by the fades, not
// coded wrongly. Strings the receiver erased (more than 4 bits with under half their epochs locked)
// aren't counted at all: nothing was received to be wrong
constexpr double GLO_HAM_EBN0_DB = 7;

// Eb/N0 (dB) of a string's 85 relative soft bits (s[2j] - s[2j+1]; 0 = erased, left out) from their
// 2nd / 4th moments (A^4 = (3 M2^2 - M4) / 2, as nav_sbas' symbols); -99 under 40 bits
double soft_ebn0_db(const float* soft170) {
    double m2 = 0, m4 = 0;
    int n = 0;
    for (int j = 0; j < GLO_STRING_BITS; j++) {
        const double v = static_cast<double>(soft170[2 * j]) - static_cast<double>(soft170[2 * j + 1]);
        if (v == 0) continue;
        m2 += v * v;
        m4 += v * v * v * v;
        n++;
    }
    if (n < 40) return -99;
    m2 /= n;
    m4 /= n;
    const double a4 = (3 * m2 * m2 - m4) / 2;
    if (!(a4 > 0)) return -99;
    const double a2 = std::sqrt(a4), n2 = m2 - a2;
    return n2 > 0 ? 10 * std::log10(a2 / (2 * n2)) : 40;
}

}  // namespace nav_glo_impl
}  // namespace

void glo_encode_imm(int m, const GloImm& e, uint8_t* s) {
    using namespace nav_glo_impl;
    begin(s, m);
    switch (m) {
    case 1: {
        put(s, 78, 2, static_cast<uint64_t>(e.p1 & 3));
        const int tk = std::clamp(e.tk, 0, 86399);
        put(s, 76, 5, static_cast<uint64_t>(tk / 3600));
        put(s, 71, 6, static_cast<uint64_t>(tk % 3600 / 60));
        put(s, 65, 1, tk % 60 >= 30 ? 1u : 0u);
        put_axis(s, e.x, e.vx, e.ax);
        break;
    }
    case 2:
        put(s, 80, 3, static_cast<uint64_t>(e.bn & 7));
        put(s, 77, 1, static_cast<uint64_t>(e.p2 & 1));
        put(s, 76, 7, static_cast<uint64_t>(e.tb & 127));
        put_axis(s, e.y, e.vy, e.ay);
        break;
    case 3:
        put(s, 80, 1, static_cast<uint64_t>(e.p3 & 1));
        put_sm(s, 79, 11, e.gamma, P2_40);
        put(s, 67, 2, static_cast<uint64_t>(e.p & 3));
        put(s, 65, 1, static_cast<uint64_t>(e.ln & 1));
        put_axis(s, e.z, e.vz, e.az);
        break;
    case 4:
        put_sm(s, 80, 22, e.tau, P2_30);
        put_sm(s, 58, 5, e.dtau, P2_30);
        put(s, 53, 5, static_cast<uint64_t>(e.en & 31));
        put(s, 34, 1, static_cast<uint64_t>(e.p4 & 1));
        put(s, 33, 4, static_cast<uint64_t>(e.ft & 15));
        put(s, 26, 11, static_cast<uint64_t>(e.nt & 2047));
        put(s, 15, 5, static_cast<uint64_t>(e.n & 31));
        put(s, 10, 2, static_cast<uint64_t>(e.m & 3));
        break;
    default: break;
    }
    glo_hamming_encode(s);
}

void glo_encode_str5(const GloStr5& t, uint8_t* s) {
    using namespace nav_glo_impl;
    begin(s, 5);
    put(s, 80, 11, static_cast<uint64_t>(t.na & 2047));
    put_sm(s, 69, 32, t.tau_c, P2_31);
    put(s, 36, 5, static_cast<uint64_t>(t.n4 & 31));
    put_sm(s, 31, 22, t.tau_gps, P2_30);
    put(s, 9, 1, static_cast<uint64_t>(t.ln & 1));
    glo_hamming_encode(s);
}

void glo_encode_alm(int m, const GloAlmSat& a, uint8_t* s) {
    using namespace nav_glo_impl;
    begin(s, m);
    if (m % 2 == 0) {   // Table 4.11 / Fig. 4.2: the slot's first string
        put(s, 80, 1, static_cast<uint64_t>(a.cn & 1));
        put(s, 79, 2, static_cast<uint64_t>(a.m & 3));
        put(s, 77, 5, static_cast<uint64_t>(a.slot & 31));
        put_sm(s, 72, 10, a.tau, P2_18);
        put_sm(s, 62, 21, a.lambda, P2_20);
        put_sm(s, 41, 18, a.di, P2_20);
        put_u(s, 23, 15, a.ecc, P2_20);
    } else {            // ... its second
        put_sm(s, 80, 16, a.omega, P2_15);
        put_u(s, 64, 21, a.t_lambda, P2_5);
        put_sm(s, 43, 22, a.dt, P2_9);
        put_sm(s, 21, 7, a.dtdot, P2_14);
        put(s, 14, 5, static_cast<uint64_t>(a.h & 31));
        put(s, 9, 1, static_cast<uint64_t>(a.ln & 1));
    }
    glo_hamming_encode(s);
}

void glo_encode_str14_f5(const GloStr14& u, uint8_t* s) {
    using namespace nav_glo_impl;
    begin(s, 14);
    put_sm(s, 80, 11, u.b1, P2_10);
    put_sm(s, 69, 10, u.b2, P2_16);
    put(s, 59, 2, static_cast<uint64_t>(u.kp & 3));
    glo_hamming_encode(s);
}

void glo_encode_str15_f5(int ln, uint8_t* s) {
    using namespace nav_glo_impl;
    begin(s, 15);
    put(s, 9, 1, static_cast<uint64_t>(ln & 1));
    glo_hamming_encode(s);
}

int glo_string_m(const uint8_t* s) { return static_cast<int>(nav_glo_impl::get(s, 84, 4)); }

void glo_decode_imm(int m, const uint8_t* s, GloImm* e) {
    using namespace nav_glo_impl;
    switch (m) {
    case 1:
        e->p1 = static_cast<int>(get(s, 78, 2));
        e->tk = static_cast<int>(get(s, 76, 5)) * 3600 + static_cast<int>(get(s, 71, 6)) * 60 + static_cast<int>(get(s, 65, 1)) * 30;
        get_axis(s, &e->x, &e->vx, &e->ax);
        break;
    case 2:
        e->bn = static_cast<int>(get(s, 80, 3));
        e->p2 = static_cast<int>(get(s, 77, 1));
        e->tb = static_cast<int>(get(s, 76, 7));
        get_axis(s, &e->y, &e->vy, &e->ay);
        break;
    case 3:
        e->p3 = static_cast<int>(get(s, 80, 1));
        e->gamma = get_sm(s, 79, 11, P2_40);
        e->p = static_cast<int>(get(s, 67, 2));
        e->ln = static_cast<int>(get(s, 65, 1));
        get_axis(s, &e->z, &e->vz, &e->az);
        break;
    case 4:
        e->tau = get_sm(s, 80, 22, P2_30);
        e->dtau = get_sm(s, 58, 5, P2_30);
        e->en = static_cast<int>(get(s, 53, 5));
        e->p4 = static_cast<int>(get(s, 34, 1));
        e->ft = static_cast<int>(get(s, 33, 4));
        e->nt = static_cast<int>(get(s, 26, 11));
        e->n = static_cast<int>(get(s, 15, 5));
        e->m = static_cast<int>(get(s, 10, 2));
        break;
    default: break;
    }
}

void glo_decode_str5(const uint8_t* s, GloStr5* t) {
    using namespace nav_glo_impl;
    t->na = static_cast<int>(get(s, 80, 11));
    t->tau_c = get_sm(s, 69, 32, P2_31);
    t->n4 = static_cast<int>(get(s, 36, 5));
    t->tau_gps = get_sm(s, 31, 22, P2_30);
    t->ln = static_cast<int>(get(s, 9, 1));
}

void glo_decode_alm(int m, const uint8_t* s, GloAlmSat* a) {
    using namespace nav_glo_impl;
    if (m % 2 == 0) {
        a->cn = static_cast<int>(get(s, 80, 1));
        a->m = static_cast<int>(get(s, 79, 2));
        a->slot = static_cast<int>(get(s, 77, 5));
        a->tau = get_sm(s, 72, 10, P2_18);
        a->lambda = get_sm(s, 62, 21, P2_20);
        a->di = get_sm(s, 41, 18, P2_20);
        a->ecc = static_cast<double>(get(s, 23, 15)) * P2_20;
    } else {
        a->omega = get_sm(s, 80, 16, P2_15);
        a->t_lambda = static_cast<double>(get(s, 64, 21)) * P2_5;
        a->dt = get_sm(s, 43, 22, P2_9);
        a->dtdot = get_sm(s, 21, 7, P2_14);
        a->h = static_cast<int>(get(s, 14, 5));
        a->ln = static_cast<int>(get(s, 9, 1));
    }
}

void glo_decode_str14_f5(const uint8_t* s, GloStr14* u) {
    using namespace nav_glo_impl;
    u->b1 = get_sm(s, 80, 11, P2_10);
    u->b2 = get_sm(s, 69, 10, P2_16);
    u->kp = static_cast<int>(get(s, 59, 2));
}

void glo_build_string(int frame, int m, const GloImm& imm, const GloStr5& s5, const GloAlmSat* alm24, const GloStr14& s14, uint8_t* s) {
    if (m <= 4) {
        glo_encode_imm(m, imm, s);
        return;
    }
    if (m == 5) {
        glo_encode_str5(s5, s);
        return;
    }
    if (frame == 5 && m == 14) {
        glo_encode_str14_f5(s14, s);
        return;
    }
    if (frame == 5 && m == 15) {
        glo_encode_str15_f5(imm.ln, s);
        return;
    }
    const int slot = 5 * (frame - 1) + (m - 6) / 2 + 1;
    GloAlmSat a = alm24[slot - 1];
    if (a.slot != slot) {   // an empty slot
        a = GloAlmSat{};
        a.cn = 0;
        a.slot = slot;
    }
    a.ln = imm.ln;   // (strings 7, 9 ...: the transmitting satellite's ln)
    glo_encode_alm(m, a, s);
}

void glo_string_stream(const uint8_t* str, uint8_t* sym) {
    glo_string_symbols(str, sym);
    static const std::vector<int8_t> tm = glo_time_mark();
    for (int i = 0; i < GLO_TIME_MARK_SYMBOLS; i++) sym[GLO_DATA_SYMBOLS + i] = tm[static_cast<size_t>(i)] < 0 ? 1 : 0;
}

int glo_slot_k(int slot) {
    static const int K[30] = {GLO_K_NONE, 1, -4, 5, 6, 1, -4, 5, 6, -2, -7, 0, -1, -2, -7, 0, -1, 4, -3, 3, 2, 4, -3, 3, 2,
                              GLO_K_NONE, -6, -5, 7, -5};
    return slot >= 1 && slot <= 29 ? K[slot] : GLO_K_NONE;
}

double glo_ft_m(int ft) {
    static const double M[16] = {1, 2, 2.5, 4, 5, 7, 10, 12, 14, 16, 32, 64, 128, 256, 512, 0};
    return M[ft & 15];
}

Eph glo_imm_to_eph(const GloImm& g, int key, int k, int n4) {
    Eph e;
    e.key = key;
    e.sys = Sys::GLO;
    e.kind = Eph::Kind::GLO;
    e.tb = g.tb * 900.0;
    e.toe = e.toc = e.tb;
    e.x = g.x;
    e.y = g.y;
    e.z = g.z;
    e.vx = g.vx;
    e.vy = g.vy;
    e.vz = g.vz;
    e.ax = g.ax;
    e.ay = g.ay;
    e.az = g.az;
    e.gamma = g.gamma;
    e.tau = g.tau;
    e.dtau = g.dtau;
    e.k = k;
    e.nt = g.nt;
    e.n4 = n4;
    e.iode = g.tb;
    // Table 5.1: usable only with the Bn MSB and ln clear
    e.health = (g.bn & 4) || g.ln ? 1 : 0;
    e.ura = g.ft;
    e.ura_m = glo_ft_m(g.ft);
    return e;
}

Eph glo_alm_to_eph(const GloAlmSat& a, int na, int n4, int leap) {
    // ICD A.3.2.2: inclination 63 deg + di, the draconic period 43200 s + dT, the
    // semi-major axis by successive approximation, the node's secular J2 drift. The
    // ICD's periodic C20 corrections (A.3.2.2 steps 5 / 7) are left out: ~3 km
    // (the research's check against the ICD example A.3.2.3) - a Doppler to ~1 Hz
    constexpr double GM = 398600.4418e9, AE = 6378136.0, C20 = -1082625.75e-9;
    const double inc = (63.0 / 180.0 + a.di) * PI, e = a.ecc, w = a.omega * PI;
    const double tdr = 43200.0 + a.dt;
    double am = std::cbrt(GM * (tdr / (2 * PI)) * (tdr / (2 * PI)));
    for (int it = 0; it < 20; it++) {
        const double p = am * (1 - e * e), si = std::sin(inc), ce = 1 + e * std::cos(w);
        const double tosc = tdr / (1 + 1.5 * C20 * (AE / p) * (AE / p) *
                                           ((2 - 2.5 * si * si) * std::pow(1 - e * e, 1.5) / (ce * ce) + ce * ce * ce / (1 - e * e)));
        am = std::cbrt(GM * (tosc / (2 * PI)) * (tosc / (2 * PI)));
    }
    const double n = 2 * PI / tdr;   // node to node in the draconic period (the perigee kept fixed)
    Eph x;
    x.key = sat_key(Sys::GLO, a.slot);
    x.sys = Sys::GLO;
    x.kind = Eph::Kind::KEPLER;
    x.k = glo_h_to_k(a.h);
    x.health = a.cn ? 0 : 1;
    x.sqrta = std::sqrt(am);
    x.e = e;
    x.i0 = inc;
    x.omega = w;
    x.dn = n - std::sqrt(MU / (am * am * am));   // (sat_pos_wgs84 starts from GPS's mu)
    x.omegadot = 1.5 * C20 * n * (AE / am) * (AE / am) * std::cos(inc) / ((1 - e * e) * (1 - e * e));
    // at the node at t_lambda: true anomaly -omega
    const double E0 = 2 * std::atan(std::sqrt((1 - e) / (1 + e)) * std::tan(-w / 2));
    x.m0 = E0 - e * std::sin(E0);
    // t_lambda (Moscow time of day na) as GPS seconds of week (eph.hpp: a GLONASS
    // almanac in Kepler form counts GPS seconds - the receiver predicts it so)
    const double tg = glo_day_gps_s(glo_day(n4, na), leap) + a.t_lambda;
    x.week = static_cast<int>(std::floor(tg / WEEK_S));
    x.toe = x.toc = tg - static_cast<double>(x.week) * WEEK_S;
    // the node's Greenwich longitude lambda at toe: Omega = omega0 - OMEGA_E toe there
    x.omega0 = std::remainder(a.lambda * PI + OMEGA_E * x.toe, 2 * PI);
    x.af0 = -a.tau;
    return x;
}

namespace {
namespace nav_glo_impl {

// what every GLONASS decoder of a receiver shares: the almanac's date (string 5
// of any satellite) and the almanac entries waiting for it; the time of day of a
// satellite whose own string 1 gave it (the others' strings start within ~25 ms of
// its: one time scale, 19100 km orbits - a satellite found again names its strings
// by it, not 30 s later by its own string 1)
struct GloShared {
    int na = 0, n4 = 0;
    double na_t = -1;                     // host time string 5 came
    std::map<int, GloAlmSat> pending;     // slot -> almanac not yet dated
    std::map<int, GloAlmSat> raw;         // slot -> the latest almanac (details)
    GloStr14 s14;
    bool have14 = false;
    double tod = 0, tod_host = -1;        // a satellite's transmit time (Moscow s of day) at host time tod_host
    int tod_key = 0;                      // ... which
};

const char* type_name(int m) { return m == 0 ? "GLONASS" : m == 1 ? "GLONASS-M" : m == 2 ? "GLONASS (M = 2)" : "GLONASS (M = 3)"; }

std::string hhmmss(double t) {
    t = wrap_mod(t, 86400.0);
    const int s = static_cast<int>(t);
    char b[32];
    snprintf(b, sizeof b, "%02d:%02d:%02d", s / 3600, s % 3600 / 60, s % 60);
    return b;
}

// the civil date of a day since 1996-01-01
std::string date_of(int64_t day) {
    // H. Hinnant's civil_from_days, from 1970-01-01 (1996-01-01 = day 9496)
    int64_t z = day + 9496 + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const int64_t mo = mp < 10 ? mp + 3 : mp - 9;
    const int64_t y = yoe + era * 400 + (mo <= 2);
    char b[32];
    snprintf(b, sizeof b, "%04lld-%02lld-%02lld", static_cast<long long>(y), static_cast<long long>(mo), static_cast<long long>(d));
    return b;
}

// the GLONASS L1OF decoder of one channel (one FDMA channel k = NavDec::prn)
class GloNav : public NavDec {
public:
    GloNav(int key_, NavCtx* ctx_) : NavDec(key_, ctx_) {
        const auto tm = glo_time_mark();
        for (int i = 0; i < GLO_TIME_MARK_SYMBOLS; i++) tm_[i] = tm[static_cast<size_t>(i)];
    }
    // the median Eb/N0 of the last 40 strings (soft_ebn0_db; -99 none)
    double ham_ebn0_med() const {
        if (ebn0_seen_.empty()) return -99;
        std::vector<double> v(ebn0_seen_.begin(), ebn0_seen_.end());
        std::nth_element(v.begin(), v.begin() + static_cast<long>(v.size() / 2), v.end());
        return v[v.size() / 2];
    }

    void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) override { tick(k, prompt, ok, locked_ms); }
    void gap(int64_t k) override { tick(k, cf(0, 0), false, 0); }

    bool time_at(int64_t k, double* t) const override {
        if (!have_time_) return false;
        *t = wrap_mod(t_ref_ + static_cast<double>(k - k_ref_) * 1e-3, 86400.0);
        return true;
    }
    bool time_known() const override { return have_time_; }
    int64_t ref_epoch() const override { return have_time_ ? k_ref_ : -1; }
    void drop_time() override {
        have_time_ = false;
        borrowed_ = false;
        if (stage_ == 2) lose_sync();
    }
    int sym_phase() const override {
        if (stage_ == 2) return static_cast<int>(((k_str_ % 20) + 20) % 20);
        return stage_ == 1 ? ph10_ : -1;
    }
    // (short until the meander's phase is known - the loops' sums stay clean - then
    // its 10 ms, then the 20 ms bits once the time mark wipes the meander)
    int sym_epochs() const override { return stage_ == 2 ? 20 : stage_ == 1 ? 10 : 1; }
    // the meander (data symbols: second half of every bit inverted) and the time
    // mark's chips (ICD 3.3.2.2, Fig. 3.4 / 3.6), from the string's start on
    int wipe(int64_t k) const override {
        if (stage_ != 2) return 0;
        const int64_t o = ((k - k_str_) % 2000 + 2000) % 2000;
        if (o < 1700) return (o / 10) & 1 ? -1 : 1;
        return tm_[(o - 1700) / 10];
    }
    int gps_week() const override {
        double t;
        if (!have_time_ || !ctx->tr.glo_date || !time_at(k_ref_, &t)) return -1;
        const double g = gps_abs(t);
        return std::isfinite(g) ? static_cast<int>(std::floor(g / WEEK_S)) : -1;
    }
    const char* state() const override {
        if (ctx->eph.count(key) && !glo_is_fcn(key)) return "ephemeris";
        if (have_time_) return "time";
        if (stage_ == 2) return "string sync";
        if (stage_ == 1) return "symbol sync";
        return "tracking";
    }
    std::vector<std::pair<std::string, std::string>> details() const override {
        std::vector<std::pair<std::string, std::string>> d;
        char b[160];
        d.push_back({"Slot", glo_is_fcn(key) ? std::string("not known yet (string 4)") : sat_name(key)});
        if (stage_ == 2) {
            snprintf(b, sizeof b, "time mark found, strings from epoch %lld (mod 2 s)", static_cast<long long>(k_str_ % 2000));
            d.push_back({"String sync", b});
        }
        snprintf(b, sizeof b, "%d good, %d corrected, %d failed the Hamming check", n_ok_, n_corr_, frame_fail);
        d.push_back({"Strings", b});
        double t;
        if (have_time_ && time_at(k_ref_, &t))
            d.push_back({"Time", hhmmss(t) + " Moscow (UTC(SU) + 3 h), frame " + std::to_string(glo_frame_of(t)) + " string " +
                                     std::to_string(glo_string_of(t))});
        if (ctx->tr.glo_date)
            d.push_back({"Date", date_of(glo_day(ctx->tr.glo_n4, ctx->tr.glo_nt)) + " (N4 " + std::to_string(ctx->tr.glo_n4) + ", NT " +
                                     std::to_string(ctx->tr.glo_nt) + ")"});
        if (have_imm_) {
            snprintf(b, sizeof b, "tb %s Moscow (interval %d min), tau %+.3f us, gamma %+.2e", hhmmss(imm_.tb * 900.0).c_str(),
                     imm_.p1 == 0 ? 0 : imm_.p1 == 1 ? 30 : imm_.p1 == 2 ? 45 : 60, imm_.tau * 1e6, imm_.gamma);
            d.push_back({"Immediate data", b});
            snprintf(b, sizeof b, "%s, Bn %d, ln %d, accuracy %.1f m (FT %d), data age %d days", type_name(imm_.m), imm_.bn, imm_.ln,
                     glo_ft_m(imm_.ft), imm_.ft, imm_.en);
            d.push_back({"Satellite", b});
        }
        if (const GloShared* sh = ctx->find_state<GloShared>()) {
            if (sh->n4 > 0) {
                snprintf(b, sizeof b, "tau_c %+.1f ns, tau_GPS %+.1f ns", tau_c_ * 1e9, tau_gps_ * 1e9);
                d.push_back({"Time scales", b});
            }
            if (!sh->raw.empty()) {
                std::string s;
                for (const auto& [slot, a] : sh->raw) {
                    snprintf(b, sizeof b, "%sR%02d k%+d%s", s.empty() ? "" : " ", slot, glo_h_to_k(a.h), a.cn ? "" : " (off)");
                    s += b;
                }
                d.push_back({"Almanac", std::to_string(sh->raw.size()) + " slots: " + s});
            }
            if (sh->have14) {
                static const char* KP[4] = {"no leap second", "+1 s leap second", "not decided", "-1 s leap second"};
                d.push_back({"Leap second", std::string(KP[sh->s14.kp & 3]) + " at the end of the quarter (KP)"});
            }
        }
        return d;
    }

private:
    int8_t tm_[GLO_TIME_MARK_SYMBOLS] = {};
    int stage_ = 0;                       // 0: symbol phase unknown, 1: 10 ms symbols, 2: string sync
    // stage 0: the 10 ms phase by energy (the complex sum of each 10-epoch window: a
    // window on one symbol sums the most - the meander changes sign at least every 20 ms)
    std::complex<double> ring_[10] = {}, sum_ = 0;
    int64_t next_ = -1, fill_ = 0, n0_ = 0;
    double en_[10] = {};
    int64_t cnt_[10] = {};
    int cand_ = -1, hits_ = 0, ph10_ = -1;
    struct Hist {
        float re;
        bool good;
        int64_t k, locked_ms;
    };
    std::deque<Hist> hist_;
    // stage 1: 10 ms symbols (real parts, phase locked), the last few hundred
    struct Sym {
        float s;
        bool ok;
        int64_t k0;
    };
    std::deque<Sym> syms_;
    double sacc_ = 0;
    int sn_ = 0;
    bool sbad_ = false;
    int64_t sk0_ = -1;
    int64_t tm_cand_ = -1;                // a time mark not yet confirmed (its first epoch)
    // stage 2: the string in progress
    int64_t k_str_ = 0;                   // an epoch a string starts at (k_str_ + n 2000)
    float bit_acc_[GLO_STRING_BITS] = {}, tmc_[GLO_TIME_MARK_SYMBOLS] = {};
    int bit_n_[GLO_STRING_BITS] = {}, tmn_[GLO_TIME_MARK_SYMBOLS] = {};
    int tm_miss_ = 0;
    // time: epoch k_ref_ began at t_ref_ (Moscow seconds of day, the satellite's clock)
    bool have_time_ = false;
    bool borrowed_ = false;               // ... taken from another satellite (GloShared), until its own string 1
    int64_t k_ref_ = 0;
    double t_ref_ = 0;
    int m_bad_ = 0;
    int64_t k_last_ = -1;                 // the newest epoch (at about ctx->host_t)
    // a string 1 that moved the time kept: its offset and epoch, until the next agrees
    double pend_dt_ = 0;
    int64_t pend_k_ = -1;
    // strings 1-4 of the latest frames: the string, its frame's first epoch
    struct Part {
        bool ok = false;
        int64_t fse = 0;
        uint8_t s[85] = {};
    };
    Part part_[5];
    std::map<int64_t, int> frame_tb_;     // frame start epoch -> its string 2's tb
    GloImm imm_;
    bool have_imm_ = false;
    int nt_ = 0;                          // string 4's NT, and the epoch it came at
    int64_t nt_k_ = -1;
    double tau_c_ = 0, tau_gps_ = 0;
    // the almanac's first string waiting for its second
    Part alm1_;
    int alm1_m_ = 0;
    int64_t alm1_k_ = -1;
    int n_ok_ = 0, n_corr_ = 0;
    std::deque<uint8_t> ham_;             // the last 20 strings: 1 = failed at GLO_HAM_EBN0_DB or more
    int ham_pend_ = -1;                // ham_note: the latest string, until its time mark confirms it (-1 none)
    double tm_ebn0_ = -99;                // the time mark's string's soft_ebn0_db
    std::deque<double> ebn0_seen_;        // the last 40 strings' soft_ebn0_db (the self-test's view)

    // one epoch of the prompts (a gap: good false, p 0)
    void tick(int64_t k, cf p, bool ok, int64_t locked_ms) {
        const bool good = ok && locked_ms >= 20;
        k_last_ = k;
        if (stage_ == 0) {
            // kept until the symbol phase is known: the symbols are then rebuilt back to
            // the lock (a time mark meanwhile isn't lost - as LNAV's bits)
            hist_.push_back({p.real(), good, k, locked_ms});
            if (hist_.size() > 4000) hist_.pop_front();
            phase10(k, p, ok);
            if (stage_ == 1) replay();
            return;
        }
        if (stage_ == 1) {
            symbol(k, p.real(), good);
            return;
        }
        string_epoch(k, p.real(), good, locked_ms);
    }

    // the prompts kept in stage 0 through the symbols (and, once a time mark is
    // confirmed among them, the strings - wiped here: the receiver wiped none of them)
    void replay() {
        std::deque<Hist> h;
        h.swap(hist_);
        for (const Hist& e : h) {
            if (stage_ == 1) symbol(e.k, e.re, e.good);
            else if (stage_ == 2) string_epoch(e.k, wipe(e.k) < 0 ? -e.re : e.re, e.good, e.locked_ms);
        }
    }

    void phase10(int64_t k, cf p, bool ok) {
        if (!ok || k != next_) {   // (a gap or a weak epoch: the window starts over)
            for (auto& v : ring_) v = 0;
            sum_ = 0;
            fill_ = 0;
        }
        next_ = ok ? k + 1 : -1;
        if (!ok) return;
        const size_t r = static_cast<size_t>(k % 10);
        const std::complex<double> v(p.real(), p.imag());
        sum_ += v - ring_[r];
        ring_[r] = v;
        if (++fill_ >= 10) {
            const size_t ph = static_cast<size_t>((k + 1) % 10);   // a window ending at k began a symbol at this phase
            en_[ph] += std::norm(sum_);
            cnt_[ph]++;
        }
        // tested every 100 ms once 20 windows of each phase are in: a peak above its
        // neighbours, clearly over the mean - the same phase three times
        if (++n0_ % 100 != 0 || cnt_[0] < 20) return;
        int b = 0;
        double mean = 0, lo = 1e300, e[10];
        for (int i = 0; i < 10; i++) {
            e[i] = cnt_[i] ? en_[i] / static_cast<double>(cnt_[i]) : 0;
            if (e[i] > e[b]) b = i;
            mean += e[i] / 10;
            lo = std::min(lo, e[i]);
        }
        const bool peak = e[b] > e[(b + 1) % 10] && e[b] > e[(b + 9) % 10] && e[b] >= 1.15 * mean && lo <= 0.85 * e[b];
        if (!peak) hits_ = 0;
        else if (cand_ == b) hits_++;
        else {
            cand_ = b;
            hits_ = 1;
        }
        if (hits_ < 3) return;
        ph10_ = cand_;
        stage_ = 1;
        sk0_ = -1;
        syms_.clear();
    }

    void symbol(int64_t k, float re, bool good) {
        if (k % 10 == ph10_) {   // a symbol starts: a partial one before it is dropped
            sacc_ = 0;
            sn_ = 0;
            sbad_ = false;
            sk0_ = k;
        }
        if (sk0_ < 0 || k - sk0_ >= 10) return;
        sacc_ += re;
        sn_++;
        sbad_ = sbad_ || !good;
        if (sn_ < 10) return;
        if (!syms_.empty() && syms_.back().k0 + 10 != sk0_) syms_.clear();
        syms_.push_back({static_cast<float>(sacc_), !sbad_, sk0_});
        while (syms_.size() > 420) syms_.pop_front();
        sk0_ = -1;
        time_mark();
    }

    // the last 30 symbols against the time mark (either polarity: the Costas loop's
    // phase is open); confirmed by the string before it passing its Hamming check, or
    // by the next time mark exactly 2 s later
    void time_mark() {
        const size_t n = syms_.size();
        if (n < GLO_TIME_MARK_SYMBOLS) return;
        double corr = 0, norm = 0;
        for (int i = 0; i < GLO_TIME_MARK_SYMBOLS; i++) {
            const Sym& s = syms_[n - GLO_TIME_MARK_SYMBOLS + static_cast<size_t>(i)];
            if (!s.ok) return;
            corr += s.s * tm_[i];
            norm += std::fabs(s.s);
        }
        if (!(norm > 0) || std::fabs(corr) < 0.6 * norm) return;
        int mism = 0;
        for (int i = 0; i < GLO_TIME_MARK_SYMBOLS; i++)
            mism += (syms_[n - GLO_TIME_MARK_SYMBOLS + static_cast<size_t>(i)].s < 0) != ((corr < 0) != (tm_[i] < 0));
        if (mism > 3) return;   // (no data stream comes within 3 errors of it: (1,1) / (0,0) pairs never occur in data)
        const int64_t tk0 = syms_[n - GLO_TIME_MARK_SYMBOLS].k0;
        // the string before it: 170 data symbols
        bool decoded = false;
        uint8_t str[85];
        GloHam h = GloHam::ERASED;
        if (n >= GLO_STRING_SYMBOLS) {
            const size_t a = n - GLO_STRING_SYMBOLS;
            bool all = syms_[a].k0 + 1700 == tk0;
            float soft[GLO_DATA_SYMBOLS];
            for (int j = 0; j < GLO_DATA_SYMBOLS && all; j++) {
                const Sym& s = syms_[a + static_cast<size_t>(j)];
                all = s.ok;
                soft[j] = s.s;
            }
            if (all) {
                h = glo_string_decode(soft, str);
                decoded = h != GloHam::ERASED && glo_string_m(str) >= 1 && glo_string_m(str) <= 15;
                tm_ebn0_ = soft_ebn0_db(soft);
            }
        }
        if (!decoded && !(tm_cand_ >= 0 && tk0 == tm_cand_ + 2000)) {
            if (tm_cand_ < 0) {
                char b[128];
                snprintf(b, sizeof b, "%s: a time mark (%d of 30 symbols agree), confirmed by the next one", sat_name(key).c_str(),
                         GLO_TIME_MARK_SYMBOLS - mism);
                ctx->log.push_back(b);
            }
            tm_cand_ = tk0;
            return;
        }
        tm_cand_ = -1;
        const int64_t ks = tk0 + 300;   // the next string's first epoch
        if (have_time_ && ((ks - k_str_) % 2000 + 2000) % 2000 != 0) {
            // the strings moved against the time kept: the signal jumped (not by whole strings)
            int64_t d = ((ks - k_str_) % 2000 + 2000) % 2000;
            if (d > 1000) d -= 2000;
            // (the mark came d ms early on the receiver's clock: the signal's time at an epoch is d ms
            // LATER than kept - a jump of the transmit time by -d, the sign every other jump has;
            // samples lost read +)
            jump(static_cast<double>(-d) * 1e-3, "the time mark moved");
            have_time_ = false;
        }
        k_str_ = ks;
        stage_ = 2;
        tm_miss_ = 0;
        clear_string();
        ctx->log.push_back(sat_name(key) + ": time mark found (string sync)");
        if (decoded) {
            string_done(str, h, tk0 - 1700, tm_ebn0_, false);
            ham_commit();   // (aligned by the mark that found it)
        }
    }

    void clear_string() {
        std::fill(std::begin(bit_acc_), std::end(bit_acc_), 0.0f);
        std::fill(std::begin(bit_n_), std::end(bit_n_), 0);
        std::fill(std::begin(tmc_), std::end(tmc_), 0.0f);
        std::fill(std::begin(tmn_), std::end(tmn_), 0);
    }

    void lose_sync() {
        stage_ = 1;
        ph10_ = static_cast<int>(((k_str_ % 10) + 10) % 10);
        syms_.clear();
        sk0_ = -1;
        tm_cand_ = -1;
        ctx->log.push_back(sat_name(key) + ": string sync lost");
    }

    void string_epoch(int64_t k, float re, bool good, int64_t locked_ms) {
        const int64_t o = ((k - k_str_) % 2000 + 2000) % 2000;
        if (o == 0) clear_string();
        if (o < 1700) {
            const size_t j = static_cast<size_t>(o / 20);
            bit_acc_[j] += re;   // (wiped: both halves of a bit have its sign)
            bit_n_[j] += good;
        } else {
            const size_t i = static_cast<size_t>((o - 1700) / 10);
            tmc_[i] += re;
            tmn_[i] += good;
        }
        if (o == 1699) {
            // the data: soft relative bits -> the pairs glo_string_decode reads (s[2j] - s[2j+1])
            float soft[GLO_DATA_SYMBOLS];
            int weak = 0;
            for (int j = 0; j < GLO_STRING_BITS; j++) {
                const float v = bit_n_[j] >= 10 ? bit_acc_[j] : 0.0f;
                weak += bit_n_[j] < 10;
                soft[2 * j] = v / 2;
                soft[2 * j + 1] = -v / 2;
            }
            uint8_t str[85];
            const GloHam h = weak > 4 ? GloHam::ERASED : glo_string_decode(soft, str);
            string_done(str, h, k - 1699, soft_ebn0_db(soft), weak > 4);
        } else if (o == 1999) {
            // the time mark, wiped: one sign throughout (the carrier's polarity)
            double s = 0;
            for (float v : tmc_) s += v;
            int agree = 0, seen = 0;
            for (int i = 0; i < GLO_TIME_MARK_SYMBOLS; i++)
                if (tmn_[i] >= 5) {
                    seen++;
                    agree += (tmc_[i] < 0) == (s < 0);
                }
            if (seen >= 20 && agree < seen - 4) ham_pend_ = -1;   // (the string before it wasn't aligned)
            else ham_commit();
            if (seen >= 20 && agree < seen - 4 && locked_ms > 500) {
                if (++tm_miss_ >= 3) lose_sync();
            } else if (seen >= 20) {
                tm_miss_ = 0;
            }
        }
    }

    void jump(double dt, const std::string& why) {
        time_jumps++;
        last_jump_s = dt;
        char b[160];
        snprintf(b, sizeof b, "%s: transmit time jumped %+.3f s (%s)", sat_name(key).c_str(), dt, why.c_str());
        ctx->notes.push_back(b);
    }

    // GPS seconds since the GPS epoch of satellite time t (Moscow s of day) by the broadcast date
    double gps_abs(double t) const {
        const TimeRefs& tr = ctx->tr;
        if (!tr.glo_date) return NAN;
        int64_t day = glo_day(tr.glo_n4, tr.glo_nt);
        if (tr.glo_nt_tod >= 0 && t < tr.glo_nt_tod - 43200) day++;
        else if (tr.glo_nt_tod >= 0 && t > tr.glo_nt_tod + 43200) day--;
        return glo_day_gps_s(day, tr.leap) + t;
    }

    // a string's Hamming result counts once its alignment is confirmed - by the time mark after it
    // (o == 1999: agreeing) or the one that found it (time_mark). Strings cut out of a moved
    // stream (samples lost: a 20 ms cut of the real G1 capture failed 6 of 20 strings before the
    // time mark came back 8 s later, moved) fail without any fault of their coding
    // (a failure counts where its string was clear: GLO_HAM_EBN0_DB)
    void ham_note(bool failed, double ebn0) {
        ebn0_seen_.push_back(ebn0);
        if (ebn0_seen_.size() > 40) ebn0_seen_.pop_front();
        ham_pend_ = failed && ebn0 >= GLO_HAM_EBN0_DB ? 1 : 0;
    }
    void ham_commit() {
        if (ham_pend_ < 0) return;
        const bool failed = ham_pend_ == 1;
        ham_pend_ = -1;
        ham_.push_back(failed ? 1 : 0);
        while (ham_.size() > 20) ham_.pop_front();
        int bad = 0;
        for (uint8_t v : ham_) bad += v;
        // a string coded wrongly by a generator fails on a strong, locked signal (the
        // research's check 6): 6+ of 20 failing clear
        if (ham_.size() == 20 && bad >= 6)
            ctx->hints.push_back({"glo_ham", key, 1, sat_name(key) + ": " + std::to_string(bad) + " of its last 20 strings failed the Hamming check"});
    }

    // ebn0: the string's soft bits' (soft_ebn0_db); rx_erased: the receiver erased it (not counted)
    void string_done(const uint8_t* str, GloHam h, int64_t ks, double ebn0, bool rx_erased) {
        if (h == GloHam::ERASED) {
            frame_fail++;
            if (rx_erased) ham_pend_ = -1;
            else ham_note(true, ebn0);
            return;
        }
        const int m = glo_string_m(str);
        if (m < 1 || m > 15) {
            frame_fail++;
            ham_note(true, ebn0);
            return;
        }
        ham_note(false, ebn0);
        if (h == GloHam::OK) n_ok_++;
        else n_corr_++;
        frames++;
        if (!have_time_ && m != 1) borrow_time(m, ks);   // (string 1 brings its own)
        // the time: string m of a frame starts at its t_k + 2 (m - 1) s (4.3.2)
        if (have_time_) {
            double t;
            time_at(ks, &t);
            const int mp = glo_string_of(t + 0.5);
            if (mp != m) {
                // a string number the time doesn't expect: a wrong string, or the time is
                // wrong - twice in a row: the time goes (string 1 brings it back)
                if (++m_bad_ < 2) return;
                int d = 2 * (m - mp);
                if (d > 15) d -= 30;
                if (d < -15) d += 30;
                jump(d, "the string numbers moved");
                have_time_ = false;
                m_bad_ = 0;
            } else {
                m_bad_ = 0;
                t_ref_ = std::round(t);   // (strings start on even seconds)
                k_ref_ = ks;
                last_frame_t = ctx->host_t;
            }
        }
        const int64_t fse = ks - 2000 * (m - 1);
        if (m == 1) {
            // a string 1 out of range passed the Hamming check but holds no time (minutes
            // 60-63 would move it by an hour)
            if (!str1_time_ok(str)) return;
            GloImm g;
            glo_decode_imm(1, str, &g);
            if (have_time_) {
                double t;
                time_at(ks, &t);
                const double dt = wrap_day(g.tk - t);
                if (std::fabs(dt) > 0.0005) {
                    double te;
                    if (borrowed_) {
                        jump(dt, "its string 1 says the frame began " + hhmmss(g.tk) + ", not the other satellites' time");
                    } else if (pend_k_ >= 0 && std::fabs(wrap_day(dt - pend_dt_)) < 0.0005) {
                        jump(dt, "string 1 says the frame began " + hhmmss(g.tk) + ", twice");
                    } else if (others_time(ks, &te) && std::fabs(wrap_day(g.tk - te)) < OTHERS_TOL_S) {
                        jump(dt, "string 1 says the frame began " + hhmmss(g.tk) + ", as the other satellites' time");
                    } else {
                        // one string 1 against the time kept (three bit errors the Hamming
                        // code takes for one would move it by minutes or hours) and the
                        // others': the next, 30 s on, must say the same; the time isn't
                        // lent meanwhile
                        pend_dt_ = dt;
                        pend_k_ = ks;
                        char b[200];
                        snprintf(b, sizeof b, "%s: string 1 says the frame began %s, %+.3f s from the time kept - the next string 1 decides",
                                 sat_name(key).c_str(), hhmmss(g.tk).c_str(), dt);
                        ctx->log.push_back(b);
                        GloShared& sh = ctx->state<GloShared>();
                        if (sh.tod_key == key) sh.tod_host = -1;
                        return;
                    }
                }
            }
            pend_k_ = -1;
            borrowed_ = false;
            have_time_ = true;
            t_ref_ = g.tk;
            k_ref_ = ks;
            last_frame_t = ctx->host_t;
        }
        if (m <= 4) {
            Part& p = part_[m];
            p.ok = true;
            p.fse = fse;
            std::copy(str, str + 85, p.s);
            if (m == 2) {
                GloImm g;
                glo_decode_imm(2, str, &g);
                frame_tb_[fse] = g.tb;
                while (frame_tb_.size() > 8) frame_tb_.erase(frame_tb_.begin());
            }
            if (m == 4) {
                GloImm g;
                glo_decode_imm(4, str, &g);
                nt_ = g.nt;
                nt_k_ = ks;
                // the slot: the channel's satellite named (the receiver moves its outputs)
                if (g.n >= 1 && g.n <= 31 && key != sat_key(Sys::GLO, g.n)) {
                    ctx->log.push_back(sat_name(key) + " is " + sat_name(sat_key(Sys::GLO, g.n)) + " (string 4)");
                    key = sat_key(Sys::GLO, g.n);
                }
            }
            ephemeris();
        } else if (m == 5) {
            GloStr5 t;
            glo_decode_str5(str, &t);
            GloShared& sh = ctx->state<GloShared>();
            if (t.n4 >= 1 && t.na >= 1 && t.na <= 1461) {
                sh.na = t.na;
                sh.n4 = t.n4;
                sh.na_t = ctx->host_t;
                tau_c_ = t.tau_c;
                tau_gps_ = t.tau_gps;
                ctx->tr.glo_tau = true;
                ctx->tr.glo_tau_c = t.tau_c;
                ctx->tr.glo_tau_gps = t.tau_gps;
                for (auto it = sh.pending.begin(); it != sh.pending.end(); it = sh.pending.erase(it)) store_alm(it->second);
            }
        } else {
            almanac(m, str, ks);
        }
        date();
        double t;
        if (have_time_ && !borrowed_ && pend_k_ < 0 && time_at(k_last_, &t)) {
            GloShared& sh = ctx->state<GloShared>();
            sh.tod = t;
            sh.tod_host = ctx->host_t;
            sh.tod_key = key;
        }
    }

    // the time of day another satellite's own string 1 gave it (GloShared), at this
    // channel's epoch ks: its transmit time now, back to ks - within ~25 ms of this one's
    // (the transit times differ by that, the clocks by ~1 ms). Only from a string it decoded
    // within the last 3 s (a jump of the whole signal - a recording's loop seam - leaves no
    // satellite with a fresh one before its own string 1)
    bool others_time(int64_t ks, double* te) const {
        const GloShared* sh = ctx->find_state<GloShared>();
        if (!sh || sh->tod_host < 0 || sh->tod_key == key || ctx->host_t - sh->tod_host > 3 || k_last_ < ks) return false;
        *te = sh->tod + (ctx->host_t - sh->tod_host) - static_cast<double>(k_last_ - ks) * 1e-3;
        return true;
    }

    // a string m without the time: the even second nearest the others' time, if string m
    // starts there (4.3.2)
    void borrow_time(int m, int64_t ks) {
        double te;
        if (!others_time(ks, &te)) return;
        const GloShared* sh = ctx->find_state<GloShared>();
        const double ts = 2 * std::round(te / 2);
        if (std::fabs(ts - te) > OTHERS_TOL_S || glo_string_of(wrap_mod(ts, 86400.0) + 0.5) != m) return;
        have_time_ = true;
        borrowed_ = true;
        t_ref_ = wrap_mod(ts, 86400.0);
        k_ref_ = ks;
        m_bad_ = 0;
        last_frame_t = ctx->host_t;
        ctx->log.push_back(sat_name(key) + ": string " + std::to_string(m) + " at " + hhmmss(t_ref_) + " Moscow by " + sat_name(sh->tod_key) +
                           "'s time, until its own string 1");
    }

    // the date: NT of string 4 (the day it was sent) + N4 of string 5, once the time
    // of day of that string 4 is known (eph.cpp's sys_to_gpst: glo_nt_tod)
    void date() {
        const GloShared* sh = ctx->find_state<GloShared>();
        double t;
        if (!sh || sh->n4 < 1 || nt_ < 1 || nt_ > 1461 || !have_time_ || nt_k_ < 0 || !time_at(nt_k_, &t)) return;
        TimeRefs& tr = ctx->tr;
        tr.glo_date = true;
        tr.glo_n4 = sh->n4;
        tr.glo_nt = nt_;
        tr.glo_nt_tod = t;
    }

    void ephemeris() {
        for (int m = 1; m <= 4; m++)
            if (!part_[m].ok) return;
        // strings 1, 3, 4 from string 2's frame, or a frame of the same tb (the data are the
        // same within the tb interval except t_k - 4.3.2)
        const int64_t f2 = part_[2].fse;
        const int tb2 = frame_tb_.count(f2) ? frame_tb_.at(f2) : -1;
        for (int m : {1, 3, 4}) {
            const int64_t f = part_[m].fse;
            if (f == f2) continue;
            auto it = frame_tb_.find(f);
            if (it == frame_tb_.end() || it->second != tb2 || std::llabs(f - f2) > 3600000) return;
        }
        GloImm g;
        for (int m = 1; m <= 4; m++) glo_decode_imm(m, part_[m].s, &g);
        const double r = std::sqrt(g.x * g.x + g.y * g.y + g.z * g.z);
        if (g.tb < 1 || g.tb > 95 || r < 2.0e7 || r > 3.0e7) return;
        imm_ = g;
        have_imm_ = true;
        // the frame time against tb (4.4: the data refer to the middle of their P1-long
        // interval, sent within it): outside = data from another time
        const double half = std::max(1800.0, (g.p1 == 2 ? 45 : g.p1 == 3 ? 60 : 30) * 60.0) / 2 + 60;
        const double dtk = wrap_day(part_[1].fse == f2 ? g.tk - g.tb * 900.0 : 0.0);
        if (std::fabs(dtk) > half) {
            char b[160];
            snprintf(b, sizeof b, "%s: frame time %s is %.0f min from its ephemeris' tb %s - outside the data's interval",
                     sat_name(key).c_str(), hhmmss(g.tk).c_str(), dtk / 60, hhmmss(g.tb * 900.0).c_str());
            ctx->hints.push_back({"glo_tb", key, 1, b});
        }
        const GloShared* sh = ctx->find_state<GloShared>();
        Eph e = glo_imm_to_eph(g, key, prn, sh ? sh->n4 : 0);
        e.t_complete = ctx->host_t;
        auto it = ctx->eph.find(key);
        const std::string tbs = hhmmss(g.tb * 900.0).substr(0, 5);
        if (it != ctx->eph.end() && it->second.kind == Eph::Kind::GLO && it->second.iode == e.iode) {
            const Eph& o = it->second;
            const bool same = std::fabs(o.x - e.x) < 1 && std::fabs(o.y - e.y) < 1 && std::fabs(o.z - e.z) < 1 &&
                              std::fabs(o.vx - e.vx) < 1e-3 && std::fabs(o.vy - e.vy) < 1e-3 && std::fabs(o.vz - e.vz) < 1e-3 &&
                              std::fabs(o.tau - e.tau) < 1e-9 && std::fabs(o.gamma - e.gamma) < 1e-13;
            if (!same) {
                eph_mismatch++;
                ctx->notes.push_back(sat_name(key) + ": ephemeris changed without a new tb (" + tbs + ")");
            }
        } else {
            ctx->notes.push_back(sat_name(key) + (it == ctx->eph.end() ? ": ephemeris decoded (tb " : ": new ephemeris (tb ") + tbs +
                                 " Moscow" + (e.health ? ", UNHEALTHY)" : ")"));
            // every field (offline comparisons against what was sent)
            char b[600];
            snprintf(b, sizeof b,
                     "%s: ephemeris k %d tb %d x %.17g y %.17g z %.17g vx %.17g vy %.17g vz %.17g ax %.17g ay %.17g az %.17g "
                     "tau %.17g gamma %.17g dtau %.17g nt %d n %d m %d bn %d ln %d ft %d p1 %d p2 %d p3 %d p4 %d en %d",
                     sat_name(key).c_str(), prn, g.tb, g.x, g.y, g.z, g.vx, g.vy, g.vz, g.ax, g.ay, g.az, g.tau, g.gamma, g.dtau, g.nt,
                     g.n, g.m, g.bn, g.ln, g.ft, g.p1, g.p2, g.p3, g.p4, g.en);
            ctx->log.push_back(b);
        }
        ctx->eph[key] = e;
    }

    void almanac(int m, const uint8_t* str, int64_t ks) {
        // frame 5's strings 14 / 15 aren't almanac: they need the frame number (the time)
        double t = 0;
        const bool tk = have_time_ && time_at(ks, &t);
        if (m >= 14 && (!tk || glo_frame_of(t + 0.5) == 5)) {
            if (tk && m == 14) {
                GloShared& sh = ctx->state<GloShared>();
                glo_decode_str14_f5(str, &sh.s14);
                sh.have14 = true;
            }
            return;
        }
        if (m % 2 == 0) {
            std::copy(str, str + 85, alm1_.s);
            alm1_m_ = m;
            alm1_k_ = ks;
            return;
        }
        if (alm1_m_ != m - 1 || alm1_k_ + 2000 != ks) return;
        GloAlmSat a;
        glo_decode_alm(m - 1, alm1_.s, &a);
        glo_decode_alm(m, str, &a);
        alm1_m_ = 0;
        // (an empty slot: number 0, or no orbit)
        if (a.slot < 1 || a.slot > 24 || (a.lambda == 0 && a.di == 0 && a.dt == 0 && a.ecc == 0)) return;
        GloShared& sh = ctx->state<GloShared>();
        sh.raw[a.slot] = a;
        if (sh.n4 < 1) sh.pending[a.slot] = a;
        else store_alm(a);
    }

    void store_alm(const GloAlmSat& a) {
        const GloShared* sh = ctx->find_state<GloShared>();
        if (!sh) return;
        Eph e = glo_alm_to_eph(a, sh->na, sh->n4, ctx->tr.leap);
        e.t_complete = ctx->host_t;
        ctx->alm[e.key] = e;
    }
};

std::unique_ptr<NavDec> make(int key, NavCtx* ctx) { return std::make_unique<GloNav>(key, ctx); }
const NavReg reg_nav_glo(Sig::GLO_G1, make);

// ---- self-tests ----

// every field through its string and back, Hamming clean (values on the LSB grid: exact)
bool st_strings(std::string* why) {
    std::mt19937 rng(11);
    auto q = [&](int bits, double lsb, bool sgn) {
        const int64_t mx = (int64_t{1} << (sgn ? bits - 1 : bits)) - 1;
        std::uniform_int_distribution<int64_t> U(sgn ? -mx : 0, mx);
        return static_cast<double>(U(rng)) * lsb;
    };
    auto ri = [&](int hi) { return std::uniform_int_distribution<int>(0, hi)(rng); };
    for (int it = 0; it < 300; it++) {
        GloImm e;
        e.tk = ri(2879) * 30;
        e.p1 = ri(3);
        e.x = q(27, P2_11, true) * 1000;
        e.y = q(27, P2_11, true) * 1000;
        e.z = q(27, P2_11, true) * 1000;
        e.vx = q(24, P2_20, true) * 1000;
        e.vy = q(24, P2_20, true) * 1000;
        e.vz = q(24, P2_20, true) * 1000;
        e.ax = q(5, P2_30, true) * 1000;
        e.ay = q(5, P2_30, true) * 1000;
        e.az = q(5, P2_30, true) * 1000;
        e.bn = ri(7);
        e.p2 = ri(1);
        e.tb = ri(127);
        e.p3 = ri(1);
        e.gamma = q(11, P2_40, true);
        e.p = ri(3);
        e.ln = ri(1);
        e.tau = q(22, P2_30, true);
        e.dtau = q(5, P2_30, true);
        e.en = ri(31);
        e.p4 = ri(1);
        e.ft = ri(15);
        e.nt = ri(2047);
        e.n = ri(31);
        e.m = ri(3);
        GloImm d;
        for (int m = 1; m <= 4; m++) {
            uint8_t s[85], c[85];
            glo_encode_imm(m, e, s);
            std::copy(s, s + 85, c);
            if (glo_hamming_check(c) != GloHam::OK || glo_string_m(s) != m || s[0] != 0) {
                *why = "string " + std::to_string(m) + ": its Hamming bits / number";
                return false;
            }
            glo_decode_imm(m, s, &d);
        }
        const bool same = d.tk == e.tk && d.p1 == e.p1 && d.x == e.x && d.y == e.y && d.z == e.z && d.vx == e.vx && d.vy == e.vy &&
                          d.vz == e.vz && d.ax == e.ax && d.ay == e.ay && d.az == e.az && d.bn == e.bn && d.p2 == e.p2 && d.tb == e.tb &&
                          d.p3 == e.p3 && d.gamma == e.gamma && d.p == e.p && d.ln == e.ln && d.tau == e.tau && d.dtau == e.dtau &&
                          d.en == e.en && d.p4 == e.p4 && d.ft == e.ft && d.nt == e.nt && d.n == e.n && d.m == e.m;
        if (!same) {
            *why = "strings 1-4: a field didn't come back";
            return false;
        }
        GloStr5 t{ri(2047), q(32, P2_31, true), ri(31), q(22, P2_30, true), ri(1)}, t2;
        GloAlmSat a, a2;
        a.cn = ri(1);
        a.m = ri(3);
        a.slot = ri(31);
        a.tau = q(10, P2_18, true);
        a.lambda = q(21, P2_20, true);
        a.di = q(18, P2_20, true);
        a.ecc = q(15, P2_20, false);
        a.omega = q(16, P2_15, true);
        a.t_lambda = q(21, P2_5, false);
        a.dt = q(22, P2_9, true);
        a.dtdot = q(7, P2_14, true);
        a.h = ri(31);
        a.ln = ri(1);
        GloStr14 u{q(11, P2_10, true), q(10, P2_16, true), ri(3)}, u2;
        uint8_t s[85];
        glo_encode_str5(t, s);
        glo_decode_str5(s, &t2);
        glo_encode_alm(6, a, s);
        glo_decode_alm(6, s, &a2);
        glo_encode_alm(7, a, s);
        glo_decode_alm(7, s, &a2);
        glo_encode_str14_f5(u, s);
        glo_decode_str14_f5(s, &u2);
        if (t2.na != t.na || t2.tau_c != t.tau_c || t2.n4 != t.n4 || t2.tau_gps != t.tau_gps || t2.ln != t.ln || a2.cn != a.cn ||
            a2.m != a.m || a2.slot != a.slot || a2.tau != a.tau || a2.lambda != a.lambda || a2.di != a.di || a2.ecc != a.ecc ||
            a2.omega != a.omega || a2.t_lambda != a.t_lambda || a2.dt != a.dt || a2.dtdot != a.dtdot || a2.h != a.h || a2.ln != a.ln ||
            u2.b1 != u.b1 || u2.b2 != u.b2 || u2.kp != u.kp) {
            *why = "strings 5-15: a field didn't come back";
            return false;
        }
    }
    for (int k = -7; k <= 7; k++)
        if (glo_h_to_k(glo_k_to_h(k)) != k) {
            *why = "H_nA <-> k";
            return false;
        }
    // t_k out of range (minutes 60-63, hours 24-31) is no time
    GloImm e;
    e.tk = 86370;
    uint8_t s[85];
    glo_encode_imm(1, e, s);
    bool ok = str1_time_ok(s);
    put(s, 71, 6, 63);
    ok = ok && !str1_time_ok(s);
    glo_encode_imm(1, e, s);
    put(s, 76, 5, 24);
    if (!ok || str1_time_ok(s)) {
        *why = "string 1: the t_k range";
        return false;
    }
    return true;
}

// the almanac's Kepler form against the ICD's worked example A.3.2.3 (06.09.2001,
// N_A 615, t_i = 33300 s; its result is in the absolute frame - turned to PZ-90 by
// the true sidereal time S = S0 + w_E (t_i - 10800), the research's 4.)
bool st_almanac(std::string* why, double* err_km) {
    GloAlmSat a;
    a.slot = 1;
    a.h = 1;
    a.lambda = -0.189986229;
    a.t_lambda = 27122.09375;
    a.di = 0.011929512;
    a.dt = -2655.76171875;
    a.dtdot = 0.000549316;
    a.ecc = 0.001482010;
    a.omega = 0.440277100;
    const Eph e = glo_alm_to_eph(a, 615, 2, 13);
    const double tg = glo_day_gps_s(glo_day(2, 615), 13) + 33300;
    Vec3 p;
    double dt;
    sat_pos(e, tg - std::floor(tg / WEEK_S) * WEEK_S, &p, &dt);
    const double S = 6.02401539573 + 7.292115e-5 * (33300 - 10800);
    const double xa = 10947.021572e3, ya = 13078.978287e3, za = 18922.063362e3;
    const Vec3 ref{xa * std::cos(S) + ya * std::sin(S), -xa * std::sin(S) + ya * std::cos(S), za};
    *err_km = norm(p - ref) / 1000;
    if (!(*err_km < 10) || e.k != 1) {
        char b[96];
        snprintf(b, sizeof b, "almanac: %.1f km from the ICD's example", *err_km);
        *why = b;
        return false;
    }
    return true;
}

// the decoder on a simulated satellite: slot 7 on k +1, from mid-string at 30 dB-Hz
// (0 dB per epoch), either polarity - the time mark, the strings, the ephemeris,
// the time to the epoch, the date, the re-key, the almanac
bool st_decoder(std::string* why, int* strings) {
    NavCtx ctx;
    GloNav d(glo_fcn_key(1), &ctx);
    d.sig = Sig::GLO_G1;
    d.prn = 1;
    GloImm imm;
    imm.p1 = 1;
    imm.x = 1.2345678e7;   // (any values: quantised by the strings - `want` below)
    imm.y = -1.9876543e7;
    imm.z = 8.765432e6;
    imm.vx = 1234.567;
    imm.vy = -456.789;
    imm.vz = 2987.654;
    imm.ax = 2.79e-6;
    imm.ay = -1.86e-6;
    imm.az = 9.3e-7;
    imm.tb = 41;   // 10:15 Moscow
    imm.p2 = 1;
    imm.gamma = 1.8e-12;
    imm.tau = -1.2345e-4;
    imm.dtau = 2.8e-9;
    imm.ft = 3;
    imm.nt = 1025;
    imm.n = 7;
    GloStr5 s5{1025, 1.5e-8, 8, -2.8e-9, 0};
    GloStr14 s14{0.0123, 0.000456, 0};
    GloAlmSat alm[24];
    for (int s = 1; s <= 24; s++) {
        GloAlmSat& a = alm[s - 1];
        a.slot = s;
        a.lambda = -1 + 0.08 * s;
        a.t_lambda = 1000.0 * s;
        a.di = 0.01;
        a.ecc = 0.001;
        a.omega = 0.3;
        a.dt = -2655.75;
        a.h = glo_k_to_h(glo_slot_k(s));
    }
    // what the ephemeris must come back as: the strings' resolution
    GloImm want;
    for (int m = 1; m <= 4; m++) {
        uint8_t s[85];
        glo_encode_imm(m, imm, s);
        glo_decode_imm(m, s, &want);
    }
    std::mt19937 rng(5), rng2(7);
    std::normal_distribution<float> G(0, 1);
    const double tod0 = 37213.4;   // 10:20:13.4 Moscow: mid-string, frame 1
    const int64_t K = 80000;
    // the symbol (0 / 1) a satellite sends at time of day tod; the frame of 37260 s says
    // in its string 1 that it began at 37290 - one string 1 against the time kept, which
    // the next (37290 s) confirms
    struct Tx {
        int64_t si = -1;
        uint8_t sym[200];
    };
    auto symbol = [&](Tx& x, double tod) {
        const int64_t si = static_cast<int64_t>(std::floor(tod / 2 + 1e-9));
        if (si != x.si) {
            const double ts = 2.0 * static_cast<double>(si);
            GloImm im = imm;
            im.tk = static_cast<int>(ts - std::fmod(ts, 30.0));
            if (im.tk == 37260) im.tk = 37290;
            uint8_t str[85];
            glo_build_string(glo_frame_of(ts), glo_string_of(ts), im, s5, alm, s14, str);
            glo_string_stream(str, x.sym);
            x.si = si;
        }
        return x.sym[std::min(199, static_cast<int>((tod - 2.0 * static_cast<double>(si)) * 100 + 1e-6))];
    };
    // a second satellite, 20 ms further away, from 37235 to 37246 s - no string 1 in it (the
    // first one has its time from 37232 s on):
    // its time of day by the first one's (borrow_time; before the first one's lone string 1,
    // whose time isn't lent while it waits for the next)
    GloNav d2(glo_fcn_key(2), &ctx);
    d2.sig = Sig::GLO_G1;
    d2.prn = 2;
    const int64_t K2a = 21600, K2b = 32600;
    Tx tx, tx2;
    const float pol = -1;
    for (int64_t k = 0; k < K; k++) {
        ctx.host_t = static_cast<double>(k) * 1e-3;
        const double tod = tod0 + static_cast<double>(k) * 1e-3;
        cf p((symbol(tx, tod) ? -1.0f : 1.0f) * pol + G(rng), G(rng));
        if (d.wipe(k) < 0) p = -p;
        d.epoch(k, p, true, 1000 + k);
        if (k >= K2a && k < K2b) {
            cf p2((symbol(tx2, tod - 0.020) ? -1.0f : 1.0f) + G(rng2), G(rng2));
            if (d2.wipe(k) < 0) p2 = -p2;
            d2.epoch(k, p2, true, 1000 + k - K2a);
        }
    }
    double t2;
    if (!d2.time_at(K2b, &t2) || std::fabs(t2 - (tod0 + K2b * 1e-3 - 0.020)) > 1e-6 || d2.time_jumps) {
        *why = "decoder: the second satellite's time from the first's (" + std::to_string(d2.frames) + " strings)";
        return false;
    }
    *strings = d.frames;
    const int slot_key = sat_key(Sys::GLO, 7);
    auto it = ctx.eph.find(slot_key);
    if (d.key != slot_key || it == ctx.eph.end()) {
        *why = "decoder: no ephemeris under R07 (" + std::to_string(d.frames) + " strings)";
        return false;
    }
    const Eph& e = it->second;
    if (e.x != want.x || e.y != want.y || e.z != want.z || e.vx != want.vx || e.vy != want.vy || e.vz != want.vz || e.ax != want.ax ||
        e.ay != want.ay || e.az != want.az || e.tau != want.tau || e.gamma != want.gamma || e.dtau != want.dtau || e.tb != 41 * 900.0 ||
        e.k != 1 || e.nt != 1025 || e.health != 0 || e.ura != 3) {
        *why = "decoder: an ephemeris field differs";
        return false;
    }
    double t;
    if (!d.time_at(K, &t) || std::fabs(t - (tod0 + K * 1e-3)) > 1e-6) {
        *why = "decoder: time";
        return false;
    }
    if (!ctx.tr.glo_date || ctx.tr.glo_n4 != 8 || ctx.tr.glo_nt != 1025 || !ctx.tr.glo_tau || std::fabs(ctx.tr.glo_tau_c - s5.tau_c) > P2_31 ||
        std::fabs(ctx.tr.glo_tau_gps - s5.tau_gps) > P2_30) {
        *why = "decoder: the date / time scales";
        return false;
    }
    // frames 1 (from 10:20:13), 2, 3: slots 1-15 (those of frame 1 before its start missed)
    int alm_ok = 0;
    for (const auto& [k2, a] : ctx.alm) alm_ok += a.k == glo_slot_k(sat_num(k2));
    if (alm_ok < 10 || alm_ok != static_cast<int>(ctx.alm.size())) {
        *why = "decoder: " + std::to_string(alm_ok) + " almanac entries";
        return false;
    }
    if (d.frame_fail || d.time_jumps) {
        *why = "decoder: string failures / time jumps on a clean signal";
        return false;
    }
    return true;
}

// the Hamming sign (GLO_HAM_EBN0_DB): 50 s of one satellite's strings at Eb/N0 ebn0_db (C/N0 - 17 dB),
// every other string's check bits beta1 / beta2 wrong (a generator coding them wrongly) when bad, a
// 300 ms fade (the lock lost) in every other string when fades; out: strings decoded, failed, the
// glo_ham hints raised, the soft Eb/N0's median
void st_ham_run(double ebn0_db, bool bad, bool fades, uint32_t seed, int* ok, int* failed, int* hints, double* ebn0_med) {
    NavCtx ctx;
    GloNav d(glo_fcn_key(3), &ctx);
    d.sig = Sig::GLO_G1;
    d.prn = 3;
    GloImm imm;
    imm.p1 = 1;
    imm.x = 1.2e7;
    imm.y = -1.9e7;
    imm.z = 8.7e6;
    imm.tb = 41;
    imm.n = 7;
    imm.nt = 1025;
    GloStr5 s5{1025, 1.5e-8, 8, -2.8e-9, 0};
    GloStr14 s14{0.0123, 0.000456, 0};
    GloAlmSat alm[24];
    for (int i = 1; i <= 24; i++) {
        alm[i - 1].slot = i;
        alm[i - 1].h = glo_k_to_h(glo_slot_k(i));
    }
    std::mt19937 rng(seed);
    std::normal_distribution<float> G(0, 1);
    // per epoch: amplitude a, noise 1 -> a relative bit (20 epochs) at Eb/N0 = 10 a^2
    const float a = static_cast<float>(std::sqrt(std::pow(10.0, ebn0_db / 10) / 10));
    const double tod0 = 37213.4;
    int64_t si_last = -1;
    uint8_t sym[200];
    int64_t lock_k = 0;
    for (int64_t k = 0; k < 50000; k++) {
        ctx.host_t = static_cast<double>(k) * 1e-3;
        const double tod = tod0 + static_cast<double>(k) * 1e-3;
        const int64_t si = static_cast<int64_t>(std::floor(tod / 2 + 1e-9));
        if (si != si_last) {
            const double ts = 2.0 * static_cast<double>(si);
            GloImm im = imm;
            im.tk = static_cast<int>(ts - std::fmod(ts, 30.0));
            uint8_t str[85];
            glo_build_string(glo_frame_of(ts), glo_string_of(ts), im, s5, alm, s14, str);
            if (bad && si % 2 == 0) {
                str[84] ^= 1;
                str[83] ^= 1;
            }
            glo_string_stream(str, sym);
            si_last = si;
        }
        const uint8_t b = sym[std::min(199, static_cast<int>((tod - 2.0 * static_cast<double>(si)) * 100 + 1e-6))];
        const double in = tod - 2.0 * static_cast<double>(si);
        const bool fade = fades && si % 2 == 1 && in >= 0.5 && in < 0.8 && k > 20000;
        cf p((fade ? 0.0f : (b ? -a : a)) + G(rng), G(rng));
        if (fade) lock_k = k + 1;
        if (d.wipe(k) < 0) p = -p;
        d.epoch(k, p, !fade, fade ? 0 : 1000 + k - lock_k);
    }
    *ok = d.frames;
    *failed = d.frame_fail;
    *hints = 0;
    for (const auto& h : ctx.hints) *hints += h.check == "glo_ham";
    *ebn0_med = d.ham_ebn0_med();
}

bool st_ham(std::string* why, char* rep, size_t n) {
    int ok1, f1, h1, ok2, f2, h2, ok3, f3, h3, ok4, f4, h4;
    double e1, e2, e3, e4;
    st_ham_run(13, true, false, 11, &ok1, &f1, &h1, &e1);    // a wrongly coding transmitter at 30 dB-Hz: flagged
    st_ham_run(4, false, false, 12, &ok2, &f2, &h2, &e2);    // a weak satellite (21 dB-Hz): its failures are noise's
    st_ham_run(13, false, false, 13, &ok3, &f3, &h3, &e3);   // a clean one
    st_ham_run(13, false, true, 14, &ok4, &f4, &h4, &e4);    // a fading one: its strings erased, not wrong
    snprintf(rep, n,
             "Hamming sign: wrong check bits at 30 dB-Hz %d / %d failed, %d hints (Eb/N0 %.1f dB); 21 dB-Hz %d / %d failed, %d hints (%.1f dB); "
             "fades %d / %d, %d; clean %d / %d, %d",
             f1, ok1 + f1, h1, e1, f2, ok2 + f2, h2, e2, f4, ok4 + f4, h4, f3, ok3 + f3, h3);
    if (h1 == 0 || h2 != 0 || h3 != 0 || h4 != 0 || f2 < 6 || f4 < 6) {
        *why = std::string("decoder: ") + rep;
        return false;
    }
    return true;
}

bool selftest(std::string* why) {
    double km = 0;
    int n = 0;
    char hrep[320];
    if (!st_strings(why) || !st_almanac(why, &km) || !st_decoder(why, &n) || !st_ham(why, hrep, sizeof hrep)) return false;
    char b[720];
    snprintf(b, sizeof b,
             "strings 1-15 round trip (300 x), t_k range, almanac %.2f km from the ICD example, decoder: %d strings at 30 dB-Hz, ephemeris = sent, "
             "time (a lone wrong string 1 outvoted), date, R07, a second satellite timed by the first; %s",
             km, n, hrep);
    *why = b;
    return true;
}
const SelftestReg st_nav_glo("nav_glo", selftest);

}  // namespace nav_glo_impl
}  // namespace

}  // namespace gnss
