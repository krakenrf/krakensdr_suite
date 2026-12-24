// D-STAR: headers behind their CRC, slow data blocks (messages, GPS sentences)
#include "fuzz.hpp"
#include "dstar/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static DstarPlugin d(h);
    auto& r = d.rx_;
    if (in.u8() & 1) d.reset();
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.04;
        if ((kind & 3) == 0) r.decode_header_bytes(in.bytes(41).data(), kind & 4, static_cast<int64_t>(h.t * 48000));
        else if ((kind & 3) == 1) {
            const auto v = in.bytes(in.u8());
            r.gps_point(std::string(v.begin(), v.end()));
        } else {
            auto v = in.bytes(6);
            static const uint8_t T[] = {0x30, 0x40, 0x50, 0x60, 0xC0};
            if (kind & 0x80) v[0] = static_cast<uint8_t>(T[(kind >> 2) % 5] | (v[0] & 15));
            r.slow_data_block(v.data());
        }
    }
}
