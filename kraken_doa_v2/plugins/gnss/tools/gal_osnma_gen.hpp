#pragma once

// The TEST Galileo OSNMA chain for the generator (gen_gal.hpp) - SIGNING code, tools only
// (never linked into the plugin). A test ECDSA P-256 key pair + a 16-leaf Merkle tree, a
// DSM-KROOT (signed, RFC 6979 deterministic ECDSA) and a DSM-PKR, a TESLA key chain and the
// MACK sections (Tag0 + tags over the satellites' real I/NAV nav data, MACLT 34), assembled
// into the 40-bit OSNMA field of every E1-B page part. The plugin authenticates the whole
// scene with --opt osnma_root=<the printed test root>. Mirrors the research reference model
// .tmp/gnss_research/galileo_osnma (osnma_crypto.py / osnma_proto.py / osnma_gen.py).
//
// The bignum / point / Montgomery arithmetic is REUSED from crypto.cpp's verify side
// (gnss::crypto::crypto_impl, in this one translation unit) - only the deterministic signer
// (RFC 6979) and the scalar multiplication for the public key + k*G are added here. No
// signing code is in the plugin.
//
// Forgeries (--gal-osnma-forge): tag (a tag wrong), nav (nav data changed after tagging),
// key (a TESLA key not of the chain), kroot (a KROOT signed by a key not in the tree),
// replay (an earlier sub-frame's OSNMA replayed), strip (no OSNMA sent) - by every satellite,
// or with --spoofer by the spoofer's copies only (the genuine satellites send the real chain).

#include "../crypto.hpp"   // gnss::crypto::sha256 / hmac_sha256 / Curve + crypto_impl (already in this TU)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <numeric>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {
namespace gen_gal_impl {

using namespace gen;    // GenEnv, Sys, sys_time, ... (this is a re-opened namespace region)
using namespace gnss;   // inav::, Sys

namespace ci = gnss::crypto::crypto_impl;   // the verified verify-side arithmetic (task: may reuse)

// ---- bit helpers on 0/1 arrays (fec.hpp) ----
void put_bits(std::vector<uint8_t>& b, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; i--) b.push_back(static_cast<uint8_t>((v >> i) & 1));
}
void put_bytes_bits(std::vector<uint8_t>& b, const uint8_t* bytes, int nbits) {
    for (int i = 0; i < nbits; i++) b.push_back(static_cast<uint8_t>((bytes[i / 8] >> (7 - i % 8)) & 1));
}
// SHA-256 / HMAC of a bit vector (zero-padded on the right to whole bytes, [SIS] 6.1.1)
std::vector<uint8_t> pack_bits(const std::vector<uint8_t>& bits) {
    std::vector<uint8_t> out((bits.size() + 7) / 8, 0);
    for (size_t i = 0; i < bits.size(); i++)
        if (bits[i]) out[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8));
    return out;
}
std::array<uint8_t, 32> sha256v(const std::vector<uint8_t>& msg) {
    std::array<uint8_t, 32> d{};
    gnss::crypto::sha256(msg.data(), msg.size(), d.data());
    return d;
}

