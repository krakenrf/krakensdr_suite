// AIS: messages behind their FCS
#include "fuzz.hpp"
#include "ais/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static Ais d(h);
    d.range_km_ = 0;
    while (in.left()) {
        Frame f;
        const int kind = in.u8();
        f.ch = kind & 1;
        const size_t n = in.u8() % 160 + 1;
        f.bytes = in.bytes(n);
        if (kind & 2) f.bytes[0] = static_cast<uint8_t>((kind >> 2) % 28 << 2);
        h.t += 1;
        d.now_ = h.t;
        f.t_open = h.t * 50000, f.t_close = f.t_open + 1000;
        d.on_frame(f);
        d.housekeeping();
    }
}
