// QZSS L1C/A, L1C/B and L1S ranging codes (IS-QZSS-PNT-006 3.2.2,
// IS-QZSS-L1S-009 3.2.2): G2 settings of the C/A family

#include "codes_qzs.hpp"

#include "codes_ca.hpp"

#include <cstdio>

namespace gnss {

namespace {
namespace codes_qzs_impl {

struct CaRow {
    int16_t prn, delay;   // G2 delay (chips)
    uint16_t init;        // initial G2 setting (octal, leading digit = chip 0)
    uint16_t first10;     // first 10 chips (octal, leading digit = chip 0)
};

// <generated name="qzs_ca"> tests/codes/make_tables.py: IS-QZSS-PNT-006 Table 3.2.2-1 (L1C/A 193-202, L1C/B 203-206)
const CaRow qzs_ca[] = {
    {193, 339, 01050, 00727},  // L1C/A
    {194, 208, 01607, 00170},  // L1C/A
    {195, 711, 01747, 00030},  // L1C/A
    {196, 189, 01305, 00472},  // L1C/A
    {197, 263, 00540, 01237},  // L1C/A
    {198, 537, 01363, 00414},  // (non-standard code)
    {199, 663, 00727, 01050},  // L1C/A
    {200, 942, 00147, 01630},  // L1C/A
    {201, 173, 01206, 00571},  // L1C/A
    {202, 900, 01045, 00732},  // (non-standard code)
    {203, 30, 00476, 01301},  // L1C/B
    {204, 500, 00604, 01173},  // L1C/B
    {205, 935, 01757, 00020},  // L1C/B
    {206, 556, 01330, 00447},  // L1C/B
};
// </generated>

// <generated name="qzs_l1s"> tests/codes/make_tables.py: IS-QZSS-L1S-009 Table 3.2.2-1
const CaRow qzs_l1s[] = {
    {183, 144, 00215, 01562},  // L1S
    {184, 476, 01003, 00774},  // L1S
    {185, 193, 01454, 00323},  // L1S
    {186, 109, 01665, 00112},  // L1S
    {189, 87, 00307, 01470},  // L1S
};
// </generated>

template <size_t N>
const CaRow* find_row(const CaRow (&t)[N], int prn) {
    for (const CaRow& r : t)
        if (r.prn == prn) return &r;
    return nullptr;
}

const CaRow* row_any(int prn) {
    const CaRow* r = find_row(qzs_ca, prn);
    return r ? r : find_row(qzs_l1s, prn);
}

}  // namespace codes_qzs_impl
}  // namespace

int qzs_ca_g2_delay(int prn) {
    const auto* r = codes_qzs_impl::find_row(codes_qzs_impl::qzs_ca, prn);
    return r ? r->delay : -1;
}

int qzs_l1s_g2_delay(int prn) {
    const auto* r = codes_qzs_impl::find_row(codes_qzs_impl::qzs_l1s, prn);
    return r ? r->delay : -1;
}

bool qzs_is_l1cb(int prn) { return prn >= 203 && prn <= 206; }

int qzs_ca_partner(int prn) {
    // IS-QZSS-PNT-006 Table 3.1.1-1 notes: L1C/A and L1C/B are sent exclusively
    static const int16_t pairs[4][2] = {{196, 203}, {197, 204}, {200, 205}, {201, 206}};
    for (const auto& p : pairs) {
        if (p[0] == prn) return p[1];
        if (p[1] == prn) return p[0];
    }
    return 0;
}

std::vector<int8_t> qzs_ca_code(int prn) {
    const auto* r = codes_qzs_impl::row_any(prn);
    return r ? ca_family_code_init(r->init) : std::vector<int8_t>{};
}

std::vector<int8_t> qzs_ca_primary(int prn, bool) { return qzs_ca_code(prn); }

bool codes_qzs_selftest(std::string* why) {
    using namespace codes_qzs_impl;
    std::string sink;
    if (!why) why = &sink;
    char b[128];
    if (ca_family_first10(ca_family_code_delay(5)) != 01440) {
        *why = "C/A family: GPS PRN 1 (G2 delay 5) first 10 chips are not IS-GPS-200's 1440";
        return false;
    }
    int n = 0;
    auto check = [&](const CaRow& r) {
        const auto by_init = ca_family_code_init(r.init);
        const auto by_delay = ca_family_code_delay(r.delay);
        const int f = ca_family_first10(by_init);
        if (f != r.first10 || by_init != by_delay) {
            snprintf(b, sizeof b, "QZSS PRN %d: first 10 chips %04o (ICD %04o), %s", r.prn, f, r.first10,
                     by_init == by_delay ? "delay form agrees" : "G2 delay and initial setting disagree");
            *why = b;
            return false;
        }
        n++;
        return true;
    };
    for (const CaRow& r : qzs_ca)
        if (!check(r)) return false;
    for (const CaRow& r : qzs_l1s)
        if (!check(r)) return false;
    if (!qzs_ca_code(192).empty() || !qzs_ca_code(207).empty() || qzs_ca_g2_delay(183) != -1) {
        *why = "QZSS: a code for a PRN outside the tables";
        return false;
    }
    if (!ca_family_code_init(0).empty() || !ca_family_code_init(1024).empty() || !ca_family_code_delay(1023).empty()) {
        *why = "C/A family: a code for an invalid G2 setting / delay";
        return false;
    }
    snprintf(b, sizeof b, "QZSS L1C/A + L1C/B 193-206, L1S: %d PRNs, delay / initial G2 / first 10 chips agree", n);
    *why = b;
    return true;
}

}  // namespace gnss
