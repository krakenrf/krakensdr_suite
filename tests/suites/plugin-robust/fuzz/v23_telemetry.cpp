// V.23 telemetry: Modbus frames behind their CRC
#include "fuzz.hpp"
#include "v23_telemetry/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static V23Telemetry d(h);
    auto& f = d.slicers_[0].df_[0];
    f.reset();
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.1, d.now_ = h.t;
        if (kind & 1) {   // a packet with a good CRC
            const size_t n = std::max<size_t>(in.u8(), 8);
            auto b = in.bytes(n);
            b[0] = static_cast<uint8_t>(n);
            const uint16_t c = crc_ccitt_false(b.data(), static_cast<int>(n) - 2);
            b[n - 2] = static_cast<uint8_t>(c >> 8), b[n - 1] = static_cast<uint8_t>(c);
            const size_t bad = kind & 2 ? kind >> 2 : 999;
            for (uint8_t v : {0xFF, 0xFF, 0x00}) f.on_char(v, true, 0);
            for (size_t i = 0; i < n; i++)
                if (f.on_char(i == bad ? b[i] ^ 4 : b[i], i != bad, 0)) d.candidate(f);
        } else {
            for (uint8_t v : in.bytes(kind)) f.on_char(v, v & 8, 0);
        }
        h.t += 0.06;
        if (d.pending_) d.emit();
    }
}
