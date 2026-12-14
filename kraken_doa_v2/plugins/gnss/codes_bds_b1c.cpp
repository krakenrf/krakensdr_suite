// BeiDou B1C's codes into the signal registry (signals.hpp): the data and pilot
// primary codes and the pilot's 1800-chip secondary code of codes_bds.cpp
// (BDS-SIS-ICD-B1C-1.0 5.2, Tables 5-2..5-4) for Sig::BDS_B1C. Every PRN 1-63
// is searched: the BDS PRNs were re-assigned in April 2026 (IGSMAIL-8677 ..
// 8688: BDS-3 IGSO on C06-C08, MEO on C11-C14, C19-C42 ...), so no list of
// today's B1C transmitters is built in - the B-CNAV1 almanac narrows the search
// once it is in (nav_bcnav1.cpp -> NavCtx::alm). The GEOs send no B1C: their
// codes exist, nothing answers them.

#include "codes_bds.hpp"
#include "signals.hpp"

namespace gnss {
namespace {
namespace codes_bds_b1c_impl {

// the BeiDou code library's own test (B1C's 378 ICD check values, B1I's Gold codes, NH):
// once, here (codes_bds_b1i.cpp tests only the B1I specifics - both ran it until the merge)
bool selftest(std::string* why) { return codes_bds_selftest(why); }

const CodeReg reg_codes_bds_b1c(Sig::BDS_B1C, bds_b1c_primary, bds_b1c_secondary);
const SelftestReg st_codes_bds_b1c("codes_bds_b1c", selftest);

}  // namespace codes_bds_b1c_impl
}  // namespace
}  // namespace gnss
