// Cryptographic primitives for Galileo OSNMA - see crypto.hpp. Every constant is
// either typed from its standard or generated from its definition
// (tests/crypto_osnma/gen_consts.py: SHA-2 roots of primes, Keccak LFSR, AES S-box).

#include "crypto.hpp"

#include <cstring>

namespace gnss::crypto {

namespace {
namespace crypto_impl {

inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline uint64_t rotr64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }
inline uint64_t rotl64(uint64_t x, int n) { return n ? (x << n) | (x >> (64 - n)) : x; }

// FIPS 180-4 4.2.2: first 32 bits of the fractional parts of the cube roots of the first 64 primes
constexpr uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};
// FIPS 180-4 5.3.3
constexpr uint32_t H256[8] = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
};
// FIPS 180-4 4.2.3: 64 bits of the cube roots of the first 80 primes
constexpr uint64_t K512[80] = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc,
    0x3956c25bf348b538, 0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118,
    0xd807aa98a3030242, 0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
    0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235, 0xc19bf174cf692694,
    0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
    0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4,
    0xc6e00bf33da88fc2, 0xd5a79147930aa725, 0x06ca6351e003826f, 0x142929670a0e6e70,
    0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
    0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30,
    0xd192e819d6ef5218, 0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
    0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8,
    0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3,
    0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b,
    0xca273eceea26619c, 0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178,
    0x06f067aa72176fba, 0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
    0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc, 0x431d67c49c100d4c,
    0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
};
// FIPS 180-4 5.3.5
constexpr uint64_t H512[8] = {
    0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
    0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179,
};
// FIPS 202 3.2.5 round constants, 3.2.2 rho offsets (index x + 5 y)
constexpr uint64_t KECCAK_RC[24] = {
    0x0000000000000001, 0x0000000000008082, 0x800000000000808a, 0x8000000080008000,
    0x000000000000808b, 0x0000000080000001, 0x8000000080008081, 0x8000000000008009,
    0x000000000000008a, 0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
    0x000000008000808b, 0x800000000000008b, 0x8000000000008089, 0x8000000000008003,
    0x8000000000008002, 0x8000000000000080, 0x000000000000800a, 0x800000008000000a,
    0x8000000080008081, 0x8000000000008080, 0x0000000080000001, 0x8000000080008008,
};
constexpr int KECCAK_RHO[25] = {0, 1, 62, 28, 27, 36, 44, 6, 55, 20, 3, 10, 43, 25, 39,
                                41, 45, 15, 21, 8, 18, 2, 61, 56, 14};
constexpr size_t SHA3_256_RATE = 136;   // (1600 - 2 * 256) / 8

// FIPS 197 Figure 7
constexpr uint8_t SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

inline uint8_t xtime(uint8_t a) { return static_cast<uint8_t>((a << 1) ^ ((a & 0x80) ? 0x1b : 0)); }

void keccak_f(uint64_t a[25]) {
    for (int rnd = 0; rnd < 24; rnd++) {
        uint64_t c[5], b[25];
        for (int x = 0; x < 5; x++) c[x] = a[x] ^ a[x + 5] ^ a[x + 10] ^ a[x + 15] ^ a[x + 20];
        for (int x = 0; x < 5; x++) {
            const uint64_t d = c[(x + 4) % 5] ^ rotl64(c[(x + 1) % 5], 1);
            for (int y = 0; y < 25; y += 5) a[x + y] ^= d;
        }
        for (int x = 0; x < 5; x++)      // rho + pi: (x, y) -> (y, 2x + 3y)
            for (int y = 0; y < 5; y++)
                b[y + 5 * ((2 * x + 3 * y) % 5)] = rotl64(a[x + 5 * y], KECCAK_RHO[x + 5 * y]);
        for (int y = 0; y < 25; y += 5)  // chi
            for (int x = 0; x < 5; x++) a[x + y] = b[x + y] ^ (~b[(x + 1) % 5 + y] & b[(x + 2) % 5 + y]);
        a[0] ^= KECCAK_RC[rnd];          // iota
    }
}

// ---------------------------------------------------------------- bignum
// little-endian 32-bit limbs; a Mod uses its n low limbs, the rest stay zero
constexpr int ML = EC_LIMBS;
using Limbs = std::array<uint32_t, ML>;

struct Mod {
    int n = 0, bits = 0;
    Limbs m{}, rr{}, one{};   // modulus, R^2 mod m, R mod m (R = 2^(32 n))
    uint32_t minv = 0;        // -m^-1 mod 2^32
};

