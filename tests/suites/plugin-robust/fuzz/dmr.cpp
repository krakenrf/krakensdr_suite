// DMR: link control, CSBK / MBC, short LC and voice bursts behind their checks
#include "fuzz.hpp"
#include "dmr/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static DmrPlugin d(h);
    auto& p = d.sink_.dmr;
    static int64_t at = 0;
    const int o = in.u8();
    if (o & 1) d.reset();
    d.option("verbose", o & 2 ? "1" : "0");
    d.option("traffic", o & 4 ? "1" : "0");
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.03, at += 1440;
        p.burst_a_ = at, p.burst_b_ = at + 1440, p.burst_bs_ = kind & 0x80;
        const int slot = (kind >> 3) % 3;
        switch (kind & 7) {
            case 0: case 1: p.full_lc(slot, in.bytes(12).data(), kind & 1 ? "embedded" : "header"); break;
            case 2: case 3: {
                const auto a = in.bytes(12), b = in.bytes(12), c = in.bytes(12);
                const uint8_t* cont[2] = {b.data(), c.data()};
                p.csbk(slot, a.data(), kind & 0x40 ? cont : nullptr, kind & 0x40 ? 1 + (kind & 1) : 0);
                break;
            }
            case 4: p.mbc_block(slot, kind & 0x40 ? 4 : 5, in.bytes(12).data()); break;
            case 5: p.cach_short_lc(in.bits(24).data(), kind >> 5 & 3); break;
            case 6: p.short_lc(in.u32() & 0xFFFFFFF); break;
            default: p.voice_burst(slot, in.bits(264).data());
        }
        if (kind & 0x20) p.tick(at + 1440);
    }
}
