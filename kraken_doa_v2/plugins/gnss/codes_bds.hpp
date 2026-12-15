// BeiDou ranging codes: B1C (BDS-SIS-ICD-B1C-1.0 5.2) and B1I
// (BDS-SIS-ICD-B1I-3.0 4.3, 5.2.1). Chips: +1 / -1, chip 0 first, logic 0 -> +1
// (B1C ICD Table 4-3; the B1I ICD states no mapping - the same is used).
//
// B1C, PRN 1-63, 1.023 Mchip/s: data and pilot primary codes (10230 chips,
// 10 ms; truncated Weil codes, eq. 5-1..5-3, N = 10243) and the pilot
// secondary code (1800 chips, one per 10 ms primary period = 18 s; Weil,
// N = 3607). The data has no secondary code. Data = sine-BOC(1,1) on I, pilot
// = QMBOC(6,1,4/33): BOC(1,1) on Q, BOC(6,1) on I (not time-multiplexed:
// nothing to blank in a BOC(1,1) replica) - eq. 4-11. The chips here are the
// bare codes; the receiver applies BOC(1,1). Secondary-code chip 0 at the
// B-CNAV1 frame start (BDT = 0 mod 18 s) is not stated in the ICD; on air (4
// BDS-3 satellites, 2022) it agrees with GPS / QZSS L1CO's epoch (GPST = 0 mod
// 18 s, codes_l1c.hpp) with BDT = GPST - 14 s to within one 10 ms chip - the
// absolute 18 s phase was not checkable (recording start times). Measured
// pilot - data carrier phase 87.6-90.2 deg (mod 180): quadrature, as eq. 4-11.
//
// B1I, PRN 1-63, 2.046 Mchip/s, 1 ms: a 2047-chip Gold code truncated by its
// last chip (2046 chips); G2 phase per ICD Table 4-1. D1 (MEO / IGSO) adds the
// 20-chip NH code (one chip per 1 ms period, chip 0 at every 20 ms data bit
// edge - seen on air on 5 MEO / IGSO satellites, with the D1 preamble on those
// edges); D2 (GEO, PRN 1-5 and 59-63 by Table 4-1) has no NH code, 500 bit/s
// (no NH on 4 GEOs on air). The ICD has no chip check values for B1I: the
// self-test uses the Gold-code properties and the project's own first / last
// 11 chips; the codes acquire 15 satellites (GEOs too) of a real recording.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gnss {

constexpr int BDS_PRN_MAX = 63;
constexpr int BDS_B1C_CODE_CHIPS = 10230;
constexpr int BDS_B1C_SEC_CHIPS = 1800;
constexpr int BDS_B1I_CODE_CHIPS = 2046;
constexpr int BDS_B1I_NH_CHIPS = 20;

std::vector<int8_t> bds_b1c_data_code(int prn);         // PRN 1-63; empty otherwise
std::vector<int8_t> bds_b1c_pilot_code(int prn);        // PRN 1-63
std::vector<int8_t> bds_b1c_pilot_secondary(int prn);   // PRN 1-63, 1800 chips
std::vector<int8_t> bds_b1i_code(int prn);              // PRN 1-63, 2046 chips
std::vector<int8_t> bds_b1i_nh_code();                  // 00000100110101001110 (ICD 5.2.1)
// ICD Table 4-1 "GEO satellite" rows: D2 message, no NH code
constexpr bool bds_b1i_is_geo(int prn) { return (prn >= 1 && prn <= 5) || (prn >= 59 && prn <= 63); }

// CodeFn-shaped (signals.hpp: std::vector<int8_t> (*)(int prn, bool pilot)):
// B1C primary = pilot ? pilot : data code, B1C secondary = the pilot secondary
// code for the pilot, empty for the data; B1I primary = bds_b1i_code (pilot
// ignored), B1I secondary = the NH code for a D1 PRN (not bds_b1i_is_geo),
// empty for a GEO or an unknown PRN
std::vector<int8_t> bds_b1c_primary(int prn, bool pilot);
std::vector<int8_t> bds_b1c_secondary(int prn, bool pilot);
std::vector<int8_t> bds_b1i_primary(int prn, bool pilot);
std::vector<int8_t> bds_b1i_secondary(int prn, bool pilot);

// B1C: all 378 ICD check values (Tables 5-2..5-4, first / last 24 chips),
// primary codes balanced; B1I: 2047-chip codes balanced Gold codes (three-
// valued cross-correlation with PRN 1), the project's first / last 11 chips, NH.
// *why = the result line (why may be null)
bool codes_bds_selftest(std::string* why);

}  // namespace gnss
