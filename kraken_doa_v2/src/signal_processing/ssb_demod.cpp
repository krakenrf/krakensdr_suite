#include "signal_processing/ssb_demod.hpp"

#include <algorithm>
#include <cmath>

SsbDemod::~SsbDemod() { release(); }

void SsbDemod::release() {
    if (pre_) msresamp_crcf_destroy(pre_);
    pre_ = nullptr;
}

void SsbDemod::setup(float in_rate, Kind kind, float cw_pitch_hz, float cw_width_hz) {
    release();
    kind_ = kind;
    in_rate_ = std::max(in_rate, 500.0f);
    // everything at SSB_RATE: a wider VFO brought down (the band-pass then costs the
    // same at any width), a narrower one up - its audio would otherwise end at half
    // its rate (a 2 kHz CW VFO: 1 kHz, and a 1.2 kHz pitch aliased to 800 Hz)
    if (std::fabs(in_rate_ - SSB_RATE) > 0.01f * SSB_RATE) pre_ = msresamp_crcf_create(SSB_RATE / in_rate_, 60.0f);
    rate_ = SSB_RATE;
    const float nyq = 0.5f * rate_;
    // the pass band (Hz from the VFO frequency) and its transition
    float lo, hi, trans;
    if (kind == CW) {
        const float w = std::clamp(cw_width_hz, 50.0f, std::min(3000.0f, 1.8f * nyq));
        lo = -0.5f * w;
        hi = 0.5f * w;
        trans = std::clamp(0.5f * w, 60.0f, 300.0f);
        pitch_ = std::clamp(cw_pitch_hz, 200.0f, 2000.0f);
    } else {
        // a VFO narrower than the voice band keeps what it has of it
        lo = SSB_LO_HZ;
        hi = std::max(lo + 300.0f, std::min(SSB_HI_HZ, nyq - 100.0f));
        trans = 250.0f;
        if (kind == LSB) {
            const float l = lo;
            lo = -hi;
            hi = -l;
        }
        pitch_ = 0;
    }
    // Kaiser low-pass of half the pass band's width, shifted to its centre
    const float centre = 0.5f * (lo + hi), half = 0.5f * (hi - lo);
    unsigned n = static_cast<unsigned>(std::lround(3.62f * rate_ / trans)) | 1u;
    n = std::clamp(n, 31u, 401u);
    std::vector<float> h(n);
    // the windowed sinc's cutoff is its -6 dB point: the pass band's edges (a "500 Hz" CW
    // filter is 500 Hz wide at -6 dB, as receivers label it)
    liquid_firdes_kaiser(n, std::min(0.49f, half / rate_), 60.0f, 0.0f, h.data());
    float sum = 0;
    for (float v : h) sum += v;
    taps_.assign(n, {0, 0});
    const float m = 0.5f * (n - 1);
    for (unsigned i = 0; i < n; i++) {
        // the filter runs on the newest-last history: tap i multiplies x[t - (n - 1 - i)],
        // so its lag from the centre is m - i
        const float ph = 2.0f * static_cast<float>(M_PI) * centre * (m - static_cast<float>(i)) / rate_;
        taps_[i] = std::polar(h[i] / sum, ph);
    }
    hist_.assign(2 * n, {0, 0});
    hpos_ = 0;
    bfo_ = {1, 0};
    bfo_step_ = std::polar(1.0, 2.0 * M_PI * pitch_ / rate_);
    // AGC: 2 ms attack, 0.25 s hang, 0.5 s release; power over 20 ms; the
    // noise floor follows a minimum, rising ~2 dB/s
    att_ = 1.0f - std::exp(-1.0f / (0.002f * rate_));
    rel_ = std::exp(-1.0f / (0.5f * rate_));
    hang_n_ = static_cast<int>(0.25f * rate_);
    p_a_ = 1.0f - std::exp(-1.0f / (0.02f * rate_));
    noise_up_ = 0.5f / rate_;
    env_ = 0;
    p_ = 0;
    noise_p_ = 1e-12f;
    gain_ = 1;
    hang_ = 0;
}

void SsbDemod::process(const std::complex<float>* x, size_t n, std::vector<float>& out) {
    if (taps_.empty() || n == 0) return;
    const std::complex<float>* in = x;
    size_t nin = n;
    if (pre_) {
        pre_out_.resize(static_cast<size_t>(std::ceil(n * rate_ / in_rate_)) + 256);
        unsigned ny = 0;
        msresamp_crcf_execute(pre_, const_cast<liquid_float_complex*>(reinterpret_cast<const liquid_float_complex*>(x)),
                              static_cast<unsigned>(n), reinterpret_cast<liquid_float_complex*>(pre_out_.data()), &ny);
        in = pre_out_.data();
        nin = ny;
    }
    const size_t nt = taps_.size();
    const size_t base = out.size();
    out.resize(base + nin);
    for (size_t i = 0; i < nin; i++) {
        hist_[hpos_] = in[i];
        hist_[hpos_ + nt] = in[i];
        hpos_ = (hpos_ + 1) % nt;
        // oldest at hist_[hpos_], newest at hist_[hpos_ + nt - 1]
        const std::complex<float>* h = &hist_[hpos_];
        float re = 0, im = 0;
        for (size_t k = 0; k < nt; k++) {
            const std::complex<float> a = h[k], b = taps_[k];
            re += a.real() * b.real() - a.imag() * b.imag();
            im += a.real() * b.imag() + a.imag() * b.real();
        }
        std::complex<float> v(re, im);
        if (kind_ == CW) {
            // the carrier (0 Hz) heard at the pitch
            v *= std::complex<float>(static_cast<float>(bfo_.real()), static_cast<float>(bfo_.imag()));
            bfo_ *= bfo_step_;
        }
        const float y = v.real();
        // hang AGC
        const float a = std::fabs(y);
        if (a > env_) {
            env_ += att_ * (a - env_);
            hang_ = hang_n_;
        } else if (hang_ > 0) {
            hang_--;
        } else {
            env_ *= rel_;
        }
        p_ += p_a_ * (y * y - p_);
        if (p_ < noise_p_) noise_p_ += 0.05f * (p_ - noise_p_);
        else noise_p_ *= 1.0f + noise_up_;
        const float ref = std::max({env_, NOISE_REF * std::sqrt(noise_p_), 1e-9f});
        gain_ = 0.3f / ref;
        float o = y * gain_;
        if (std::fabs(o) > 0.95f) o = 0.95f * std::tanh(o / 0.95f);
        out[base + i] = o;
    }
    const double r = std::abs(bfo_);
    if (r > 0) bfo_ /= r;
}
