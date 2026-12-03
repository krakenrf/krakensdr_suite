// M17 channel coding and link-setup fields - see m17_coding.hpp. Written
// from the M17 Protocol Specification (facts: constants, polynomials, bit
// layouts); no code of an M17 implementation was consulted.

#include "m17_coding.hpp"

#include "dig_fec.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace m17 {

namespace {

// G1 = 1 + D^3 + D^4, G2 = 1 + D + D^2 + D^4 as dig_fec tap masks (bit 0 =
// the input bit, bit k = D^k), G1's output first
const std::vector<uint32_t>& polys() {
    static const std::vector<uint32_t> p = {0x19, 0x17};
    return p;
}

int sext24(uint32_t v) { return (v & 0x800000) ? static_cast<int>(v) - 0x1000000 : static_cast<int>(v); }

}  // namespace

const char* kind_name(int k) {
    static const char* n[4] = {"LSF", "STREAM", "PACKET", "BERT"};
    return k >= 0 && k < 4 ? n[k] : "?";
}

void word_symbols(uint16_t w, float out[8]) {
    for (int i = 0; i < 8; i++) out[i] = static_cast<float>(symbol((w >> (14 - 2 * i)) & 3));
}

const uint8_t* randomizer() {
    static const struct Seq {
        uint8_t b[PAYLOAD_BITS];
        Seq() {
            static const uint8_t bytes[46] = {0xD6, 0xB5, 0xE2, 0x30, 0x82, 0xFF, 0x84, 0x62, 0xBA, 0x4E, 0x96, 0x90,
                                              0xD8, 0x98, 0xDD, 0x5D, 0x0C, 0xC8, 0x52, 0x43, 0x91, 0x1D, 0xF8, 0x6E,
                                              0x68, 0x2F, 0x35, 0xDA, 0x14, 0xEA, 0xCD, 0x76, 0x19, 0x8D, 0xD5, 0x80,
                                              0xD1, 0x33, 0x87, 0x13, 0x57, 0x18, 0x2D, 0x29, 0x78, 0xC3};
            for (int i = 0; i < PAYLOAD_BITS; i++) b[i] = (bytes[i / 8] >> (7 - i % 8)) & 1;
        }
    } seq;
    return seq.b;
}

int qpp(int x) {
    const int64_t v = 45 * static_cast<int64_t>(x) + 92 * static_cast<int64_t>(x) * x;
    return static_cast<int>(v % PAYLOAD_BITS);
}

// --- puncturing -----------------------------------------------------------------
int punct_period(Punct p) { return p == Punct::P1 ? 61 : p == Punct::P2 ? 12 : 8; }

const uint8_t* punct_pattern(Punct p) {
    static const struct Pats {
        uint8_t p1[61], p2[12], p3[8];
        Pats() {
            p1[0] = 1;
            for (int m = 0; m < 15; m++) {
                p1[1 + 4 * m] = 1;
                p1[2 + 4 * m] = 0;
                p1[3 + 4 * m] = 1;
                p1[4 + 4 * m] = 1;
            }
            for (int i = 0; i < 12; i++) p2[i] = i != 11;
            for (int i = 0; i < 8; i++) p3[i] = i != 7;
        }
    } pats;
    return p == Punct::P1 ? pats.p1 : p == Punct::P2 ? pats.p2 : pats.p3;
}

void conv_encode(const uint8_t* bits, int n, Punct p, uint8_t* out, int nout) {
    std::vector<uint8_t> in(static_cast<size_t>(n) + 4, 0);
    std::copy(bits, bits + n, in.begin());
    const dig::Bits t2 = dig::conv_encode(in.data(), n + 4, 5, polys());
    const uint8_t* pat = punct_pattern(p);
    const int per = punct_period(p);
    int k = 0;
    for (size_t j = 0; j < t2.size() && k < nout; j++)
        if (pat[j % static_cast<size_t>(per)]) out[k++] = t2[j];
    while (k < nout) out[k++] = 0;   // (never: every caller asks for at most what the pattern keeps)
}

