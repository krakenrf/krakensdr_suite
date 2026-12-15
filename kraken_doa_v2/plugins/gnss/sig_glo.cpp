// GLONASS L1OF in the receiver: its code registered for every FDMA channel
// (codes_glo.hpp has the code itself) and the code's self-test. One 511-chip
// code for every satellite (ICD 5.1 3.3.2.1): the "PRN" of Sig::GLO_G1 is the
// channel k, the receiver searches each k inside the band as a target of its
// own at carrier_of(k) (signals.cpp: 1602 MHz + k x 562.5 kHz). k = -7..+6 are
// the ICD's (satellites launched after 2005); +7 is in use too (R28, a K1B on
// test in 2026 - the research's constellation table), so the code is given
// for -7..+7, the row's range. No secondary code: the 10 ms meander and the
// time mark are symbols - nav_glo.cpp's decoder wipes them (NavDec::wipe).

#include "codes_glo.hpp"
#include "signals.hpp"

namespace gnss {
namespace {
namespace sig_glo_impl {

std::vector<int8_t> g1_code(int k, bool) { return k >= -7 && k <= 7 ? glo_l1of_code() : std::vector<int8_t>{}; }

// a channel a deep or aided search missed is searched again after 5 s, not 20: a window
// holds 4 channels, and a satellite blocked for a few seconds came back up to 20 s after
// its signal (the verification's scene: off 12-20 s, found again at 39.5 s)
void tune(SigDef& d) { d.retry_ms = 5000; }

bool selftest(std::string* why) {
    if (!codes_glo_selftest(why)) return false;
    // every channel of the row gets the code, none outside it
    const SigDef& d = sig_def(Sig::GLO_G1);
    for (int k = d.prn_lo - 1; k <= d.prn_hi + 1; k++) {
        const bool in = k >= d.prn_lo && k <= d.prn_hi;
        if (primary_code(Sig::GLO_G1, k).size() != (in ? static_cast<size_t>(GLO_CODE_CHIPS) : 0u)) {
            *why = "GLONASS: the code registered for channel k " + std::to_string(k) + (in ? " is missing" : " shouldn't be");
            return false;
        }
    }
    *why += "; registered for k " + std::to_string(d.prn_lo) + "..+" + std::to_string(d.prn_hi);
    return true;
}

const CodeReg reg_sig_glo_g1(Sig::GLO_G1, g1_code);
const SigTuneReg tune_sig_glo_g1(Sig::GLO_G1, tune);
const SelftestReg st_codes_glo("codes_glo", selftest);

}  // namespace sig_glo_impl
}  // namespace
}  // namespace gnss
