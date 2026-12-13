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
                  .description = "M17 amateur digital voice and data (4FSK, 4800 symbols/s, 9 kHz): link setup "
                                 "(source / destination callsigns, TYPE, encryption, CAN), stream frames with voice "
                                 "(Codec 2 3200 and 1600 + data, through the installed libcodec2), data streams, "
                                 "packet mode (SMS, APRS and other data), BERT and end of transmission. Late join "
                                 "from the LICH; META text, GNSS position (map) and extended callsigns. Encrypted "
                                 "streams are shown and not played.",
                  .version = "1.0",
                  .sample_rate = 48000,
                  .min_vfo_rate = 12000,
                  .author = "KrakenSDR",
                  .map = true,
                  .voice = true,
                  .talkers = true})
