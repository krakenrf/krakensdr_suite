// RDS / RBDS: groups of good blocks
#include "fuzz.hpp"
#include "rds/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    h.rate = 240000, h.rf = 98.5e6;
    static std::unique_ptr<RdsDecoder> d;
    if (!d) d = std::make_unique<RdsDecoder>(h);
    const uint16_t pi = in.u16();
    d->gd_.set_pty_mode(in.u8() % 3);
    while (in.left()) {
        rds::Group g;
        const int kind = in.u8();
        const uint16_t w[4] = {kind & 0x40 ? in.u16() : pi, in.u16(), in.u16(), in.u16()};
        for (int k = 0; k < 4; k++) g.b[k].v = w[k], g.b[k].st = (kind >> k) & 1 ? 2 : 1;
        if ((kind & 0x30) == 0x30) g.b[1 + kind % 3].st = 0;
        if (g.b[1].v & 0x800) g.cprime = true;
        h.t += 0.0876;
        d->now_ = h.t;
        g.t0 = g.t1 = 0;
        d->on_group(g);
        if (kind & 0x80) d->facts();
    }
}
