// BeiDou B1I D1 / D2 navigation messages (nav_d1d2.hpp): the field layouts
// (BDS-SIS-ICD-B1I-3.0 5.2.3 / 5.3.3, Figs. 5-8..5-18), the encoder of
// tools/gnss_gen.cpp, the ionosphere model, and the NavDec of Sig::BDS_B1I:
// bits (D1: 20 ms from the receiver's NH sync; D2: 2 ms, its phase from the
// symbols' energy and the preamble), maximum-likelihood soft decoding of every
// BCH(15,11) block, subframe sync, SOW / week, ephemeris (D1 subframes 1-3,
// D2 subframe 1 pages 1-10), almanac, ionosphere, BDT - UTC / GNSS.
// Field positions cross-checked by the research against RTKLIB 2.4.3 (BSD-2)
// rcvraw.c and the ICD's figure images; test vectors from real 2026-10-20
// ephemerides (the self-test below).

#include "nav_d1d2.hpp"
#include "codes_bds.hpp"
#include "fec.hpp"
#include "navdec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gnss {

namespace {
namespace nav_d1d2_impl {

using b1i::Alm;
using b1i::Ephem;
using b1i::GnssTime;
using b1i::Iono;
using b1i::Message;
using b1i::Utc;

constexpr uint8_t PRE[11] = {1, 1, 1, 0, 0, 0, 1, 0, 0, 1, 0};   // 5.2.4.1, modified Barker 11

// ---------------------------------------------------------------- fields
// every field of the messages: its width, sign, LSB and whether the LSB is in
// semicircles (the ICD's pi units: x PI = radians)
enum Fld : int {
    SATH1, AODC, URAI, WN, TOC, TGD1, TGD2, AL0, AL1, AL2, AL3, BE0, BE1, BE2, BE3, A2, A0, A1, AODE,
    DN, CUC, M0, E, CUS, CRC, CRS, SQRTA, TOE, I0, CIC, OMDOT, CIS, IDOT, OM0, OMEGA, NEPH,
    // an almanac page (Table 5-14); AMID = AmEpID (D1 SF4 p1-24, SF5 p1-6) or AmID (the expanded pages)
    ASQ = NEPH, AA1, AA0, AOM0, AE, ADI, ATOA, AOMDOT, AOMEGA, AM0, AMID,
    // BDT - GNSS (Tables 5-19..21) and BDT - UTC (Table 5-18)
    A0GPS, A1GPS, A0GAL, A1GAL, A0GLO, A1GLO, DTLS, DTLSF, WNLSF, A0UTC, A1UTC, DNLS, NF
};
struct FDef {
    int bits;
    bool sgn;
    double lsb;
    bool pi;
};
// clang-format off
constexpr FDef FD[NF] = {
    {1, false, 1, false},       {5, false, 1, false},       {4, false, 1, false},        {13, false, 1, false},      // SatH1 AODC URAI WN
    {17, false, 8, false},      {10, true, 1e-10, false},   {10, true, 1e-10, false},                               // toc TGD1 TGD2
    {8, true, 0x1p-30, false},  {8, true, 0x1p-27, false},  {8, true, 0x1p-24, false},   {8, true, 0x1p-24, false},  // alpha
    {8, true, 0x1p11, false},   {8, true, 0x1p14, false},   {8, true, 0x1p16, false},    {8, true, 0x1p16, false},   // beta
    {11, true, 0x1p-66, false}, {24, true, 0x1p-33, false}, {22, true, 0x1p-50, false},  {5, false, 1, false},       // a2 a0 a1 AODE
    {16, true, 0x1p-43, true},  {18, true, 0x1p-31, false}, {32, true, 0x1p-31, true},   {32, false, 0x1p-33, false}, // dn Cuc M0 e
    {18, true, 0x1p-31, false}, {18, true, 0x1p-6, false},  {18, true, 0x1p-6, false},   {32, false, 0x1p-19, false}, // Cus Crc Crs sqrtA
    {17, false, 8, false},      {32, true, 0x1p-31, true},  {18, true, 0x1p-31, false},  {24, true, 0x1p-43, true},  // toe i0 Cic OMEGAdot
    {18, true, 0x1p-31, false}, {14, true, 0x1p-43, true},  {32, true, 0x1p-31, true},   {32, true, 0x1p-31, true},  // Cis IDOT OMEGA0 omega
    {24, false, 0x1p-11, false}, {11, true, 0x1p-38, false}, {11, true, 0x1p-20, false}, {24, true, 0x1p-23, true},  // alm sqrtA a1 a0 OMEGA0
    {17, false, 0x1p-21, false}, {16, true, 0x1p-19, true},  {8, false, 4096, false},     {17, true, 0x1p-38, true},  // alm e di toa OMEGAdot
    {24, true, 0x1p-23, true},  {24, true, 0x1p-23, true},  {2, false, 1, false},                                    // alm omega M0 AmEpID / AmID
    {14, true, 1e-10, false},   {16, true, 1e-10, false},   {14, true, 1e-10, false},    {16, true, 1e-10, false},   // A0/A1 GPS, Gal
    {14, true, 1e-10, false},   {16, true, 1e-10, false},                                                         // A0/A1 GLO
    {8, true, 1, false},        {8, true, 1, false},        {8, false, 1, false},        {32, true, 0x1p-30, false}, // dtLS dtLSF WNLSF A0UTC
    {24, true, 0x1p-50, false}, {8, false, 1, false},                                                            // A1UTC DN
};
// clang-format on

// a field's piece in a subframe: unit = D1 subframe (1..3) / D2 subframe 1 page
// (1..10) / 0 (one page type); pos = ICD bit number (1..300); sh = where its LSB
// sits in the field (a field split over words or pages: MSB part first)
struct Pl {
    int unit, pos, len, f, sh;
};
// clang-format off
// D1 subframes 1-3 (Figs. 5-8..5-10; the research's 4.5-4.7)
constexpr Pl D1_EPH[] = {
    {1, 43, 1, SATH1, 0}, {1, 44, 5, AODC, 0}, {1, 49, 4, URAI, 0}, {1, 61, 13, WN, 0},
    {1, 74, 9, TOC, 8}, {1, 91, 8, TOC, 0}, {1, 99, 10, TGD1, 0}, {1, 109, 4, TGD2, 6}, {1, 121, 6, TGD2, 0},
    {1, 127, 8, AL0, 0}, {1, 135, 8, AL1, 0}, {1, 151, 8, AL2, 0}, {1, 159, 8, AL3, 0},
    {1, 167, 6, BE0, 2}, {1, 181, 2, BE0, 0}, {1, 183, 8, BE1, 0}, {1, 191, 8, BE2, 0}, {1, 199, 4, BE3, 4}, {1, 211, 4, BE3, 0},
    {1, 215, 11, A2, 0}, {1, 226, 7, A0, 17}, {1, 241, 17, A0, 0}, {1, 258, 5, A1, 17}, {1, 271, 17, A1, 0}, {1, 288, 5, AODE, 0},
    {2, 43, 10, DN, 6}, {2, 61, 6, DN, 0}, {2, 67, 16, CUC, 2}, {2, 91, 2, CUC, 0}, {2, 93, 20, M0, 12}, {2, 121, 12, M0, 0},
    {2, 133, 10, E, 22}, {2, 151, 22, E, 0}, {2, 181, 18, CUS, 0}, {2, 199, 4, CRC, 14}, {2, 211, 14, CRC, 0},
    {2, 225, 8, CRS, 10}, {2, 241, 10, CRS, 0}, {2, 251, 12, SQRTA, 20}, {2, 271, 20, SQRTA, 0}, {2, 291, 2, TOE, 15},
    {3, 43, 10, TOE, 5}, {3, 61, 5, TOE, 0}, {3, 66, 17, I0, 15}, {3, 91, 15, I0, 0}, {3, 106, 7, CIC, 11}, {3, 121, 11, CIC, 0},
    {3, 132, 11, OMDOT, 13}, {3, 151, 13, OMDOT, 0}, {3, 164, 9, CIS, 9}, {3, 181, 9, CIS, 0}, {3, 190, 13, IDOT, 1}, {3, 211, 1, IDOT, 0},
    {3, 212, 21, OM0, 11}, {3, 241, 11, OM0, 0}, {3, 252, 11, OMEGA, 21}, {3, 271, 21, OMEGA, 0},
};
// D2 subframe 1 pages 1-10 (Figs. 5-14-1..10; the research's 5.2): only words 1-5
constexpr Pl D2_EPH[] = {
    {1, 47, 1, SATH1, 0}, {1, 48, 5, AODC, 0}, {1, 61, 4, URAI, 0}, {1, 65, 13, WN, 0}, {1, 78, 5, TOC, 12}, {1, 91, 12, TOC, 0},
    {1, 103, 10, TGD1, 0}, {1, 121, 10, TGD2, 0},
    {2, 47, 6, AL0, 2}, {2, 61, 2, AL0, 0}, {2, 63, 8, AL1, 0}, {2, 71, 8, AL2, 0}, {2, 79, 4, AL3, 4}, {2, 91, 4, AL3, 0},
    {2, 95, 8, BE0, 0}, {2, 103, 8, BE1, 0}, {2, 111, 2, BE2, 6}, {2, 121, 6, BE2, 0}, {2, 127, 8, BE3, 0},
    {3, 101, 12, A0, 12}, {3, 121, 12, A0, 0}, {3, 133, 4, A1, 18},
    {4, 47, 6, A1, 12}, {4, 61, 12, A1, 0}, {4, 73, 10, A2, 1}, {4, 91, 1, A2, 0}, {4, 92, 5, AODE, 0}, {4, 97, 16, DN, 0},
    {4, 121, 14, CUC, 4},
    {5, 47, 4, CUC, 0}, {5, 51, 2, M0, 30}, {5, 61, 22, M0, 8}, {5, 91, 8, M0, 0}, {5, 99, 14, CUS, 4}, {5, 121, 4, CUS, 0},
    {5, 125, 10, E, 22},
    {6, 47, 6, E, 16}, {6, 61, 16, E, 0}, {6, 77, 6, SQRTA, 26}, {6, 91, 22, SQRTA, 4}, {6, 121, 4, SQRTA, 0}, {6, 125, 10, CIC, 8},
    {7, 47, 6, CIC, 2}, {7, 61, 2, CIC, 0}, {7, 63, 18, CIS, 0}, {7, 81, 2, TOE, 15}, {7, 91, 15, TOE, 0}, {7, 106, 7, I0, 25},
    {7, 121, 14, I0, 11},
    {8, 47, 6, I0, 5}, {8, 61, 5, I0, 0}, {8, 66, 17, CRC, 1}, {8, 91, 1, CRC, 0}, {8, 92, 18, CRS, 0}, {8, 110, 3, OMDOT, 21},
    {8, 121, 16, OMDOT, 5},
    {9, 47, 5, OMDOT, 0}, {9, 52, 1, OM0, 31}, {9, 61, 22, OM0, 9}, {9, 91, 9, OM0, 0}, {9, 100, 13, OMEGA, 19}, {9, 121, 14, OMEGA, 5},
    {10, 47, 5, OMEGA, 0}, {10, 52, 1, IDOT, 13}, {10, 61, 13, IDOT, 0},
};
// an almanac page (D1 SF4 p1-24, SF5 p1-6 / p11-23; D2 SF5 p37-60, p95-100 / p103-115: Fig. 5-11-1)
constexpr Pl ALM[] = {
    {0, 51, 2, ASQ, 22}, {0, 61, 22, ASQ, 0}, {0, 91, 11, AA1, 0}, {0, 102, 11, AA0, 0}, {0, 121, 22, AOM0, 2}, {0, 151, 2, AOM0, 0},
    {0, 153, 17, AE, 0}, {0, 170, 3, ADI, 13}, {0, 181, 13, ADI, 0}, {0, 194, 8, ATOA, 0}, {0, 202, 1, AOMDOT, 16}, {0, 211, 16, AOMDOT, 0},
    {0, 227, 6, AOMEGA, 18}, {0, 241, 18, AOMEGA, 0}, {0, 259, 4, AM0, 20}, {0, 271, 20, AM0, 0}, {0, 291, 2, AMID, 0},
};
// D1 SF5 page 9 / D2 SF5 page 101 (Fig. 5-11-4) and page 10 / 102 (Fig. 5-11-5)
constexpr Pl TGNSS[] = {
    {0, 97, 14, A0GPS, 0}, {0, 111, 2, A1GPS, 14}, {0, 121, 14, A1GPS, 0}, {0, 135, 8, A0GAL, 6}, {0, 151, 6, A0GAL, 0},
    {0, 157, 16, A1GAL, 0}, {0, 181, 14, A0GLO, 0}, {0, 195, 8, A1GLO, 8}, {0, 211, 8, A1GLO, 0},
};
constexpr Pl TUTC[] = {
    {0, 51, 2, DTLS, 6}, {0, 61, 6, DTLS, 0}, {0, 67, 8, DTLSF, 0}, {0, 75, 8, WNLSF, 0}, {0, 91, 22, A0UTC, 10}, {0, 121, 10, A0UTC, 0},
    {0, 131, 12, A1UTC, 12}, {0, 151, 12, A1UTC, 0}, {0, 163, 8, DNLS, 0},
};
// clang-format on

template <size_t N>
void put_fields(const Pl (&t)[N], int unit, const int64_t* v, uint8_t* L) {
    for (const Pl& p : t) {
        if (p.unit != unit) continue;
        const uint64_t raw = static_cast<uint64_t>(v[p.f]) & ((uint64_t{1} << FD[p.f].bits) - 1);
        bits_put(L, p.pos - 1, p.len, (raw >> p.sh) & ((uint64_t{1} << p.len) - 1));
    }
}
// raw fields of one unit OR'ed into v (unsigned, as sent); sext() after the last unit
template <size_t N>
void get_fields(const Pl (&t)[N], int unit, const uint8_t* L, uint64_t* v) {
    for (const Pl& p : t)
        if (p.unit == unit) v[p.f] |= bits_u(L, p.pos - 1, p.len) << p.sh;
}
int64_t sext(Fld f, uint64_t raw) {
    const int b = FD[f].bits;
    raw &= (uint64_t{1} << b) - 1;
    return FD[f].sgn && ((raw >> (b - 1)) & 1u) ? static_cast<int64_t>(raw) - (int64_t{1} << b) : static_cast<int64_t>(raw);
}
double phys(Fld f, int64_t v) { return static_cast<double>(v) * FD[f].lsb * (FD[f].pi ? PI : 1.0); }
int64_t raw_of(Fld f, double x) {
    const double q = x / (FD[f].lsb * (FD[f].pi ? PI : 1.0));
    const int b = FD[f].bits;
    const double lo = FD[f].sgn ? -std::ldexp(1.0, b - 1) : 0.0, hi = FD[f].sgn ? std::ldexp(1.0, b - 1) - 1 : std::ldexp(1.0, b) - 1;
    return static_cast<int64_t>(std::llround(std::clamp(std::isfinite(q) ? q : 0.0, lo, hi)));
}

void eph_raw(const Ephem& e, const Iono& io, int64_t* v) {
    v[SATH1] = e.sath1;
    v[AODC] = e.aodc;
    v[URAI] = e.urai;
    v[WN] = e.week & 0x1FFF;
    v[TOC] = raw_of(TOC, e.toc);
    v[TGD1] = raw_of(TGD1, e.tgd1);
    v[TGD2] = raw_of(TGD2, e.tgd2);
    for (int i = 0; i < 4; i++) {
        v[AL0 + i] = raw_of(static_cast<Fld>(AL0 + i), io.a[i]);
        v[BE0 + i] = raw_of(static_cast<Fld>(BE0 + i), io.b[i]);
    }
    v[A2] = raw_of(A2, e.a2);
    v[A0] = raw_of(A0, e.a0);
    v[A1] = raw_of(A1, e.a1);
    v[AODE] = e.aode;
    v[DN] = raw_of(DN, e.dn);
    v[CUC] = raw_of(CUC, e.cuc);
    v[M0] = raw_of(M0, e.m0);
    v[E] = raw_of(E, e.e);
    v[CUS] = raw_of(CUS, e.cus);
    v[CRC] = raw_of(CRC, e.crc);
    v[CRS] = raw_of(CRS, e.crs);
    v[SQRTA] = raw_of(SQRTA, e.sqrta);
    v[TOE] = raw_of(TOE, e.toe);
    v[I0] = raw_of(I0, e.i0);
    v[CIC] = raw_of(CIC, e.cic);
    v[OMDOT] = raw_of(OMDOT, e.omegadot);
    v[CIS] = raw_of(CIS, e.cis);
    v[IDOT] = raw_of(IDOT, e.idot);
    v[OM0] = raw_of(OM0, e.omega0);
    v[OMEGA] = raw_of(OMEGA, e.omega);
}
Ephem eph_of(const int64_t* v) {
    Ephem e;
    e.sath1 = static_cast<int>(v[SATH1]);
    e.aodc = static_cast<int>(v[AODC]);
    e.urai = static_cast<int>(v[URAI]);
    e.week = static_cast<int>(v[WN]);
    e.toc = phys(TOC, v[TOC]);
    e.tgd1 = phys(TGD1, v[TGD1]);
    e.tgd2 = phys(TGD2, v[TGD2]);
    e.a2 = phys(A2, v[A2]);
    e.a0 = phys(A0, v[A0]);
    e.a1 = phys(A1, v[A1]);
    e.aode = static_cast<int>(v[AODE]);
    e.dn = phys(DN, v[DN]);
    e.cuc = phys(CUC, v[CUC]);
    e.m0 = phys(M0, v[M0]);
    e.e = phys(E, v[E]);
    e.cus = phys(CUS, v[CUS]);
    e.crc = phys(CRC, v[CRC]);
    e.crs = phys(CRS, v[CRS]);
    e.sqrta = phys(SQRTA, v[SQRTA]);
    e.toe = phys(TOE, v[TOE]);
    e.i0 = phys(I0, v[I0]);
    e.cic = phys(CIC, v[CIC]);
    e.omegadot = phys(OMDOT, v[OMDOT]);
    e.cis = phys(CIS, v[CIS]);
    e.idot = phys(IDOT, v[IDOT]);
    e.omega0 = phys(OM0, v[OM0]);
    e.omega = phys(OMEGA, v[OMEGA]);
    return e;
}
Iono iono_of(const int64_t* v) {
    Iono io;
    io.ok = true;
    for (int i = 0; i < 4; i++) {
        io.a[i] = phys(static_cast<Fld>(AL0 + i), v[AL0 + i]);
        io.b[i] = phys(static_cast<Fld>(BE0 + i), v[BE0 + i]);
    }
    return io;
}
void alm_raw(const Alm& a, int amid, int64_t* v) {
    v[ASQ] = raw_of(ASQ, a.sqrta);
    v[AA1] = raw_of(AA1, a.a1);
    v[AA0] = raw_of(AA0, a.a0);
    v[AOM0] = raw_of(AOM0, a.omega0);
    v[AE] = raw_of(AE, a.e);
    v[ADI] = raw_of(ADI, a.di);
    v[ATOA] = raw_of(ATOA, a.toa);
    v[AOMDOT] = raw_of(AOMDOT, a.omegadot);
    v[AOMEGA] = raw_of(AOMEGA, a.omega);
    v[AM0] = raw_of(AM0, a.m0);
    v[AMID] = amid & 3;
}
Alm alm_of(const int64_t* v) {
    Alm a;
    a.sqrta = phys(ASQ, v[ASQ]);
    a.a1 = phys(AA1, v[AA1]);
    a.a0 = phys(AA0, v[AA0]);
    a.omega0 = phys(AOM0, v[AOM0]);
    a.e = phys(AE, v[AE]);
    a.di = phys(ADI, v[ADI]);
    a.toa = phys(ATOA, v[ATOA]);
    a.omegadot = phys(AOMDOT, v[AOMDOT]);
    a.omega = phys(AOMEGA, v[AOMEGA]);
    a.m0 = phys(AM0, v[AM0]);
    a.ok = a.sqrta > 0;
    return a;
}

// the information bits of words 2-10 from ICD position `start` on (the health
// lists, the ionosphere grid: fields packed back to back across the words)
std::vector<int> info_positions(int start) {
    std::vector<int> v;
    for (int k = 1; k < 10; k++)
        for (int j = 0; j < 22; j++)
            if (30 * k + j + 1 >= start) v.push_back(30 * k + j + 1);
    return v;
}
const std::vector<int>& info_from(int start) {
    (void)start;   // (every stream starts at 51)
    static const std::vector<int> v51 = info_positions(51);
    return v51;
}
void put_stream(uint8_t* L, int start, int* at, int nbits, uint64_t v) {
    const std::vector<int>& pos = info_from(start);
    for (int i = nbits - 1; i >= 0; i--, (*at)++)
        if (*at < static_cast<int>(pos.size())) L[pos[static_cast<size_t>(*at)] - 1] = static_cast<uint8_t>((v >> i) & 1u);
}
uint64_t get_stream(const uint8_t* L, int start, int* at, int nbits) {
    const std::vector<int>& pos = info_from(start);
    uint64_t v = 0;
    for (int i = 0; i < nbits; i++, (*at)++) v = (v << 1) | (*at < static_cast<int>(pos.size()) ? L[pos[static_cast<size_t>(*at)] - 1] : 0u);
    return v;
}

void put_header(uint8_t* L, int fraid, int sow) {
    for (int i = 0; i < 11; i++) L[i] = PRE[i];
    bits_put(L, 15, 3, static_cast<uint64_t>(fraid));
    bits_put(L, 18, 8, static_cast<uint64_t>(sow) >> 12);
    bits_put(L, 30, 12, static_cast<uint64_t>(sow) & 0xFFF);
}
void put_alm_page(const Message& m, int sv, int amid_field, uint8_t* L) {
    if (sv < 1 || sv > 63 || !m.alm[sv].ok) {
        bits_put(L, 290, 2, static_cast<uint64_t>(amid_field & 3));
        return;
    }
    int64_t v[NF] = {};
    alm_raw(m.alm[sv], amid_field, v);
    put_fields(ALM, 0, v, L);
}
// health of SV first .. first + n - 1 (9 bits each) from position 51, then extra bits
void put_health(const Message& m, int first, int n, uint8_t* L, int* at) {
    for (int i = 0; i < n; i++) {
        const int sv = first + i;
        put_stream(L, 51, at, 9, sv >= 1 && sv <= 63 ? static_cast<uint64_t>(m.health[sv] & 0x1FF) : 0u);
    }
}
void put_gnss(const GnssTime& g, uint8_t* L) {
    int64_t v[NF] = {};
    v[A0GPS] = raw_of(A0GPS, g.a0gps);
    v[A1GPS] = raw_of(A1GPS, g.a1gps);
    v[A0GAL] = raw_of(A0GAL, g.a0gal);
    v[A1GAL] = raw_of(A1GAL, g.a1gal);
    v[A0GLO] = raw_of(A0GLO, g.a0glo);
    v[A1GLO] = raw_of(A1GLO, g.a1glo);
    put_fields(TGNSS, 0, v, L);
}
void put_utc(const Utc& u, uint8_t* L) {
    int64_t v[NF] = {};
    v[DTLS] = u.dtls;
    v[DTLSF] = u.dtlsf;
    v[WNLSF] = u.wnlsf & 0xFF;
    v[A0UTC] = raw_of(A0UTC, u.a0);
    v[A1UTC] = raw_of(A1UTC, u.a1);
    v[DNLS] = u.dn;
    put_fields(TUTC, 0, v, L);
}
// SV ID of an expanded almanac page (Table 5-13 / 5-22): page 1..13 of the group; 0 = reserved
int expanded_sv(int amid, int pg) {
    if (amid < 1 || amid > 3 || pg < 1 || pg > 13 || (amid == 3 && pg > 7)) return 0;
    return 30 + 13 * (amid - 1) + pg;
}
// the expanded health page (D1 SF5 p24 / D2 p116): Hea31..43 of the group + AmID
void put_xhealth(const Message& m, int amid, uint8_t* L) {
    int at = 0;
    const int first = 31 + 13 * (amid - 1);
    for (int i = 0; i < 13; i++) {
        const int sv = first + i;
        put_stream(L, 51, &at, 9, amid == 3 && i >= 7 ? 0u : static_cast<uint64_t>(m.health[sv <= 63 ? sv : 0] & 0x1FF));
    }
    put_stream(L, 51, &at, 2, static_cast<uint64_t>(amid & 3));
}

// ---------------------------------------------------------------- soft decoding
// BCH(15,11) maximum-likelihood decoding: each block correlated with all 2048
// code words (soft > 0 = logic 0). A hard decision corrects one error and
// cannot see two; ML on the soft values is ~2 dB better and costs ~30 k
// multiply-adds a block (19 blocks a subframe: D2 1 M/s per GEO)
struct Bch {
    std::vector<float> cw;   // 2048 x 16 (+1 / -1, the 16th 0)
    Bch() : cw(2048 * 16, 0.0f) {
        for (unsigned m = 0; m < 2048; m++) {
            const uint16_t c = bds_bch_encode(static_cast<uint16_t>(m));
            for (int i = 0; i < 15; i++) cw[m * 16 + static_cast<unsigned>(i)] = ((c >> (14 - i)) & 1u) ? -1.0f : 1.0f;
        }
    }
    // the code word (bit 14 = the first sent) nearest the soft values; *changed:
    // it differs from their hard decisions (a correction)
    uint16_t decode(const float* s, bool* changed) const {
        float sv[16];
        uint16_t hard = 0;
        for (int i = 0; i < 15; i++) {
            sv[i] = s[i];
            hard = static_cast<uint16_t>((hard << 1) | (s[i] < 0 ? 1u : 0u));
        }
        sv[15] = 0;
        unsigned best = 0;
        float bm = -1e30f;
        for (unsigned m = 0; m < 2048; m++) {
            const float* c = &cw[m * 16];
            float acc = 0;
            for (int i = 0; i < 16; i++) acc += sv[i] * c[i];
            if (acc > bm) {
                bm = acc;
                best = m;
            }
        }
        const uint16_t out = bds_bch_encode(static_cast<uint16_t>(best));
        *changed = out != hard;
        return out;
    }
};
const Bch& bch() {
    static const Bch b;
    return b;
}

// 300 soft values (polarity applied) -> the layout; the blocks corrected, and
// whether word 1's block and word 2's two (FraID, SOW) needed none; *n15 = the
// blocks corrected in words 1-5 (D2 subframe 1 carries data in those only)
int decode_subframe(const float* s, uint8_t* L, bool* hdr_clean, int* n15 = nullptr) {
    const Bch& B = bch();
    int n = 0, n5 = 0;
    bool ch = false;
    for (int i = 0; i < 15; i++) L[i] = s[i] < 0 ? 1 : 0;
    uint16_t c = B.decode(s + 15, &ch);
    n += ch;
    n5 += ch;
    *hdr_clean = !ch;
    for (int i = 0; i < 15; i++) L[15 + i] = static_cast<uint8_t>((c >> (14 - i)) & 1u);
    for (int w = 1; w < 10; w++) {
        float b1[15], b2[15];
        for (int j = 0; j < 15; j++) {
            b1[j] = s[30 * w + 2 * j];
            b2[j] = s[30 * w + 2 * j + 1];
        }
        bool c1f = false, c2f = false;
        const uint16_t c1 = B.decode(b1, &c1f), c2 = B.decode(b2, &c2f);
        n += c1f + c2f;
        if (w < 5) n5 += c1f + c2f;
        if (w == 1) *hdr_clean = *hdr_clean && !c1f && !c2f;
        uint8_t* o = L + 30 * w;
        for (int j = 0; j < 11; j++) {
            o[j] = static_cast<uint8_t>((c1 >> (14 - j)) & 1u);
            o[11 + j] = static_cast<uint8_t>((c2 >> (14 - j)) & 1u);
        }
        for (int j = 0; j < 4; j++) {
            o[22 + j] = static_cast<uint8_t>((c1 >> (3 - j)) & 1u);
            o[26 + j] = static_cast<uint8_t>((c2 >> (3 - j)) & 1u);
        }
    }
    if (n15) *n15 = n5;
    return n;
}

int fraid_of(const uint8_t* L) { return static_cast<int>(bits_u(L, 15, 3)); }
int sow_of(const uint8_t* L) { return static_cast<int>((bits_u(L, 18, 8) << 12) | bits_u(L, 30, 12)); }

std::string join(const int64_t* v, int n) {
    std::string out;
    for (int i = 0; i < n; i++) out += (i ? "," : "") + std::to_string(v[i]);
    return out;
}

double wrap_pos(double t, double per) {
    t = std::fmod(t, per);
    return t < 0 ? t + per : t;
}

// ---------------------------------------------------------------- the decoder
constexpr int MAX_CORR_SYNC = 4;   // blocks corrected (of 19) a subframe may need to give the frame sync
constexpr int MAX_CORR = 7;        // ... to count once in sync
constexpr int MAX_CORR_W15 = 4;    // ... a D2 subframe 1 page, of the 9 blocks of words 1-5 (the rest is reserved)
constexpr int D2_SF1_BITS = 150;   // D2 subframe 1: only words 1-5 carry data, bits 151-300 are reserved (5.3.3.1, Fig. 5-14)
constexpr size_t KEEP_BITS = 660;

// ctx->eph is shared with the B1C decoder (B-CNAV1: the same satellites under the same
// keys, its own elements and TGD_B1Cp where D1 / D2 have TGD1 - 5.2.4.10): Eph::msg tells
// them apart - "changed without a new AODE" compares with the last D1 / D2 one, and a B1I
// channel starting after a band switch doesn't fix with B-CNAV1's (navdec.hpp, eph_claim)
bool same_eph(const Eph& a, const Eph& b) {
    return a.t_complete == b.t_complete && a.toe == b.toe && a.iode == b.iode && a.sqrta == b.sqrta && a.tgd == b.tgd;
}

class D1D2 : public NavDec {
public:
    D1D2(int key_, NavCtx* ctx_)
        : NavDec(key_, ctx_), geo_(bds_b1i_is_geo(sat_num(key_))), spb_(geo_ ? 2 : 20), st_(geo_ ? 2 : 1) {
        if (geo_) {
            st_[0].phase = 0;
            st_[1].phase = 1;
        }
        // an ephemeris under this key that D1 / D2 didn't give (B1C's, kept from
        // the L1 band - the aided search had it): this decoder's last one back
        // (pvt drops it when stale), else none until D1 / D2 gives one
        eph_claim(ctx, key, EphMsg::BDS_D1D2, "B1I");
    }

