// Galileo E1-B I/NAV decoder (Galileo OS SIS ICD 2.1; research spec
// .tmp/gnss_research/galileo_e1/SPEC.md): the word field codec of nav_inav.hpp
// (shared with the generator), the NavDec of Sig::GAL_E1, and the OSNMA
// receiver (osnma.hpp) every E1-B channel feeds.
//
// The receiver hands the decoder one symbol per 4 ms epoch (the E1-B data
// prompt, its sign absolute once the E1-C CS25 secondary code is synchronised,
// but the ICD's absolute pilot sign is unverified - so the page sync pattern
// 0101100000 resolves the data polarity, tried both ways). A page part = 250
// symbols = 1 s (sync 10 + 240 coded); a page = an even part (odd GST second)
// then the odd part (even GST second). fec.hpp does the de-interleave / Viterbi
// (INAV_SYNC, inav_part_decode) and the CRC-24Q over the 196 covered bits
// (inav_page_crc_ok, the OSNMA field included). The 128-bit word = even bits
// 2..113 + odd bits 2..17; the 40-bit OSNMA field = odd bits 18..57 -> the
// shared osnma::Engine. Time: word 5 / 6 / 0 give GST = the leading edge of the
// even part's first symbol (5.1.2). Ephemeris / clock (words 1-4) into
// ctx->eph (Galileo Kepler, BGD(E1,E5b) for the single-frequency E1 user);
// GST-UTC / GGTO into ctx->tr; the almanac (words 7-10) into ctx->alm.

#include "nav_inav.hpp"

#include "fec.hpp"
#include "navdec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace gnss {

