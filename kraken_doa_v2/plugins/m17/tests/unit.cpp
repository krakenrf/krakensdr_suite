// Unit tests of plugins/m17/m17_coding.cpp against the M17 spec's own
// vectors (v2.1.1) and round trips, and the TYPE table over all 65536 values
// (which readings are valid, which play voice, which bits are identity).
// Build and run: plugins/m17/tests/run_unit.sh
#include "m17_coding.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace m17;

static int fails = 0, checks = 0;
#define CHECK(c, ...)                                   \
    do {                                                \
        checks++;                                       \
        if (!(c)) {                                     \
            fails++;                                    \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
        }                                               \
    } while (0)

// The spec's convolutional encoder, from its definition (G1 = 1 + D^3 + D^4,
// G2 = 1 + D + D^2 + D^4, output read alternately G1, G2), independent of
// dig_fec
static std::vector<uint8_t> spec_conv(const std::vector<uint8_t>& in) {
    std::vector<uint8_t> x = in;
    for (int i = 0; i < 4; i++) x.push_back(0);
    std::vector<uint8_t> o;
    uint8_t d[5] = {0, 0, 0, 0, 0};   // d[0] = current, d[k] = D^k
    for (uint8_t b : x) {
        for (int k = 4; k > 0; k--) d[k] = d[k - 1];
        d[0] = b;
        o.push_back(d[0] ^ d[3] ^ d[4]);
        o.push_back(d[0] ^ d[1] ^ d[2] ^ d[4]);
    }
    return o;
}
// the linearized patterns as printed in the spec
static const int P1_SPEC[61] = {1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1,
                                1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1,
                                0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1};
static const int P2_SPEC[12] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0};
static const int P3_SPEC[8] = {1, 1, 1, 1, 1, 1, 1, 0};

static std::vector<uint8_t> spec_punct(const std::vector<uint8_t>& t2, const int* pat, int per) {
    std::vector<uint8_t> o;
    for (size_t j = 0; j < t2.size(); j++)
        if (pat[j % per]) o.push_back(t2[j]);
    return o;
}

