// Minimal AES-128 / AES-256 in CTR mode, written from the FIPS-197
// specification (key expansion 5.2, cipher 5.1) and SP 800-38A (CTR 6.5).
// Used ONLY to decrypt Meshtastic packets with the published default channel
// key (the public "AQ==" / 0x01 PSK, documented by the Meshtastic project)
// or with a channel key the user entered for a channel they are authorized
// on - never to guess, derive or attack a key. Clean-room, no third-party
// code. Tested against the FIPS-197 appendix C and SP 800-38A F.5.1 / F.5.5
// vectors.
#pragma once
#include <cstdint>
#include <cstring>

namespace lora_aes {

inline const uint8_t SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};

inline uint8_t xtime(uint8_t x) { return static_cast<uint8_t>((x << 1) ^ ((x >> 7) * 0x1b)); }

// AES-128 / AES-256 (FIPS-197): Nk = 4 / 8 key words, Nr = 10 / 14 rounds
struct Aes {
    uint8_t rk[240];   // (Nr + 1) round keys
    int nr = 10;

    // key_len 16 (AES-128) or 32 (AES-256); anything else: false, no key set
    bool set_key(const uint8_t* key, size_t key_len) {
        if (key_len != 16 && key_len != 32) return false;
        const int nk = static_cast<int>(key_len / 4);
        nr = nk + 6;
        const int words = 4 * (nr + 1);
        std::memcpy(rk, key, key_len);
        static const uint8_t rcon[10] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
        for (int w = nk; w < words; w++) {
            uint8_t t[4];
            std::memcpy(t, rk + 4 * (w - 1), 4);
            if (w % nk == 0) {   // RotWord, SubWord, Rcon
                const uint8_t tmp = t[0];
                t[0] = static_cast<uint8_t>(SBOX[t[1]] ^ rcon[w / nk - 1]);
                t[1] = SBOX[t[2]];
                t[2] = SBOX[t[3]];
                t[3] = SBOX[tmp];
            } else if (nk > 6 && w % nk == 4) {   // AES-256: SubWord only
                for (int j = 0; j < 4; j++) t[j] = SBOX[t[j]];
            }
            for (int j = 0; j < 4; j++) rk[4 * w + j] = static_cast<uint8_t>(rk[4 * (w - nk) + j] ^ t[j]);
        }
        return true;
    }

    void encrypt_block(uint8_t s[16]) const {
        for (int i = 0; i < 16; i++) s[i] ^= rk[i];
        for (int round = 1; round <= nr; round++) {
            for (int i = 0; i < 16; i++) s[i] = SBOX[s[i]];
            // ShiftRows
            uint8_t t;
            t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
            t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
            t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
            if (round < nr) {   // MixColumns
                for (int c = 0; c < 16; c += 4) {
                    const uint8_t a0 = s[c], a1 = s[c + 1], a2 = s[c + 2], a3 = s[c + 3];
                    const uint8_t x = a0 ^ a1 ^ a2 ^ a3;
                    s[c]     ^= static_cast<uint8_t>(x ^ xtime(a0 ^ a1));
                    s[c + 1] ^= static_cast<uint8_t>(x ^ xtime(a1 ^ a2));
                    s[c + 2] ^= static_cast<uint8_t>(x ^ xtime(a2 ^ a3));
                    s[c + 3] ^= static_cast<uint8_t>(x ^ xtime(a3 ^ a0));
                }
            }
            for (int i = 0; i < 16; i++) s[i] ^= rk[round * 16 + i];
        }
    }

    // the round keys are key material: cleared when done
    ~Aes() {
        volatile uint8_t* p = rk;
        for (size_t i = 0; i < sizeof rk; i++) p[i] = 0;
    }
};

// AES-CTR (128 or 256 by key_len): XOR data with the keystream of successive
// counter blocks. nonce is the initial 16-byte counter (big-endian-incremented last 4 bytes
// per Meshtastic: bytes 12..15 are the block counter). false (data
// untouched) for a key that is not 16 / 32 bytes.
inline bool ctr_xor(const uint8_t* key, size_t key_len, const uint8_t nonce[16], uint8_t* data, size_t n) {
    Aes a;
    if (!a.set_key(key, key_len)) return false;
    uint8_t ctr[16], ks[16];
    std::memcpy(ctr, nonce, 16);
    for (size_t off = 0; off < n; off += 16) {
        std::memcpy(ks, ctr, 16);
        a.encrypt_block(ks);
        const size_t m = (n - off < 16) ? (n - off) : 16;
        for (size_t i = 0; i < m; i++) data[off + i] ^= ks[i];
        // increment the block counter: bytes 12..15 as a BIG-endian 32-bit
        // number (Meshtastic's CTR<AES128> with setCounterSize(4), = standard
        // CTR). It was little-endian (byte 12 first) here and in the
        // generator - only the first 16 bytes of a payload decrypted; found
        // on real packets from Meshtastic's public MQTT (2026-10-16)
        for (int i = 15; i >= 12; i--) { if (++ctr[i]) break; }
    }
    volatile uint8_t* p = ks;
    for (int i = 0; i < 16; i++) p[i] = 0;
    return true;
}
inline void ctr_xor(const uint8_t key[16], uint8_t nonce[16], uint8_t* data, size_t n) { ctr_xor(key, 16, nonce, data, n); }

}  // namespace lora_aes
