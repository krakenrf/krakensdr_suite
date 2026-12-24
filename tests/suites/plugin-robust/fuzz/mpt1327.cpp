// MPT1327: address codewords of control and traffic channels behind their check
#include "fuzz.hpp"
#include "mpt1327/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static Mpt1327Plugin d(h);
    auto& r = d.rx_;
    if (in.u8() & 1) d.reset();
    static int64_t at = 0;
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.107, at += 5120;
        const uint64_t v = (static_cast<uint64_t>(in.u16()) << 32 | in.u32()) | 1ULL << 47;
        dig::Mpt1327Receiver::Slot s;
        s.sync_end = at, s.which = kind & 1, s.sys = kind & 2 ? 0x1234 : in.u16() & 0x7FFF, s.addr = v, s.err = kind >> 6 & 1;
        if (kind & 4) r.slot(s);
        else if (kind & 8) r.address(v, kind & 1, kind & 2, at, at + 2560);
        else r.traffic(v, at, at + 2560);
    }
}