int conv_decode(const float* soft, int nin, int n, Punct p, uint8_t* out) {
    const int n2 = 2 * (n + 4);
    std::vector<float> s2(static_cast<size_t>(n2), 0.0f);
    const uint8_t* pat = punct_pattern(p);
    const int per = punct_period(p);
    int k = 0;
    for (int j = 0; j < n2; j++)
        if (pat[j % per]) {
            if (k < nin) s2[static_cast<size_t>(j)] = soft[k];
            k++;
        }
    const dig::Bits d = dig::viterbi_decode(s2.data(), n + 4, 5, polys(), true);
    std::copy(d.begin(), d.begin() + n, out);
    // the decoded bits encoded again, against the hard decisions received
    std::vector<uint8_t> re(static_cast<size_t>(nin));
    conv_encode(out, n, p, re.data(), nin);
    int err = 0;
    for (int i = 0; i < nin; i++)
        if (soft[i] != 0.0f && static_cast<uint8_t>(soft[i] < 0.0f) != re[static_cast<size_t>(i)]) err++;
    return err;
}

// --- Golay ------------------------------------------------------------------------
uint32_t golay_encode(uint32_t data12) { return dig::golay24().encode(data12 & 0xFFF); }

void lich_encode(const uint8_t* lich48, uint8_t* out96) {
    for (int w = 0; w < 4; w++) dig::u64_to_bits(golay_encode(dig::bits_to_u32(lich48 + 12 * w, 12)), 24, out96 + 24 * w);
}

int lich_decode(const uint8_t* hard96, uint8_t* lich48) {
    int total = 0;
    for (int w = 0; w < 4; w++) {
        uint32_t msg = 0;
        const int e = dig::golay24().decode(dig::bits_to_u32(hard96 + 24 * w, 24), &msg, 3);
        if (e < 0) return -1;
        total += e;
        dig::u64_to_bits(msg, 12, lich48 + 12 * w);
    }
    return total;
}

// --- CRC -------------------------------------------------------------------------------
uint16_t crc16(const uint8_t* bytes, size_t n) {
    uint16_t r = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        r ^= static_cast<uint16_t>(bytes[i] << 8);
        for (int b = 0; b < 8; b++) r = (r & 0x8000) ? static_cast<uint16_t>((r << 1) ^ 0x5935) : static_cast<uint16_t>(r << 1);
    }
    return r;
}

// --- addresses ---------------------------------------------------------------------------
static const char* ALPHABET = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.";

uint64_t addr_encode(const std::string& cs) {
    // the first 9 characters; lower case as upper; others = 0 (space)
    const size_t n = std::min<size_t>(cs.size(), 9);
    uint64_t a = 0;
    for (size_t i = n; i-- > 0;) {
        const char c = cs[i];
        unsigned v = 0;
        if (c >= 'A' && c <= 'Z') v = static_cast<unsigned>(c - 'A' + 1);
        else if (c >= 'a' && c <= 'z') v = static_cast<unsigned>(c - 'a' + 1);
        else if (c >= '0' && c <= '9') v = static_cast<unsigned>(c - '0' + 27);
        else if (c == '-') v = 37;
        else if (c == '/') v = 38;
        else if (c == '.') v = 39;
        a = a * 40 + v;
    }
    return a;
}

uint64_t addr_from_bytes(const uint8_t* b) {
    uint64_t a = 0;
    for (int i = 0; i < 6; i++) a = (a << 8) | b[i];
    return a;
}

std::string addr_decode(uint64_t a, AddrKind* kind) {
    a &= 0xFFFFFFFFFFFFULL;
    AddrKind k = AddrKind::CALLSIGN;
    std::string s;
    if (a == 0) {
        k = AddrKind::RESERVED_ZERO;
        s = "(zero)";
    } else if (a == 0xFFFFFFFFFFFFULL) {
        k = AddrKind::BROADCAST;
        s = "BROADCAST";
    } else if (a >= 0xEE6B28000000ULL) {
        k = AddrKind::EXTENDED;
        char b[24];
        snprintf(b, sizeof b, "EXT:%012llX", static_cast<unsigned long long>(a));
        s = b;
    } else {
        while (a) {
            s += ALPHABET[a % 40];
            a /= 40;
        }
    }
    if (kind) *kind = k;
    return s;
}

