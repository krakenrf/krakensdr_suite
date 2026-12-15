// Galileo OSNMA receiver - see osnma.hpp. Section numbers: [SIS] OSNMA SIS ICD 1.1,
// [RG] OSNMA Receiver Guidelines 1.3, [OS] Galileo OS SIS ICD 2.1, SPEC = the research
// spec (.tmp/gnss_research/galileo_osnma/SPEC.md). Processing order per sub-frame follows
// [RG] 4.1 / 5: header, DSM blocks -> DSM-PKR (5.1) / DSM-KROOT (5.2), TESLA keys (5.4),
// then tags: MACLT sequence (5.5.2), MACSEQ (5.5.3), key (5.5.4), tag (5.5.5), Lt_min (5.5.6).
//
// Robustness against one bad channel (a spoofed satellite, a relabelled copy): sub-frames
// close on the median time of the live satellites; DSM blocks are kept per distinct content
// with the satellites that sent each, the best-supported ones assembled (alternatives tried
// when that fails); DSM verdicts are cached per content AND signed header; a DSM-KROOT acts
// on the status only when it signs the broadcast header; a failed cross tag is booked to
// the satellite whose data it covers only when the MACK proved itself.

#include "osnma.hpp"

#include "crypto.hpp"

#include <algorithm>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <set>

namespace gnss::osnma {

// helpers in a named namespace: Engine::Impl holds their types, and a translation unit that
// #includes this file (the generator) must not see internal-linkage members (-Wsubobject-linkage)
namespace osnma_detail {

using Bytes32 = std::array<uint8_t, 32>;

// [SIS] Tables 3, 7, 10, 11, 6, 15
int nbdp_blocks(int v) { return v >= 7 && v <= 10 ? v + 6 : 0; }
int nbdk_blocks(int v) { return v >= 1 && v <= 8 ? v + 6 : 0; }
int ks_bits(int ks) {
    static constexpr int t[9] = {96, 104, 112, 120, 128, 160, 192, 224, 256};
    return ks >= 0 && ks < 9 ? t[ks] : 0;
}
int ts_bits(int ts) {
    static constexpr int t[5] = {20, 24, 28, 32, 40};
    return ts >= 5 && ts <= 9 ? t[ts - 5] : 0;
}
int npk_bits(int npkt) { return npkt == 1 ? 264 : npkt == 3 ? 536 : 0; }
int ds_bits(int npkt) { return npkt == 1 ? 512 : npkt == 3 ? 1056 : 0; }
crypto::Curve curve_of(int npkt) { return npkt == 3 ? crypto::Curve::P521 : crypto::Curve::P256; }
// a DSM is the fewest 104-bit blocks that hold it ([SIS] Eq. 1 / Eq. 5): the padding is < 104 bits
int nb_min(int bits) { return (bits + 103) / 104; }

const char* const NMAS_NAME[4] = {"reserved", "Test", "Operational", "Don't use"};
const char* const CPKS_NAME[8] = {"reserved", "Nominal", "EOC", "CREV", "NPK", "PKREV", "NMT", "AM"};

// MAC look-up table: Galileo OSNMA SIS ICD Issue 1.1, Annex C, Table 16
// (c) European Union 2023 - source acknowledged as the ICD's terms of use require.
struct MacltRow { int id; const char* s1; const char* s2; };
constexpr MacltRow MACLT_TABLE[] = {
    {27, "00S 00E 00E 00E 12S 00E", "00S 00E 00E 04S 12S 00E"},
    {28, "00S 00E 00E 00E 00S 00E 00E 12S 00E 00E", "00S 00E 00E 00S 00E 00E 04S 12S 00E 00E"},
    {31, "00S 00E 00E 12S 00E", "00S 00E 00E 12S 04S"},
    {33, "00S 00E 04S 00E 12S 00E", "00S 00E 00E 12S 00E 12E"},
    {34, "00S FLX 04S FLX 12S 00E", "00S FLX 00E 12S 00E 12E"},
    {35, "00S FLX 04S FLX 12S FLX", "00S FLX FLX 12S FLX FLX"},
    {36, "00S FLX 04S FLX 12S", "00S FLX 00E 12S 12E"},
    {37, "00S 00E 04S 00E 12S", "00S 00E 00E 12S 12E"},
    {38, "00S FLX 04S FLX 12S", "00S FLX FLX 12S FLX"},
    {39, "00S FLX 04S FLX", "00S FLX 00E 12S"},
    {40, "00S 00E 04S 12S", "00S 00E 00E 12E"},
    {41, "00S FLX 04S FLX", "00S FLX FLX 12S"},
};

struct Slot { int adkd = -1; bool self = false, flx = false; };
struct Maclt { int id = -1; bool two = true; std::vector<Slot> seq[2]; };

bool parse_slots(const std::string& s, std::vector<Slot>* out) {
    out->clear();
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && s[i] == ' ') i++;
        std::string tok;
        while (i < s.size() && s[i] != ' ') tok += s[i++];
        if (tok.empty()) break;
        Slot sl;
        if (tok == "FLX") {
            sl.flx = true;
        } else if (tok.size() == 3 && tok[0] >= '0' && tok[0] <= '9' && tok[1] >= '0' && tok[1] <= '9' &&
                   (tok[2] == 'S' || tok[2] == 'E')) {
            sl.adkd = (tok[0] - '0') * 10 + (tok[1] - '0');
            sl.self = tok[2] == 'S';
        } else {
            return false;
        }
        out->push_back(sl);
    }
    return !out->empty();
}

// [SIS] Annex B / Table 14 with [OS] Tables 40-49 (SPEC 6.6): (word type, first bit, end bit)
struct Field { int wt, a, b; };
constexpr Field ADKD0_FIELDS[5] = {{1, 6, 126}, {2, 6, 126}, {3, 6, 128}, {4, 6, 126}, {5, 6, 73}};   // 549 bits
constexpr Field ADKD4_FIELDS[2] = {{6, 6, 105}, {10, 86, 128}};                                         // 141 bits
constexpr int ADKD0_BITS = 549, ADKD4_BITS = 141;
int wt_slot(int wt) { return wt >= 1 && wt <= 6 ? wt - 1 : wt == 10 ? 6 : -1; }
int adkd_index(int adkd) { return adkd == 0 ? 0 : adkd == 4 ? 1 : 2; }

inline int64_t fdiv(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
inline int pop(uint64_t x) { return std::popcount(x); }
// insertion sort of a few indices (<= 8: DSM block contents, headers)
template <class Before> void small_sort(int* a, int n, Before before) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && before(a[j], a[j - 1]); j--) std::swap(a[j], a[j - 1]);
}

uint64_t getbits(const uint8_t* b, int pos, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = v << 1 | ((b[(pos + i) >> 3] >> (7 - ((pos + i) & 7))) & 1u);
    return v;
}
// first n bits of a and b equal
bool bits_eq(const uint8_t* a, const uint8_t* b, int n) {
    const int whole = n / 8;
    if (std::memcmp(a, b, whole) != 0) return false;
    const int rem = n % 8;
    if (!rem) return true;
    const uint8_t mask = static_cast<uint8_t>(0xFF << (8 - rem));
    return (a[whole] & mask) == (b[whole] & mask);
}
// a padding of l bits = the first l bits of the 32-byte hash h (an empty padding always matches)
bool pad_ok(const uint8_t* h, const uint8_t* p, int l) { return l == 0 || (l > 0 && l <= 256 && bits_eq(h, p, l)); }

struct BitW {
    uint8_t buf[96];
    int n = 0;
    BitW() { std::memset(buf, 0, sizeof buf); }
    void put(uint64_t v, int bits) {
        for (int i = bits - 1; i >= 0; i--, n++)
            if ((v >> i) & 1u) buf[n >> 3] |= static_cast<uint8_t>(0x80 >> (n & 7));
    }
    void put_range(const uint8_t* src, int pos, int len) {
        for (int i = 0; i < len; i++, n++)
            if ((src[(pos + i) >> 3] >> (7 - ((pos + i) & 7))) & 1u) buf[n >> 3] |= static_cast<uint8_t>(0x80 >> (n & 7));
    }
    void zeros(int len) { n += len; }
    size_t bytes() const { return static_cast<size_t>((n + 7) / 8); }   // right zero padding ([SIS] 6.1.2)
};

// GST as WN (12, mod 4096) || TOW (20) ([SIS] 6.4, [RG] 5.4.1)
uint32_t gst32(int64_t t) {
    return static_cast<uint32_t>(((t / GST_WEEK_S) % 4096) << 20 | (t % GST_WEEK_S));
}

void hash256(bool sha3, const uint8_t* d, size_t n, uint8_t out[32]) {
    if (sha3) crypto::sha3_256(d, n, out);
    else crypto::sha256(d, n, out);
}

// MAC by the MF field ([SIS] Table 9): 0 HMAC-SHA-256, 1 CMAC-AES; the key is the lK-bit TESLA key
bool mac(int mf, const uint8_t* key, int lk, const uint8_t* msg, size_t n, uint8_t out[32]) {
    if (mf == 0) {
        crypto::hmac_sha256(key, static_cast<size_t>(lk / 8), msg, n, out);
        return true;
    }
    if (mf == 1) return crypto::aes_cmac(key, static_cast<size_t>(lk / 8), msg, n, out);
    return false;
}

// K_I = trunc(lK, hashchain(K_I+1 || GST_SF,I || alpha)), GST_SF,I = the sub-frame K_I is sent in ([SIS] Eq. 17-18)
Bytes32 tesla_step(int hf, int lk, const uint8_t alpha[6], const uint8_t* k, int64_t t_result) {
    uint8_t m[32 + 4 + 6], h[32];
    const size_t kb = static_cast<size_t>(lk / 8);
    std::memcpy(m, k, kb);
    const uint32_t g = gst32(t_result);
    for (int i = 0; i < 4; i++) m[kb + static_cast<size_t>(i)] = static_cast<uint8_t>(g >> (24 - 8 * i));
    std::memcpy(m + kb + 4, alpha, 6);
    hash256(hf == 2, m, kb + 10, h);
    Bytes32 out{};
    std::memcpy(out.data(), h, kb);
    return out;
}

// m = [PRND] || PRNA || GST_SF || CTR || NMAS ([SIS] Eq. 24, Tag0: Eq. 26 without PRND); navdata follows
void tag_head(BitW* w, int prnd, int prna, int64_t T, int ctr, int nmas) {
    if (ctr > 1) w->put(static_cast<uint64_t>(prnd), 8);
    w->put(static_cast<uint64_t>(prna), 8);
    w->put(gst32(T), 32);
    w->put(static_cast<uint64_t>(ctr), 8);
    w->put(static_cast<uint64_t>(nmas), 2);
}

// the ADKD's bits of words wp[] (ADKD 0 / 12: WT1-5, ADKD 4: WT6, WT10)
void put_navdata(int adkd, const uint8_t* const wp[], BitW* out) {
    const Field* fl = adkd == 4 ? ADKD4_FIELDS : ADKD0_FIELDS;
    const int nf = adkd == 4 ? 2 : 5;
    for (int f = 0; f < nf; f++) out->put_range(wp[f], fl[f].a, fl[f].b - fl[f].a);
}

// the identity of nbits of data at bit start: the first 8 bytes of SHA-256 of them (zero padded)
uint64_t bits_id(const uint8_t* buf, int start, int nbits) {
    BitW d;
    d.put_range(buf, start, nbits);
    uint8_t h[32];
    crypto::sha256(d.buf, d.bytes(), h);
    uint64_t id = 0;
    for (int i = 0; i < 8; i++) id = id << 8 | h[i];
    return id;
}

// DSM-KROOT signed message M = NMA header || DSM-KROOT bits 8 .. 103 + lK ([SIS] Eq. 14/15); returns its length
size_t kroot_message(uint8_t hdr, const uint8_t* dsm, int lk, uint8_t* M) {
    const size_t mlen = static_cast<size_t>(13 + lk / 8);
    M[0] = hdr;
    std::memcpy(M + 1, dsm + 1, mlen - 1);
    return mlen;
}

// the first lt MAC bits vs the tag at MACK bit o (not byte aligned when lt + 16 isn't a multiple of 8)
bool tag_eq(const uint8_t* h, const uint8_t* mk, int o, int lt) {
    for (int b = 0; b < lt; b++) {
        const int x = (h[b >> 3] >> (7 - (b & 7))) & 1, y = (mk[(o + b) >> 3] >> (7 - ((o + b) & 7))) & 1;
        if (x != y) return false;
    }
    return true;
}
bool merkle_ok(const MerkleRoot& r, const uint8_t* leaf, size_t len, int mid, const uint8_t* itn) {
    uint8_t x[32], cat[64];
    hash256(r.sha3, leaf, len, x);                 // x_0,i = H(m_i)
    for (int j = 0; j < 4; j++) {                  // [SIS] Eq. 12-13, Table 4: sibling x_j,(i>>j)^1
        const uint8_t* node = itn + 32 * j;
        if (((mid >> j) & 1) == 0) { std::memcpy(cat, x, 32); std::memcpy(cat + 32, node, 32); }
        else { std::memcpy(cat, node, 32); std::memcpy(cat + 32, x, 32); }
        hash256(r.sha3, cat, 64, x);
    }
    return std::memcmp(x, r.x.data(), 32) == 0;
}

int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string hexs(const uint8_t* d, size_t n) {
    static const char* x = "0123456789ABCDEF";
    std::string s;
    for (size_t i = 0; i < n; i++) { s += x[d[i] >> 4]; s += x[d[i] & 15]; }
    return s;
}

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char b[256];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

std::string gst_txt(int64_t t) {
    return fmt("WN%lld TOW%lld", static_cast<long long>(t / GST_WEEK_S), static_cast<long long>(t % GST_WEEK_S));
}

