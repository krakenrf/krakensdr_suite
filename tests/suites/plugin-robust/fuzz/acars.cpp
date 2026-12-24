// ACARS: blocks behind their BCS; the character collector with raw characters
#include "fuzz.hpp"
#include "acars/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static Acars d(h);
    while (in.left()) {
        const int kind = in.u8();
        const size_t n = in.u8() % 236 + 13;
        auto v = in.bytes(n);
        if (kind & 1) v[n - 1] = kind & 2 ? acars::ETB : acars::ETX;
        if (kind & 4) v[12 < n ? 12 : n - 1] = 2;   // STX: with text
        acars::Block b;
        h.t += 1;
        if (acars::parse(v.data(), static_cast<int>(n), b)) d.on_block(b, kind >> 5, h.t - 1, h.t, 100);
    }
}
