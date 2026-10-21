#pragma once

// GPS LNAV (IS-GPS-200 20.3): word parity, subframe fields, the broadcast
// ephemeris / clock, ionosphere + UTC parameters, satellite position and
// clock at a transmit time. Used by the decoder (decode) and by
// tools/gps_gen.cpp (encode).

#include "gnss.hpp"

#include <cstdint>
#include <vector>

namespace gnss {

// 30-bit LNAV word: bit 29 = D1 (sent first) .. bit 0 = D30.
// d24 = the 24 source bits (bit 23 = d1). prev = D29*, D30* of the word before
// (bit 1 = D29*, bit 0 = D30*).
uint32_t lnav_parity(uint32_t d24, unsigned prev);              // D25..D30 (6 bits)
uint32_t lnav_encode(uint32_t d24, unsigned prev);              // the 30 bits as sent
// for words 2 and 10: d24's last two bits (d23, d24) chosen so that D29 = D30 = 0
uint32_t lnav_encode_nib(uint32_t d24, unsigned prev);
// checks one received word: true + the 24 source bits on a parity match
bool lnav_check(uint32_t w30, unsigned prev, uint32_t* d24);

struct Ephemeris {
    int prn = 0;
    bool have1 = false, have2 = false, have3 = false;
    int week10 = -1;          // subframe 1's 10-bit week number
    int ura = 0, health = 0, iodc = -1, iode2 = -1, iode3 = -1, l2code = 0;
    double tgd = 0, toc = 0, af0 = 0, af1 = 0, af2 = 0;
    double crs = 0, dn = 0, m0 = 0, cuc = 0, e = 0, cus = 0, sqrta = 0, toe = 0;
    double cic = 0, omega0 = 0, cis = 0, i0 = 0, crc = 0, omega = 0, omegadot = 0, idot = 0;
    bool fit4h = true;
    int aodo = 0;
    double t_complete = -1;   // Host::time() when the set became complete
    // a consistent set: subframes 1-3 with matching IODE / IODC
    bool complete() const { return have1 && have2 && have3 && iode2 == iode3 && (iodc & 0xFF) == iode2; }
};

struct IonoUtc {
    bool iono = false, utc = false;
    double a[4] = {}, b[4] = {};
    double A0 = 0, A1 = 0, tot = 0;
    int wnt = 0, dtls = LEAP_DEFAULT, wnlsf = 0, dn = 0, dtlsf = LEAP_DEFAULT;
};

// Decodes one parity-checked subframe (10 x 24 source bits); fills eph for
// subframes 1-3 of its PRN and iu for subframe 4 page 18. Returns the
// subframe ID (1..5) or 0, and the HOW's TOW count (6 s units, the start of
// the NEXT subframe) in *tow.
int lnav_subframe(const uint32_t d[10], Ephemeris* eph, IonoUtc* iu, int* tow, int* alert = nullptr);

// Satellite ECEF position (m) and clock correction (s, incl. relativity and
// TGD) at GPS time t (seconds of week) from its ephemeris; *ek = the eccentric
// anomaly. Velocity by differencing (m/s).
void sat_pos(const Ephemeris& e, double t, Vec3* p, double* dt_clk, Vec3* vel = nullptr);
double sat_clock(const Ephemeris& e, double t);
inline double wrap_week(double dt) {   // t - t0 within +-302400 s
    while (dt > 302400) dt -= WEEK_S;
    while (dt < -302400) dt += WEEK_S;
    return dt;
}

// Klobuchar ionospheric delay (s) for a receiver at lat / lon (deg), a
// satellite at az / el (deg), GPS time t (s of week)
double klobuchar(const IonoUtc& iu, double lat, double lon, double az, double el, double t);
// a simple tropospheric delay (m): Saastamoinen-like, standard atmosphere
double tropo_m(double el_deg, double h_m);

// Encoding (tools/gps_gen.cpp): the 10 x 24 source bits of subframes 1, 2, 3
// and of a subframe 4 / 5 page (page 18 of subframe 4 = ionosphere + UTC;
// others: almanac-shaped filler for subframe 5 / spares), with the TLM / HOW
// (tow = the TOW count of the NEXT subframe)
void lnav_build(int sfid, const Ephemeris& e, const IonoUtc& iu, int tow, int week, uint32_t d[10]);

}  // namespace gnss
