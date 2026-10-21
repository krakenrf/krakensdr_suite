#pragma once

// Position / velocity / time from the tracked satellites: iterative least
// squares on the pseudoranges (Earth rotation during the transit, satellite
// clock + relativity + TGD, Klobuchar ionosphere, a simple troposphere),
// velocity and clock drift from the Dopplers, DOP, and a residual check
// (RAIM: one bad satellite found and left out).

#include "nav.hpp"

#include <string>
#include <vector>

namespace gnss {

struct Meas {
    int prn = 0;
    double t_tx = 0;          // transmit time (GPS s of week, satellite clock)
    double doppler = 0;       // Hz (receiver clock drift included)
    double cn0 = 0;
    const Ephemeris* eph = nullptr;
    // filled by solve()
    Vec3 sat, vel;
    double dt_sv = 0;
    double az = 0, el = 0;
    double resid = 0;         // pseudorange residual (m)
    double dop_resid = 0;     // Doppler residual (Hz)
    bool used = false;
};

struct Fix {
    bool ok = false;
    Vec3 pos;
    double lat = 0, lon = 0, h = 0;
    double t_rx = 0;          // GPS time (s of week) of the receive instant
    double clk_s = 0;         // receiver clock: the receive instant's assumed time minus GPS time
    Vec3 vel;                 // ECEF m/s
    double ve = 0, vn = 0, vu = 0;
    double drift_hz = 0;      // receiver oscillator offset at L1 (Hz)
    bool have_vel = false;
    double gdop = 0, pdop = 0, hdop = 0, vdop = 0;
    int used = 0;
    double rms = 0;           // pseudorange residual rms (m)
    int excluded = 0;         // RAIM: the satellite left out (0 = none)
    double excluded_resid = 0;
    double rms_all = 0;       // before any exclusion
    std::string why;          // no fix: the reason
};

// t_rx_guess: the receive instant's GPS time (s of week) if known, else <= 0
// (a first fix: from the transmit times). iono: the broadcast parameters.
bool solve(std::vector<Meas>& m, const IonoUtc& iu, double t_rx_guess, const Vec3* pos_guess, Fix* f);

}  // namespace gnss
