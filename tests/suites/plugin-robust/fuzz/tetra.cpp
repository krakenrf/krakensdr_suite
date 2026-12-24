// TETRA: BSCH, BNCH, AACH and signalling blocks behind their CRC (MAC, LLC, MLE, CMCE, MM, SDS)
#include "fuzz.hpp"
#include "tetra/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    h.rf = 392.5e6;
    static TetraPlugin d(h);
    auto& r = d.rx_;
    const int o = in.u8();
    if (o & 1) d.reset();
    r.have_cell_ = true;
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.0142;
        r.slot_start_ += 510;
        r.tn_ = kind & 3 ? kind & 3 : 4;
        switch (kind >> 2 & 7) {
            case 0: r.bsch(in.bits(60).data()); break;
            case 1: r.sysinfo(in.bits(124).data()); break;
            case 2: r.aach(in.bits(30).data()); break;
            case 3: case 4: r.mac_pdus(in.bits(268).data(), 268, "SCH/F", false); break;
            case 5: r.mac_pdus(in.bits(124).data(), 124, "STCH", kind & 0x80); break;
            default: {   // a TM-SDU of any length
                const int n = in.u16() % 2700;
                dig::TetraMacInfo m;
                m.addr_type = 1, m.ssi = in.u32() & 0xFFFFFF, m.enc = 0;
                r.tm_sdu(in.bits(static_cast<size_t>(n)).data(), n, m, "SCH/F");
            }
        }
    }
}