namespace {
namespace nav_inav_impl {

// this file's own types / constants (using-declarations, not a directive: the codec functions
// of nav_inav_impl keep the same names as the inav:: wrappers without becoming ambiguous)
using inav::Alm;
using inav::Ephem;
using inav::Ggto;
using inav::Iono;
using inav::Message;
using inav::OsnmaState;
using inav::Utc;
using inav::find_osnma;
using inav::osnma_off;
using inav::osnma_state;
using inav::A_NOMINAL;
using inav::GAL_GPS_WEEK_OFF;
using inav::I_NOMINAL;

// ---- field codec on the 128-bit word (bit 0 = the MSB of the type) ----
double p2(int e) { return std::ldexp(1.0, e); }
constexpr double SC = M_PI;   // one semi-circle = pi rad

void put_u(uint8_t* w, int pos, int n, int64_t v) { bits_put(w, pos, n, static_cast<uint64_t>(v)); }
// a signed value q (two's complement) scaled by `scale` into n bits, clamped
void put_s(uint8_t* w, int pos, int n, double v, double scale) {
    const int64_t lo = -(int64_t{1} << (n - 1)), hi = (int64_t{1} << (n - 1)) - 1;
    int64_t q = static_cast<int64_t>(std::nearbyint(v / scale));
    q = q < lo ? lo : q > hi ? hi : q;
    bits_put(w, pos, n, static_cast<uint64_t>(q) & ((n >= 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1)));
}
void put_us(uint8_t* w, int pos, int n, double v, double scale) {
    int64_t q = static_cast<int64_t>(std::nearbyint(v / scale));
    const int64_t hi = (int64_t{1} << n) - 1;
    q = q < 0 ? 0 : q > hi ? hi : q;
    bits_put(w, pos, n, static_cast<uint64_t>(q));
}
int gu(const uint8_t* w, int pos, int n) { return static_cast<int>(bits_u(w, pos, n)); }
double gs(const uint8_t* w, int pos, int n, double scale) { return static_cast<double>(bits_s(w, pos, n)) * scale; }
double gus(const uint8_t* w, int pos, int n, double scale) { return static_cast<double>(bits_u(w, pos, n)) * scale; }

void put_alm(uint8_t* w, const Alm& a, int sp) {
    // the almanac's SV-specific fields (dsqrtA .. M0 / af) starting at bit sp (words 7/8/9 share the layout)
    put_u(w, sp, 6, a.svid);
    put_s(w, sp + 6, 13, a.dsqrta, p2(-9));
    put_us(w, sp + 19, 11, a.e, p2(-16));
    put_s(w, sp + 30, 16, a.omega / SC, p2(-15));
    put_s(w, sp + 46, 11, a.di / SC, p2(-14));
    put_s(w, sp + 57, 16, a.omega0 / SC, p2(-15));
    put_s(w, sp + 73, 11, a.omegadot / SC, p2(-33));
    put_s(w, sp + 84, 16, a.m0 / SC, p2(-15));
}

void encode_word(int wt, const Message& m, int sv1, int sv2, int sv3, uint8_t w[128]) {
    std::memset(w, 0, 128);
    put_u(w, 0, 6, wt);
    const Ephem& e = m.eph;
    switch (wt) {
    case 0:
        put_u(w, 6, 2, 2);   // time = '10': WN / TOW valid
        put_u(w, 96, 12, e.wn);
        put_us(w, 108, 20, e.tow, 1);
        break;
    case 1:
        put_u(w, 6, 10, e.iodnav);
        put_us(w, 16, 14, e.toe, 60);
        put_s(w, 30, 32, e.m0 / SC, p2(-31));
        put_us(w, 62, 32, e.e, p2(-33));
        put_us(w, 94, 32, e.sqrta, p2(-19));
        break;
    case 2:
        put_u(w, 6, 10, e.iodnav);
        put_s(w, 16, 32, e.omega0 / SC, p2(-31));
        put_s(w, 48, 32, e.i0 / SC, p2(-31));
        put_s(w, 80, 32, e.omega / SC, p2(-31));
        put_s(w, 112, 14, e.idot / SC, p2(-43));
        break;
    case 3:
        put_u(w, 6, 10, e.iodnav);
        put_s(w, 16, 24, e.omegadot / SC, p2(-43));
        put_s(w, 40, 16, e.dn / SC, p2(-43));
        put_s(w, 56, 16, e.cuc, p2(-29));
        put_s(w, 72, 16, e.cus, p2(-29));
        put_s(w, 88, 16, e.crc, p2(-5));
        put_s(w, 104, 16, e.crs, p2(-5));
        put_u(w, 120, 8, e.sisa);
        break;
    case 4:
        put_u(w, 6, 10, e.iodnav);
        put_u(w, 16, 6, e.svid);
        put_s(w, 22, 16, e.cic, p2(-29));
        put_s(w, 38, 16, e.cis, p2(-29));
        put_us(w, 54, 14, e.toc, 60);
        put_s(w, 68, 31, e.af0, p2(-34));
        put_s(w, 99, 21, e.af1, p2(-46));
        put_s(w, 120, 6, e.af2, p2(-59));
        break;
    case 5:
        put_us(w, 6, 11, m.iono.ai0, p2(-2));
        put_s(w, 17, 11, m.iono.ai1, p2(-8));
        put_s(w, 28, 14, m.iono.ai2, p2(-15));
        for (int i = 0; i < 5; i++) put_u(w, 42 + i, 1, m.iono.sf[i]);
        put_s(w, 47, 10, e.bgd_e1e5a, p2(-32));
        put_s(w, 57, 10, e.bgd_e1e5b, p2(-32));
        put_u(w, 67, 2, e.e5b_hs);
        put_u(w, 69, 2, e.e1b_hs);
        put_u(w, 71, 1, e.e5b_dvs);
        put_u(w, 72, 1, e.e1b_dvs);
        put_u(w, 73, 12, e.wn);
        put_us(w, 85, 20, e.tow, 1);
        break;
    case 6:
        put_s(w, 6, 32, m.utc.a0, p2(-30));
        put_s(w, 38, 24, m.utc.a1, p2(-50));
        put_s(w, 62, 8, m.utc.dtls, 1);
        put_us(w, 70, 8, m.utc.t0t, 3600);
        put_u(w, 78, 8, m.utc.wn0t);
        put_u(w, 86, 8, m.utc.wnlsf);
        put_u(w, 94, 3, m.utc.dn);
        put_s(w, 97, 8, m.utc.dtlsf, 1);
        put_us(w, 105, 20, e.tow, 1);
        break;
    case 7: {
        const Alm& a = m.alm[sv1 >= 1 && sv1 <= 36 ? sv1 : 0];
        put_u(w, 6, 4, a.ioda);
        put_u(w, 10, 2, a.wna);
        put_us(w, 12, 10, a.t0a, 600);
        put_alm(w, a, 22);   // SV1 (1/2): SVID .. M0 at bits 22..121
        break;
    }
    case 8: {
        const Alm& a1 = m.alm[sv1 >= 1 && sv1 <= 36 ? sv1 : 0];
        const Alm& a2 = m.alm[sv2 >= 1 && sv2 <= 36 ? sv2 : 0];
        put_u(w, 6, 4, a1.ioda);
        put_s(w, 10, 16, a1.af0, p2(-19));
        put_s(w, 26, 13, a1.af1, p2(-38));
        put_u(w, 39, 2, a1.e5b_hs);
        put_u(w, 41, 2, a1.e1b_hs);
        // SV2 (1/2): SVID@43 .. OMEGADOT@116 (no M0 / af here)
        put_u(w, 43, 6, a2.svid);
        put_s(w, 49, 13, a2.dsqrta, p2(-9));
        put_us(w, 62, 11, a2.e, p2(-16));
        put_s(w, 73, 16, a2.omega / SC, p2(-15));
        put_s(w, 89, 11, a2.di / SC, p2(-14));
        put_s(w, 100, 16, a2.omega0 / SC, p2(-15));
        put_s(w, 116, 11, a2.omegadot / SC, p2(-33));
        break;
    }
    case 9: {
        const Alm& a2 = m.alm[sv2 >= 1 && sv2 <= 36 ? sv2 : 0];
        const Alm& a3 = m.alm[sv3 >= 1 && sv3 <= 36 ? sv3 : 0];
        put_u(w, 6, 4, a2.ioda);
        put_u(w, 10, 2, a2.wna);
        put_us(w, 12, 10, a2.t0a, 600);
        put_s(w, 22, 16, a2.m0 / SC, p2(-15));
        put_s(w, 38, 16, a2.af0, p2(-19));
        put_s(w, 54, 13, a2.af1, p2(-38));
        put_u(w, 67, 2, a2.e5b_hs);
        put_u(w, 69, 2, a2.e1b_hs);
        // SV3 (1/2): SVID@71 .. di@117
        put_u(w, 71, 6, a3.svid);
        put_s(w, 77, 13, a3.dsqrta, p2(-9));
        put_us(w, 90, 11, a3.e, p2(-16));
        put_s(w, 101, 16, a3.omega / SC, p2(-15));
        put_s(w, 117, 11, a3.di / SC, p2(-14));
        break;
    }
    case 10: {
        const Alm& a3 = m.alm[sv3 >= 1 && sv3 <= 36 ? sv3 : 0];
        put_u(w, 6, 4, a3.ioda);
        put_s(w, 10, 16, a3.omega0 / SC, p2(-15));
        put_s(w, 26, 11, a3.omegadot / SC, p2(-33));
        put_s(w, 37, 16, a3.m0 / SC, p2(-15));
        put_s(w, 53, 16, a3.af0, p2(-19));
        put_s(w, 69, 13, a3.af1, p2(-38));
        put_u(w, 82, 2, a3.e5b_hs);
        put_u(w, 84, 2, a3.e1b_hs);
        put_s(w, 86, 16, m.ggto.a0g, p2(-35));
        put_s(w, 102, 12, m.ggto.a1g, p2(-51));
        put_us(w, 114, 8, m.ggto.t0g, 3600);
        put_u(w, 122, 6, m.ggto.wn0g);
        break;
    }
    default: break;   // word type 63 (dummy) etc.: just the type field
    }
}

int word_type(const uint8_t w[128]) { return gu(w, 0, 6); }

bool decode_eph(const uint8_t w1[128], const uint8_t w2[128], const uint8_t w3[128], const uint8_t w4[128], Ephem* e) {
    if (word_type(w1) != 1 || word_type(w2) != 2 || word_type(w3) != 3 || word_type(w4) != 4) return false;
    const int iod = gu(w1, 6, 10);
    if (gu(w2, 6, 10) != iod || gu(w3, 6, 10) != iod || gu(w4, 6, 10) != iod) return false;   // one issue
    e->iodnav = iod;
    e->toe = gus(w1, 16, 14, 60);
    e->m0 = gs(w1, 30, 32, p2(-31)) * SC;
    e->e = gus(w1, 62, 32, p2(-33));
    e->sqrta = gus(w1, 94, 32, p2(-19));
    e->omega0 = gs(w2, 16, 32, p2(-31)) * SC;
    e->i0 = gs(w2, 48, 32, p2(-31)) * SC;
    e->omega = gs(w2, 80, 32, p2(-31)) * SC;
    e->idot = gs(w2, 112, 14, p2(-43)) * SC;
    e->omegadot = gs(w3, 16, 24, p2(-43)) * SC;
    e->dn = gs(w3, 40, 16, p2(-43)) * SC;
    e->cuc = gs(w3, 56, 16, p2(-29));
    e->cus = gs(w3, 72, 16, p2(-29));
    e->crc = gs(w3, 88, 16, p2(-5));
    e->crs = gs(w3, 104, 16, p2(-5));
    e->sisa = gu(w3, 120, 8);
    e->svid = gu(w4, 16, 6);
    e->cic = gs(w4, 22, 16, p2(-29));
    e->cis = gs(w4, 38, 16, p2(-29));
    e->toc = gus(w4, 54, 14, 60);
    e->af0 = gs(w4, 68, 31, p2(-34));
    e->af1 = gs(w4, 99, 21, p2(-46));
    e->af2 = gs(w4, 120, 6, p2(-59));
    return true;
}

bool decode_word5(const uint8_t w5[128], Ephem* e, Iono* io) {
    if (word_type(w5) != 5) return false;
    io->ok = true;
    io->ai0 = gus(w5, 6, 11, p2(-2));
    io->ai1 = gs(w5, 17, 11, p2(-8));
    io->ai2 = gs(w5, 28, 14, p2(-15));
    for (int i = 0; i < 5; i++) io->sf[i] = gu(w5, 42 + i, 1);
    e->bgd_e1e5a = gs(w5, 47, 10, p2(-32));
    e->bgd_e1e5b = gs(w5, 57, 10, p2(-32));
    e->e5b_hs = gu(w5, 67, 2);
    e->e1b_hs = gu(w5, 69, 2);
    e->e5b_dvs = gu(w5, 71, 1);
    e->e1b_dvs = gu(w5, 72, 1);
    e->wn = gu(w5, 73, 12);
    e->tow = gus(w5, 85, 20, 1);
    return true;
}

bool decode_word6(const uint8_t w6[128], Utc* u, int* tow) {
    if (word_type(w6) != 6) return false;
    u->ok = true;
    u->a0 = gs(w6, 6, 32, p2(-30));
    u->a1 = gs(w6, 38, 24, p2(-50));
    u->dtls = static_cast<int>(gs(w6, 62, 8, 1));
    u->t0t = static_cast<int>(gus(w6, 70, 8, 3600));
    u->wn0t = gu(w6, 78, 8);
    u->wnlsf = gu(w6, 86, 8);
    u->dn = gu(w6, 94, 3);
    u->dtlsf = static_cast<int>(gs(w6, 97, 8, 1));
    *tow = static_cast<int>(gus(w6, 105, 20, 1));
    return true;
}

bool decode_word10(const uint8_t w10[128], Ggto* g) {
    if (word_type(w10) != 10) return false;
    const int wn0g = gu(w10, 122, 6);
    g->a0g = gs(w10, 86, 16, p2(-35));
    g->a1g = gs(w10, 102, 12, p2(-51));
    g->t0g = static_cast<int>(gus(w10, 114, 8, 3600));
    g->wn0g = wn0g;
    // all-ones in all four GGTO fields = GGTO not available (SPEC 5.5)
    g->ok = !(gu(w10, 86, 16) == 0xFFFF && gu(w10, 102, 12) == 0xFFF && gu(w10, 114, 8) == 0xFF && wn0g == 0x3F);
    return true;
}

bool decode_word0(const uint8_t w0[128], int* wn, int* tow) {
    if (word_type(w0) != 0 || gu(w0, 6, 2) != 2) return false;   // time field '10' = WN / TOW valid
    *wn = gu(w0, 96, 12);
    *tow = static_cast<int>(gus(w0, 108, 20, 1));
    return true;
}

void get_alm(const uint8_t* w, int sp, Alm* a) {
    a->ok = true;
    a->svid = gu(w, sp, 6);
    a->dsqrta = gs(w, sp + 6, 13, p2(-9));
    a->e = gus(w, sp + 19, 11, p2(-16));
    a->omega = gs(w, sp + 30, 16, p2(-15)) * SC;
    a->di = gs(w, sp + 46, 11, p2(-14)) * SC;
    a->omega0 = gs(w, sp + 57, 16, p2(-15)) * SC;
    a->omegadot = gs(w, sp + 73, 11, p2(-33)) * SC;
    a->m0 = gs(w, sp + 84, 16, p2(-15)) * SC;
}

// one almanac satellite from its two words (Table 39): sv 1 = words 7 + 8, 2 = word 8 + the next
// sub-frame's word 9, 3 = words 9 + 10. The reference time (IODa, WNa, t0a) is word 7's for SV1,
// word 9's for SV2 and SV3 (word 10 has none)
bool decode_alm_sv(int sv, const uint8_t wa[128], const uint8_t wb[128], Alm* a) {
    static const int TYPES[4][2] = {{0, 0}, {7, 8}, {8, 9}, {9, 10}};
    if (sv < 1 || sv > 3 || word_type(wa) != TYPES[sv][0] || word_type(wb) != TYPES[sv][1]) return false;
    const int ioda = gu(wa, 6, 4);
    if (gu(wb, 6, 4) != ioda) return false;   // one batch
    *a = Alm{};
    a->ok = true;
    a->ioda = ioda;
    if (sv == 1) {
        // SVID / dsqrtA / e / omega / di / OMEGA0 / OMEGADOT / M0 in word 7 @22, af / health in word 8 @10
        get_alm(wa, 22, a);
        a->af0 = gs(wb, 10, 16, p2(-19));
        a->af1 = gs(wb, 26, 13, p2(-38));
        a->e5b_hs = gu(wb, 39, 2);
        a->e1b_hs = gu(wb, 41, 2);
        a->wna = gu(wa, 10, 2);
        a->t0a = gus(wa, 12, 10, 600);
    } else if (sv == 2) {
        // SVID@43 .. OMEGADOT@116 in word 8; M0 / af / health in word 9
        a->svid = gu(wa, 43, 6);
        a->dsqrta = gs(wa, 49, 13, p2(-9));
        a->e = gus(wa, 62, 11, p2(-16));
        a->omega = gs(wa, 73, 16, p2(-15)) * SC;
        a->di = gs(wa, 89, 11, p2(-14)) * SC;
        a->omega0 = gs(wa, 100, 16, p2(-15)) * SC;
        a->omegadot = gs(wa, 116, 11, p2(-33)) * SC;
        a->m0 = gs(wb, 22, 16, p2(-15)) * SC;
        a->af0 = gs(wb, 38, 16, p2(-19));
        a->af1 = gs(wb, 54, 13, p2(-38));
        a->e5b_hs = gu(wb, 67, 2);
        a->e1b_hs = gu(wb, 69, 2);
        a->wna = gu(wb, 10, 2);
        a->t0a = gus(wb, 12, 10, 600);
    } else {
        // SVID@71 .. di@117 in word 9; OMEGA0 / OMEGADOT / M0 / af / health in word 10
        a->svid = gu(wa, 71, 6);
        a->dsqrta = gs(wa, 77, 13, p2(-9));
        a->e = gus(wa, 90, 11, p2(-16));
        a->omega = gs(wa, 101, 16, p2(-15)) * SC;
        a->di = gs(wa, 117, 11, p2(-14)) * SC;
        a->omega0 = gs(wb, 10, 16, p2(-15)) * SC;
        a->omegadot = gs(wb, 26, 11, p2(-33)) * SC;
        a->m0 = gs(wb, 37, 16, p2(-15)) * SC;
        a->af0 = gs(wb, 53, 16, p2(-19));
        a->af1 = gs(wb, 69, 13, p2(-38));
        a->e5b_hs = gu(wb, 82, 2);
        a->e1b_hs = gu(wb, 84, 2);
        a->wna = gu(wa, 10, 2);
        a->t0a = gus(wa, 12, 10, 600);
    }
    return true;
}

bool decode_alm(const uint8_t w7[128], const uint8_t w8[128], const uint8_t w9[128], const uint8_t w10[128], Alm a[3]) {
    a[0] = a[1] = a[2] = Alm{};
    if (!nav_inav_impl::decode_alm_sv(1, w7, w8, &a[0]) || !nav_inav_impl::decode_alm_sv(2, w8, w9, &a[1]) ||
        !nav_inav_impl::decode_alm_sv(3, w9, w10, &a[2]))
        return false;
    return a[1].ioda == a[0].ioda && a[2].ioda == a[0].ioda;
}

// ---- the OSNMA engine built from the options ----
std::string root_hex_of(const osnma::MerkleRoot& r) {
    char b[65];
    for (int i = 0; i < 32; i++) snprintf(b + 2 * i, 3, "%02X", r.x[static_cast<size_t>(i)]);
    return b;
}
// the trust anchors: the compiled-in operational root, then the osnma_root option's - one root,
// or several separated by ',' / ';' / blanks (a renewal's future root next to the current one, or a
// test chain's); the PKID in force when an engine was last replaced as each root's floor
osnma::Config osnma_config(const NavCtx& ctx, OsnmaState* os) {
    osnma::Config c;
    c.roots = {osnma::operational_root()};
    auto it = ctx.opt.find("osnma_root");
    os->root_opt = it != ctx.opt.end() ? it->second : "";
    if (!os->root_opt.empty() && os->root_opt != "0") {
        std::vector<std::string> tok;
        osnma::MerkleRoot r;
        if (osnma::parse_merkle_root(os->root_opt, &r)) {
            tok.push_back(os->root_opt);   // one root, written with blanks / ':' inside
        } else {
            std::string cur;
            for (char ch : os->root_opt + ",") {
                if (ch == ',' || ch == ';' || ch == ' ' || ch == '\t') {
                    if (!cur.empty()) tok.push_back(cur);
                    cur.clear();
                } else {
                    cur += ch;
                }
            }
        }
        for (const std::string& t : tok)
            if (osnma::parse_merkle_root(t, &r)) {
                bool dup = false;
                for (const auto& q : c.roots) dup = dup || q.x == r.x;
                if (!dup) c.roots.push_back(r);
            }
    }
    os->roots_hex.clear();
    for (auto& r : c.roots) {
        os->roots_hex.push_back(root_hex_of(r));
        auto f = os->pkid_floor.find(os->roots_hex.back());
        if (f != os->pkid_floor.end()) r.min_pkid = f->second;
    }
    c.require_rx_time = true;   // a page without a receiver-time estimate authenticates nothing
    return c;
}

// the receiver's GST estimate at the moment a page arrives (ctx->host_t), NaN = unknown
double rx_gst_now(const NavCtx& ctx) {
    if (!std::isfinite(ctx.rx_gst)) return std::numeric_limits<double>::quiet_NaN();
    return ctx.rx_gst + (ctx.host_t - ctx.rx_gst_host);
}

// ---- the decoder ----
constexpr int PART = 250;        // symbols per page part
constexpr double SYM_S = 0.004;  // one E1-B symbol = one 4 ms primary code period
constexpr size_t MAX_SYM = 3 * PART + 16;

// A page sync lock is given up (a false sync - data that looked like the pattern - never recovered
// and the channel decoded nothing for good: 3-6 % of the channel starts on the official test
// vectors' real pages): before its first good page after UNLOCK_FIRST parts that don't decode
// (Viterbi, zero tail) or page CRCs that fail in a row; after it, when the parts' own sync
// patterns stop matching - over the last SYNC_WIN parts their correlation under the lock's
// polarity below SYNC_MIN of their magnitude (a cycle slip that turned the data's polarity, a
// time jump): bad parts alone don't say it at a low Es/N0 (-2 dB: half the pages fail), the
// sync's correlation does (~0.8 there, ~0 off the grid, -1 inverted); and as a backstop after
// UNLOCK_PARTS parts in a row that don't decode
constexpr int UNLOCK_FIRST = 2, UNLOCK_PARTS = 30, SYNC_WIN = 8;
constexpr double SYNC_MIN = 0.25;
// a satellite's data authenticated (ADKD 0 / 12) only by tags over data received this recently
// (s before the decoder's own GST): a result lags the signal by ~65-95 s (ADKD 0) / ~400 s (12)
// printf into a std::string (the status line's and the log's parts)
template <class... A> std::string fmtv(const char* f, A... a) {
    char b[320];
    snprintf(b, sizeof b, f, a...);
    return b;
}

constexpr int64_t AUTH_AGE0_S = 180, AUTH_AGE12_S = 480;
// a satellite whose authenticated data set is replaced by a new one (a new IODnav, every 10 min
// or so): "re-verifying" - its new data is in use, NOT authenticated, until the tags over it verify
// (they come in the sub-frame after the data is complete, their key one sub-frame later: ~65-95 s,
// measured ~95 s on the roof) - for at most REVERIFY_S, then plainly not authenticated (logged)
constexpr double REVERIFY_S = 240;
// the log's lines on a satellite's authentication state after its first: a lapse with the same data
// once it lasts LAPSE_LOG_S (a page or two lost to a calibration burst gives a few seconds), and the
// return after a logged lapse / late new data always; a routine re-authentication after new data at
// most once per satellite per REAUTH_LOG_S
constexpr double REAUTH_LOG_S = 600, LAPSE_LOG_S = 30;

class Inav : public NavDec {
public:
    Inav(int key_, NavCtx* ctx_) : NavDec(key_, ctx_) {}