    void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) override {
        (void)ok;
        (void)locked_ms;
        if (geo_) energy(k, prompt);
        for (Stream& s : st_) feed(s, k, prompt.real(), false);
        last_k_ = k;
    }
    void gap(int64_t k) override {
        for (Stream& s : st_) feed(s, k, 0.0f, true);
        last_k_ = k;
        have_prev_ = false;
    }
    bool time_at(int64_t k, double* t) const override {
        if (!have_time_ || doubt_) return false;
        *t = tow_ref_ + static_cast<double>(k - k_ref_) / 1000.0;
        return true;
    }
    bool time_known() const override { return have_time_ && !doubt_; }
    int64_t ref_epoch() const override { return have_time_ ? k_ref_ : -1; }
    void drop_time() override {
        have_time_ = false;
        doubt_ = false;
        cand_ok_ = false;
        for (Stream& s : st_) s.sync = false;
    }
    int sym_phase() const override {
        if (!geo_) return st_[0].phase;
        return sym_ph_;
    }
    int sym_epochs() const override { return sym_phase() >= 0 ? spb_ : 1; }
    // D1: the NH code's chip 0 is a data bit's first epoch (ICD 5.2.1, Fig. 5-5)
    void secondary_sync(int64_t k0, int period) override {
        if (geo_) return;
        Stream& s = st_[0];
        const int ph = k0 >= 0 && period == spb_ ? static_cast<int>(k0 % spb_) : -1;
        if (ph != s.phase) {
            s = Stream{};
            s.phase = ph;
        }
    }
    int gps_week() const override {
        if (!have_time_ || week_ < 0) return -1;
        // the GPS week of time_at(ref_epoch()): GPST = BDT + 14 s
        return week_ + b1i::GPS_WEEK_OFF + (tow_ref_ + 14.0 >= WEEK_S ? 1 : 0);
    }
    const char* state() const override {
        if (ctx->eph.count(key)) return "ephemeris";
        if (have_time_) return "frame sync";
        if (sym_phase() >= 0) return "bit sync";
        return "tracking";
    }
    std::vector<std::pair<std::string, std::string>> details() const override {
        std::vector<std::pair<std::string, std::string>> d;
        d.push_back({"Message", geo_ ? "D2 (GEO), 500 bit/s" : "D1 (MEO / IGSO), 50 bit/s + NH code"});
        char b[160];
        if (have_time_) {
            snprintf(b, sizeof b, "BDT week %d, SOW %.1f s", week_, tow_ref_);
            d.push_back({"Time", week_ >= 0 ? b : b + std::string(" (week not yet)")});
        }
        if (sub_n_) {
            snprintf(b, sizeof b, "%.2f of 19 blocks per subframe (%d subframes)", static_cast<double>(corr_sum_) / sub_n_, sub_n_);
            d.push_back({"BCH corrections", b});
        }
        if (geo_) {
            int n = 0;
            for (int p = 1; p <= 10; p++) n += eph_have_[p];
            snprintf(b, sizeof b, "%d of 10", n);
            d.push_back({"Ephemeris pages", b});
        }
        if (alm_n_) d.push_back({"Almanac", std::to_string(alm_n_) + " satellites"});
        return d;
    }

private:
    struct Stream {
        int phase = -1;                // epochs k with k % spb == phase start a bit (-1: unknown)
        double acc = 0;
        int n = 0;
        bool bad = false;
        int64_t k0 = 0;                // the bit being summed: its first epoch
        std::deque<float> bits;        // soft bits (erased = 0)
        std::deque<int64_t> bk;        // each one's first epoch
        bool sync = false;
        size_t pos = 0;                // the next subframe's first bit
        int pol = 1;
        int fails = 0;
    };
    const bool geo_;
    const int spb_;                    // epochs per bit
    std::vector<Stream> st_;           // D1: one (its phase from the NH sync); D2: both phases until one syncs
    int64_t last_k_ = -1;
    // D2: the bit phase from the symbols' energy (the loops' sums), until a stream syncs
    int sym_ph_ = -1, e_cand_ = -1, e_hits_ = 0;
    double en_[2] = {0, 0};
    int en_n_[2] = {0, 0};
    cf prev_;
    bool have_prev_ = false;
    int64_t e_count_ = 0;
    // time
    bool have_time_ = false;
    int64_t k_ref_ = 0;
    double tow_ref_ = 0;
    bool cand_ok_ = false;             // a first time not yet confirmed (its header blocks were corrected)
    // a subframe off the running time with a corrected header (timing): the running time is no
    // longer trusted - out of the fix until a subframe fits it again or the next one says the same
    // step (then the step is the signal's)
    bool doubt_ = false;
    double doubt_dt_ = 0;
    int64_t cand_k_ = 0;
    double cand_t_ = 0;
    int week_ = -1;                    // BDT week of tow_ref_
    int corr_sum_ = 0, sub_n_ = 0;
    // the ephemeris: D1 subframes 1-3 / D2 subframe 1 pages 1-10 as decoded (layout, SOW)
    std::array<std::array<uint8_t, 300>, 11> eph_lay_{};
    std::array<int, 11> eph_sow_{};
    std::array<bool, 11> eph_have_{};
    // a slot's last copy that needed corrections (its content is used once a second copy agrees)
    std::map<int, std::array<uint8_t, 300>> pend_;
    // almanac collection
    int amepid_ = -1;                  // AmEpID of this satellite's almanac pages
    int wna_ = -1;                     // almanac week (mod 256)
    int alm_n_ = 0;

