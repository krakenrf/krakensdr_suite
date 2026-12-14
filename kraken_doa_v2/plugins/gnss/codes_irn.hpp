// NavIC (IRNSS) SPS ranging codes. Chips: +1 / -1, chip 0 first, logic 0 -> +1
// (both ICDs: modulo-2 addition of code and data = a product of levels).
//
// L5 SPS (ISRO-IRNSS-ICD-SPS-1.1 4.1.1, Fig. 6, Table 7): the C/A family
// (codes_ca.hpp) - BPSK, 1023 chips, 1.023 Mcps, 1 ms, PRN 1-14. Generated
// from Table 7's G2 initial condition; irn_l5_g2_delay gives the equivalent
// IS-GPS-200 G2 delay for a delay-based generator (gps_ca_gold). Acquired on
// air (PRN 1-7, 9 in a real L5 recording).
//
// L1 SPS (NVS-01 and later; ISRO-NAVIC-ICD-SPS-L1-1.0 4.1 / 4.2), PRN 1-64:
// data and pilot IZ4 primary codes (10230 chips, 10 ms) and the pilot overlay
// (1800 chips, one per 10 ms pilot period, 18 s). Both components carry
// sine-phased BOC(1,1) + BOC(6,1) (SBOC, pilot on I, data on Q - L1 ICD eq. 9-11);
// the chips here are the bare codes, the receiver applies BOC(1,1).
// Overlay chip 0 at the 18 s frame start is assumed (as L1C), not stated.
// L1 checked against the ICD's check values only - never seen on air.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gnss {

constexpr int IRN_L5_PRN_MAX = 14;
constexpr int IRN_L1_PRN_MAX = 64;
constexpr int IRN_L1_CODE_CHIPS = 10230;
constexpr int IRN_L1_OVERLAY_CHIPS = 1800;

int irn_l5_g2_delay(int prn);                      // PRN 1-14; -1 otherwise
std::vector<int8_t> irn_l5_code(int prn);          // PRN 1-14, 1023 chips; empty otherwise
std::vector<int8_t> irn_l1_data_code(int prn);     // PRN 1-64, 10230 chips; empty otherwise
std::vector<int8_t> irn_l1_pilot_code(int prn);    // PRN 1-64, 10230 chips
std::vector<int8_t> irn_l1_overlay_code(int prn);  // PRN 1-64, 1800 chips

// CodeFn-shaped (signals.hpp: std::vector<int8_t> (*)(int prn, bool pilot)):
// L5 = irn_l5_code (pilot ignored, no secondary code); L1 primary = pilot ?
// pilot : data code, L1 secondary = the overlay for the pilot, empty for the data
std::vector<int8_t> irn_l5_primary(int prn, bool pilot);
std::vector<int8_t> irn_l1_primary(int prn, bool pilot);
std::vector<int8_t> irn_l1_secondary(int prn, bool pilot);

// L5: Table 7's first 10 chips of all 14 PRNs, delay form = initial-state form;
// L1: all 384 check values of Tables 7-9 (first / last 24 chips, octal).
// *why = the result line (why may be null)
bool codes_irn_selftest(std::string* why);

}  // namespace gnss