    void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) override {
        (void)locked_ms;
        push(k, ok ? static_cast<float>(prompt.real()) : 0.0f);
    }
    void gap(int64_t k) override { push(k, 0.0f); }

    bool time_at(int64_t k, double* t) const override {
        if (!have_time_) return false;
        *t = t_ref_ + static_cast<double>(k - k_ref_) * SYM_S;
        return true;
    }
    bool time_known() const override { return have_time_; }
    int64_t ref_epoch() const override { return have_time_ ? k_ref_ : -1; }
    void drop_time() override {
        have_time_ = false;
        unlock();
    }
    void secondary_sync(int64_t, int) override {}   // the CS25 sign is handled by the receiver

    int gps_week() const override { return have_time_ && wn_ >= 0 ? wn_ + GAL_GPS_WEEK_OFF : -1; }
    double time_seen_t() const override { return time_seen_t_; }
    const char* state() const override {
        if (ctx->eph.count(key)) return "ephemeris";
        if (have_time_) return "frame sync";
        if (locked_) return "page sync";
        return "tracking";
    }
    std::vector<std::pair<std::string, std::string>> details() const override {
        std::vector<std::pair<std::string, std::string>> d;
        if (sisa_ >= 0) d.push_back({"SISA", sisa_ == 255 ? "NAPA (no accuracy)" : fmt("%.2f m", sisa_m_)});
        if (health_set_) {
            std::string h = e1b_hs_ == 0 ? "OK" : e1b_hs_ == 1 ? "out of service" : e1b_hs_ == 2 ? "extended operations" : "in test";
            if (e1b_dvs_) h += ", navigation data not guaranteed (DVS)";
            d.push_back({"E1-B health", h});
        }
        if (auth)
            d.push_back({"OSNMA", auth > 0 ? "authenticated" : "FAILED"});
        else if (rev_)
            d.push_back({"OSNMA", "re-verifying new navigation data" + (auth_iod_ >= 0 ? " (IODnav " + std::to_string(auth_iod_) + " was authenticated)" : std::string()) +
                                      " - in use, not authenticated yet"});
        return d;
    }

private:
    std::deque<float> sym_;
    int64_t sym_k0_ = 0;
    bool locked_ = false;
    int64_t part_k0_ = 0;         // epoch of the start of the page part aligned to the lock
    int pol_ = 1;                 // the data polarity resolved by the sync
    int bad_parts_ = 0, bad_pages_ = 0;   // in a row since the lock (UNLOCK_*)
    bool good_since_lock_ = false;
    std::deque<std::pair<double, double>> sync_c_;   // the last SYNC_WIN parts' sync correlation, magnitude
    // the even part held until its odd part comes
    std::vector<uint8_t> even_;   // 120 bits
    int64_t even_k_ = -1;         // its first symbol's epoch
    // collected words per issue for the ephemeris / almanac
    std::map<int, std::array<uint8_t, 128>> words_;   // word type -> the newest 128-bit word
    std::map<int, int64_t> word_k_;                   // ... the even-part epoch it came in
    bool have_time_ = false;
    double time_seen_t_ = -1;   // (time_seen_t: set_time)
    int64_t k_ref_ = -1;
    double t_ref_ = 0;
    int wn_ = -1;
    int sisa_ = -1, e1b_hs_ = -1;
    double sisa_m_ = 0;
    bool health_set_ = false;
    int e1b_dvs_ = 0;
    int frame_run_ = 0;           // consecutive good pages (frame sync confidence)
    // the newest CRC-valid page: its absolute GST and the Host time it came at (the OSNMA "now")
    int64_t page_gst_ = -1;
    double page_t_ = 0;
    double auth_eval_t_ = -1e9;   // update_auth's last run (Host time)
    bool auth_ever_ = false;      // authenticated once (the event log's first "authenticated")
    uint64_t auth_id_ = 0;        // nav_data_id of the data set last authenticated (0: none yet)
    int auth_iod_ = -1;           // ... its IODnav
    bool rev_ = false;            // re-verifying: a new data set after an authenticated one (REVERIFY_S)
    double rev_t0_ = -1;          // since when the data in use is not the authenticated set
    bool rev_late_said_ = false;  // "not authenticated within" logged for this data set
    double lapse_t0_ = -1;        // since when the authenticated data set itself is no longer authenticated
    bool lapse_said_ = false;     // ... logged (LAPSE_LOG_S)
    double state_log_t_ = -1e9;   // the last state line after the first (REAUTH_LOG_S)

    float sym(int64_t k) const { return sym_[static_cast<size_t>(k - sym_k0_)]; }

    void unlock() {
        locked_ = false;
        even_.clear();
        bad_parts_ = bad_pages_ = 0;
        good_since_lock_ = false;
        sync_c_.clear();
    }

