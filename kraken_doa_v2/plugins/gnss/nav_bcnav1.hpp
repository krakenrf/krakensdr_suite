#pragma once

// BeiDou B-CNAV1 (BDS-SIS-ICD-B1C-1.0 6.2, 7): the field codec of subframes 2
// and 3, shared by the decoder (nav_bcnav1.cpp's NavDec on Sig::BDS_B1C) and
// the scene generator (tools/gen_bds_b1c.hpp) so the two can't drift apart.
// The frame itself (subframe 1 BCH codes, the GF(64) LDPC codes, the block
// interleaver, CRC-24Q) is ldpc.hpp's bcnav1_encode / bcnav1_decode.
//
// Values are physical (s, m, rad - the ICD's semicircles turned into radians),
// at the message's resolution once through encode + decode. Field offsets: ICD
// Fig. 6-6 (subframe 2), 6-8 .. 6-11 (subframe 3 pages 1-4), the research's
// tables/bcnav1_fields.csv (checked against the rendered ICD figures).

#include "eph.hpp"

#include <cstdint>

namespace gnss {

constexpr double BCNAV1_AREF_MEO = 27906100.0;    // m, ICD Table 7-8 note: A0 = A_ref + dA
constexpr double BCNAV1_AREF_IGSO = 42162200.0;   // IGSO and GEO
// satellite types (SatType, ICD Table 7-8)
enum : int { BDS_SAT_GEO = 1, BDS_SAT_IGSO = 2, BDS_SAT_MEO = 3 };
inline double bcnav1_aref(int sat_type) { return sat_type == BDS_SAT_MEO ? BCNAV1_AREF_MEO : BCNAV1_AREF_IGSO; }

// subframe 2 (600 bits: 576 + CRC): week, hour, issues of data, the CNAV-type
// ephemeris, the clock and the group delays
struct Bcnav1Sf2 {
    int wn = 0, how = 0;          // BDT week, hour of week (0-167)
    int iodc = 0, iode = 0;       // a matched pair: iode == the 8 LSBs of iodc (7.4.3)
    int sat_type = BDS_SAT_MEO;
    double toe = 0;               // s of week (BDT)
    double da = 0, adot = 0;      // m, m/s
    double dn0 = 0, dn0dot = 0;   // rad/s, rad/s^2
    double m0 = 0, e = 0, omega = 0, omega0 = 0, i0 = 0, omegadot = 0, idot = 0;   // rad, -, rad/s
    double cis = 0, cic = 0, crs = 0, crc = 0, cus = 0, cuc = 0;                   // rad, m
    double toc = 0, a0 = 0, a1 = 0, a2 = 0;   // s of week; s, s/s, s/s^2 (a0 refers to B3I, 7.6.1)
    double tgd_b2ap = 0, isc_b1cd = 0, tgd_b1cp = 0;   // s
};
// 576 bits (the CRC goes after them: ldpc.hpp bcnav1_encode)
void bcnav1_sf2_encode(const Bcnav1Sf2& f, uint8_t* bits576);
void bcnav1_sf2_decode(const uint8_t* bits576, Bcnav1Sf2* f);
// the Eph a B1C (pilot) user applies: Kepler + adot / dn0dot, toc / a0..a2, tgd =
// TGD_B1Cp (7.6.1 eq. 7-4: the receiver ranges on the pilot; the data component's
// formula adds ISC_B1Cd). health / ura from subframe 3 are set by the caller
Eph bcnav1_eph(const Bcnav1Sf2& f, int key);
// the subframe 2 fields that carry an Eph (week / hour / IOD given); values not
// representable are clamped to the field
Bcnav1Sf2 bcnav1_sf2_of(const Eph& e, int sat_type, int wn, int how, int iodc, int iode, double tgd_b2ap, double isc_b1cd);

// subframe 3 (264 bits: 240 + CRC): one of 4 page types after a common head
struct Bcnav1Alm {                // a reduced (page 2) or midi (page 4) almanac entry
    bool midi = false;
    int prn = 0, sat_type = 0, health = 0, wna = 0;
    double toa = 0;               // s of week
    double sqrta = 0, e = 0, di = 0, omega0 = 0, omegadot = 0, omega = 0, m0 = 0, af0 = 0, af1 = 0;   // reduced: sqrta from
                                  // A_ref + deltaA, m0 = Phi0, the rest 0 (7.10.2); di = delta_i (rad)
};
struct Bcnav1Sf3 {
    int page = 0;                 // PageID 1-4 (0 / others: not decoded)
    int hs = 0, dif = 0, sif = 0, aif = 0, sismai = 0;   // the head: HS 0 = healthy (Table 7-22)
    int sisai_oe = 0, sisai_oc = 0;                      // raw indices (7.16: definitions unpublished)
    // page 1: BDGIM (alpha1-9, TECu) + BDT-UTC
    double alpha[9] = {};
    double a0utc = 0, a1utc = 0, a2utc = 0, tot = 0;
    int dtls = 0, wnot = 0, wnlsf = 0, dn = 0, dtlsf = 0;
    // page 2: WNa / toa + 4 reduced almanacs; page 4: one midi almanac
    int wna = 0;
    double toa = 0;
    Bcnav1Alm alm[4];
    int n_alm = 0;
    // page 3: EOP + BGTO (GNSS ID 1 GPS, 2 Galileo, 3 GLONASS)
    double t_eop = 0, pm_x = 0, pm_xdot = 0, pm_y = 0, pm_ydot = 0, dut1 = 0, dut1dot = 0;
    int bgto_id = 0, bgto_wn = 0;
    double bgto_t0 = 0, bgto_a0 = 0, bgto_a1 = 0, bgto_a2 = 0;   // t_BD - t_GNSS = A0 + A1 dt + A2 dt^2 (eq. 7-30)
};
void bcnav1_sf3_encode(const Bcnav1Sf3& p, uint8_t* bits240);
void bcnav1_sf3_decode(const uint8_t* bits240, Bcnav1Sf3* p);
// an almanac entry as an orbit for the aided acquisition (Kind KEPLER, toe = toa;
// i = 0.30 pi + delta_i for MEO / IGSO, delta_i for a GEO - Table 7-15; reduced:
// i = 55 deg / 0, e = 0)
Eph bcnav1_alm_eph(const Bcnav1Alm& a, int key);

// BDGIM, the single-frequency ionosphere model of page 1 (7.8.2, bdgim.cpp): the slant
// delay (m) at carrier f_hz of a signal arriving from azimuth az / elevation el (rad) at
// a receiver at lat / lon (rad), at mjd (days, Modified Julian Date): page 1's alpha1-9
// (TECu) on the ICD's predicted background A0 (its non-broadcast coefficients, Table
// 7-12). *vtec: the pierce point's vertical TEC (TECu), *mf: the mapping function
double bdgim_delay(const double alpha[9], double lat, double lon, double az, double el, double mjd, double f_hz, double* vtec = nullptr,
                   double* mf = nullptr);
// the same split for a fit (the generator's): *a0 = A0, a[9] = A1..A9 at that pierce point
void bdgim_terms(double lat, double lon, double az, double el, double mjd, double* a0, double a[9], double* mf);

namespace bds {
// page 1's BDGIM, for the fix (NavCtx::state: nav_bcnav1.cpp writes it, bdgim_corr.cpp's
// MeasCorrReg reads it)
struct Iono {
    bool ok = false;
    double alpha[9] = {};
    double gps_ref = 0, mjd_ref = 0;   // when it came: GPS second of week, and its MJD (GPS time)
    int key = 0;                       // the satellite it came from
};
}  // namespace bds

}  // namespace gnss