int cmp_n(const Limbs& a, const Limbs& b, int n) {
    for (int i = n - 1; i >= 0; i--)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
uint32_t add_n(Limbs& r, const Limbs& a, const Limbs& b, int n) {
    uint64_t c = 0;
    for (int i = 0; i < n; i++) {
        c += static_cast<uint64_t>(a[i]) + b[i];
        r[i] = static_cast<uint32_t>(c);
        c >>= 32;
    }
    return static_cast<uint32_t>(c);
}
uint32_t sub_n(Limbs& r, const Limbs& a, const Limbs& b, int n) {
    uint64_t br = 0;
    for (int i = 0; i < n; i++) {
        const uint64_t t = static_cast<uint64_t>(a[i]) - b[i] - br;
        r[i] = static_cast<uint32_t>(t);
        br = (t >> 32) ? 1 : 0;
    }
    return static_cast<uint32_t>(br);
}
bool is_zero(const Limbs& a) {
    for (uint32_t v : a)
        if (v) return false;
    return true;
}
int bitlen(const Limbs& a) {
    for (int i = ML - 1; i >= 0; i--)
        if (a[i])
            for (int b = 31; b >= 0; b--)
                if ((a[i] >> b) & 1u) return 32 * i + b + 1;
    return 0;
}
inline bool bit_at(const Limbs& a, int i) { return (a[i >> 5] >> (i & 31)) & 1u; }

// big-endian bytes -> limbs; false if the value needs more than ML limbs
bool from_be(const uint8_t* d, size_t len, Limbs* out) {
    out->fill(0);
    while (len && *d == 0) { d++; len--; }
    if (len > 4 * ML) return false;
    for (size_t i = 0; i < len; i++) {
        const size_t k = len - 1 - i;   // byte significance
        (*out)[k / 4] |= static_cast<uint32_t>(d[i]) << (8 * (k % 4));
    }
    return true;
}
int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
Limbs from_hex(const char* h) {      // compile-time constants only (<= 4 ML bytes)
    uint8_t b[4 * ML] = {};
    size_t n = std::strlen(h) / 2;
    if (n > sizeof b) n = sizeof b;
    for (size_t i = 0; i < n; i++)
        b[i] = static_cast<uint8_t>(hexval(h[2 * i]) << 4 | hexval(h[2 * i + 1]));
    Limbs r;
    from_be(b, n, &r);
    return r;
}

// Montgomery product a b R^-1 mod m (CIOS); a, b < m, r may alias them
void mont_mul(const Mod& M, Limbs& r, const Limbs& a, const Limbs& b) {
    const int n = M.n;
    uint32_t t[ML + 2] = {};
    for (int i = 0; i < n; i++) {
        uint64_t c = 0;
        const uint64_t bi = b[i];
        for (int j = 0; j < n; j++) {
            c += static_cast<uint64_t>(a[j]) * bi + t[j];
            t[j] = static_cast<uint32_t>(c);
            c >>= 32;
        }
        c += t[n];
        t[n] = static_cast<uint32_t>(c);
        t[n + 1] = static_cast<uint32_t>(c >> 32);
        const uint64_t q = static_cast<uint32_t>(t[0] * M.minv);
        c = (q * M.m[0] + t[0]) >> 32;
        for (int j = 1; j < n; j++) {
            c += q * M.m[j] + t[j];
            t[j - 1] = static_cast<uint32_t>(c);
            c >>= 32;
        }
        c += t[n];
        t[n - 1] = static_cast<uint32_t>(c);
        t[n] = t[n + 1] + static_cast<uint32_t>(c >> 32);
    }
    Limbs res{};
    for (int j = 0; j < n; j++) res[j] = t[j];
    if (t[n] || cmp_n(res, M.m, n) >= 0) sub_n(res, res, M.m, n);   // t < 2m
    r = res;
}
// results always have their limbs above n zero (callers compare / test all ML limbs)
void mod_add(const Mod& M, Limbs& r, const Limbs& a, const Limbs& b) {
    Limbs t{};
    const uint32_t c = add_n(t, a, b, M.n);
    if (c || cmp_n(t, M.m, M.n) >= 0) sub_n(t, t, M.m, M.n);
    r = t;
}
void mod_sub(const Mod& M, Limbs& r, const Limbs& a, const Limbs& b) {
    Limbs t{};
    if (sub_n(t, a, b, M.n)) add_n(t, t, M.m, M.n);
    r = t;
}
void to_mont(const Mod& M, Limbs& r, const Limbs& a) { mont_mul(M, r, a, M.rr); }
void from_mont(const Mod& M, Limbs& r, const Limbs& a) {
    Limbs u{};
    u[0] = 1;
    mont_mul(M, r, a, u);
}
// a^e (a in Montgomery form, e plain)
void mod_pow(const Mod& M, Limbs& r, const Limbs& a, const Limbs& e) {
    Limbs x = M.one;
    for (int i = bitlen(e) - 1; i >= 0; i--) {
        mont_mul(M, x, x, x);
        if (bit_at(e, i)) mont_mul(M, x, x, a);
    }
    r = x;
}
// a^-1 = a^(m-2) for prime m (Montgomery form in and out)
void mod_inv(const Mod& M, Limbs& r, const Limbs& a) {
    Limbs e = M.m, two{};
    two[0] = 2;
    sub_n(e, e, two, M.n);
    mod_pow(M, r, a, e);
}
void mod_init(Mod& M, const Limbs& m) {
    M.m = m;
    M.bits = bitlen(m);
    M.n = (M.bits + 31) / 32;
    uint32_t inv = 1;                          // Newton: m0 inv = 1 mod 2^(2^k)
    for (int i = 0; i < 5; i++) inv *= 2u - m[0] * inv;
    M.minv = 0u - inv;
    Limbs x{};
    x[0] = 1;
    for (int i = 0; i < 64 * M.n; i++) {       // 1 doubled 32n times = R, 64n times = R^2
        mod_add(M, x, x, x);
        if (i == 32 * M.n - 1) M.one = x;
    }
    M.rr = x;
}

// ---------------------------------------------------------------- curves
struct CurveDef {
    Mod p, n;
    Limbs b, gx, gy;     // Montgomery form mod p
    Limbs sqrt_e;        // (p + 1) / 4 (p = 3 mod 4 for both curves)
    size_t bytes = 0;
};

CurveDef make_curve(const char* p, const char* n, const char* b, const char* gx, const char* gy, size_t bytes) {
    CurveDef C;
    mod_init(C.p, from_hex(p));
    mod_init(C.n, from_hex(n));
    to_mont(C.p, C.b, from_hex(b));
    to_mont(C.p, C.gx, from_hex(gx));
    to_mont(C.p, C.gy, from_hex(gy));
    Limbs one{};
    one[0] = 1;
    C.sqrt_e = C.p.m;
    add_n(C.sqrt_e, C.sqrt_e, one, ML);
    for (int i = 0; i < ML; i++)             // >> 2
        C.sqrt_e[i] = (C.sqrt_e[i] >> 2) | (i + 1 < ML ? C.sqrt_e[i + 1] << 30 : 0);
    C.bytes = bytes;
    return C;
}

// FIPS 186-4 App. D.1.2.3 (P-256) and D.1.2.5 (P-521)
const CurveDef& curve_def(Curve c) {
    static const CurveDef p256 = make_curve(
        "FFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF",
        "FFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551",
        "5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B",
        "6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296",
        "4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5", 32);
    static const CurveDef p521 = make_curve(   // 132 hex digits each
        "01FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF"
        "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF",   // p = 2^521 - 1
        "01FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF"
        "FA51868783BF2F966B7FCC0148F709A5D03BB5C9B8899C47AEBB6FB71E91386409",   // n
        "0051953EB9618E1C9A1F929A21A0B68540EEA2DA725B99B315F3B8B489918EF109"
        "E156193951EC7E937B1652C0BD3BB1BF073573DF883D2C34F1EF451FD46B503F00",   // b
        "00C6858E06B70404E9CD9E3ECB662395B4429C648139053FB521F828AF606B4D3D"
        "BAA14B5E77EFE75928FE1DC127A2FFA8DE3348B3C1856A429BF97E7E31C2E5BD66",   // Gx
        "011839296A789A3BC0045C8A5FB42C7D1BD998F54449579B446817AFBD17273E66"
        "2C97EE72995EF42640C550B9013FAD0761353C7086A272C24088BE94769FD16650",   // Gy
        66);
    return c == Curve::P521 ? p521 : p256;
}

struct Jac { Limbs X, Y, Z; };   // Montgomery form; Z = 0: the point at infinity

// rhs of y^2 = x^3 - 3x + b (x in Montgomery form)
void curve_rhs(const CurveDef& C, Limbs& r, const Limbs& x) {
    Limbs t, x3;
    mont_mul(C.p, t, x, x);
    mont_mul(C.p, x3, t, x);
    mod_sub(C.p, x3, x3, x);
    mod_sub(C.p, x3, x3, x);
    mod_sub(C.p, x3, x3, x);
    mod_add(C.p, r, x3, C.b);
}

// "dbl-2001-b" (a = -3)
void ec_dbl(const CurveDef& C, Jac& R, const Jac& P) {
    if (is_zero(P.Z)) { R = P; return; }
    const Mod& M = C.p;
    Limbs delta, gamma, beta, alpha, t1, t2, X3, Y3, Z3;
    mont_mul(M, delta, P.Z, P.Z);
    mont_mul(M, gamma, P.Y, P.Y);
    mont_mul(M, beta, P.X, gamma);
    mod_sub(M, t1, P.X, delta);
    mod_add(M, t2, P.X, delta);
    mont_mul(M, alpha, t1, t2);
    mod_add(M, t1, alpha, alpha);
    mod_add(M, alpha, t1, alpha);                // 3 (X - delta)(X + delta)
    mont_mul(M, X3, alpha, alpha);
    mod_add(M, t1, beta, beta);                  // 2 beta
    mod_add(M, t1, t1, t1);                      // 4 beta
    mod_add(M, t2, t1, t1);                      // 8 beta
    mod_sub(M, X3, X3, t2);
    mod_add(M, Z3, P.Y, P.Z);
    mont_mul(M, Z3, Z3, Z3);
    mod_sub(M, Z3, Z3, gamma);
    mod_sub(M, Z3, Z3, delta);
    mod_sub(M, t1, t1, X3);                      // 4 beta - X3
    mont_mul(M, Y3, alpha, t1);
    mont_mul(M, t2, gamma, gamma);
    mod_add(M, t2, t2, t2);
    mod_add(M, t2, t2, t2);
    mod_add(M, t2, t2, t2);                      // 8 gamma^2
    mod_sub(M, Y3, Y3, t2);
    R.X = X3;
    R.Y = Y3;
    R.Z = Z3;
}

// "add-2007-bl", with the equal / opposite point cases
void ec_add(const CurveDef& C, Jac& R, const Jac& P, const Jac& Q) {
    if (is_zero(P.Z)) { R = Q; return; }
    if (is_zero(Q.Z)) { R = P; return; }
    const Mod& M = C.p;
    Limbs z1z1, z2z2, u1, u2, s1, s2, h, rr, i, j, v, t, X3, Y3, Z3;
    mont_mul(M, z1z1, P.Z, P.Z);
    mont_mul(M, z2z2, Q.Z, Q.Z);
    mont_mul(M, u1, P.X, z2z2);
    mont_mul(M, u2, Q.X, z1z1);
    mont_mul(M, s1, P.Y, Q.Z);
    mont_mul(M, s1, s1, z2z2);
    mont_mul(M, s2, Q.Y, P.Z);
    mont_mul(M, s2, s2, z1z1);
    mod_sub(M, h, u2, u1);
    mod_sub(M, rr, s2, s1);
    if (is_zero(h)) {
        if (is_zero(rr)) { ec_dbl(C, R, P); return; }
        R.X = M.one; R.Y = M.one; R.Z = Limbs{};
        return;
    }
    mod_add(M, rr, rr, rr);
    mod_add(M, t, h, h);
    mont_mul(M, i, t, t);
    mont_mul(M, j, h, i);
    mont_mul(M, v, u1, i);
    mont_mul(M, X3, rr, rr);
    mod_sub(M, X3, X3, j);
    mod_sub(M, X3, X3, v);
    mod_sub(M, X3, X3, v);
    mod_sub(M, t, v, X3);
    mont_mul(M, Y3, rr, t);
    mont_mul(M, t, s1, j);
    mod_add(M, t, t, t);
    mod_sub(M, Y3, Y3, t);
    mod_add(M, Z3, P.Z, Q.Z);
    mont_mul(M, Z3, Z3, Z3);
    mod_sub(M, Z3, Z3, z1z1);
    mod_sub(M, Z3, Z3, z2z2);
    mont_mul(M, Z3, Z3, h);
    R.X = X3;
    R.Y = Y3;
    R.Z = Z3;
}

bool verify_core(const EcPublicKey& pk, Limbs e, const Limbs& r, const Limbs& s) {
    if (!pk.valid) return false;
    const CurveDef& C = curve_def(pk.curve);
    const Mod& N = C.n;
    if (is_zero(r) || is_zero(s) || cmp_n(r, N.m, ML) >= 0 || cmp_n(s, N.m, ML) >= 0) return false;
    while (cmp_n(e, N.m, ML) >= 0) sub_n(e, e, N.m, ML);   // e < 2^bitlen(n) < 2n
    Limbs sm, w, em, rm, u1, u2;
    to_mont(N, sm, s);
    mod_inv(N, w, sm);
    to_mont(N, em, e);
    to_mont(N, rm, r);
    mont_mul(N, u1, em, w);
    from_mont(N, u1, u1);
    mont_mul(N, u2, rm, w);
    from_mont(N, u2, u2);
    Jac G{C.gx, C.gy, C.p.one}, Q, GQ, R{C.p.one, C.p.one, Limbs{}};
    to_mont(C.p, Q.X, pk.x);
    to_mont(C.p, Q.Y, pk.y);
    Q.Z = C.p.one;
    ec_add(C, GQ, G, Q);
    const int nb = bitlen(u1) > bitlen(u2) ? bitlen(u1) : bitlen(u2);
    for (int i = nb - 1; i >= 0; i--) {         // Shamir: u1 G + u2 Q in one ladder
        ec_dbl(C, R, R);
        const bool b1 = bit_at(u1, i), b2 = bit_at(u2, i);
        if (b1 && b2) ec_add(C, R, R, GQ);
        else if (b1) ec_add(C, R, R, G);
        else if (b2) ec_add(C, R, R, Q);
    }
    if (is_zero(R.Z)) return false;
    Limbs zi, x;
    mod_inv(C.p, zi, R.Z);
    mont_mul(C.p, zi, zi, zi);
    mont_mul(C.p, x, R.X, zi);
    from_mont(C.p, x, x);
    if (cmp_n(x, N.m, ML) >= 0) sub_n(x, x, N.m, ML);    // x < p < 2n
    return cmp_n(x, r, ML) == 0;
}

bool hexeq(const uint8_t* d, size_t n, const char* hex) {
    if (std::strlen(hex) != 2 * n) return false;
    for (size_t i = 0; i < n; i++)
        if (d[i] != (hexval(hex[2 * i]) << 4 | hexval(hex[2 * i + 1]))) return false;
    return true;
}
size_t unhex(const char* hex, uint8_t* out, size_t cap) {
    size_t n = std::strlen(hex) / 2;
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) out[i] = static_cast<uint8_t>(hexval(hex[2 * i]) << 4 | hexval(hex[2 * i + 1]));
    return n;
}

}  // namespace crypto_impl
}  // namespace

