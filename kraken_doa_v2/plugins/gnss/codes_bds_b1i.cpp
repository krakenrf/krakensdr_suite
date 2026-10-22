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

// the library's own test (Gold-code properties, the research's first / last 11
// chips of every PRN, NH) plus the B1I specifics the receiver relies on: the
// first 24 chips of the research's check table (b1i_code_checkvalues.txt, its
// hex column - an independent rendering of the same codes), NH on exactly the
// D1 PRNs, the row's carrier / chip rate / one period = 2400 samples
bool selftest(std::string* why) {
    std::string w;
    if (!codes_bds_selftest(&w)) {
        *why = w;
        return false;
    }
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
    *why = w + "; B1I hex check values, NH on D1 PRNs only";
    return true;
}

const CodeReg reg_codes_bds_b1i(Sig::BDS_B1I, bds_b1i_primary, bds_b1i_secondary);
const SelftestReg st_codes_bds_b1i("codes_bds_b1i", selftest);

}  // namespace codes_bds_b1i_impl
}  // namespace
}  // namespace gnss
