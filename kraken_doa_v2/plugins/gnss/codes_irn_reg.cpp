// NavIC (IRNSS) SPS: the ranging codes of codes_irn.cpp registered with the
// receiver (signals.hpp) - L5 SPS, C/A-family Gold codes PRN 1-14 - and the
// library's self-test (ISRO-IRNSS-ICD-SPS-1.1 Table 7, ISRO-NAVIC-ICD-SPS-L1-1.0
// Tables 7-9)

#include "codes_irn.hpp"
#include "eph.hpp"
#include "signals.hpp"

#include <cmath>

namespace gnss {

namespace {
namespace codes_irn_reg_impl {

const CodeReg reg_codes_irn_reg_l5(Sig::IRN_L5, irn_l5_primary);
// L5: GPS C/A's tracking, but its coarse finds refined before the pull-in and its false locks
// pulled in again (SigDef::pull_refine) - found 58-63 Hz off at 33-37 dB-Hz, 9 of 60 channels
// sat 50-100 Hz off for good (no phase lock, no ephemeris; GPS keeps its behaviour)
// A second signal of a PRN counts when it is found twice in a row (SigDef::second_twice): every
// NavIC satellite's Doppler lies inside the other's +-1.5 kHz second-signal search (GEO / IGSO),
// their cross-correlations' sum gave one-off peaks just over the threshold - 3 "spoofing" alarms
// in 900 s of a clean sky, 6 PRNs flagged on the real 2019 recording
void tune_l5(SigDef& d) {
    d.pull_refine = true;
    d.second_twice = true;
}
const SigTuneReg tune_codes_irn_reg_l5(Sig::IRN_L5, tune_l5);
// L1 SPS: the data / pilot IZ4 codes, the pilot's 1800-chip overlay (the loops' component's
// secondary code)
const CodeReg reg_codes_irn_reg_l1(Sig::IRN_L1, irn_l1_primary, irn_l1_secondary);
const SelftestReg st_codes_irn_reg("codes_irn", codes_irn_selftest);

// L1 SPS's satellites before anything of them was decoded: NVS-01 (I10) on its GEO slot,
// 129.5 deg E (the research's 2026 slots: 129.5-129.6 deg E, inclination 1.9 deg - its
// Doppler +-52 Hz at L1 from Auckland, so +-300 Hz holds it with the fix's clock). A
// geostationary Kepler set: e = 0, i = 0, n = Earth's rotation (dn takes up the rest), so
// sat_pos's longitude omega0 + omega + M - OMEGA_E toe stays the slot's at any time
double nominal_l1(int prn, Eph* e) {
    if (prn != 10) return 0;   // (I11 = NVS-02 is stranded in GTO; I12-I14 aren't launched)
    constexpr double A = 42164170.0;   // the geostationary radius, m
    *e = Eph{};
    e->key = sat_key(Sys::IRN, prn);
    e->sys = Sys::IRN;
    e->kind = Eph::Kind::KEPLER;
    e->sqrta = std::sqrt(A);
    e->dn = OMEGA_E - std::sqrt(MU / (A * A * A));
    e->omega0 = 129.5 * M_PI / 180;
    e->toe = e->toc = 0;
    return 300;
}

// L1 SPS is sent by the NVS series only (NVS-01 = I10, NVS-02 = I11 - stranded in GTO; the
// L1 ICD's PRNs 1-64 share the IDs of L5), none of the 1-9 of the first generation. Searched
// only once the receiver has its own fix, around the Doppler its orbit predicts there (the
// nominal slot above until an ephemeris came), never blind and never with the slot under the
// horizon (AcqAid::FIX): NVS-01's L1 is unconfirmed in 2026, and a blind search of this 10 ms
// BOC code costs ~30 GPS ones - beside GPS on L1 that slowed GPS's cold start (a scene's first
// fix 40 -> 52 s, two satellites fewer in it) and found NVS-01 once in a minute; aided (+-300
// Hz) one search costs ~3000 FFTs: every ~6 s with a third of the budget, again 5 s after a miss
void tune_l1(SigDef& d) {
    d.prn_lo = 10;
    d.prn_hi = 14;
    d.acq_share = 1;
    d.acq_aid = AcqAid::FIX;
    d.retry_ms = 5000;
    d.nominal = nominal_l1;
    d.pull_refine = true;
    d.second_twice = true;
}
const SigTuneReg tune_codes_irn_reg_l1(Sig::IRN_L1, tune_l1);

}  // namespace codes_irn_reg_impl
}  // namespace

}  // namespace gnss
