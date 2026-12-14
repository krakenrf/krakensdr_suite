// Galileo E1's codes into the signal registry (signals.hpp): E1-B (data, I/NAV) and
// E1-C (pilot) of codes_gal.cpp - the ICD attachments' memory codes, 4092 chips at
// 1.023 Mchip/s - and E1-C's CS25 secondary code (the loops' component's). Every SVID
// 1-36 is searched (the Galileo SVIDs; 37-50 are defined but unassigned): the GSC lists
// 28 usable satellites in 2026, the decoder's health bits (E1-B HS / DVS) and almanacs
// say which - no list of today's built in. The library's own test and the OSNMA crypto
// primitives' known answers register here too (crypto.cpp is a library without one).

#include "codes_gal.hpp"
#include "crypto.hpp"
#include "signals.hpp"

namespace gnss {
namespace {
namespace codes_gal_reg_impl {

bool selftest(std::string* why) {
    if (!codes_gal_selftest(why)) return false;
    // the registered pair: E1-B for the data, E1-C + CS25 for the pilot (the loops'), 4092 chips
    const auto b = primary_code(Sig::GAL_E1, 11, false), c = primary_code(Sig::GAL_E1, 11, true);
    const auto s = secondary_code(Sig::GAL_E1, 11, true);
    if (b != gal_e1b_code(11) || c != gal_e1c_code(11) || s.size() != 25 || !secondary_code(Sig::GAL_E1, 11, false).empty() ||
        !primary_code(Sig::GAL_E1, 51, true).empty()) {
        *why = "Galileo E1: the registered E1-B / E1-C / CS25";
        return false;
    }
    *why += "; registered (E1-B data, E1-C pilot + CS25)";
    return true;
}

bool crypto(std::string* why) { return gnss::crypto::crypto_selftest(why); }

const CodeReg reg_codes_gal_reg_e1(Sig::GAL_E1, gal_e1_primary, gal_e1_secondary);
const SelftestReg st_codes_gal_reg("codes_gal", selftest);
const SelftestReg st_codes_gal_reg_crypto("crypto", crypto);

}  // namespace codes_gal_reg_impl
}  // namespace
}  // namespace gnss
