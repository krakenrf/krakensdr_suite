// QZSS L1C/A, L1C/B and L1S ranging codes: the C/A family (codes_ca.hpp) with
// the G2 settings of IS-QZSS-PNT-006 Table 3.2.2-1 (PRN 193-206) and
// IS-QZSS-L1S-009 Table 3.2.2-1 (L1S PRN 183-186, 189). QZSS L1C: codes_l1c.hpp.
//
// - 193-202 = L1C/A (BPSK, 1023 chips, 1 ms, LNAV as GPS). 193 is "TBD" and
//   198 / 202 are the table's "non-standard codes" (not used for navigation).
// - 203-206 = L1C/B: the same C/A-family code times a sine-phased BOC(1,1)
//   subcarrier (IS-QZSS-PNT-006 3.1.3.1(b), Fig. 3.1.3-1(b): code xor
//   "1010..." starting with logic 1, i.e. each chip's complement for the first
//   half chip, the chip for the second = chip level x -sgn(sin(2 pi 1.023 MHz
//   t)) with logic 0 -> +1: a constant sign against a sgn(sin) replica, which
//   the carrier phase absorbs). The chips here are the bare code; the receiver
//   applies BOC(1,1). A satellite sends either L1C/A or L1C/B, never both:
//   QZS-1R 196 / 203, QZS-5 197 / 204, QZS-6 200 / 205, QZS-7 201 / 206
//   (qzs_ca_partner) - search both PRNs. Not seen on air yet (none in the
//   2021 / 2022 recordings).
// - L1S (183-191, SBAS-format 250 bit/s, BPSK): only the PRNs the L1S ICD
//   lists. Each L1S PRN was found on air at its satellite's C/A code phase.
// - Phase between L1C/A (or C/B) and the L1C components: codes_l1c.hpp.
// Chips: +1 / -1, chip 0 first, logic 0 -> +1 (as codes_ca.hpp).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gnss {

int qzs_ca_g2_delay(int prn);     // 193-206; -1 for any other PRN
int qzs_l1s_g2_delay(int prn);    // 183-186, 189; -1 otherwise
bool qzs_is_l1cb(int prn);        // 203-206: BOC(1,1) on the C/A-family code
int qzs_ca_partner(int prn);      // the other C/A / C/B PRN of the same satellite (196 <-> 203 ...), 0 = none
// Chips of a PRN 193-206 or an L1S PRN, generated from the table's initial G2
// setting (= ca_family_code_delay(delay)); 1023 chips, empty for any other PRN
std::vector<int8_t> qzs_ca_code(int prn);

// CodeFn-shaped (signals.hpp: std::vector<int8_t> (*)(int prn, bool pilot)):
// qzs_ca_code(prn), pilot ignored (no pilot); no secondary code
std::vector<int8_t> qzs_ca_primary(int prn, bool pilot);

// Every PRN: G2 delay, initial G2 setting and first 10 chips of the ICD tables
// agree (three columns, two generator forms); GPS PRN 1 = IS-GPS-200's 1440.
// *why = the result line (why may be null)
bool codes_qzs_selftest(std::string* why);

}  // namespace gnss
