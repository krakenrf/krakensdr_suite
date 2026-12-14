#pragma once

// NavIC L1 SPS navigation message (ISRO-NAVIC-ICD-SPS-L1-1.0 5, 6): the 18 s frame of
// SF1 (TOI, BCH(52,9)), SF2 (CNAV-like ephemeris + clock, 576 bits) and SF3 (a message,
// 250 bits), LDPC + CRC-24Q, interleaved (ldpc.hpp irn_l1_*) - the field codec shared
// by the decoder (nav_irn_l1.cpp) and the generator (tools/gen_irn.hpp). Angles in
// semicircles as broadcast; irn_l1_to_eph makes the Eph.

#include "eph.hpp"

#include <cstdint>

namespace gnss {

constexpr double IRN_L1_A_REF = 42164200.0;   // L1 ICD App. A: A0 = A_ref + dA

// SF2 (L1 ICD Table 13)
struct IrnL1Eph {
    int wn = 0;                    // 13-bit IRNSS week
    int itow = 0;                  // 2-hour epoch of the week (0-83)
    int alert = 0, health = 0, iodec = 0, urai = 0;
    double toec = 0;               // s of week (300 s LSB)
    double da = 0, adot = 0, dn0 = 0, dn0dot = 0, m0 = 0, e = 0, omega = 0, omega0 = 0, omegadot = 0, i0 = 0, idot = 0;
    double cis = 0, cic = 0, crs = 0, crc = 0, cus = 0, cuc = 0;
    double af0 = 0, af1 = 0, af2 = 0, tgd = 0;
    double isc1 = 0;               // RSF 1: ISC_L1P, RSF 0: ISC_S
    double isc_l1d = 0;
    int rsf = 0, prn = 0;
};
// SF3 (Fig. 22): a message - MT17's UTC + GNSS offsets kept, other types by ID
struct IrnL1Msg {
    int id = 0, invalid = 0;
    // MT17 (L1 ICD Table 28 for the GNSS IDs: 0 GPS, 1 Galileo, 2 GLONASS)
    int dtls = 0;
    double a0utc = 0, a1utc = 0;
    int gnss[3] = {-1, -1, -1};
    int valid[3] = {};
    double a0g[3] = {}, a1g[3] = {};
};

void irn_l1_sf2_build(const IrnL1Eph& e, uint8_t* sf2_576);   // bits 1-576 (the CRC: irn_l1_encode's)
void irn_l1_sf2_parse(const uint8_t* sf2_576, IrnL1Eph* e);
void irn_l1_sf3_build(const IrnL1Msg& m, uint8_t* sf3_250);
void irn_l1_sf3_parse(const uint8_t* sf3_250, IrnL1Msg* m);
// the Eph of an L1P (pilot) user: A0 = A_ref + dA, A-dot / delta-n-dot, the clock's group
// delay TGD - ISC_L1P (RSF 1) or TGD alone (RSF 0: the field is ISC_S - App. C), week =
// the 13-bit IRNSS week (no rollover before 2156)
Eph irn_l1_to_eph(const IrnL1Eph& e, int key);

}  // namespace gnss