    void push(int64_t k, float v) {
        if (!sym_.empty() && k != sym_k0_ + static_cast<int64_t>(sym_.size())) {
            const int64_t nxt = sym_k0_ + static_cast<int64_t>(sym_.size());
            if (k < nxt || k - nxt > PART) {
                sym_.clear();
                unlock();
            } else {
                while (sym_k0_ + static_cast<int64_t>(sym_.size()) < k) sym_.push_back(0.0f);
            }
        }
        if (sym_.empty()) sym_k0_ = k;
        sym_.push_back(v);
        while (sym_.size() > MAX_SYM) {
            sym_.pop_front();
            sym_k0_++;
        }
        // the authentication of the data in use, every second (it lapses without new tags)
        if (ctx->host_t - auth_eval_t_ >= 1.0) update_auth();
        const int64_t end = sym_k0_ + static_cast<int64_t>(sym_.size());   // one past the newest
        if (!locked_) {
            // the sync 0101100000 (both polarities) at p AND p + 250 (the next part), same polarity,
            // and the part between them decoding with its zero tail
            const int64_t p = end - PART - 10;   // the sync at p and at p + 250 (the next part)
            if (p >= sym_k0_ && p + PART + 10 <= end) {
                int pol = sync_pol(p);
                uint8_t part[120];
                if (pol && pol == sync_pol(p + PART) && part_decode(p, pol, part)) {
                    locked_ = true;
                    part_k0_ = p;
                    pol_ = pol;
                    bad_parts_ = bad_pages_ = 0;
                    good_since_lock_ = false;
                }
            }
            return;
        }
        // decode every page part whose 250 symbols are complete, at the lock's grid
        while (locked_ && part_k0_ + PART <= end) {
            if (part_k0_ < sym_k0_) {   // fell out of the ring
                part_k0_ += PART;
                continue;
            }
            decode_part(part_k0_);
            part_k0_ += PART;
        }
    }

    // the sync pattern at epoch p: +1 / -1 = every one of its ten symbols has the pattern's sign
    // (logic 0 -> +1) times that polarity, 0 = not. (A soft |sum| >= 0.8 x the sum of magnitudes
    // let ONE wrong symbol in: random data then matched at p and p + 250 in ~0.3 % of the places)
    int sync_pol(int64_t p) const {
        if (p < sym_k0_ || p + 10 > sym_k0_ + static_cast<int64_t>(sym_.size())) return 0;
        int pos = 0, neg = 0;
        for (int i = 0; i < 10; i++) {
            const double c = (INAV_SYNC[i] ? -1.0 : 1.0) * sym(p + i);
            pos += c > 0;
            neg += c < 0;
        }
        return pos == 10 ? 1 : neg == 10 ? -1 : 0;
    }

    // the page part whose sync starts at p, de-interleaved + Viterbi decoded under polarity pol:
    // false when erased or its tail isn't zero (a mis-sync / noise)
    bool part_decode(int64_t p, int pol, uint8_t part[120]) const {
        float soft[240];
        for (int i = 0; i < 240; i++) soft[i] = static_cast<float>(pol) * sym(p + 10 + i);
        if (inav_part_decode(soft, part).corr <= 0) return false;
        for (int i = 114; i < 120; i++)
            if (part[i]) return false;
        return true;
    }

    void decode_part(int64_t p) {
        // the part's sync under the lock's polarity (UNLOCK_*: the lock still on the parts' grid)
        double c = 0, a = 0;
        for (int i = 0; i < 10 && p + i < sym_k0_ + static_cast<int64_t>(sym_.size()); i++) {
            const double s = sym(p + i);
            c += (INAV_SYNC[i] ? -1.0 : 1.0) * pol_ * s;
            a += std::fabs(s);
        }
        sync_c_.push_back({c, a});
        if (sync_c_.size() > static_cast<size_t>(SYNC_WIN)) sync_c_.pop_front();
        if (good_since_lock_ && sync_c_.size() >= static_cast<size_t>(SYNC_WIN / 2)) {
            double sc = 0, sa = 0;
            for (const auto& [x, y] : sync_c_) {
                sc += x;
                sa += y;
            }
            if (sa > 0 && sc < SYNC_MIN * sa) {
                unlock();
                return;
            }
        }
        uint8_t part[120];
        if (!part_decode(p, pol_, part)) {
            if (++bad_parts_ >= (good_since_lock_ ? UNLOCK_PARTS : UNLOCK_FIRST)) unlock();
            return;
        }
        bad_parts_ = 0;
        if (part[0] == 0) {        // even part
            even_.assign(part, part + 120);
            even_k_ = p;
        } else if (!even_.empty() && p == even_k_ + PART) {   // the odd part right after an even one
            page(even_.data(), part, even_k_);
            even_.clear();
        }
    }

    void page(const uint8_t even[120], const uint8_t odd[120], int64_t evk) {
        if (!inav_page_crc_ok(even, odd)) {
            if (frames > 0) frame_fail++;   // only once we have had a good page (not mis-syncs)
            frame_run_ = 0;
            if (!good_since_lock_ && ++bad_pages_ >= UNLOCK_FIRST) unlock();
            return;
        }
        bad_pages_ = 0;
        good_since_lock_ = true;
        frames++;
        frame_run_++;
        last_frame_t = ctx->host_t;
        // the 128-bit word: even bits 2..113 + odd bits 2..17
        std::array<uint8_t, 128> w{};
        std::memcpy(w.data(), even + 2, 112);
        std::memcpy(w.data() + 112, odd + 2, 16);
        const int wt = word_type(w.data());
        if ((wt >= 0 && wt <= 10) || wt == 16 || (wt >= 17 && wt <= 20)) {
            words_[wt] = w;
            word_k_[wt] = evk;
        }
        // time: word 5 / 6 / 0 give the GST of this even part's first symbol
        int wn = -1, tow = -1;
        Ephem tmp;
        Iono io;
        Utc utc;
        if (wt == 5) {
            nav_inav_impl::decode_word5(w.data(), &tmp, &io);
            wn = tmp.wn;
            tow = static_cast<int>(tmp.tow);
        } else if (wt == 6) {
            nav_inav_impl::decode_word6(w.data(), &utc, &tow);
        } else if (wt == 0) {
            decode_word0(w.data(), &wn, &tow);
        }
        if (tow >= 0) set_time(evk, wn, tow);
        if (have_time_ && wn_ >= 0) {
            page_gst_ = page_gst(evk);
            page_t_ = ctx->host_t;
        }
        // feed the OSNMA engine (CRC-valid nominal page); its 40-bit field = odd bits 18..57
        feed_osnma(odd, w.data());
        // ephemeris / clock / ionosphere / time relations / almanac from the collected words
        collect(wt);
    }

    void set_time(int64_t evk, int wn, int tow) {
        const double t = tow;
        if (have_time_) {
            const double pred = t_ref_ + static_cast<double>(evk - k_ref_) * SYM_S;   // (past the week's end: > WEEK_S)
            const double dt = wrap_week(t - pred);
            if (std::fabs(dt) > 0.5) {
                time_jumps++;
                last_jump_s = dt;
                ctx->notes.push_back(sat_name(key) + fmt(": transmit time jumped %+.3f s (GST)", dt));
            }
            // the week turned since the reference and this word names no week (word 6): the next
            // week - else gps_week() and the OSNMA pages' GST were a week early until word 5 / 0
            if (wn < 0 && wn_ >= 0 && t < pred - WEEK_S / 2) wn_ = (wn_ + 1) % 4096;
        }
        if (wn >= 0) wn_ = wn;
        have_time_ = true;
        time_seen_t_ = ctx->host_t;
        k_ref_ = evk;
        t_ref_ = t;
    }

    // the absolute GST (seconds since GST week 0) of the even part at epoch evk: the reference's
    // week + the time since it (past the week's end before the next time word: the next week)
    int64_t page_gst(int64_t evk) const {
        return static_cast<int64_t>(wn_) * osnma::GST_WEEK_S + std::llround(t_ref_ + static_cast<double>(evk - k_ref_) * SYM_S);
    }

    void feed_osnma(const uint8_t odd[120], const uint8_t w[128]) {
        if (osnma_off(*ctx)) return;
        inav::OsnmaState& os = osnma_state(*ctx);
        if (!os.eng) {
            os.eng = std::make_unique<osnma::Engine>(osnma_config(*ctx, &os));
            ctx->log.push_back("OSNMA: engine started (" + std::to_string(os.roots_hex.size()) + " Merkle root(s): the operational one" +
                               (os.roots_hex.size() > 1 ? " + osnma_root's)" : ")"));
        }
        if (page_gst_ < 0 || page_t_ != ctx->host_t) return;   // the page's GST is needed (even if the receiver time is unknown)
        osnma::Page p;
        p.svid = prn;
        p.gst = page_gst_;
        bits_pack(w, 128, p.word.data());   // the 128-bit word -> 16 bytes MSB-first
        // OSNMA field = odd bits 18..57 (8 HKROOT bits + 32 MACK bits) -> 5 bytes
        uint8_t of[40];
        std::memcpy(of, odd + 18, 40);
        bits_pack(of, 40, p.osnma.data());
        p.rx_gst = rx_gst_now(*ctx);
        // GNSS_OSNMA_PAGES=<file>: every page given to the engine, for tools/osnma_replay.cpp (offline)
        static FILE* const page_log = getenv("GNSS_OSNMA_PAGES") ? fopen(getenv("GNSS_OSNMA_PAGES"), "w") : nullptr;
        if (page_log) {
            fprintf(page_log, "P %d %lld %.3f %.3f ", p.svid, static_cast<long long>(p.gst), p.rx_gst, ctx->host_t);
            for (uint8_t v : p.word) fprintf(page_log, "%02X", v);
            fputc(' ', page_log);
            for (uint8_t v : p.osnma) fprintf(page_log, "%02X", v);
            fputc('\n', page_log);
        }
        os.eng->add_page(p);
    }

    // the newest word of type a and of type b, b received after a by at most max_s
    bool pair_of(int a, int b, double max_s) const {
        auto ia = word_k_.find(a), ib = word_k_.find(b);
        if (ia == word_k_.end() || ib == word_k_.end()) return false;
        const int64_t d = ib->second - ia->second;
        return d > 0 && static_cast<double>(d) * SYM_S <= max_s;
    }

