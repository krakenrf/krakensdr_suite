// QZSS's codes into the signal registry (signals.hpp): L1C/A, L1C/B and L1S
// from codes_qzs.hpp (IS-QZSS-PNT-006 Table 3.2.2-1, IS-QZSS-L1S-009 Table
// 3.2.2-1), L1C pilot / data + the L1CO overlay from codes_l1c.hpp
// (IS-QZSS-PNT-006 3.2.3), and the QZSS rows' tuning.
//
// - L1C/A 193-201 (198 / 202 are the table's non-standard codes, "used in case
//   of system errors": not searched). 193 = QZS-1 (retired 2023, in the old
//   recordings; PNT-006 lists 193 as TBD), 197 = QZS-5 (lost) - searched all
//   the same: a later satellite may take them
// - L1C/B 203-206: the C/A-family code, the receiver applies the BOC(1,1)
//   subcarrier (SigDef::mod); 203 / 204 / 205 / 206 = the satellites of C/A
//   196 / 197 / 200 / 201 (signals.cpp KEY_MAP) - a satellite sends one of the
//   two (PNT-006 Table 3.1.1-1 notes), the receiver never tracks both
// - L1S 183-186, 189 (183 = QZS-1's): searched only beside its satellite's
//   ranging signal (AcqAid::ONLY - every L1S satellite sends L1C/A or L1C/B,
//   which gives the Doppler; a blind 1 ms search per L1S PRN would only take
//   budget from GPS). Its messages: nav_sbas.cpp (the SBAS framing)
// - L1C 193-201 (not 198): the pilot replica keeps the 29 BOC(1,1) chips of
//   each 33 and 0 on the four TMBOC BOC(6,1) chips (IS-QZSS-PNT-006 3.1.3.2,
//   Fig. 3.1.3-4: the BOC(6,1) chips keep ~0.7 % of their power in 2.4 MHz -
//   matched to what is in band; on air +0.47 dB against no mask, codes_l1c.hpp)
//   - QZS-1 (193) sent plain BOC(1,1) on every pilot chip (IS-QZSS-PNT-005
//   3.1.3, L1C (2)): its replica unmasked. Data on: nav_cnav2.cpp decodes CNAV-2

#include "codes_l1c.hpp"
#include "codes_qzs.hpp"
#include "signals.hpp"

#include <cstdio>

