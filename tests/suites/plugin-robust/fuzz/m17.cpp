// M17: link setup, stream data, META, packets and BERT behind their codes
#include "fuzz.hpp"
#include "m17/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static M17Plugin d(h);
    auto& r = d.rx_;
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.04;
        r.frame_a_ = r.frame_b_ + (kind & 0x80 ? 48000 : 0), r.frame_b_ = r.frame_a_ + 1920;
        switch (kind % 5) {
            case 0: r.on_lsf(in.bits(240).data()); break;
            case 1: {   // (decode_frame() lets 1 .. 25 bytes of a last frame through)
                auto b = in.bits(206);
                const uint32_t n = dig::bits_to_u32(b.data() + 201, 5) % 25 + 1;
                if (b[200])
                    for (int i = 0; i < 5; i++) b[201 + i] = n >> (4 - i) & 1;
                r.on_packet(b.data());
                break;
            }
            case 2: r.on_bert(in.bits(197).data()); break;
            case 3: r.meta(in.bytes(14).data(), static_cast<m17::Meta>(kind >> 3 & 3)); break;
            default: r.stream_data(in.bytes(16).data(), kind & 0x40 ? 16 : 8);
        }
    }
}
