// Forward error correction and framing of the GNSS navigation messages
// (fec.hpp): CRCs, the K = 7 convolutional code + Viterbi, interleavers,
// BeiDou BCH(15,11), GLONASS Hamming, the subframe-1 LFSR codes, Galileo FEC2
// Reed-Solomon (check), SBAS / I/NAV / NavIC L5 framing.
//
// The I/NAV sync pattern, the SSP code words (Table 83), the ISM CRC and the FEC2
// Reed-Solomon code are from the European GNSS (Galileo) Open Service Signal-In-Space
// ICD (Issue 2.1 / 2.2), (c) European Union - used under its Annex H authorisation.

#include "fec.hpp"
#include "signals.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace gnss {

namespace {
namespace fec_impl {

inline int par(uint32_t v) { return std::popcount(v) & 1; }

constexpr uint32_t CRC24_POLY = 0x864CFBu;   // g(X) without X^24

constexpr std::array<uint32_t, 256> crc24_table() {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i << 16;
        for (int k = 0; k < 8; ++k) c = (c & 0x800000u) ? ((c << 1) ^ CRC24_POLY) : (c << 1);
        t[i] = c & 0xFFFFFFu;
    }
    return t;
}
constexpr auto CRC24_TAB = crc24_table();

// one bit into the CRC-24Q register (m1 = the first bit = the highest power)
inline uint32_t crc24_bit(uint32_t reg, unsigned b) {
    const uint32_t fb = ((reg >> 23) ^ b) & 1u;
    reg = (reg << 1) & 0xFFFFFFu;
    return fb ? reg ^ CRC24_POLY : reg;
}
inline uint32_t crc24_byte(uint32_t reg, unsigned byte) {
    return ((reg << 8) & 0xFFFFFFu) ^ CRC24_TAB[((reg >> 16) ^ byte) & 0xFFu];
}

// trellis of the K = 7 code: next state ns (bit 5 = the newest input bit) is reached
// from the states (ns & 31) << 1 | x, x = 0 / 1, with input bit ns >> 5; code[ns][x] =
// the branch's symbols c1 * 2 + c2 (c1 = G1, c2 = G2, inverted for Galileo)
struct Trellis {
    uint8_t code[64][2];
};
constexpr Trellis make_trellis(bool inv) {
    Trellis t{};
    for (int ns = 0; ns < 64; ++ns)
        for (int x = 0; x < 2; ++x) {
            const int s = ((ns & 31) << 1) | x, b = ns >> 5;
            const unsigned r7 = static_cast<unsigned>((b << 6) | s);
            const int c1 = std::popcount(r7 & 0171u) & 1;
            const int c2 = (std::popcount(r7 & 0133u) & 1) ^ (inv ? 1 : 0);
            t.code[ns][x] = static_cast<uint8_t>(c1 * 2 + c2);
        }
    return t;
}
constexpr Trellis TRELLIS[2] = {make_trellis(false), make_trellis(true)};

constexpr float NEG = -1e30f;

// one add-compare-select step: pm -> npm, decisions + differences
inline uint64_t acs(const Trellis& T, const float* pm, float a, float b, float* npm, float* dl) {
    const float bm[4] = {a + b, a - b, b - a, -a - b};
    uint64_t d = 0;
    for (int ns = 0; ns < 64; ++ns) {
        const int p0 = (ns & 31) << 1;
        const float m0 = pm[p0] + bm[T.code[ns][0]];
        const float m1 = pm[p0 | 1] + bm[T.code[ns][1]];
        if (m1 > m0) {
            npm[ns] = m1;
            dl[ns] = m1 - m0;
            d |= 1ull << ns;
        } else {
            npm[ns] = m0;
            dl[ns] = m0 - m1;
        }
    }
    return d;
}

// GLONASS: the Hamming checksums a string bit enters (bit k-1 = C_k) - L1OF ICD Table
// 4.13: beta_k (k = 1..7) only C_k; data bit b_i (i = 9..85) sits at the i-8-th position
// of the shortened Hamming code that is not a power of two (3, 5, 6, 7, 9, ...), and
// enters the C_k of that position's binary digits (i_cor = position + 8 - K, 4.7)
struct GloMasks {
    uint8_t m[86];
};
constexpr GloMasks glo_masks() {
    GloMasks g{};
    for (int k = 1; k <= 7; ++k) g.m[k] = static_cast<uint8_t>(1 << (k - 1));
    g.m[8] = 0;
    int p = 2;
    for (int i = 9; i <= 85; ++i) {
        do ++p;
        while ((p & (p - 1)) == 0);
        g.m[i] = static_cast<uint8_t>(p);
    }
    return g;
}
constexpr GloMasks GLO = glo_masks();

// syndrome (C7..C1) and C_sum of a string in transmission order
inline void glo_syndrome(const uint8_t* s, int* S, int* cs) {
    int syn = 0, all = 0;
    for (int j = 0; j < 85; ++j)
        if (s[j] & 1) {
            syn ^= GLO.m[85 - j];
            all ^= 1;
        }
    *S = syn;
    *cs = all;
}

// GF(256), x^8 + x^4 + x^3 + x^2 + 1, alpha = x (OS SIS ICD Annex F.2)
struct Gf256 {
    uint8_t exp[512];
    uint8_t log[256];
    uint8_t g[61];   // RS generator, g[j] = coefficient of x^j (Table 108)
};
constexpr Gf256 make_gf256() {
    Gf256 f{};
    unsigned x = 1;
    for (int i = 0; i < 255; ++i) {
        f.exp[i] = static_cast<uint8_t>(x);
        f.log[x] = static_cast<uint8_t>(i);
        x <<= 1;
        if (x & 0x100u) x ^= 0x11Du;
    }
    for (int i = 255; i < 512; ++i) f.exp[i] = f.exp[i - 255];
    // g(x) = prod_{i=1..60} (x - alpha^i)
    uint8_t g[61] = {1};
    int deg = 0;
    for (int i = 1; i <= 60; ++i) {
        const uint8_t root = f.exp[i];
        uint8_t ng[61] = {};
        for (int j = 0; j <= deg; ++j) {
            ng[j + 1] ^= g[j];
            if (g[j]) ng[j] ^= f.exp[f.log[g[j]] + f.log[root]];
        }
        ++deg;
        for (int j = 0; j <= deg; ++j) g[j] = ng[j];
    }
    for (int j = 0; j < 61; ++j) f.g[j] = g[j];
    return f;
}
constexpr Gf256 GF256 = make_gf256();

inline uint8_t gf256_mul(uint8_t a, uint8_t b) {
    return (a && b) ? GF256.exp[GF256.log[a] + GF256.log[b]] : 0;
}

// BPSK moments: y = +-A + N(0, s^2) -> A^4 = (3 M2^2 - M4) / 2
inline double bpsk_a4(double m2, double m4) { return 0.5 * (3.0 * m2 * m2 - m4); }

}  // namespace fec_impl
}  // namespace