    void collect(int wt) {
        // ephemeris: words 1-4 of one issue, with word 5 (health, BGD) - without it the health
        // is unknown (stored as healthy before): words 1-4 and 5 are 2 s apart in the nominal sub-frame
        if (words_.count(1) && words_.count(2) && words_.count(3) && words_.count(4) && words_.count(5)) {
            Ephem e;
            Iono io;
            if (nav_inav_impl::decode_eph(words_[1].data(), words_[2].data(), words_[3].data(), words_[4].data(), &e) &&
                nav_inav_impl::decode_word5(words_[5].data(), &e, &io))
                store_eph(e);
        }
        // GST-UTC (word 6) -> leap second into ctx->tr
        if (words_.count(6)) {
            Utc u;
            int tw;
            // (only from a satellite whose word 5 says healthy: CTTC 2013's IOV satellites in test said 35)
            Ephem h;
            Iono io;
            const bool healthy = words_.count(5) && nav_inav_impl::decode_word5(words_[5].data(), &h, &io) && h.e1b_hs == 0 && h.e1b_dvs == 0;
            if (healthy && nav_inav_impl::decode_word6(words_[6].data(), &u, &tw) && u.dtls > 0 && u.dtls < 60) note_leap(ctx->tr, u.dtls, key, 2);
        }
        // GGTO (word 10) -> ctx->tr (the cross-system time check)
        if (words_.count(10)) {
            Ggto g;
            if (nav_inav_impl::decode_word10(words_[10].data(), &g) && g.ok && have_time_ && wn_ >= 0) {
                ctx->tr.ggto = true;
                ctx->tr.ggto_a0 = g.a0g;
                ctx->tr.ggto_a1 = g.a1g;
                ctx->tr.ggto_t0 = g.t0g;
                ctx->tr.ggto_wn = g.wn0g;
            }
        }
        // almanac (Table 39) -> ctx->alm, each satellite from its own pair of words: SV1 = words
        // 7 + 8 of a sub-frame, SV2 = word 8 + word 9 of the NEXT sub-frame, SV3 = words 9 + 10 of
        // that one. (The newest of words 7-10 combined put the next batch's SV2 elements with the
        // last batch's M0 / af every other sub-frame: half the almanacs wrong, up to 59,000 km)
        if (wn_ < 0) return;
        auto put = [&](int sv, int a, int b) {
            Alm x;
            if (!nav_inav_impl::decode_alm_sv(sv, words_[a].data(), words_[b].data(), &x) || x.svid < 1 || x.svid > 36) return;
            const int k = sat_key(Sys::GAL, x.svid);
            Eph ae = alm_to_eph(x, k, wn_);
            ae.t_complete = ctx->host_t;
            ctx->alm[k] = ae;
        };
        if (wt == 8 && pair_of(7, 8, 20)) put(1, 7, 8);
        if (wt == 10 && pair_of(9, 10, 20)) put(3, 9, 10);
        if (wt == 9 && pair_of(8, 9, 45)) put(2, 8, 9);
    }

    void store_eph(const Ephem& e) {
        sisa_ = e.sisa;
        sisa_m_ = sisa_metres(e.sisa);
        e1b_hs_ = e.e1b_hs;
        e1b_dvs_ = e.e1b_dvs;
        health_set_ = true;
        // health: E1-B HS != 0 or DVS set -> out of the fix
        const int health = (e.e1b_hs != 0 || e.e1b_dvs != 0 || e.sisa == 255) ? 1 : 0;
        Eph ne = to_eph(e, key, wn_);
        ne.health = health;
        ne.t_complete = ctx->host_t;
        const Eph* o = ctx->eph.count(key) ? &ctx->eph[key] : nullptr;
        if (o && o->iode == e.iodnav) {
            const bool same = o->toe == ne.toe && o->sqrta == ne.sqrta && o->m0 == ne.m0 && o->e == ne.e &&
                              o->omega0 == ne.omega0 && o->i0 == ne.i0 && o->af0 == ne.af0 && o->af1 == ne.af1;
            if (!same) {
                eph_mismatch++;
                ctx->notes.push_back(sat_name(key) + fmt(": ephemeris changed without a new issue of data (IODnav %.0f)", e.iodnav));
            }
        } else {
            ctx->notes.push_back(sat_name(key) + (o ? ": new ephemeris (IODnav " : ": ephemeris decoded (IODnav ") +
                                 std::to_string(e.iodnav) + ")" + (health ? " UNHEALTHY" : ""));
            ctx->log.push_back(sat_name(key) + ": I/NAV eph " + fields_text(e));
        }
        ctx->eph[key] = ne;
        update_auth();
    }

    // SISA index -> metres (SPEC 5.4, Tables 89-90)
    static double sisa_metres(int n) {
        if (n <= 49) return n * 0.01;
        if (n <= 74) return 0.50 + (n - 50) * 0.02;
        if (n <= 99) return 1.00 + (n - 75) * 0.04;
        if (n <= 125) return 2.00 + (n - 100) * 0.16;
        return 0;   // 126-254 spare, 255 NAPA
    }