    void energy(int64_t k, cf p) {
        if (have_prev_ && k == last_k_ + 1) {
            const int h = static_cast<int>((k - 1) % 2);
            en_[h] += std::norm(p + prev_);
            en_n_[h]++;
        }
        prev_ = p;
        have_prev_ = true;
        // a stream in frame sync decides; else the phase whose 2 ms windows hold
        // clearly more energy (a bit edge inside a window cancels half the time)
        for (const Stream& s : st_)
            if (s.sync) {
                sym_ph_ = s.phase;
                return;
            }
        if (++e_count_ % 200 != 0 || en_n_[0] < 80 || en_n_[1] < 80) return;
        const double a = en_[0] / en_n_[0], b = en_[1] / en_n_[1];
        const int best = a > b ? 0 : 1;
        const bool clear = std::max(a, b) >= 1.3 * std::min(a, b);
        if (!clear) e_hits_ = 0;
        else if (best == e_cand_) e_hits_++;
        else {
            e_cand_ = best;
            e_hits_ = 1;
        }
        if (e_hits_ >= 2) sym_ph_ = e_cand_;
        en_[0] *= 0.5;
        en_[1] *= 0.5;
        en_n_[0] /= 2;
        en_n_[1] /= 2;
    }

    void feed(Stream& s, int64_t k, float v, bool erased) {
        if (s.phase < 0) return;
        const int pos = static_cast<int>(((k - s.phase) % spb_ + spb_) % spb_);
        if (pos == 0 || k != last_k_ + 1) {   // a new bit (or a hole: the bit is incomplete)
            s.acc = 0;
            s.n = 0;
            s.bad = pos != 0;
            s.k0 = k - pos;
        }
        s.acc += v;
        s.n++;
        s.bad = s.bad || erased;
        if (pos == spb_ - 1) {
            if (s.n == spb_) push_bit(s, s.bad ? 0.0f : static_cast<float>(s.acc), s.k0);
            s.n = 0;
        }
    }