// ---------------------------------------------------------------- bit fields

uint64_t bits_u(const uint8_t* b, int pos, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = (v << 1) | (b[pos + i] & 1u);
    return v;
}

int64_t bits_s(const uint8_t* b, int pos, int n) {
    const uint64_t v = bits_u(b, pos, n);
    if (n <= 0 || n >= 64) return static_cast<int64_t>(v);
    return (v >> (n - 1)) & 1u ? static_cast<int64_t>(v) - (int64_t{1} << n) : static_cast<int64_t>(v);
}

void bits_put(uint8_t* b, int pos, int n, uint64_t v) {
    for (int i = 0; i < n; ++i) b[pos + i] = static_cast<uint8_t>((v >> (n - 1 - i)) & 1u);
}

void bits_pack(const uint8_t* b, int n, uint8_t* bytes) {
    std::memset(bytes, 0, static_cast<size_t>((n + 7) / 8));
    for (int i = 0; i < n; ++i)
        if (b[i] & 1) bytes[i >> 3] |= static_cast<uint8_t>(0x80u >> (i & 7));
}

void bits_unpack(const uint8_t* bytes, int n, uint8_t* b) {
    for (int i = 0; i < n; ++i) b[i] = static_cast<uint8_t>((bytes[i >> 3] >> (7 - (i & 7))) & 1u);
}

// ---------------------------------------------------------------- CRCs

uint32_t crc24q(const uint8_t* bits, int n) {
    uint32_t reg = 0;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        unsigned byte = 0;
        for (int k = 0; k < 8; ++k) byte = (byte << 1) | (bits[i + k] & 1u);
        reg = fec_impl::crc24_byte(reg, byte);
    }
    for (; i < n; ++i) reg = fec_impl::crc24_bit(reg, bits[i] & 1u);
    return reg;
}

uint32_t crc24q_packed(const uint8_t* bytes, int64_t start_bit, int64_t nbits) {
    uint32_t reg = 0;
    int64_t i = start_bit;
    const int64_t end = start_bit + nbits;
    for (; i < end && (i & 7); ++i) reg = fec_impl::crc24_bit(reg, (bytes[i >> 3] >> (7 - (i & 7))) & 1u);
    for (; i + 8 <= end; i += 8) reg = fec_impl::crc24_byte(reg, bytes[i >> 3]);
    for (; i < end; ++i) reg = fec_impl::crc24_bit(reg, (bytes[i >> 3] >> (7 - (i & 7))) & 1u);
    return reg;
}

bool crc24q_ok(const uint8_t* bits, int n) {
    return crc24q(bits, n) == static_cast<uint32_t>(bits_u(bits, n, 24));
}

void crc24q_put(uint8_t* bits, int n) { bits_put(bits, n, 24, crc24q(bits, n)); }

bool bits_any(const uint8_t* bits, int n) {
    for (int i = 0; i < n; ++i)
        if (bits[i] & 1) return true;
    return false;
}

uint32_t crc32_ism(const uint8_t* bits, int n) {
    constexpr uint32_t POLY = 0x814141ABu;   // 0x1814141AB without X^32
    uint32_t reg = 0;
    for (int i = 0; i < n; ++i) {
        const uint32_t fb = (reg >> 31) ^ (bits[i] & 1u);
        reg <<= 1;
        if (fb) reg ^= POLY;
    }
    return reg;
}

// ---------------------------------------------------------------- convolutional code

void conv_encode(const uint8_t* bits, int n, uint8_t* sym, ConvCode cc, unsigned* state) {
    unsigned reg = state ? (*state & 0x3Fu) : 0u;
    for (int i = 0; i < n; ++i) {
        const unsigned r7 = ((bits[i] & 1u) << 6) | reg;
        const uint8_t g1 = static_cast<uint8_t>(fec_impl::par(r7 & 0171u));
        const uint8_t g2 = static_cast<uint8_t>(fec_impl::par(r7 & 0133u) ^ (cc.invert_g2 ? 1 : 0));
        sym[2 * i] = cc.g2_first ? g2 : g1;
        sym[2 * i + 1] = cc.g2_first ? g1 : g2;
        reg = r7 >> 1;
    }
    if (state) *state = reg;
}

ViterbiResult viterbi_decode(const float* soft, int n, uint8_t* bits, ConvCode cc, int start_state,
                             int end_state) {
    ViterbiResult res;
    if (n <= 0) return res;
    const fec_impl::Trellis& T = fec_impl::TRELLIS[cc.invert_g2 ? 1 : 0];
    std::vector<uint64_t> dec(static_cast<size_t>(n));
    std::vector<float> dlt(static_cast<size_t>(n) * 64);
    float pm[64], npm[64];
    for (int s = 0; s < 64; ++s) pm[s] = (start_state < 0 || s == start_state) ? 0.0f : fec_impl::NEG;
    double sabs = 0;
    for (int t = 0; t < n; ++t) {
        float a = soft[2 * t], b = soft[2 * t + 1];
        if (cc.g2_first) std::swap(a, b);
        sabs += std::fabs(a) + std::fabs(b);
        dec[static_cast<size_t>(t)] = fec_impl::acs(T, pm, a, b, npm, &dlt[static_cast<size_t>(t) * 64]);
        std::memcpy(pm, npm, sizeof pm);
    }
    int s = end_state;
    float gap = 1e30f;
    if (s < 0 || s > 63) {
        s = static_cast<int>(std::max_element(pm, pm + 64) - pm);
        for (int k = 0; k < 64; ++k)
            if (k != s) gap = std::min(gap, pm[s] - pm[k]);
    }
    res.end_state = s;
    const float best = pm[s];
    for (int t = n - 1; t >= 0; --t) {
        bits[t] = static_cast<uint8_t>(s >> 5);
        gap = std::min(gap, dlt[static_cast<size_t>(t) * 64 + s]);
        s = ((s & 31) << 1) | static_cast<int>((dec[static_cast<size_t>(t)] >> s) & 1u);
    }
    const double mabs = sabs / (2.0 * n);
    res.corr = sabs > 0 ? static_cast<float>(best / sabs) : 0.0f;
    res.margin = mabs > 0 ? static_cast<float>(std::min(1e6, gap / mabs)) : 0.0f;
    return res;
}

ViterbiResult viterbi_decode(const int16_t* soft, int n, uint8_t* bits, ConvCode cc, int start_state,
                             int end_state) {
    std::vector<float> f(static_cast<size_t>(2 * std::max(n, 0)));
    for (size_t i = 0; i < f.size(); ++i) f[i] = soft[i];
    return viterbi_decode(f.data(), n, bits, cc, start_state, end_state);
}

