#pragma once

// Which tuners receive the sky. The ARRAY is the set of tuners that receive the
// satellites - not the tuners the VFO has: a KrakenSDR in coherent mode with ONE
// GNSS antenna on CH0 hands the plugin five tuners, four of them open. What an open
// tuner carries of a satellite is nothing (its own noise; CH0's signal leaks into it
// at <= -56 dB, measured on the roof Pi's 5-tuner capture), so every satellite's
// whitened signature is antenna 0's alone - "17 PRNs arrive from ONE direction
// (1.00 alike)", SPOOFING LIKELY - and the open tuners' lower noise (8-9 dB under
// the amplified antenna's) read as a coherent source (+1.7 dB J/N, anti-jam on).
//
// Judged from what the plugin already measures: each tracked satellite's capture
// (its prompts on every antenna, SpatialCap) gives every antenna's own SNR of that
// satellite, (|P_k|^2 - noise_k) / noise_k with noise_k from the antennas' covariance
// (Rin, the same one the signatures are whitened by). Summed over the captures of
// the satellites at >= CN0_MIN (strong ones weigh most), each antenna against the
// best one: an antenna within REL_IN_DB of it receives (out again under
// REL_OUT_DB). Known after KNOWN_N captures; until then every tuner counts and the
// checks that need an array wait (decoder.cpp).
//
// Fewer than two receiving antennas = no array: no direction checks, no bearings,
// no power inversion; the monitor and the receiver see the receiving antenna as a
// one-antenna installation.

#include "receiver.hpp"

#include <complex>
#include <string>
#include <vector>

namespace gnss {

class ArrayRx {
public:
    // an antenna within this much of the best antenna's SNR of the satellites receives (dB) ...
    static constexpr double REL_IN_DB = -12;
    // ... and stops receiving under this (hysteresis against an estimate near the limit)
    static constexpr double REL_OUT_DB = -15;
    static constexpr double CN0_MIN = 33;      // captures of satellites at least this strong (dB-Hz)
    static constexpr double KNOWN_N = 4;       // captures before the first decision
    static constexpr double TAU_S = 60;        // the sums' memory (an antenna plugged in later joins)

    void reset();
    // a retune (another band): the judgement kept - which tuners receive is the antennas' and
    // cables', learnt over minutes - as a PRIOR until a capture on the new band (a band with no
    // satellites erased it: the roof Pi's L5, then L1 went round four open tuners)
    void retuned() { prior_ = known_; }
    bool prior() const { return prior_; }
    // a capture of a tracked satellite at cn0 dB-Hz (its per-antenna prompts, cp.m == m) and the
    // antennas' covariance per sample Rin (m x m)
    void add(const SpatialCap& cp, const std::vector<std::complex<double>>& Rin, int m, double cn0, double t);
    // the decision (once a second); true when the set of receiving antennas changed
    bool update(int m, double t);
    bool known() const { return known_; }
    // the receiving antennas (indices into the VFO's tuners): every one until known
    const std::vector<int>& ants() const { return ants_; }
    // an array the direction checks / bearings / nulling can use: known, 2+ antennas
    bool array() const { return known_ && ants_.size() >= 2; }
    // each antenna's SNR of the satellites against the best one (dB; -99 = none seen)
    std::vector<double> rel_db() const;
    // the fact row ("Array"); "" with one tuner
    std::string fact(int m) const;

private:
    int m_ = 0;
    std::vector<double> acc_;   // per antenna: the captures' SNRs summed (decaying)
    double n_ = 0;              // captures in the sums (decaying)
    double t_ = -1;             // the last capture's time
    bool known_ = false;
    bool prior_ = false;
    std::vector<int> ants_;
};

}  // namespace gnss