// counters (names as the research's reference receiver where it has them)
enum Cnt : int {
    C_pages, C_pages_dummy, C_pages_late, C_pages_time_dropped, C_pages_misaligned, C_pages_bad_svid, C_pages_future,
    C_gst_words, C_gst_mismatch, C_gst_rx_fail,
    C_sf_osnma, C_sf_incomplete, C_sf_no_osnma, C_sf_withheld, C_sf_lost, C_hdr_disagree,
    C_dsm_blocks, C_dsm_changed, C_dsm_timeout, C_dsm_fail_repeat,
    C_pkr_ok, C_pkr_pdp_ok, C_pkr_pdp_bad, C_pkr_fail, C_pkr_rejected,
    C_kroot_ok, C_kroot_pdk_ok, C_kroot_pdk_bad, C_kroot_fail, C_kroot_wait, C_kroot_rejected, C_kroot_repeat,
    C_kroot_not_broadcast, C_ecdsa_deferred,
    C_maclt_bad,
    C_key_ok, C_key_fail, C_key_derived, C_key_disagree, C_key_steps,
    C_macseq_ok, C_macseq_fail, C_macseq_noflex_ok, C_macseq_noflex_fail, C_macseq_incomplete, C_macseq_fail_du, C_tag_fail_du,
    C_tag_flx_unauth, C_tag_maclt, C_tag_reserved, C_tag_missing, C_tag_revoked, C_tag_nma_stale,
    C_auth_dont_use, C_blame_tx,
    C_mack_never, C_events_dropped,
    C_N
};
const char* const CNT_NAME[C_N] = {
    "pages", "pages_dummy", "pages_late", "pages_time_dropped", "pages_misaligned", "pages_bad_svid", "pages_far_ahead",
    "gst_words", "gst_word_vs_page_time_mismatch", "gst_rx_check_failed",
    "subframes_osnma", "subframes_incomplete", "subframes_no_osnma", "subframes_osnma_withheld", "subframes_pages_lost",
    "nma_header_disagreement",
    "dsm_blocks", "dsm_content_changed", "dsm_timeout", "dsm_failed_still_broadcast",
    "dsm_pkr_ok", "dsm_pkr_pdp_ok", "dsm_pkr_pdp_bad", "dsm_pkr_fail", "dsm_pkr_rejected",
    "dsm_kroot_ok", "dsm_kroot_pdk_ok", "dsm_kroot_pdk_bad", "dsm_kroot_fail", "dsm_kroot_waiting_pk",
    "dsm_kroot_rejected", "dsm_kroot_repeat",
    "kroot_header_not_broadcast", "ecdsa_deferred",
    "chain_maclt_unknown_or_nt_mismatch",
    "tesla_key_ok", "tesla_key_fail", "tesla_key_derived", "key_disagreement_between_svs", "tesla_key_too_many_steps",
    "macseq_ok", "macseq_fail", "macseq_noflex_ok", "macseq_noflex_fail", "macseq_incomplete", "macseq_fail_dont_use", "tag_fail_dont_use",
    "tag_flx_unauthenticated", "tag_maclt_mismatch", "tag_reserved_skipped", "tag_missing_pages",
    "tag_revoked_chain", "tag_nma_stale",
    "auth_skipped_dont_use", "fail_blamed_on_transmitter",
    "mack_never_verified", "events_dropped",
};

enum Res : int { RS_OK, RS_FAIL, RS_REJECT, RS_PENDING };

constexpr int SENDS_ZERO_PAGES = 8;              // nominal pages in a row with a zero OSNMA field: the satellite doesn't send it
constexpr int64_t KEYS_FLOWING_S = 300;          // the chain's newest verified key this recent: keys keep coming
constexpr int ECDSA_PER_SUBFRAME = 16;           // bounds the work junk DSMs can cause (P-521: ~2.7 ms each)
constexpr int64_t DSM_GEN_S = 3600;              // a DSM block not received for this long: an earlier broadcast's

struct Key { Bytes32 k{}; bool kroot = false; };

struct Chain {
    int64_t uid = 0;
    int cid = 0, hf = 0, mf = 0, lk = 0, lt = 0, maclt = 0, pkid = 0, root = 0;
    int64_t gst0 = 0, created = 0, last_hdr = -1;   // last_hdr: newest sub-frame whose header carried this CID
    std::array<uint8_t, 6> alpha{};
    bool revoked = false, tags_ok = false, announced = false;
    std::map<int64_t, Key> keys;                     // sub-frame -> verified key (KROOT at GST0 - 30)
};

struct Pk { int pkid = 0, npkt = 0, root = 0, mid = 0; crypto::EcPublicKey key; };
struct RootSt { MerkleRoot r; bool live = true; };

struct SvBuf {
    uint16_t seen = 0, osn = 0;                      // pages received / with a non-zero OSNMA field
    uint16_t dummy = 0;                              // ... received as the dummy message (no OSNMA by design)
    uint8_t whave = 0;
    int level = 2;                                   // lowest time-synchronisation level of its pages
    uint8_t f[15][5];
    uint8_t w[7][16];
};
struct Bucket { int64_t T = 0; std::array<SvBuf, MAX_SVID + 1> sv{}; };
struct NavSub { int64_t T = 0; uint8_t have = 0; uint8_t w[7][16]; };
struct Mack {
    int64_t T = 0;
    int sv = 0, level = 0;
    uint16_t have = 0;                               // pages present (bit j = MACK bits 32 j .. 32 j + 31)
    uint8_t nma = 0;
    int8_t flx = -1;                                 // MACSEQ verdict for the FLX tags: -1 unknown, 0 failed, 1 ok
    int8_t tag0 = -1;                                // its Tag0: -1 not verified (yet), 0 failed, 1 ok
    bool macseq_bad = false;                         // its MACSEQ was computed and did not match
    bool done0 = false, done12 = false;
    uint8_t mk[60];
};
// one distinct content received for a DSM block (ID, BID), bytes merged across receptions ([RG] 3.2)
struct BlkCand {
    uint8_t b[13] = {};
    uint16_t valid = 0;                              // bytes received (bit k = HKROOT page k + 2)
    uint64_t svs = 0;                                // satellites that sent it (bit SVID)
    int64_t last = 0;                                // newest sub-frame it was received in
};
struct Dsm {
    BlkCand c[16][3];                                // per BID: up to 3 distinct contents
    uint8_t nc[16] = {};
    uint8_t hdr[8] = {};                             // NMA headers broadcast with its blocks ([SIS] 5.3: the signed one)
    uint64_t hsv[8] = {};                            // ... the satellites that sent each
    int64_t hlast[8] = {};
    int nh = 0;
    int64_t t_first = 0;                             // first reception ([RG] 3.2 / 3.3 timeouts)
    bool any() const {
        for (int b = 0; b < 16; b++)
            if (nc[b]) return true;
        return false;
    }
};
// a DSM verdict per content (SHA-256 of its blocks) and, for a DSM-KROOT signature, per header
// (hdr -1: for every header - a DSM-PKR, or a DSM-KROOT refused for its content)
struct DsmDone { Bytes32 h{}; int hdr = -1; int res = 0; bool applied = false; int pkid = -1, root = -1; };
struct KeyRef { const Chain* ch = nullptr; const Key* k = nullptr; explicit operator bool() const { return ch; } };
struct AuthRec { uint64_t id = 0; int64_t gst = -1; int64_t chain = 0; };   // one authenticated data set

uint16_t page_mask(int a, int b) {                  // pages holding MACK bits [a, b)
    uint16_t m = 0;
    for (int p = a / 32; p <= (b - 1) / 32 && p < 15; p++) m = static_cast<uint16_t>(m | (1u << p));
    return m;
}

}  // namespace osnma_detail

using namespace osnma_detail;

struct Engine::Impl {
    Config cfg;
    std::vector<Maclt> maclt;
    std::vector<RootSt> roots;
    std::vector<Pk> pks;
    int pk_force = -1, pk_force_root = -1;
    bool fail_cached_ = false;                   // try_pkr / try_kroot: a failure known from before (dsm_complete)
    std::vector<Chain> chains;
    int64_t next_uid = 1;
    std::deque<std::array<uint8_t, 6>> revoked_alpha;   // chains revoked: never learnt again after they expire
    std::map<int64_t, std::pair<int64_t, Key>> keys_t;   // sub-frame -> (chain uid, key)
    std::set<int64_t> key_checked;
    std::deque<Bucket> open;
    int64_t closed_upto = INT64_MIN;
    std::array<int64_t, MAX_SVID + 1> sv_newest{}, sv_seq{};   // per satellite: its newest page, the page count then
    std::array<double, MAX_SVID + 1> sv_rx{};                  // ... and the receiver time then (NaN unknown)
    int64_t seq = 0, consensus = INT64_MIN;          // pages received; median time of the live satellites
    int live_prev = 0;
    std::array<std::deque<NavSub>, MAX_SVID + 1> nav;
    std::deque<Mack> macks;
    std::array<Dsm, 16> dsm{};
    std::deque<DsmDone> done;
    std::map<int64_t, uint8_t> hdr_t;
    int last_hdr = -1, verified_hdr = -1;
    int64_t hdr_last_T = INT64_MIN;                  // newest sub-frame with an NMA header (OSNMA on any satellite)
    std::array<int64_t, MAX_SVID + 1> osn_last{};    // per satellite: its newest sub-frame with OSNMA
    int nokey_pkid = -1;                             // a complete DSM-KROOT waits for this PKID's public key
    // per satellite, page by page (sends_osnma): its newest page with a non-zero OSNMA field, the
    // nominal pages since with a zero one
    std::array<int64_t, MAX_SVID + 1> osn_page_t{};
    std::array<uint8_t, MAX_SVID + 1> osn_zero_pages{};
    int64_t kroot_check = -1;
    int ecdsa_budget = 0;
    std::array<std::array<AdkdState, 3>, MAX_SVID + 1> auth{};
    std::array<std::array<std::array<AuthRec, 4>, 3>, MAX_SVID + 1> hist{};   // authenticated data sets
    std::array<std::array<int64_t, 3>, MAX_SVID + 1> ok_chain{};              // chain of each Ok verdict
    std::vector<Event> events;
    int64_t cnt[C_N] = {};
    int64_t tag_ok[3][2][2][2] = {}, tag_fail[3][2][2] = {}, tag_nonav[3] = {}, tag_time[3] = {};
    bool alert = false, oam = false;
    bool du_active = false;                          // the newest verified NMAS is Don't use
    int64_t nmas_gst = INT64_MIN;                    // ... verified for this sub-frame
    int time_rep = -1;
    double last_offset = NAN;
    int sv_osnma = 0;
    int64_t last_sf = -1;
    std::array<int64_t, 15> withheld_slot{};       // withheld OSNMA fields by page (1-15 = index + 1)
    bool stale_rep = false;
    uint16_t nokey_told = 0;
    int du_told = -1, nmt_told = -1;

    explicit Impl(const Config& c) : cfg(c) { init(); }

    void init() {
        maclt.clear();
        for (const MacltRow& r : MACLT_TABLE) {
            Maclt m;
            m.id = r.id;
            parse_slots(r.s1, &m.seq[0]);
            parse_slots(r.s2, &m.seq[1]);
            maclt.push_back(m);
        }
        for (const MacltEntry& e : cfg.extra_maclt) {
            Maclt m;
            m.id = e.id;
            if (!parse_slots(e.seq1, &m.seq[0])) continue;
            m.two = !e.seq2.empty();
            if (m.two && (!parse_slots(e.seq2, &m.seq[1]) || m.seq[1].size() != m.seq[0].size())) continue;
            maclt.erase(std::remove_if(maclt.begin(), maclt.end(), [&](const Maclt& x) { return x.id == e.id; }),
                        maclt.end());
            maclt.push_back(m);
        }
        roots.clear();
        for (const MerkleRoot& r : cfg.roots) roots.push_back({r, true});
        osn_last.fill(INT64_MIN);
        osn_page_t.fill(INT64_MIN);
        sv_newest.fill(INT64_MIN);
        sv_rx.fill(NAN);
    }

    // ---------------------------------------------------------------- helpers
    void emit(Ev type, int64_t T, int sv, int prnd, int adkd, int id, std::string text, int blame = 0, bool dont_use = false) {
        if (events.size() >= 2000) {             // the caller stopped draining: keep the newest
            events.erase(events.begin(), events.begin() + 500);
            cnt[C_events_dropped] += 500;
        }
        Event e;
        e.type = type;
        e.gst = T;
        e.svid = sv;
        e.prnd = prnd;
        e.adkd = adkd;
        e.id = id;
        e.blame = blame;
        e.dont_use = dont_use;
        e.text = std::move(text);
        events.push_back(std::move(e));
    }
    std::string hdr_txt(int h) const {
        return fmt("%02X (%s, CID %d, %s)", h, NMAS_NAME[h >> 6], (h >> 4) & 3, CPKS_NAME[(h >> 1) & 7]);
    }
    const Maclt* maclt_find(int id) const {
        for (const Maclt& m : maclt)
            if (m.id == id) return &m;
        return nullptr;
    }
    // [SIS] Annex C: with 2 MACK types the sequence starts with the MACK of the first 30 s of a GST minute
    const std::vector<Slot>* slots(const Chain& ch, int64_t T) const {
        const Maclt* m = maclt_find(ch.maclt);
        if (!m) return nullptr;
        return &m->seq[m->two && T % 60 != 0 ? 1 : 0];
    }
    Chain* chain_uid(int64_t uid) {
        for (Chain& c : chains)
            if (c.uid == uid) return &c;
        return nullptr;
    }
    // the chain of a CID applicable at sub-frame T (the latest GST0 not after it)
    Chain* chain_for(int cid, int64_t T) {
        Chain* best = nullptr;
        for (Chain& c : chains)
            if (c.cid == cid && c.gst0 - 30 <= T && (!best || c.gst0 > best->gst0)) best = &c;
        return best;
    }
    KeyRef key_at(int64_t T) {
        const auto it = keys_t.find(T);
        if (it == keys_t.end()) return {};
        const Chain* c = chain_uid(it->second.first);
        if (!c) return {};
        return {c, &it->second.second};
    }
    const Pk* pk_get(int pkid, int root) const {
        for (const Pk& p : pks)
            if (p.pkid == pkid && p.root == root) return &p;
        return nullptr;
    }
    // [RG] 4.2.2: keys of a tree below the one in force (or the persisted floor) are refused
    int pkid_floor(int root) const {
        int f = root >= 0 && root < static_cast<int>(roots.size()) ? roots[static_cast<size_t>(root)].r.min_pkid : 0;
        if (pk_force >= 0 && pk_force_root == root) f = std::max(f, pk_force);
        return f;
    }
    int time_level(bool has_rx, double off) const {
        const double B = cfg.time_unc_s;
        const double d = has_rx ? std::fabs(off) : 0.0;
        if (!has_rx && cfg.require_rx_time) return 0;
        if (d < 15 && B < 15) return 2;          // [RG] Eq. 1 + Annex C Eq. 6: TL / 2 = 15 s
        if (d < 165 && B < 165) return 1;        // slow MAC only: TL / 2 + 150 s
        return 0;
    }
    const DsmDone* cached(const Bytes32& h, int hdr) const {
        for (const DsmDone& x : done)
            if (x.h == h && x.hdr == hdr) return &x;
        return nullptr;
    }
    DsmDone* cached_mut(const Bytes32& h, int hdr) {
        for (DsmDone& x : done)
            if (x.h == h && x.hdr == hdr) return &x;
        return nullptr;
    }
    DsmDone& remember(const Bytes32& h, int hdr, int res) {
        if (done.size() >= 64) done.pop_front();
        DsmDone x;
        x.h = h;
        x.hdr = hdr;
        x.res = res;
        done.push_back(x);
        return done.back();
    }

