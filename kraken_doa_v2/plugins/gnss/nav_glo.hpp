#pragma once

// GLONASS L1OF navigation message (ICD GLONASS L1, L2 ed. 5.1, 2008: 4.3 - 4.5,
// Tables 4.5 / 4.6 / 4.9 / 4.11 / 4.12, App. A.3): the string fields, their
// encoder and decoder - shared by the navigation decoder (nav_glo.cpp) and
// the scene generator (tools/gen_glo.hpp), so the two can't drift apart -,
// the ephemeris / almanac as the receiver's Eph, GLONASS dates.
//
// A string = 85 bits in transmission order (fec.hpp's layout: str[0] = bit
// 85, the idle 0; str[85 - b] = string bit b; bits 8..1 = Hamming). Fields
// MSB first; "S" fields sign-magnitude (MSB = sign, 1 = negative; ICD 4.4,
// Table 4.5 note 2). Strings 1-4 = the transmitting satellite's immediate
// data (the same within its tb interval, t_k in string 1 = the frame's start),
// 5 = time data, 6-15 = the almanac of 5 satellites per frame (frames 1-4:
// slots 1-20; frame 5: slots 21-24 in strings 6-13, string 14 = B1 / B2 / KP,
// 15 = reserved + ln). Superframe 150 s = 5 frames of 30 s = 15 strings of 2 s;
// a Moscow day starts with a superframe.

#include "eph.hpp"

#include <cstdint>