ViterbiStream::ViterbiStream(ConvCode cc, int depth)
    : cc_(cc), depth_(std::max(depth, 8)), len_(std::max(depth, 8) + 1) {
    dec_.assign(static_cast<size_t>(len_), 0);
    dlt_.assign(static_cast<size_t>(len_) * 64, 0.0f);
    reset();
}

void ViterbiStream::reset() {
    for (float& m : pm_) m = 0.0f;   // the stream may start anywhere: every state possible
    nin_ = nout_ = 0;
    mabs_ = 0;
    q_ = 0;
}

int ViterbiStream::pred(int64_t t, int s) const {
    return ((s & 31) << 1) | static_cast<int>((dec_[static_cast<size_t>(t % len_)] >> s) & 1u);
}

float ViterbiStream::dlt(int64_t t, int s) const { return dlt_[static_cast<size_t>(t % len_) * 64 + s]; }

// The ACS at step t into state s_t chooses between two paths that differ in bit t - 6
// (the predecessor's oldest bit) and maybe earlier ones: a competitor of bit b merged
// at some t >= b + 6, and its gap is at least the ACS difference there.
int ViterbiStream::push(float a, float b, uint8_t* bit, float* rel) {
    if (cc_.g2_first) std::swap(a, b);
    const float ab = std::fabs(a) + std::fabs(b);
    mabs_ = nin_ == 0 ? 0.5f * ab : mabs_ + (0.5f * ab - mabs_) * (1.0f / 256.0f);
    float npm[64];
    const int slot = static_cast<int>(nin_ % len_);
    dec_[static_cast<size_t>(slot)] =
        fec_impl::acs(fec_impl::TRELLIS[cc_.invert_g2 ? 1 : 0], pm_, a, b, npm, &dlt_[static_cast<size_t>(slot) * 64]);
    const float mx = *std::max_element(npm, npm + 64);
    for (int s = 0; s < 64; ++s) pm_[s] = npm[s] - mx;   // the best path's metric gain = mx
    if (ab > 0) q_ += (mx / ab - q_) * (nin_ < 100 ? 1.0f / static_cast<float>(nin_ + 1) : 0.01f);
    ++nin_;
    if (nin_ - nout_ <= depth_) return 0;
    int s = static_cast<int>(std::max_element(pm_, pm_ + 64) - pm_);
    float gap = 1e30f;
    for (int64_t t = nin_ - 1; t > nout_; --t) {
        if (t >= nout_ + 6) gap = std::min(gap, dlt(t, s));
        s = pred(t, s);
    }
    *bit = static_cast<uint8_t>(s >> 5);
    if (rel) rel[0] = mabs_ > 0 ? std::min(gap / mabs_, 1e6f) : 0.0f;
    ++nout_;
    return 1;
}

int ViterbiStream::push(int16_t a, int16_t b, uint8_t* bit, float* rel) {
    return push(static_cast<float>(a), static_cast<float>(b), bit, rel);
}

int ViterbiStream::flush(uint8_t* bits, float* rel) {
    const int cnt = static_cast<int>(nin_ - nout_);
    if (cnt <= 0) return 0;
    const int best = static_cast<int>(std::max_element(pm_, pm_ + 64) - pm_);
    path_.assign(static_cast<size_t>(cnt), 0.0f);
    st_.assign(static_cast<size_t>(cnt), 0);
    int s = best;
    for (int64_t t = nin_ - 1; t >= nout_; --t) {
        const size_t i = static_cast<size_t>(t - nout_);
        bits[i] = static_cast<uint8_t>(s >> 5);
        path_[i] = dlt(t, s);
        st_[i] = static_cast<uint8_t>(s);
        s = pred(t, s);
    }
    if (rel) {
        float gap = 1e30f;   // merged competitors: min over the steps >= i + 6
        for (int i = cnt - 1; i >= 0; --i) {
            if (i + 6 < cnt) gap = std::min(gap, path_[static_cast<size_t>(i + 6)]);
            rel[i] = gap;
        }
        // the end is free: the best path into every other end state is a competitor of
        // the bits it differs in, back to where it merges
        for (int k = 0; k < 64; ++k) {
            if (k == best) continue;
            const float g = pm_[best] - pm_[k];
            int sk = k;
            for (int64_t t = nin_ - 1; t >= nout_; --t) {
                const size_t i = static_cast<size_t>(t - nout_);
                if (sk == st_[i]) break;
                if ((sk >> 5) != (st_[i] >> 5)) rel[i] = std::min(rel[i], g);
                sk = pred(t, sk);
            }
        }
        for (int i = 0; i < cnt; ++i) rel[i] = mabs_ > 0 ? std::min(rel[i] / mabs_, 1e6f) : 0.0f;
    }
    nout_ = nin_;
    return cnt;
}

// ---------------------------------------------------------------- BeiDou BCH(15,11,1)

uint16_t bds_bch_encode(uint16_t info11) {
    // Fig. 5-2: fb = in ^ D3; D3 = D2; D2 = D1; D1 = D0 ^ fb; D0 = fb
    unsigned d0 = 0, d1 = 0, d2 = 0, d3 = 0;
    for (int i = 10; i >= 0; --i) {
        const unsigned fb = ((info11 >> i) & 1u) ^ d3;
        d3 = d2;
        d2 = d1;
        d1 = d0 ^ fb;
        d0 = fb;
    }
    return static_cast<uint16_t>(((info11 & 0x7FFu) << 4) | (d3 << 3) | (d2 << 2) | (d1 << 1) | d0);
}

uint16_t bds_bch_decode(uint16_t cw15, bool* corrected) {
    // B1I ICD Table 5-2: syndrome D3D2D1D0 -> error pattern (bit 14 = the first sent bit)
    static constexpr uint16_t TAB_5_2[16] = {0x0000, 0x0001, 0x0002, 0x0010, 0x0004, 0x0100, 0x0020, 0x0400,
                                             0x0008, 0x4000, 0x0200, 0x0080, 0x0040, 0x2000, 0x0800, 0x1000};
    // Fig. 5-4: fb = D3; D3 = D2; D2 = D1; D1 = D0 ^ fb; D0 = in ^ fb
    unsigned d0 = 0, d1 = 0, d2 = 0, d3 = 0;
    for (int i = 14; i >= 0; --i) {
        const unsigned fb = d3;
        d3 = d2;
        d2 = d1;
        d1 = d0 ^ fb;
        d0 = ((cw15 >> i) & 1u) ^ fb;
    }
    const uint16_t e = TAB_5_2[(d3 << 3) | (d2 << 2) | (d1 << 1) | d0];
    if (corrected) *corrected = e != 0;
    return static_cast<uint16_t>((cw15 ^ e) & 0x7FFFu);
}

