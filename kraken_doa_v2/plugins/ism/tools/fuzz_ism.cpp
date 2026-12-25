// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 KrakenRF Inc. - part of the KrakenSDR `ism` decoder
// plugin, licensed under the GNU General Public License version 2 or later
// (LICENSE in this folder's parent).

// Robustness test of every ISM protocol: bursts of pulses, cut into the rows
// and bits the protocols read (tests/suites/plugin-robust builds it with that
// suite's fuzz.hpp, which is MIT).
#include "fuzz.hpp"
#include "ism/decoder.cpp"

void fuzz_one(In& in) {
    static FuzzHost h;
    h.rate = 2.4e6, h.rf = 433.92e6;
    static IsmDecoder d(h);
    static int64_t at = 0;
    while (in.left()) {
        const int kind = in.u8();
        ism::Burst b;
        h.t += 1, at += 240000;
        b.a = at;
        // two or three widths the burst is made of, in 4 us steps
        int w[4];
        for (int& v : w) v = 2 + in.u8() * (kind & 1 ? 4 : 1);
        std::vector<ism::Pulse> v;
        int64_t t = at;
        const size_t n = in.u16() % 1200 + 8;
        const auto bits = in.bits(kind & 2 ? n : std::min<size_t>(n, 90));
        const int reps = kind & 2 ? 1 : 1 + (kind >> 2) % 8;   // the same row again and again, as remotes send it
        for (int r = 0; r < reps; r++) {
            for (uint8_t x : bits) {
                ism::Pulse p;
                p.t = t;
                switch (kind >> 5 & 3) {
                    case 0: p.on = x ? w[0] : w[1], p.off = w[2]; break;            // PWM
                    case 1: p.on = w[0], p.off = x ? w[1] : w[2]; break;            // PPM
                    case 2: p.on = x ? w[0] : w[1], p.off = x ? w[1] : w[0]; break; // both
                    default: p.on = w[0] * (1 + x), p.off = w[0] * (1 + in.u8() % 3);
                }
                t += p.on + p.off;
                v.push_back(p);
            }
            v.back().off += w[3] * 8;
            t += w[3] * 8;
        }
        b.b = t, b.fc = 1e4, b.bw = 3e4, b.snr_db = 20;
        if (kind & 0x80) b.fsk_sep = 4e4, b.fsk = std::move(v);
        else b.ook = std::move(v);
        d.burst(b);
    }
}