    // is the navigation data IN USE (the newest words 1-5, the ephemeris stored from them)
    // authenticated NOW: tags (ADKD 0, or ADKD 12 = slow MAC of the same words) over exactly these
    // words, received within AUTH_AGE*_S before this decoder's own GST - re-evaluated every second
    // and at every new ephemeris, so it lapses when the tags stop (OSNMA stripped), when the data
    // changes (a new IODnav, or spoofed words), on an alert / Don't use / stale status / a revoked
    // chain (the engine's data_authenticated() says no then). -1 while this satellite's tags fail
    // (two sub-frames in a row, lately); else 0. (It was set once and never cleared: a satellite
    // stayed "authenticated" on spoofed data after OSNMA was stripped)
    void update_auth() {
        auth_eval_t_ = ctx->host_t;
        int a = 0;
        int adkd = 0;
        uint64_t id = 0;   // the data set in use (nav_data_id; 0: words 1-5 not all held)
        const inav::OsnmaState* os = find_osnma(*ctx);
        if (os && os->eng && !osnma_off(*ctx) && prn >= 1 && prn <= osnma::MAX_SVID && page_gst_ >= 0) {
            bool have = true;
            uint8_t ww[5][16];
            for (int i = 0; i < 5 && have; i++) {
                auto it = words_.find(i + 1);
                have = it != words_.end();
                if (have) bits_pack(it->second.data(), 128, ww[i]);
            }
            // now: the newest page's GST, run on by the Host clock while no page comes
            const int64_t now = page_gst_ + static_cast<int64_t>(std::floor(std::max(0.0, ctx->host_t - page_t_)));
            if (have) {
                const uint8_t* wp[5] = {ww[0], ww[1], ww[2], ww[3], ww[4]};
                id = osnma::nav_data_id(0, wp);
                if (os->eng->data_authenticated(prn, 0, id, now, AUTH_AGE0_S)) a = 1;
                else if (os->eng->data_authenticated(prn, 12, id, now, AUTH_AGE12_S)) {
                    a = 1;
                    adkd = 12;
                }
            }
            if (a == 0) {
                const osnma::AdkdState& s0 = os->eng->state(prn, 0);
                const osnma::AdkdState& s12 = os->eng->state(prn, 12);
                if ((s0.fail_run >= 2 && s0.fail_gst >= 0 && now - s0.fail_gst <= AUTH_AGE0_S) ||
                    (s12.fail_run >= 2 && s12.fail_gst >= 0 && now - s12.fail_gst <= AUTH_AGE12_S))
                    a = -1;
            }
        }
        const Eph* e = ctx->eph.count(key) ? &ctx->eph.at(key) : nullptr;
        const int iod = e ? e->iode : -1;
        const std::string iods = iod >= 0 ? ", IODnav " + std::to_string(iod) : std::string();
        if (a > 0 && (!auth_ever_ || auth < 0)) {
            ctx->notes.push_back(sat_name(key) + ": OSNMA authenticated (ADKD " + std::to_string(adkd) + iods + ")");
        } else if (a > 0 && auth == 0 && (lapse_said_ || rev_late_said_)) {
            // back after a logged lapse / a late new data set: always said
            ctx->notes.push_back(sat_name(key) + ": OSNMA authenticated again (ADKD " + std::to_string(adkd) + iods +
                                 fmtv(") after %.0f s without", ctx->host_t - (lapse_said_ ? lapse_t0_ : rev_t0_)));
            state_log_t_ = ctx->host_t;
        } else if (a > 0 && auth == 0 && auth_ever_ && rev_t0_ >= 0 && id != auth_id_ && ctx->host_t - state_log_t_ >= REAUTH_LOG_S) {
            // the routine one: a new data set's own tags (every IODnav change, ~10 min)
            ctx->notes.push_back(sat_name(key) + ": OSNMA authenticated again (ADKD " + std::to_string(adkd) + iods +
                                 fmtv(": new navigation data, verified %.0f s after it came) - logged once per 10 min per satellite", ctx->host_t - rev_t0_));
            state_log_t_ = ctx->host_t;
        }
        if (a > 0) {
            auth_ever_ = true;
            auth_id_ = id;
            auth_iod_ = iod;
            rev_t0_ = -1;
            rev_late_said_ = false;
            lapse_t0_ = -1;
            lapse_said_ = false;
        } else if (a == 0 && auth_ever_ && id != 0 && id == auth_id_) {
            // lost with the SAME data: no verified tag over it lately (tags stopped / pages lost), or
            // the status / chain no longer allows it - not a scheduled data change
            if (lapse_t0_ < 0) lapse_t0_ = ctx->host_t;
            if (!lapse_said_ && ctx->host_t - lapse_t0_ >= LAPSE_LOG_S) {
                ctx->notes.push_back(sat_name(key) + ": OSNMA authentication lapsed" + iods +
                                     fmtv(" unchanged, for %.0f s: no verified tag over it in 3 min, or the OSNMA status no longer allows it", ctx->host_t - lapse_t0_));
                lapse_said_ = true;
            }
        } else if (a < 0) {
            lapse_t0_ = -1;
        }
        // re-verifying: the data in use is a new set after an authenticated one - used for the fix
        // as any data is (OSNMA never removes a satellite from the fix), shown NOT authenticated
        rev_ = false;
        if (a == 0 && auth_ever_ && auth_id_ != 0 && id != 0 && id != auth_id_) {
            if (rev_t0_ < 0) rev_t0_ = ctx->host_t;
            if (ctx->host_t - rev_t0_ <= REVERIFY_S) {
                rev_ = true;
            } else if (!rev_late_said_) {
                ctx->notes.push_back(sat_name(key) + ": OSNMA: new navigation data" + iods + fmtv(" not authenticated within %.0f min", REVERIFY_S / 60) +
                                     (auth_iod_ >= 0 ? " (IODnav " + std::to_string(auth_iod_) + " was)" : std::string()) + " - in use, unauthenticated");
                rev_late_said_ = true;
            }
        }
        auth = a;
        auth_by = a ? "OSNMA" : "";
        if (prn >= 1 && prn <= osnma::MAX_SVID && find_osnma(*ctx)) osnma_state(*ctx).sat_auth[prn] = {rev_ ? 2 : a, ctx->host_t};
    }
};

std::unique_ptr<NavDec> make(int key, NavCtx* ctx) { return std::make_unique<Inav>(key, ctx); }

// ---- selftest: the word codec round trips + the Eph conversion ----
bool selftest(std::string* why) {
    Message m{};
    Ephem& e = m.eph;
    e.iodnav = 76;
    e.toe = 276000;
    e.toc = 276000;
    e.m0 = -0.8052339;
    e.e = 2.367169e-4;
    e.sqrta = 5440.605188;
    e.omega0 = -0.39377868;
    e.i0 = 0.30826303;
    e.omega = -0.14688964;
    e.idot = -8.2536644e-11;
    e.omegadot = -1.8151241e-9;
    e.dn = 1.1546035e-9;
    e.cuc = -1.1958182e-6;
    e.cus = 4.2580068e-6;
    e.crc = 254.40625;
    e.crs = -23.96875;
    e.cic = -3.1664968e-8;
    e.cis = -3.7252903e-8;
    e.af0 = 5.5898738e-5;
    e.af1 = 2.1742608e-12;
    e.af2 = 0;
    e.sisa = 107;
    e.svid = 2;
    e.bgd_e1e5a = -9.3132257e-10;
    e.bgd_e1e5b = -1.8626451e-9;
    e.e1b_hs = 0;
    e.wn = 1251;
    e.tow = 277217;
    uint8_t w1[128], w2[128], w3[128], w4[128], w5[128];
    nav_inav_impl::encode_word(1, m, 2, 0, 0, w1);
    nav_inav_impl::encode_word(2, m, 2, 0, 0, w2);
    nav_inav_impl::encode_word(3, m, 2, 0, 0, w3);
    nav_inav_impl::encode_word(4, m, 2, 0, 0, w4);
    nav_inav_impl::encode_word(5, m, 2, 0, 0, w5);
    Ephem g{};
    Iono io{};
    if (!nav_inav_impl::decode_eph(w1, w2, w3, w4, &g) || !nav_inav_impl::decode_word5(w5, &g, &io)) {
        *why = "I/NAV word decode failed";
        return false;
    }
    auto near = [](double a, double b, double tol) { return std::fabs(a - b) <= tol; };
    const bool ok = g.iodnav == 76 && g.svid == 2 && g.wn == 1251 && g.sisa == 107 && g.e1b_hs == 0 &&
                    near(g.toe, 276000, 60) && near(g.m0, e.m0, SC * p2(-31)) && near(g.e, e.e, p2(-33)) &&
                    near(g.sqrta, e.sqrta, p2(-19)) && near(g.i0, e.i0, SC * p2(-31)) && near(g.crc, e.crc, p2(-5)) &&
                    near(g.af0, e.af0, p2(-34)) && near(g.bgd_e1e5b, e.bgd_e1e5b, p2(-32)) &&
                    near(io.ai0, 0, 999);
    // encode(decode(x)) bit-exact
    uint8_t x1[128];
    Message m2{};
    m2.eph = g;
    nav_inav_impl::encode_word(1, m2, 0, 0, 0, x1);
    const bool rt = std::memcmp(w1, x1, 128) == 0;
    // Eph: the Galileo Kepler path, BGD(E1,E5b) as tgd, GPS week = GST + 1024
    const Eph ne = to_eph(g, sat_key(Sys::GAL, 2), g.wn);
    const bool eph_ok = ne.sys == Sys::GAL && ne.msg == EphMsg::OTHER && !ne.geo && ne.tgd == g.bgd_e1e5b &&
                        ne.week == 1251 && near(ne.sqrta, e.sqrta, 1e-6);
    // an almanac round trip (words 7-10)
    Message ma{};
    for (int s = 1; s <= 3; s++) {
        Alm& a = ma.alm[s];
        a.svid = s;
        a.ioda = 5;
        a.wna = 1;
        a.t0a = 277200;
        a.dsqrta = -2.0 - 0.5 * s;   // 13-bit at 2^-9: +-7.998 m^0.5 about sqrt(29.6e6)
        a.e = 1.5e-4;
        a.omega = 0.3 * s;
        a.di = 0.01;
        a.omega0 = -0.2 * s;
        a.omegadot = -6e-9;
        a.m0 = 0.4 * s;
        a.af0 = 1e-4;
        a.af1 = 1e-12;
    }
    ma.alm[2].t0a = ma.alm[3].t0a = 277800;   // SV2 / SV3: word 9's reference time, not word 7's
    uint8_t aw7[128], aw8[128], aw9[128], aw10[128];
    nav_inav_impl::encode_word(7, ma, 1, 2, 3, aw7);
    nav_inav_impl::encode_word(8, ma, 1, 2, 3, aw8);
    nav_inav_impl::encode_word(9, ma, 1, 2, 3, aw9);
    nav_inav_impl::encode_word(10, ma, 1, 2, 3, aw10);
    Alm da[3], bad;
    const bool alm_ok = nav_inav_impl::decode_alm(aw7, aw8, aw9, aw10, da) && da[0].svid == 1 && da[1].svid == 2 && da[2].svid == 3 &&
                        near(da[0].dsqrta, -2.5, p2(-9)) && near(da[1].m0, 0.8, SC * p2(-15)) && near(da[2].m0, 1.2, SC * p2(-15)) &&
                        da[0].t0a == 277200 && da[1].t0a == 277800 && da[2].t0a == 277800 &&
                        !nav_inav_impl::decode_alm_sv(2, aw7, aw9, &bad) && !nav_inav_impl::decode_alm_sv(3, aw8, aw10, &bad);
    if (!ok || !rt || !eph_ok || !alm_ok) {
        *why = std::string("Galileo I/NAV: ") + (!ok ? "word field " : "") + (!rt ? "encode/decode " : "") +
               (!eph_ok ? "Eph " : "") + (!alm_ok ? "almanac " : "") + "round trip differs";
        return false;
    }
    *why = "Galileo I/NAV word types 1-10 field + Eph + almanac round trips";
    return true;
}

const NavReg reg_nav_inav(Sig::GAL_E1, make);
const SelftestReg st_nav_inav("nav_inav", selftest);

}  // namespace nav_inav_impl
}  // namespace