namespace gnss {
namespace {
namespace codes_qzss_impl {

bool ca_prn(int prn) { return prn >= 193 && prn <= 202 && prn != 198 && prn != 202; }

std::vector<int8_t> ca(int prn, bool) { return ca_prn(prn) ? qzs_ca_code(prn) : std::vector<int8_t>{}; }
std::vector<int8_t> cb(int prn, bool) { return qzs_is_l1cb(prn) ? qzs_ca_code(prn) : std::vector<int8_t>{}; }
std::vector<int8_t> l1s(int prn, bool) { return qzs_l1s_g2_delay(prn) >= 0 ? qzs_ca_code(prn) : std::vector<int8_t>{}; }

// the pilot with its TMBOC chips zeroed (none for QZS-1's plain BOC), the data as it is
std::vector<int8_t> l1c(int prn, bool pilot) {
    if (!ca_prn(prn)) return {};
    std::vector<int8_t> c = l1c_primary(prn, pilot);
    if (pilot && prn != 193)
        for (size_t i = 0; i < c.size(); i++)
            if (l1cp_boc61_chip(static_cast<int>(i))) c[i] = 0;
    return c;
}
std::vector<int8_t> l1c_sec(int prn, bool pilot) { return ca_prn(prn) ? l1c_secondary(prn, pilot) : std::vector<int8_t>{}; }

// L1C/B: searched in the deep passes only (10 ms coherent - fine frequency bins). Its BOC
// peak straddles the 2.4 MHz sample grid (up to 5.3 dB lost, the research's 2.1), so a 1
// ms search reads its C/N0 low (40 dB-Hz as < 37): the pull-in then sums 5 ms (an FLL of
// +-50 Hz, stable points every 100 Hz) against the 1 ms search's +-250 Hz - false locks
// 50-280 Hz off with the phase lock at 0.1. 16 scenes x 3 L1C/B satellites at 36-40 dB-Hz,
// 12 s: from pass 0 on 10-11 of 48 stayed unlocked, from pass 1 (4 ms, +-62 Hz bins) 5-6 of
// 47, deep only 0 of 32 - found later (median 7.6 s against 1.8 s). Tried (core, rejected): a
// 1 ms pull-in FLL (its C/N0 threshold 4-6 dB lower) 14 of 48 - at 37 dB-Hz its noise left
// the 10 ms Costas locking 50 Hz off; the carrier refined first (refine_freq) 11-14 of 48.
// A false lock is never dropped (its C/N0 holds): a watchdog for channels that never phase
// lock would let L1C/B start in pass 0 like L1C/A
void tune_cb(SigDef& d) {
    d.acq_from_pass = 2;
    d.retry_ms = 60000;
}
// the QZS are geosynchronous (QZO / GEO): one not found isn't about to rise - a deep
// search that missed is repeated after 60 s (as SBAS's), not 20: outside the Asia-Oceania
// sky every one misses, and each deep search of the QZSS list's 12 PRNs takes budget from
// GPS's; the QZSS list's share 0.25 (the row 0.5: with GPS 2 it took a fifth)
void tune_ca(SigDef& d) {
    d.retry_ms = 60000;
    d.acq_share = 0.25;
}
void tune_l1s(SigDef& d) {
    d.prn_lo = 183;   // QZS-1's (IS-QZSS-L1S-009 Table 3.2.2-1; on air in the 2021 / 2022 recordings)
    d.acq_aid = AcqAid::ONLY;
    // its 2 ms symbols allow no coherent block over 1 ms: 60 of them summed (a narrow search
    // beside the satellite's C/A costs little) - 20 found no L1S under ~35 dB-Hz
    d.acq_blocks_deep = 60;
}
void tune_l1c(SigDef& d) { d.data = true; }   // CNAV-2 (nav_cnav2.cpp): the data code's prompt for its decoder

// the registered codes: every searched PRN has its code, keys name the satellites
// (L1S 184 -> J02 = 194 ...), the L1C pilot's TMBOC chips are zero, the library's
// own check values (codes_qzs_selftest) hold
bool selftest(std::string* why) {
    char b[320];
    if (!codes_qzs_selftest(why)) return false;
    int n = 0;
    for (int p = 193; p <= 202; p++) {
        const bool want = ca_prn(p);
        if ((primary_code(Sig::QZS_CA, p).size() == 1023) != want || (primary_code(Sig::QZS_L1C, p, true).size() == 10230) != want) {
            snprintf(b, sizeof b, "QZSS PRN %d: L1C/A / L1C code %s", p, want ? "missing" : "registered (a non-standard code)");
            *why = b;
            return false;
        }
        n += want;
    }
    static const int l1s_key[][2] = {{183, 193}, {184, 194}, {185, 195}, {186, 196}, {189, 199}};
    for (const auto& k : l1s_key)
        if (primary_code(Sig::QZS_L1S, k[0]).size() != 1023 || key_of(sig_def(Sig::QZS_L1S), k[0]) != sat_key(Sys::QZSS, k[1])) {
            snprintf(b, sizeof b, "QZSS L1S PRN %d: no code or not satellite %d", k[0], k[1]);
            *why = b;
            return false;
        }
    if (!primary_code(Sig::QZS_L1S, 187).empty() || primary_code(Sig::QZS_CB, 203).size() != 1023) {
        *why = "QZSS: L1S 187 has a code / L1C/B 203 none";
        return false;
    }
    const auto p = primary_code(Sig::QZS_L1C, 194, true), p1 = primary_code(Sig::QZS_L1C, 193, true);
    int zeros = 0, zeros1 = 0;
    for (int8_t v : p) zeros += v == 0;
    for (int8_t v : p1) zeros1 += v == 0;
    if (zeros != 1240 || zeros1 != 0 || secondary_code(Sig::QZS_L1C, 194, true).size() != 1800 ||
        !secondary_code(Sig::QZS_L1C, 194, false).empty()) {
        snprintf(b, sizeof b, "QZSS L1C: %d pilot chips masked (IS-GPS-800J 3.3: 1240), QZS-1 %d (0), or the overlay", zeros, zeros1);
        *why = b;
        return false;
    }
    snprintf(b, sizeof b, "%s; registered: L1C/A + L1C %d PRNs, L1C/B 203-206, L1S 183-186 / 189 (keys J01-J04, J07)", why->c_str(), n);
    *why = b;
    return true;
}

const CodeReg reg_codes_qzss_ca(Sig::QZS_CA, ca);
const CodeReg reg_codes_qzss_cb(Sig::QZS_CB, cb);
const CodeReg reg_codes_qzss_l1s(Sig::QZS_L1S, l1s);
const CodeReg reg_codes_qzss_l1c(Sig::QZS_L1C, l1c, l1c_sec);
const SigTuneReg tune_codes_qzss_ca(Sig::QZS_CA, tune_ca);
const SigTuneReg tune_codes_qzss_cb(Sig::QZS_CB, tune_cb);
const SigTuneReg tune_codes_qzss_l1s(Sig::QZS_L1S, tune_l1s);
const SigTuneReg tune_codes_qzss_l1c(Sig::QZS_L1C, tune_l1c);
const SelftestReg st_codes_qzss("codes_qzss", selftest);

}  // namespace codes_qzss_impl
}  // namespace
}  // namespace gnss