    void push_bit(Stream& s, float v, int64_t k0) {
        if (!s.bk.empty() && s.bk.back() + spb_ != k0) {   // a gap in the bits: start over
            s.bits.clear();
            s.bk.clear();
            s.sync = false;
        }
        s.bits.push_back(v);
        s.bk.push_back(k0);
        while (s.bits.size() > KEEP_BITS) {
            s.bits.pop_front();
            s.bk.pop_front();
            if (s.pos > 0) s.pos--;
            else s.sync = false;
        }
        if (!s.sync) search(s);
        while (s.sync && s.bits.size() >= s.pos + 300) {
            const size_t at = s.pos;
            s.pos += 300;
            subframe(s, at);
        }
    }

    // a preamble (or its complement: the Costas loop's 180 deg) 300 bits back, and
    // that subframe decodes clean with a plausible FraID / SOW: frame sync
    void search(Stream& s) {
        if (s.bits.size() < 300) return;
        const size_t at = s.bits.size() - 300;
        int match = 0, inv = 0;
        for (int i = 0; i < 11; i++) {
            const int b = s.bits[at + static_cast<size_t>(i)] < 0 ? 1 : 0;
            match += b == PRE[i];
            inv += b != PRE[i];
        }
        if (match != 11 && inv != 11) return;
        const int pol = match == 11 ? 1 : -1;
        float soft[300];
        for (size_t i = 0; i < 300; i++) soft[i] = pol * s.bits[at + i];
        uint8_t L[300];
        bool hc = false;
        const int nc = decode_subframe(soft, L, &hc);
        if (nc > MAX_CORR_SYNC || !plausible(L)) return;
        s.sync = true;
        s.pos = at;
        s.pol = pol;
        s.fails = 0;
        // D2: this phase is the bit phase; the other stream stops
        if (geo_)
            for (Stream& o : st_)
                if (&o != &s) {
                    o = Stream{};
                    o.phase = -1;
                }
    }

    // frame sync lost: D1 searches again on its NH phase, D2 on both bit phases
    void lost(Stream& s) {
        s.sync = false;
        if (!geo_) return;
        sym_ph_ = -1;
        e_hits_ = 0;
        st_[0] = Stream{};
        st_[0].phase = 0;
        st_[1] = Stream{};
        st_[1].phase = 1;
    }

