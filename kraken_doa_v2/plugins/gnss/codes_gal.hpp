// Galileo E1 OS spreading codes (Galileo OS SIS ICD; section / table numbers
// of Issue 2.1 - 3.5, 3.6, Table 11, Table 20, Annex C - Issue 2.2 in force
// shifts the tables by +1 / +2). The codes = the ICD attachments C7_E1B /
// C8_E1C (byte-identical in Issues 2.0 and 2.2). Chips: +1 / -1, chip 0
// first, logic 0 -> +1 (Table 11).
//
// E1-B (data, I/NAV 250 symbols/s) and E1-C (pilot) primary codes: memory
// codes of 4092 chips, 1.023 Mchip/s, 4 ms, codes 1-50 (SVID n uses code n;
// 1-36 are assigned to Galileo SVIDs, 37-50 defined but unassigned). E1-C
// adds CS25 (25 chips, one per 4 ms primary period, 100 ms); E1-B has no
// secondary code. The CS25 epoch vs GST is not stated in the ICD; on air (8
// satellite tracks, 2 recordings) CS25 chip 0 fell on every I/NAV page-part
// start (the 0101100000 sync, 250 symbols = 1 s apart), i.e. chip 0 at every
// 100 ms of GST: once the page sync is found the CS25 phase is known (before
// that: search its 25 phases).
//
// NOT applied here - the receiver applies the subcarrier: s_E1 = (e_B (a sc_a +
// b sc_b) - e_C (a sc_a - b sc_b)) / sqrt(2) (Eq. 11; CBOC(6,1,1/11), a^2 =
// 10/11, sc_a = sine-phased BOC(1,1) at 1.023 MHz, sc_b = BOC(6,1) at 6.138
// MHz, the pilot enters with a minus sign). Inside +-1.2 MHz the BOC(6,1) part
// is ~30 dB down, so a band-limited sine BOC(1,1) replica is matched (on air:
// cosine-phased -2.1 dB, BPSK -8.3..-8.8 dB). E1-B and E1-C share one carrier
// (on air 0 / 180 deg mod 180), so with these chips (logic 0 -> +1), prompts
// P_B / P_C of both codes through the same BOC(1,1) replica shape and the CS25
// chip cs of that period, the E1-B symbol (logic 0 -> +1) is
// d = -Re(P_B conj(P_C cs)) - the minus = Eq. 11's; confirmed on air: the page
// sync came out with that sign on all 8 tracks.
//
// Galileo E1-B / E1-C primary codes and CS25 from the European GNSS (Galileo)
// Open Service Signal-In-Space Interface Control Document, (c) European Union;
// used and stored under its Annex H authorisation (source acknowledged).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gnss {

constexpr int GAL_E1_CODE_CHIPS = 4092;
constexpr int GAL_E1_PRN_MAX = 50;
constexpr int GAL_CS25_CHIPS = 25;

std::vector<int8_t> gal_e1b_code(int prn);   // PRN 1-50, 4092 chips; empty otherwise
std::vector<int8_t> gal_e1c_code(int prn);   // PRN 1-50, 4092 chips
std::vector<int8_t> gal_e1c_secondary();     // CS25 (Table 20: 380AD90 = 0011100000001010110110010)

// CodeFn-shaped (signals.hpp: std::vector<int8_t> (*)(int prn, bool pilot)):
// primary = pilot ? E1-C : E1-B; secondary = CS25 for the pilot of PRN 1-50,
// empty for E1-B or an unknown PRN
std::vector<int8_t> gal_e1_primary(int prn, bool pilot);
std::vector<int8_t> gal_e1_secondary(int prn, bool pilot);

// The ICD prints no per-code check values for E1: every code's CRC-32 (of the
// attachment's chips, computed by the research) and balance (2046 ones), E1-B
// != E1-C, CS25 = the ICD's own binary example (3.5.1).
// *why = the result line (why may be null)
bool codes_gal_selftest(std::string* why);

}  // namespace gnss
