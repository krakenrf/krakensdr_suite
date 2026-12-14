// GPS L1C's codes into the signal registry (signals.hpp): the pilot (L1CP) and
// data (L1CD) Weil codes and the L1CO overlay of codes_l1c.hpp (IS-GPS-800J
// 3.2.2.1, Tables 3.2-2 / 3.2-3), PRN 1-32 (the row's range; GPS III / IIIF send
// L1C - 10 satellites in 2026, PRNs re-assigned now and then: every PRN is
// searched, but only beside its satellite's C/A, AcqAid::ONLY). The pilot replica
// keeps the 29 BOC(1,1) chips of each 33 and 0 on the four TMBOC BOC(6,1) ones
// (IS-GPS-800J 3.3: ~0.7 % of their power lies inside 2.4 MHz). Data on: CNAV-2
// (nav_cnav2.cpp).

#include "codes_l1c.hpp"
#include "signals.hpp"

namespace gnss {
namespace {
namespace codes_gps_l1c_impl {

std::vector<int8_t> l1c(int prn, bool pilot) {
    std::vector<int8_t> c = l1c_primary(prn, pilot);
    if (pilot)
        for (size_t i = 0; i < c.size(); i++)
            if (l1cp_boc61_chip(static_cast<int>(i))) c[i] = 0;
    return c;
}

void tune(SigDef& d) { d.data = true; }   // CNAV-2: the data code's prompt for nav_cnav2.cpp

bool selftest(std::string* why) {
    if (!codes_l1c_selftest(why)) return false;
    const auto p = primary_code(Sig::GPS_L1C, 4, true), d = primary_code(Sig::GPS_L1C, 4, false);
    int zeros = 0;
    for (int8_t v : p) zeros += v == 0;
    if (zeros != 1240 || d.size() != 10230 || secondary_code(Sig::GPS_L1C, 4, true).size() != 1800 || !primary_code(Sig::GPS_L1C, 64).empty()) {
        *why = "GPS L1C: the registered pilot's TMBOC mask (1240 chips), data code or overlay";
        return false;
    }
    *why += "; GPS L1C registered (the pilot's 1240 TMBOC chips masked)";
    return true;
}

const CodeReg reg_codes_gps_l1c(Sig::GPS_L1C, l1c, l1c_secondary);
const SigTuneReg tune_codes_gps_l1c(Sig::GPS_L1C, tune);
const SelftestReg st_codes_gps_l1c("codes_gps_l1c", selftest);

}  // namespace codes_gps_l1c_impl
}  // namespace
}  // namespace gnss
