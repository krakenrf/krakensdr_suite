#pragma once

// BeiDou B1I navigation messages (BDS-SIS-ICD-B1I-3.0 5.2 / 5.3): D1 on the
// MEO / IGSO satellites (50 bit/s - the NH code, a secondary code the
// receiver syncs and wipes, leaves 20 ms bits), D2 on the GEOs (500 bit/s,
// 2 ms bits, no NH). The field layouts live here once, for the decoder
// (nav_d1d2.cpp's NavDec) and the encoder of tools/gnss_gen.cpp alike, so
// the two can't drift apart; BCH(15,11) and the word interleaving: fec.hpp.
// Also the BDS ionosphere model (5.2.4.7 - not GPS's Klobuchar: geographic
// latitude of the pierce point, a full cosine, its own shell height) and the
// state the fix's correction reads (nav_d1d2_corr.cpp, a MeasCorrReg).

#include "eph.hpp"

#include <cstdint>
#include <string>

namespace gnss {
namespace b1i {

constexpr double B1I_HZ = 1561.098e6;
constexpr int GPS_WEEK_OFF = 1356;   // BDT week 0 began 2006-01-01 = GPS week 1356 (ICD 3.3)

// the satellite's own data (D1 subframes 1-3, D2 subframe 1 pages 1-10), in
// physical units - seconds, metres, radians (the ICD's "pi" units times its pi)
struct Ephem {
    int week = 0;                       // BDT week number (13 bits)
    int sath1 = 0, aodc = 0, aode = 0, urai = 0;
    double toc = 0, toe = 0;            // BDT seconds of week
    double tgd1 = 0, tgd2 = 0;          // B1I - B3I / B2I - B3I group delays (s)
    double a0 = 0, a1 = 0, a2 = 0;      // clock (referred to B3I)
    double sqrta = 0, e = 0, i0 = 0, omega0 = 0, omega = 0, m0 = 0, dn = 0, idot = 0, omegadot = 0;
    double cuc = 0, cus = 0, crc = 0, crs = 0, cic = 0, cis = 0;
};
// the ionosphere model's 8 coefficients (5.2.4.7, Table 5-5): alpha in s / pi^n, beta in s / pi^n
struct Iono {
    bool ok = false;
    double a[4] = {}, b[4] = {};
};
// one satellite's almanac (5.2.4.15, Table 5-14) in physical units; di = the
// inclination's offset from i0 (0.30 semicircles MEO / IGSO, 0 GEO - Table 5-15)
struct Alm {
    bool ok = false;
    double sqrta = 0, e = 0, di = 0, omega0 = 0, omega = 0, m0 = 0, omegadot = 0, a0 = 0, a1 = 0;
    double toa = 0;
};
// BDT - UTC (5.2.4.18, D1 subframe 5 page 10 / D2 page 102)
struct Utc {
    bool ok = false;
    int dtls = 0, dtlsf = 0, wnlsf = 0, dn = 0;
    double a0 = 0, a1 = 0;
};
// BDT - GPS / Galileo / GLONASS (5.2.4.19-21, D1 subframe 5 page 9 / D2 page 101; "not
// broadcast temporarily" - zero then): t_GPS = t_BDT - (A0GPS + A1GPS t_BDT)
struct GnssTime {
    bool ok = false;
    double a0gps = 0, a1gps = 0, a0gal = 0, a1gal = 0, a0glo = 0, a1glo = 0;
};
// everything one satellite broadcasts: the encoder's input (tools/gnss_gen.cpp)
struct Message {
    Ephem eph;
    Iono iono;
    Alm alm[64];          // index = SV ID 1..63
    int health[64] = {};  // Hea_i, 9 bits (Table 5-16; 0 = healthy)
    int wna = 0;          // almanac week, BDT week mod 256
    int toa = 0;          // almanac reference time (s; a multiple of 4096)
    bool expanded = true; // AmEpID = 11: SV 31-63's almanac / health time-shared in D1 SF5 p11-24 (D2 p103-116)
    Utc utc;
    GnssTime gnss;
};

// The layout (ICD bit numbers 1..300 = index 0..299, de-interleaved; the
// parity positions are left 0 - bds_subframe_encode() computes them) of
// subframe fraid (1..5) whose word 1 says SOW sow. D1: page = the frame in
// the superframe (subframes 4 / 5: 1..24). D2: every subframe of a frame
// carries the frame's SOW (5.3.3.1 (2)); page = subframe 1: 1..10, 2..4:
// 1..6, 5: 1..120. amid = the time-shared expanded almanac group (1..3: SV
// 31-43 / 44-56 / 57-63, Table 5-13) sent in this superframe
void d1_layout(const Message& m, int fraid, int sow, int page, int amid, uint8_t* layout300);
void d2_layout(const Message& m, int fraid, int sow, int page, int amid, uint8_t* layout300);
// the page a frame carries, from its SOW (the superframe aligned to the week:
// SOW mod 720 = 0 for D1, mod 360 = 0 for D2 - not stated by the ICD; a
// decoder reads Pnum instead)
inline int d1_page(int sow) { return (sow / 30) % 24 + 1; }
inline int d2_page(int fraid, int sow) {
    const int f = sow / 3;
    return fraid == 1 ? f % 10 + 1 : fraid == 5 ? f % 120 + 1 : f % 6 + 1;
}
// the values as the message carries them (quantised to its LSBs and ranges):
// what a satellite of the generator flies, so the receiver's fix is exact
Ephem quantised(const Ephem& e);
Alm quantised(const Alm& a);
Iono quantised(const Iono& io);
// the Eph (eph.hpp) of an ephemeris (geo: the GEO orbit form, Table 5-11) and
// of an almanac (Table 5-15: no -5 deg rotation for any type; i0 0.30 / 0
// semicircles + di); week = the BDT week of toe
Eph to_eph(const Ephem& e, int key, bool geo);
Eph alm_to_eph(const Alm& a, int key, bool geo, int week);
// URA bound (m) of URAI N (Table 5-4); NAN for N = 15 (no prediction)
double ura_m(int urai);
// the ephemeris + ionosphere fields as the message carries them (integers, the
// ICD's order of D1 subframes 1-3, comma-separated): the decoder's debug log
// and the generator's sidecar, for a field-by-field comparison in tests
std::string fields_text(const Ephem& e, const Iono& io);

// The ionospheric delay on B1I (s) for a receiver at lat / lon (deg), a
// satellite at az / el (deg) and BDT seconds of week t (5.2.4.7): the vertical
// delay 5 ns + A2 cos(2 pi (t - 50400) / A4) at the pierce point's local time
// (R 6378 km, shell 375 km, phi_M the pierce point's geographic latitude),
// times the slant factor 1 / sqrt(1 - (R / (R + h) cos E)^2)
double klobuchar_bds(const Iono& io, double lat_deg, double lon_deg, double az_deg, double el_deg, double t_bdt);

// Shared by the decoder and the fix's correction (NavCtx::state<State>()):
// the newest ionosphere coefficients any B1I satellite sent
struct State {
    Iono iono;
    double iono_t = -1;   // Host time they came
    int iono_key = 0;     // from this satellite
};

}  // namespace b1i
}  // namespace gnss