    // ---------------------------------------------------------------- pages
    // the sub-frame's bucket; nullptr when there is no room for a sub-frame far past the others
    Bucket* bucket(int64_t T) {
        for (Bucket& b : open)
            if (b.T == T) return &b;
        while (open.size() >= 8) {
            // no room: a sub-frame far past the consensus goes first (one channel with a time far
            // ahead must not force the current ones closed), else the oldest is processed early
            const int64_t far = consensus == INT64_MIN ? INT64_MAX : consensus + 90;
            if (T > far && T > open.back().T) { cnt[C_pages_future]++; return nullptr; }
            if (open.back().T > far) {
                for (const SvBuf& s : open.back().sv) cnt[C_pages_future] += pop(s.seen);
                open.pop_back();
                continue;
            }
            close_front();
        }
        auto it = open.begin();
        while (it != open.end() && it->T < T) ++it;
        Bucket b;
        b.T = T;
        return &*open.insert(it, std::move(b));
    }

    void gst_check(int wt, const uint8_t* w, int64_t t, bool has_rx, double off) {
        int64_t wn = -1, tow;
        if (wt == 5) { wn = static_cast<int64_t>(getbits(w, 73, 12)); tow = static_cast<int64_t>(getbits(w, 85, 20)); }
        else if (wt == 0 && getbits(w, 6, 2) == 2) { wn = static_cast<int64_t>(getbits(w, 96, 12)); tow = static_cast<int64_t>(getbits(w, 108, 20)); }
        else if (wt == 6) tow = static_cast<int64_t>(getbits(w, 105, 20));
        else return;
        cnt[C_gst_words]++;                       // the TOW is the GST of the page start ([OS] 4.1.5)
        if (tow != t % GST_WEEK_S || (wn >= 0 && wn != (t / GST_WEEK_S) % 4096)) cnt[C_gst_mismatch]++;
        if (has_rx && std::fabs(off) >= 15) cnt[C_gst_rx_fail]++;
    }

    void add_page(const Page& p) {
        if (p.svid < 1 || p.svid > MAX_SVID) { cnt[C_pages_bad_svid]++; return; }
        cnt[C_pages]++;
        seq++;
        const int64_t t = p.gst;
        const int64_t T = fdiv(t - 1, 30) * 30;  // GST_SF: page j starts at T + 1 + 2 j ([SIS] 6.4, SPEC 2.2)
        const int64_t r = t - 1 - T;
        if (r & 1) { cnt[C_pages_misaligned]++; return; }
        const int j = static_cast<int>(r / 2);
        const bool has_rx = !std::isnan(p.rx_gst);
        const double off = has_rx ? p.rx_gst - static_cast<double>(t) : 0.0;
        if (has_rx) {
            last_offset = off;
            if (std::fabs(off) >= 165) {        // [RG] 5.3.1: OSNMA data shall not be processed
                cnt[C_pages_time_dropped]++;
                gst_check(p.word[0] >> 2, p.word.data(), t, has_rx, off);
                return;
            }
        }
        if (T <= closed_upto) { cnt[C_pages_late]++; return; }
        const size_t svi = static_cast<size_t>(p.svid);
        sv_newest[svi] = t;                      // pages of one satellite come in time order
        sv_seq[svi] = seq;
        sv_rx[svi] = p.rx_gst;
        update_consensus(p.rx_gst);
        Bucket* bk = bucket(T);
        if (!bk) return;
        SvBuf& s = bk->sv[svi];
        s.seen = static_cast<uint16_t>(s.seen | (1u << j));
        s.level = std::min(s.level, time_level(has_rx, off));
        const int wt = p.word[0] >> 2;
        if (wt == 63) {
            cnt[C_pages_dummy]++;                // I/NAV dummy message: no OSNMA ([SIS] 2)
            s.dummy = static_cast<uint16_t>(s.dummy | (1u << j));
        } else {
            gst_check(wt, p.word.data(), t, has_rx, off);
            const int ws = wt_slot(wt);
            if (ws >= 0) {
                std::memcpy(s.w[ws], p.word.data(), 16);
                s.whave = static_cast<uint8_t>(s.whave | (1u << ws));
            }
            if (p.osnma[0] | p.osnma[1] | p.osnma[2] | p.osnma[3] | p.osnma[4]) {   // all zero = none ([SIS] 2)
                std::memcpy(s.f[j], p.osnma.data(), 5);
                s.osn = static_cast<uint16_t>(s.osn | (1u << j));
                osn_page_t[svi] = t;
                osn_zero_pages[svi] = 0;
            } else if (osn_zero_pages[svi] < 255) {
                osn_zero_pages[svi]++;
            }
        }
        close_ready();
    }

    void add_word(int svid, int64_t T, const uint8_t* w) {
        if (svid < 1 || svid > MAX_SVID || T <= closed_upto || T % 30) return;
        const int ws = wt_slot(w[0] >> 2);
        if (ws < 0) return;
        Bucket* bk = bucket(T);
        if (!bk) return;
        SvBuf& s = bk->sv[static_cast<size_t>(svid)];
        std::memcpy(s.w[ws], w, 16);
        s.whave = static_cast<uint8_t>(s.whave | (1u << ws));
    }

    // The time that closes sub-frames: the lower median of the newest page times of the satellites
    // still delivering pages (within 60 s of receiver time, or - without it - ~1 min of pages), so
    // a satellite with a wrong time label (ahead or behind) moves it only with a majority behind it.
    void update_consensus(double rx_now) {
        int64_t v[MAX_SVID];
        int n = 0;
        const int64_t win = 30 * static_cast<int64_t>(std::max(live_prev, 1)) + 30;
        for (size_t sv = 1; sv <= MAX_SVID; sv++) {
            if (sv_newest[sv] == INT64_MIN) continue;
            const bool live = !std::isnan(rx_now) && !std::isnan(sv_rx[sv]) ? std::fabs(rx_now - sv_rx[sv]) <= 60
                                                                             : seq - sv_seq[sv] <= win;
            if (live) v[n++] = sv_newest[sv];
        }
        live_prev = n;
        if (!n) return;
        std::nth_element(v, v + (n - 1) / 2, v + n);
        consensus = v[(n - 1) / 2];
    }

    // close a sub-frame once the consensus is 2 pages into the next one
    void close_ready() {
        while (!open.empty() && consensus != INT64_MIN && open.front().T + 35 <= consensus) close_front();
    }

    void close_front() {
        Bucket b = std::move(open.front());
        open.pop_front();
        closed_upto = std::max(closed_upto, b.T);
        process(b);
    }

    NavSub* nav_at(int sv, int64_t T) {
        for (NavSub& n : nav[static_cast<size_t>(sv)])
            if (n.T == T) return &n;
        return nullptr;
    }

    // ---------------------------------------------------------------- sub-frame
    void process(Bucket& b) {
        const int64_t T = b.T;
        last_sf = std::max(last_sf, T);
        ecdsa_budget = ECDSA_PER_SUBFRAME;
        static thread_local uint8_t hk[MAX_SVID + 1][15], mk[MAX_SVID + 1][60];
        bool use[MAX_SVID + 1] = {};
        int nos = 0;
        for (int sv = 1; sv <= MAX_SVID; sv++) {
            SvBuf& s = b.sv[static_cast<size_t>(sv)];
            if (s.whave) {                       // words of every satellite: cross-authentication ([SIS] 5.2)
                NavSub n;
                n.T = T;
                n.have = s.whave;
                std::memcpy(n.w, s.w, sizeof n.w);
                nav[static_cast<size_t>(sv)].push_back(n);
            }
            if (!s.seen) continue;
            if (!s.osn) { cnt[C_sf_no_osnma]++; continue; }
            const bool complete = s.osn == 0x7FFF;
            cnt[complete ? C_sf_osnma : C_sf_incomplete]++;
            // a page missing from the OSNMA field: never received (lost - a weak signal, a gap) or
            // received with its CRC but a zero field while the satellite sends OSNMA (WITHHELD - not
            // the signal's fault; genuine broadcasts: 0.5 % of sub-frames, spread over the pages)
            const uint16_t miss = static_cast<uint16_t>(0x7FFF & ~s.osn);
            const uint16_t held = static_cast<uint16_t>(miss & s.seen & ~s.dummy);
            if (held) {
                cnt[C_sf_withheld]++;
                for (int j = 0; j < 15; j++)
                    if ((held >> j) & 1u) withheld_slot[j]++;
            }
            if (miss & ~s.seen) cnt[C_sf_lost]++;
            osn_last[static_cast<size_t>(sv)] = T;
            if (!complete && !cfg.partial_subframes) continue;
            use[sv] = true;
            nos++;
            for (int j = 0; j < 15; j++) {       // HKROOT = hk_0 .. hk_14, MACK = mk_0 .. mk_14 ([SIS] 2, Fig. 2)
                const bool h = (s.osn >> j) & 1u;
                hk[sv][j] = h ? s.f[j][0] : 0;
                if (h) std::memcpy(mk[sv] + 4 * j, s.f[j] + 1, 4);
                else std::memset(mk[sv] + 4 * j, 0, 4);
            }
        }
        sv_osnma = nos;
        // NMA header: the same on all satellites ([RG] 4.2) - majority
        int hc[256] = {}, best = -1, distinct = 0;
        for (int sv = 1; sv <= MAX_SVID; sv++)
            if (use[sv] && (b.sv[static_cast<size_t>(sv)].osn & 1u)) {
                const int h = hk[sv][0];
                if (!hc[h]++) distinct++;
                if (best < 0 || hc[h] > hc[best]) best = h;
            }
        if (distinct > 1) cnt[C_hdr_disagree]++;
        if (best >= 0) {
            hdr_t[T] = static_cast<uint8_t>(best);
            if (best != last_hdr) emit(Ev::NmaHeader, T, 0, 0, -1, best, "NMA header " + hdr_txt(best));
            last_hdr = best;
            hdr_last_T = T;
            for (Chain& c : chains)
                if (c.cid == ((best >> 4) & 3)) c.last_hdr = T;
        }
        // DSM blocks: DSM ID / BID in page 1, the block in pages 2-14 ([SIS] 3.2) - whatever bytes
        // arrived, merged with the other receptions of that block ([RG] 3.2)
        for (int sv = 1; sv <= MAX_SVID && !oam; sv++) {
            if (!use[sv]) continue;
            const uint16_t m = b.sv[static_cast<size_t>(sv)].osn;
            const uint16_t bytes = static_cast<uint16_t>((m >> 2) & 0x1FFF);
            if (!((m >> 1) & 1u) || !bytes) continue;
            const int h = (m & 1u) ? hk[sv][0] : best;
            if (h >= 0) dsm_block(T, sv, hk[sv], bytes, h);
        }
        if (!oam) dsm_complete(T);
        if (!alert) {
            for (int sv = 1; sv <= MAX_SVID; sv++) {
                if (!use[sv]) continue;
                const SvBuf& s = b.sv[static_cast<size_t>(sv)];
                const int h = (s.osn & 1u) ? hk[sv][0] : best;
                if (h < 0) continue;
                Mack m;
                m.T = T;
                m.sv = sv;
                m.level = s.level;
                m.have = s.osn;
                m.nma = static_cast<uint8_t>(h);
                std::memcpy(m.mk, mk[sv], 60);
                macks.push_back(m);
            }
            process_keys();
            process_tags();
        }
        int lvl = -1;
        for (int sv = 1; sv <= MAX_SVID; sv++)
            if (use[sv]) lvl = lvl < 0 ? b.sv[static_cast<size_t>(sv)].level : std::min(lvl, b.sv[static_cast<size_t>(sv)].level);
        if (lvl >= 0 && lvl != time_rep) {
            static const char* const what[3] = {"OSNMA unusable", "slow MAC (ADKD 12) only", "all tags"};
            emit(Ev::TimeSync, T, 0, 0, -1, lvl,
                 std::isfinite(last_offset) ? fmt("time synchronisation: %s (GST_Rx - GST_SIS %.1f s, B %.1f s)", what[lvl], last_offset, cfg.time_unc_s)
                                            : fmt("time synchronisation: %s (no receiver time, B %.1f s)", what[lvl], cfg.time_unc_s));
            time_rep = lvl;
        }
        const bool stale = nma_stale(T);
        if (stale != stale_rep) {
            if (stale) emit(Ev::NmaStale, T, 0, 0, -1, -1, "no DSM-KROOT verified the broadcast header recently: authentication suspended");
            stale_rep = stale;
        }
        prune(T);
    }