// ---- 256-bit big-endian helpers (RFC 6979 integers; the P-256 field / order are 256 bits) ----
using Be = std::array<uint8_t, 32>;
int be_cmp(const Be& a, const Be& b) {
    for (int i = 0; i < 32; i++)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
Be be_sub(const Be& a, const Be& b) {   // a - b (a >= b)
    Be r{};
    int br = 0;
    for (int i = 31; i >= 0; i--) {
        int v = a[i] - b[i] - br;
        br = v < 0;
        r[i] = static_cast<uint8_t>(v & 0xFF);
    }
    return r;
}
Be be_from_limbs(const ci::Limbs& l) {   // low 256 bits, big-endian
    Be r{};
    for (int i = 0; i < 32; i++) r[31 - i] = static_cast<uint8_t>(l[i / 4] >> (8 * (i % 4)));
    return r;
}
ci::Limbs limbs_from_be(const Be& b) {
    ci::Limbs r;
    ci::from_be(b.data(), 32, &r);
    return r;
}

// ---- P-256 signer (reusing ci:: for the group arithmetic) ----
struct P256 {
    const ci::CurveDef& C = ci::curve_def(gnss::crypto::Curve::P256);
    Be n;   // the group order, big-endian
    P256() { n = be_from_limbs(C.n.m); }

    // affine x of k*G (big-endian), and the y parity; k != 0
    void scalar_g(const Be& k, Be* x, int* yparity) const {
        ci::Jac R{C.p.one, C.p.one, ci::Limbs{}};   // infinity
        const ci::Jac G{C.gx, C.gy, C.p.one};
        const ci::Limbs kl = limbs_from_be(k);
        for (int i = ci::bitlen(kl) - 1; i >= 0; i--) {
            ci::ec_dbl(C, R, R);
            if (ci::bit_at(kl, i)) ci::ec_add(C, R, R, G);
        }
        ci::Limbs zi, zi2, xa, ya;
        ci::mod_inv(C.p, zi, R.Z);
        ci::mont_mul(C.p, zi2, zi, zi);
        ci::mont_mul(C.p, xa, R.X, zi2);
        ci::from_mont(C.p, xa, xa);
        *x = be_from_limbs(xa);
        if (yparity) {
            ci::Limbs zi3;
            ci::mont_mul(C.p, zi3, zi2, zi);
            ci::mont_mul(C.p, ya, R.Y, zi3);
            ci::from_mont(C.p, ya, ya);
            *yparity = ya[0] & 1;
        }
    }
    // r, s mod n of a plain hash e (big-endian, already < 2^256); RFC 6979 deterministic k
    void sign(const Be& d, const std::array<uint8_t, 32>& hash, Be* r_out, Be* s_out) const {
        Be e = hash;
        if (be_cmp(e, n) >= 0) e = be_sub(e, n);   // e < 2^256 < 2n
        // RFC 6979 3.2 (qlen = hlen = 256)
        auto hmac = [](const Be& key, const std::vector<uint8_t>& msg) {
            std::array<uint8_t, 32> o{};
            gnss::crypto::hmac_sha256(key.data(), 32, msg.data(), msg.size(), o.data());
            return o;
        };
        Be ed = e;   // bits2octets(h1) = int(h1) mod n (h1 = hash)
        if (be_cmp(ed, n) >= 0) ed = be_sub(ed, n);
        Be V{}, K{};
        V.fill(0x01);
        K.fill(0x00);
        auto step = [&](uint8_t sep) {
            std::vector<uint8_t> m(V.begin(), V.end());
            m.push_back(sep);
            m.insert(m.end(), d.begin(), d.end());
            m.insert(m.end(), ed.begin(), ed.end());
            K = hmac(K, m);
            V = hmac(K, std::vector<uint8_t>(V.begin(), V.end()));
        };
        step(0x00);
        step(0x01);
        for (int guard = 0; guard < 64; guard++) {
            V = hmac(K, std::vector<uint8_t>(V.begin(), V.end()));
            Be k = V;
            if (be_cmp(k, n) >= 0 || be_cmp(k, Be{}) == 0) {
                std::vector<uint8_t> m(V.begin(), V.end());
                m.push_back(0x00);
                K = hmac(K, m);
                continue;
            }
            Be rx;
            scalar_g(k, &rx, nullptr);
            Be r = rx;
            if (be_cmp(r, n) >= 0) r = be_sub(r, n);
            if (be_cmp(r, Be{}) == 0) {
                std::vector<uint8_t> m(V.begin(), V.end());
                m.push_back(0x00);
                K = hmac(K, m);
                continue;
            }
            // s = k^-1 (e + r d) mod n (Montgomery mod n)
            ci::Limbs rm, dm, em, km, prod, sum, kinv, sm;
            ci::to_mont(C.n, rm, limbs_from_be(r));
            ci::to_mont(C.n, dm, limbs_from_be(d));
            ci::mont_mul(C.n, prod, rm, dm);
            ci::from_mont(C.n, prod, prod);
            ci::mod_add(C.n, sum, limbs_from_be(e), prod);
            ci::to_mont(C.n, km, limbs_from_be(k));
            ci::mod_inv(C.n, kinv, km);
            ci::to_mont(C.n, em, sum);
            ci::mont_mul(C.n, sm, kinv, em);
            ci::from_mont(C.n, sm, sm);
            Be s = be_from_limbs(sm);
            if (be_cmp(s, Be{}) == 0) {
                std::vector<uint8_t> m(V.begin(), V.end());
                m.push_back(0x00);
                K = hmac(K, m);
                continue;
            }
            *r_out = r;
            *s_out = s;
            return;
        }
    }
    // the compressed public key (33 bytes) of private key d
    std::array<uint8_t, 33> pub_compressed(const Be& d) const {
        Be x;
        int par;
        scalar_g(d, &x, &par);
        std::array<uint8_t, 33> out{};
        out[0] = static_cast<uint8_t>(2 | par);
        std::memcpy(out.data() + 1, x.data(), 32);
        return out;
    }
    // d mod (n-1) + 1, 1 <= d < n (the deterministic test keys)
    Be key_from_seed(const std::array<uint8_t, 32>& h) const {
        Be v = h;
        Be nm1 = be_sub(n, [] { Be one{}; one[31] = 1; return one; }());
        if (be_cmp(v, nm1) >= 0) v = be_sub(v, nm1);   // v < 2^256 < 2(n-1)
        // + 1
        int carry = 1;
        for (int i = 31; i >= 0 && carry; i--) {
            int s = v[i] + carry;
            v[i] = static_cast<uint8_t>(s & 0xFF);
            carry = s >> 8;
        }
        return v;
    }
};

// ---- OSNMA tables / layout (osnma_proto.py) ----
constexpr int LK = 128, LT = 40, NT = 6, MACLT_ID = 34;
// GST as 32-bit WN(12 mod 4096) || TOW(20)
void gst32(std::vector<uint8_t>& b, int64_t gst) {
    put_bits(b, static_cast<uint64_t>((gst / 604800) % 4096), 12);
    put_bits(b, static_cast<uint64_t>(gst % 604800), 20);
}
std::vector<uint8_t> tesla_F(const std::vector<uint8_t>& key_bits, int64_t gst_of_result, const std::vector<uint8_t>& alpha) {
    std::vector<uint8_t> m = key_bits;   // K_{I+1} (128 bits) || GST_SF,I (32) || alpha (48)
    gst32(m, gst_of_result);
    m.insert(m.end(), alpha.begin(), alpha.end());
    const auto d = sha256v(pack_bits(m));   // SHA-256 of the PACKED 26 bytes ([SIS] Eq. 17-18), as the plugin hashes
    std::vector<uint8_t> out;
    put_bytes_bits(out, d.data(), LK);
    return out;
}
std::vector<uint8_t> hmac_trunc(const std::vector<uint8_t>& key_bits, const std::vector<uint8_t>& msg_bits, int lt) {
    const auto k = pack_bits(key_bits), m = pack_bits(msg_bits);
    std::array<uint8_t, 32> o{};
    gnss::crypto::hmac_sha256(k.data(), k.size(), m.data(), m.size(), o.data());
    std::vector<uint8_t> out;
    put_bytes_bits(out, o.data(), lt);
    return out;
}

// the NMA header bits (nmas, cid 0, cpks 1 nominal, reserved 0)
std::vector<uint8_t> nma_header_bits();

// the MACLT 34 slot sequence for a sub-frame (two MACK messages per GST minute)
struct Slot {
    int adkd;
    char kind;   // 'S' own, 'E' cross, 'F' FLX
};
const std::vector<Slot>& maclt34(int64_t gst_sf) {
    static const std::vector<Slot> s1 = {{0, 'S'}, {0, 'F'}, {4, 'S'}, {0, 'F'}, {12, 'S'}, {0, 'E'}};
    static const std::vector<Slot> s2 = {{0, 'S'}, {0, 'F'}, {0, 'E'}, {12, 'S'}, {0, 'E'}, {12, 'E'}};
    return gst_sf % 60 == 0 ? s1 : s2;
}

// ---- navdata of a satellite's message (osnma_proto ADKD fields), constant over the scene ----
struct Nav {
    std::vector<uint8_t> adkd0;   // 549 bits (words 1-5)
    std::vector<uint8_t> adkd4;   // 141 bits (words 6, 10)
};
void append_range(std::vector<uint8_t>& out, const uint8_t w[128], int a, int b) {
    for (int i = a; i < b; i++) out.push_back(w[i]);
}
Nav make_nav(const inav::Message& m) {
    uint8_t w1[128], w2[128], w3[128], w4[128], w5[128], w6[128], w10[128];
    inav::encode_word(1, m, 0, 0, 0, w1);
    inav::encode_word(2, m, 0, 0, 0, w2);
    inav::encode_word(3, m, 0, 0, 0, w3);
    inav::encode_word(4, m, 0, 0, 0, w4);
    inav::encode_word(5, m, 0, 0, 0, w5);
    inav::encode_word(6, m, 0, 0, 0, w6);
    inav::encode_word(10, m, 0, 0, 0, w10);
    Nav n;
    append_range(n.adkd0, w1, 6, 126);
    append_range(n.adkd0, w2, 6, 126);
    append_range(n.adkd0, w3, 6, 128);
    append_range(n.adkd0, w4, 6, 126);
    append_range(n.adkd0, w5, 6, 73);
    append_range(n.adkd4, w6, 6, 105);
    append_range(n.adkd4, w10, 86, 128);
    return n;
}

// ---- the chain / trust material + the per-page field ----
struct Osn {
    bool active = false;
    std::string forge;            // "" or tag/nav/key/kroot/replay/strip
    bool spoofer_only = false;    // --spoofer: the forge is the spoofer's copies' alone
    int64_t gst0 = 0;             // chain GST0 (a whole hour <= scene start)
    int nmas = 2;                 // Operational (2); Test = 1
    std::vector<uint8_t> alpha;   // 48 bits
    std::map<int64_t, std::vector<uint8_t>> chain;   // index -> 128-bit key
    std::vector<uint8_t> dsm_kroot, dsm_pkr;         // the assembled DSMs (bits)
    std::vector<uint8_t> dsm_kroot_forged;           // forge kroot: signed by a key not in the tree
    std::vector<int> svs;                            // the transmitting satellites (rank = index)
    std::map<int, Nav> nav;                          // per SVID
    std::string root_hex;
    std::array<uint8_t, 32> wrong_key{};             // a TESLA key not of the chain (forge key)
    int n_keys = 0;
};
Osn g_osn;

// does the forge mode apply to this signal (the spoofer's copy or a genuine satellite)?
bool forging(bool spoofed) { return g_osn.active && !g_osn.forge.empty() && (!g_osn.spoofer_only || spoofed); }

int key_index(int64_t gst_sf) { return static_cast<int>((gst_sf - g_osn.gst0) / 30) + 1; }
const std::vector<uint8_t>& chain_key(int64_t gst_sf) {
    const int i = key_index(gst_sf);
    auto it = g_osn.chain.find(i);
    static std::vector<uint8_t> zero(LK, 0);
    return it == g_osn.chain.end() ? zero : it->second;
}

// one satellite's HKROOT (120 bits) + MACK (480 bits) of sub-frame gst_sf
void build_fields(int64_t gst_sf, int sv, bool forged, std::vector<uint8_t>* hk, std::vector<uint8_t>* mk) {
    // the NMA header: nmas, cid 0, cpks 1 nominal, reserved 0
    std::vector<uint8_t> nma;
    put_bits(nma, static_cast<uint64_t>(g_osn.nmas), 2);
    put_bits(nma, 0, 2);
    put_bits(nma, 1, 3);
    put_bits(nma, 0, 1);
    // HKROOT: one DSM block per satellite per sub-frame. DSM-KROOT (ID 0, 8 blocks) and DSM-PKR
    // (ID 12, 13 blocks) share ONE cycle of nbk + nbp slots so BOTH assemble in parallel - the
    // KROOT needs the PKR's public key to verify, so sending all KROOT blocks before any PKR one
    // (a per-sub-frame split) would delay authentication by ~4 min. Slot = (subframe * nsat + rank)
    // mod cycle: with N satellites every sub-frame delivers N distinct blocks, all of both DSMs in
    // ceil(cycle / N) sub-frames (~90 s with 8 satellites).
    int rank = 0;
    for (size_t i = 0; i < g_osn.svs.size(); i++)
        if (g_osn.svs[i] == sv) rank = static_cast<int>(i);
    const int nbk = static_cast<int>(g_osn.dsm_kroot.size()) / 104, nbp = static_cast<int>(g_osn.dsm_pkr.size()) / 104;
    const int cycle = nbk + nbp;
    const int nsat = std::max(1, static_cast<int>(g_osn.svs.size()));
    // with nsat sharing a factor with the cycle (21: 3, 6, 7, 9, 12 ... satellites) the ranks rotate
    // each sub-frame: else a satellite the receiver doesn't track left the same blocks out every
    // time - 7 satellites, one not tracked: the DSMs never complete
    const int64_t kidx = (gst_sf - g_osn.gst0) / 30;
    const int r2 = std::gcd(nsat, cycle) > 1 ? static_cast<int>((rank + kidx) % nsat) : rank;
    const int slot = static_cast<int>((kidx * nsat + r2) % cycle);
    *hk = nma;
    if (slot < nbk) {
        put_bits(*hk, 0, 4);   // DSM ID 0 = DSM-KROOT
        put_bits(*hk, static_cast<uint64_t>(slot), 4);
        const std::vector<uint8_t>& kr = forged && g_osn.forge == "kroot" ? g_osn.dsm_kroot_forged : g_osn.dsm_kroot;
        hk->insert(hk->end(), kr.begin() + 104 * slot, kr.begin() + 104 * (slot + 1));
    } else {
        const int bid = slot - nbk;
        put_bits(*hk, 12, 4);   // DSM ID 12 = DSM-PKR
        put_bits(*hk, static_cast<uint64_t>(bid), 4);
        hk->insert(hk->end(), g_osn.dsm_pkr.begin() + 104 * bid, g_osn.dsm_pkr.begin() + 104 * (bid + 1));
    }
    // MACK: Tag0 + MACSEQ + COP0 + 5 x (tag + Tag-Info) + key + padding
    const auto& seq = maclt34(gst_sf);
    const std::vector<uint8_t>& k1 = chain_key(gst_sf + 30);
    const std::vector<uint8_t>& k11 = chain_key(gst_sf + 330);
    auto tag_msg = [&](int prnd, int prna, int ctr, const std::vector<uint8_t>& nav, bool tag0) {
        std::vector<uint8_t> m;
        if (!tag0) put_bits(m, static_cast<uint64_t>(prnd), 8);
        put_bits(m, static_cast<uint64_t>(prna), 8);
        gst32(m, gst_sf);
        put_bits(m, static_cast<uint64_t>(ctr), 8);
        put_bits(m, static_cast<uint64_t>(g_osn.nmas), 2);
        m.insert(m.end(), nav.begin(), nav.end());
        return m;
    };
    const Nav& na = g_osn.nav[sv];
    std::vector<uint8_t> mack;
    std::vector<uint8_t> tag0 = hmac_trunc(k1, tag_msg(0, sv, 1, na.adkd0, true), LT);
    // cross round-robin PRND
    size_t rr = static_cast<size_t>(((gst_sf - g_osn.gst0) / 30) % std::max<size_t>(1, g_osn.svs.size()));
    std::vector<std::vector<uint8_t>> flex;
    struct Info { std::vector<uint8_t> tag; int prnd, adkd, cop; };
    std::vector<Info> infos;
    for (size_t i = 1; i < seq.size(); i++) {
        const Slot& sl = seq[i];
        int prnd = sv, adkd = sl.adkd;   // 'S': own ADKD; 'E': the slot's cross ADKD (0 / 12); 'F': 0 (table)
        if (sl.kind == 'E' || sl.kind == 'F') {
            // a cross / flexible tag of another satellite (its ADKD 0 words, or ADKD 12 = slow MAC of them)
            int cand = sv;
            for (size_t t = 0; t < g_osn.svs.size(); t++) {
                const int c = g_osn.svs[(rr + t) % g_osn.svs.size()];
                if (c != sv) {
                    cand = c;
                    break;
                }
            }
            rr++;
            prnd = cand;
        }
        const std::vector<uint8_t>& key = adkd == 12 ? k11 : k1;
        const Nav& nd = g_osn.nav.count(prnd) ? g_osn.nav[prnd] : na;
        const std::vector<uint8_t>& nav = adkd == 4 ? nd.adkd4 : nd.adkd0;
        std::vector<uint8_t> tag = hmac_trunc(key, tag_msg(prnd, sv, static_cast<int>(i) + 1, nav, false), LT);
        const int cop = 1;   // the data is constant over the scene: the previous sub-frame's data
        infos.push_back({tag, prnd, adkd, cop});
        if (sl.kind == 'F') {
            std::vector<uint8_t> fi;
            put_bits(fi, static_cast<uint64_t>(prnd), 8);
            put_bits(fi, static_cast<uint64_t>(adkd), 4);
            put_bits(fi, static_cast<uint64_t>(cop), 4);
            flex.push_back(fi);
        }
    }
    // MACSEQ over the FLX tag-infos
    std::vector<uint8_t> msg_ms;
    put_bits(msg_ms, static_cast<uint64_t>(sv), 8);
    gst32(msg_ms, gst_sf);
    for (const auto& f : flex) msg_ms.insert(msg_ms.end(), f.begin(), f.end());
    std::vector<uint8_t> macseq = hmac_trunc(k1, msg_ms, 12);
    // forge: a wrong Tag0
    if (forged && g_osn.forge == "tag") tag0[0] ^= 1;
    mack.insert(mack.end(), tag0.begin(), tag0.end());
    mack.insert(mack.end(), macseq.begin(), macseq.end());
    put_bits(mack, 1, 4);   // COP0
    for (const Info& in : infos) {
        mack.insert(mack.end(), in.tag.begin(), in.tag.end());
        put_bits(mack, static_cast<uint64_t>(in.prnd), 8);
        put_bits(mack, static_cast<uint64_t>(in.adkd), 4);
        put_bits(mack, static_cast<uint64_t>(in.cop), 4);
    }
    // the TESLA key of this sub-frame (forge key: a key not of the chain)
    std::vector<uint8_t> key_field;
    if (forged && g_osn.forge == "key") put_bytes_bits(key_field, g_osn.wrong_key.data(), LK);
    else key_field = chain_key(gst_sf);
    mack.insert(mack.end(), key_field.begin(), key_field.end());
    while (mack.size() < 480) mack.push_back(0);
    *mk = mack;
}

std::map<std::tuple<int64_t, int, bool>, std::pair<std::vector<uint8_t>, std::vector<uint8_t>>> g_field_cache;

void osnma_field(int64_t gst_sf, int sv, int j, bool spoofed, uint8_t out40[40]) {
    std::memset(out40, 0, 40);
    const bool f = forging(spoofed);
    if (!g_osn.active || (f && g_osn.forge == "strip")) return;
    int64_t src = gst_sf;
    if (f && g_osn.forge == "replay") src = gst_sf - 30;   // an earlier sub-frame's OSNMA replayed
    if (src < g_osn.gst0) return;
    const auto key = std::make_tuple(src, sv, f);
    auto it = g_field_cache.find(key);
    if (it == g_field_cache.end()) {
        std::vector<uint8_t> hk, mk;
        build_fields(src, sv, f, &hk, &mk);
        if (g_field_cache.size() > 4096) g_field_cache.clear();
        it = g_field_cache.emplace(key, std::make_pair(hk, mk)).first;
    }
    const std::vector<uint8_t>& hk = it->second.first;
    const std::vector<uint8_t>& mk = it->second.second;
    for (int i = 0; i < 8; i++) out40[i] = hk[static_cast<size_t>(8 * j + i)];
    for (int i = 0; i < 32; i++) out40[8 + i] = mk[static_cast<size_t>(32 * j + i)];
}

bool osnma_active() { return g_osn.active; }

void osnma_nav_forge(int sv, bool spoofed, inav::Message* m) {
    if (forging(spoofed) && g_osn.forge == "nav" && !g_osn.svs.empty() && sv == g_osn.svs[0])
        m->eph.crs += 2.0;   // change Crs on one satellite after its tags were made over the genuine value
}

void osnma_build(const GenEnv& env, const std::vector<int>& svs, const std::map<int, inav::Message>& msgs) {
    g_osn = Osn{};
    g_osn.active = true;
    g_osn.forge = env.opt_s("--gal-osnma-forge", "");
    g_osn.spoofer_only = env.opt_f("--spoofer");
    g_osn.nmas = 2;
    g_osn.svs = svs;
    for (const auto& [sv, m] : msgs) g_osn.nav[sv] = make_nav(m);
    int gw;
    double sow;
    sys_time(Sys::GAL, env.week, env.tow0, env.leap(), &gw, &sow);
    g_osn.gst0 = static_cast<int64_t>(std::floor(sow / 3600.0) * 3600.0) + static_cast<int64_t>(gw) * 604800;
    // alpha (48 bits) from a fixed seed
    const auto ah = sha256v([] {
        std::vector<uint8_t> b;
        for (char c : std::string("KrakenSDR OSNMA TEST alpha")) b.push_back(static_cast<uint8_t>(c));
        return b;
    }());
    put_bytes_bits(g_osn.alpha, ah.data(), 48);
    // the TESLA chain: K_N random, K_i = F(K_{i+1}); K_i transmitted in sub-frame gst0 + 30(i-1)
    const int64_t end = g_osn.gst0 + static_cast<int64_t>(sow - std::floor(sow / 3600.0) * 3600.0) +
                        static_cast<int64_t>(env.seconds) + 360;
    g_osn.n_keys = static_cast<int>((end - g_osn.gst0) / 30) + 14;
    std::vector<uint8_t> kN;
    const auto nh = sha256v([] {
        std::vector<uint8_t> b;
        for (char c : std::string("KrakenSDR OSNMA TEST chain seed")) b.push_back(static_cast<uint8_t>(c));
        return b;
    }());
    put_bytes_bits(kN, nh.data(), LK);
    g_osn.chain[g_osn.n_keys] = kN;
    for (int i = g_osn.n_keys - 1; i >= 0; i--)
        g_osn.chain[i] = tesla_F(g_osn.chain[i + 1], g_osn.gst0 + 30 * (i - 1), g_osn.alpha);
    g_osn.wrong_key = nh;   // a key not of the chain (forge key)
    g_osn.wrong_key[0] ^= 0xFF;

    // ---- the test trust material: 16 P-256 keys, a Merkle tree, DSM-PKR (leaf 0), DSM-KROOT ----
    P256 ec;
    std::array<Be, 16> d;
    std::array<std::array<uint8_t, 33>, 16> pub;
    for (int i = 0; i < 16; i++) {
        std::vector<uint8_t> seed;
        for (char c : std::string("KrakenSDR OSNMA TEST KEY")) seed.push_back(static_cast<uint8_t>(c));
        seed.push_back(static_cast<uint8_t>(i));
        d[i] = ec.key_from_seed(sha256v(seed));
        pub[i] = ec.pub_compressed(d[i]);
    }
    // leaves 0..14: NPKT 1 (P-256) || NPKID i+1 || compressed point; leaf 15: OAM (NPKT 4)
    auto leaf_bytes = [&](int i) {
        std::vector<uint8_t> b;
        if (i < 15) {
            put_bits(b, 1, 4);
            put_bits(b, static_cast<uint64_t>(i + 1), 4);
            put_bytes_bits(b, pub[i].data(), 264);
        } else {
            // 312 bits of OAM: SHA-256("OAM") then zeros (it read 7 bytes past the 32-byte hash:
            // stack garbage in leaf 15 made the test root differ from scene to scene)
            put_bits(b, 4, 4);
            put_bits(b, 0, 4);
            const auto oh = sha256v({'O', 'A', 'M'});
            std::array<uint8_t, 39> oam{};
            std::memcpy(oam.data(), oh.data(), oh.size());
            put_bytes_bits(b, oam.data(), 312);
        }
        return pack_bits(b);
    };
    std::array<std::array<uint8_t, 32>, 16> level0;
    for (int i = 0; i < 16; i++) {
        const auto lb = leaf_bytes(i);
        gnss::crypto::sha256(lb.data(), lb.size(), level0[static_cast<size_t>(i)].data());
    }
    std::vector<std::vector<std::array<uint8_t, 32>>> tree;
    tree.push_back(std::vector<std::array<uint8_t, 32>>(level0.begin(), level0.end()));
    for (int lvl = 0; lvl < 4; lvl++) {
        std::vector<std::array<uint8_t, 32>> up;
        const auto& prev = tree.back();
        for (size_t i = 0; i < prev.size(); i += 2) {
            uint8_t cat[64];
            std::memcpy(cat, prev[i].data(), 32);
            std::memcpy(cat + 32, prev[i + 1].data(), 32);
            std::array<uint8_t, 32> h{};
            gnss::crypto::sha256(cat, 64, h.data());
            up.push_back(h);
        }
        tree.push_back(up);
    }
    const std::array<uint8_t, 32>& root = tree[4][0];
    char hx[65];
    for (int i = 0; i < 32; i++) snprintf(hx + 2 * i, 3, "%02X", root[static_cast<size_t>(i)]);
    g_osn.root_hex = hx;

    // DSM-PKR of PKID 1 (leaf 0): NBDP 7 (13 blocks), MID 0, ITN (4 siblings), NPKT 1, NPKID 1, NPK, PDP
    const int mid = 0, pkid = 1;
    {
        std::vector<uint8_t> b;
        put_bits(b, 7, 4);   // NBDP 7 -> 13 blocks
        put_bits(b, static_cast<uint64_t>(mid), 4);
        for (int lvl = 0; lvl < 4; lvl++) {
            const int sib = (mid >> lvl) ^ 1;
            put_bytes_bits(b, tree[static_cast<size_t>(lvl)][static_cast<size_t>(sib)].data(), 256);
        }
        put_bits(b, 1, 4);   // NPKT 1 = P-256
        put_bits(b, static_cast<uint64_t>(pkid), 4);
        put_bytes_bits(b, pub[0].data(), 264);
        // PDP = trunc(l_PDP, SHA-256(root || leaf)), l_PDP = 13*104 - 1040 - 264 = 48
        std::vector<uint8_t> rl(root.begin(), root.end());
        const auto lb = leaf_bytes(0);
        rl.insert(rl.end(), lb.begin(), lb.end());
        const auto pdp = sha256v(rl);
        put_bytes_bits(b, pdp.data(), 13 * 104 - 1040 - 264);
        g_osn.dsm_pkr = b;
    }
    // DSM-KROOT: NBDK 2 (8 blocks), PKID 1, CIDKR 0, HF 0, MF 0, KS 4 (128), TS 9 (40), MACLT 34,
    // WNK/TOWHK of GST0, alpha, KROOT = K_0, DS = ECDSA(M), PDK
    {
        std::vector<uint8_t> body;   // CIDKR .. KROOT (signed after the NMA header)
        put_bits(body, 0, 2);        // CIDKR
        put_bits(body, 0, 2);        // Reserved1
        put_bits(body, 0, 2);        // HF = SHA-256
        put_bits(body, 0, 2);        // MF = HMAC-SHA-256
        put_bits(body, 4, 4);        // KS = 128
        put_bits(body, 9, 4);        // TS = 40
        put_bits(body, static_cast<uint64_t>(MACLT_ID), 8);
        put_bits(body, 0, 4);        // Reserved2
        put_bits(body, static_cast<uint64_t>((g_osn.gst0 / 604800) % 4096), 12);   // WNK
        put_bits(body, static_cast<uint64_t>((g_osn.gst0 % 604800) / 3600), 8);    // TOWHK (hours)
        body.insert(body.end(), g_osn.alpha.begin(), g_osn.alpha.end());
        body.insert(body.end(), g_osn.chain[0].begin(), g_osn.chain[0].end());     // KROOT = K_0
        std::vector<uint8_t> msg = nma_header_bits();
        msg.insert(msg.end(), body.begin(), body.end());
        const auto M = pack_bits(msg);
        std::array<uint8_t, 32> mh{};
        gnss::crypto::sha256(M.data(), M.size(), mh.data());
        // signed with leaf 0's key (PKID 1); forge kroot: with a key NOT at leaf 0 - the signature won't verify
        auto kroot = [&](const Be& dsign) {
            Be r, s;
            ec.sign(dsign, mh, &r, &s);
            std::vector<uint8_t> b;
            put_bits(b, 2, 4);   // NBDK 2 -> 8 blocks
            put_bits(b, static_cast<uint64_t>(pkid), 4);
            b.insert(b.end(), body.begin(), body.end());
            put_bytes_bits(b, r.data(), 256);
            put_bytes_bits(b, s.data(), 256);
            // PDK = trunc(l_PDK, SHA-256(M || DS)), l_PDK = 8*104 - 104 - 128 - 512 = 88
            std::vector<uint8_t> mds = msg;
            put_bytes_bits(mds, r.data(), 256);
            put_bytes_bits(mds, s.data(), 256);
            const auto pdk = sha256v(mds);
            put_bytes_bits(b, pdk.data(), 8 * 104 - 104 - LK - 512);
            return b;
        };
        g_osn.dsm_kroot = kroot(d[0]);
        if (g_osn.forge == "kroot") g_osn.dsm_kroot_forged = kroot(d[5]);
    }
    g_field_cache.clear();
    fprintf(stderr, "Galileo OSNMA: test Merkle root %s (use --opt osnma_root=%s)%s%s\n", g_osn.root_hex.c_str(),
            g_osn.root_hex.c_str(), g_osn.forge.empty() ? "" : (" FORGE=" + g_osn.forge).c_str(),
            g_osn.forge.empty() ? "" : g_osn.spoofer_only ? " (the spoofer's copies)" : " (every satellite)");
}

// the NMA header bits (nmas, cid 0, cpks 1) - used by the KROOT signed message
std::vector<uint8_t> nma_header_bits() {
    std::vector<uint8_t> nma;
    put_bits(nma, static_cast<uint64_t>(g_osn.nmas), 2);
    put_bits(nma, 0, 2);
    put_bits(nma, 1, 3);
    put_bits(nma, 0, 1);
    return nma;
}

}  // namespace gen_gal_impl
}  // namespace
