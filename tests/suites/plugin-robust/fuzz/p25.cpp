// P25: Phase 1 link control and trunking signalling blocks, Phase 2 MAC PDUs, behind their CRCs
#include "fuzz.hpp"
#include "p25/decoder.cpp"
#include "p25/p25p2.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static P25Plugin d(h);
    auto& p = d.sink_.p25;
    auto& q = *d.p2_.d_;
    if (in.u8() & 1) d.reset();
    static int64_t at = 0;
    static dig::P25p2Slot sl;
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.03, at += 1440;
        sl.start = at, sl.index++;
        q.sl = &sl;
        switch (kind & 3) {
            case 0: p.tsbk(in.bytes(12).data(), kind & 4); break;
            case 1: p.link_control(in.bytes(9).data(), kind & 4 ? "voice" : "terminator"); break;
            default: {
                auto b = in.bits(210);
                const int ch = kind >> 5 & 3, k = (kind >> 2 & 7) % dig::K_N;
                sl.inbound = k == dig::K_IEMI || k == dig::K_IECI;
                q.ch[ch].inbound = sl.inbound;
                if (!sl.inbound) q.ch[ch].lch = ch & 1;
                q.mac_pdu(b.data(), {k, kind & 0x80 && k != dig::K_OECI ? nullptr : &q.ch[ch], -1, INT64_MIN});
            }
        }
        d.trunk_.tick();
        if (kind & 0x10) p.tick(at), q.sl = nullptr;
    }
}
