// GPS and QZSS L1C ranging and overlay codes (IS-GPS-800J 3.2.2.1, Tables
// 3.2-2, 3.2-3, 6.3-1, 6.3-2; IS-QZSS-PNT-006 3.2.3, Tables 3.2.3-1, 3.2.3-2):
// PRN 1-63 (GPS) and 193-202 (QZSS). Chips: +1 / -1, chip 0 first, logic 0 -> +1.
//
// L1CP (pilot) and L1CD (data): 10230 chips, 10 ms, 1.023 Mchip/s; Weil codes
// of the length-10223 Legendre sequence with "0110100" inserted at the PRN's
// insertion point. L1CO: the pilot's overlay, 1800 chips (one per 10 ms pilot
// period, 18 s; chip 0 and the CNAV-2 frame start at the start of the week and
// every 18 s - IS-GPS-800J Fig. 3.3-1; on air the L1CO phases of 2 GPS + 4
// QZSS satellites and the B1C secondary codes of 4 BDS-3 satellites, both
// taken at 0 mod 18 s of their own time scale, agree to within a 10 ms chip).
// L1CD carries the CNAV-2 symbols, no overlay.
//
// Modulation (applied by the receiver, not in these chips): L1CD = BOC(1,1);
// L1CP = TMBOC(6,1,4/33) - BOC(6,1) on the chips l1cp_boc61_chip() names,
// BOC(1,1) on the others (IS-GPS-800J 3.3). Inside +-1.2 MHz the BOC(6,1) chips
// keep ~0.7 % of their power: a matched pilot replica is BOC(1,1) on the 29 of
// 33 chips and 0 on the four BOC(6,1) chips (on air: +0.47 dB against no mask,
// +1.2 dB against wrong positions). BOC(1,1) symbol = chip level x
// sgn(sin(2 pi 1.023 MHz t)): IS-GPS-800J 3.3 "binary 10 (1 = positive binary
// bit value)", sine-phased. IS-QZSS-PNT-006 3.1.3 (L1C, (1) L1CD) words the
// same subcarrier as an exclusive-or with "1010..." from logic 1, which with
// logic 0 -> +1 is the opposite sign; the two differ only in a constant sign
// that the carrier phase absorbs.
//
// Carrier phase between the components: L1CP and L1CD in phase, L1C/A (or
// L1C/B) 90 deg from both (IS-GPS-800J 3.2.1.6.1: L1CP, L1CD and P(Y) in phase,
// C/A in quadrature with P(Y) per IS-GPS-200; IS-QZSS-PNT-006 Table 3.1.7-1).
// Seen on air, mod 180: L1CP - L1CD 179-180 deg (GPS 23, QZSS 194 / 196),
// L1CD - L1C/A 91.5-91.7 deg (QZSS 194 / 196).
//
// PRN 193 = QZS-1 (Block I, retired 15 Sep 2023 - only in old recordings;
// IS-QZSS-PNT-006 lists 193 as TBD): its L1CP was plain BOC(1,1), NO TMBOC
// (IS-QZSS-PNT-005 3.1.3, L1C (2)) - the TMBOC-masked replica loses 0.55 dB
// on it, harmless - and its phases differ (PNT-005 Table 3.1.7-1, seen on
// air): L1CD in phase with L1C/A (0.4 deg), L1CP 90 deg from both (91.7 deg).
// A future PRN 193 satellite would be Block II or later (TMBOC, phases as above).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gnss {

constexpr int L1C_CODE_CHIPS = 10230;
constexpr int L1C_OVERLAY_CHIPS = 1800;

// true for PRN 1-63 and 193-202
bool l1c_prn_known(int prn);
std::vector<int8_t> l1c_pilot_code(int prn);     // L1CP, 10230 chips; empty for an unknown PRN
std::vector<int8_t> l1c_data_code(int prn);      // L1CD, 10230 chips
std::vector<int8_t> l1c_overlay_code(int prn);   // L1CO, 1800 chips

// CodeFn-shaped (signals.hpp: std::vector<int8_t> (*)(int prn, bool pilot)), for
// GPS_L1C and QZS_L1C alike: primary = pilot ? L1CP : L1CD, secondary = L1CO for
// the pilot, empty for the data
std::vector<int8_t> l1c_primary(int prn, bool pilot);
std::vector<int8_t> l1c_secondary(int prn, bool pilot);

// IS-GPS-800J 3.3: L1CP chip t = u + 33 v (u = 0..32) is BOC(6,1) for u = 0, 4, 6,
// 29 (1240 of the 10230 chips; t counted from the code epoch, 0..10229)
constexpr bool l1cp_boc61_chip(int chip) {
    const int u = chip % 33;
    return u == 0 || u == 4 || u == 6 || u == 29;
}

// Legendre sequence = the ICD note's first 23 bits (01111011110010101010010),
// L1CP / L1CD first + last 24 chips and L1CO first + last 11 chips of every
// PRN = the ICD tables (IS-GPS-800J; QZSS: IS-QZSS-PNT-006).
// *why = the result line (why may be null)
bool codes_l1c_selftest(std::string* why);

}  // namespace gnss