int main() {
    std::mt19937 rng(17);
    // --- CRC: Table "CRC Test Vectors"
    {
        CHECK(crc16(nullptr, 0) == 0xFFFF, "crc empty %04X", crc16(nullptr, 0));
        const uint8_t a[] = {'A'};
        CHECK(crc16(a, 1) == 0x206E, "crc A %04X", crc16(a, 1));
        const uint8_t s[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
        CHECK(crc16(s, 9) == 0x772B, "crc 123456789 %04X", crc16(s, 9));
        uint8_t all[256];
        for (int i = 0; i < 256; i++) all[i] = static_cast<uint8_t>(i);
        CHECK(crc16(all, 256) == 0x1C31, "crc 00..FF %04X", crc16(all, 256));
        // appended CRC -> 0 (section CRC: "a CRC computed over the entire 30-byte LSF ... equals zero")
        uint8_t lsf[30];
        for (int t = 0; t < 1000; t++) {
            for (int i = 0; i < 28; i++) lsf[i] = static_cast<uint8_t>(rng());
            const uint16_t c = crc16(lsf, 28);
            lsf[28] = c >> 8;
            lsf[29] = c & 0xFF;
            CHECK(crc16(lsf, 30) == 0, "crc residue");
            // every 1..4 bit error is detected (hamming distance 5 up to 241 bits)
            for (int e = 1; e <= 4; e++) {
                uint8_t m[30];
                memcpy(m, lsf, 30);
                std::vector<int> pos;
                while (static_cast<int>(pos.size()) < e) {
                    int p = static_cast<int>(rng() % 240);
                    bool dup = false;
                    for (int q : pos) dup |= q == p;
                    if (!dup) pos.push_back(p);
                }
                for (int p : pos) m[p / 8] ^= static_cast<uint8_t>(0x80 >> (p % 8));
                CHECK(crc16(m, 30) != 0, "crc missed a %d-bit error", e);
            }
        }
    }
    // --- addresses: the appendix's example and the signature test vector's bytes
    {
        CHECK(addr_encode("AB1CD") == 0x9FDD51ULL, "AB1CD %llX", (unsigned long long)addr_encode("AB1CD"));
        CHECK(addr_encode("N0CALL") == 0x00004B13D106ULL, "N0CALL %llX", (unsigned long long)addr_encode("N0CALL"));
        CHECK(addr_encode("W1AW") == 0x0000001680B7ULL, "W1AW %llX", (unsigned long long)addr_encode("W1AW"));
        CHECK(addr_encode("ABC") == addr_encode("ABC      "), "trailing spaces");
        CHECK(addr_encode("abc") == addr_encode("ABC"), "lower case");
        CHECK(addr_encode(".........") == 0xEE6B27FFFFFFULL, "max %llX", (unsigned long long)addr_encode("........."));
        CHECK(addr_decode(0x9FDD51ULL) == "AB1CD", "decode AB1CD");
        AddrKind k;
        CHECK(addr_decode(0, &k) == "(zero)" && k == AddrKind::RESERVED_ZERO, "zero");
        CHECK(addr_decode(0xFFFFFFFFFFFFULL, &k) == "BROADCAST" && k == AddrKind::BROADCAST, "broadcast");
        CHECK(addr_decode(0xEE6B28000000ULL, &k) == "EXT:EE6B28000000" && k == AddrKind::EXTENDED, "extended first");
        CHECK(addr_decode(0xEE6B27FFFFFFULL, &k) == "........." && k == AddrKind::CALLSIGN, "standard last");
        CHECK(addr_decode(addr_encode("M17-M17 C")) == "M17-M17 C", "inner space");
        const char* al = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.";
        for (int t = 0; t < 20000; t++) {
            std::string s;
            const int n = 1 + static_cast<int>(rng() % 9);
            for (int i = 0; i < n; i++) s += al[rng() % 39];
            CHECK(addr_decode(addr_encode(s)) == s, "roundtrip %s", s.c_str());
        }
        uint8_t six[6] = {0x00, 0x00, 0x4B, 0x13, 0xD1, 0x06};
        CHECK(addr_decode(addr_from_bytes(six)) == "N0CALL", "from bytes");
    }
    // --- interleaver: the spec's table (spot checks of every column) + it is
    // a permutation and its own inverse
    {
        const int tab[][2] = {{0, 0},     {1, 137},   {2, 90},    {3, 227},   {47, 367},  {91, 139}, {92, 92},
                              {93, 229},  {137, 1},   {183, 231}, {184, 184}, {185, 321}, {230, 46}, {275, 323},
                              {276, 276}, {277, 45},  {322, 138}, {366, 278}, {367, 47},  {45, 277}, {200, 168}};
        for (auto& r : tab) CHECK(qpp(r[0]) == r[1], "qpp(%d)=%d want %d", r[0], qpp(r[0]), r[1]);
        std::vector<int> seen(368, 0);
        for (int x = 0; x < 368; x++) {
            seen[qpp(x)]++;
            CHECK(qpp(qpp(x)) == x, "qpp involution at %d", x);
        }
        for (int x = 0; x < 368; x++) CHECK(seen[x] == 1, "qpp not a permutation at %d", x);
    }
    // --- randomizer: Table "Randomizer Values" first / last bytes, bit order MSB first
    {
        const uint8_t* r = randomizer();
        auto byte = [&](int i) {
            int v = 0;
            for (int b = 0; b < 8; b++) v = (v << 1) | r[8 * i + b];
            return v;
        };
        CHECK(byte(0) == 0xD6 && byte(1) == 0xB5 && byte(22) == 0xF8 && byte(23) == 0x6E && byte(45) == 0xC3,
              "randomizer bytes %02X %02X %02X", byte(0), byte(1), byte(45));
    }
    // --- sync words / symbols: the table's symbol strings
    {
        float s[8];
        word_symbols(SYNC_WORD[LSF], s);
        const float lsf[8] = {3, 3, 3, 3, -3, -3, 3, -3};
        const float st[8] = {-3, -3, -3, -3, 3, 3, -3, 3};
        const float pk[8] = {3, -3, 3, 3, -3, -3, -3, -3};
        const float be[8] = {-3, 3, -3, -3, 3, 3, 3, 3};
        const float eot[8] = {3, 3, 3, 3, 3, 3, -3, 3};
        CHECK(memcmp(s, lsf, sizeof s) == 0, "LSF sync symbols");
        word_symbols(SYNC_WORD[STREAM], s);
        CHECK(memcmp(s, st, sizeof s) == 0, "STREAM sync symbols");
        word_symbols(SYNC_WORD[PACKET], s);
        CHECK(memcmp(s, pk, sizeof s) == 0, "PACKET sync symbols");
        word_symbols(SYNC_WORD[BERT], s);
        CHECK(memcmp(s, be, sizeof s) == 0, "BERT sync symbols");
        word_symbols(EOT_WORD, s);
        CHECK(memcmp(s, eot, sizeof s) == 0, "EOT symbols");
        // byte 0xB4 = 10 11 01 00 -> -1 -3 +3 +1 (section "Dibit, Symbol ...")
        CHECK(symbol(2) == -1 && symbol(3) == -3 && symbol(1) == 3 && symbol(0) == 1, "dibit mapping");
    }
    // --- Golay: generator matrix G of the appendix, decode up to 3 errors, reject 4
    {
        const char* P[12] = {"110001110101", "011000111011", "111101101000", "011110110100",
                             "001111011010", "110110011001", "011011001101", "001101100111",
                             "110111000110", "101010010111", "100100111110", "100011101011"};
        for (int i = 0; i < 12; i++) {
            const uint32_t cw = golay_encode(1u << (11 - i));
            const uint32_t p = static_cast<uint32_t>(std::stoul(P[i], nullptr, 2));
            CHECK(cw == ((1u << (11 - i)) << 12 | p), "golay row %d %06X", i, cw);
        }
        for (int t = 0; t < 3000; t++) {
            uint8_t lich[48], enc[96], dec[48];
            for (auto& b : lich) b = rng() & 1;
            lich_encode(lich, enc);
            const int ne = static_cast<int>(rng() % 4);   // 0..3 errors per word
            for (int w = 0; w < 4; w++)
                for (int e = 0; e < ne; e++) enc[24 * w + (e * 7 + w) % 24] ^= 1;
            const int r = lich_decode(enc, dec);
            CHECK(r == 4 * ne && memcmp(lich, dec, 48) == 0, "lich decode %d errors/word -> %d", ne, r);
            lich_encode(lich, enc);
            for (int e = 0; e < 4; e++) enc[e * 5] ^= 1;   // 4 errors in word 0
            CHECK(lich_decode(enc, dec) == -1, "4 errors not rejected");
        }
    }
    // --- convolutional code + each puncture pattern: the spec's own encoder and
    // patterns, lengths, and decoding through random errors / erasures
    {
        struct Case { Punct p; int n; const int* pat; int per; int t3; int keep; };
        const Case cases[] = {{Punct::P1, 240, P1_SPEC, 61, 368, 368},
                              {Punct::P2, 144, P2_SPEC, 12, 272, 272},
                              {Punct::P3, 206, P3_SPEC, 8, 368, 368},
                              {Punct::P2, 197, P2_SPEC, 12, 369, 368}};
        for (const Case& c : cases) {
            const uint8_t* mine = punct_pattern(c.p);
            for (int i = 0; i < c.per; i++) CHECK(mine[i] == c.pat[i], "pattern entry %d", i);
            CHECK(punct_period(c.p) == c.per, "period");
            int errsum = 0, fails_dec = 0;
            for (int t = 0; t < 300; t++) {
                std::vector<uint8_t> in(static_cast<size_t>(c.n));
                const bool single = t < 100;   // the first 100: one bit error at a random place
                for (auto& b : in) b = rng() & 1;
                const auto t2 = spec_conv(in);
                CHECK(static_cast<int>(t2.size()) == 2 * (c.n + 4), "type 2 length");
                const auto t3 = spec_punct(t2, c.pat, c.per);
                CHECK(static_cast<int>(t3.size()) == c.t3, "type 3 length %zu want %d", t3.size(), c.t3);
                std::vector<uint8_t> mine3(static_cast<size_t>(c.keep));
                conv_encode(in.data(), c.n, c.p, mine3.data(), c.keep);
                CHECK(std::equal(mine3.begin(), mine3.end(), t3.begin()), "encoder != spec encoder");
                // 1.5 % hard errors as soft +-1
                std::vector<float> soft(static_cast<size_t>(c.keep));
                int nerr = 0;
                for (int i = 0; i < c.keep; i++) {
                    uint8_t b = mine3[static_cast<size_t>(i)];
                    if (single ? false : (rng() % 1000 < 15)) { b ^= 1; nerr++; }
                    soft[static_cast<size_t>(i)] = b ? -1.0f : 1.0f;
                }
                if (single) {
                    const size_t p = rng() % static_cast<size_t>(c.keep);
                    soft[p] = -soft[p];
                    nerr = 1;
                }
                std::vector<uint8_t> out(static_cast<size_t>(c.n));
                const int e = conv_decode(soft.data(), c.keep, c.n, c.p, out.data());
                if (out != in) {
                    fails_dec++;
                    CHECK(nerr > 1, "a frame with %d bit error failed (period %d)", nerr, c.per);
                } else {
                    CHECK(e == nerr, "error estimate %d != %d", e, nerr);
                }
                errsum += nerr;
            }
            printf("  conv n=%d period=%d: %d/300 frames wrong (100 with 1 error, 200 with 1.5%% hard errors) (%.1f errors/frame)\n", c.n, c.per,
                   fails_dec, errsum / 300.0);
        }
    }
    // --- whole payload round trip (type 1 -> type 4 -> back), every kind
    {
        for (int kind = 0; kind < 4; kind++) {
            const int n = kind == LSF ? LSF_BITS : kind == STREAM ? STREAM_BITS : kind == PACKET ? PACKET_BITS : BERT_BITS;
            for (int t = 0; t < 50; t++) {
                std::vector<uint8_t> t1(static_cast<size_t>(n));
                for (auto& b : t1) b = rng() & 1;
                uint8_t lich[48], pay[368];
                for (auto& b : lich) b = rng() & 1;
                encode_payload(kind, t1.data(), lich, pay);
                float soft[368], t3[368];
                for (int i = 0; i < 368; i++) soft[i] = pay[i] ? -1.0f : 1.0f;
                payload_to_type3(soft, t3);
                std::vector<uint8_t> out(static_cast<size_t>(n));
                int e;
                if (kind == STREAM) {
                    uint8_t h[96], l2[48];
                    for (int i = 0; i < 96; i++) h[i] = t3[i] < 0;
                    CHECK(lich_decode(h, l2) == 0 && memcmp(l2, lich, 48) == 0, "lich round trip");
                    e = conv_decode(t3 + 96, 272, n, Punct::P2, out.data());
                } else {
                    e = conv_decode(t3, 368, n, kind == LSF ? Punct::P1 : kind == PACKET ? Punct::P3 : Punct::P2, out.data());
                }
                CHECK(e == 0 && out == t1, "payload round trip kind %d", kind);
            }
        }
    }
    // --- TYPE: v2 and v3-draft layouts
    {
        TypeInfo t = parse_type(0x0005);   // stream, data type 10 = voice
        CHECK(t.version == 2 && t.content == Content::VOICE_3200 && t.enc == Enc::NONE && t.meta == Meta::TEXT_V2 && t.can == 0,
              "type 0x0005");
        t = parse_type(0x0007);   // voice + data
        CHECK(t.content == Content::VOICE_1600_DATA, "type 0x0007");
        t = parse_type(0x0000);   // packet
        CHECK(t.content == Content::PACKET && !t.stream(), "type 0x0000");
        t = parse_type(static_cast<uint16_t>(0x0005 | (2 << 3) | (2 << 5) | (9 << 7)));   // AES-256, CAN 9
        CHECK(t.enc == Enc::AES && t.key_bits == 256 && t.can == 9 && t.meta == Meta::AES_IV, "AES");
        t = parse_type(static_cast<uint16_t>(0x0005 | (1 << 3) | (1 << 5)));   // scrambler 16
        CHECK(t.enc == Enc::SCRAMBLER && t.key_bits == 16, "scrambler");
        t = parse_type(static_cast<uint16_t>(0x0005 | (1 << 5)));   // GNSS META
        CHECK(t.meta == Meta::GNSS, "GNSS meta v2");
        t = parse_type(static_cast<uint16_t>(0x0005 | (1 << 11)));
        CHECK(t.is_signed, "signed v2");
        // v3: payload 2 (voice), encryption 5 (AES-192), signed, META 1 (GNSS), CAN 3
        t = parse_type(static_cast<uint16_t>((2 << 12) | (5 << 9) | (1 << 8) | (1 << 4) | 3));
        CHECK(t.version == 3 && t.content == Content::VOICE_3200 && t.enc == Enc::AES && t.key_bits == 192 && t.is_signed &&
                  t.meta == Meta::GNSS && t.can == 3,
              "v3 type");
        t = parse_type(static_cast<uint16_t>((0xF << 12) | (3 << 4)));
        CHECK(t.version == 3 && t.content == Content::PACKET && t.meta == Meta::TEXT_V3, "v3 packet");
        t = parse_type(static_cast<uint16_t>((1 << 12) | (2 << 9)));
        CHECK(t.content == Content::DATA && t.enc == Enc::SCRAMBLER && t.key_bits == 16, "v3 data scrambled");
    }
    // --- GNSS: v2 layout and v1.x layout
    {
        uint8_t m[14] = {0};
        // v2: source 1 (OpenRTX), handheld, everything valid, radius 2^3, bearing 300,
        // lat 51.5 lon -0.12, alt 35 m, speed 12.5 km/h
        m[0] = 0x12;
        const int la = static_cast<int>(std::lround(51.5 / 90.0 * 8388607)), lo = static_cast<int>(std::lround(-0.12 / 180.0 * 8388607));
        const uint32_t ula = static_cast<uint32_t>(la) & 0xFFFFFF, ulo = static_cast<uint32_t>(lo) & 0xFFFFFF;
        m[1] = static_cast<uint8_t>((0xF << 4) | (3 << 1) | (300 >> 8));
        m[2] = 300 & 0xFF;
        m[3] = ula >> 16; m[4] = (ula >> 8) & 0xFF; m[5] = ula & 0xFF;
        m[6] = ulo >> 16; m[7] = (ulo >> 8) & 0xFF; m[8] = ulo & 0xFF;
        const int alt = (35 + 500) * 2;
        m[9] = static_cast<uint8_t>(alt >> 8); m[10] = alt & 0xFF;
        const int sp = 25;   // 12.5 km/h
        m[11] = static_cast<uint8_t>(sp >> 4); m[12] = static_cast<uint8_t>((sp & 0xF) << 4);
        Gnss g = parse_gnss(m);
        CHECK(g.layout == 2 && g.pos_ok && std::fabs(g.lat - 51.5) < 1e-5 && std::fabs(g.lon + 0.12) < 1e-5 &&
                  std::fabs(g.alt_m - 35) < 1e-9 && g.bearing == 300 && std::fabs(g.speed_kmh - 12.5) < 1e-9 &&
                  g.radius_m == 8 && g.source == 1 && g.station == 2,
              "gnss v2 %d %f %f %f %f %f", g.layout, g.lat, g.lon, g.alt_m, g.bearing, g.speed_kmh);
        // the spec's extremes: altitude 0 = -500 m, 65535 = 32267.5 m; +-(2^23-1) = +-90 / +-180
        m[9] = 0xFF; m[10] = 0xFF;
        m[3] = 0x7F; m[4] = 0xFF; m[5] = 0xFF; m[6] = 0x80; m[7] = 0x00; m[8] = 0x01;
        g = parse_gnss(m);
        CHECK(std::fabs(g.alt_m - 32267.5) < 1e-9 && std::fabs(g.lat - 90) < 1e-9 && std::fabs(g.lon + 180) < 1e-9, "gnss extremes");
        // v1.x: OpenRTX, mobile, 51 deg 30' N (51 + 32768/65536), 0.12 W, altitude 100 ft (1600), bearing 90, 30 mph
        uint8_t o[14] = {0x01, 0x01, 51, 0x80, 0x00, 0, 0x1E, 0xB8, 0x0E, 0x06, 0x40, 0x00, 90, 30};
        g = parse_gnss(o);
        CHECK(g.layout == 1 && std::fabs(g.lat - 51.5) < 1e-9 && std::fabs(g.lon + 7864.0 / 65536.0) < 1e-9 &&
                  std::fabs(g.alt_m - 30.48) < 1e-6 && g.bearing == 90 && std::fabs(g.speed_kmh - 48.28032) < 1e-6,
              "gnss v1 %d %f %f %f", g.layout, g.lat, g.lon, g.alt_m);
        // v2 with nothing valid (all zero but the source): no position, v2
        uint8_t z[14] = {0x02};
        g = parse_gnss(z);
        CHECK(g.layout == 2 && !g.pos_ok, "gnss nothing valid");
    }
    // --- PRBS9: M17_PRBS(n) = PRBS9(n + 9); the period is 511, balanced
    {
        Prbs9 p;
        int ones = 0;
        std::vector<int> s;
        for (int i = 0; i < 1022; i++) s.push_back(p.next());
        for (int i = 0; i < 511; i++) { ones += s[i]; CHECK(s[i] == s[i + 511], "prbs period"); }
        CHECK(ones == 256, "prbs balance %d", ones);
        // the generator's recursion: b[n] = b[n-9] ^ b[n-5]
        for (int i = 9; i < 1022; i++) CHECK(s[i] == (s[i - 9] ^ s[i - 5]), "prbs recursion");
    }
    // --- every TYPE value: v2 valid = reserved nibble zero; v3 valid = a
    // defined payload / encryption / META code. Voice plays iff a valid
    // reading says unencrypted voice; no TYPE is valid both ways
    {
        int v2 = 0, v3 = 0, both = 0, neither = 0, plays = 0, enc_valid = 0, enc_muted = 0, v2cv = 0, v2cv_play = 0, v3cv = 0,
            v3cv_play = 0, ident_bad = 0;
        for (int t = 0; t < 65536; t++) {
            const TypeInfo ty = parse_type(static_cast<uint16_t>(t));
            const bool vv2 = (t >> 12) == 0;
            const int pl = t >> 12, e3 = (t >> 9) & 7, m3 = (t >> 4) & 15;
            const bool vv3 = (pl == 1 || pl == 2 || pl == 15) && e3 != 7 && (m3 <= 3 || m3 == 15);
            v2 += vv2;
            v3 += vv3;
            both += vv2 && vv3;
            neither += !vv2 && !vv3;
            CHECK(ty.valid == (vv2 || vv3), "TYPE %04X valid %d", t, ty.valid);
            const bool voice = ty.content == Content::VOICE_3200 || ty.content == Content::VOICE_1600_DATA;
            const bool play = ty.valid && ty.enc == Enc::NONE && voice;
            plays += play;
            // v2 clear voice: stream, data type 10 / 11, encryption 00 - any META type, CAN, signed
            if (vv2 && (t & 1) && ((t >> 1) & 3) >= 2 && ((t >> 3) & 3) == 0) {
                v2cv++;
                v2cv_play += play;
            }
            // v3 clear voice: payload 2, encryption 0, a defined META kind - any CAN, signed
            if (vv3 && pl == 2 && e3 == 0) {
                v3cv++;
                v3cv_play += play;
            }
            // encrypted under a valid reading: never played
            const bool enc = (vv2 && ((t >> 3) & 3) != 0) || (vv3 && e3 != 0);
            if (enc) {
                enc_valid++;
                enc_muted += !play;
            }
            // the identity: the META kind bits only
            const uint16_t id = type_identity(static_cast<uint16_t>(t));
            const uint16_t meta_bits = pl ? 0x00F0 : (((t >> 3) & 3) == 0 ? 0x0060 : 0);
            ident_bad += id != (t & ~meta_bits);
        }
        printf("TYPE table: v2 valid %d, v3 valid %d, both %d, neither %d; voice played for %d values\n", v2, v3, both, neither, plays);
        printf("  v2 clear voice %d (played %d), v3 clear voice %d (played %d), encrypted under a valid reading %d (muted %d)\n", v2cv,
               v2cv_play, v3cv, v3cv_play, enc_valid, enc_muted);
        CHECK(both == 0, "TYPE valid both ways: %d", both);
        CHECK(v2cv == 2 * 4 * 16 * 2 && v2cv_play == v2cv, "v2 clear voice %d played %d", v2cv, v2cv_play);
        CHECK(v3cv == 5 * 16 * 2 && v3cv_play == v3cv, "v3 clear voice %d played %d", v3cv, v3cv_play);
        CHECK(enc_muted == enc_valid, "encrypted %d muted %d", enc_valid, enc_muted);
        CHECK(plays == v2cv + v3cv, "played %d", plays);
        CHECK(ident_bad == 0, "identity mask %d", ident_bad);
        // the review's 0x2015: reserved bit 13 set - not valid v2; the v3
        // reading (voice, clear, GNSS META, CAN 5) is valid: played
        const TypeInfo r = parse_type(0x2015);
        CHECK(r.valid && r.version == 3 && r.enc == Enc::NONE && r.content == Content::VOICE_3200, "0x2015");
        // clear and encrypted never share an identity
        CHECK(type_identity(0x0005) != type_identity(0x0015) && type_identity(0x0025) == type_identity(0x0005), "identity v2");
        CHECK(type_identity(0x2000) != type_identity(0x2800) && type_identity(0x2010) == type_identity(0x2030), "identity v3");
    }
    // --- the identity chunks of a link setup: 0 = DST 0-4, 1 = DST 5 + SRC
    // 0-3, 2 = SRC 4-5 + TYPE identity (META[0] not compared), 3-5 none
    {
        uint8_t l[30];
        for (int i = 0; i < 30; i++) l[i] = static_cast<uint8_t>(i * 7 + 1);
        l[12] = 0x00;
        l[13] = 0x05;   // v2 clear voice, text META
        for (int c = 0; c < 6; c++) {
            for (int bit = 0; bit < 40; bit++) {
                uint8_t ch[5];
                std::memcpy(ch, l + 5 * c, 5);
                ch[bit / 8] ^= static_cast<uint8_t>(0x80 >> (bit % 8));
                const int byte = 5 * c + bit / 8;
                const int tbit = byte == 12 ? 15 - bit % 8 : byte == 13 ? 7 - bit % 8 : -1;
                const bool meta_kind = tbit == 5 || tbit == 6;
                const bool want_equal = c >= 3 || byte == 14 || meta_kind;
                CHECK(chunk_identity_equal(c, ch, l) == want_equal, "chunk %d bit %d", c, bit);
            }
        }
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