    bool nma_stale(int64_t T) const {
        return cfg.nma_check_max_age_s > 0 && kroot_check >= 0 && T - kroot_check > cfg.nma_check_max_age_s;
    }

    // ---------------------------------------------------------------- DSM
    // one reception of a DSM block: bytes (bit k = byte k) of HKROOT hk, sent by sv under header h
    void dsm_block(int64_t T, int sv, const uint8_t* hk, uint16_t bytes, int h) {
        const int id = hk[1] >> 4, bid = hk[1] & 15;
        Dsm& d = dsm[static_cast<size_t>(id)];
        const uint8_t* x = hk + 2;
        const uint64_t bit = uint64_t{1} << sv;
        if (!d.any()) d.t_first = T;
        cnt[C_dsm_blocks]++;
        int ci = -1;
        for (int i = 0; i < d.nc[bid]; i++) {    // the best-supported content it agrees with
            const BlkCand& c = d.c[bid][i];
            bool same = true;
            for (int k = 0; k < 13 && same; k++)
                if (((c.valid & bytes) >> k & 1u) && c.b[k] != x[k]) same = false;
            if (same && (ci < 0 || pop(c.svs) > pop(d.c[bid][ci].svs))) ci = i;
        }
        if (ci < 0) {                            // new content: a new DSM under a re-used ID ([SIS] 5.3), or a bad copy
            bool full = false;
            for (int i = 0; i < d.nc[bid]; i++) full |= d.c[bid][i].valid == 0x1FFF;
            if (full) cnt[C_dsm_changed]++;
            // a block of an earlier broadcast (not seen for DSM_GEN_S) gives way to the new content: the
            // IDs come back with new contents every few hours, and a DSM collected for 21 h while its
            // key was missing had a mix of generations - its best-supported block per BID the oldest
            // ("DSM-KROOT signature FAILED" 12 times on genuine December 2023 data)
            for (int i = 0; i < d.nc[bid];)
                if (T - d.c[bid][i].last > DSM_GEN_S) d.c[bid][i] = d.c[bid][--d.nc[bid]];
                else i++;
            if (d.nc[bid] < 3) {
                ci = d.nc[bid]++;
            } else {                             // replace the least supported (then the oldest)
                ci = 0;
                for (int i = 1; i < 3; i++) {
                    const BlkCand& a = d.c[bid][i];
                    const BlkCand& w = d.c[bid][ci];
                    if (pop(a.svs) < pop(w.svs) || (pop(a.svs) == pop(w.svs) && a.last < w.last)) ci = i;
                }
            }
            d.c[bid][ci] = BlkCand{};
        }
        BlkCand& c = d.c[bid][ci];
        for (int k = 0; k < 13; k++)
            if ((bytes >> k) & 1u) c.b[k] = x[k];
        c.valid = static_cast<uint16_t>(c.valid | bytes);
        c.svs |= bit;
        c.last = T;
        int hi = -1;                             // the header vote
        for (int i = 0; i < d.nh; i++)
            if (d.hdr[i] == h) hi = i;
        if (hi < 0) {
            if (d.nh < 8) {
                hi = d.nh++;
            } else {
                hi = 0;
                for (int i = 1; i < 8; i++)
                    if (pop(d.hsv[i]) < pop(d.hsv[hi]) || (pop(d.hsv[i]) == pop(d.hsv[hi]) && d.hlast[i] < d.hlast[hi])) hi = i;
            }
            d.hdr[hi] = static_cast<uint8_t>(h);
            d.hsv[hi] = 0;
        }
        d.hsv[hi] |= bit;
        d.hlast[hi] = T;
    }

    void dsm_complete(int64_t T) {
        for (int id = 0; id < 16 && !oam; id++) {
            Dsm& d = dsm[static_cast<size_t>(id)];
            if (!d.any()) continue;
            const bool pkr = id >= 12;           // [SIS] 3.2.1.1: 0-11 DSM-KROOT, 12-15 DSM-PKR
            // complete contents per BID, the best supported (then the newest) first - only blocks of one
            // broadcast: within DSM_GEN_S of the DSM's newest block (one DSM takes minutes to send)
            int64_t newest = INT64_MIN;
            for (int b = 0; b < 16; b++)
                for (int i = 0; i < d.nc[b]; i++) newest = std::max(newest, d.c[b][i].last);
            int ord[16][3], no[16];
            for (int b = 0; b < 16; b++) {
                no[b] = 0;
                for (int i = 0; i < d.nc[b]; i++)
                    if (d.c[b][i].valid == 0x1FFF && newest - d.c[b][i].last <= DSM_GEN_S) ord[b][no[b]++] = i;
                small_sort(ord[b], no[b], [&](int x, int y) {
                    const BlkCand& a = d.c[b][x];
                    const BlkCand& c = d.c[b][y];
                    return pop(a.svs) != pop(c.svs) ? pop(a.svs) > pop(c.svs) : a.last > c.last;
                });
            }
            // the assembly of the first choices, then each with one block replaced by its second choice
            int att[4] = {-1, -1, -1, -1}, na = 1;
            for (int b = 0; b < 16 && na < 4; b++)
                if (no[b] >= 2) att[na++] = b;
            bool ok = false, pending = false, again = false;
            for (int a = 0; a < na && !ok && !pending && !oam && no[0]; a++) {
                const int swap = att[a];
                auto pick = [&](int b) -> const BlkCand& { return d.c[b][ord[b][b == swap ? 1 : 0]]; };
                const int nbf = pick(0).b[0] >> 4;
                const int nb = pkr ? nbdp_blocks(nbf) : nbdk_blocks(nbf);
                if (!nb || swap >= nb) continue;
                bool all = true;
                for (int b = 0; b < nb; b++) all = all && no[b] > 0;
                if (!all) continue;
                uint8_t buf[16 * 13];
                for (int b = 0; b < nb; b++) std::memcpy(buf + 13 * b, pick(b).b, 13);
                Bytes32 h;
                crypto::sha256(buf, static_cast<size_t>(13 * nb), h.data());
                fail_cached_ = false;
                const int res = pkr ? try_pkr(T, id, buf, nb, h) : try_kroot(T, id, buf, nb, h, d);
                ok = res == RS_OK;
                pending = res == RS_PENDING;
                // the first choice failed before (its verdict cached: no event) and a block of it came
                // in this sub-frame: a failed DSM still being broadcast
                if (a == 0 && res == RS_FAIL && fail_cached_)
                    for (int b = 0; b < nb && !again; b++) again = pick(b).last == T;
            }
            if (oam) return;                     // nothing is verifiable any more (do_alert cleared every DSM)
            if (again) {
                cnt[C_dsm_fail_repeat]++;
                emit(Ev::DsmFailRepeat, T, 0, 0, -1, id,
                     fmt("%s (DSM ID %d) that FAILED verification is still being broadcast", pkr ? "DSM-PKR" : "DSM-KROOT", id));
            }
            if (ok) { d = Dsm{}; continue; }     // verified (or a repeat): collect the next broadcast afresh
            // not verified within 13 h / 1 h: discarded ([RG] 3.2 / 3.3) - a complete one waiting for its key stays
            if (!pending && T - d.t_first > (pkr ? 13 * 3600 : 3600)) {
                cnt[C_dsm_timeout]++;
                d = Dsm{};
            }
        }
    }

    int try_pkr(int64_t T, int id, const uint8_t* buf, int nb, const Bytes32& h) {
        if (const DsmDone* c = cached(h, -1)) {   // a repeat / known bad
            fail_cached_ = c->res == RS_FAIL;
            return c->res == RS_OK ? RS_OK : RS_FAIL;
        }
        const int res = verify_pkr(T, id, buf, nb);
        remember(h, -1, res);
        return res;
    }

    int verify_pkr(int64_t T, int id, const uint8_t* buf, int nb) {
        const int mid = buf[0] & 15;
        const int npkt = buf[129] >> 4, npkid = buf[129] & 15;   // bits 1032 .. 1039
        const int ldp = 104 * nb;
        const bool key = npkt == 1 || npkt == 3;
        const int lnpk = key ? npk_bits(npkt) : ldp - 1040;      // OAM / reserved: the rest ([SIS] Eq. 2)
        if (lnpk <= 0 || 1040 + lnpk > ldp || (key && nb != nb_min(1040 + lnpk))) {
            cnt[C_pkr_rejected]++;
            emit(Ev::PkrRejected, T, 0, 0, -1, npkid,
                 fmt("DSM-PKR (DSM ID %d): %d blocks do not fit key type %d ([SIS] Eq. 1)", id, nb, npkt));
            return RS_REJECT;
        }
        const uint8_t* leaf = buf + 129;         // m_i = NPKT || NPKID || NPK ([SIS] Eq. 11)
        const size_t leaf_len = static_cast<size_t>(1 + lnpk / 8);
        int ri = -1;
        for (size_t r = 0; r < roots.size() && ri < 0; r++)
            if (roots[r].live && merkle_ok(roots[r].r, leaf, leaf_len, mid, buf + 1)) ri = static_cast<int>(r);
        if (ri < 0) {
            cnt[C_pkr_fail]++;
            emit(Ev::PkrFailed, T, 0, 0, -1, npkid,
                 fmt("DSM-PKR (DSM ID %d, NPKID %d, MID %d) does NOT hash to a Merkle root", id, npkid, mid));
            return RS_FAIL;
        }
        cnt[C_pkr_ok]++;
        {                                        // PDP = trunc(l_PDP, SHA-256(x_4,0 || m_i)) ([SIS] Eq. 4), < 104 bits
            const int lpdp = ldp - 1040 - lnpk;
            uint8_t cat[32 + 1 + 67 + 104], hh[32];
            std::memcpy(cat, roots[static_cast<size_t>(ri)].r.x.data(), 32);
            std::memcpy(cat + 32, leaf, leaf_len);
            crypto::sha256(cat, 32 + leaf_len, hh);
            cnt[pad_ok(hh, leaf + leaf_len, lpdp) ? C_pkr_pdp_ok : C_pkr_pdp_bad]++;
        }
        if (npkt == 4) {                         // OSNMA Alert Message ([SIS] 5.7, [RG] Table 3)
            emit(Ev::AlertMessage, T, 0, 0, -1, 0,
                 fmt("OSNMA ALERT MESSAGE (DSM-PKR, DSM ID %d) verified with Merkle root %d: OSNMA stopped, every key and root discarded", id, ri));
            do_alert(true);
            return RS_OK;
        }
        if (!key) {
            cnt[C_pkr_rejected]++;
            emit(Ev::PkrRejected, T, 0, 0, -1, npkid, fmt("DSM-PKR (DSM ID %d) verified, reserved key type %d", id, npkt));
            return RS_REJECT;
        }
        if (npkid < pkid_floor(ri)) {            // [RG] 4.2.2
            cnt[C_pkr_rejected]++;
            emit(Ev::PkrRejected, T, 0, 0, -1, npkid,
                 fmt("DSM-PKR NPKID %d refused: below the key in force (PKID %d)", npkid, pkid_floor(ri)));
            return RS_REJECT;
        }
        return store_pk(T, npkt, npkid, leaf + 1, static_cast<size_t>(lnpk / 8), ri, mid, "DSM-PKR") ? RS_OK : RS_REJECT;
    }

    bool store_pk(int64_t T, int npkt, int pkid, const uint8_t* npk, size_t len, int root, int mid, const char* src) {
        Pk p;
        p.pkid = pkid;
        p.npkt = npkt;
        p.root = root;
        p.mid = mid;
        if (!crypto::ec_decode_point(curve_of(npkt), npk, len, &p.key)) {
            cnt[C_pkr_rejected]++;
            emit(Ev::PkrRejected, T, 0, 0, -1, pkid, fmt("%s PKID %d: not a valid curve point", src, pkid));
            return false;
        }
        // a new key can verify a DSM-KROOT that failed or was refused before (e.g. a new tree's PKID, its
        // key type deciding the block count): forget those verdicts
        done.erase(std::remove_if(done.begin(), done.end(), [](const DsmDone& x) { return x.res != RS_OK; }), done.end());
        for (Pk& q : pks)
            if (q.pkid == pkid && q.root == root) {
                const bool same = q.npkt == npkt && q.key.x == p.key.x && q.key.y == p.key.y;
                q = p;
                if (!same) emit(Ev::PkrVerified, T, 0, 0, -1, pkid, fmt("%s: public key PKID %d replaced", src, pkid));
                return true;
            }
        pks.push_back(p);
        if (nokey_pkid == pkid) nokey_pkid = -1;
        emit(Ev::PkrVerified, T, 0, 0, -1, pkid,
             fmt("%s verified: new public key PKID %d (%s, Merkle leaf %d, root %d)", src, pkid,
                 npkt == 3 ? "ECDSA P-521" : "ECDSA P-256", mid, root));
        return true;
    }