// --- TYPE -------------------------------------------------------------------------------
TypeInfo parse_type(uint16_t t) {
    TypeInfo r;
    r.raw = t;
    if (t >> 12) {
        // v3.0 draft
        r.version = 3;
        const int pl = t >> 12, e = (t >> 9) & 7, m = (t >> 4) & 0xF;
        r.content = pl == 1 ? Content::DATA : pl == 2 ? Content::VOICE_3200 : pl == 0xF ? Content::PACKET : Content::RESERVED;
        if (e == 0) r.enc = Enc::NONE;
        else if (e <= 3) { r.enc = Enc::SCRAMBLER; r.key_bits = 8 * e; }
        else if (e <= 6) { r.enc = Enc::AES; r.key_bits = 128 + 64 * (e - 4); }
        else r.enc = Enc::OTHER;
        r.is_signed = (t >> 8) & 1;
        r.meta = m == 0 ? Meta::NONE : m == 1 ? Meta::GNSS : m == 2 ? Meta::EXT_CALLSIGN : m == 3 ? Meta::TEXT_V3
               : m == 0xF ? Meta::AES_IV : Meta::RESERVED;
        r.can = t & 0xF;
        r.valid = r.content != Content::RESERVED && e != 7 && r.meta != Meta::RESERVED;
        return r;
    }
    r.version = 2;
    r.valid = true;   // the reserved nibble is zero (else the v3 reading above)
    const int ps = t & 1, dt = (t >> 1) & 3, et = (t >> 3) & 3, es = (t >> 5) & 3;
    r.content = !ps ? Content::PACKET : dt == 1 ? Content::DATA : dt == 2 ? Content::VOICE_3200
              : dt == 3 ? Content::VOICE_1600_DATA : Content::RESERVED;
    r.enc = et == 0 ? Enc::NONE : et == 1 ? Enc::SCRAMBLER : et == 2 ? Enc::AES : Enc::OTHER;
    if (r.enc == Enc::NONE) {
        r.meta = es == 0 ? Meta::TEXT_V2 : es == 1 ? Meta::GNSS : es == 2 ? Meta::EXT_CALLSIGN : Meta::RESERVED;
    } else if (r.enc == Enc::SCRAMBLER) {
        r.key_bits = es < 3 ? 8 * (es + 1) : 0;
        r.meta = Meta::RESERVED;
    } else if (r.enc == Enc::AES) {
        r.key_bits = es < 3 ? 128 + 64 * es : 0;
        r.meta = Meta::AES_IV;
    } else {
        r.meta = Meta::RESERVED;
    }
    r.can = (t >> 7) & 0xF;
    r.is_signed = (t >> 11) & 1;
    return r;
}

uint16_t type_identity(uint16_t t) {
    if (t >> 12) return static_cast<uint16_t>(t & ~0x00F0u);   // v3: the META kind
    if (((t >> 3) & 3) == 0) return static_cast<uint16_t>(t & ~0x0060u);   // v2 null encryption: the META type
    return t;
}

bool chunk_identity_equal(int cnt, const uint8_t* c, const uint8_t* l) {
    switch (cnt) {
        case 0: return std::memcmp(c, l, 5) == 0;
        case 1: return std::memcmp(c, l + 5, 5) == 0;
        case 2:
            return c[0] == l[10] && c[1] == l[11] &&
                   type_identity(static_cast<uint16_t>((c[2] << 8) | c[3])) == type_identity(static_cast<uint16_t>((l[12] << 8) | l[13]));
        default: return true;
    }
}

bool lsd_identity_equal(const uint8_t* a, const uint8_t* b) {
    for (int c = 0; c < 3; c++)
        if (!chunk_identity_equal(c, a + 5 * c, b)) return false;
    return true;
}

std::string type_name(const TypeInfo& t) {
    if (!t.valid) {
        char b[32];
        snprintf(b, sizeof b, "unknown TYPE 0x%04X", t.raw);
        return b;
    }
    return content_name(t.content);
}

std::string content_name(Content c) {
    switch (c) {
        case Content::DATA: return "data stream";
        case Content::VOICE_3200: return "voice (Codec 2 3200)";
        case Content::VOICE_1600_DATA: return "voice + data (Codec 2 1600)";
        case Content::PACKET: return "packet";
        default: return "reserved";
    }
}

std::string enc_name(const TypeInfo& t) {
    switch (t.enc) {
        case Enc::NONE: return "none";
        case Enc::SCRAMBLER: return t.key_bits ? "scrambler (" + std::to_string(t.key_bits) + "-bit)" : "scrambler (reserved length)";
        case Enc::AES: return t.key_bits ? "AES-" + std::to_string(t.key_bits) : "AES (reserved key length)";
        default: return "other / reserved";
    }
}

// --- GNSS ---------------------------------------------------------------------------------
std::string gnss_station_name(int s) {
    switch (s) {
        case 0: return "fixed station";
        case 1: return "mobile station";
        case 2: return "handheld";
        case 15: case 255: return "other";
        default: return "reserved (" + std::to_string(s) + ")";
    }
}