uint32_t bds_word_encode(uint32_t layout30, bool word1) {
    if (word1) return (layout30 & 0x3FFF8000u) | bds_bch_encode(static_cast<uint16_t>((layout30 >> 4) & 0x7FFu));
    const uint16_t c1 = bds_bch_encode(static_cast<uint16_t>((layout30 >> 19) & 0x7FFu));   // info 1..11
    const uint16_t c2 = bds_bch_encode(static_cast<uint16_t>((layout30 >> 8) & 0x7FFu));    // info 12..22
    uint32_t w = 0;
    for (int j = 14; j >= 0; --j) w = (w << 2) | (((c1 >> j) & 1u) << 1) | ((c2 >> j) & 1u);
    return w;
}

uint32_t bds_word_decode(uint32_t sent30, bool word1, int* ncorr) {
    bool f1 = false, f2 = false;
    uint32_t out;
    if (word1) {
        out = (sent30 & 0x3FFF8000u) | bds_bch_decode(static_cast<uint16_t>(sent30 & 0x7FFFu), &f1);
    } else {
        uint16_t c1 = 0, c2 = 0;
        for (int j = 29; j >= 0; j -= 2) {
            c1 = static_cast<uint16_t>((c1 << 1) | ((sent30 >> j) & 1u));
            c2 = static_cast<uint16_t>((c2 << 1) | ((sent30 >> (j - 1)) & 1u));
        }
        c1 = bds_bch_decode(c1, &f1);
        c2 = bds_bch_decode(c2, &f2);
        out = (static_cast<uint32_t>(c1 >> 4) << 19) | (static_cast<uint32_t>(c2 >> 4) << 8) |
              (static_cast<uint32_t>(c1 & 0xFu) << 4) | (c2 & 0xFu);
    }
    if (ncorr) *ncorr = (f1 ? 1 : 0) + (f2 ? 1 : 0);
    return out;
}

void bds_subframe_encode(const uint8_t* layout300, uint8_t* sent300) {
    for (int w = 0; w < 10; ++w) {
        const uint32_t l = static_cast<uint32_t>(bits_u(layout300, 30 * w, 30));
        bits_put(sent300, 30 * w, 30, bds_word_encode(l, w == 0));
    }
}

int bds_subframe_decode(const uint8_t* sent300, uint8_t* layout300) {
    int fixed = 0;
    for (int w = 0; w < 10; ++w) {
        int nc = 0;
        const uint32_t s = static_cast<uint32_t>(bits_u(sent300, 30 * w, 30));
        bits_put(layout300, 30 * w, 30, bds_word_decode(s, w == 0, &nc));
        fixed += nc;
    }
    return fixed;
}

// ---------------------------------------------------------------- GLONASS strings

void glo_hamming_encode(uint8_t* s) {
    int syn = 0;
    for (int j = 0; j < 77; ++j)   // data bits 85..9
        if (s[j] & 1) syn ^= fec_impl::GLO.m[85 - j];
    for (int k = 1; k <= 7; ++k) s[85 - k] = static_cast<uint8_t>((syn >> (k - 1)) & 1);   // C_k = 0
    s[77] = 0;
    int all = 0;
    for (int j = 0; j < 85; ++j) all ^= s[j] & 1;
    s[77] = static_cast<uint8_t>(all);   // beta8: even parity over bits 1..85
}

GloHam glo_hamming_check(uint8_t* s, int* bit) {
    if (bit) *bit = 0;
    int S = 0, cs = 0;
    fec_impl::glo_syndrome(s, &S, &cs);
    const int nc = std::popcount(static_cast<unsigned>(S));
    if (S == 0 && cs == 0) return GloHam::OK;
    if (nc == 1 && cs == 1) {                           // rule a): a check bit beta1..7 - repaired
        const int k = std::countr_zero(static_cast<unsigned>(S)) + 1;
        s[85 - k] ^= 1u;
        if (bit) *bit = k;
        return GloHam::CHECKBIT;
    }
    if (nc >= 2 && cs == 1) {                           // rule b)
        const int K = std::bit_width(static_cast<unsigned>(S));
        const int icor = S + 8 - K;
        if (icor > 85) return GloHam::ERASED;
        s[85 - icor] ^= 1u;
        if (bit) *bit = icor;
        return GloHam::CORRECTED;
    }
    return GloHam::ERASED;                              // rule c)
}

void glo_string_symbols(const uint8_t* str85, uint8_t* sym170) {
    unsigned c = 0;   // c85 = 0
    for (int j = 0; j < 85; ++j) {
        if (j > 0) c ^= str85[j] & 1u;   // c_i = b_i ^ c_i+1, i = 85 - j
        sym170[2 * j] = static_cast<uint8_t>(c);
        sym170[2 * j + 1] = static_cast<uint8_t>(c ^ 1u);
    }
}

GloHam glo_string_decode(const float* soft170, uint8_t* str85, int chase, float* weak) {
    float rel[85];
    uint8_t c[85];
    float mabs = 0, mn = 1e30f;
    for (int j = 0; j < 85; ++j) {
        rel[j] = soft170[2 * j] - soft170[2 * j + 1];
        c[j] = rel[j] < 0 ? 1 : 0;
        mabs += std::fabs(rel[j]);
        mn = std::min(mn, std::fabs(rel[j]));
    }
    if (weak) *weak = mabs > 0 ? mn * 85.0f / mabs : 0.0f;
    auto build = [&](uint8_t* s) {
        s[0] = 0;
        for (int j = 1; j < 85; ++j) s[j] = c[j - 1] ^ c[j];
    };
    build(str85);
    if (!(mabs > 0)) return GloHam::ERASED;   // erased: no energy
    // one wrong relative bit inverts string bits (j, j+1), or bit 84 alone (c[0]) or
    // beta1 alone (c[84]): a lone correction anywhere else took >= 2 relative errors
    int fixed = 0;
    GloHam r = glo_hamming_check(str85, &fixed);
    if ((r == GloHam::CORRECTED && fixed != 84) || (r == GloHam::CHECKBIT && fixed != 1)) {
        build(str85);   // undo the repair
        r = GloHam::ERASED;
    }
    if (r != GloHam::ERASED && !bits_any(str85 + 1, 76)) r = GloHam::ERASED;   // no string is all zero (m >= 1)
    if (r != GloHam::ERASED || chase <= 0) return r;
    // Chase: flip combinations of the least reliable relative bits, keep the clean
    // candidate with the smallest flipped reliability
    chase = std::min(chase, 8);
    int idx[85];
    for (int j = 0; j < 85; ++j) idx[j] = j;
    std::partial_sort(idx, idx + chase, idx + 85,
                      [&](int x, int y) { return std::fabs(rel[x]) < std::fabs(rel[y]); });
    uint8_t cand[85];
    float best = 1e30f;
    unsigned best_mask = 0;
    for (unsigned mask = 1; mask < (1u << chase); ++mask) {
        float cost = 0;
        for (int i = 0; i < chase; ++i)
            if (mask >> i & 1u) {
                c[idx[i]] ^= 1u;
                cost += std::fabs(rel[idx[i]]);
            }
        build(cand);
        int S = 0, cs = 0;
        fec_impl::glo_syndrome(cand, &S, &cs);
        if (S == 0 && cs == 0 && cost < best) {
            best = cost;
            best_mask = mask;
        }
        for (int i = 0; i < chase; ++i)
            if (mask >> i & 1u) c[idx[i]] ^= 1u;
    }
    if (!best_mask) return GloHam::ERASED;
    for (int i = 0; i < chase; ++i)
        if (best_mask >> i & 1u) c[idx[i]] ^= 1u;
    build(str85);
    return bits_any(str85 + 1, 76) ? GloHam::CHASE : GloHam::ERASED;
}

