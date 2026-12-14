// GLONASS L1OF (FDMA) ranging code and time mark (ICD GLONASS L1, L2 ed. 5.1,
// 2008: 3.3.2.1, 3.3.2.2, 4.3). Chips: +1 / -1, chip 0 first, logic 0 -> +1
// (the ICD gives no level mapping; the receiver resolves the polarity from the
// time mark / relative code anyway).
//
// Every satellite sends the SAME 511-chip code (0.511 Mchip/s, 1 ms); they are
// told apart by the carrier f_k = 1602 MHz + k * 562.5 kHz only. The code
// register restarts every 1 ms, aligned to the satellite's time scale.
//
// The 2 s string (4.3.3, Fig. 3.6) = 200 symbols of 10 ms, each symbol 10 code
// periods, every edge on a code-period edge:
//   symbols   0..169 (1.7 s): 85 bits of 20 ms, bit 85 (an idle 0) first, then
//             bits 84..1 (data MSB first, the last 8 = Hamming check bits). The
//             bits are relative-coded (c_85 = 0, c_i = b_i xor c_(i+1)) and each
//             relative bit c is sent as the meander pair (c, not c).
//   symbols 170..199 (0.3 s): the time mark (glo_time_mark), a 31-chip
//             m-sequence shortened to 30; its 31st chip (0) is the first symbol
//             of the next string (the idle bit).
// The trailing edge of the time mark = an even second of the satellite's day
// (Moscow time, UTC(SU) + 3 h), so every string starts at an even second.
// Superframe 150 s = 5 frames of 30 s = 15 strings each.
// Seen on air (4 satellites, 2 recordings): the time mark matches glo_time_mark,
// the symbols after it are 0 1 (the idle bit's pair), every data pair is (c, not c).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gnss {

constexpr int GLO_CODE_CHIPS = 511;
constexpr double GLO_CHIP_HZ = 511e3;
constexpr int GLO_CODE_MS = 1;
constexpr int GLO_SYMBOL_MS = 10;            // meander half-bit / time-mark chip
constexpr int GLO_BIT_MS = 20;               // one data bit = two symbols (c, not c)
constexpr int GLO_STRING_MS = 2000;
constexpr int GLO_STRING_SYMBOLS = 200;
constexpr int GLO_STRING_BITS = 85;          // bits 85..1, bit 85 = idle 0
constexpr int GLO_DATA_SYMBOLS = 170;        // 1.7 s: 85 bits x 2
constexpr int GLO_TIME_MARK_SYMBOLS = 30;    // 0.3 s
constexpr int GLO_STRING_HAMMING_BITS = 8;   // bits 8..1
constexpr int GLO_FRAME_STRINGS = 15;
constexpr int GLO_SUPERFRAME_FRAMES = 5;
constexpr int GLO_K_MIN = -7;                // FDMA channels (ICD 3.3.1.1, satellites after 2005)
constexpr int GLO_K_MAX = 6;

// The ranging code (3.3.2.1, Fig. 3.2): G(X) = 1 + X^5 + X^9, nine stages from
// all ones every period, shift 1 -> 9, feedback stage 5 xor stage 9, output stage 7
std::vector<int8_t> glo_l1of_code();

// The time mark (3.3.2.2): 111110001101110101000010010110 (g(x) = 1 + x^3 + x^5,
// a_n = a_(n-3) xor a_(n-5) from 11111), 30 symbols of 10 ms, first symbol first
std::vector<int8_t> glo_time_mark();

// CodeFn-shaped (signals.hpp: std::vector<int8_t> (*)(int prn, bool pilot)), the
// "PRN" being the channel k: glo_l1of_code() for k = GLO_K_MIN..GLO_K_MAX, empty
// otherwise; pilot ignored. No secondary code (the 10 ms meander / time mark are
// symbols, not a fixed per-period code).
std::vector<int8_t> glo_l1of_primary(int k, bool pilot);

// ICD check value "111111100" (the code's first 9 chips), m-sequence balance and
// two-valued autocorrelation, the time mark = the ICD's printed string.
// *why = the result line (why may be null)
bool codes_glo_selftest(std::string* why);

}  // namespace gnss