    bool plausible(const uint8_t* L) const {
        const int f = fraid_of(L), sow = sow_of(L);
        return f >= 1 && f <= 5 && sow < 604800 && sow % (geo_ ? 3 : 6) == 0;
    }

    void subframe(Stream& s, size_t at) {
        float soft[300];
        for (size_t i = 0; i < 300; i++) soft[i] = s.pol * s.bits[at + i];
        uint8_t L[300];
        bool hc = false;
        int n15 = 0;
        const int nc = decode_subframe(soft, L, &hc, &n15);
        int pre_err = 0;
        for (int i = 0; i < 11; i++) pre_err += L[i] != PRE[i];
        // a D2 subframe 1 page is judged on its words 1-5: errors in its reserved
        // half threw good pages away (a weak GEO's ephemeris ~1 dB later)
        const bool d2p = geo_ && fraid_of(L) == 1;
        if ((d2p ? n15 > MAX_CORR_W15 : nc > MAX_CORR) || pre_err > 2 || !plausible(L)) {
            frame_fail++;
            if (++s.fails >= 2) lost(s);
            return;
        }
        s.fails = 0;
        corr_sum_ += nc;
        sub_n_++;
        const int fraid = fraid_of(L), sow = sow_of(L);
        // the subframe's first bit: its epoch, and the time it was sent (D2: every
        // subframe carries its frame's SOW - subframe 1's -, 5.3.3.1 (2))
        const int64_t k_sf = s.bk[at];
        const double ts = wrap_pos(sow + (geo_ ? 0.6 * (fraid - 1) : 0.0), WEEK_S);
        if (!timing(ts, k_sf, hc)) {
            frame_fail++;
            return;
        }
        frames++;
        last_frame_t = ctx->host_t;
        if (geo_) d2_content(L, fraid, sow, (d2p ? n15 : nc) == 0);
        else d1_content(L, fraid, sow, nc == 0);
    }

    // the transmit time from a subframe: a first one only once its header blocks
    // needed no correction (or the next subframe agrees with it); later ones
    // against the running time - off by more than 0.5 ms with a clean header = a
    // jump of the signal's time (the spoofing checks), otherwise a bad subframe
    bool timing(double ts, int64_t k_sf, bool hdr_clean) {
        if (!have_time_) {
            if (!hdr_clean) {
                if (cand_ok_) {
                    const double pred = wrap_pos(cand_t_ + static_cast<double>(k_sf - cand_k_) / 1000.0, WEEK_S);
                    if (std::fabs(wrap_week(ts - pred)) < 0.0005) {
                        set_time(ts, k_sf);
                        return true;
                    }
                }
                cand_ok_ = true;
                cand_t_ = ts;
                cand_k_ = k_sf;
                return false;
            }
            set_time(ts, k_sf);
            return true;
        }
        const double run = tow_ref_ + static_cast<double>(k_sf - k_ref_) / 1000.0;
        const double dt = wrap_week(ts - wrap_pos(run, WEEK_S));
        if (std::fabs(dt) > 0.0005) {
            if (!hdr_clean && !(doubt_ && std::fabs(dt - doubt_dt_) < 0.0005)) {
                doubt_ = true;
                doubt_dt_ = dt;
                return false;
            }
            doubt_ = false;
            time_jumps++;
            last_jump_s = dt;
            char b[160];
            snprintf(b, sizeof b, "%s: transmit time jumped %+.3f s (subframe says SOW %.1f s)", sat_name(key).c_str(), dt, ts);
            ctx->notes.push_back(b);
        } else {
            doubt_ = false;   // (a subframe that fits)
            if (week_ >= 0 && run >= WEEK_S) week_ += static_cast<int>(run / WEEK_S);   // the week turned since the last subframe (SOW 0)
        }
        set_time(ts, k_sf);
        return true;
    }
    void set_time(double ts, int64_t k_sf) {
        have_time_ = true;
        cand_ok_ = false;
        tow_ref_ = ts;
        k_ref_ = k_sf;
    }

    // a slot's content (D1 SF1-3 / D2 SF1 page: its ephemeris; almanac pages ...)
    // is used from a subframe that needed no correction, or once two copies agree
    // (over the bits that carry data: a D2 subframe 1 page's first 150)
    bool confirmed(int slot, const uint8_t* L, bool clean, size_t bits = 300) {
        if (clean) {
            pend_.erase(slot);
            return true;
        }
        std::array<uint8_t, 300> a;
        std::copy(L, L + 300, a.begin());
        // (the header - SOW - differs between copies: compare from word 2's bit 13 on)
        auto it = pend_.find(slot);
        const bool same = it != pend_.end() && std::equal(a.begin() + 42, a.begin() + static_cast<long>(bits), it->second.begin() + 42);
        pend_[slot] = a;
        return same;
    }

    void d1_content(const uint8_t* L, int fraid, int sow, bool clean) {
        if (fraid <= 3) {
            if (!confirmed(fraid, L, clean)) return;
            std::copy(L, L + 300, eph_lay_[static_cast<size_t>(fraid)].begin());
            eph_sow_[static_cast<size_t>(fraid)] = sow;
            eph_have_[static_cast<size_t>(fraid)] = true;
            if (fraid == 1) {
                uint64_t v[NF] = {};
                get_fields(D1_EPH, 1, L, v);
                week_from(static_cast<int>(v[WN]), sow);
                iono_from(L, D1_EPH, 1);
            }
            assemble(3, D1_EPH);
            return;
        }
        const int pnum = static_cast<int>(bits_u(L, 43, 7));
        if (pnum < 1 || pnum > 24 || !confirmed(100 * fraid + pnum, L, clean)) return;
        if (fraid == 4) alm_page(L, pnum, false);
        else if (pnum <= 6) alm_page(L, 24 + pnum, false);
        else if (pnum == 7 || pnum == 8) health_page(L, pnum == 7 ? 1 : 20, pnum == 7 ? 19 : 11, pnum == 8);
        else if (pnum == 9) gnss_page(L);
        else if (pnum == 10) utc_page(L);
        else if (pnum <= 23) xalm_page(L, pnum - 10);
        else xhealth_page(L);
    }

    void d2_content(const uint8_t* L, int fraid, int sow, bool clean) {
        if (fraid == 1) {
            const int pnum = static_cast<int>(bits_u(L, 42, 4));
            if (pnum < 1 || pnum > 10 || !confirmed(pnum, L, clean, D2_SF1_BITS)) return;
            std::copy(L, L + 300, eph_lay_[static_cast<size_t>(pnum)].begin());
            eph_sow_[static_cast<size_t>(pnum)] = sow;
            eph_have_[static_cast<size_t>(pnum)] = true;
            if (pnum == 1) {
                uint64_t v[NF] = {};
                get_fields(D2_EPH, 1, L, v);
                week_from(static_cast<int>(v[WN]), sow);
            }
            if (pnum == 2) iono_from(L, D2_EPH, 2);
            assemble(10, D2_EPH);
            return;
        }
        if (fraid != 5) return;   // (subframes 2-4: integrity / differential data for the China region)
        const int pnum = static_cast<int>(bits_u(L, 43, 7));
        if (pnum < 1 || pnum > 120 || !confirmed(500 + pnum, L, clean)) return;
        if (pnum >= 37 && pnum <= 60) alm_page(L, pnum - 36, true);
        else if (pnum >= 95 && pnum <= 100) alm_page(L, pnum - 70, true);
        else if (pnum == 35 || pnum == 36) health_page(L, pnum == 35 ? 1 : 20, pnum == 35 ? 19 : 11, pnum == 36);
        else if (pnum == 101) gnss_page(L);
        else if (pnum == 102) utc_page(L);
        else if (pnum >= 103 && pnum <= 115) xalm_page(L, pnum - 102);
        else if (pnum == 116) xhealth_page(L);
    }

    // the week of a subframe 1 / page 1 (WN = its week of transmission)
    void week_from(int wn, int sow) {
        // the time reference is this subframe's (set just before): its week
        if (have_time_ && std::fabs(wrap_week(tow_ref_ - sow)) < 4) week_ = wn;
    }

    template <size_t N>
    void iono_from(const uint8_t* L, const Pl (&t)[N], int unit) {
        uint64_t v[NF] = {};
        get_fields(t, unit, L, v);
        int64_t s[NF] = {};
        for (int f = AL0; f <= BE3; f++) s[f] = sext(static_cast<Fld>(f), v[f]);
        b1i::State& st = ctx->state<b1i::State>();
        st.iono = iono_of(s);
        st.iono_t = ctx->host_t;
        st.iono_key = key;
    }

    // every unit of the ephemeris present and of one issue: within one BDT hour
    // (the ephemeris is updated at the start of each hour, 5.2.4.12), toc = toe
    template <size_t N>
    void assemble(int units, const Pl (&t)[N]) {
        int hour = -1;
        for (int u = 1; u <= units; u++) {
            if (!eph_have_[static_cast<size_t>(u)]) return;
            const int h = eph_sow_[static_cast<size_t>(u)] / 3600;
            if (hour < 0) hour = h;
            else if (h != hour) return;
        }
        uint64_t v[NF] = {};
        for (int u = 1; u <= units; u++) get_fields(t, u, eph_lay_[static_cast<size_t>(u)].data(), v);
        int64_t s[NF] = {};
        for (int f = 0; f < NEPH; f++) s[f] = sext(static_cast<Fld>(f), v[f]);
        if (s[TOC] != s[TOE] || s[SQRTA] == 0) return;   // (a mixed pair: RTKLIB's test too)
        const Ephem e = eph_of(s);
        Eph ne = b1i::to_eph(e, key, geo_);
        // (the ionosphere's fields: D1 subframe 1 / D2 page 2 - in the units above)
        if (geo_) {
            uint64_t vi[NF] = {};
            get_fields(D2_EPH, 2, eph_lay_[2].data(), vi);
            for (int f = AL0; f <= BE3; f++) s[f] = sext(static_cast<Fld>(f), vi[f]);
        }
        ne.t_complete = ctx->host_t;
        // (like with like: this message's last ephemeris, not B-CNAV1's - eph_last)
        Eph* o = eph_last(ctx, key, EphMsg::BDS_D1D2);
        const bool have = o != nullptr;
        if (have && o->toe == ne.toe && o->iode == ne.iode) {
            const bool same = o->sqrta == ne.sqrta && o->m0 == ne.m0 && o->omega0 == ne.omega0 && o->af0 == ne.af0 && o->e == ne.e &&
                              o->i0 == ne.i0 && o->omega == ne.omega;
            if (same) {
                o->t_complete = ne.t_complete;
                eph_store(ctx, *o);
                return;
            }
        }
        // (a new / changed one only: the plugin's log tail stays readable)
        ctx->log.push_back(sat_name(key) + ": ephemeris fields " + join(s, NEPH));
        if (have && o->toe == ne.toe && o->iode == ne.iode) {
            eph_mismatch++;
            ctx->notes.push_back(sat_name(key) + ": ephemeris changed without a new toe / AODE (toe " +
                                 std::to_string(static_cast<int>(ne.toe)) + ")");
        } else {
            char b[160];
            snprintf(b, sizeof b, "%s: %s (AODE %d, toe %.0f s, BDT week %d)", sat_name(key).c_str(),
                     have ? "new ephemeris" : "ephemeris decoded", ne.iode, ne.toe, ne.week);
            ctx->notes.push_back(b);
        }
        eph_store(ctx, ne);
    }