    // a complete DSM-KROOT: a repeat of a verified one, or its signature verified
    int try_kroot(int64_t T, int id, const uint8_t* buf, int nb, const Bytes32& h, const Dsm& d) {
        if (cached(h, -1)) return RS_REJECT;     // refused for its content
        int ord[8];
        for (int i = 0; i < d.nh; i++) ord[i] = i;   // the headers broadcast with it, most supported first
        small_sort(ord, d.nh, [&](int x, int y) {
            return pop(d.hsv[x]) != pop(d.hsv[y]) ? pop(d.hsv[x]) > pop(d.hsv[y]) : d.hlast[x] > d.hlast[y];
        });
        std::vector<int> fresh;
        int64_t newest = INT64_MIN;                  // (the headers of the blocks' broadcast only, as the blocks)
        for (int b = 0; b < 16; b++)
            for (int i = 0; i < d.nc[b]; i++) newest = std::max(newest, d.c[b][i].last);
        for (int i = 0; i < d.nh; i++) {
            if (newest - d.hlast[ord[i]] > DSM_GEN_S) continue;
            const int H = d.hdr[ord[i]];
            DsmDone* c = cached_mut(h, H);
            if (c && c->res == RS_OK) {          // a repeat ([RG] 4.2.1: the header verified again)
                if (H == last_hdr) {
                    if (c->applied) {
                        cnt[C_kroot_repeat]++;
                        kroot_status(T, H);
                        // its chain gone meanwhile (pruned): learnt again from the verified repeat
                        if (!has_chain(buf))
                            if (const Pk* p = pk_get(c->pkid, c->root)) {
                                const Pk key = *p;
                                apply_kroot(T, id, buf, key, H);
                            }
                    } else if (const Pk* p = pk_get(c->pkid, c->root)) {   // verified while its header wasn't broadcast
                        const Pk key = *p;
                        c->applied = true;
                        emit(Ev::KrootVerified, T, 0, 0, -1, key.pkid,
                             fmt("DSM-KROOT (DSM ID %d, PKID %d): its header %s is broadcast now: applied", id, key.pkid, hdr_txt(H).c_str()));
                        apply_kroot(T, id, buf, key, H);
                    }
                }
                return RS_OK;
            }
            if (!c) fresh.push_back(H);
        }
        if (fresh.empty()) {                     // every header failed before
            fail_cached_ = true;
            return RS_FAIL;
        }
        return verify_kroot(T, id, buf, nb, h, fresh);
    }

    int verify_kroot(int64_t T, int id, const uint8_t* buf, int nb, const Bytes32& h, const std::vector<int>& hdrs) {
        const int pkid = buf[0] & 15;
        std::vector<Pk> keys;                    // every key with that PKID: during a tree renewal PKIDs restart
        for (const Pk& p : pks)
            if (p.pkid == pkid && roots[static_cast<size_t>(p.root)].live) keys.push_back(p);
        if (keys.empty()) {
            cnt[C_kroot_wait]++;
            nokey_pkid = pkid;
            if (!((nokey_told >> pkid) & 1u)) {
                nokey_told = static_cast<uint16_t>(nokey_told | (1u << pkid));
                emit(Ev::KrootNoKey, T, 0, 0, -1, pkid, fmt("DSM-KROOT (DSM ID %d) needs public key PKID %d: waiting for its DSM-PKR", id, pkid));
            }
            return RS_PENDING;
        }
        const int cidkr = static_cast<int>(getbits(buf, 8, 2)), ks = static_cast<int>(getbits(buf, 16, 4));
        const int ts = static_cast<int>(getbits(buf, 20, 4));
        const int lk = ks_bits(ks), lt = ts_bits(ts);
        std::vector<Pk> usable;
        std::string why = fmt("reserved KS %d / TS %d", ks, ts);
        for (size_t k = 0; k < keys.size() && lk && lt; k++) {
            const Pk& p = keys[k];
            if (pkid < pkid_floor(p.root)) why = fmt("PKID %d below the key in force (%d)", pkid, pkid_floor(p.root));
            else if (nb != nb_min(104 + lk + ds_bits(p.npkt))) why = fmt("%d blocks for lK %d and key type %d ([SIS] Eq. 5)", nb, lk, p.npkt);
            else usable.push_back(p);
        }
        if (usable.empty()) {
            cnt[C_kroot_rejected]++;
            emit(Ev::KrootRejected, T, 0, 0, -1, pkid, fmt("DSM-KROOT (DSM ID %d) refused: %s", id, why.c_str()));
            remember(h, -1, RS_REJECT);
            return RS_REJECT;
        }
        uint8_t M[1 + 12 + 32];
        const size_t mlen = kroot_message(0, buf, lk, M);
        const uint8_t* ds = buf + mlen;          // DS follows the KROOT
        int ki = -1, signed_hdr = -1;
        for (int H : hdrs) {                     // the header broadcast with the DSM is the signed one ([SIS] 5.3)
            M[0] = static_cast<uint8_t>(H);
            for (size_t k = 0; k < usable.size() && ki < 0; k++) {
                if (ecdsa_budget <= 0) { cnt[C_ecdsa_deferred]++; return RS_PENDING; }   // the next sub-frame goes on
                ecdsa_budget--;
                const size_t half = static_cast<size_t>(ds_bits(usable[k].npkt) / 16);   // r || s, P-521: 528 bits each ([SIS] Table 15)
                if (crypto::ecdsa_verify(usable[k].key, M, mlen, ds, half, ds + half, half)) {
                    ki = static_cast<int>(k);
                    signed_hdr = H;
                }
            }
            if (ki >= 0) break;
            remember(h, H, RS_FAIL);
        }
        if (ki < 0) {
            cnt[C_kroot_fail]++;
            emit(Ev::KrootFailed, T, 0, 0, -1, pkid,
                 fmt("DSM-KROOT (DSM ID %d, PKID %d, CIDKR %d) signature FAILED", id, pkid, cidkr));
            return RS_FAIL;
        }
        const Pk key = usable[static_cast<size_t>(ki)];
        DsmDone& rec = remember(h, signed_hdr, RS_OK);
        rec.pkid = key.pkid;
        rec.root = key.root;
        cnt[C_kroot_ok]++;
        const int lds = ds_bits(key.npkt);
        {                                        // PDK = trunc(l_PDK, SHA-256(M || DS)) ([SIS] Eq. 7), < 104 bits
            const int lpdk = 104 * nb - 104 - lk - lds;
            const size_t half = static_cast<size_t>(lds / 16);
            uint8_t cat[45 + 132], hh[32];
            M[0] = static_cast<uint8_t>(signed_hdr);
            std::memcpy(cat, M, mlen);
            std::memcpy(cat + mlen, ds, 2 * half);
            crypto::sha256(cat, mlen + 2 * half, hh);
            cnt[pad_ok(hh, ds + 2 * half, lpdk) ? C_kroot_pdk_ok : C_kroot_pdk_bad]++;
        }
        const int wnk = static_cast<int>(getbits(buf, 36, 12)), towhk = static_cast<int>(getbits(buf, 48, 8));
        const int hf = static_cast<int>(getbits(buf, 12, 2)), mf = static_cast<int>(getbits(buf, 14, 2));
        const int mlt = static_cast<int>(getbits(buf, 24, 8));
        const bool current = signed_hdr == last_hdr;
        if (!current) cnt[C_kroot_not_broadcast]++;
        emit(Ev::KrootVerified, T, 0, 0, -1, pkid,
             fmt("DSM-KROOT (DSM ID %d) verified: PKID %d, CIDKR %d, GST0 %s, %s / %s, lK %d, lt %d, MACLT %d, NMA %s%s",
                 id, pkid, cidkr, gst_txt(gst0_of(wnk, towhk, T)).c_str(), hf == 2 ? "SHA3-256" : hf == 0 ? "SHA-256" : "HF reserved",
                 mf == 1 ? "CMAC-AES" : mf == 0 ? "HMAC-SHA-256" : "MF reserved", lk, lt, mlt, hdr_txt(signed_hdr).c_str(),
                 current ? "" : " - NOT the broadcast header: ignored"));
        if (current) {
            rec.applied = true;
            apply_kroot(T, id, buf, key, signed_hdr);
        }
        return RS_OK;
    }

    // the chain a verified DSM-KROOT (buf) gives is held (CID, alpha, its parameters), or revoked
    bool has_chain(const uint8_t* buf) const {
        const int cidkr = static_cast<int>(getbits(buf, 8, 2)), hf = static_cast<int>(getbits(buf, 12, 2));
        const int mf = static_cast<int>(getbits(buf, 14, 2)), mlt = static_cast<int>(getbits(buf, 24, 8));
        const int lk = ks_bits(static_cast<int>(getbits(buf, 16, 4))), lt = ts_bits(static_cast<int>(getbits(buf, 20, 4)));
        std::array<uint8_t, 6> alpha;
        std::memcpy(alpha.data(), buf + 7, 6);
        if (std::find(revoked_alpha.begin(), revoked_alpha.end(), alpha) != revoked_alpha.end()) return true;
        for (const Chain& c : chains)
            if (c.cid == cidkr && c.alpha == alpha && c.lk == lk && c.lt == lt && c.hf == hf && c.mf == mf && c.maclt == mlt) return true;
        return false;
    }

    // GST0 = WNK weeks + TOWHK hours ([SIS] 5.5.1); its week is mod 4096: put it into T's 4096-week era
    static int64_t gst0_of(int wnk, int towhk, int64_t T) {
        const int64_t gst0 = static_cast<int64_t>(wnk) * GST_WEEK_S + static_cast<int64_t>(towhk) * 3600;
        const int64_t era = 4096 * GST_WEEK_S;
        return gst0 + fdiv(T - gst0 + era / 2, era) * era;
    }

    // a DSM-KROOT verified with pk that signs the broadcast header h: its status and its chain
    void apply_kroot(int64_t T, int id, const uint8_t* buf, const Pk& pk, int h) {
        const int pkid = pk.pkid;
        const int cidkr = static_cast<int>(getbits(buf, 8, 2)), hf = static_cast<int>(getbits(buf, 12, 2));
        const int mf = static_cast<int>(getbits(buf, 14, 2)), ks = static_cast<int>(getbits(buf, 16, 4));
        const int ts = static_cast<int>(getbits(buf, 20, 4)), mlt = static_cast<int>(getbits(buf, 24, 8));
        const int wnk = static_cast<int>(getbits(buf, 36, 12)), towhk = static_cast<int>(getbits(buf, 48, 8));
        const int lk = ks_bits(ks), lt = ts_bits(ts);
        const int64_t g0 = gst0_of(wnk, towhk, T);
        const int nmas = h >> 6, hcid = (h >> 4) & 3, cpks = (h >> 1) & 7;
        key_in_force(T, pk);
        kroot_status(T, h);
        if (cpks == 7) {                         // [RG] Table 3: AM verified by the DSM-KROOT: stop
            emit(Ev::AlertMessage, T, 0, 0, -1, pkid, "OSNMA ALERT (CPKS = AM, verified by DSM-KROOT): OSNMA stopped");
            do_alert(false);
            return;
        }
        if (cpks == 6 && nmt_told != h) {
            nmt_told = h;
            emit(Ev::MerkleRenewal, T, 0, 0, -1, pkid, "CPKS = NMT verified: a new Merkle tree is coming - keep the future root configured");
        }
        if (cpks == 5)                           // PKREV: chains signed only by revoked keys ([SIS] 5.4.1)
            for (Chain& c : chains)
                if ((c.pkid < pkid || c.root != pk.root) && !c.revoked) revoke(T, c, "its public key was revoked (PKREV)");
        const bool usable = (hf == 0 || hf == 2) && (mf == 0 || (mf == 1 && (lk == 128 || lk == 192 || lk == 256)));
        if (!usable) {
            cnt[C_kroot_rejected]++;
            emit(Ev::KrootRejected, T, 0, 0, -1, pkid, fmt("DSM-KROOT chain CID %d unusable: HF %d / MF %d with lK %d", cidkr, hf, mf, lk));
            return;
        }
        const Maclt* ml = maclt_find(mlt);
        const bool tags_ok = ml && static_cast<int>(ml->seq[0].size()) == (480 - lk) / (lt + 16);   // [SIS] Eq. 8 vs Annex C
        if (!tags_ok) cnt[C_maclt_bad]++;
        std::array<uint8_t, 6> alpha;
        std::memcpy(alpha.data(), buf + 7, 6);   // bits 56 .. 103
        Key kr;
        std::memcpy(kr.k.data(), buf + 13, static_cast<size_t>(lk / 8));
        kr.kroot = true;
        Chain* ch = nullptr;
        for (Chain& c : chains)
            if (c.cid == cidkr && c.alpha == alpha && c.lk == lk && c.lt == lt && c.hf == hf && c.mf == mf && c.maclt == mlt) ch = &c;
        if (!ch) {
            if (std::find(revoked_alpha.begin(), revoked_alpha.end(), alpha) != revoked_alpha.end()) {
                cnt[C_kroot_rejected]++;
                emit(Ev::KrootRejected, T, 0, 0, -1, pkid, fmt("DSM-KROOT (DSM ID %d): TESLA chain alpha %s was revoked", id, hexs(alpha.data(), 6).c_str()));
                return;
            }
            // a chain ID is re-used only after the old chain ended ([SIS] 3.1.2): the newer replaces it
            for (size_t i = 0; i < chains.size();)
                if (chains[i].cid == cidkr && chains[i].gst0 < g0) chains.erase(chains.begin() + static_cast<std::ptrdiff_t>(i));
                else i++;
            Chain c;
            c.uid = next_uid++;
            c.cid = cidkr;
            c.hf = hf;
            c.mf = mf;
            c.lk = lk;
            c.lt = lt;
            c.maclt = mlt;
            c.gst0 = g0;
            c.created = T;
            c.alpha = alpha;
            c.tags_ok = tags_ok;
            c.pkid = pkid;
            c.root = pk.root;
            chains.push_back(c);
            ch = &chains.back();
            emit(Ev::ChainNew, T, 0, 0, -1, cidkr, fmt("TESLA chain CID %d (GST0 %s, alpha %s)%s", cidkr, gst_txt(g0).c_str(),
                                                       hexs(alpha.data(), 6).c_str(), cidkr != hcid ? ": the next chain" : ""));
        } else {
            ch->pkid = std::max(ch->pkid, pkid);  // floating KROOT ([SIS] 5.5.1) / re-signed with a new key
            ch->root = pk.root;
            ch->gst0 = std::min(ch->gst0, g0);
        }
        if (!ch->keys.count(g0 - 30)) ch->keys[g0 - 30] = kr;   // KROOT = K_0, sub-frame GST0 - 30 ([SIS] Eq. 18)
        if (cpks == 3) {                         // CREV ([SIS] 5.5.3)
            const int64_t keep = ch->uid;
            for (Chain& c : chains)
                if (c.uid != keep && !c.revoked && (nmas == 3 ? c.cid == hcid : c.cid != hcid))
                    revoke(T, c, "chain revoked (CREV)");
        }
    }