// ---------------------------------------------------------------- short LFSR codes

uint64_t short_encode(ShortCode c, uint32_t info) {
    uint64_t w = info & ((1u << c.k) - 1u);   // the k info symbols, the first one at the top
    for (int i = c.k; i < c.n; ++i) {
        // s[i - t] is bit t - 1 of w (w holds s[0..i-1], s[i-1] at bit 0)
        const unsigned b = static_cast<unsigned>(std::popcount(static_cast<uint64_t>(w & c.taps)) & 1);
        w = (w << 1) | b;
    }
    return w;
}

void short_encode(ShortCode c, uint32_t info, uint8_t* sym) {
    const uint64_t w = short_encode(c, info);
    for (int i = 0; i < c.n; ++i) sym[i] = static_cast<uint8_t>((w >> (c.n - 1 - i)) & 1u);
}

MlResult short_decode(ShortCode c, const float* soft, int lo, int count) {
    MlResult r;
    const int total = 1 << c.k;
    lo = std::max(lo, 0);
    if (count <= 0 || count > total - lo) count = total - lo;
    double sum = 0, sabs = 0;
    for (int i = 0; i < c.n; ++i) {
        sum += soft[i];
        sabs += std::fabs(soft[i]);
    }
    if (count <= 0 || !(sabs > 0)) return r;   // empty range / erased
    double best = -1e300, second = -1e300;
    for (int v = lo; v < lo + count; ++v) {
        const uint64_t w = short_encode(c, static_cast<uint32_t>(v));
        double ones = 0;   // corr = sum - 2 * (soft at the code word's ones)
        for (int i = 0; i < c.n; ++i)
            if ((w >> (c.n - 1 - i)) & 1u) ones += soft[i];
        const double corr = sum - 2.0 * ones;
        if (corr > best) {
            second = best;
            best = corr;
            r.value = v;
        } else if (corr > second) {
            second = corr;
        }
    }
    r.corr = static_cast<float>(best / sabs);
    r.margin = second > -1e300 ? static_cast<float>((best - second) / (sabs / c.n)) : 0.0f;
    return r;
}

float word_clear(const uint8_t* word, const float* soft, int n, float amp) {
    if (!(amp > 0) || n <= 0) return 0.0f;
    double c = 0;
    for (int i = 0; i < n; ++i) c += std::clamp(soft[i], -amp, amp) * (word[i] ? -1.0 : 1.0);
    return static_cast<float>(c / (n * static_cast<double>(amp)));
}

float typical_amp(const float* soft, int n) {
    if (n <= 0) return 0.0f;
    std::vector<float> a(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) a[static_cast<size_t>(i)] = std::fabs(soft[i]);
    std::nth_element(a.begin(), a.begin() + n / 2, a.end());
    return a[static_cast<size_t>(n / 2)];
}

void l1c_toi_encode(int toi, uint8_t* sym52) {
    const uint8_t b9 = static_cast<uint8_t>((toi >> 8) & 1);
    sym52[0] = b9;
    short_encode(L1C_TOI8, static_cast<uint32_t>(toi & 0xFF), sym52 + 1);
    for (int i = 1; i < 52; ++i) sym52[i] ^= b9;
}

MlResult l1c_toi_decode(const float* soft52, int lo, int count) {
    MlResult r;
    if (lo < 0) lo = 0;
    if (count <= 0 || count > 512 - lo) count = 512 - lo;
    double sum = 0, sabs = 0;
    for (int i = 0; i < 52; ++i) {
        sum += soft52[i];
        sabs += std::fabs(soft52[i]);
    }
    if (count <= 0 || !(sabs > 0)) return r;   // empty range / erased
    double best = -1e300, second = -1e300;
    auto take = [&](int v, double corr) {
        if (v < lo || v >= lo + count) return;
        if (corr > best) {
            second = best;
            best = corr;
            r.value = v;
        } else if (corr > second) {
            second = corr;
        }
    };
    uint8_t w[52];
    for (int t = 0; t < 256; ++t) {   // the MSB = 0 words; their complements are t + 256
        l1c_toi_encode(t, w);
        double ones = 0;
        for (int i = 0; i < 52; ++i)
            if (w[i]) ones += soft52[i];
        const double corr = sum - 2.0 * ones;
        take(t, corr);
        take(t + 256, -corr);
    }
    r.corr = static_cast<float>(best / sabs);
    r.margin = second > -1e300 ? static_cast<float>((best - second) / (sabs / 52.0)) : 0.0f;
    return r;
}

// ---------------------------------------------------------------- soft-symbol scale

float bpsk_llr_scale(const float* y, int n) {
    double m2 = 0, m4 = 0;
    int cnt = 0;
    for (int i = 0; i < n; ++i) {
        if (y[i] == 0.0f) continue;   // erased
        const double v = static_cast<double>(y[i]) * y[i];
        m2 += v;
        m4 += v * v;
        ++cnt;
    }
    if (cnt == 0) return 0.0f;
    m2 /= cnt;
    m4 /= cnt;
    const double a4 = fec_impl::bpsk_a4(m2, m4);
    if (!(a4 > 0)) return 0.0f;
    const double a2 = std::sqrt(a4);
    const double s2 = std::max(m2 - a2, 1e-3 * m2);   // keep the scale finite on a clean signal
    return static_cast<float>(2.0 * std::sqrt(a2) / s2);
}

