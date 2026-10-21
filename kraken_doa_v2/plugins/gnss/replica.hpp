#pragma once

// Band-limited code replicas (Galileo E1, BeiDou B1C, GPS / QZSS L1C - their
// BOC(1,1) part - and BeiDou B1I's BPSK(2)): at 2.4 MHz such a signal is no
// longer a sequence of hard chips. A sample's replica value is the waveform
// as the receiver's +-1.2 MHz band leaves it: chips x the BOC(1,1)
// subcarrier, its Fourier series over one code period kept to +-bw_hz,
// tabulated os = 16 times per chip (one inverse FFT); a sample at code phase
// ph takes the entry nearest ph * os (1/16 chip = 61 ns at 1.023 Mchip/s; the
// phase moves ~0.43 chip per sample, so the rounding averages out over an
// epoch). The DLL's gain is measured on the table's own autocorrelation, so
// the early-late discriminator is right for any shape (BOC(1,1) at +-1.2
// MHz: its side peaks lie at +-0.625 chip, -0.57 deep - side_peak()). The GPS /
// SBAS C/A hot loop keeps its hard chips (receiver.cpp).
//
// The receiver asks for a replica with get_replica(sig, prn, pilot): built
// on first use from the registered code (signals.hpp), shared while anyone
// holds it.

#include "signals.hpp"

#include <cmath>
#include <complex>
#include <cstdint>
#include <memory>
#include <vector>

namespace gnss {

class Replica {
public:
    // chips +1 / -1 (one code period), the modulation, the chip rate; the
    // waveform band-limited to +-bw_hz around the carrier, os entries per chip
    Replica(const std::vector<int8_t>& chips, Mod mod, double chip_hz, double bw_hz = 1.2e6, int os = 16);
    int chips() const { return n_; }
    int os() const { return os_; }
    size_t size() const { return static_cast<size_t>(n_) * static_cast<size_t>(os_); }   // entries per period: chips x os
    // entry i = the waveform at i / os chips, valid for i in [-margin(), size() + margin())
    // (the neighbouring periods: a correlator near the period's ends needs no wrap)
    const float* table() const { return tab_.data() + margin(); }
    int margin() const { return 2 * os_; }
    // the entry nearest code phase ph (chips, any value: taken modulo the period)
    float at(double ph) const {
        const int64_t L = static_cast<int64_t>(size());
        int64_t i = static_cast<int64_t>(std::floor(ph * os_ + 0.5)) % L;
        if (i < 0) i += L;
        return table()[i];
    }
    double rms() const { return rms_; }           // sqrt of the mean square (the band-limited power)
    double kept() const { return kept_; }         // the share of the unfiltered waveform's power inside +-bw_hz
    // R(tau) / R(0) of the waveform (tau in chips, periodic; linear between the 1/os grid points)
    double autocorr(double tau) const;
    // BOC: where the first side peak of |R| lies (chips; +-0.5 unfiltered, +-0.625
    // at +-1.2 MHz - the band moves it out) and its height R / R(0); BPSK: 0, 0
    double side_peak() const { return side_tau_; }
    double side_height() const { return side_r_; }
    // slope of the normalised early-late envelope discriminator
    // D = (|E| - |L|) / (|E| + |L|), E / L at code phase +-d, per chip of
    // (true - local) delay at 0: err = D / dll_gain(d)
    double dll_gain(double d) const;
    // the table sampled like a received period: sample n (0..ns-1) at code
    // phase n * chips / ns (acquisition spectra)
    std::vector<float> sampled(int ns) const;

private:
    int n_ = 0, os_ = 16;
    double rms_ = 0, kept_ = 0, side_tau_ = 0, side_r_ = 0;
    std::vector<float> tab_, acf_;
};

// the replica of signal s's code prn (pilot: its pilot component), built on
// first use and shared while held; prn 0 = a fixed pseudo-random chip
// sequence with the signal's modulation (the noise correlator of
// SigDef::noise_prn 0). nullptr: no code registered for it
std::shared_ptr<const Replica> get_replica(Sig s, int prn, bool pilot);

// the Fourier coefficient of chip pulse shape (mod) at u cycles per chip:
// (1 / Tc) int_0^Tc p(t) e^-j2pi u t / Tc dt (BPSK: e^-jpi u sinc u; BOC(1,1):
// +1 then -1 for half a chip each)
std::complex<double> pulse_ft(Mod mod, double u);

}  // namespace gnss
