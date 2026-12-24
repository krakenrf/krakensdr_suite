// YSF: callsign fields and data units behind their CRC
#include "fuzz.hpp"
#include "ysf/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static YsfPlugin d(h);
    auto& r = d.rx_;
    if (in.u8() & 1) d.reset();
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.1;
        r.frame_a_ = r.frame_b_, r.frame_b_ += 4800;
        dig::ysf::Fich f;
        const uint32_t v = in.u32();
        f.raw = v, f.fi = v & 3, f.cs = v >> 2 & 3, f.cm = v >> 4 & 3, f.bn = v >> 6 & 3, f.bt = v >> 8 & 3, f.fn = v >> 10 & 7;
        f.ft = v >> 13 & 7, f.dev = v >> 16 & 1, f.mr = v >> 17 & 7, f.voip = v >> 20 & 1, f.dt = v >> 21 & 3, f.sql = v >> 23 & 1, f.sc = v >> 24 & 127;
        if (kind & 0x40) r.begin_call();
        r.call_.cm = f.cm;
        r.apply_fich(f);
        if (kind & 1) r.csd(kind >> 1 & 7, in.bits(80).data());
        else r.data_unit(kind >> 1 & 15, in.bits(160).data(), kind & 0x20 ? 20 : 10);
        if (kind & 0x80) r.flush_data(f);
    }
}
