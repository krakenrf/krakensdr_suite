// ADS-B: Mode S messages with a good parity - CPR positions, velocities, Comm-B
#include "fuzz.hpp"
#include "adsb/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    h.rate = 2.4e6, h.rf = 1090e6;
    static std::unique_ptr<Adsb> d;
    if (!d) d = std::make_unique<Adsb>(h);
    const int o = in.u8();
    d->option("range", o & 1 ? "0" : "500");
    d->option("cpr", o & 2 ? "local" : "");
    uint32_t ac = in.u32() & 0xFFFFFF;
    while (in.left()) {
        const int kind = in.u8();
        static const int DF[] = {17, 17, 17, 18, 11, 4, 5, 20, 21, 0, 16, 24};
        const int df = DF[kind % 12], n = df == 17 || df == 18 || df >= 16 ? 14 : 7;
        auto m = in.bytes(14);
        m[0] = static_cast<uint8_t>(df << 3 | (m[0] & 7));
        if (kind & 0x40) m[1] = static_cast<uint8_t>(ac >> 16), m[2] = static_cast<uint8_t>(ac >> 8), m[3] = static_cast<uint8_t>(ac);
        m[n - 3] = m[n - 2] = m[n - 1] = 0;
        uint32_t s = modes::syndrome(m.data(), n * 8);
        if (df != 17 && df != 18 && df != 11) s ^= ac;
        m[n - 3] = static_cast<uint8_t>(s >> 16), m[n - 2] = static_cast<uint8_t>(s >> 8), m[n - 1] = static_cast<uint8_t>(s);
        h.t += kind & 0x80 ? 20 : 0.4;
        d->now_ = h.t;
        d->handle(m.data(), n * 8, 0.1f);
    }
}
