#pragma once

// Single-sideband and CW demodulation of a VFO's complex baseband.
//
// The VFO's frequency is the carrier's: for USB / LSB the suppressed carrier
// (the dial), for CW the signal itself. The samples are brought down to
// SSB_RATE (12 kHz, from any VFO width), one side kept by a complex band-pass -
// USB: 200 .. 2800 Hz above the VFO frequency, LSB: the same below it, CW:
// +-width / 2 around it, shifted up to the BFO pitch - and the real part is
// the audio. A hang AGC (2 ms attack, 0.25 s hang, 0.5 s release) brings it
// to a steady level; its gain stops at a few times the noise floor, so an
// empty channel is quieter than a signal and a keyed carrier's gaps don't
// pump up to full-scale hiss.
//
// One per audio channel / transcription tap; not thread-safe.

#include <complex>
#include <vector>

#include <liquid/liquid.h>

class SsbDemod {
public:
    enum Kind { USB, LSB, CW };
    static constexpr float SSB_RATE = 12000.0f;   // the working rate (Hz), whatever the VFO
    static constexpr float SSB_LO_HZ = 200.0f, SSB_HI_HZ = 2800.0f;
    // the AGC's gain stops where the noise floor's rms x this reaches full level:
    // an empty channel plays ~12 dB under a signal, a weak one in between
    static constexpr float NOISE_REF = 12.0f;

    SsbDemod() = default;
    ~SsbDemod();
    SsbDemod(const SsbDemod&) = delete;
    SsbDemod& operator=(const SsbDemod&) = delete;

    // (re)build for a VFO rate; pitch / width only matter for CW (Hz)
    void setup(float in_rate, Kind kind, float cw_pitch_hz, float cw_width_hz);
    // the VFO's samples -> audio at out_rate(), appended to out
    void process(const std::complex<float>* x, size_t n, std::vector<float>& out);
    float out_rate() const { return rate_; }
    bool ready() const { return !taps_.empty(); }

private:
    Kind kind_ = USB;
    float in_rate_ = 0, rate_ = 0, pitch_ = 700;
    msresamp_crcf pre_ = nullptr;                 // in_rate -> SSB_RATE (wider VFOs only)
    std::vector<std::complex<float>> taps_;       // the complex band-pass
    std::vector<std::complex<float>> hist_;       // its input, twice (contiguous reads)
    size_t hpos_ = 0;
    std::vector<std::complex<float>> pre_out_;
    std::complex<double> bfo_{1, 0}, bfo_step_{1, 0};
    // AGC
    float env_ = 0, noise_p_ = 1e-6f, p_ = 0, gain_ = 1;
    float att_ = 0, rel_ = 0, p_a_ = 0, noise_up_ = 0;
    int hang_ = 0, hang_n_ = 0;
    void release();
};