// ---- out-of-namespace definitions (nav_inav.hpp, used by the generator and decoder.cpp) ----
namespace inav {

OsnmaState::OsnmaState() = default;
OsnmaState::~OsnmaState() = default;

OsnmaState& osnma_state(NavCtx& ctx) { return ctx.kept_state<OsnmaState>(); }
const OsnmaState* find_osnma(const NavCtx& ctx) { return ctx.find_kept_state<OsnmaState>(); }
bool osnma_off(const NavCtx& ctx) {
    auto it = ctx.opt.find("osnma");
    return it != ctx.opt.end() && it->second == "0";
}
int sends_osnma(const NavCtx& ctx, int prn) {
    const OsnmaState* os = find_osnma(ctx);
    return os && os->eng ? os->eng->sends_osnma(prn) : -1;
}
int osnma_needs_data(const NavCtx& ctx) {
    if (osnma_off(ctx)) return 0;
    const OsnmaState* os = find_osnma(ctx);
    return os && os->eng ? os->eng->needs_data() : 2;
}
void osnma_root_changed(NavCtx& ctx) {
    OsnmaState& os = osnma_state(ctx);
    auto it = ctx.opt.find("osnma_root");
    const std::string v = it != ctx.opt.end() ? it->second : "";
    if (!os.eng || v == os.root_opt) return;
    // the key in force stays its root's floor: a replayed DSM-PKR of an older (revoked) key of that
    // tree isn't accepted by the new engine ([RG] 4.2.2)
    const osnma::Summary s = os.eng->summary();
    if (s.pkid >= 0 && s.root >= 0 && s.root < static_cast<int>(os.roots_hex.size())) {
        int& f = os.pkid_floor[os.roots_hex[static_cast<size_t>(s.root)]];
        f = std::max(f, s.pkid);
    }
    os.eng.reset();   // rebuilt with the new roots at the next page
    os.sat_auth.clear();
    os.held.clear();
    os.chain_t = -1;
}

void encode_word(int wt, const Message& m, int sv1, int sv2, int sv3, uint8_t w128[128]) {
    nav_inav_impl::encode_word(wt, m, sv1, sv2, sv3, w128);
}
bool decode_eph(const uint8_t w1[128], const uint8_t w2[128], const uint8_t w3[128], const uint8_t w4[128], Ephem* e) {
    return nav_inav_impl::decode_eph(w1, w2, w3, w4, e);
}
bool decode_word5(const uint8_t w5[128], Ephem* e, Iono* io) { return nav_inav_impl::decode_word5(w5, e, io); }
bool decode_word6(const uint8_t w6[128], Utc* u, int* tow) { return nav_inav_impl::decode_word6(w6, u, tow); }
bool decode_word10(const uint8_t w10[128], Ggto* g) { return nav_inav_impl::decode_word10(w10, g); }
bool decode_word0(const uint8_t w0[128], int* wn, int* tow) { return nav_inav_impl::decode_word0(w0, wn, tow); }
bool decode_alm_sv(int sv, const uint8_t wa[128], const uint8_t wb[128], Alm* a) { return nav_inav_impl::decode_alm_sv(sv, wa, wb, a); }
bool decode_alm(const uint8_t w7[128], const uint8_t w8[128], const uint8_t w9[128], const uint8_t w10[128], Alm a[3]) {
    return nav_inav_impl::decode_alm(w7, w8, w9, w10, a);
}
int word_type(const uint8_t w[128]) { return nav_inav_impl::word_type(w); }

Eph to_eph(const Ephem& e, int key, int gal_week) {
    Eph o;
    o.key = key;
    o.sys = Sys::GAL;
    o.msg = EphMsg::OTHER;
    o.kind = Eph::Kind::KEPLER;
    o.toe = e.toe;
    o.toc = e.toc;
    o.sqrta = e.sqrta;
    o.e = e.e;
    o.i0 = e.i0;
    o.omega0 = e.omega0;
    o.omega = e.omega;
    o.m0 = e.m0;
    o.dn = e.dn;
    o.idot = e.idot;
    o.omegadot = e.omegadot;
    o.cuc = e.cuc;
    o.cus = e.cus;
    o.crc = e.crc;
    o.crs = e.crs;
    o.cic = e.cic;
    o.cis = e.cis;
    o.af0 = e.af0;
    o.af1 = e.af1;
    o.af2 = e.af2;
    o.tgd = e.bgd_e1e5b;   // the single-frequency E1 user: BGD(E1,E5b) (Eq. 17)
    o.week = gal_week;
    o.iode = e.iodnav;
    o.iodc = e.iodnav;
    o.ura = e.sisa;
    return o;
}

Eph alm_to_eph(const Alm& a, int key, int gal_week) {
    Eph o;
    o.key = key;
    o.sys = Sys::GAL;
    o.msg = EphMsg::OTHER;
    o.kind = Eph::Kind::KEPLER;
    const double sqrtan = std::sqrt(A_NOMINAL);
    o.sqrta = sqrtan + a.dsqrta;
    o.e = a.e;
    o.i0 = I_NOMINAL * (M_PI / 180.0) + a.di;
    o.omega0 = a.omega0;
    o.omega = a.omega;
    o.m0 = a.m0;
    o.omegadot = a.omegadot;
    o.af0 = a.af0;
    o.af1 = a.af1;
    o.toe = a.t0a;
    o.toc = a.t0a;
    o.week = gal_week;
    return o;
}

// how long a finding is kept as a spoofing hint after the engine reported it (a hint not sent
// again expires in 15 s): tag / key / MACSEQ failures come once a sub-frame (30 s) while forged;
// a failed DSM-KROOT / DSM-PKR is said once per content, then "still being broadcast" once per
// sub-frame that brings a block of it - held while that goes on
constexpr double HOLD_FAIL_S = 45, HOLD_DSM_S = 90;
// "absent": OSNMA in force but nothing authenticated for this long (all tags / slow MAC only - a
// new IODnav, the first data after the chain came into force, need ~1-2 / ~7 min)
constexpr double ABSENT_ALL_S = 300, ABSENT_SLOW_S = 720;
constexpr double SEEN_KEEP_S = 1800;   // OSNMA received this recently and now gone from every satellite: a sign
constexpr double STRIP_SURE_S = 600;   // ... of weight 2 once it has been gone this long (1 before)
// ... after this many sub-frames without it on any satellite: genuine broadcasts have up to 3 (the
// satellites sending it hand over - Galmon December 2023 / July 2025 logs: 7 such gaps of 60-90 s)
constexpr int STRIP_SFS = 5;
constexpr double KEY_GAP_S = 120;      // TESLA keys verified with no longer gaps: the MACKs arrive
// "withheld": of the satellite sub-frames with OSNMA in the last WITHHELD_SFS processed, at least
// WITHHELD_MIN and WITHHELD_FRAC had a page that came (CRC-valid) with its OSNMA field zero. The
// TESLA key is the same on every satellite: stopping it means withholding on all of them (one page
// zeroed everywhere: 38 of 38 in 5 min); genuine broadcasts (Galmon July 2025): at most 8 of 40 -
// satellites taking up OSNMA, page 1 - otherwise ~0.5 %, spread over the pages
constexpr int WITHHELD_SFS = 10, WITHHELD_MIN = 6;
constexpr double WITHHELD_FRAC = 0.5;

// printf into a std::string (the status line's parts)
template <class... A> std::string fmtv(const char* f, A... a) {
    char b[320];
    snprintf(b, sizeof b, f, a...);
    return b;
}

void osnma_tick(NavCtx& ctx, bool galileo, std::vector<std::pair<std::string, std::string>>* facts) {
    using namespace osnma;
    if (facts) facts->clear();
    if (!find_osnma(ctx)) return;
    OsnmaState& os = osnma_state(ctx);
    const double now = ctx.host_t;
    if (osnma_off(ctx) || !os.eng) {
        os.authenticated = false;
        os.sv_auth = 0;
        os.held.clear();
        return;
    }
    Engine& e = *os.eng;
    const Summary s0 = e.summary();
    // a renewal of the Merkle tree announced (CPKS = NMT, signed): the new tree's DSM-PKR fails
    // against roots without its root - expected, not a forgery (add the new root to osnma_root)
    auto nmt = [&](const Summary& s) { return s.cpks == 6 && s.header_verified; };
    auto hold = [&](const char* check, int k, int w, const std::string& text, double secs, bool replace) {
        for (OsnmaState::Held& h : os.held)
            if (h.check == check && h.key == k && (replace || h.text == text)) {
                h.text = text;
                h.weight = w;
                h.until = std::max(h.until, now + secs);
                return;
            }
        os.held.push_back({check, k, w, text, now + secs});
    };
    for (const Event& ev : e.take_events()) {
        // events worth the decoder's log; the rest (page counters) stay inside
        if (ev.type == Ev::PkrVerified) os.pkr_unknown = false;
        switch (ev.type) {
        case Ev::PkrVerified:
        case Ev::KrootVerified:
        case Ev::PkInForce:
        case Ev::ChainInForce:
        case Ev::ChainRevoked:
        case Ev::MerkleRenewal:
        case Ev::AlertMessage:
        case Ev::DontUse:
        case Ev::NmaStale:
        case Ev::TimeSync:
            ctx.notes.push_back("OSNMA: " + ev.text);
            break;
        case Ev::TagFailed:
        case Ev::KeyFailed:
        case Ev::MacseqFailed:
        case Ev::KeyDisagree: {
            // in a MACK whose Tag0 verified NMAS = Don't use: the system's own word that nothing is
            // to be used (the revoked chain's last MACK, 13 Dec 2023) - logged only
            if (ev.dont_use) {
                ctx.notes.push_back("OSNMA: " + ev.text);
                break;
            }
            ctx.notes.push_back("⚠ OSNMA: " + ev.text);
            const int k = ev.blame ? ev.blame : ev.svid;
            // weight 3, every one: genuine broadcasts gave none in 430,000 tags (Galmon December 2023 +
            // July 2025, an independent verifier and OSNMAlib agreeing - the 11 "failures" were the
            // station's log filing page 15 as page 8: word type 16, sent in both, names no time, README)
            hold("osnma_fail", k ? sat_key(Sys::GAL, k) : 0, 3, "OSNMA: " + ev.text, HOLD_FAIL_S, false);
            break;
        }
        case Ev::PkrFailed:
            if (nmt(s0)) {
                if (!os.nmt_noted)
                    ctx.notes.push_back("OSNMA: " + ev.text + " - a Merkle tree renewal is announced (CPKS = NMT): add the new tree's "
                                        "root to osnma_root (comma-separated) to keep authenticating after it");
                os.nmt_noted = true;
                break;
            }
            os.pkr_unknown = true;
            if (now - os.pkr_note_t >= 600) {   // (in the log once in 10 min)
                ctx.notes.push_back("OSNMA: " + ev.text + " - a Merkle tree this receiver doesn't know (renewed?): add its root to "
                                    "osnma_root to authenticate under it (a forged key can't pass the proof either)");
                os.pkr_note_t = now;
            }
            break;
        case Ev::KrootFailed:
            ctx.notes.push_back("⚠ OSNMA: " + ev.text);
            hold("osnma_kroot", 0, 3, "OSNMA: " + ev.text, HOLD_DSM_S, true);
            break;
        case Ev::DsmFailRepeat: {
            const bool pkr = ev.id >= 12;   // DSM IDs 12-15: DSM-PKR
            if (pkr) break;                 // (an unknown tree's DSM-PKR, still broadcast: noted above)
            const char* check = pkr ? "osnma_pkr" : "osnma_kroot";
            bool had = false;
            for (const OsnmaState::Held& h : os.held) had = had || h.check == check;
            hold(check, 0, 3, "OSNMA: " + ev.text, HOLD_DSM_S, !had);
            if (now - os.repeat_note_t >= 600) {   // (in the log once in 10 min)
                ctx.notes.push_back("⚠ OSNMA: " + ev.text);
                os.repeat_note_t = now;
            }
            break;
        }
        default: break;
        }
    }
    const Summary s = e.summary();
    if (nmt(s)) os.held.erase(std::remove_if(os.held.begin(), os.held.end(), [](const OsnmaState::Held& h) { return h.check == "osnma_pkr"; }),
                              os.held.end());
    for (auto it = os.held.begin(); it != os.held.end();) {
        if (it->until < now) {
            it = os.held.erase(it);
            continue;
        }
        ctx.hints.push_back({it->check, it->key, it->weight, it->text});
        ++it;
    }
    // the satellites whose data in use is authenticated now: the decoders' verdicts (a decoder
    // gone - its satellite lost - gives none after 5 s)
    // (2: re-verifying a new data set - not authenticated, counted apart)
    int n_auth = 0, n_rev = 0;
    for (auto it = os.sat_auth.begin(); it != os.sat_auth.end();) {
        if (now - it->second.second > 5) {
            it = os.sat_auth.erase(it);
            continue;
        }
        n_auth += it->second.first == 1;
        n_rev += it->second.first == 2;
        ++it;
    }
    os.authenticated = n_auth > 0;
    os.sv_auth = n_auth;
    os.last_sf = s.last_sf;
    if (n_auth) os.auth_t = now;
    // "OSNMA absent": a sign (2) only with a usable receiver time (time_level 0: nothing can
    // authenticate - not the signal's fault), Galileo pages being processed and OSNMA usable:
    //  - broadcast, its chain in force, TESLA keys verified all along (the MACKs complete enough to
    //    check tags: pages lost - weak signals, a station log's gaps - can't make keys) OR pages
    //    arriving with their OSNMA field withheld (a spoofer zeroing the key's last page stops the keys
    //    and, with the DSM's last byte, the DSM-KROOT: "stale" excuses nothing then), but no
    //    satellite authenticated for ABSENT_*_S (a cold start's first tags and every new IODnav take
    //    a minute or two: no alarm then - slow MAC only, with the receiver clock 15-165 s off, counts
    //    ADKD 12)
    //  - received in force within SEEN_KEEP_S and now on no satellite for STRIP_SFS sub-frames (stripped)
    if (s.keys_ok != os.keys_prev) {
        if (now - os.key_t > KEY_GAP_S) os.key_run_t = now;
        os.keys_prev = s.keys_ok;
        os.key_t = now;
    }
    if (s.last_sf != os.sf_prev) {
        os.sf_prev = s.last_sf;
        os.sf_t = now;
        os.no_osnma_sfs = s.sv_osnma == 0 ? os.no_osnma_sfs + 1 : 0;
        os.sf_marks.push_back({s.sf_osnma, s.sf_withheld, s.sf_lost, s.withheld_slot});
        while (static_cast<int>(os.sf_marks.size()) > WITHHELD_SFS + 1) os.sf_marks.pop_front();
    }
    // OSNMA fields WITHHELD (pages received with their field zero) - unlike pages lost to a weak signal
    // they stop the keys / the DSM-KROOT on purpose, so neither "no keys" nor "stale" excuses them
    int64_t w_osn = 0, w_held = 0, w_lost = 0;
    int w_page = 0;
    if (os.sf_marks.size() >= 2) {
        const OsnmaState::SfMark &a = os.sf_marks.front(), &b = os.sf_marks.back();
        w_osn = b.osn - a.osn;
        w_held = b.held - a.held;
        w_lost = b.lost - a.lost;
        int64_t most = 0;
        for (int j = 0; j < 15; j++)
            if (b.slot[j] - a.slot[j] > most) {
                most = b.slot[j] - a.slot[j];
                w_page = j + 1;
            }
    }
    const bool withheld = w_held >= WITHHELD_MIN && static_cast<double>(w_held) >= WITHHELD_FRAC * static_cast<double>(w_osn);
    if (s.chain && s.sv_osnma > 0) {
        if (os.chain_t < 0) os.chain_t = now;
    } else if (s.sv_osnma > 0) {
        os.chain_t = -1;
    }
    if (s.sv_osnma > 0 && (s.chain || n_auth)) os.seen_t = now;
    const bool flowing = now - os.sf_t <= 90;
    if (galileo && flowing && !s.dont_use && !s.alert && (!s.nma_stale || withheld) && s.time_level >= 1) {
        const double since = std::max({os.chain_t, os.auth_t, os.key_run_t});
        const double grace = s.time_level >= 2 ? ABSENT_ALL_S : ABSENT_SLOW_S;
        const bool keys = now - os.key_t <= KEY_GAP_S;
        char b[260];
        if (s.sv_osnma > 0 && os.chain_t >= 0 && (keys || withheld) && !n_auth && now - since >= grace) {
            if (withheld && !keys)
                snprintf(b, sizeof b, "Galileo OSNMA is broadcast with its key chain in force, but pages arrive with their OSNMA field withheld (zero; "
                                      "%lld of %lld satellite sub-frames in %d min, mostly page %d) and no satellite's data has authenticated for %.0f min (forged?)",
                         static_cast<long long>(w_held), static_cast<long long>(w_osn), WITHHELD_SFS / 2, w_page, (now - since) / 60);
            else
                snprintf(b, sizeof b, "Galileo OSNMA is broadcast with its key chain in force, but no satellite's data has authenticated for %.0f min (stripped / forged?)",
                         (now - since) / 60);
            ctx.hints.push_back({"osnma_absent", 0, 2, b});
        } else if (s.sv_osnma == 0 && os.no_osnma_sfs >= STRIP_SFS && now - os.seen_t <= SEEN_KEEP_S) {
            // (a sign only after STRIP_SURE_S: on 2025-07-08 every satellite really sent zeros in
            // the OSNMA field for ~2 minutes - a hint until then)
            snprintf(b, sizeof b, "Galileo OSNMA was received %.0f min ago but no satellite carries it now (stripped?)", (now - os.seen_t) / 60);
            ctx.hints.push_back({"osnma_absent", 0, now - os.seen_t >= STRIP_SURE_S ? 2 : 1, b});
        }
    }
    if (facts) {
        // what is being collected, what it waits for, and from how many satellites (OSNMA comes
        // from a subset of the Galileo satellites, [SIS] 1: on the roof's sky 1-3 of the 3-5 tracked)
        auto blocks = [](const char* what, int have, int nb) {
            if (nb && have >= nb) return fmtv("%s complete", what);
            return nb ? fmtv("%s %d of %d blocks", what, have, nb) : fmtv("%s %d block(s)", what, have);
        };
        // which satellites send it, named while the list is short (the page and the log said only how many)
        std::string senders = s.sv_osnma_10min ? fmtv("%d satellite(s) sending OSNMA", s.sv_osnma_10min)
                                               : std::string("no satellite sending OSNMA in 10 min");
        if (s.sv_osnma_10min > 0 && s.sv_osnma_10min <= 8) {
            senders += ":";
            for (int sv = 1; sv < 64; sv++)
                if ((s.sv_osnma_10min_mask >> sv) & 1u) senders += fmtv(" E%02d", sv);
        }
        std::string st;
        if (s.alert) st = "⚠ Alert Message - OSNMA stopped";
        else if (s.dont_use) st = "Don't use (authentication unavailable)";
        else if (s.nma_stale)
            st = fmtv("suspended: the key chain's status not re-checked for %.0f min (a DSM-KROOT is needed hourly) - ",
                      s.kroot_gst >= 0 ? static_cast<double>(s.last_sf - s.kroot_gst) / 60 : 0.0) +
                 blocks("DSM-KROOT", s.kroot_blocks, s.kroot_nb) + " · " + senders;
        else if (n_auth > 0)
            st = std::to_string(n_auth) + " satellite(s) authenticated" + (n_rev ? fmtv(", %d re-verifying new navigation data", n_rev) : std::string());
        else if (n_rev > 0)
            st = fmtv("%d satellite(s) re-verifying new navigation data (authenticated before; a new data set's tags verify ~1-1.5 min after it)", n_rev);
        else if (s.time_level == 0 && s.sv_osnma > 0) st = "no receiver time: nothing can be authenticated (pc_clock off - osnma_cold_start for a recording)";
        else if (s.chain) st = "key in force, waiting for tags";
        else if (s.pks > 0) st = "public key held, waiting for the key chain: " + blocks("DSM-KROOT", s.kroot_blocks, s.kroot_nb) + " · " + senders;
        else if (os.pkr_unknown) st = "the DSM-PKR is of a Merkle tree not in osnma_root (renewed?): nothing can be authenticated";
        else if (s.last_sf < 0) st = "waiting for Galileo navigation pages";
        else if (s.osnma_sf < 0) st = "no satellite sending OSNMA received yet (only some Galileo satellites send it)";
        else {
            // no public key: it is broadcast only in the DSM-PKR, 30 min every 6 h from 00:00 GST
            // ([SIS] 5.4) - a receiver started outside that window waits for the next one (GST =
            // GPS time, UTC + 18 s)
            const int64_t tod = s.last_sf % 86400, in6 = tod % 21600;
            std::string win;
            if (in6 < 1800) {
                win = fmtv("the public key is being broadcast now (until %02d:30 GST)", static_cast<int>(tod / 3600));
                if (s.pkr_blocks || s.pkr_nb) win += ": " + blocks("DSM-PKR", s.pkr_blocks, s.pkr_nb);
            } else {
                const int64_t left = 21600 - in6;
                win = fmtv("the public key is broadcast 30 min every 6 h: next at %02d:00 GST, in %d h %02d min",
                           static_cast<int>(((tod + left) % 86400) / 3600), static_cast<int>(left / 3600), static_cast<int>(left % 3600 / 60));
            }
            st = "waiting for the public key - " + win + " · " +
                 (s.kroot_wait_pkid >= 0 ? fmtv("DSM-KROOT complete, needs PKID %d", s.kroot_wait_pkid) : blocks("DSM-KROOT", s.kroot_blocks, s.kroot_nb)) +
                 " · " + senders;
        }
        if (s.pkid >= 0) {
            char b[64];
            if (s.chain_cid >= 0) snprintf(b, sizeof b, " · PKID %d, chain %d", s.pkid, s.chain_cid);
            else snprintf(b, sizeof b, " · PKID %d", s.pkid);
            st += b;
        }
        if (os.roots_hex.size() > 1) st += " · " + std::to_string(os.roots_hex.size() - 1) + " extra root(s)";
        facts->push_back({"OSNMA", st});
        if (s.tags_ok || s.tags_fail) {
            char b[96];
            snprintf(b, sizeof b, "%lld verified, %lld failed", static_cast<long long>(s.tags_ok), static_cast<long long>(s.tags_fail));
            facts->push_back({"OSNMA tags", b});
        }
        if (withheld) {
            char b[160];
            snprintf(b, sizeof b, "⚠ %lld of %lld satellite sub-frames in %d min with a page's OSNMA field zero (mostly page %d; pages lost in %lld)",
                     static_cast<long long>(w_held), static_cast<long long>(w_osn), WITHHELD_SFS / 2, w_page, static_cast<long long>(w_lost));
            facts->push_back({"OSNMA withheld", b});
        }
    }
}

std::string fields_text(const Ephem& e) {
    char b[700];
    snprintf(b, sizeof b,
             "IODnav %d toe %.0f %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g "
             "af %.17g %.17g %.17g bgd %.17g %.17g sisa %d hs %d",
             e.iodnav, e.toe, e.m0, e.e, e.sqrta, e.omega0, e.i0, e.omega, e.idot, e.omegadot, e.dn, e.cuc, e.cus, e.crc,
             e.crs, e.cic, e.cis, e.af0, e.af1, e.af2, e.bgd_e1e5a, e.bgd_e1e5b, e.sisa, e.e1b_hs);
    return b;
}

}  // namespace inav

}  // namespace gnss