    void alm_page(const uint8_t* L, int sv, bool d2) {
        (void)d2;
        uint64_t v[NF] = {};
        get_fields(ALM, 0, L, v);
        int64_t s[NF] = {};
        for (int f = ASQ; f <= AMID; f++) s[f] = sext(static_cast<Fld>(f), v[f]);
        amepid_ = static_cast<int>(s[AMID]);
        store_alm(s, sv);
    }
    void xalm_page(const uint8_t* L, int pg) {
        uint64_t v[NF] = {};
        get_fields(ALM, 0, L, v);
        int64_t s[NF] = {};
        for (int f = ASQ; f <= AMID; f++) s[f] = sext(static_cast<Fld>(f), v[f]);
        // (only with AmEpID = 11 from this satellite's own pages - Table 5-13)
        const int sv = amepid_ == 3 ? expanded_sv(static_cast<int>(s[AMID]), pg) : 0;
        if (sv) store_alm(s, sv);
    }
    void store_alm(const int64_t* s, int sv) {
        const Alm a = alm_of(s);
        if (!a.ok || sv < 1 || sv > 63) return;
        const int k = sat_key(Sys::BDS, sv);
        const int wk = week_ >= 0 && wna_ >= 0 ? week_ - (((week_ & 0xFF) - wna_ + 256) & 0xFF) : -1;
        Eph e = b1i::alm_to_eph(a, k, bds_b1i_is_geo(sv), wk);
        e.t_complete = ctx->host_t;
        auto it = ctx->alm.find(k);
        if (it == ctx->alm.end()) alm_n_++;
        else e.health = it->second.health;
        if (it == ctx->alm.end() || it->second.toe != e.toe) {
            char b[160];
            snprintf(b, sizeof b, "%s: almanac of %s (toa %.0f s, sqrt(A) %.3f, e %.5f, i %.3f deg)", sat_name(key).c_str(),
                     sat_name(k).c_str(), e.toe, e.sqrta, e.e, e.i0 * 180 / PI);
            ctx->log.push_back(b);
        }
        ctx->alm[k] = e;
    }
    void health_page(const uint8_t* L, int first, int n, bool with_toa) {
        int at = 0;
        for (int i = 0; i < n; i++) {
            const int hea = static_cast<int>(get_stream(L, 51, &at, 9));
            auto it = ctx->alm.find(sat_key(Sys::BDS, first + i));
            if (it != ctx->alm.end()) it->second.health = hea;
        }
        if (with_toa) wna_ = static_cast<int>(get_stream(L, 51, &at, 8));
    }
    void xhealth_page(const uint8_t* L) {
        int at = 0;
        int hea[13];
        for (int& h : hea) h = static_cast<int>(get_stream(L, 51, &at, 9));
        const int amid = static_cast<int>(get_stream(L, 51, &at, 2));
        if (amepid_ != 3 || amid < 1) return;
        for (int i = 0; i < 13; i++) {
            const int sv = expanded_sv(amid, i + 1);
            auto it = sv ? ctx->alm.find(sat_key(Sys::BDS, sv)) : ctx->alm.end();
            if (it != ctx->alm.end()) it->second.health = hea[i];
        }
    }
    void gnss_page(const uint8_t* L) {
        uint64_t v[NF] = {};
        get_fields(TGNSS, 0, L, v);
        const double a0 = phys(A0GPS, sext(A0GPS, v[A0GPS])), a1 = phys(A1GPS, sext(A1GPS, v[A1GPS]));
        // ("not broadcast temporarily", 5.2.4.19: zero - the fix's inter-system bias absorbs it)
        if (a0 == 0 && a1 == 0) return;
        if (!ctx->tr.bdgp || ctx->tr.bdgp_a0 != a0) {
            char b[120];
            snprintf(b, sizeof b, "%s: BDT - GPST = -14 s %+.1f ns (A1 %+.2f ns/s)", sat_name(key).c_str(), a0 * 1e9, a1 * 1e9);
            ctx->notes.push_back(b);
        }
        ctx->tr.bdgp = true;
        ctx->tr.bdgp_a0 = a0;
        ctx->tr.bdgp_a1 = a1;
    }
    void utc_page(const uint8_t* L) {
        uint64_t v[NF] = {};
        get_fields(TUTC, 0, L, v);
        const int dtls = static_cast<int>(sext(DTLS, v[DTLS]));
        // GPS - UTC = (BDT - UTC) + 14 s; a GPS satellite's own page 18 says the same
        if (dtls < 0 || dtls > 60) return;
        if (!ctx->tr.leap_known || ctx->tr.leap != dtls + 14) {
            char b[160];
            snprintf(b, sizeof b, "%s: BDT - UTC %d s (GPS - UTC %d s), leap second week %d (mod 256) day %d -> %d s, A0 %.1f ns",
                     sat_name(key).c_str(), dtls, dtls + 14, static_cast<int>(v[WNLSF]), static_cast<int>(v[DNLS]),
                     static_cast<int>(sext(DTLSF, v[DTLSF])), phys(A0UTC, sext(A0UTC, v[A0UTC])) * 1e9);
            ctx->notes.push_back(b);
        }
        note_leap(ctx->tr, dtls + 14, key, 2);
    }
};

std::unique_ptr<NavDec> make_d1d2(int key, NavCtx* ctx) { return std::make_unique<D1D2>(key, ctx); }
const NavReg reg_nav_d1d2(Sig::BDS_B1I, make_d1d2);

// ---------------------------------------------------------------- self-test
// The research's test vectors (.tmp/gnss_research/beidou_b1i/b1i_nav_testvectors.txt:
// subframes built from the IGS broadcast ephemerides of 2026-10-20 by the
// research's ICD script, checked by its verifier against RTKLIB's offsets):
// the bits sent decode to the layout, the fields to the integers listed, and
// the encoder re-makes the bits from them; ML soft decoding corrects any one
// error per block; the ionosphere model against a hand evaluation
struct Vec {
    const char* what;
    int unit;   // D1: subframe; D2: page
    bool d2;
    const char* sent;
    const char* layout;
};
// clang-format off
constexpr Vec VECS[] = {
    {"C19 D1 SF1", 1, false, "E2404A7482B84AD1846EA9DB5101496A2005B2BB8901A0AFDD59A8900489DCB7DEFAEEC0BE6", "E2404A753C012E321E9534D805D129741005ABF4144343E81FD6B40042A1ADBCFFDBF1AA1DA"},
    {"C19 D1 SF2", 2, false, "E2408A7C86B8EDB656BAC54A7538EE282A24146DADB00116A0CFD7D7F6509846ADC09D49080", "E2408A7D3D892BD47F7241DA30F4FA6740040CDDACD00072B05DCCEFFE0CA1E94531441E480"},
    {"C19 D1 SF3", 3, false, "E240CA40C6EAD70014332C8448AA8555576FA762020B20B9B9186527A4E5FCEA4E3EA8E5EEF", "E240CA413F2A34C01432B5017A8083017FF7A6A2600D43B82A9262E332CBEF3D16CFD982EFB"},
    {"C01 D2 p1", 1, true, "E2404A7483A81B85D18462080E515C008A22A80000000000000000000000000000000000000", "E2404A753C041E4221E96811802D2E0B4003C00000000000000000000000000000000000000"},
    {"C01 D2 p2", 2, true, "E2404A7586A83B2554428DCDD4C0C446AAA8D00000000000000000000000000000000000000", "E2404A753CC81D4007F415D443E88A1FF401180000000000000000000000000000000000000"},
    {"C01 D2 p3", 3, true, "E2404A7487A8ACB00000001555565A28A220200000000000000000000000000000000000000", "E2404A753D8C0B90000000000FFE3C6D4000800000000000000000000000000000000000000"},
    {"C01 D2 p4", 4, true, "E2404A7592AA01C40020B054086E4B562A899C0000000000000000000000000000000000000", "E2404A753E500260130022413E0A3917BC016C0000000000000000000000000000000000000"},
    {"C01 D2 p5", 5, true, "E2404A7493EED703EDA48B7CB87AB88C0001F40000000000000000000000000000000000000", "E2404A753F16B4C7B2D918F73E4CE4A00401BC0000000000000000000000000000000000000"},
    {"C01 D2 p6", 6, true, "E2404A7596AEE3B5056B9322F7D00374AAA9BC0000000000000000000000000000000000000", "E2404A753FD8A7501F9C8AAEC0FC114FFC01EC0000000000000000000000000000000000000"},
    {"C01 D2 p7", 7, true, "E2404A749D14240A0514192220298F8C0829F40000000000000000000000000000000000000", "E2404A75409D808C001B12AA3001B3A26401BC0000000000000000000000000000000000000"},
    {"C01 D2 p8", 8, true, "E2404A75C801D731D041BD74773D47EAE82B500000000000000000000000000000000000000", "E2404A75416075D202E4B3E2B6F71BFE7102380000000000000000000000000000000000000"},
    {"C01 D2 p9", 9, true, "E2404A74C9535FA0133CAB609EC40A960082380000000000000000000000000000000000000", "E2404A7542277FC05A2B38E5C06A30908C02C80000000000000000000000000000000000000"},
    {"C01 D2 p10", 10, true, "E2404A75CC022E4002228800000000000000000000000000000000000000000000000000000", "E2404A7542E80CA056001000000000000000000000000000000000000000000000000000000"},
};
// the ints the vectors were made from (b1i_nav_testvectors.txt); C19 and C01, ionosphere 4, 1, -3, 5 / 16, -6, 7, -3
constexpr int64_t C19_INTS[NEPH] = {0, 1, 2, 1085, 21600, 93, 93, 4, 1, -3, 5, 16, -6, 7, -3, 0, -8037511, -1835, 1,
                                    9361, -2267, -1559280012, 5102285, 7340, 19695, -1401, 2769621113LL, 21600,
                                    677708533, 11, -19181, 119, 341, 387553145, -390149097};
constexpr int64_t C01_INTS[NEPH] = {0, 1, 2, 1085, 21600, 45, 45, 4, 1, -3, 5, 16, -6, 7, -3, 0, -6444, 19, 1,
                                    15882, 24314, -557095716, 4850169, -6966, 5925, 22238, 3404468164LL, 21600,
                                    54839524, -157, -12741, 27, 172, -2100209362, 55870560};
// clang-format on
void hex_bits(const char* h, uint8_t* b300) {
    for (int i = 0; i < 75; i++) {
        const char c = h[i];
        const int v = c <= '9' ? c - '0' : c - 'A' + 10;
        for (int j = 0; j < 4; j++) b300[4 * i + j] = static_cast<uint8_t>((v >> (3 - j)) & 1);
    }
}

bool selftest(std::string* why) {
    char b[200];
    uint64_t v19[NF] = {}, v01[NF] = {};
    for (const Vec& t : VECS) {
        uint8_t sent[300], lay[300], dec[300], hard[300];
        hex_bits(t.sent, sent);
        hex_bits(t.layout, lay);
        float soft[300];
        for (int i = 0; i < 300; i++) soft[i] = sent[i] ? -1.0f : 1.0f;
        bool hc = false;
        const int nc = decode_subframe(soft, dec, &hc);
        // fec.hpp's hard decoder must agree with it on clean bits
        bds_subframe_decode(sent, hard);
        if (nc != 0 || !std::equal(dec, dec + 300, lay) || !std::equal(hard, hard + 300, lay)) {
            *why = std::string(t.what) + ": the bits sent don't decode to the layout";
            return false;
        }
        if (t.d2) get_fields(D2_EPH, t.unit, lay, v01);
        else get_fields(D1_EPH, t.unit, lay, v19);
        // one error per block, each block at another bit: still the layout (ML), and
        // the same soft values with every 7th bit weak and flipped
        for (int e = 0; e < 15; e++) {
            float s2[300];
            std::copy(soft, soft + 300, s2);
            s2[15 + e] = -s2[15 + e];
            for (int w = 1; w < 10; w++) s2[30 * w + 2 * ((e + w) % 15) + (w & 1)] *= -1;
            uint8_t d2[300];
            decode_subframe(s2, d2, &hc);
            if (!std::equal(d2 + 11, d2 + 300, lay + 11)) {
                *why = std::string(t.what) + ": a single error per block not corrected";
                return false;
            }
        }
        // a correction in word 8 counts in the total, not in words 1-5's
        float s3[300];
        std::copy(soft, soft + 300, s3);
        s3[30 * 7 + 4] = -s3[30 * 7 + 4];
        uint8_t d3[300];
        int n15 = -1;
        if (decode_subframe(s3, d3, &hc, &n15) != 1 || n15 != 0) {
            *why = std::string(t.what) + ": the corrections in words 1-5";
            return false;
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        const uint64_t* v = pass ? v01 : v19;
        const int64_t* want = pass ? C01_INTS : C19_INTS;
        for (int f = 0; f < NEPH; f++) {
            if (pass == 1 && f == A2) continue;   // (D2's a2: also 0)
            if (sext(static_cast<Fld>(f), v[f]) != want[f]) {
                snprintf(b, sizeof b, "%s field %d = %lld, the vector's %lld", pass ? "C01 D2" : "C19 D1", f,
                         static_cast<long long>(sext(static_cast<Fld>(f), v[f])), static_cast<long long>(want[f]));
                *why = b;
                return false;
            }
        }
    }
    // the encoder from the physical values: the same bits
    for (int pass = 0; pass < 2; pass++) {
        const int64_t* want = pass ? C01_INTS : C19_INTS;
        Message m;
        m.eph = eph_of(want);
        m.iono = iono_of(want);
        for (const Vec& t : VECS) {
            if (t.d2 != (pass == 1)) continue;
            uint8_t sent[300], lay[300], mine[300], tx[300];
            hex_bits(t.sent, sent);
            hex_bits(t.layout, lay);
            const int sow = sow_of(lay);
            if (pass) b1i::d2_layout(m, 1, sow, t.unit, 1, mine);
            else b1i::d1_layout(m, t.unit, sow, b1i::d1_page(sow), 1, mine);
            bds_subframe_encode(mine, tx);
            if (!std::equal(tx, tx + 300, sent)) {
                *why = std::string(t.what) + ": the encoder makes other bits";
                return false;
            }
        }
    }
    // the ephemeris orbits: C19 / C01 at toe (the research's 6.3 vectors, ICD algorithm)
    {
        const Eph e19 = b1i::to_eph(eph_of(C19_INTS), sat_key(Sys::BDS, 19), false);
        const Eph e01 = b1i::to_eph(eph_of(C01_INTS), sat_key(Sys::BDS, 1), true);
        Vec3 p;
        double dt;
        sat_pos(e19, 172800, &p, &dt);
        const double d19 = norm(p - Vec3{-20844298.763, -17338112.663, -6654256.320});
        sat_pos(e01, 172800, &p, &dt);
        const double d01 = norm(p - Vec3{-32252762.019, 27134584.057, 102545.144});
        // (the vectors were evaluated from the RINEX values - the message's ints differ by < 1 LSB)
        if (!(d19 < 1.0 && d01 < 1.0)) {
            snprintf(b, sizeof b, "orbit from the decoded fields %.3f / %.3f m off the reference", d19, d01);
            *why = b;
            return false;
        }
    }
    // almanac / time / UTC pages round trip; the expanded almanac's SV IDs (Table 5-13)
    {
        Message m;
        m.alm[45].ok = true;
        m.alm[45].sqrta = 5282.6;
        m.alm[45].e = 0.0012;
        m.alm[45].di = 0.02;
        m.alm[45].omega0 = -1.2;
        m.alm[45].omega = 2.1;
        m.alm[45].m0 = 0.4;
        m.alm[45].omegadot = -6.5e-9;
        m.alm[45].a0 = 3e-4;
        m.alm[45].a1 = 1e-11;
        m.alm[45].toa = 4096.0 * 37;
        m.health[45] = 0x100;
        m.utc = {true, 4, 4, 0x3A, 3, 1e-9, 0};
        m.gnss = {true, -1.5e-8, 0, 0, 0, 0, 0};
        uint8_t L[300] = {};
        b1i::d1_layout(m, 5, 600, 12, 2, L);   // SV 45 = AmID 10 (SV 44-56), page 12
        uint64_t v[NF] = {};
        get_fields(ALM, 0, L, v);
        int64_t s[NF] = {};
        for (int f = ASQ; f <= AMID; f++) s[f] = sext(static_cast<Fld>(f), v[f]);
        const Alm a = alm_of(s);
        const Alm q = b1i::quantised(m.alm[45]);
        if (expanded_sv(static_cast<int>(s[AMID]), 12 - 10) != 45 || a.sqrta != q.sqrta || a.omega0 != q.omega0 || a.m0 != q.m0 ||
            std::fabs(a.sqrta - 5282.6) > 0x1p-11 || std::fabs(a.omega0 + 1.2) > 0x1p-23 * PI) {
            *why = "expanded almanac page round trip";
            return false;
        }
        b1i::d2_layout(m, 5, 600, 102, 1, L);
        std::fill(v, v + NF, 0);
        get_fields(TUTC, 0, L, v);
        b1i::d2_layout(m, 5, 600, 101, 1, L);
        get_fields(TGNSS, 0, L, v);
        if (sext(DTLS, v[DTLS]) != 4 || v[WNLSF] != 0x3A || sext(A0GPS, v[A0GPS]) != -150 || sext(A0UTC, v[A0UTC]) != 1) {
            *why = "D2 UTC / GNSS time pages round trip";
            return false;
        }
    }
    // the ionosphere model: at night (local time far from 14:00) 5 ns x the slant factor
    {
        Iono io;
        io.ok = true;
        io.a[0] = 2e-8;
        io.b[0] = 100000;
        const double z = b1i::klobuchar_bds(io, 0, 0, 0, 90, 0);   // the receiver's local midnight
        const double day = b1i::klobuchar_bds(io, 0, 0, 0, 90, 50400);
        const double low = b1i::klobuchar_bds(io, 0, 0, 0, 10, 0);
        const double c = 6378.0 / (6378.0 + 375.0) * std::cos(10 * M_PI / 180);
        if (std::fabs(z - 5e-9) > 1e-15 || std::fabs(day - (5e-9 + 2e-8)) > 1e-12 || std::fabs(low - 5e-9 / std::sqrt(1 - c * c)) > 1e-14) {
            *why = "the ionosphere model";
            return false;
        }
    }
    // another message's ephemeris under a B1I key (B1C's, kept over a band switch):
    // a starting B1I decoder drops it, or puts its own last one back (Eph::msg)
    {
        NavCtx cx;
        const int k = sat_key(Sys::BDS, 19);
        Eph other = b1i::to_eph(eph_of(C19_INTS), k, false), mine = other;
        other.tgd = 7e-9;
        other.t_complete = 5;
        other.msg = EphMsg::BDS_BCNAV1;
        mine.t_complete = 3;
        mine.msg = EphMsg::BDS_D1D2;
        cx.eph[k] = other;
        auto d = make_d1d2(k, &cx);
        const bool dropped = !cx.eph.count(k);
        eph_store(&cx, mine);
        cx.eph[k] = other;
        d = make_d1d2(k, &cx);
        const bool back = cx.eph.count(k) && same_eph(cx.eph[k], mine);
        d = make_d1d2(k, &cx);   // (its own: kept)
        if (!dropped || !back || !cx.eph.count(k) || !same_eph(cx.eph[k], mine)) {
            *why = "another message's ephemeris under a B1I key";
            return false;
        }
    }
    *why = "13 test-vector subframes (D1 SF1-3, D2 pages 1-10): bits, fields, encoder, ML 1-error correction; orbits; almanac / "
           "UTC pages; ionosphere; another message's ephemeris";
    return true;
}
const SelftestReg st_nav_d1d2("nav_d1d2", selftest);

}  // namespace nav_d1d2_impl
}  // namespace

