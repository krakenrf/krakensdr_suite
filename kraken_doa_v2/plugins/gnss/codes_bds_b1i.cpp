// BeiDou B1I ranging codes registered for the receiver (codes_bds.hpp builds
// them): 2046-chip truncated Gold codes, PRN 1-63 (BDS-SIS-ICD-B1I-3.0 4.3,
// Table 4-1), the 20-chip NH code as the secondary code of the D1 satellites
// (MEO / IGSO; ICD 5.2.1) and none on the D2 GEOs (PRN 1-5, 59-63 - Table 4-1).
// The receiver syncs the NH code from the prompts' signs and wipes it: the D1
// decoder (nav_d1d2.cpp) then gets 20 ms bits starting at the NH code's chip 0.

#include "codes_bds.hpp"
#include "signals.hpp"

#include <cstdio>

namespace gnss {
namespace {
namespace codes_bds_b1i_impl {

// the B1I specifics the receiver relies on (the library's own test - Gold-code
// properties, the research's first / last 11 chips of every PRN, NH - runs once,
// from codes_bds_b1c.cpp): the first 24 chips of the research's check table
// (b1i_code_checkvalues.txt, its hex column - an independent rendering of the same
// codes), NH on exactly the D1 PRNs, the row's carrier / chip rate / one period =
// 2400 samples
bool selftest(std::string* why) {
    static const struct {
        int prn;
        uint32_t first24;
    } HEX[] = {{1, 0x65B6CD}, {2, 0x926238}, {3, 0x698842}, {4, 0x947D7F}, {6, 0x6A4409}, {19, 0x52D467}, {38, 0xDFB6AC}, {63, 0xF1ED21}};
    for (const auto& h : HEX) {
        const auto c = bds_b1i_primary(h.prn, false);
        uint32_t v = 0;
        for (size_t i = 0; i < 24 && i < c.size(); i++) v = (v << 1) | (c[i] < 0 ? 1u : 0u);
        if (c.size() != BDS_B1I_CODE_CHIPS || v != h.first24) {
            char b[96];
            snprintf(b, sizeof b, "B1I PRN %d: first 24 chips %06X, expected %06X", h.prn, static_cast<unsigned>(v),
                     static_cast<unsigned>(h.first24));
            *why = b;
            return false;
        }
    }
    for (int prn = 1; prn <= BDS_PRN_MAX; prn++) {
        const size_t nh = bds_b1i_secondary(prn, false).size();
        if (nh != (bds_b1i_is_geo(prn) ? 0u : static_cast<size_t>(BDS_B1I_NH_CHIPS))) {
            *why = "B1I PRN " + std::to_string(prn) + ": the NH code on a D2 GEO / missing on a D1 satellite";
            return false;
        }
    }
    const SigDef& d = sig_def(Sig::BDS_B1I);
    if (d.carrier_hz != 1561.098e6 || d.chip_hz != 2.046e6 || d.chips != BDS_B1I_CODE_CHIPS || period_samples(d) != 2400) {
        *why = "the B1I row's carrier / chip rate / period";
        return false;
    }
    *why = "B1I hex check values, NH on D1 PRNs only, the row";
    return true;
}

// The replica's band (acquisition + tracking): +-1.04 MHz, not the 2.4 MHz's
// +-1.2. The monitor finds and notches lines in the inner 7/8 of the band only
// (+-1.05 MHz: the edges roll off - monitor.cpp), so a CW between that and the
// edge stayed inside every correlation: on the Pocket SDR recording (Tokyo,
// 2022-01-14) its 24 MHz x 65 = 1560.000 MHz reference spur (-1.098 MHz, J/N
// ~+1 dB) lifted whole Doppler rows of the second-signal searches over their
// threshold - "two signals of one PRN" for 5 of 12 genuine satellites,
// SPOOFING LIKELY. Costs 0.28 dB of B1I's power with a flat band (BPSK(2):
// 83 % within +-1.2 MHz, 78 % within +-1.04); the RTL's own filter passes
// little of what is cut
void tune(SigDef& d) { d.rep_bw_hz = 1.04e6; }

const CodeReg reg_codes_bds_b1i(Sig::BDS_B1I, bds_b1i_primary, bds_b1i_secondary);
const SigTuneReg tune_codes_bds_b1i(Sig::BDS_B1I, tune);
const SelftestReg st_codes_bds_b1i("codes_bds_b1i", selftest);

}  // namespace codes_bds_b1i_impl
}  // namespace
}  // namespace gnss
