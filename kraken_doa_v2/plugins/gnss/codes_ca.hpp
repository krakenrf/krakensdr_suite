// C/A-family Gold codes (IS-GPS-200 3.3.2.3 / 6.3.6.1): the generator behind
// QZSS L1C/A, L1C/B and L1S (IS-QZSS-PNT-006 3.2.2, IS-QZSS-L1S-009 3.2.2) and
// NavIC L5 SPS (ISRO-IRNSS-ICD-SPS-1.1 4.1.1) - the same polynomials as GPS C/A.
// G1 = 1 + x^3 + x^10, G2 = 1 + x^2 + x^3 + x^6 + x^8 + x^9 + x^10, ten stages,
// shift 1 -> 10, output stage 10, code = G1 xor G2.
// Chips: +1 / -1, chip 0 first, logic 0 -> +1 (a modulo-2 sum = a product of levels).
// No self-test of its own: codes_qzs_selftest checks both forms (GPS PRN 1, every
// QZSS row, the invalid settings) and codes_irn_selftest the NavIC L5 rows.

#pragma once

#include <cstdint>
#include <vector>

namespace gnss {

constexpr int CA_FAMILY_CHIPS = 1023;

// G1 and G2 both started all ones, G2 delayed by g2_delay chips (0..1022):
// the IS-GPS-200 "G2 delay" form - the same code as the plugin's gps_ca_gold(d).
// Empty for a delay outside 0..1022.
std::vector<int8_t> ca_family_code_delay(int g2_delay);

// G1 all ones, G2 loaded with an ICD "initial G2 setting" (10 bits): bit 9 (the
// octal value's leading digit) = stage 10 = the first G2 output chip, bit 0 =
// stage 1 (IS-GPS-200 Table 6-I note; ISRO-IRNSS-ICD-SPS-1.1 Table 7 strings
// read left to right). Every non-zero setting = ca_family_code_delay(d) for one
// d. Empty for 0 (an all-zero G2 never leaves 0: G1 alone, no member of the
// family, in no ICD table) and for a value >= 1024.
std::vector<int8_t> ca_family_code_init(unsigned g2_init);

// The first 10 chips as the ICDs' "first 10 chips (octal)" value: logic 1 = 1,
// chip 0 = bit 9 (IS-GPS-200 Table 3-Ia convention). -1 for a code < 10 chips.
int ca_family_first10(const std::vector<int8_t>& code);

}  // namespace gnss
