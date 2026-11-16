#pragma once

// GPS / QZSS L1C CNAV-2 (IS-GPS-800J 3.5; IS-QZSS-PNT-006 4.2.2): the fields of
// subframe 2 (clock, ephemeris, ITOW) and subframe 3 page 1 (UTC & ionosphere) -
// the decoder (nav_cnav2.cpp: a NavDec for GPS_L1C and QZS_L1C) and the
// generator's encoder (tools/gen_qzss.hpp) share them. The FEC (TOI BCH, LDPC,
// interleaver, CRC-24Q) is ldpc.hpp's cnav2_encode / cnav2_decode.

#include "eph.hpp"
#include "gnss.hpp"

#include <cstdint>

namespace gnss {

// A_REF of the ephemeris' semi-major axis: GPS 26 559 710 m (IS-GPS-800J Table
// 3.5-1), QZSS 42 164 200 m (IS-QZSS-PNT-006 Table 4.2.2-11); Omega-dot_REF -2.6e-9
// semicircles / s for both
constexpr double CNAV2_AREF_GPS = 26559710.0;
constexpr double CNAV2_AREF_QZSS = 42164200.0;
constexpr double CNAV2_OMEGADOT_REF = -2.6e-9;   // semicircles / s
inline double cnav2_aref(Sys s) { return s == Sys::QZSS ? CNAV2_AREF_QZSS : CNAV2_AREF_GPS; }

// subframe 2 (Fig. 3.5-1, Table 3.5-1), angles in radians (the message's semicircles x pi)
struct Cnav2Sf2 {
    int wn = 0, itow = 0;          // week (13 bits), the 2-hour interval of the week (0-83)
    double top = 0;                // data predict time of week (s)
    int l1c_health = 0;            // 1 = L1C unusable
    int ura_ed = 0;                // elevation-dependent URA index (signed)
    double toe = 0;                // s of week (also the clock's reference: no toc in CNAV-2, IS-GPS-800J 3.5.3.7.1)
    double da = 0, adot = 0;       // A0 - A_REF (m), A-dot (m / s)
    double dn0 = 0, dn0dot = 0;    // rad / s, rad / s^2
    double m0 = 0, e = 0, omega = 0, omega0 = 0, i0 = 0;
    double domegadot = 0;          // Omega-dot - Omega-dot_REF (rad / s)
    double idot = 0, cis = 0, cic = 0, crs = 0, crc = 0, cus = 0, cuc = 0;
    int ura_ned0 = 0, ura_ned1 = 0, ura_ned2 = 0;
    double af0 = 0, af1 = 0, af2 = 0, tgd = 0, isc_l1cp = 0, isc_l1cd = 0;
    int isf = 0, wnop = 0;
};
void cnav2_sf2_encode(const Cnav2Sf2& s, uint8_t bits576[576]);   // one bit per byte, bit 1 first
void cnav2_sf2_decode(const uint8_t bits[576], Cnav2Sf2* s);
// the orbit + clock (Kind KEPLER, adot / dndot set: eph.cpp's CNAV-type path with the
// system's constants; toc = toe); sys = GPS or QZSS (its A_REF)
Eph cnav2_eph(const Cnav2Sf2& s, Sys sys, int key);
// the generator's: the fields of an orbit + clock (sqrta / adot / dn / dndot / omegadot ...
// of e as the message carries them - quantised by encode + decode)
Cnav2Sf2 cnav2_sf2_of(const Eph& e, Sys sys, int wn, int itow);

// subframe 3 page 1 (Fig. 3.5-2): UTC & ionosphere + ISCs
struct Cnav2Utc {
    int prn = 0, page = 1;
    double a0 = 0, a1 = 0, a2 = 0, tot = 0;
    int dtls = 0, wnot = 0, wnlsf = 0, dn = 0, dtlsf = 0;
    double alpha[4] = {}, beta[4] = {};
    double isc_l1ca = 0, isc_l2c = 0, isc_l5i5 = 0, isc_l5q5 = 0;
};
void cnav2_sf3p1_encode(const Cnav2Utc& u, uint8_t bits250[250]);
bool cnav2_sf3p1_decode(const uint8_t bits[250], Cnav2Utc* u);   // false: not page 1
int cnav2_sf3_page(const uint8_t bits[250], int* prn = nullptr);  // its page number (6 bits)

// the start of the frame (s of week) whose subframe 1 says toi and subframe 2 itow: the
// TOI counts 18 s epochs of the NEXT frame in its 2-hour interval (IS-GPS-800J 3.5.2) -
// toi 0: the next frame begins the next interval, this one is its predecessor's last
inline double cnav2_frame_tow(int itow, int toi) { return itow * 7200.0 + (toi > 0 ? toi - 1 : 399) * 18.0; }

}  // namespace gnss