using namespace crypto_impl;

// ---------------------------------------------------------------- SHA-256

void Sha256::reset() {
    std::memcpy(h_, H256, sizeof h_);
    len_ = 0;
    fill_ = 0;
}
void Sha256::block(const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = static_cast<uint32_t>(p[4 * i]) << 24 | static_cast<uint32_t>(p[4 * i + 1]) << 16 |
               static_cast<uint32_t>(p[4 * i + 2]) << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = h + (rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        const uint32_t t2 = (rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}
void Sha256::update(const uint8_t* d, size_t n) {
    len_ += n;
    while (n) {
        const size_t k = n < 64 - fill_ ? n : 64 - fill_;
        std::memcpy(buf_ + fill_, d, k);
        fill_ += k; d += k; n -= k;
        if (fill_ == 64) { block(buf_); fill_ = 0; }
    }
}
void Sha256::final(uint8_t out[DIGEST]) {
    const uint64_t bits = len_ * 8;
    const uint8_t pad = 0x80, zero = 0;
    update(&pad, 1);
    while (fill_ != 56) update(&zero, 1);
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) lb[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    update(lb, 8);
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 4; k++) out[4 * i + k] = static_cast<uint8_t>(h_[i] >> (24 - 8 * k));
    reset();
}

// ---------------------------------------------------------------- SHA-512

void Sha512::reset() {
    std::memcpy(h_, H512, sizeof h_);
    len_ = 0;
    fill_ = 0;
}
void Sha512::block(const uint8_t* p) {
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        uint64_t v = 0;
        for (int k = 0; k < 8; k++) v = v << 8 | p[8 * i + k];
        w[i] = v;
    }
    for (int i = 16; i < 80; i++) {
        const uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        const uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 80; i++) {
        const uint64_t t1 = h + (rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41)) + ((e & f) ^ (~e & g)) + K512[i] + w[i];
        const uint64_t t2 = (rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}
void Sha512::update(const uint8_t* d, size_t n) {
    len_ += n;
    while (n) {
        const size_t k = n < 128 - fill_ ? n : 128 - fill_;
        std::memcpy(buf_ + fill_, d, k);
        fill_ += k; d += k; n -= k;
        if (fill_ == 128) { block(buf_); fill_ = 0; }
    }
}
void Sha512::final(uint8_t out[DIGEST]) {
    const uint64_t bits = len_ * 8;
    const uint8_t pad = 0x80, zero = 0;
    update(&pad, 1);
    while (fill_ != 112) update(&zero, 1);
    uint8_t lb[16] = {};                         // 128-bit length, high half zero
    for (int i = 0; i < 8; i++) lb[8 + i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    update(lb, 16);
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 8; k++) out[8 * i + k] = static_cast<uint8_t>(h_[i] >> (56 - 8 * k));
    reset();
}

// ---------------------------------------------------------------- SHA3-256

void Sha3_256::reset() {
    std::memset(s_, 0, sizeof s_);
    fill_ = 0;
}
void Sha3_256::update(const uint8_t* d, size_t n) {
    for (size_t i = 0; i < n; i++) {             // lanes are little-endian (FIPS 202 B.1)
        s_[fill_ / 8] ^= static_cast<uint64_t>(d[i]) << (8 * (fill_ % 8));
        if (++fill_ == SHA3_256_RATE) { keccak_f(s_); fill_ = 0; }
    }
}
void Sha3_256::final(uint8_t out[DIGEST]) {
    s_[fill_ / 8] ^= static_cast<uint64_t>(0x06) << (8 * (fill_ % 8));   // M || 01 || 10*1
    s_[(SHA3_256_RATE - 1) / 8] ^= static_cast<uint64_t>(0x80) << (8 * ((SHA3_256_RATE - 1) % 8));
    keccak_f(s_);
    for (size_t i = 0; i < DIGEST; i++) out[i] = static_cast<uint8_t>(s_[i / 8] >> (8 * (i % 8)));
    reset();
}

void sha256(const uint8_t* d, size_t n, uint8_t out[32]) {
    Sha256 h;
    h.update(d, n);
    h.final(out);
}
void sha512(const uint8_t* d, size_t n, uint8_t out[64]) {
    Sha512 h;
    h.update(d, n);
    h.final(out);
}
void sha3_256(const uint8_t* d, size_t n, uint8_t out[32]) {
    Sha3_256 h;
    h.update(d, n);
    h.final(out);
}

void hmac_sha256(const uint8_t* key, size_t klen, const uint8_t* msg, size_t n, uint8_t out[32]) {
    uint8_t k0[64] = {}, pad[64], inner[32];
    if (klen > 64) sha256(key, klen, k0);        // FIPS 198-1 step 2
    else if (klen) std::memcpy(k0, key, klen);
    Sha256 h;
    for (int i = 0; i < 64; i++) pad[i] = static_cast<uint8_t>(k0[i] ^ 0x36);
    h.update(pad, 64);
    h.update(msg, n);
    h.final(inner);
    for (int i = 0; i < 64; i++) pad[i] = static_cast<uint8_t>(k0[i] ^ 0x5c);
    h.update(pad, 64);
    h.update(inner, 32);
    h.final(out);
}

// ---------------------------------------------------------------- AES

bool Aes::set_key(const uint8_t* key, size_t len) {
    nr_ = 0;
    if (len != 16 && len != 24 && len != 32) return false;
    const int nk = static_cast<int>(len / 4), nr = nk + 6, words = 4 * (nr + 1);
    std::memcpy(rk_, key, len);                  // FIPS 197 5.2 KeyExpansion, w[i] = rk_[4i..4i+3]
    uint8_t rcon = 1;
    for (int i = nk; i < words; i++) {
        uint8_t t[4];
        std::memcpy(t, rk_ + 4 * (i - 1), 4);
        if (i % nk == 0) {
            const uint8_t t0 = t[0];
            t[0] = static_cast<uint8_t>(SBOX[t[1]] ^ rcon);
            t[1] = SBOX[t[2]];
            t[2] = SBOX[t[3]];
            t[3] = SBOX[t0];
            rcon = xtime(rcon);
        } else if (nk > 6 && i % nk == 4) {
            for (uint8_t& x : t) x = SBOX[x];
        }
        for (int k = 0; k < 4; k++) rk_[4 * i + k] = static_cast<uint8_t>(rk_[4 * (i - nk) + k] ^ t[k]);
    }
    nr_ = nr;
    return true;
}

void Aes::encrypt(const uint8_t in[16], uint8_t out[16]) const {
    uint8_t s[16];                               // s[r + 4c], column-major as the FIPS state
    for (int i = 0; i < 16; i++) s[i] = static_cast<uint8_t>(in[i] ^ rk_[i]);
    for (int rnd = 1; rnd <= nr_; rnd++) {
        uint8_t t[16];
        for (int c = 0; c < 4; c++)              // SubBytes + ShiftRows
            for (int r = 0; r < 4; r++) t[r + 4 * c] = SBOX[s[r + 4 * ((c + r) % 4)]];
        if (rnd != nr_) {
            for (int c = 0; c < 4; c++) {        // MixColumns
                const uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];
                const uint8_t all = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
                s[4 * c] = static_cast<uint8_t>(a0 ^ all ^ xtime(static_cast<uint8_t>(a0 ^ a1)));
                s[4 * c + 1] = static_cast<uint8_t>(a1 ^ all ^ xtime(static_cast<uint8_t>(a1 ^ a2)));
                s[4 * c + 2] = static_cast<uint8_t>(a2 ^ all ^ xtime(static_cast<uint8_t>(a2 ^ a3)));
                s[4 * c + 3] = static_cast<uint8_t>(a3 ^ all ^ xtime(static_cast<uint8_t>(a3 ^ a0)));
            }
        } else {
            std::memcpy(s, t, 16);
        }
        for (int i = 0; i < 16; i++) s[i] ^= rk_[16 * rnd + i];
    }
    std::memcpy(out, s, 16);
}

