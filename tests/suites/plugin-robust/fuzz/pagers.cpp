// Pagers: POCSAG codewords and FLEX frames whose BCH codes are good
#include "fuzz.hpp"
#include "pagers/bch.hpp"
#include "pagers/flex.hpp"
#include "pagers/pages.hpp"
#include "pagers/pocsag.hpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static pagers::Pages pg{h};
    if (in.u8() & 1) {
        static std::unique_ptr<pagers::PocsagChain> p;
        if (!p) p = std::make_unique<pagers::PocsagChain>(1200, 38400.0, h, pg);
        while (in.left()) {
            const uint32_t info = in.u32() >> 11;   // 21 bits; a valid codeword from them
            uint32_t cw = info << 10;
            for (int i = 30; i >= 10; i--)
                if (cw & (1u << i)) cw ^= 0x769u << (i - 10);
            cw = (info << 10 | (cw & 0x3FF)) << 1;
            cw |= static_cast<uint32_t>(__builtin_parity(cw));
            h.t += 0.03;
            p->t_ = h.t;
            p->handle_codeword(cw, info & 15);
        }
        p->end_message();
    } else {
        static std::unique_ptr<pagers::FlexRx> f;
        if (!f) f = std::make_unique<pagers::FlexRx>(h, pg, 38400.0);
        while (in.left()) {
            const int kind = in.u8();
            h.t += 1.875;
            f->t_now_ = h.t;
            pagers::FlexRx::Phase& p = f->ph_[0];
            for (int i = 0; i < 88; i++) p.w[i] = in.u32() & 0x1FFFFF, p.ok[i] = !(kind & 1) || in.u8() % 16;
            // the block information word: addresses from 1 + a, vectors at v; its sum check good
            if (kind & 2) {
                uint32_t w = (p.w[0] & 0x1FFFF0) & ~(0x3Fu << 10);
                w |= static_cast<uint32_t>(2 + kind % 30) << 10;
                w &= ~(3u << 8);
                uint32_t s = 0;
                for (int k = 4; k < 21; k += 4) s += (w >> k) & 15;
                p.w[0] = w | ((15 - s) & 15);
            }
            f->parse_phase(0);
            f->expire(h.t);
        }
    }
}