    // the broadcast header h verified by a DSM-KROOT in sub-frame T: the hourly NMA status check ([RG] 4.2.1)
    void kroot_status(int64_t T, int h) {
        verified_hdr = h;
        kroot_check = T;
        status_verified(T, h >> 6);
        if ((h >> 6) == 3 && du_told != h) {
            du_told = h;
            emit(Ev::DontUse, T, 0, 0, -1, h, "NMA status Don't use (verified by DSM-KROOT): no authentication");
        }
    }

    void revoke(int64_t T, Chain& c, const char* why) {
        c.revoked = true;
        if (std::find(revoked_alpha.begin(), revoked_alpha.end(), c.alpha) == revoked_alpha.end()) {
            if (revoked_alpha.size() >= 32) revoked_alpha.pop_front();
            revoked_alpha.push_back(c.alpha);
        }
        // [RG] Table 3: the material of a revoked chain is discarded - also what it authenticated
        for (int sv = 1; sv <= MAX_SVID; sv++)
            for (int a = 0; a < 3; a++) {
                for (AuthRec& r : hist[static_cast<size_t>(sv)][static_cast<size_t>(a)])
                    if (r.gst >= 0 && r.chain == c.uid) r = AuthRec{};
                AdkdState& s = auth[static_cast<size_t>(sv)][static_cast<size_t>(a)];
                if (s.status == Status::Ok && ok_chain[static_cast<size_t>(sv)][static_cast<size_t>(a)] == c.uid) {
                    s.status = Status::None;
                    s.acc_bits = 0;
                    s.data_id = 0;
                }
            }
        emit(Ev::ChainRevoked, T, 0, 0, -1, c.cid, fmt("TESLA chain CID %d: %s - its keys never authenticate again", c.cid, why));
    }

