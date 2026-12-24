// Radiosondes: frames of every family behind their checks, then the merged state, table and map
#include "fuzz.hpp"
#define NSYM rs41_NSYM
#include "radiosonde/rs41.cpp"
#undef NSYM
#define NSYM modem_NSYM
#define NBYTES modem_NBYTES
#include "radiosonde/modem.cpp"
#undef NSYM
#undef NBYTES
#define NSYM dfm_NSYM
#include "radiosonde/dfm.cpp"
#undef NSYM
#include "radiosonde/imet4.cpp"
#define NSYM mrz_NSYM
#define NBYTES mrz_NBYTES
#include "radiosonde/mrz.cpp"
#undef NSYM
#undef NBYTES
#define NSYM lms6_NSYM
#include "radiosonde/lms6.cpp"
#undef NSYM
#include "radiosonde/decoder.cpp"
void fuzz_one(In& in) {
    using namespace sonde;
    static FuzzHost h;
    static Radiosonde d(h);
    static Rs41 rs41;
    static Dfm dfm;
    static Imet4 imet;
    static Mrz mrz;
    if (in.u8() & 1) d.reset();
    while (in.left()) {
        const int kind = in.u8();
        h.t += kind & 0x80 ? 5 : 1;
        Ctx x;
        x.clk.t0 = h.t, x.clk.idx0 = static_cast<int64_t>(h.t * FS);
        x.raw = true;
        FskCapture c;
        c.pos0 = c.pos_sync = h.t * FS - 40000, c.pos_end = c.pos0 + 30000;
        std::vector<Record> out;
        switch (kind & 7) {
            case 0: case 1: {   // RS41: sub-blocks with their CRCs
                uint8_t f[FRAME_MAX] = {};
                f[56] = kind & 1 ? 0xF0 : 0x0F;
                const size_t len = kind & 1 ? 518 : 320;
                static const uint8_t ID[] = {0x79, 0x7A, 0x7F, 0x7C, 0x7B, 0x82, 0x83, 0x7E, 0x80};
                static const uint8_t LEN[] = {40, 42, 27, 30, 21, 27, 41, 20, 33};
                size_t p = 57;
                while (p + 4 <= len) {
                    const int k = p == 57 ? 0 : in.u8() % 9;
                    const size_t L = in.u8() & 1 ? LEN[k] : in.u8();
                    if (p + 4 + L > len) break;
                    f[p] = ID[k], f[p + 1] = static_cast<uint8_t>(L);
                    const auto v = in.bytes(L);
                    std::copy(v.begin(), v.end(), f + p + 2);
                    if (k == 0 && L >= 40) f[p + 4] = static_cast<uint8_t>('A' + (kind >> 5 & 1)), f[p + 2 + 23] %= NFRAG + 1;
                    const uint16_t crc = crc16_ccitt_false(f + p + 2, L);
                    f[p + 2 + L] = static_cast<uint8_t>(crc), f[p + 3 + L] = static_cast<uint8_t>(crc >> 8);
                    p += 4 + L;
                }
                c.sym.resize(rs41_NSYM);
                for (size_t i = 0; i < c.sym.size(); i++) c.sym[i] = ((f[8 + i / 8] ^ RS41_WHITEN[(8 + i / 8) & 63]) >> (i % 8) & 1) ? 1.0f : -1.0f;
                rs41.decode(c, x, out);
                break;
            }
            case 2: case 3: {
                auto b = in.bytes(121);
                Record r;
                b[1] = kind & 1 ? (kind & 8 ? 0x9F : 0xAF) : 0x20;
                if (kind & 1 ? Meteomodem::decode_m10(b.data(), r) : Meteomodem::decode_m20(b.data(), r)) set_span(r, c, x), out.push_back(r);
                break;
            }
            case 4: {   // DFM: config channels and GPS packets
                for (int k = 0; k < 14; k++) {
                    auto cf = in.bytes(4);
                    uint8_t n[7], pk[13];
                    n[0] = static_cast<uint8_t>(k % 7);
                    for (int i = 0; i < 6; i++) n[1 + i] = i & 1 ? cf[i / 2] & 15 : cf[i / 2] >> 4;
                    dfm.slot_++;
                    dfm.config(n);
                    const auto b = in.bytes(6);
                    for (int i = 0; i < 12; i++) pk[i] = i & 1 ? b[i / 2] & 15 : b[i / 2] >> 4;
                    pk[12] = static_cast<uint8_t>(k % 9);
                    c.pos_sync += FRAME_SAMPLES / 2;
                    dfm.packet(pk, {0, c.pos_sync, c.pos_end, "00"}, c, x, out);
                }
                if (kind & 0x10) dfm.accept(in.u32(), false);
                break;
            }
            case 5: {
                auto b = in.bytes(60);
                static const int L[] = {14, 18, 20, 30, 60};
                static const uint8_t T[] = {1, 2, 4, 5, 3};
                const int k = (kind >> 3) % 5;
                b[0] = 1, b[1] = T[k];
                imet.handle(b.data(), L[k], x.clk.idx0, x, out);
                break;
            }
            case 6: {
                auto b = in.bytes(47);
                if (kind & 8) b[40] = static_cast<uint8_t>(1 + (kind >> 4));
                const uint16_t crc = crc16_modbus(b.data(), 45);
                b[45] = static_cast<uint8_t>(crc), b[46] = static_cast<uint8_t>(crc >> 8);
                c.sym.resize(mrz_NSYM);
                for (size_t i = 0; i < 47 * 8; i++) {
                    const float s = b[i / 8] >> (7 - i % 8) & 1 ? 1.0f : -1.0f;
                    c.sym[2 * i] = s, c.sym[2 * i + 1] = -s;
                }
                mrz.decode(c, x, out);
                break;
            }
            default: {
                auto b = in.bytes(223);
                b[0] = 0x24, b[1] = 0x54, b[2] = 0, b[3] = kind & 8 ? 5 : 0;
                Lms6::frame(b.data(), c, x, out);
            }
        }
        for (auto& r : out) d.record(r, h.t);
    }
}
