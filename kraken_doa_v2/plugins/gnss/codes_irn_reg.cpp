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
// L1 SPS: the data / pilot IZ4 codes, the pilot's 1800-chip overlay (the loops' component's
// secondary code)
const CodeReg reg_codes_irn_reg_l1(Sig::IRN_L1, irn_l1_primary, irn_l1_secondary);
const SelftestReg st_codes_irn_reg("codes_irn", codes_irn_selftest);

// L1 SPS is sent by the NVS series only (NVS-01 = I10, NVS-02 = I11 - stranded in GTO; the
// L1 ICD's PRNs 1-64 share the IDs of L5): searched on PRN 10-14, not on the 1-9 of the
// first-generation satellites, which have no L1 payload - a blind search of a 10 ms BOC
// code costs ~30 GPS ones, every pass, beside GPS on L1
// Its own acquisition list with a small share: in GPS's list (the GPS scheduler kept, GPS's
// output as before) each blind search held GPS's next pass back for its credit - up to ~28 s
// per PRN (a 24000-point code over 401 Doppler bins); in its own list the budget is shared
// (0.1 of it while it has PRNs to search)
void tune_l1(SigDef& d) {
    d.prn_lo = 10;
    d.prn_hi = 14;
    d.acq_share = 0.1;
}
const SigTuneReg tune_codes_irn_reg_l1(Sig::IRN_L1, tune_l1);

}  // namespace codes_irn_reg_impl
}  // namespace

}  // namespace gnss