    // a DSM-KROOT verified with pk: pk is in force ([SIS] 5.4.1 step 2, 5.6 step 2)
    void key_in_force(int64_t T, const Pk& pk) {
        if (pk_force == pk.pkid && pk_force_root == pk.root) return;
        const int pkid = pk.pkid, root = pk.root;
        if (pk_force_root >= 0 && root != pk_force_root) {
            emit(Ev::MerkleRenewal, T, 0, 0, -1, pkid, fmt("Merkle tree renewal: root %d in force, root %d and its keys discarded", root, pk_force_root));
            for (size_t r = 0; r < roots.size(); r++)
                if (static_cast<int>(r) != root) roots[r].live = false;
        }
        for (size_t i = 0; i < pks.size();)
            if (pks[i].root != root || pks[i].pkid < pkid) {
                emit(Ev::PkDiscarded, T, 0, 0, -1, pks[i].pkid, fmt("public key PKID %d discarded (key %d in force)", pks[i].pkid, pkid));
                pks.erase(pks.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                i++;
            }
        pk_force = pkid;
        pk_force_root = root;
        emit(Ev::PkInForce, T, 0, 0, -1, pkid, fmt("public key PKID %d in force", pkid));
    }

    // stop processing OSNMA ([SIS] 5.7); a verified OAM also discards every key and root ([RG] Table 3) -
    // a DSM-KROOT that signs CPKS = AM stops it too, DSM-PKRs are still read then to catch the OAM
    void do_alert(bool from_oam) {
        alert = true;
        if (from_oam) {
            oam = true;
            for (RootSt& r : roots) r.live = false;
            pks.clear();
            chains.clear();
            keys_t.clear();
            macks.clear();
            pk_force = pk_force_root = -1;
            for (Dsm& x : dsm) x = Dsm{};
        }
    }

    // a verified NMA status (a tag's NMAS, or a DSM-KROOT's signed header) for sub-frame T: the newest
    // decides whether Don't use is in force ([RG] 4.2.1, Table 3); entering it discards every verdict
    void status_verified(int64_t T, int nmas) {
        if (nmas < 1 || T < nmas_gst) return;
        nmas_gst = T;
        const bool du = nmas == 3;
        if (du && !du_active)
            for (int sv = 1; sv <= MAX_SVID; sv++)
                for (int a = 0; a < 3; a++) {
                    hist[static_cast<size_t>(sv)][static_cast<size_t>(a)] = {};
                    AdkdState& s = auth[static_cast<size_t>(sv)][static_cast<size_t>(a)];
                    if (s.status == Status::Ok) s.status = Status::None;
                    s.acc_bits = 0;
                    s.data_id = 0;
                }
        du_active = du;
    }

    // ---------------------------------------------------------------- TESLA keys ([RG] 5.4)
    void process_keys() {
        std::vector<int64_t> ts;
        for (const Mack& m : macks)
            if (ts.empty() || ts.back() != m.T) ts.push_back(m.T);
        struct Cand { Bytes32 k{}; std::vector<int> svs; };
        for (int64_t T : ts) {
            if (key_checked.count(T)) continue;
            const auto hi = hdr_t.find(T);
            if (hi == hdr_t.end()) continue;
            Chain* ch = chain_for((hi->second >> 4) & 3, T);
            if (!ch) continue;
            const int lk = ch->lk, lt = ch->lt, nt = (480 - lk) / (lt + 16), ko = (lt + 16) * nt;   // [SIS] Eq. 8
            const uint16_t km = page_mask(ko, ko + lk);
            std::vector<Cand> cands;
            for (const Mack& m : macks) {
                if (m.T != T || (m.have & km) != km) continue;
                Bytes32 k{};
                BitW w;
                w.put_range(m.mk, ko, lk);
                std::memcpy(k.data(), w.buf, static_cast<size_t>(lk / 8));
                bool found = false;
                for (Cand& c : cands)
                    if (c.k == k) { c.svs.push_back(m.sv); found = true; }
                if (!found) cands.push_back({k, {m.sv}});
            }
            if (cands.empty() && cfg.partial_subframes) {   // all satellites send the same key ([SIS] 5.5.2): combine pages
                uint8_t comb[60] = {};
                bool all = true;
                for (int p = ko / 32; p <= (ko + lk - 1) / 32 && all; p++) {
                    std::map<uint32_t, int> votes;
                    for (const Mack& m : macks)
                        if (m.T == T && ((m.have >> p) & 1u)) {
                            uint32_t v;
                            std::memcpy(&v, m.mk + 4 * p, 4);
                            votes[v]++;
                        }
                    if (votes.empty()) { all = false; break; }
                    const auto best = std::max_element(votes.begin(), votes.end(),
                                                       [](const auto& a, const auto& b) { return a.second < b.second; });
                    std::memcpy(comb + 4 * p, &best->first, 4);
                }
                if (all) {
                    Bytes32 k{};
                    BitW w;
                    w.put_range(comb, ko, lk);
                    std::memcpy(k.data(), w.buf, static_cast<size_t>(lk / 8));
                    cands.push_back({k, {0}});
                }
            }
            if (cands.empty()) continue;
            std::stable_sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.svs.size() > b.svs.size(); });
            auto svlist = [](const std::vector<int>& v) {
                std::string s;
                for (int x : v) s += (s.empty() ? "" : ",") + (x ? fmt("E%02d", x) : std::string("combined pages"));
                return s;
            };
            if (cands.size() > 1) {
                cnt[C_key_disagree]++;
                emit(Ev::KeyDisagree, T, cands[1].svs[0], 0, -1, ch->cid,
                     fmt("%d different TESLA keys in sub-frame %s", static_cast<int>(cands.size()), gst_txt(T).c_str()));
            }
            const KeyRef known = key_at(T);
            if (known) {                         // derived earlier from a later key
                for (const Cand& c : cands)
                    if (!bits_eq(c.k.data(), known.k->k.data(), lk)) {
                        cnt[C_key_fail]++;
                        emit(Ev::KeyFailed, T, c.svs[0], 0, -1, ch->cid,
                             fmt("TESLA key FAILED (%s, sub-frame %s): not the chain's key", svlist(c.svs).c_str(), gst_txt(T).c_str()));
                    }
                key_checked.insert(T);
                continue;
            }
            auto it = ch->keys.lower_bound(T);   // the nearest earlier verified key K_J ([RG] 5.4.2)
            if (it == ch->keys.begin()) continue;
            --it;
            const int64_t steps = (T - it->first) / 30;
            if (steps > cfg.max_key_steps) { cnt[C_key_steps]++; key_checked.insert(T); continue; }
            bool ok = false;
            for (const Cand& c : cands) {
                std::vector<Bytes32> path;
                Bytes32 k = c.k;
                int64_t t = T;
                for (int64_t s = 0; s < steps; s++) {   // F exactly I - J times
                    t -= 30;
                    k = tesla_step(ch->hf, lk, ch->alpha.data(), k.data(), t);
                    if (s + 1 < steps && !ok && cfg.derive_keys) path.push_back(k);
                }
                if (bits_eq(k.data(), it->second.k.data(), lk)) {
                    if (ok) continue;
                    ok = true;
                    cnt[C_key_ok]++;
                    Key nk;
                    nk.k = c.k;
                    ch->keys[T] = nk;
                    keys_t[T] = {ch->uid, nk};
                    for (size_t i = 0; i < path.size(); i++) {
                        const int64_t tp = T - 30 * static_cast<int64_t>(i + 1);
                        Key dk;
                        dk.k = path[i];
                        if (!ch->keys.count(tp)) ch->keys[tp] = dk;
                        if (!keys_t.count(tp)) { keys_t[tp] = {ch->uid, dk}; cnt[C_key_derived]++; }
                    }
                    if (!ch->announced) {
                        ch->announced = true;
                        emit(Ev::ChainInForce, T, 0, 0, -1, ch->cid, fmt("TESLA chain CID %d: first key verified (%s)", ch->cid, gst_txt(T).c_str()));
                    }
                } else {
                    cnt[C_key_fail]++;
                    emit(Ev::KeyFailed, T, c.svs[0], 0, -1, ch->cid,
                         fmt("TESLA key FAILED (%s, sub-frame %s): does not hash to the chain", svlist(c.svs).c_str(), gst_txt(T).c_str()));
                }
            }
            key_checked.insert(T);
        }
    }

    // ---------------------------------------------------------------- tags ([RG] 5.5)
    bool has(const Mack& m, int a, int b) const {
        const uint16_t pm = page_mask(a, b);
        return (m.have & pm) == pm;
    }

    // navigation data of prnd for a tag of the sub-frame after t_data ([SIS] Annex B, 5.8.1:
    // any of the COP sub-frames; WT10 is sent every other sub-frame)
    bool navdata(int prnd, int64_t t_data, int cop, int adkd, BitW* out, int* iod) {
        const Field* fl = adkd == 4 ? ADKD4_FIELDS : ADKD0_FIELDS;
        const int nf = adkd == 4 ? 2 : 5;
        const uint8_t* wp[5] = {};
        for (int f = 0; f < nf; f++) {
            const int wt = fl[f].wt, ws = wt_slot(wt), span = std::max(cop, 1) + (wt == 10 ? 1 : 0);
            for (int jj = 0; jj < span && !wp[f]; jj++) {
                const NavSub* n = nav_at(prnd, t_data - 30 * jj);
                if (n && ((n->have >> ws) & 1u)) wp[f] = n->w[ws];
            }
            if (!wp[f]) return false;
        }
        *iod = -1;
        if (adkd != 4) {                         // words 1-4 of one IODnav ([SIS] B.1)
            const uint64_t i0 = getbits(wp[0], 6, 10);
            for (int f = 1; f < 4; f++)
                if (getbits(wp[f], 6, 10) != i0) return false;
            *iod = static_cast<int>(i0);
        }
        put_navdata(adkd, wp, out);
        return true;
    }

    void process_tags() {
        struct TagFail { int prna, prnd, adkd, ctr, cop; int64_t T; uint64_t id; bool dummy, mack_ok, du; };
        std::vector<TagFail> fails;              // booked after the round: the blame needs its verified data
        for (Mack& m : macks) {
            if (m.done0 && m.done12) continue;
            const KeyRef k1 = key_at(m.T + 30), k11 = key_at(m.T + 330);   // [SIS] 5.8.2: next MACK, +10 for slow MAC
            const bool do0 = !m.done0 && k1, do12 = !m.done12 && k11;
            if (!do0 && !do12) continue;
            Chain* ct = chain_for((m.nma >> 4) & 3, m.T);
            if (!ct) continue;
            const int lt = ct->lt, lk = ct->lk, nt = (480 - lk) / (lt + 16);
            const std::vector<Slot>* seq = ct->tags_ok ? slots(*ct, m.T) : nullptr;
            const int nmas = m.nma >> 6;
            bool macseq_failed = false;          // (its event after Tag0: see below)
            if (do0 && m.flx < 0) {              // MACSEQ with the key and MAC of Tag0 ([SIS] 6.6, [RG] 5.5.3)
                BitW w;
                w.put(static_cast<uint64_t>(m.sv), 8);
                w.put(gst32(m.T), 32);
                bool any = false, complete = has(m, lt, lt + 12);
                for (int i = 1; seq && i < nt; i++)
                    if ((*seq)[static_cast<size_t>(i)].flx) {
                        const int o = (lt + 16) * i;
                        any = true;
                        if (!has(m, o + lt, o + lt + 16)) { complete = false; break; }
                        w.put(getbits(m.mk, o + lt, 16), 16);
                    }
                if (seq && complete) {
                    uint8_t h[32];
                    const bool ok = mac(k1.ch->mf, k1.k->k.data(), k1.ch->lk, w.buf, w.bytes(), h) &&
                                    getbits(h, 0, 12) == getbits(m.mk, lt, 12);
                    if (any) {
                        if (ok) cnt[C_macseq_ok]++;
                        macseq_failed = !ok;
                    } else {
                        cnt[ok ? C_macseq_noflex_ok : C_macseq_noflex_fail]++;
                    }
                    m.flx = ok ? 1 : 0;
                    m.macseq_bad = !ok;
                } else {
                    if (seq && any) cnt[C_macseq_incomplete]++;
                    m.flx = 0;
                }
            }
            const size_t f0 = fails.size();
            for (int i = 0; i < nt; i++) {
                const int o = (lt + 16) * i;
                const bool present = i == 0 ? has(m, 0, lt) && has(m, lt + 12, lt + 16) : has(m, o, o + lt + 16);
                if (!present) {
                    if (do0) cnt[C_tag_missing]++;
                    continue;
                }
                const int prnd = i == 0 ? m.sv : static_cast<int>(getbits(m.mk, o + lt, 8));
                const int adkd = i == 0 ? 0 : static_cast<int>(getbits(m.mk, o + lt + 8, 4));
                const int cop = static_cast<int>(getbits(m.mk, i == 0 ? lt + 12 : o + lt + 12, 4));
                const bool slow = adkd == 12;
                if (slow ? !do12 : !do0) continue;
                const KeyRef& key = slow ? k11 : k1;
                const Slot* sl = seq && i < static_cast<int>(seq->size()) ? &(*seq)[static_cast<size_t>(i)] : nullptr;
                if (!sl) { cnt[C_tag_maclt]++; continue; }
                if (sl->flx) {
                    if (m.flx != 1) { cnt[C_tag_flx_unauth]++; continue; }
                } else if (sl->adkd != adkd || (prnd == m.sv) != sl->self) {   // [RG] 5.5.2
                    cnt[C_tag_maclt]++;
                    continue;
                }
                if ((adkd != 0 && adkd != 4 && adkd != 12) || prnd < 1 || prnd > MAX_SVID) { cnt[C_tag_reserved]++; continue; }
                const int ai = adkd_index(adkd);
                BitW w;
                tag_head(&w, prnd, m.sv, m.T, i + 1, nmas);
                const int start = w.n;
                int iod = -1;
                if (cop == 0) w.zeros(adkd == 4 ? ADKD4_BITS : ADKD0_BITS);   // dummy tag ([SIS] 6.7)
                else if (!navdata(prnd, m.T - 30, cop, adkd, &w, &iod)) { tag_nonav[ai]++; continue; }
                if (m.level < ((slow && !sl->flx) ? 1 : 2)) { tag_time[ai]++; continue; }   // [RG] 2.1, Annex C
                const bool revoked = ct->revoked || key.ch->revoked;
                if (revoked && nmas != 3) { cnt[C_tag_revoked]++; continue; }
                uint8_t h[32];                   // tag = trunc(lt, MAC) with the key's chain's MF ([SIS] 5.8.2)
                const bool good = mac(key.ch->mf, key.k->k.data(), key.ch->lk, w.buf, w.bytes(), h) &&
                                  tag_eq(h, m.mk, o, lt);
                if (i == 0) m.tag0 = good ? 1 : 0;   // a verified Tag0 proves the MACK's key, time and NMAS
                const int kind = prnd == m.sv ? 0 : 1, du = nmas == 3 ? 1 : 0, dummy = cop == 0 ? 1 : 0;
                if (good) {
                    tag_ok[ai][kind][du][dummy]++;
                    status_verified(m.T, nmas);
                    if (du) {
                        if (du_told != m.nma) {
                            du_told = m.nma;
                            emit(Ev::DontUse, m.T, m.sv, prnd, adkd, m.nma, "NMA status Don't use (verified by a tag): no authentication");
                        }
                    } else if (!dummy && !revoked) {
                        auth_ok(prnd, adkd, m.T, w.buf, start, w.n - start, iod, lt, nmas, key.ch->uid);
                    }
                } else {
                    tag_fail[ai][kind][du]++;
                    fails.push_back({m.sv, prnd, adkd, i + 1, cop, m.T, dummy ? 0 : bits_id(w.buf, start, w.n - start),
                                     dummy != 0, false, false});
                }
            }
            // in a MACK whose Tag0 verified NMAS = Don't use the system itself says nothing is to be
            // used (Event::dont_use): logged, not a sign - genuine 13 Dec 2023 TOW 305970, the revoked
            // chain's last MACK (CID 0 -> 1): its tags verified with the next chain's key as [SIS] 5.8.2
            // says, its MACSEQ did not; the FLX tags are discarded either way
            const bool du = m.tag0 == 1 && nmas == 3;
            if (macseq_failed) {
                cnt[du ? C_macseq_fail_du : C_macseq_fail]++;
                emit(Ev::MacseqFailed, m.T, m.sv, 0, -1, -1,
                     fmt("MACSEQ FAILED E%02d %s: its FLX tags discarded%s", m.sv, gst_txt(m.T).c_str(),
                         du ? " (NMAS Don't use, verified by its Tag0: not a sign)" : ""),
                     0, du);
            }
            for (size_t f = f0; f < fails.size(); f++) {
                fails[f].mack_ok = m.tag0 == 1 && !m.macseq_bad;
                fails[f].du = du;
            }
            if (do0) m.done0 = true;
            if (do12) m.done12 = true;
        }
        // a failed tag is a mismatch of MACK and data: PRND's data is suspect only when the MACK proved
        // itself and PRND's data wasn't verified otherwise - else the transmitter's MACK is (one bad
        // channel must not mark the satellites it names as failed)
        for (const TagFail& f : fails) {
            if (f.du) {                          // (a verified Don't use: nothing is authenticated, nothing blamed)
                cnt[C_tag_fail_du]++;
                emit(Ev::TagFailed, f.T, f.prna, f.prnd, f.adkd, f.ctr,
                     fmt("TAG FAILED: E%02d tag %d (ADKD %d) for E%02d, sub-frame %s, COP %d (NMAS Don't use, verified by its Tag0: not a sign)",
                         f.prna, f.ctr, f.adkd, f.prnd, gst_txt(f.T).c_str(), f.cop),
                     0, true);
                continue;
            }
            const bool self = f.prnd == f.prna;
            const bool data_side = self || (f.mack_ok && !f.dummy && !data_verified(f.prnd, f.adkd, f.id));
            const int blame = data_side ? f.prnd : f.prna;
            if (!self && !data_side) cnt[C_blame_tx]++;
            emit(Ev::TagFailed, f.T, f.prna, f.prnd, f.adkd, f.ctr,
                 fmt("TAG FAILED: E%02d tag %d (ADKD %d%s) for E%02d, sub-frame %s, COP %d - %s E%02d", f.prna, f.ctr, f.adkd,
                     f.dummy ? ", dummy" : "", f.prnd, gst_txt(f.T).c_str(), f.cop,
                     self ? "booked to" : data_side ? "the data is suspect: booked to" : "the MACK is suspect: booked to", blame),
                 blame);
            if (!f.dummy) auth_fail(blame, f.adkd, f.T);
        }
    }

    // was this data of sv (ADKD 0 and 12 cover the same words) authenticated recently
    bool data_verified(int sv, int adkd, uint64_t id) const {
        auto in = [&](size_t a) {
            for (const AuthRec& r : hist[static_cast<size_t>(sv)][a])
                if (r.gst >= 0 && r.id == id) return true;
            return false;
        };
        return adkd == 4 ? in(1) : in(0) || in(2);
    }

    void auth_ok(int prnd, int adkd, int64_t T, const uint8_t* buf, int start, int nbits, int iod, int lt, int nmas, int64_t chain) {
        if (nmas != 1 && nmas != 2) return;
        if (du_active) { cnt[C_auth_dont_use]++; return; }   // a newer verified status says Don't use
        if (nma_stale(T)) { cnt[C_tag_nma_stale]++; return; }
        const uint64_t id = bits_id(buf, start, nbits);   // = nav_data_id() of the words
        const size_t s = static_cast<size_t>(prnd), ai = static_cast<size_t>(adkd_index(adkd));
        AdkdState& a = auth[s][ai];
        if (a.acc_bits > 0 && a.data_id == id) a.acc_bits += lt;   // [RG] 5.5.6: tags of the same data accumulate
        else { a.acc_bits = lt; a.data_id = id; }
        a.ok++;
        if (a.acc_bits >= cfg.lt_min_bits) {
            a.status = Status::Ok;
            a.data_gst = std::max(a.data_gst, T - 30);
            a.iodnav = iod;
            a.fail_run = 0;
            ok_chain[s][ai] = chain;
            AuthRec* slot = nullptr;             // the data sets authenticated (data_authenticated())
            for (AuthRec& r : hist[s][ai])
                if (r.gst >= 0 && r.id == id) slot = &r;
            if (!slot) {
                slot = &hist[s][ai][0];
                for (AuthRec& r : hist[s][ai])
                    if (r.gst < slot->gst) slot = &r;
                *slot = AuthRec{};
                slot->id = id;
            }
            slot->gst = std::max(slot->gst, T - 30);
            slot->chain = chain;
        }
    }

    void auth_fail(int sv, int adkd, int64_t T) {
        AdkdState& a = auth[static_cast<size_t>(sv)][static_cast<size_t>(adkd_index(adkd))];
        const int64_t sf = T - 30;
        a.fail++;
        a.status = Status::Failed;
        a.acc_bits = 0;                          // [RG] 5.5.6: a failure discards the accumulated tags
        a.data_id = 0;
        if (a.fail_gst != sf) a.fail_run = a.fail_gst == sf - 30 ? a.fail_run + 1 : 1;
        a.fail_gst = sf;
    }

    bool usable_at(int64_t now) const { return !alert && !du_active && !nma_stale(now); }
    bool authenticated(int svid, int adkd, const uint64_t* id, int64_t now_gst, int64_t max_age_s) const {
        if (svid < 1 || svid > MAX_SVID || (adkd != 0 && adkd != 4 && adkd != 12)) return false;
        const int64_t now = now_gst >= 0 ? now_gst : last_sf;
        if (!usable_at(now)) return false;
        // (not data received after now: a caller whose time went back - a replay, a looped recording -
        // took the newest record, from its "future", as current)
        for (const AuthRec& r : hist[static_cast<size_t>(svid)][static_cast<size_t>(adkd_index(adkd))])
            if (r.gst >= 0 && (!id || r.id == *id) && now - r.gst <= max_age_s && r.gst <= now + 30) return true;
        return false;
    }

    // ---------------------------------------------------------------- memory bound
    void prune(int64_t T) {
        while (!macks.empty() && macks.front().T < T - 400) {   // MACKs of the last 13 sub-frames (slow MAC + 1)
            if (!macks.front().done0) cnt[C_mack_never]++;
            macks.pop_front();
        }
        for (auto& q : nav)
            while (!q.empty() && q.front().T < T - 420) q.pop_front();   // ADKD 12 needs data 11 sub-frames old
        while (!hdr_t.empty() && hdr_t.begin()->first < T - 450) hdr_t.erase(hdr_t.begin());
        while (!keys_t.empty() && keys_t.begin()->first < T - 450) keys_t.erase(keys_t.begin());
        while (!key_checked.empty() && *key_checked.begin() < T - 450) key_checked.erase(key_checked.begin());
        for (Chain& c : chains) {               // keys: the last 15 sub-frames, the newest, <= 48 KROOTs
            int kroots = 0;
            for (auto it = c.keys.rbegin(); it != c.keys.rend(); ++it)
                if (it->second.kroot) kroots++;
            for (auto it = c.keys.begin(); it != c.keys.end();) {
                const bool newest = std::next(it) == c.keys.end();
                const bool drop = !newest && it->first < T - 450 && (!it->second.kroot || kroots > 48);
                if (drop && it->second.kroot) kroots--;
                it = drop ? c.keys.erase(it) : std::next(it);
            }
        }
        // chains: expired once their CID left the header for 15 min ([SIS] 5.5.3 step 2) - headers
        // carrying ANOTHER CID for 15 min, not 15 min of sub-frames without OSNMA: with the one
        // satellite sending it set or lost (the roof's sky, 2026-12-16: E02 alone for 5 min of 20),
        // the chain in force was dropped and never learnt again (the DSM-KROOT's repeats only
        // re-checked the status) - "stale · chain -1" with tags verified before -; a never used one
        // after 3 days; above 8 the least recently broadcast go (never broadcast first)
        for (size_t i = 0; i < chains.size();) {
            const Chain& c = chains[i];
            const bool expired = c.last_hdr >= 0 ? hdr_last_T - c.last_hdr > 900 : c.created < T - 3 * 86400;
            if (expired) chains.erase(chains.begin() + static_cast<std::ptrdiff_t>(i));
            else i++;
        }
        while (chains.size() > 8) {
            size_t w = 0;
            auto use = [](const Chain& c) { return c.last_hdr >= 0 ? c.last_hdr : c.created - 4 * 86400; };
            for (size_t i = 1; i < chains.size(); i++)
                if (use(chains[i]) < use(chains[w])) w = i;
            chains.erase(chains.begin() + static_cast<std::ptrdiff_t>(w));
        }
    }

    // sends_osnma: 1 / 0 / -1 unknown. A satellite of the OSNMA subset sends a non-zero field in
    // every nominal page but the withheld ones (0.5 % of the sub-frames, spread over the pages): 8
    // nominal pages in a row without (16 s at least) = it doesn't; one page with = it does. Kept
    // across a loss of the signal (the subset changes seldom: a reacquired sender is known at once)
    int sends(int sv) const {
        const size_t i = static_cast<size_t>(sv);
        if (osn_zero_pages[i] >= SENDS_ZERO_PAGES) return 0;
        return osn_page_t[i] != INT64_MIN ? 1 : -1;
    }
    // needs_data: 2 = every satellite sending OSNMA helps (no public key, no TESLA chain in force,
    // the NMA status stale, or the keys stopped coming - the DSM blocks come one per satellite and
    // sub-frame); 1 = the chain is in force and keys keep coming (one or two senders suffice)
    int needs_data() const {
        if (pks.empty() || last_hdr < 0 || last_sf < 0 || nma_stale(last_sf)) return 2;
        const int cid = (last_hdr >> 4) & 3;
        int64_t key = INT64_MIN;
        for (const Chain& c : chains)
            if (c.cid == cid && !c.keys.empty() && c.keys.rbegin()->first >= c.gst0) key = std::max(key, c.keys.rbegin()->first);
        return key != INT64_MIN && last_sf - key <= KEYS_FLOWING_S ? 1 : 2;
    }

    Summary summary() const {
        Summary s;
        if (last_hdr >= 0) {
            s.nmas = last_hdr >> 6;
            s.cid = (last_hdr >> 4) & 3;
            s.cpks = (last_hdr >> 1) & 7;
            s.header_verified = verified_hdr == last_hdr;
        }
        s.kroot_gst = kroot_check;
        s.pkid = pk_force;
        s.root = pk_force_root;
        for (const Pk& p : pks)
            if (p.pkid == pk_force && p.root == pk_force_root) s.npkt = p.npkt;
        s.pks = static_cast<int>(pks.size());
        const Chain* best = nullptr;
        for (const Chain& c : chains)
            if (s.cid >= 0 && c.cid == s.cid && !c.keys.empty() && (!best || c.gst0 > best->gst0)) best = &c;
        if (best) {
            s.chain = best->keys.rbegin()->first >= best->gst0;   // a verified key beyond the KROOT
            s.chain_cid = best->cid;
            s.hf = best->hf;
            s.mf = best->mf;
            s.lk = best->lk;
            s.lt = best->lt;
            s.maclt = best->maclt;
            s.gst0 = best->gst0;
            s.key_gst = best->keys.rbegin()->first;
        }
        s.time_level = time_rep < 0 ? 0 : time_rep;
        s.time_offset_s = last_offset;
        s.alert = alert;
        s.dont_use = du_active;
        s.nma_stale = last_sf >= 0 && nma_stale(last_sf);
        s.sv_osnma = sv_osnma;
        s.sf_osnma = cnt[C_sf_osnma] + cnt[C_sf_incomplete];
        s.sf_withheld = cnt[C_sf_withheld];
        s.sf_lost = cnt[C_sf_lost];
        s.withheld_slot = withheld_slot;
        for (int sv = 1; sv <= MAX_SVID; sv++)
            if (authenticated(sv, 0, nullptr, last_sf, 600)) s.sv_auth++;
        s.last_sf = last_sf;
        for (int a = 0; a < 3; a++)
            for (int k = 0; k < 2; k++)
                for (int du = 0; du < 2; du++) {
                    s.tags_ok += tag_ok[a][k][du][0] + tag_ok[a][k][du][1];
                    s.tags_fail += tag_fail[a][k][du];
                }
        s.tags_fail -= cnt[C_tag_fail_du];   // (under a verified Don't use: not failures of the data)
        s.keys_ok = cnt[C_key_ok];
        s.keys_fail = cnt[C_key_fail];
        s.macseq_fail = cnt[C_macseq_fail];
        s.kroot_ok = cnt[C_kroot_ok];
        s.kroot_fail = cnt[C_kroot_fail];
        s.pkr_ok = cnt[C_pkr_ok];
        s.pkr_fail = cnt[C_pkr_fail];
        // what is being collected: per DSM its blocks with every byte, the count block 0 gives
        double best_k = -1, best_p = -1;
        for (int id = 0; id < 16; id++) {
            const Dsm& d = dsm[static_cast<size_t>(id)];
            if (!d.any()) continue;
            const bool pkr = id >= 12;
            int nb = 0, full = 0;
            for (int i = 0; i < d.nc[0]; i++)
                if (d.c[0][i].valid & 1u) nb = std::max(nb, pkr ? nbdp_blocks(d.c[0][i].b[0] >> 4) : nbdk_blocks(d.c[0][i].b[0] >> 4));
            for (int b = 0; b < (nb ? nb : 16); b++)
                for (int i = 0; i < d.nc[b]; i++)
                    if (d.c[b][i].valid == 0x1FFF) { full++; break; }
            const double score = full + (nb ? 0.5 : 0);
            if (pkr ? score > best_p : score > best_k) {
                (pkr ? best_p : best_k) = score;
                (pkr ? s.pkr_blocks : s.kroot_blocks) = full;
                (pkr ? s.pkr_nb : s.kroot_nb) = nb;
            }
        }
        bool have_key = false;
        for (const Pk& p : pks) have_key = have_key || p.pkid == nokey_pkid;
        s.kroot_wait_pkid = have_key ? -1 : nokey_pkid;
        for (int sv = 1; sv <= MAX_SVID; sv++)
            if (osn_last[static_cast<size_t>(sv)] != INT64_MIN && last_sf - osn_last[static_cast<size_t>(sv)] <= 600) {
                s.sv_osnma_10min++;
                s.sv_osnma_10min_mask |= uint64_t{1} << sv;
            }
        s.osnma_sf = hdr_last_T == INT64_MIN ? -1 : hdr_last_T;
        return s;
    }

    std::vector<std::pair<std::string, int64_t>> stats() const {
        std::vector<std::pair<std::string, int64_t>> v;
        for (int i = 0; i < C_N; i++)
            if (cnt[i]) v.emplace_back(CNT_NAME[i], cnt[i]);
        static const int AD[3] = {0, 4, 12};
        static const char* const KIND[2] = {"self", "cross"};
        for (int a = 0; a < 3; a++) {
            for (int k = 0; k < 2; k++)
                for (int du = 0; du < 2; du++) {
                    for (int dm = 0; dm < 2; dm++)
                        if (tag_ok[a][k][du][dm])
                            v.emplace_back(fmt("tag_adkd%d_%s_ok%s%s", AD[a], KIND[k], du ? "_DU" : "", dm ? "_dummy" : ""), tag_ok[a][k][du][dm]);
                    if (tag_fail[a][k][du]) v.emplace_back(fmt("tag_adkd%d_%s_FAIL%s", AD[a], KIND[k], du ? "_DU" : ""), tag_fail[a][k][du]);
                }
            if (tag_nonav[a]) v.emplace_back(fmt("tag_adkd%d_no_navdata", AD[a]), tag_nonav[a]);
            if (tag_time[a]) v.emplace_back(fmt("tag_adkd%d_rejected_time_sync", AD[a]), tag_time[a]);
        }
        std::sort(v.begin(), v.end());
        return v;
    }
};