Gnss parse_gnss(const uint8_t* m) {
    Gnss g;
    bool any = false;
    for (int i = 2; i < 14; i++) any |= m[i] != 0;
    const auto u16 = [&](int i) { return static_cast<unsigned>((m[i] << 8) | m[i + 1]); };
    if ((m[1] >> 4) == 0 && any && (m[1] <= 2 || m[1] == 0xFF) && (m[0] <= 1 || m[0] == 0xFF) && m[2] <= 90 &&
        m[5] <= 180 && (m[8] & 0xF0) == 0) {
        // v1.x: source, station type, lat deg + 1/65536, lon deg + 1/65536,
        // flags (bit 0 south, 1 west, 2 altitude valid, 3 speed + bearing
        // valid), altitude ft + 1500, bearing deg, speed mph
        g.layout = 1;
        g.source = m[0];
        g.station = m[1];
        g.pos_ok = true;
        g.lat = (m[2] + u16(3) / 65536.0) * ((m[8] & 1) ? -1 : 1);
        g.lon = (m[5] + u16(6) / 65536.0) * ((m[8] & 2) ? -1 : 1);
        g.alt_ok = (m[8] & 4) != 0;
        if (g.alt_ok) g.alt_m = (static_cast<double>(u16(9)) - 1500.0) * 0.3048;
        g.vel_ok = (m[8] & 8) != 0;
        if (g.vel_ok) {
            g.bearing = u16(11);
            g.speed_kmh = m[13] * 1.609344;
        }
        if (g.lat > 90 || g.lon > 180 || g.bearing > 360) g.layout = 0;
        return g;
    }
    g.layout = 2;
    g.source = m[0] >> 4;
    g.station = m[0] & 0xF;
    const int v = m[1] >> 4;
    g.pos_ok = (v & 8) != 0;
    g.alt_ok = (v & 4) != 0;
    g.vel_ok = (v & 2) != 0;
    g.radius_ok = (v & 1) != 0;
    if (g.radius_ok) g.radius_m = static_cast<double>(1 << ((m[1] >> 1) & 7));
    if (g.vel_ok) {
        g.bearing = static_cast<double>(((m[1] & 1) << 8) | m[2]);
        g.speed_kmh = static_cast<double>((m[11] << 4) | (m[12] >> 4)) * 0.5;
        if (g.bearing > 359) g.vel_ok = false, g.bearing = NAN, g.speed_kmh = NAN;
    }
    if (g.pos_ok) {
        const int la = sext24((static_cast<uint32_t>(m[3]) << 16) | (m[4] << 8) | m[5]);
        const int lo = sext24((static_cast<uint32_t>(m[6]) << 16) | (m[7] << 8) | m[8]);
        // -2^23 is never sent; taken as the pole / antimeridian it reads as
        if (la == -0x800000 || lo == -0x800000) {
            g.pos_ok = false;
        } else {
            g.lat = la * 90.0 / 8388607.0;
            g.lon = lo * 180.0 / 8388607.0;
        }
    }
    if (g.alt_ok) g.alt_m = static_cast<double>(u16(9)) * 0.5 - 500.0;
    return g;
}

// --- frames ---------------------------------------------------------------------------------
void encode_payload(int kind, const uint8_t* t1, const uint8_t* lich48, uint8_t* out) {
    uint8_t t3[PAYLOAD_BITS];
    switch (kind) {
        case LSF: conv_encode(t1, LSF_BITS, Punct::P1, t3, PAYLOAD_BITS); break;
        case STREAM:
            lich_encode(lich48, t3);
            conv_encode(t1, STREAM_BITS, Punct::P2, t3 + 96, PAYLOAD_BITS - 96);
            break;
        case PACKET: conv_encode(t1, PACKET_BITS, Punct::P3, t3, PAYLOAD_BITS); break;
        default: conv_encode(t1, BERT_BITS, Punct::P2, t3, PAYLOAD_BITS); break;
    }
    const uint8_t* r = randomizer();
    for (int x = 0; x < PAYLOAD_BITS; x++) out[qpp(x)] = t3[x];
    for (int i = 0; i < PAYLOAD_BITS; i++) out[i] ^= r[i];
}

void payload_to_type3(const float* soft, float* t3) {
    const uint8_t* r = randomizer();
    for (int x = 0; x < PAYLOAD_BITS; x++) {
        const int i = qpp(x);
        t3[x] = r[i] ? -soft[i] : soft[i];
    }
}

}  // namespace m17
