#pragma once

// NavIC (IRNSS) L5 SPS navigation message (ISRO-IRNSS-ICD-SPS-1.1 5, 6): the
// subframe fields of SF1 / SF2 (ephemeris + clock) and the SF3 / SF4 message
// types, their encoder and decoder - nav_irn.cpp's NavDec and the generator's
// gen_irn.hpp share them, so the two can't drift apart. Framing / FEC (sync,
// 73 x 8 interleaver, K = 7 code, CRC-24Q over bits 1-262): fec.hpp irn_l5_*.
//
// Units as the ICD broadcasts them: angles in SEMICIRCLES (irn_to_eph turns
// them into radians), times in seconds, the 10-bit week numbers as sent.

#include "eph.hpp"

#include <cstdint>
#include <map>
#include <string>

namespace gnss {

// an L5-only user's group delay: (dt_sv)_L5 = dt_sv - gamma TGD, gamma = (f_S / f_L5)^2
// (L5 ICD 6.2.1.5: af0 refers to the L5 / S ionosphere-free combination)
constexpr double IRN_GAMMA = (2492.028 / 1176.45) * (2492.028 / 1176.45);   // 4.48703

// subframes 1 + 2 (L5 ICD Tables 11, 12)
struct IrnEph {
    int wn = 0;                       // 10-bit IRNSS week (IRNSS week = GPS week - 1024)
    double af0 = 0, af1 = 0, af2 = 0;
    int urai = 0;                     // URA index (Table 23)
    double toc = 0, tgd = 0, dn = 0;  // dn: semicircles / s
    int iodec = 0;
    int l5flag = 0, sflag = 0;        // 1 = (some of) the L5 / S navigation data bad (Table 24)
    double cuc = 0, cus = 0, cic = 0, cis = 0, crc = 0, crs = 0, idot = 0;
    double m0 = 0, toe = 0, e = 0, sqrta = 0, omega0 = 0, omega = 0, omegadot = 0, i0 = 0;
};

// MT9 / MT26 (Tables 16, 20): IRNSS - UTC and IRNSS - another time scale (A0 = IRNSS - it)
struct IrnUtc {
    double a0utc = 0, a1utc = 0, a2utc = 0;
    int dtls = 0;
    double toutc = 0;
    int wnoutc = 0, wnlsf = 0, dn = 0, dtlsf = 0;
    double a0 = 0, a1 = 0, a2 = 0, tot = 0;
    int wnot = 0;
    int id = 0;                       // MT9: GNSS ID (0 = GPS); MT26: time scale ID (0 GPS, 1 Galileo, 2 GLONASS, 7 UTC(NPLI))
};
// MT11 (Table 17): Earth orientation + the Klobuchar-like ionosphere (the delay AT L5, App. H)
struct IrnEop {
    double teop = 0, pmx = 0, pmxd = 0, pmy = 0, pmyd = 0, dut1 = 0, dut1d = 0;
    double alpha[4] = {}, beta[4] = {};
};
// MT7 (Table 15): one satellite's almanac (i0 the full inclination)
struct IrnAlm {
    int wna = 0;
    double e = 0, toa = 0, i0 = 0, omegadot = 0, sqrta = 0, omega0 = 0, omega = 0, m0 = 0, af0 = 0, af1 = 0;
    int prn = 0;
    double isc = 0;
};
// MT18 (Table 19): a text block of 25 characters
struct IrnText {
    int id = 0, blocks = 0, block = 0;
    char ch[26] = {};
};

// subframes 3 / 4: a message (L5 ICD 6.1.3, Table 13)
struct IrnMsg {
    int id = 0;                       // message type; 0 = null
    int prn = 0;                      // the transmitting satellite (bits 257-262)
    IrnUtc utc;                       // MT9 / MT26
    IrnEop eop;                       // MT11
    IrnAlm alm;                       // MT7
    IrnText text;                     // MT18
};

struct IrnSub {
    int tlm = 0, towc = 0;            // TOWC x 12 s = IRNSS time of the NEXT subframe's start (1 .. 50400)
    int alert = 0, autonav = 0;
    int sfid = 0;                     // 1 .. 4
    bool idle = false;                // SF1 / SF2 sent as the idle pattern (5.10.3): no navigation data
    IrnEph eph;                       // SF1 / SF2: that subframe's fields
    IrnMsg msg;                       // SF3 / SF4
};

// the 292 bits of a subframe (1-based bit b of the ICD = sf292[b - 1]) -> fields;
// false when the CRC fails or the subframe is all zero. SF1 / SF2 idle patterns are
// recognised (sub->idle)
bool irn_sub_parse(const uint8_t* sf292, IrnSub* sub);
// fields -> the 292 bits (CRC + 6 tail zeros); sub->idle: the idle pattern
// (SF1 / SF2: alternating from bit 41 / 31, Alert set, CRC good; SF3 / SF4: from bit
// 37 with the CRC deliberately wrong, 5.10.3); msg.id 0 = the null message (6.2.9)
void irn_sub_build(const IrnSub& sub, uint8_t* sf292);
// a complete SF1 + SF2 set -> the satellite's Eph (radians; tgd = gamma x TGD for an
// L5-only user; week = the IRNSS week 1024 + wn - the 10-bit count's era 2019-04-07 ..
// 2038-11-20)
Eph irn_to_eph(const IrnEph& e, int key);
// an MT7 almanac -> a Kepler Eph (no harmonics, i = i0, clock af0 + af1 tk - App. E)
Eph irn_alm_to_eph(const IrnAlm& a, int key);

namespace irn {
// what the satellites' messages say about the system: NavCtx::state<irn::State>() of the
// decoder (nav_irn.cpp), read by the fix's ionosphere correction (irn_corr.cpp) - a named
// namespace, so both files find the one state (navdec.hpp)
struct State {
    bool iono = false;            // MT11's ionosphere (the delay at L5)
    IrnEop eop;
    double eop_t = -1;            // host time it came
    std::map<int, IrnUtc> ts;     // time offsets by time scale: MT26's ID (0 GPS, 1 Galileo, 2 GLONASS, 7 UTC(NPLI)),
                                  // MT9's GNSS 10 + ID (GPS: 0), 8 = the UTC parameters
    std::map<int, int> mt;        // messages decoded, by type
    struct Text {
        int blocks = 0;
        std::map<int, std::string> part;
        std::string done;
    };
    std::map<int, Text> text;     // MT18 by text ID
};
}  // namespace irn

}  // namespace gnss
