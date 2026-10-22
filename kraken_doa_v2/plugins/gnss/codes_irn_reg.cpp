// NavIC (IRNSS) SPS: the ranging codes of codes_irn.cpp registered with the
// receiver (signals.hpp) - L5 SPS, C/A-family Gold codes PRN 1-14 - and the
// library's self-test (ISRO-IRNSS-ICD-SPS-1.1 Table 7, ISRO-NAVIC-ICD-SPS-L1-1.0
// Tables 7-9)

#include "codes_irn.hpp"
#include "signals.hpp"

namespace gnss {

namespace {
namespace codes_irn_reg_impl {

const CodeReg reg_codes_irn_reg_l5(Sig::IRN_L5, irn_l5_primary);
const SelftestReg st_codes_irn_reg("codes_irn", codes_irn_selftest);

}  // namespace codes_irn_reg_impl
}  // namespace

}  // namespace gnss