// The noise floor of a receiver doesn't drop: a window with MORE power than the others
// has more noise (a jammer burst: the block's amplitude, its own noise), one with LESS
// has less signal (a fade: the block's noise, its own amplitude). Taking the amplitude
// for every window (the first version) gave a faded window - low power - a huge weight
// and lost the frames a single scale decodes (tests/verify_fec v_cnav2_burst, exp_llr3).
// Tuned on frames with noise bursts and fades (tests/fec exp_llr*.log): 4 EM steps (8 gave
// the same), 64-symbol windows (shorter ones follow a strong burst better, a weak one
// worse), Z 2.5, the start amplitude the windows' median A^4 (their weighted mean let the
// faded windows - low power, so heavy weights - pull it down: exp_llr3_v3). A window's
// own amplitude AND noise, picked by likelihood, rescued already-weighted input but lost
// 2-25 % of the frames with real bursts / fades (exp_llr3_v6): not used.
float bpsk_llr(const float* y, int n, float* llr, int win) {
    constexpr int EM_STEPS = 4;
    constexpr int MIN_LIVE = 8;    // a window with fewer live symbols takes the shared level
    constexpr double Z = 2.5;      // a window differs: its noise > Z standard errors off
    if (n <= 0) return 0.0f;
    auto none = [&] {
        for (int i = 0; i < n; ++i) llr[i] = 0.0f;
        return 0.0f;
    };
    win = std::clamp(win, 16, std::max(n, 16));
    const int nw = std::max(1, (n + win / 2) / win);
    // exact zeros are erasures: outside every statistic (their LLR stays 0)
    double m2all = 0;
    int live = 0;
    for (int i = 0; i < n; ++i)
        if (y[i] != 0.0f) {
            m2all += static_cast<double>(y[i]) * y[i];
            ++live;
        }
    if (live == 0) return none();
    const double g = 1.0 / std::sqrt(m2all / live);   // the block's RMS = 1: scale-free, no overflow
    enum Kind : uint8_t { SHARED, NOISY, FADED };
    struct Win {
        int i0, i1, cnt;
        double m2, m4;
        double s2;   // its noise with the block's amplitude, unclamped (< 0: a fade)
        double yt;   // E-step: mean of y tanh(a y / s)
        double a, s; // the amplitude and noise used
        Kind kind;
    };
    std::vector<Win> W(static_cast<size_t>(nw));
    std::vector<double> tmp;
    tmp.reserve(static_cast<size_t>(nw));
    double m4all = 0;
    for (int w = 0; w < nw; ++w) {
        Win& x = W[static_cast<size_t>(w)];
        x.i0 = static_cast<int>(static_cast<int64_t>(n) * w / nw);
        x.i1 = static_cast<int>(static_cast<int64_t>(n) * (w + 1) / nw);
        x.cnt = 0;
        double a2 = 0, a4 = 0;
        for (int i = x.i0; i < x.i1; ++i) {
            if (y[i] == 0.0f) continue;
            const double v = (y[i] * g) * (y[i] * g);
            a2 += v;
            a4 += v * v;
            ++x.cnt;
        }
        m4all += a4;
        x.m2 = x.cnt ? a2 / x.cnt : 0.0;
        x.m4 = x.cnt ? a4 / x.cnt : 0.0;
        x.s2 = x.yt = x.a = x.s = 0;
        x.kind = SHARED;
        if (x.cnt >= MIN_LIVE) tmp.push_back(fec_impl::bpsk_a4(x.m2, x.m4));
    }
    // the start amplitude: the windows' median A^4 (a burst or fade over less than half
    // the block doesn't move it), the whole block's when the windows are too few
    double a4 = fec_impl::bpsk_a4(1.0, m4all / live);
    if (tmp.size() >= 3) {
        std::nth_element(tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(tmp.size() / 2), tmp.end());
        a4 = tmp[tmp.size() / 2];
    }
    if (!(a4 > 0)) return none();
    double A = std::sqrt(std::sqrt(a4));
    for (Win& x : W)
        if (x.cnt >= MIN_LIVE) x.s2 = x.m2 - A * A;
    // Per-window noise estimates jitter (a 64-symbol window's by +-40 % at Es/N0 0 dB),
    // and weights that jitter cost 0.3-0.5 dB under steady noise: a window within Z
    // standard errors of the windows' median noise shares the mean level of all such
    // windows (steady noise: one level for the block, as bpsk_llr_scale); only a window
    // clearly off is NOISY (above) or FADED (below) - judged on the unclamped s2: a deep
    // fade drops the power by up to A^2, which a clamped noise estimate hid (exp_llr3_v4).
    auto classify = [&] {
        tmp.clear();
        for (const Win& x : W)
            if (x.cnt >= MIN_LIVE) tmp.push_back(x.s2);
        double med = std::max(1.0 - A * A, 1e-3);
        if (!tmp.empty()) {
            std::nth_element(tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(tmp.size() / 2), tmp.end());
            med = tmp[tmp.size() / 2];
        }
        double sum = 0;
        int c = 0;
        for (Win& x : W) {
            if (x.cnt < MIN_LIVE) continue;
            // sd of a window's estimate: Var(y^2) / n = (4 A^2 s^2 + 2 s^4) / n
            const double sd = std::sqrt((4.0 * A * A * med + 2.0 * med * med) / x.cnt);
            const Kind k = std::fabs(x.s2 - med) <= Z * sd ? SHARED : x.s2 > med ? NOISY : FADED;
            if (k == FADED && x.kind != FADED) x.a = -1;   // newly faded: its amplitude to start
            x.kind = k;
            if (k == SHARED) {
                sum += x.s2 * x.cnt;
                c += x.cnt;
            }
        }
        const double shared = std::max(c ? sum / c : med, 1e-3);
        for (Win& x : W) {
            if (x.cnt < MIN_LIVE || x.kind == SHARED) {
                x.a = A;
                x.s = shared;
            } else if (x.kind == NOISY) {
                x.a = A;
                x.s = std::max(x.s2, 1e-3 * x.m2);
            } else {
                x.s = shared;
                if (x.a < 0) x.a = std::sqrt(std::max(x.m2 - shared, 0.0));
            }
        }
    };
    classify();
    // EM on the two-level mixture (symbols +-a, noise s per window): E[sign | y] =
    // tanh(a y / s); the block's A = the weighted mean of y tanh over the windows that
    // share it, s = E[(y - A sign)^2]; a faded window's own a = its mean y tanh
    for (int it = 0; it < EM_STEPS; ++it) {
        double an = 0, ad = 0;
        for (Win& x : W) {
            if (!x.cnt || !(x.s > 0)) continue;
            double acc = 0;   // erased symbols add 0
            const double k = x.a / x.s;
            for (int i = x.i0; i < x.i1; ++i) {
                const double v = y[i] * g;
                acc += v * std::tanh(k * v);
            }
            x.yt = acc / x.cnt;
            if (x.kind == FADED) continue;
            an += acc / x.s;
            ad += x.cnt / x.s;
        }
        if (ad > 0 && an > 0) A = an / ad;
        for (Win& x : W) {
            if (x.cnt < MIN_LIVE) continue;
            if (x.kind == FADED) {
                x.a = std::max(x.yt, 0.0);
                x.s2 = x.m2 - A * A;
            } else {
                x.s2 = x.m2 - 2.0 * A * x.yt + A * A;
            }
        }
        classify();
    }
    double mean = 0;
    for (const Win& x : W) {
        const double sc = x.s > 0 ? 2.0 * x.a * g / x.s : 0.0;   // 2 a (g y) / s: the caller's units
        for (int i = x.i0; i < x.i1; ++i) llr[i] = static_cast<float>(sc * y[i]);
        mean += sc * x.cnt;
    }
    return static_cast<float>(mean / live);
}

