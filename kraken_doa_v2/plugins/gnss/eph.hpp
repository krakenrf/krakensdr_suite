#pragma once

// Ephemerides of every system, satellite position / clock at a transmit
// time, system times, and the atmosphere models of the fix:
// - Kepler elements (GPS / QZSS: IS-GPS-200 20.3.3.4.3, Galileo OS SIS ICD
//   5.1.1, BeiDou BDS-SIS-ICD 5.2.4.12 incl. the GEO transform, NavIC SPS
//   ICD), each system with its own mu / Omega_e / F; the CNAV-type terms
//   (A-dot, delta-n-dot: BeiDou B-CNAV1, GPS / QZSS CNAV-2) when set
// - GLONASS: the broadcast PZ-90.11 state at tb integrated by 4th-order
//   Runge-Kutta (ICD 5.1 A.3.1.2 with the two misprints fixed: dVy has
//   - 2 w Vx, dVz has (3 - 5 z^2 / r^2); J2, the broadcast luni-solar
//   accelerations constant over the interval)
// - an ECEF state (SBAS GEO, message type 9: position / velocity /
//   acceleration at t0, clock aGf0 + aGf1 (t - t0)), carried quadratically
// Times: every system's satellite time is its own (seconds of week; GLONASS
// seconds of day, Moscow time); sys_to_gpst / gpst_to_sys carry the WHOLE
// offsets between them (BDT = GPST - 14 s, GLONASS = UTC(SU) + 3 h with the
// leap seconds and the date). The fractional ones (Galileo GGTO, BDT - GPST
// residual, GLONASS tau_c / tau_GPS ...) are absorbed by the fix's
// inter-system biases (pvt.hpp); they are kept in TimeRefs for the
// cross-system time check.

#include "gnss.hpp"

#include <string>