// ---------------------------------------------------------------- public

MerkleRoot operational_root() {
    // In force since 2024-01-15 (GSC OSNMA_MerkleTree_20251209100000_newPKID_2.xml, as
    // redistributed by OSNMAlib - data only; SPEC 10.2). PKID 1 and PKID 2 both hash to it
    // and verify DSM-KROOTs Galileo broadcast; a live DSM-PKR (PKID 1, July 2025 - Galmon's
    // page log, Zenodo 15869591) verified against it.
    MerkleRoot r;
    parse_merkle_root("832E15EDE55655EAC6E399A539477B7C034CCE24C3C93FFC904ACD9BF842F04E", &r);
    return r;
}

bool parse_merkle_root(const std::string& hex, MerkleRoot* out, bool sha3) {
    std::string h;
    for (size_t i = 0; i < hex.size(); i++) {
        if (hex[i] == ' ' || hex[i] == ':') continue;
        if (hex[i] == '0' && i + 1 < hex.size() && (hex[i + 1] == 'x' || hex[i + 1] == 'X') && h.empty()) { i++; continue; }
        if (hexval(hex[i]) < 0) return false;
        h += hex[i];
    }
    if (h.size() != 64) return false;
    for (size_t i = 0; i < 32; i++) out->x[i] = static_cast<uint8_t>(hexval(h[2 * i]) << 4 | hexval(h[2 * i + 1]));
    out->sha3 = sha3;
    out->min_pkid = 0;
    return true;
}

uint64_t nav_data_id(int adkd, const uint8_t* const words[]) {
    if ((adkd != 0 && adkd != 4 && adkd != 12) || !words) return 0;
    for (int f = 0; f < (adkd == 4 ? 2 : 5); f++)
        if (!words[f]) return 0;
    BitW w;
    put_navdata(adkd, words, &w);
    return bits_id(w.buf, 0, w.n);
}

Engine::Engine(const Config& cfg) : d_(std::make_unique<Impl>(cfg)) {}
Engine::~Engine() = default;
Engine::Engine(Engine&&) noexcept = default;
Engine& Engine::operator=(Engine&&) noexcept = default;
void Engine::reset() { d_ = std::make_unique<Impl>(d_->cfg); }
void Engine::add_page(const Page& p) { d_->add_page(p); }
void Engine::add_word(int svid, int64_t gst_sf, const uint8_t word[16]) { d_->add_word(svid, gst_sf, word); }
void Engine::flush() {
    while (!d_->open.empty()) d_->close_front();
}
bool Engine::add_public_key(int npkt, int pkid, const uint8_t* npk, size_t len, int mid, const uint8_t itn[4][32]) {
    if ((npkt != 1 && npkt != 3) || pkid < 0 || pkid > 15 || mid < 0 || mid > 15 || !npk ||
        len != static_cast<size_t>(npk_bits(npkt) / 8))
        return false;
    uint8_t leaf[1 + 67], path[128];
    leaf[0] = static_cast<uint8_t>(npkt << 4 | pkid);
    std::memcpy(leaf + 1, npk, len);
    for (int j = 0; j < 4; j++) std::memcpy(path + 32 * j, itn[j], 32);
    for (size_t r = 0; r < d_->roots.size(); r++)
        if (d_->roots[r].live && merkle_ok(d_->roots[r].r, leaf, 1 + len, mid, path)) {
            if (pkid < d_->pkid_floor(static_cast<int>(r))) return false;   // [RG] 4.2.2
            return d_->store_pk(d_->last_sf, npkt, pkid, npk, len, static_cast<int>(r), mid, "Merkle-proved key");
        }
    return false;
}
void Engine::set_time_uncertainty(double b_s) { d_->cfg.time_unc_s = b_s; }
const AdkdState& Engine::state(int svid, int adkd) const {
    static const AdkdState none{};
    if (svid < 1 || svid > MAX_SVID || (adkd != 0 && adkd != 4 && adkd != 12)) return none;
    return d_->auth[static_cast<size_t>(svid)][static_cast<size_t>(adkd_index(adkd))];
}
int Engine::sends_osnma(int svid) const { return svid < 1 || svid > MAX_SVID ? -1 : d_->sends(svid); }
int Engine::needs_data() const { return d_->needs_data(); }
bool Engine::data_authenticated(int svid, int adkd, uint64_t data_id, int64_t now_gst, int64_t max_age_s) const {
    return d_->authenticated(svid, adkd, &data_id, now_gst, max_age_s);
}
bool Engine::recently_authenticated(int svid, int adkd, int64_t now_gst, int64_t max_age_s) const {
    return d_->authenticated(svid, adkd, nullptr, now_gst, max_age_s);
}
Summary Engine::summary() const { return d_->summary(); }
std::vector<Event> Engine::take_events() {
    std::vector<Event> e;
    e.swap(d_->events);
    return e;
}
std::vector<std::pair<std::string, int64_t>> Engine::stats() const { return d_->stats(); }
int64_t Engine::stat(const std::string& name) const {
    for (const auto& kv : d_->stats())
        if (kv.first == name) return kv.second;
    return 0;
}
std::vector<std::pair<std::string, int64_t>> Engine::sizes() const {
    const Impl& d = *d_;
    int64_t nav = 0, chain_keys = 0, dsm_blocks = 0, dsm_cands = 0;
    for (const auto& q : d.nav) nav += static_cast<int64_t>(q.size());
    for (const Chain& c : d.chains) chain_keys += static_cast<int64_t>(c.keys.size());
    for (const Dsm& x : d.dsm)
        for (int b = 0; b < 16; b++) {
            dsm_blocks += x.nc[b] ? 1 : 0;
            dsm_cands += x.nc[b];
        }
    return {{"open_subframes", static_cast<int64_t>(d.open.size())}, {"macks", static_cast<int64_t>(d.macks.size())},
            {"nav_subframes", nav}, {"chains", static_cast<int64_t>(d.chains.size())}, {"chain_keys", chain_keys},
            {"keys_by_subframe", static_cast<int64_t>(d.keys_t.size())}, {"key_checked", static_cast<int64_t>(d.key_checked.size())},
            {"headers", static_cast<int64_t>(d.hdr_t.size())}, {"pks", static_cast<int64_t>(d.pks.size())},
            {"dsm_blocks", dsm_blocks}, {"dsm_candidates", dsm_cands}, {"dsm_done", static_cast<int64_t>(d.done.size())},
            {"revoked_chains", static_cast<int64_t>(d.revoked_alpha.size())}, {"events", static_cast<int64_t>(d.events.size())},
            {"bytes_approx", static_cast<int64_t>(sizeof(Impl) + d.open.size() * sizeof(Bucket) + d.macks.size() * sizeof(Mack) +
                                                  nav * sizeof(NavSub) + chain_keys * 64 + d.keys_t.size() * 80)}};
}

const char* ev_name(Ev e) {
    static const char* const n[] = {"NmaHeader", "PkrVerified", "PkrFailed", "PkrRejected", "AlertMessage",
                                    "KrootVerified", "KrootFailed", "KrootRejected", "KrootNoKey", "PkInForce",
                                    "PkDiscarded", "MerkleRenewal", "ChainNew", "ChainInForce", "ChainRevoked",
                                    "KeyFailed", "KeyDisagree", "TagFailed", "MacseqFailed", "TimeSync",
                                    "DontUse", "NmaStale", "DsmFailRepeat"};
    const size_t i = static_cast<size_t>(e);
    return i < sizeof n / sizeof n[0] ? n[i] : "?";
}

}  // namespace gnss::osnma
