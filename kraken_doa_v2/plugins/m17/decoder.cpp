// M17 plugin: 48 kHz complex -> m17::Receiver (m17.cpp).

#include "dig_vocoder.hpp"
#include "m17.hpp"

namespace {

class M17Plugin : public kp::Decoder {
public:
    explicit M17Plugin(kp::Host& h) : Decoder(h), rx_(h) { facts(); }
    void process(const kp::cf* x, size_t n) override { rx_.process(x, n); }
    void reset() override {
        rx_.reset();
        facts();
    }

private:
    m17::Receiver rx_;
    void facts() { host.fact("Voice codec", "Codec 2: " + dig::Codec2Lib::instance().status()); }
};

}  // namespace

KRAKEN_PLUGIN(M17Plugin, {.id = "m17",
                  .name = "M17",
                  .category = "Two-way radio",
                  .description = "M17 amateur digital voice and data: callsigns, voice (Codec 2), SMS, APRS and "
                                 "position. Encrypted streams are shown, not played.",
                  .version = "1.0",
                  .sample_rate = 48000,
                  .min_vfo_rate = 12000,
                  .author = "KrakenSDR",
                  .map = true,
                  .voice = true,
                  .talkers = true})