// ---------------------------------------------------------------- the encoder

namespace b1i {

void d1_layout(const Message& m, int fraid, int sow, int page, int amid, uint8_t* L) {
    using namespace nav_d1d2_impl;
    std::fill(L, L + 300, uint8_t{0});
    put_header(L, fraid, sow);
    if (fraid <= 3) {
        int64_t v[NF] = {};
        eph_raw(m.eph, m.iono, v);
        put_fields(D1_EPH, fraid, v, L);
        return;
    }
    bits_put(L, 43, 7, static_cast<uint64_t>(page));   // Pnum (Rev at 43 = 0)
    const int amep = m.expanded ? 3 : 0;
    if (fraid == 4) {
        put_alm_page(m, page, amep, L);
        return;
    }
    if (page <= 6) put_alm_page(m, 24 + page, amep, L);
    else if (page == 7 || page == 8) {
        int at = 0;
        put_health(m, page == 7 ? 1 : 20, page == 7 ? 19 : 11, L, &at);
        if (page == 8) {
            put_stream(L, 51, &at, 8, static_cast<uint64_t>(m.wna & 0xFF));
            put_stream(L, 51, &at, 8, static_cast<uint64_t>(m.toa / 4096) & 0xFF);
        }
    } else if (page == 9) put_gnss(m.gnss, L);
    else if (page == 10) put_utc(m.utc, L);
    else if (m.expanded && page <= 23) {
        const int sv = expanded_sv(amid, page - 10);
        if (sv) put_alm_page(m, sv, amid, L);
    } else if (m.expanded && page == 24) put_xhealth(m, amid, L);
}

void d2_layout(const Message& m, int fraid, int sow, int page, int amid, uint8_t* L) {
    using namespace nav_d1d2_impl;
    std::fill(L, L + 300, uint8_t{0});
    put_header(L, fraid, sow);
    if (fraid == 1) {
        bits_put(L, 42, 4, static_cast<uint64_t>(page));   // Pnum1 (5.3.3.2)
        int64_t v[NF] = {};
        eph_raw(m.eph, m.iono, v);
        put_fields(D2_EPH, page, v, L);
        return;
    }
    if (fraid == 2) {
        bits_put(L, 43, 4, static_cast<uint64_t>(page));   // Pnum2; BDID 0 = no integrity data for any SV
        return;
    }
    if (fraid != 5) return;
    bits_put(L, 43, 7, static_cast<uint64_t>(page));
    const int amep = m.expanded ? 3 : 0;
    if ((page >= 1 && page <= 13) || (page >= 61 && page <= 73)) {
        // ionosphere grid points (China region): "not monitored" (dtau 510, GIVEI 15)
        const int n = page == 13 || page == 73 ? 4 : 13;
        int at = 0;
        for (int i = 0; i < n; i++) {
            put_stream(L, 51, &at, 9, 510);
            put_stream(L, 51, &at, 4, 15);
        }
    } else if (page == 35 || page == 36) {
        int at = 0;
        put_health(m, page == 35 ? 1 : 20, page == 35 ? 19 : 11, L, &at);
        if (page == 36) {
            put_stream(L, 51, &at, 8, static_cast<uint64_t>(m.wna & 0xFF));
            put_stream(L, 51, &at, 8, static_cast<uint64_t>(m.toa / 4096) & 0xFF);
        }
    } else if (page >= 37 && page <= 60) put_alm_page(m, page - 36, amep, L);
    else if (page >= 95 && page <= 100) put_alm_page(m, page - 70, amep, L);
    else if (page == 101) put_gnss(m.gnss, L);
    else if (page == 102) put_utc(m.utc, L);
    else if (m.expanded && page >= 103 && page <= 115) {
        const int sv = expanded_sv(amid, page - 102);
        if (sv) put_alm_page(m, sv, amid, L);
    } else if (m.expanded && page == 116) put_xhealth(m, amid, L);
}

Ephem quantised(const Ephem& e) {
    using namespace nav_d1d2_impl;
    int64_t v[NF] = {};
    eph_raw(e, Iono{}, v);
    uint64_t u[NF] = {};
    uint8_t L[300] = {};
    Message m;
    m.eph = e;
    for (int sf = 1; sf <= 3; sf++) {
        d1_layout(m, sf, 0, 1, 1, L);
        get_fields(D1_EPH, sf, L, u);
    }
    int64_t s[NF] = {};
    for (int f = 0; f < NEPH; f++) s[f] = sext(static_cast<Fld>(f), u[f]);
    return eph_of(s);
}

Alm quantised(const Alm& a) {
    using namespace nav_d1d2_impl;
    int64_t v[NF] = {};
    alm_raw(a, 0, v);
    Alm q = alm_of(v);
    q.ok = a.ok;
    return q;
}

Iono quantised(const Iono& io) {
    using namespace nav_d1d2_impl;
    int64_t v[NF] = {};
    eph_raw(Ephem{}, io, v);
    Iono q = iono_of(v);
    q.ok = io.ok;
    return q;
}

std::string fields_text(const Ephem& e, const Iono& io) {
    using namespace nav_d1d2_impl;
    int64_t v[NF] = {};
    eph_raw(e, io, v);
    return join(v, NEPH);
}

double ura_m(int urai) {
    static const double T[15] = {2.4, 3.4, 4.85, 6.85, 9.65, 13.65, 24, 48, 96, 192, 384, 768, 1536, 3072, 6144};
    return urai >= 0 && urai < 15 ? T[urai] : NAN;
}

Eph to_eph(const Ephem& e, int key, bool geo) {
    Eph n;
    n.key = key;
    n.sys = Sys::BDS;
    n.msg = EphMsg::BDS_D1D2;
    n.kind = Eph::Kind::KEPLER;
    n.geo = geo;
    n.toe = e.toe;
    n.toc = e.toc;
    n.sqrta = e.sqrta;
    n.e = e.e;
    n.i0 = e.i0;
    n.omega0 = e.omega0;
    n.omega = e.omega;
    n.m0 = e.m0;
    n.dn = e.dn;
    n.idot = e.idot;
    n.omegadot = e.omegadot;
    n.cuc = e.cuc;
    n.cus = e.cus;
    n.crc = e.crc;
    n.crs = e.crs;
    n.cic = e.cic;
    n.cis = e.cis;
    n.af0 = e.a0;
    n.af1 = e.a1;
    n.af2 = e.a2;
    n.tgd = e.tgd1;   // a single-frequency B1I user: dtsv - TGD1 (5.2.4.10; the clock refers to B3I)
    n.week = e.week;
    n.iode = e.aode;
    n.iodc = e.aodc;
    n.health = e.sath1;
    n.ura = e.urai;
    n.ura_m = std::isfinite(ura_m(e.urai)) ? ura_m(e.urai) : 0;
    return n;
}

Eph alm_to_eph(const Alm& a, int key, bool geo, int week) {
    Eph n;
    n.key = key;
    n.sys = Sys::BDS;
    n.kind = Eph::Kind::KEPLER;
    n.geo = false;   // Table 5-15: the almanac's node has the Earth rotation term for every type
    n.toe = n.toc = a.toa;
    n.sqrta = a.sqrta;
    n.e = a.e;
    n.i0 = (geo ? 0.0 : 0.30) * PI + a.di;
    n.omega0 = a.omega0;
    n.omega = a.omega;
    n.m0 = a.m0;
    n.omegadot = a.omegadot;
    n.af0 = a.a0;
    n.af1 = a.a1;
    n.week = week;
    return n;
}

double klobuchar_bds(const Iono& io, double lat_deg, double lon_deg, double az_deg, double el_deg, double t_bdt) {
    if (!io.ok) return 0;
    constexpr double R = 6378.0, H = 375.0;
    const double E = std::max(el_deg, 0.0) * M_PI / 180, A = az_deg * M_PI / 180;
    const double pu = lat_deg * M_PI / 180, lu = lon_deg * M_PI / 180;
    const double c = R / (R + H) * std::cos(E);
    const double psi = M_PI / 2 - E - std::asin(c);
    const double pm = std::asin(std::clamp(std::sin(pu) * std::cos(psi) + std::cos(pu) * std::sin(psi) * std::cos(A), -1.0, 1.0));
    const double lm = lu + std::asin(std::clamp(std::sin(psi) * std::sin(A) / std::cos(pm), -1.0, 1.0));
    double t = std::fmod(t_bdt + lm * 43200.0 / M_PI, 86400.0);
    if (t < 0) t += 86400;
    const double x = std::fabs(pm / M_PI);
    double a2 = io.a[0] + x * (io.a[1] + x * (io.a[2] + x * io.a[3]));
    double a4 = io.b[0] + x * (io.b[1] + x * (io.b[2] + x * io.b[3]));
    a2 = std::max(a2, 0.0);
    a4 = std::clamp(a4, 72000.0, 172800.0);
    const double iz = std::fabs(t - 50400) < a4 / 4 ? 5e-9 + a2 * std::cos(2 * M_PI * (t - 50400) / a4) : 5e-9;
    return iz / std::sqrt(1 - c * c);
}

}  // namespace b1i
}  // namespace gnss