namespace gnss {

// GPS ionosphere (Klobuchar) + UTC (LNAV subframe 4 page 18)
struct IonoUtc {
    bool iono = false, utc = false;
    double a[4] = {}, b[4] = {};
    double A0 = 0, A1 = 0, tot = 0;
    int wnt = 0, dtls = LEAP_DEFAULT, wnlsf = 0, dn = 0, dtlsf = LEAP_DEFAULT;
};

// the broadcast time relations between the systems
struct TimeRefs {
    int leap = LEAP_DEFAULT;          // GPS - UTC, s (from the LNAV UTC page when known)
    bool leap_known = false;
    // Galileo GST - GPST (GGTO: A0G + A1G (t - t0G), I/NAV word 10)
    bool ggto = false;
    double ggto_a0 = 0, ggto_a1 = 0, ggto_t0 = 0;
    int ggto_wn = 0;
    // BeiDou BDT - GPST beyond the 14 s (D1 / D2 SF5 p9, B-CNAV1)
    bool bdgp = false;
    double bdgp_a0 = 0, bdgp_a1 = 0;
    // GLONASS: the date (N4 = 4-year interval since 1996, NT = day in it, string 4 / 5),
    // tau_c (GLONASS - UTC(SU)) and tau_GPS (GLONASS - GPS fractional part), string 5.
    // glo_nt_tod: the time of day (GLONASS s, Moscow) of the string NT came in - a
    // time of day well before it is the next day (midnight passed since; -1 = not
    // set: then a GPS time near it decides the day, see sys_to_gpst)
    bool glo_date = false;
    int glo_n4 = 0, glo_nt = 0;
    double glo_nt_tod = -1;
    bool glo_tau = false;
    double glo_tau_c = 0, glo_tau_gps = 0;
    // NavIC IRNSST - GPST (SPS ICD message type 26)
    bool irgp = false;
    double irgp_a0 = 0, irgp_a1 = 0;
    // an unambiguous GPS week (-1 none) for the weeks sent mod 1024 (LNAV's 10 bits, NavIC's):
    // a system's own - Galileo's 12-bit GST week, BeiDou's 13 bits, GLONASS's date - or, pc,
    // this PC's clock (decoder.cpp, each second). Without one the 2019-2038 era is taken
    int full_week = -1;
    bool full_week_pc = false;
    // the leap seconds' source (note_leap): 3 GPS's own UTC page, 2 another system's agreeing
    // with a second satellite (a candidate until then), 0 none (LEAP_DEFAULT)
    int leap_prio = 0;
    int leap_cand = 0, leap_cand_key = 0;
};

// weeks a PC clock may lag the truth (a Pi without RTC / NTP: fake-hwclock is always behind) -
// the rest of the 1024 is for old recordings replayed (up to ~14.7 years old)
constexpr int WEEK_PC_LAG = 256;
// GPS week 2443 (2026-11-01, this code's date): a PC clock before it is wrong, not a replay
constexpr int WEEK_MIN = 2443;

// a GPS week known mod 1024 (2048 + the 10 bits) in the era of tr.full_week: the nearest to a
// system's week; for this PC's the latest not after it + WEEK_PC_LAG, the PC's lifted to
// WEEK_MIN (an old recording keeps its date, a PC clock days / years behind dates live data right)
inline int week_near(int week, const TimeRefs& tr) {
    if (week < 0 || tr.full_week <= 0) return week;
    if (tr.full_week_pc) {
        const int top = std::max(tr.full_week, WEEK_MIN) + WEEK_PC_LAG;
        return top - (((top - week) % 1024) + 1024) % 1024;
    }
    return week + 1024 * static_cast<int>(std::llround(static_cast<double>(tr.full_week - week) / 1024.0));
}

// a leap-second count (GPS - UTC, s) a satellite broadcast (key: the satellite, prio 3 = GPS's
// UTC page, else 2): GPS's own is taken at once; another system's once a second satellite sends
// the same (CTTC 2013: an unhealthy Galileo IOV satellite's word 6 said 35 - the truth 16 -
// and was taken first-come: the UTC shown 19 s off)
inline void note_leap(TimeRefs& tr, int dtls, int key, int prio) {
    if (dtls <= 0 || dtls >= 64) return;
    if (prio >= 3) {
        tr.leap = dtls;
        tr.leap_known = true;
        tr.leap_prio = prio;
        return;
    }
    if (tr.leap_known && tr.leap_prio >= prio) return;
    if (tr.leap_cand_key != 0 && tr.leap_cand_key != key && tr.leap_cand == dtls) {
        tr.leap = dtls;
        tr.leap_known = true;
        tr.leap_prio = prio;
        return;
    }
    if (tr.leap_cand_key == 0 || tr.leap_cand != dtls) {
        tr.leap_cand = dtls;
        tr.leap_cand_key = key;
    }
}

// Eph::k of an orbit without a GLONASS FDMA channel (every other system's, or
// a GLONASS one whose k isn't known): matches no channel
constexpr int GLO_K_NONE = -100;

// the navigation message an ephemeris came from. A satellite that sends two keeps both under
// its one key - BeiDou D1 / D2 (B1I) and B-CNAV1 (B1C), NavIC L5 and L1 SPS: their elements,
// issue numbers and group delays (Eph::tgd is that signal's) differ; which one ctx->eph holds:
// navdec.hpp, eph_claim / eph_store. OTHER: a satellite with one message (GPS / QZSS LNAV,
// GLONASS, SBAS ...)
enum class EphMsg : uint8_t { OTHER, BDS_D1D2, BDS_BCNAV1, IRN_L5, IRN_L1 };

struct Eph {
    int key = 0;
    Sys sys = Sys::GPS;
    EphMsg msg = EphMsg::OTHER;
    // KEPLER: the elements below; GLO: GLONASS's state at tb; STATE: an ECEF state at toe
    // (SBAS GEO message type 9) carried quadratically, clock af0 + af1 (t - toe).
    // toe of a STATE is GPS seconds of week (wrap_week) - MT9's t0 is a time of day:
    // the module turns it into the GPS second of week it means (the day from the
    // receiver's time). A GLONASS ALMANAC in Kepler form (kind KEPLER, sys GLO, k set)
    // counts GPS seconds of week too (toe = its t_lambda as GPS time): GLONASS seconds
    // of day would wrap after 12 h (the receiver predicts it with GPS time)
    enum class Kind { KEPLER, GLO, STATE } kind = Kind::KEPLER;
    bool geo = false;                        // BeiDou GEO (the -5 deg frame rotation)
    // Kepler (GPS / QZSS / Galileo / BeiDou / NavIC), the satellite's system time (s of week)
    double toe = 0, toc = 0, sqrta = 0, e = 0, i0 = 0, omega0 = 0, omega = 0, m0 = 0, dn = 0, idot = 0, omegadot = 0;
    double cuc = 0, cus = 0, crc = 0, crs = 0, cic = 0, cis = 0;
    // CNAV-type terms (B-CNAV1, CNAV-2): A = A0 + adot tk (sqrta = sqrt(A0) = sqrt(A_ref + dA)),
    // n = sqrt(mu / A0^3) + dn + dndot tk / 2; 0 for LNAV / I/NAV / D1 / D2
    double adot = 0, dndot = 0;
    double af0 = 0, af1 = 0, af2 = 0;
    double tgd = 0;                          // the group delay a single-frequency user of THIS signal applies (GPS TGD, Galileo I/NAV BGD(E1,E5b) for the E1 user, BeiDou TGD1 ...)
    int week = -1;                           // the system's week number (GPS: full, from the 10-bit one)
    int iode = -1, iodc = -1, health = 0;
    int ura = 0;                             // the accuracy index as broadcast (GPS URA, Galileo SISA ...)
    double ura_m = 0;                        // the same in metres (0 = unknown)
    bool fit4h = true;                       // LNAV: the fit-interval flag is 0 (GPS: a 4 h fit; QZSS: always - its fit
                                             // interval is in the IODC's 2 MSBs, eph_stale reads it)
    // GLONASS: tb (s of day, GLONASS time), the PZ-90.11 state at tb (m, m/s), the
    // luni-solar accelerations (m/s^2), clock: t_GLO = t_sv + tau - gamma (t - tb).
    // STATE (SBAS): x .. az = the WGS-84 state at toe (m, m/s, m/s^2)
    double tb = 0, x = 0, y = 0, z = 0, vx = 0, vy = 0, vz = 0, ax = 0, ay = 0, az = 0, gamma = 0, tau = 0, dtau = 0;
    // GLONASS: k = the satellite's FDMA channel (set it in ephemerides and almanacs:
    // the aided acquisition finds the satellites on a channel by it, the spoofing
    // check compares it with the channel tracked; GLO_K_NONE = not known - 0 is a
    // channel); nt / n4 = its date
    int k = GLO_K_NONE, nt = 0, n4 = 0;
    double t_complete = -1;                  // Host::time() when it became complete
};

inline double wrap_week(double dt) {   // t - t0 within +-302400 s
    while (dt > 302400) dt -= WEEK_S;
    while (dt < -302400) dt += WEEK_S;
    return dt;
}
inline double wrap_day(double dt) {    // t - t0 within +-43200 s
    while (dt > 43200) dt -= 86400;
    while (dt < -43200) dt += 86400;
    return dt;
}
// the period of the system's time count: a week (GLONASS: a day)
inline double sys_period_s(Sys s) { return s == Sys::GLO ? 86400.0 : WEEK_S; }

// Satellite ECEF position (m) and clock correction (s, incl. relativity and
// the group delay) at system time t (its own system's, s of week / of day for
// GLONASS); velocity (m/s; Kepler: by differencing over 1 s)
void sat_pos(const Eph& e, double t, Vec3* p, double* dt_clk, Vec3* vel = nullptr);
double sat_clock(const Eph& e, double t);   // without the relativistic term
// the ephemeris is too old (or too young) at system time t to be used
bool eph_stale(const Eph& e, double t);

// a system time -> GPS time (s of week) by the whole offsets; GLONASS needs the
// date (TimeRefs::glo_date with glo_nt_tod) or a GPS time near it (t_gps_hint,
// s of week; NAN = none) for the day: NAN when neither is known
double sys_to_gpst(Sys s, double t_sys, const TimeRefs& tr, double t_gps_hint = NAN);
double gpst_to_sys(Sys s, double t_gps, const TimeRefs& tr);

// Klobuchar ionospheric delay (s, at L1) for a receiver at lat / lon (deg), a
// satellite at az / el (deg), GPS time t (s of week)
double klobuchar(const IonoUtc& iu, double lat, double lon, double az, double el, double t);
// a simple tropospheric delay (m): Saastamoinen-like, standard atmosphere
double tropo_m(double el_deg, double h_m);

// GLONASS: the state at tb carried to tb + dt (RK4, steps <= 60 s; m, m/s)
void glo_propagate(const Eph& e, double dt, double st[6]);

}  // namespace gnss