// ---------------------------------------------------------------- Galileo I/NAV

const uint8_t INAV_SYNC[10] = {0, 1, 0, 1, 1, 0, 0, 0, 0, 0};

void inav_part_encode(const uint8_t* part120, uint8_t* sym250) {
    uint8_t enc[240];
    conv_encode(part120, 120, enc, CONV_GAL);
    std::memcpy(sym250, INAV_SYNC, 10);
    interleave(enc, sym250 + 10, ILV_GAL_INAV);
}

ViterbiResult inav_part_decode(const float* soft240, uint8_t* part120) {
    float d[240];
    deinterleave(soft240, d, ILV_GAL_INAV);
    return viterbi_decode(d, 120, part120, CONV_GAL, 0, 0);
}

uint32_t inav_page_crc(const uint8_t* even120, const uint8_t* odd120) {
    uint8_t m[196];
    std::memcpy(m, even120, 114);
    std::memcpy(m + 114, odd120, 82);
    return crc24q(m, 196);
}

bool inav_page_crc_ok(const uint8_t* even120, const uint8_t* odd120) {
    // even/odd = 0 / 1 and one page type (OS SIS ICD 4.3.2): inside the CRC's coverage,
    // so a real page always has them
    if ((even120[0] & 1) != 0 || (odd120[0] & 1) != 1 || ((even120[1] ^ odd120[1]) & 1)) return false;
    return inav_page_crc(even120, odd120) == static_cast<uint32_t>(bits_u(odd120, 82, 24));
}

void inav_page_put_crc(const uint8_t* even120, uint8_t* odd120) {
    bits_put(odd120, 82, 24, inav_page_crc(even120, odd120));
}

int inav_ssp(const float* soft240) {
    // OS SIS ICD Table 83: the last 16 encoded symbols of SSP1..3 (G2 inverted)
    static constexpr uint16_t SSP[3] = {0xE925, 0x6C4E, 0xD03E};
    unsigned h = 0;
    for (int e = 224; e < 240; ++e) {   // de-interleaved index e = 8 c + r <- received 30 r + c
        const int c = e / 8, r = e % 8;
        h = (h << 1) | (soft240[r * 30 + c] < 0 ? 1u : 0u);
    }
    for (int k = 0; k < 3; ++k)
        if (h == SSP[k]) return k + 1;
    return 0;
}

void gal_rs_info(const uint8_t* w1, const uint8_t* w2, const uint8_t* w3, const uint8_t* w4, uint8_t* c58) {
    const int iod = ((w1[0] & 0x03) << 8) | w1[1];   // word 1 bits 6..15
    c58[0] = static_cast<uint8_t>((1 << 2) | (iod & 3));
    c58[1] = static_cast<uint8_t>(iod >> 2);
    const uint8_t* w[4] = {w1, w2, w3, w4};
    for (int k = 0; k < 4; ++k) std::memcpy(c58 + 2 + 14 * k, w[k] + 2, 14);   // bits 16..127
}

void gal_rs_parity(const uint8_t* c58, uint8_t* gamma60) {
    // remainder of c(x) x^60 / g(x), long division from the top degree (Annex F.3.3)
    uint8_t rem[118] = {};
    std::memcpy(rem + 60, c58, 58);
    for (int deg = 117; deg >= 60; --deg) {
        const uint8_t q = rem[deg];
        if (!q) continue;
        for (int j = 0; j <= 60; ++j) rem[deg - 60 + j] ^= fec_impl::gf256_mul(q, fec_impl::GF256.g[j]);
    }
    std::memcpy(gamma60, rem, 60);
}

void gal_rs_word(int wtype, const uint8_t* gamma60, int iodnav, uint8_t* word16) {
    const int i = wtype - 17;
    uint8_t b[128] = {};
    bits_put(b, 0, 6, static_cast<uint64_t>(wtype));
    bits_put(b, 6, 8, gamma60[15 * i]);
    bits_put(b, 14, 2, static_cast<uint64_t>(iodnav & 3));
    for (int j = 1; j < 15; ++j) bits_put(b, 16 + 8 * (j - 1), 8, gamma60[15 * i + j]);
    bits_pack(b, 128, word16);
}

bool gal_rs_check(const uint8_t* const w1to4[4], const uint8_t* fec_word) {
    const int wtype = fec_word[0] >> 2;
    if (wtype < 17 || wtype > 20) return false;
    const int iod = ((w1to4[0][0] & 0x03) << 8) | w1to4[0][1];
    for (int k = 1; k < 4; ++k)   // words 2-4 of the same issue (their IODnav, bits 6..15)
        if ((((w1to4[k][0] & 0x03) << 8) | w1to4[k][1]) != iod) return false;
    uint8_t c[58], g[60], expect[16];
    gal_rs_info(w1to4[0], w1to4[1], w1to4[2], w1to4[3], c);
    gal_rs_parity(c, g);
    gal_rs_word(wtype, g, iod, expect);
    return std::memcmp(expect, fec_word, 16) == 0;
}

// ---------------------------------------------------------------- SBAS

int sbas_msg_check(const uint8_t* bits250, int* inv) {
    // every message starts with one of the three preamble bytes; any other first byte
    // with a good CRC is the all-zero (erased) block or a 2^-24 accident
    auto pre = [](unsigned byte) {
        for (int k = 0; k < 3; ++k)
            if (byte == SBAS_PREAMBLE[k]) return k;
        return -1;
    };
    if (inv) *inv = 0;
    if (crc24q_ok(bits250, 226)) return pre(static_cast<unsigned>(bits_u(bits250, 0, 8)));
    if (!inv) return -1;
    uint8_t c[250];
    for (int i = 0; i < 250; ++i) c[i] = bits250[i] ^ 1u;
    if (!crc24q_ok(c, 226)) return -1;
    const int k = pre(static_cast<unsigned>(bits_u(c, 0, 8)));
    if (k >= 0) *inv = 1;
    return k;
}

void sbas_msg_put_crc(uint8_t* bits250) { crc24q_put(bits250, 226); }

// ---------------------------------------------------------------- NavIC L5

const uint8_t IRN_L5_SYNC[16] = {1, 1, 1, 0, 1, 0, 1, 1, 1, 0, 0, 1, 0, 0, 0, 0};