bool aes_cmac(const uint8_t* key, size_t klen, const uint8_t* msg, size_t n, uint8_t out[16]) {
    Aes aes;
    if (!aes.set_key(key, klen)) return false;
    uint8_t l[16] = {}, k1[16], k2[16];
    aes.encrypt(l, l);
    auto dbl = [](const uint8_t* a, uint8_t* r) {   // x * a in GF(2^128), R = 0x87 (SP 800-38B 6.1)
        const uint8_t msb = a[0] & 0x80;
        for (int i = 0; i < 15; i++) r[i] = static_cast<uint8_t>(a[i] << 1 | a[i + 1] >> 7);
        r[15] = static_cast<uint8_t>(a[15] << 1);
        if (msb) r[15] ^= 0x87;
    };
    dbl(l, k1);
    dbl(k1, k2);
    const size_t nb = n ? (n + 15) / 16 : 1;
    const bool complete = n && n % 16 == 0;
    uint8_t x[16] = {}, last[16] = {};
    for (size_t b = 0; b + 1 < nb; b++) {
        for (int i = 0; i < 16; i++) x[i] ^= msg[16 * b + i];
        aes.encrypt(x, x);
    }
    const size_t rem = n - 16 * (nb - 1);
    if (rem) std::memcpy(last, msg + 16 * (nb - 1), rem);   // msg may be null for the empty message
    if (complete) {
        for (int i = 0; i < 16; i++) last[i] ^= k1[i];
    } else {
        last[rem] = 0x80;
        for (int i = 0; i < 16; i++) last[i] ^= k2[i];
    }
    for (int i = 0; i < 16; i++) x[i] ^= last[i];
    aes.encrypt(x, out);
    return true;
}

