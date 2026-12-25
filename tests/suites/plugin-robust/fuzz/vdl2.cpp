// VDL2: AVLC frames behind their FCS - ACARS, XID groups, link control
#include "fuzz.hpp"
#include "vdl2/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static Vdl2 d(h);
    while (in.left()) {
        const int kind = in.u8();
        std::vector<Frame> fr;
        for (int k = 0; k <= (kind & 1); k++) {
            const size_t n = in.u8() % 200 + 9;
            Frame f;
            f.raw = in.bytes(n);
            if (kind & 2) f.raw[8] = 0xAF, f.raw.size() > 9 ? void(f.raw[9] = 0x82) : void();
            if ((kind & 4) && n >= 12) f.raw[8] = 0, f.raw[9] = f.raw[10] = 0xFF, f.raw[11] = 1;
            f.dst = address(f.raw.data());
            f.src = address(f.raw.data() + 4);
            if (kind & 8) f.src.type = 4;
            f.ctl = f.raw[8];
            fr.push_back(std::move(f));
        }
        h.t += 1;
        d.report(fr, h.t - 0.2, h.t - 0.1);
    }
}
