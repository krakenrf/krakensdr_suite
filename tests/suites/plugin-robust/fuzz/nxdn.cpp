// NXDN: layer 3 messages of the traffic and control channels behind their CRC
#include "fuzz.hpp"
#include "nxdn/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static NxdnPlugin d(h);
    auto& r = d.rx_;
    if (in.u8() & 1) d.reset();
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.08;
        r.frame_rfct_ = kind >> 5 & 3;
        auto b = in.bits(176);
        switch (kind & 3) {
            case 0: r.layer3(b.data(), 176, "FACCH2"); break;
            case 1: r.layer3(b.data(), kind & 4 ? 72 : 80, "SACCH"); break;
            case 2: r.cac_message(b.data(), 144); break;
            default: r.cac_message(b.data(), 72);
        }
    }
}