// ---------------------------------------------------------------- ECDSA

size_t curve_bytes(Curve c) { return curve_def(c).bytes; }
size_t curve_bits(Curve c) { return static_cast<size_t>(curve_def(c).n.bits); }

bool ec_decode_point(Curve c, const uint8_t* data, size_t len, EcPublicKey* out) {
    out->valid = false;
    out->curve = c;
    const CurveDef& C = curve_def(c);
    const size_t B = C.bytes;
    Limbs x, y, xm, ym, rhs, t;
    if (len == 1 + B && (data[0] == 2 || data[0] == 3)) {
        if (!from_be(data + 1, B, &x) || cmp_n(x, C.p.m, ML) >= 0) return false;
        to_mont(C.p, xm, x);
        curve_rhs(C, rhs, xm);
        mod_pow(C.p, ym, rhs, C.sqrt_e);         // the square root if rhs is a square
        mont_mul(C.p, t, ym, ym);
        if (cmp_n(t, rhs, ML) != 0) return false;
        from_mont(C.p, y, ym);
        if ((y[0] & 1u) != (data[0] & 1u)) {
            if (is_zero(y)) return false;
            sub_n(y, C.p.m, y, ML);
        }
    } else if (len == 1 + 2 * B && data[0] == 4) {
        if (!from_be(data + 1, B, &x) || !from_be(data + 1 + B, B, &y)) return false;
        if (cmp_n(x, C.p.m, ML) >= 0 || cmp_n(y, C.p.m, ML) >= 0) return false;
        to_mont(C.p, xm, x);
        to_mont(C.p, ym, y);
        curve_rhs(C, rhs, xm);
        mont_mul(C.p, t, ym, ym);
        if (cmp_n(t, rhs, ML) != 0) return false;
    } else {
        return false;                            // includes 0x00 (infinity) and wrong lengths
    }
    out->x = x;
    out->y = y;
    out->valid = true;
    return true;
}

