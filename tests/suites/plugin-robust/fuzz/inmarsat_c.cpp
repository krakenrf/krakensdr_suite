// Inmarsat-C: frames of packets with good sum checks - bulletin boards, EGC messages, BD / BE continuations
#include "fuzz.hpp"
#include "inmarsat_c/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static InmarsatC d(h);
    while (in.left()) {
        inmc::FrameResult fr;
        fr.symbols = inmc::DATA_SYMS;
        auto& b = fr.bytes;
        std::fill(b.begin(), b.end(), 0);
        size_t at = 0;
        for (int k = in.u8() % 6; k >= 0 && at + 4 < b.size(); k--) {
            static const uint8_t T[] = {0x7D, 0xB1, 0xB2, 0xBD, 0xBE, 0x81, 0x6C, 0x27, 0xAB, 0xAA, 0x83, 0xC0};
            const int c = in.u8();
            const uint8_t t = c < 200 ? T[c % 12] : static_cast<uint8_t>(c);
            const size_t room = b.size() - at;
            size_t len = t < 0x80 ? static_cast<size_t>((t & 15) + 1) : t < 0xC0 ? in.u8() + 2u : in.u16() % 640 + 3u;
            if (len < 3 || len > room) break;
            uint8_t* p = b.data() + at;
            const auto v = in.bytes(len);
            std::copy(v.begin(), v.end(), p);
            p[0] = t;
            if (t >= 0x80 && t < 0xC0) p[1] = static_cast<uint8_t>(len - 2);
            if (t >= 0xC0) p[1] = static_cast<uint8_t>((len - 3) >> 8), p[2] = static_cast<uint8_t>(len - 3);
            p[len - 2] = p[len - 1] = 0;
            inmc::fletcher_make(p, static_cast<int>(len), &p[len - 2], &p[len - 1]);
            at += len;
        }
        h.t += 8.64;
        d.frame(fr, h.t - 8.64, h.t, 1);
    }
}
