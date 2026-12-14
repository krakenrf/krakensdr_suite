// Cryptographic primitives for Galileo OSNMA (OSNMA SIS ICD 1.1 6.1, Receiver
// Guidelines 1.3 Table 1) - VERIFICATION ONLY: hashes, MACs, AES encryption and
// ECDSA signature verification. No signing and no secret keys are ever handled,
// so nothing here is constant-time; correctness is what matters.
// Written from the standards: FIPS 180-4 (SHA-256 / SHA-512), FIPS 202 (SHA3-256),
// FIPS 198-1 / RFC 2104 (HMAC), FIPS 197 (AES), NIST SP 800-38B / RFC 4493
// (CMAC), FIPS 186-4 6.4 + App. D.1.2.3 / D.1.2.5 (ECDSA P-256 / P-521),
// SEC 1 v2 2.3.3 / 2.3.4 (point encodings). Own 32-bit-limb Montgomery
// arithmetic, Jacobian coordinates; standard library only, no I/O.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace gnss::crypto {

// ---- hashes (streaming: update() any number of times, then final(); final()
// leaves the object reset for a new message)

class Sha256 {
public:
    static constexpr size_t DIGEST = 32;
    Sha256() { reset(); }
    void reset();
    void update(const uint8_t* d, size_t n);
    void final(uint8_t out[DIGEST]);
private:
    void block(const uint8_t* p);
    uint32_t h_[8];
    uint8_t buf_[64];
    uint64_t len_;
    size_t fill_;
};

class Sha512 {
public:
    static constexpr size_t DIGEST = 64;
    Sha512() { reset(); }
    void reset();
    void update(const uint8_t* d, size_t n);
    void final(uint8_t out[DIGEST]);
private:
    void block(const uint8_t* p);
    uint64_t h_[8];
    uint8_t buf_[128];
    uint64_t len_;          // bytes; messages here are far below 2^61 bytes
    size_t fill_;
};

class Sha3_256 {            // Keccak-f[1600], rate 1088 bits, domain bits 01 (FIPS 202 6.1)
public:
    static constexpr size_t DIGEST = 32;
    Sha3_256() { reset(); }
    void reset();
    void update(const uint8_t* d, size_t n);
    void final(uint8_t out[DIGEST]);
private:
    uint64_t s_[25];
    size_t fill_;           // bytes absorbed into the current block
};

void sha256(const uint8_t* d, size_t n, uint8_t out[32]);
void sha512(const uint8_t* d, size_t n, uint8_t out[64]);
void sha3_256(const uint8_t* d, size_t n, uint8_t out[32]);

// HMAC-SHA-256 (FIPS 198-1), full 32-byte output (OSNMA truncates: MF = 0)
void hmac_sha256(const uint8_t* key, size_t klen, const uint8_t* msg, size_t n, uint8_t out[32]);

// ---- AES (FIPS 197), encryption only

class Aes {
public:
    bool set_key(const uint8_t* key, size_t len);   // 16 / 24 / 32 bytes; false otherwise
    bool ready() const { return nr_ != 0; }
    void encrypt(const uint8_t in[16], uint8_t out[16]) const;   // in == out allowed
private:
    uint8_t rk_[240] = {};  // round keys, 16 bytes per round
    int nr_ = 0;            // 10 / 12 / 14 rounds
};

// AES-CMAC (SP 800-38B, RFC 4493), full 16-byte output (OSNMA truncates: MF = 1).
// False for a key that is not 16 / 24 / 32 bytes.
bool aes_cmac(const uint8_t* key, size_t klen, const uint8_t* msg, size_t n, uint8_t out[16]);

// ---- ECDSA verification on NIST P-256 and P-521 (short Weierstrass, a = -3)

enum class Curve { P256, P521 };
constexpr int EC_LIMBS = 17;                 // 17 x 32 bits >= 521
size_t curve_bytes(Curve c);                 // one coordinate / scalar in SEC 1: 32 or 66 bytes
size_t curve_bits(Curve c);                  // bit length of the group order n: 256 or 521

struct EcPublicKey {
    Curve curve = Curve::P256;
    bool valid = false;                      // set only by ec_decode_point
    std::array<uint32_t, EC_LIMBS> x{}, y{}; // affine, little-endian limbs, < p
};

// SEC 1 octet string -> point: 0x02 / 0x03 || x (compressed, the OSNMA DSM-PKR form,
// [SIS] 3.2.2.6) or 0x04 || x || y, each coordinate curve_bytes() long. The point is
// checked: coordinates < p, on the curve (cofactor 1: on the curve = in the group),
// not the point at infinity. False (and out->valid = false) otherwise.
bool ec_decode_point(Curve c, const uint8_t* data, size_t len, EcPublicKey* out);

// FIPS 186-4 6.4.2 with the hash already computed: e = the leftmost bitlen(n) bits of
// the digest. r and s are big-endian unsigned integers of any length (leading zeros
// allowed, the value must be 1 .. n-1).
bool ecdsa_verify_digest(const EcPublicKey& pk, const uint8_t* digest, size_t dlen,
                         const uint8_t* r, size_t rlen, const uint8_t* s, size_t slen);

// Message form with the OSNMA hash of the curve ([SIS] Table 5, [RG] Table 5):
// P-256 / SHA-256, P-521 / SHA-512.
bool ecdsa_verify(const EcPublicKey& pk, const uint8_t* msg, size_t n,
                  const uint8_t* r, size_t rlen, const uint8_t* s, size_t slen);

// Known-answer self-test (FIPS 180-4 / 202 / 197 examples, RFC 4231, RFC 4493,
// RFC 6979 A.2.5 / A.2.7 signatures, curve sanity): true if all pass, else *why says
// which failed. No I/O.
bool crypto_selftest(std::string* why);

}  // namespace gnss::crypto
