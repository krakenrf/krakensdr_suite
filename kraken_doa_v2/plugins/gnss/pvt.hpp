#pragma once

// Position / velocity / time from the tracked satellites of every system:
// iterative least squares on the pseudoranges (Earth rotation during the
// transit, satellite clock + relativity + group delay, Klobuchar ionosphere
// scaled to each carrier, a simple troposphere), velocity and clock drift
// from the Dopplers, DOP, and a residual check (RAIM: one bad satellite found
// and left out). The unknowns: the position and one receiver clock per
// system group present - GPS / QZSS / SBAS share one, Galileo, BeiDou,
// GLONASS and NavIC have their own (their time scales and the receiver's
// group delays differ): with only GPS it is the classic 4-unknown solution.

#include "eph.hpp"

#include <array>
#include <cmath>
#include <string>
#include <vector>

namespace gnss {

constexpr int NUM_CLK = 5;   // clock groups: 0 GPS / QZSS / SBAS, 1 Galileo, 2 BeiDou, 3 GLONASS, 4 NavIC
inline int clock_group(Sys s) {
    switch (s) {
    case Sys::GAL: return 1;
    case Sys::BDS: return 2;
    case Sys::GLO: return 3;
    case Sys::IRN: return 4;
    default: return 0;
    }
}
inline const char* clock_group_name(int g) {
    static const char* n[NUM_CLK] = {"GPS", "Galileo", "BeiDou", "GLONASS", "NavIC"};
    return g >= 0 && g < NUM_CLK ? n[g] : "?";
}

struct Meas {
    int key = 0;              // the satellite
    Sys sys = Sys::GPS;
    double t_tx = 0;          // transmit time in its system's time (s of week; GLONASS s of day), satellite clock
    double doppler = 0;       // Hz (receiver clock drift included)
    double cn0 = 0;
    const Eph* eph = nullptr;
    // filled by solve()
    Vec3 sat, vel;
    double dt_sv = 0;
    double az = 0, el = 0;
    double resid = 0;         // pseudorange residual (m)
    double dop_resid = 0;     // Doppler residual (Hz)
    bool used = false;
    // other systems / carriers
    double to_gpst = 0;       // t_tx + to_gpst = GPS time (the whole offsets: sys_to_gpst)
    double lambda = LAMBDA;   // its carrier's wavelength (m)
    double iono_scale = 1;    // the L1 ionospheric delay x this = its carrier's ((f_L1 / f)^2)
    // corrections from outside the broadcast ephemeris (SBAS long-term / fast
    // corrections and ionosphere grid ...: a MeasCorrReg below fills them)
    Vec3 dsat;                // added to the satellite's ECEF position (m)
    double dclk_s = 0;        // added to the satellite clock correction (s)
    double dpr_m = 0;         // added to the measured pseudorange (m)
    double iono_m = NAN;      // the slant ionospheric delay at its carrier (m); NAN = Klobuchar x iono_scale
    double t_gps() const { return t_tx + to_gpst; }
    bool corrected() const { return dsat.x != 0 || dsat.y != 0 || dsat.z != 0 || dclk_s != 0 || dpr_m != 0 || std::isfinite(iono_m); }
};

// A module with corrections for the fix (SBAS: its decoder's state, read with
// ctx.find_state<T>() - navdec.hpp: T in a named namespace when the decoder is
// another file) registers a function that fills a measurement's correction
// fields; decoder.cpp runs every one on every measurement before the fix
// (rx_pos: the last fix's position for pierce points etc.; before one the
// station's location, height 0, when known; else nullptr)
struct NavCtx;
using MeasCorrFn = void (*)(const NavCtx& ctx, Meas& q, const Vec3* rx_pos);
struct MeasCorrReg {
    MeasCorrReg(const char* name, MeasCorrFn fn);
};
void correct_meas(const NavCtx& ctx, Meas& q, const Vec3* rx_pos);

struct Fix {
    bool ok = false;
    Vec3 pos;
    double lat = 0, lon = 0, h = 0;
    double t_rx = 0;          // GPS time (s of week) of the receive instant
    double clk_s = 0;         // receiver clock: the receive instant's assumed time minus the reference group's time
    Vec3 vel;                 // ECEF m/s
    double ve = 0, vn = 0, vu = 0;
    double drift_hz = 0;      // receiver oscillator offset at L1 (Hz)
    bool have_vel = false;
    double gdop = 0, pdop = 0, hdop = 0, vdop = 0;
    int used = 0;
    double rms = 0;           // pseudorange residual rms (m)
    int excluded = 0;         // RAIM: the satellite left out (its key; 0 = none)
    double excluded_resid = 0;
    double rms_all = 0;       // before any exclusion
    // the clock groups in the solution: the reference (the first present -
    // GPS when it is there) and every other one's inter-system bias against it
    int ref_group = 0;
    std::array<bool, NUM_CLK> group_on{};
    std::array<double, NUM_CLK> isb_s{};   // group clock - reference clock (s)
    std::array<double, NUM_CLK> isb_dop{}; // its standard error over the ranges' (the solution's covariance; 0 = none)
    std::array<int, NUM_SYS> used_sys{};   // satellites used per system
    std::string why;          // no fix: the reason
};

// t_rx_guess: the receive instant's GPS time (s of week) if known, else <= 0
// (a first fix: from the transmit times). iono: the broadcast parameters.
// Needs 3 + (clock groups present) satellites. RAIM needs 2 more than that; a
// group with one satellite only fixes its own clock (no redundancy from it).
// GDOP counts the reference group's clock only
bool solve(std::vector<Meas>& m, const IonoUtc& iu, double t_rx_guess, const Vec3* pos_guess, Fix* f);
// the unknowns the measurements need: 3 + their clock groups
int unknowns(const std::vector<Meas>& m);

}  // namespace gnss
