// DAB: the FIC's FIGs behind the FIB CRC, the panel made from them, the PAD (dynamic label)
#include "fuzz.hpp"
#include "dab/audio_pad.hpp"
#include "dab/decoder.cpp"
struct Sink : dab::audio::PadDecoder::Sink {
    void label(const std::string& s) override { FuzzHost::text("dynamic label", s); }
};
void fuzz_one(In& in) {
    static FuzzHost h;
    h.rate = 2.4e6, h.rf = 202.928e6;
    static DabDecoder d(h);
    if (in.u8() & 1) {
        d.clear_state();
        d.figs_.clear();
        d.ens_.clear();
        while (in.left()) {
            const int kind = in.u8();
            auto f = in.bytes(30);
            f.resize(32);
            h.t += 0.096;
            d.figs_.begin_frame();
            if (kind & 1) {   // FIG 0/0 first: the ensemble is known
                const uint8_t g[] = {0x05, 0x00, 0x1A, 0x01, 0x00, 0x00};
                std::copy(g, g + 6, f.begin());
            }
            d.figs_.fib(f.data(), (kind >> 1) & 3, h.t);
            if (kind & 0x10) {
                d.last_good_fic_ = h.t;
                d.update_country(h.t);
                d.update_choices();
                d.select_service(kind & 0x20 ? 40 : -1);
                d.update_ui(h.t);
                d.update_programme_facts();
                d.update_map();
            }
            if (kind & 0x40) d.apply_reconfiguration(kind);
        }
    } else {
        Sink s;
        dab::audio::PadDecoder p(s);
        while (in.left()) {
            const auto fp = in.bytes(2);
            const auto x = in.bytes(in.u8() % 196);
            p.feed(fp.data(), x.data(), x.size(), fp[1] & 0x80);
        }
    }
}
