// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KrakenRF Inc. - part of the KrakenSDR `flarm` decoder
// plugin, licensed under the GNU General Public License version 3 (LICENSE in
// this folder's parent).

// Robustness test of the packet layer and the aircraft state behind the CRC /
// LDPC code (tests/suites/plugin-robust builds it with that suite's fuzz.hpp,
// which is MIT).
#include "fuzz.hpp"
#include "flarm/packet.cpp"
#include "flarm/decoder.cpp"

// the 48 parity bits (the last 6 bytes) that make the packet pass every check:
// Gaussian elimination over the parity-check matrix
static bool put_parity(uint8_t* b) {
    using namespace pkt;
    const Graph& g = graph();
    constexpr int R = ogn::LDPC_ROWS, K = BITS - R;
    uint64_t row[R];
    std::memset(b + K / 8, 0, static_cast<size_t>(R / 8));
    for (int r = 0; r < R; r++) {
        int p = 0;
        for (int k = 0; k < BYTES; k++) p += __builtin_popcount(b[k] & g.mask[r][k]);
        row[r] = static_cast<uint64_t>(p & 1) << 63;
        for (int c = 0; c < R; c++)
            if (g.mask[r][(K + c) / 8] & (0x80 >> ((K + c) % 8))) row[r] |= 1ULL << c;
    }
    for (int c = 0; c < R; c++) {
        int p = c;
        while (p < R && !(row[p] >> c & 1)) p++;
        if (p == R) return false;
        std::swap(row[c], row[p]);
        for (int r = 0; r < R; r++)
            if (r != c && (row[r] >> c & 1)) row[r] ^= row[c];
    }
    for (int c = 0; c < R; c++)
        if (row[c] >> 63) b[(K + c) / 8] |= static_cast<uint8_t>(0x80 >> ((K + c) % 8));
    return ldpc_ok(b);
}

void fuzz_one(In& in) {
    static FuzzHost h;
    h.rate = 2.4e6, h.rf = 868.3e6;
    static FlarmDecoder d(h);
    d.now_ = h.t;
    while (in.left()) {
        const int kind = in.u8();
        auto b = in.bytes(26);
        h.t += kind & 0x80 ? 20 : 0.5;
        d.now_ = h.t;
        flarm::RxPacket p{};
        p.level_db = -20, p.snr_db = 20;
        if (kind & 1) {
            const uint16_t c = pkt::crc16_flarm(b.data());
            b[24] = static_cast<uint8_t>(c >> 8), b[25] = static_cast<uint8_t>(c);
            if (!pkt::accept_flarm(b.data(), &p.frame)) continue;
        } else {
            if (kind & 2) b[3] &= 0x3F;                              // not encrypted
            if (kind & 4) b[0] = 1, b[1] = 2, b[2] = 3;              // the same aircraft again
            if (__builtin_popcount(pkt::le32(b.data()) & 0x0FFFFFFFu) & 1) b[3] ^= 8;
            if (!put_parity(b.data())) FuzzHost::bad("ldpc", "the parity bits have no solution");
            float soft[208];
            for (int i = 0; i < 208; i++) soft[i] = b[static_cast<size_t>(i / 8)] >> (7 - i % 8) & 1 ? 1.0f : -1.0f;
            if (!pkt::accept_ogn(b.data(), soft, 1.0f, &p.frame)) continue;
        }
        if (d.rx_.windows().empty()) break;
        d.on_packet(p);
    }
}