namespace gnss {

// strings 1-4 (the units the receiver uses: m, m/s, m/s^2, s)
struct GloImm {
    int tk = 0;                       // 1: frame start, s of the Moscow day (hours, minutes, 30 s flag)
    int p1 = 1;                       // 1: the tb interval: 0 = 0, 1 = 30, 2 = 45, 3 = 60 min (Table 4.3)
    double x = 0, y = 0, z = 0;       // 1-3: PZ-90.11 position at tb (m)
    double vx = 0, vy = 0, vz = 0;    // velocity (m/s)
    double ax = 0, ay = 0, az = 0;    // the luni-solar accelerations (m/s^2)
    int bn = 0;                       // 2: health, only its MSB used (1 = malfunction)
    int p2 = 0;                       // 2: tb odd (1) / even (0)
    int tb = 0;                       // 2: tb index: the reference time = tb x 15 min, Moscow time of day
    int p3 = 1;                       // 3: 5 almanac satellites in this frame (1) / 4 (0)
    double gamma = 0;                 // 3: relative frequency offset at tb
    int p = 0;                        // 3: tau_c / tau_GPS from the ground (0) / computed on board ...
    int ln = 0;                       // 3: 1 = malfunction (GLONASS-M)
    double tau = 0;                   // 4: GLONASS time - satellite time at tb (s): t_GLO = t_sv + tau - gamma (t - tb)
    double dtau = 0;                  // 4: L2 - L1 equipment delay (s)
    int en = 0;                       // 4: age of the data, days
    int p4 = 0;                       // 4: 1 = updated data uploaded
    int ft = 0;                       // 4: accuracy index (Table 4.4)
    int nt = 0;                       // 4: day in the 4-year interval (1 = 1 Jan of the leap year), Moscow date
    int n = 0;                        // 4: the transmitting satellite's slot
    int m = 1;                        // 4: type, 0 = GLONASS, 1 = GLONASS-M (K: not in ICD 5.1)
};

// string 5
struct GloStr5 {
    int na = 0;                       // the almanac's day (in the 4-year interval)
    double tau_c = 0;                 // GLONASS time scale - UTC(SU) correction at day na's start (s)
    int n4 = 0;                       // the 4-year interval since 1996 (1 = 1996-1999)
    double tau_gps = 0;               // the fractional part of GPS - GLONASS time (s; Table 4.9 prints "day": a misprint)
    int ln = 0;
};

// one slot's almanac (two strings: 6 + 7, 8 + 9 ...); angles in semicircles as broadcast
struct GloAlmSat {
    int cn = 1;                       // first: 1 = operable
    int m = 1;                        // type
    int slot = 0;                     // n_A
    double tau = 0;                   // coarse clock (s)
    double lambda = 0;                // Greenwich longitude of the first ascending node of day na (semicircles)
    double di = 0;                    // inclination - 63 deg (semicircles)
    double ecc = 0;
    double omega = 0;                 // second: argument of perigee (semicircles)
    double t_lambda = 0;              // the node's time, s of the Moscow day na
    double dt = 0;                    // draconic period - 43200 s (s / revolution)
    double dtdot = 0;                 // its rate (s / revolution^2)
    int h = 0;                        // the FDMA channel k (Table 4.10: 25 .. 31 = -7 .. -1)
    int ln = 0;
};

// frame 5, string 14
struct GloStr14 {
    double b1 = 0, b2 = 0;            // UT1 - UTC(SU) (s) and its rate (s / mean solar day); the sign: ICD 4.5 is ambiguous
    int kp = 0;                       // leap second at the end of the quarter: 0 none, 1 +1 s, 3 -1 s, 2 not decided (Table 4.7)
};

// The encoders: a string with its number m and the Hamming bits set
void glo_encode_imm(int m, const GloImm& e, uint8_t str[85]);      // m = 1..4
void glo_encode_str5(const GloStr5& t, uint8_t str[85]);
void glo_encode_alm(int m, const GloAlmSat& a, uint8_t str[85]);   // m = 6..15: even = the slot's first string, odd = its second
void glo_encode_str14_f5(const GloStr14& u, uint8_t str[85]);
void glo_encode_str15_f5(int ln, uint8_t str[85]);
// The decoders of a checked string: its number, then the fields of string m
int glo_string_m(const uint8_t str[85]);
void glo_decode_imm(int m, const uint8_t str[85], GloImm* e);     // only string m's fields are set
void glo_decode_str5(const uint8_t str[85], GloStr5* t);
void glo_decode_alm(int m, const uint8_t str[85], GloAlmSat* a);
void glo_decode_str14_f5(const uint8_t str[85], GloStr14* u);
// String m (1..15) of frame `frame` (1..5) the way a satellite sends it (Fig. 4.2): 1-4
// its immediate data (imm.tk = that frame's start), 5 the time data, 6-15 the almanac
// - frames 1-4 slots 5 (frame - 1) + 1 .. 5 frame, frame 5 slots 21-24 in 6-13, then
// string 14 = B1 / B2 / KP and 15 = ln. alm24[slot - 1] = slot's entry; one whose
// slot is 0 is sent as an empty slot (its number, Cn 0, no orbit)
void glo_build_string(int frame, int m, const GloImm& imm, const GloStr5& s5, const GloAlmSat* alm24, const GloStr14& s14,
                      uint8_t str[85]);
// A string's 200 symbols of 10 ms (0 / 1): the 170 data symbols (relative code +
// meander, fec.hpp glo_string_symbols) and the 30-chip time mark (3.3.2.2)
void glo_string_stream(const uint8_t str[85], uint8_t sym200[200]);

// The FDMA channel of each orbital slot as of 2026-10 (the research's table from the IGS
// satellite metadata + broadcasts: antipodal slots share a k; 26-29 spares, 28 = k +7 on
// test); GLO_K_NONE for a slot not in it. The generator's default - the receiver takes
// k from the almanac (H_nA)
int glo_slot_k(int slot);

// the H_nA field <-> the channel k (Table 4.10)
inline int glo_h_to_k(int h) { return h >= 25 ? h - 32 : h; }
inline int glo_k_to_h(int k) { return k < 0 ? k + 32 : k; }

// The broadcast ephemeris as the receiver's Eph (Kind GLO: the RK4 of eph.cpp):
// tb in Moscow s of day, iode = the tb index, health = the Bn MSB or ln, ura =
// FT; key = the satellite's, k = its channel; n4 = the date's 4-year interval
// (0 = not known)
Eph glo_imm_to_eph(const GloImm& e, int key, int k, int n4);
// The accuracy index FT in metres (Table 4.4; 0 = not used)
double glo_ft_m(int ft);
// An almanac entry as Kepler elements for the acquisition aid (eph.hpp: sys GLO,
// kind KEPLER, k set, toe = its node time t_lambda as GPS seconds of week; mean
// motion from the draconic period, the node's secular J2 drift - the ICD A.3.2
// algorithm without its periodic terms: ~3 km, plenty for a Doppler). na / n4 =
// the almanac's date (string 5), leap = GPS - UTC
Eph glo_alm_to_eph(const GloAlmSat& a, int na, int n4, int leap);

// Days since 1996-01-01 (Moscow date) of day nt of the 4-year interval n4 (ICD
// A.3.1.3: the interval's first year counted as a leap year - right until 2100)
inline int64_t glo_day(int n4, int nt) { return static_cast<int64_t>(n4 - 1) * 1461 + nt - 1; }
// ... and that day's start as GPS seconds since the GPS epoch (1980-01-06), leap = GPS - UTC
inline double glo_day_gps_s(int64_t day1996, int leap) {
    // 1996-01-01 is 5839 days after 1980-01-06; the Moscow day begins at 21:00 UTC the day before
    return static_cast<double>(day1996 + 5839) * 86400.0 - 10800.0 + leap;
}
// The Moscow-time frame / string of a time of day: frame 1..5 of the superframe, string 1..15
inline int glo_frame_of(double tod) { return static_cast<int>(tod - 150.0 * static_cast<int64_t>(tod / 150.0)) / 30 + 1; }
inline int glo_string_of(double tod) { return static_cast<int>(tod - 30.0 * static_cast<int64_t>(tod / 30.0)) / 2 + 1; }

}  // namespace gnss