bool ecdsa_verify_digest(const EcPublicKey& pk, const uint8_t* digest, size_t dlen,
                         const uint8_t* r, size_t rlen, const uint8_t* s, size_t slen) {
    if (!pk.valid) return false;
    const CurveDef& C = curve_def(pk.curve);
    Limbs rr, ss, e;
    if (!from_be(r, rlen, &rr) || !from_be(s, slen, &ss)) return false;
    const size_t nbits = static_cast<size_t>(C.n.bits);
    const size_t take = dlen < (nbits + 7) / 8 ? dlen : (nbits + 7) / 8;   // leftmost bytes
    from_be(digest, take, &e);
    const size_t extra = 8 * take > nbits ? 8 * take - nbits : 0;        // < 8 bits
    if (extra)
        for (int i = 0; i < ML; i++)
            e[i] = (e[i] >> extra) | (i + 1 < ML ? e[i + 1] << (32 - extra) : 0);
    return verify_core(pk, e, rr, ss);
}

bool ecdsa_verify(const EcPublicKey& pk, const uint8_t* msg, size_t n,
                  const uint8_t* r, size_t rlen, const uint8_t* s, size_t slen) {
    uint8_t d[64];
    if (pk.curve == Curve::P521) {
        sha512(msg, n, d);
        return ecdsa_verify_digest(pk, d, 64, r, rlen, s, slen);
    }
    sha256(msg, n, d);
    return ecdsa_verify_digest(pk, d, 32, r, rlen, s, slen);
}

