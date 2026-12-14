#pragma once

// QZSS LNAV's own subframe 4 / 5 pages (IS-QZSS-PNT-006 4.1.2.6, Table 4.1.2-2:
// data ID 3, the content by the SV ID in the 6 bits after it) and the QZSS
// specifics of subframes 1-3 - shared by the decoder (nav_qzss.cpp: an
// LnavPageReg beside the core's LNAV decoder, nav_lnav.cpp) and the generator
// (tools/gen_qzss.hpp), so the two can't drift apart. Field n of IS-GPS-200's
// numbering: bits b .. b + n - 1 of the subframe (word-wise, as lnav_subframe).
//
// Pages read: SV ID 1-10 the QZS almanac (Table 4.1.2-10; e and i as differences
// from e_REF / i_REF - Table 4.1.2-15: QZO 0.06 / 0.25 semicircles, GEO / QGEO 0 /
// 0) -> NavCtx::alm (the other QZS's aided acquisition); 51 toa, WNa + the 6-bit
// health of PRN 193-202 (Table 4.1.2-12); 55 the special message (22 ASCII
// characters, or "SV configuration" when word 3's 16 bits are 0x2929 - 4.1.2.6.4);
// 56 / 61 Klobuchar (wide area / Japan area) + UTC(NICT) in GPS page 18's layout
// (Fig. 4.1.2-9): the leap seconds only (QZSS's ionosphere never goes into
// NavCtx::iu - the GPS satellites' does, finding 17 of the core review); 60
// QZNMA signature segments (counted: the public keys are given only on
// application to the Cabinet Office, IS-QZSS-SAS-001 7.3.5); 0 = test mode,
// "do not use" (4.1.1.4).

#include "eph.hpp"
#include "gnss.hpp"

#include <cstdint>
#include <string>

namespace gnss {

// SV ID (almanac / pages) <-> the satellite: SV ID = C/A PRN - 192 (Table 3.2.1-1;
// the L1C/B PRNs share their satellite's SV ID). 7 / 8 = GEO (QZS-3 / QZS-6),
// 9 = QGEO (QZS-7), the others QZO
inline int qzs_svid_key(int svid) { return sat_key(Sys::QZSS, 192 + svid); }
inline bool qzs_svid_geo(int svid) { return svid == 7 || svid == 8 || svid == 9; }

struct QzsAlm {
    int svid = 0;
    double toa = 0;          // s of week (QZSST = GPST)
    double e = 0;            // the eccentricity (e_REF + the broadcast difference)
    double i0 = 0;           // rad (i_REF + delta i)
    double omegadot = 0;     // rad / s
    double sqrta = 0;
    double omega0 = 0, omega = 0, m0 = 0;   // rad
    double af0 = 0, af1 = 0;
    int health = 0;          // 8 bits: 3-bit L1 health + 5-bit signal health (Table 4.1.2-11)
};
// encode / decode a page (sfid 4 or 5, tow = the HOW's TOW count of the NEXT subframe):
// the TLM / HOW too; the 10 x 24 source bits
void qzs_alm_build(const QzsAlm& a, int sfid, int tow, uint32_t d[10]);
bool qzs_alm_parse(const uint32_t d[10], QzsAlm* a);   // data ID 3, SV ID 1-10
// the almanac as an orbit (Kind KEPLER, toe = toc = toa, no harmonics - Table 5.7.1-4)
Eph qzs_alm_eph(const QzsAlm& a);
// SV ID 51: toa, WNa (8 bits), health[i] of PRN 193 + i (6 bits; 196 / 197 / 200 / 201 or
// their L1C/B PRNs)
void qzs_p51_build(double toa, int wna, const int health[10], int sfid, int tow, uint32_t d[10]);
bool qzs_p51_parse(const uint32_t d[10], double* toa, int* wna, int health[10]);
// SV ID 56 (wide area) / 61 (Japan area): Klobuchar + UTC in page 18's layout
void qzs_iono_build(const IonoUtc& iu, int svid, int sfid, int tow, uint32_t d[10]);
// SV ID 55: 22 characters (the rest blank)
void qzs_text_build(const std::string& text, int sfid, int tow, uint32_t d[10]);
std::string qzs_text_parse(const uint32_t d[10]);
// a page's SV ID (-1: not data ID 3)
int qzs_page_svid(const uint32_t d[10]);
// QZSS's fixed fields of subframes 1-3 on lnav_build()'s GPS form (Table 4.1.2-15):
// SF1 bits 71-72 = reserved + the ephemeris status flag (0: uploaded within the
// hour), the L2P data flag (bit 91) 1; SF2 the AODO (bits 288-292) 11111
void qzs_lnav_patch(int sfid, uint32_t d[10]);

}  // namespace gnss
