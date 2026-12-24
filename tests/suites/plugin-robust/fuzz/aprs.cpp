// APRS: AX.25 frames behind their FCS
#include "fuzz.hpp"
#include "aprs/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static Aprs d(h);
    while (in.left()) {
        const int kind = in.u8();
        const size_t n = in.u8() % 250 + 16;
        auto v = in.bytes(n);
        if (kind & 1) {   // a good address field: SRC>DST, UI, no layer 3
            for (size_t i = 0; i < 14; i++) v[i] = i % 7 == 6 ? 0x60 : static_cast<uint8_t>(((v[i] % 36) < 10 ? '0' + v[i] % 36 : 'A' + v[i] % 36 - 10) << 1);
            v[13] |= 1;
            v[14] = 3, v[15] = 0xF0;
        }
        h.t += 1;
        d.on_frame(v.data(), static_cast<int>(n));
    }
}