// ---------------------------------------------------------------- self-test

bool crypto_selftest(std::string* why) {
    std::string bad;
    auto check = [&](bool ok, const char* name) {
        if (!ok) bad += bad.empty() ? name : std::string(", ") + name;
    };
    const uint8_t abc[3] = {'a', 'b', 'c'};
    uint8_t d[64];
    sha256(abc, 3, d);                           // FIPS 180-4 example (NIST CSRC SHA256.pdf)
    check(hexeq(d, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "SHA-256 abc");
    sha512(abc, 3, d);
    check(hexeq(d, 64, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a8"
                       "36ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"), "SHA-512 abc");
    sha3_256(abc, 3, d);                         // FIPS 202 example (NIST CSRC SHA3-256_Msg0/abc)
    check(hexeq(d, 32, "3a985da74fe225b2045c172d6bd390bd855f086e3e9d525b46bfe24511431532"), "SHA3-256 abc");
    sha3_256(abc, 0, d);
    check(hexeq(d, 32, "a7ffc6f8bf1ed76651c14756a061d662f580ff4de43b49fa82d80a4b80f8434a"), "SHA3-256 empty");
    {                                            // RFC 4231 test case 1
        uint8_t key[20];
        std::memset(key, 0x0b, sizeof key);
        const char* msg = "Hi There";
        hmac_sha256(key, 20, reinterpret_cast<const uint8_t*>(msg), 8, d);
        check(hexeq(d, 32, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"), "HMAC-SHA-256 RFC4231 TC1");
    }
    {                                            // FIPS 197 C.1 / C.3
        uint8_t key[32], pt[16], ct[16];
        for (int i = 0; i < 32; i++) key[i] = static_cast<uint8_t>(i);
        for (int i = 0; i < 16; i++) pt[i] = static_cast<uint8_t>(0x11 * i);
        Aes a;
        a.set_key(key, 16);
        a.encrypt(pt, ct);
        check(hexeq(ct, 16, "69c4e0d86a7b0430d8cdb78070b4c55a"), "AES-128 FIPS197 C.1");
        a.set_key(key, 32);
        a.encrypt(pt, ct);
        check(hexeq(ct, 16, "8ea2b7ca516745bfeafc49904b496089"), "AES-256 FIPS197 C.3");
    }
    {                                            // RFC 4493 4: example 2 (16 bytes)
        uint8_t key[16], m[16], mac[16];
        unhex("2b7e151628aed2a6abf7158809cf4f3c", key, 16);
        unhex("6bc1bee22e409f96e93d7e117393172a", m, 16);
        aes_cmac(key, 16, m, 16, mac);
        check(hexeq(mac, 16, "070a16b46b4d4144f79bdd9dd04a287c"), "AES-CMAC RFC4493 ex2");
        aes_cmac(key, 16, m, 0, mac);
        check(hexeq(mac, 16, "bb1d6929e95937287fa37d129b756746"), "AES-CMAC RFC4493 ex1");
    }
    for (Curve c : {Curve::P256, Curve::P521}) { // G on the curve, n G = O
        const CurveDef& C = curve_def(c);
        Limbs rhs, y2;
        curve_rhs(C, rhs, C.gx);
        mont_mul(C.p, y2, C.gy, C.gy);
        Jac G{C.gx, C.gy, C.p.one}, R{C.p.one, C.p.one, Limbs{}};
        for (int i = C.n.bits - 1; i >= 0; i--) {
            ec_dbl(C, R, R);
            if (bit_at(C.n.m, i)) ec_add(C, R, R, G);
        }
        check(cmp_n(rhs, y2, ML) == 0 && is_zero(R.Z), c == Curve::P256 ? "P-256 G" : "P-521 G");
    }
    {                                            // RFC 6979 A.2.5 / A.2.7, message "sample"
        struct V { Curve c; const char *ux, *uy, *r, *s; };
        const V vs[2] = {
            {Curve::P256, "60FED4BA255A9D31C961EB74C6356D68C049B8923B61FA6CE669622E60F29FB6",
             "7903FE1008B8BC99A41AE9E95628BC64F2F1B20C2D7E9F5177A3C294D4462299",
             "EFD48B2AACB6A8FD1140DD9CD45E81D69D2C877B56AAF991C34D0EA84EAF3716",
             "F7CB1C942D657C41D436C7A1B6E29F65F3E900DBB9AFF4064DC4AB2F843ACDA8"},
            {Curve::P521,
             "01894550D0785932E00EAA23B694F213F8C3121F86DC97A04E5A7167DB4E5BCD371123D46E45DB6B5D5370A7F20FB633155D38FFA16D2BD761DCAC474B9A2F5023A4",
             "00493101C962CD4D2FDDF782285E64584139C2F91B47F87FF82354D6630F746A28A0DB25741B5B34A828008B22ACC23F924FAAFBD4D33F81EA66956DFEAA2BFDFCF5",
             "00C328FAFCBD79DD77850370C46325D987CB525569FB63C5D3BC53950E6D4C5F174E25A1EE9017B5D450606ADD152B534931D7D4E8455CC91F9B15BF05EC36E377FA",
             "00617CCE7CF5064806C467F678D3B4080D6F1CC50AF26CA209417308281B68AF282623EAA63E5B5C0723D8B8C37FF0777B1A20F8CCB1DCCC43997F1EE0E44DA4A67A"},
        };
        const uint8_t msg[6] = {'s', 'a', 'm', 'p', 'l', 'e'};
        for (const V& v : vs) {
            uint8_t pt[1 + 2 * 66], r[66], s[66];
            const size_t B = curve_bytes(v.c);
            pt[0] = 4;
            unhex(v.ux, pt + 1, B);
            unhex(v.uy, pt + 1 + B, B);
            const size_t rl = unhex(v.r, r, sizeof r), sl = unhex(v.s, s, sizeof s);
            EcPublicKey pk;
            const bool dec = ec_decode_point(v.c, pt, 1 + 2 * B, &pk);
            const bool good = dec && ecdsa_verify(pk, msg, 6, r, rl, s, sl);
            s[sl - 1] ^= 1;
            const bool forged = dec && ecdsa_verify(pk, msg, 6, r, rl, s, sl);
            check(good && !forged, v.c == Curve::P256 ? "ECDSA P-256 RFC6979" : "ECDSA P-521 RFC6979");
        }
    }
    if (why) *why = bad.empty() ? "SHA-256, SHA-512, SHA3-256, HMAC, AES, CMAC, P-256, P-521" : "FAILED: " + bad;
    return bad.empty();
}

}  // namespace gnss::crypto