void irn_l5_encode(const uint8_t* sf292, uint8_t* sym600) {
    uint8_t enc[584];
    conv_encode(sf292, 292, enc, CONV_STD);
    std::memcpy(sym600, IRN_L5_SYNC, 16);
    interleave(enc, sym600 + 16, ILV_IRN_L5);
}

ViterbiResult irn_l5_decode(const float* soft584, uint8_t* sf292) {
    float d[584];
    deinterleave(soft584, d, ILV_IRN_L5);
    return viterbi_decode(d, 292, sf292, CONV_STD, 0, 0);
}

bool irn_l5_crc_ok(const uint8_t* sf292) { return bits_any(sf292, 262) && crc24q_ok(sf292, 262); }

void irn_l5_put_crc(uint8_t* sf292) { crc24q_put(sf292, 262); }

// ---- word_clear: the subframe-1 words' reliability (B-CNAV1 SOH, L1C TOI, NavIC L1 TOI) ----
namespace {
namespace fec_wc_impl {
// randomized (fixed seed): a word decoded by maximum likelihood (as the decoders do) from
//  - clean symbols (SNR 3..14 dB, the frame's other symbols alike): the right value reads clear
//    (>= 0.6) in >= 99 % from 4 dB on (the key-window capture's decoded frames: CLEAR_MEAS);
//  - 21 or more of its symbols erased (0; the rest the word's, or noise): never clear - the 2 of 72
//    left of C30's subframe 1 read MlResult::corr 1.000;
//  - inverted from a symbol on (a half-cycle slip inside the word; the whole word too): a wrong
//    value never clear (but L1C's whole word: TOI ^ 256, below);
//  - noise only: never clear.
// (WC_THRESH = the decoders' 0.6)
constexpr float WC_THRESH = 0.6f;
bool selftest(std::string* why) {
    uint64_t z = 0x2545F4914F6CDD1Dull;
    auto u = [&z]() {
        z ^= z << 13;
        z ^= z >> 7;
        z ^= z << 17;
        return static_cast<double>(z >> 11) / 9007199254740992.0;
    };
    auto gauss = [&u]() { return std::sqrt(-2 * std::log(u() + 1e-300)) * std::cos(2 * M_PI * u()); };
    struct Code {
        const char* name;
        int n, lo, count;
    };
    const Code codes[3] = {{"B-CNAV1 SOH", 51, 0, 200}, {"L1C TOI", 52, 0, 400}, {"NavIC L1 TOI", 52, 1, 400}};
    auto encode = [](int c, int v, uint8_t* w) {
        if (c == 0) short_encode(BDS_SF1_SOH, static_cast<uint32_t>(v), w);
        else if (c == 1) l1c_toi_encode(v, w);
        else short_encode(IRN_L1_TOI, static_cast<uint32_t>(v), w);
    };
    auto decode = [&codes](int c, const float* y) {
        if (c == 0) return short_decode(BDS_SF1_SOH, y, codes[0].lo, codes[0].count);
        if (c == 1) return l1c_toi_decode(y, codes[1].lo, codes[1].count);
        return short_decode(IRN_L1_TOI, y, codes[2].lo, codes[2].count);
    };
    int clean_n = 0, clean_ok = 0, bad = 0;
    std::string what;
    for (int it = 0; it < 30000; it++) {
        const int c = it % 3, kind = (it / 3) % 4;
        const Code& cd = codes[c];
        const int v = cd.lo + static_cast<int>(u() * cd.count);
        uint8_t w[52];
        encode(c, v, w);
        const double snr_db = kind == 0 ? 3 + 11 * u() : 4 + 16 * u(), sg = std::pow(10, -snr_db / 20);
        // the frame: 400 symbols of the same level (its median |symbol|), the word at its start
        float y[400];
        for (int i = 0; i < 400; i++) y[i] = static_cast<float>((u() < 0.5 ? 1 : -1) + sg * gauss());
        for (int i = 0; i < cd.n; i++) y[i] = static_cast<float>((w[i] ? -1 : 1) + sg * gauss());
        if (kind == 1) {   // erased: 21..n of the word's symbols, in a run or anywhere; the rest the word's or noise
            const int ne = 21 + static_cast<int>(u() * (cd.n - 20));
            const bool run = u() < 0.5, noise = u() < 0.3;
            const int at = static_cast<int>(u() * (cd.n - ne + 1));
            int left = ne;
            for (int i = 0; i < cd.n; i++) {
                if (noise) y[i] = static_cast<float>(sg * gauss());
                if (run ? (i >= at && i < at + ne) : (left > 0 && u() < static_cast<double>(left) / (cd.n - i))) {
                    y[i] = 0;
                    if (!run) left--;
                }
            }
        } else if (kind == 2) {   // inverted from symbol j on (j = 0: the whole word)
            const int j = u() < 0.2 ? 0 : 1 + static_cast<int>(u() * (cd.n - 1));
            for (int i = j; i < cd.n; i++) y[i] = -y[i];
        } else if (kind == 3) {   // noise only, its level the frame's
            for (int i = 0; i < cd.n; i++) y[i] = static_cast<float>(std::hypot(1.0, sg) * gauss());
        }
        const MlResult r = decode(c, y);
        if (r.value < 0) continue;
        uint8_t wd[52];
        encode(c, r.value, wd);
        const float cl = word_clear(wd, y, cd.n, typical_amp(y, 400));
        if (kind == 0) {
            if (snr_db >= 4) {
                clean_n++;
                clean_ok += r.value == v && cl >= WC_THRESH;
            }
        } else if (cl >= WC_THRESH && (kind != 2 || r.value != v) && !(kind == 2 && c == 1 && r.value == (v ^ 256))) {
            // (L1C's TOI word inverted whole IS another TOI's - its 9th bit inverts the rest: the
            // CNAV-2 decoder takes a TOI 256 off the predicted one as the inverted read, nav_cnav2.cpp)
            if (!bad++) what = std::string(cd.name) + (kind == 1 ? ": an erased word" : kind == 2 ? ": an inverted word" : ": noise") +
                               fmt(" read clear (%.3f)", cl);
        }
    }
    if (bad || clean_ok < 0.99 * clean_n) {
        *why = bad ? what + " - " + std::to_string(bad) + " times"
                   : "clean words clear only " + std::to_string(clean_ok) + " of " + std::to_string(clean_n);
        return false;
    }
    *why = "subframe-1 words: clean ones clear " + std::to_string(clean_ok) + " of " + std::to_string(clean_n) +
           " (SNR >= 4 dB); erased / inverted / noise ones never";
    return true;
}
const SelftestReg st_fec_word_clear("fec_word_clear", selftest);
}  // namespace fec_wc_impl
}  // namespace

}  // namespace gnss
