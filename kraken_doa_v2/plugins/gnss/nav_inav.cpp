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

bool decode_alm(const uint8_t w7[128], const uint8_t w8[128], const uint8_t w9[128], const uint8_t w10[128], Alm a[3]) {
    if (word_type(w7) != 7 || word_type(w8) != 8 || word_type(w9) != 9 || word_type(w10) != 10) return false;
    const int ioda = gu(w7, 6, 4);
    if (gu(w8, 6, 4) != ioda || gu(w9, 6, 4) != ioda || gu(w10, 6, 4) != ioda) return false;
    a[0] = a[1] = a[2] = Alm{};
    const int wna = gu(w7, 10, 2);
    const double t0a = gus(w7, 12, 10, 600);
    // SV1: SVID / dsqrtA / e / omega / di / OMEGA0 / OMEGADOT / M0 in word 7 @22, af in word 8 @10
    get_alm(w7, 22, &a[0]);
    a[0].af0 = gs(w8, 10, 16, p2(-19));
    a[0].af1 = gs(w8, 26, 13, p2(-38));
    a[0].e5b_hs = gu(w8, 39, 2);
    a[0].e1b_hs = gu(w8, 41, 2);
    a[0].ioda = ioda;
    a[0].wna = wna;
    a[0].t0a = t0a;
    // SV2: SVID@43 .. OMEGADOT@116 in word 8; M0 / af / health in word 9
    a[1].ok = true;
    a[1].svid = gu(w8, 43, 6);
    a[1].dsqrta = gs(w8, 49, 13, p2(-9));
    a[1].e = gus(w8, 62, 11, p2(-16));
    a[1].omega = gs(w8, 73, 16, p2(-15)) * SC;
    a[1].di = gs(w8, 89, 11, p2(-14)) * SC;
    a[1].omega0 = gs(w8, 100, 16, p2(-15)) * SC;
    a[1].omegadot = gs(w8, 116, 11, p2(-33)) * SC;
    a[1].m0 = gs(w9, 22, 16, p2(-15)) * SC;
    a[1].af0 = gs(w9, 38, 16, p2(-19));
    a[1].af1 = gs(w9, 54, 13, p2(-38));
    a[1].e5b_hs = gu(w9, 67, 2);
    a[1].e1b_hs = gu(w9, 69, 2);
    a[1].ioda = ioda;
    a[1].wna = gu(w9, 10, 2);
    a[1].t0a = gus(w9, 12, 10, 600);
    // SV3: SVID@71 .. di@117 in word 9; OMEGA0 / OMEGADOT / M0 / af / health in word 10
    a[2].ok = true;
    a[2].svid = gu(w9, 71, 6);
    a[2].dsqrta = gs(w9, 77, 13, p2(-9));
    a[2].e = gus(w9, 90, 11, p2(-16));
    a[2].omega = gs(w9, 101, 16, p2(-15)) * SC;
    a[2].di = gs(w9, 117, 11, p2(-14)) * SC;
    a[2].omega0 = gs(w10, 10, 16, p2(-15)) * SC;
    a[2].omegadot = gs(w10, 26, 11, p2(-33)) * SC;
    a[2].m0 = gs(w10, 37, 16, p2(-15)) * SC;
    a[2].af0 = gs(w10, 53, 16, p2(-19));
    a[2].af1 = gs(w10, 69, 13, p2(-38));
    a[2].e5b_hs = gu(w10, 82, 2);
    a[2].e1b_hs = gu(w10, 84, 2);
    a[2].ioda = ioda;
    a[2].wna = wna;
    a[2].t0a = t0a;
    return true;
}

// ---- the OSNMA engine built from the options ----
osnma::Config osnma_config(const NavCtx& ctx, std::string* root_hex) {
    osnma::Config c;
    *root_hex = "";
    auto it = ctx.opt.find("osnma_root");
    if (it != ctx.opt.end() && !it->second.empty() && it->second != "0") {
        osnma::MerkleRoot r;
        if (osnma::parse_merkle_root(it->second, &r)) {
            c.roots = {r};
            *root_hex = it->second;
        }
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
        locked_ = false;
        even_.clear();
        last_pol_ = 0;
    }
    void secondary_sync(int64_t, int) override {}   // the CS25 sign is handled by the receiver

    int gps_week() const override { return have_time_ && wn_ >= 0 ? wn_ + GAL_GPS_WEEK_OFF : -1; }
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
        return d;
    }

private:
    std::deque<float> sym_;
    int64_t sym_k0_ = 0;
    bool locked_ = false;
    int64_t part_k0_ = 0;         // epoch of the start of the page part aligned to the lock
    int pol_ = 1;                 // the data polarity resolved by the sync
    // the even part held until its odd part comes
    std::vector<uint8_t> even_;   // 120 bits
    int64_t even_k_ = -1;         // its first symbol's epoch
    int last_pol_ = 0;
    // collected words per issue for the ephemeris / almanac
    std::map<int, std::array<uint8_t, 128>> words_;   // word type -> the newest 128-bit word
    std::map<int, int64_t> word_k_;                   // ... the even-part epoch it came in
    bool have_time_ = false;
    int64_t k_ref_ = -1;
    double t_ref_ = 0;
    int wn_ = -1;
    int sisa_ = -1, e1b_hs_ = -1;
    double sisa_m_ = 0;
    bool health_set_ = false;
    int e1b_dvs_ = 0;
    int frame_run_ = 0;           // consecutive good pages (frame sync confidence)

    static std::string fmt(const char* f, double v) {
        char b[64];
        snprintf(b, sizeof b, f, v);
        return b;
    }

    float sym(int64_t k) const { return sym_[static_cast<size_t>(k - sym_k0_)]; }

    void push(int64_t k, float v) {
        if (!sym_.empty() && k != sym_k0_ + static_cast<int64_t>(sym_.size())) {
            const int64_t nxt = sym_k0_ + static_cast<int64_t>(sym_.size());
            if (k < nxt || k - nxt > PART) {
                sym_.clear();
                locked_ = false;
                even_.clear();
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
        const int64_t end = sym_k0_ + static_cast<int64_t>(sym_.size());   // one past the newest
        if (!locked_) {
            // the sync 0101100000 (both polarities) at p AND p + 250 (the next part), same polarity
            const int64_t p = end - PART - 10;   // the sync at p and at p + 250 (the next part)
            if (p >= sym_k0_ && p + PART + 10 <= end) {
                int pol = sync_pol(p);
                if (pol && pol == sync_pol(p + PART)) {
                    locked_ = true;
                    part_k0_ = p;
                    pol_ = pol;
                }
            }
            return;
        }
        // decode every page part whose 250 symbols are complete, at the lock's grid
        while (part_k0_ + PART <= end) {
            if (part_k0_ < sym_k0_) {   // fell out of the ring
                part_k0_ += PART;
                continue;
            }
            decode_part(part_k0_);
            part_k0_ += PART;
        }
    }

    // the sync pattern correlation at epoch p: +1 / -1 polarity of a clean match, 0 = none.
    // INAV_SYNC level = 1 - 2 * bit (logic 0 -> +1); the data prompt carries the pol
    int sync_pol(int64_t p) const {
        if (p < sym_k0_ || p + 10 > sym_k0_ + static_cast<int64_t>(sym_.size())) return 0;
        double c = 0, a = 0;
        for (int i = 0; i < 10; i++) {
            const double lvl = INAV_SYNC[i] ? -1.0 : 1.0;
            const double s = sym(p + i);
            c += lvl * s;
            a += std::fabs(s);
        }
        if (a <= 0 || std::fabs(c) < 0.8 * a) return 0;   // all ten symbols agree (hard match region)
        return c > 0 ? 1 : -1;
    }

    void decode_part(int64_t p) {
        float soft[240];
        for (int i = 0; i < 240; i++) soft[i] = pol_ * sym(p + 10 + i);
        uint8_t part[120];
        if (inav_part_decode(soft, part).corr <= 0) return;   // erased
        for (int i = 114; i < 120; i++)
            if (part[i]) return;   // the tail must be zero (a mis-sync / noise)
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
            return;
        }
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
        // feed the OSNMA engine (CRC-valid nominal page); its 40-bit field = odd bits 18..57
        feed_osnma(odd, w.data(), evk);
        // ephemeris / clock / ionosphere / time relations / almanac from the collected words
        collect();
    }

    void set_time(int64_t evk, int wn, int tow) {
        if (wn >= 0) wn_ = wn;
        const double t = tow;
        if (have_time_) {
            const double pred = t_ref_ + static_cast<double>(evk - k_ref_) * SYM_S;
            const double dt = wrap_week(t - pred);
            if (std::fabs(dt) > 0.5) {
                time_jumps++;
                last_jump_s = dt;
                ctx->notes.push_back(sat_name(key) + fmt(": transmit time jumped %+.3f s (GST)", dt));
            }
        }
        have_time_ = true;
        k_ref_ = evk;
        t_ref_ = t;
    }

    void feed_osnma(const uint8_t odd[120], const uint8_t w[128], int64_t evk) {
        inav::OsnmaState& os = ctx->state<inav::OsnmaState>();
        if (os.off) return;
        if (!os.eng) {
            os.eng = std::make_unique<osnma::Engine>(osnma_config(*ctx, &os.root_hex));
            ctx->log.push_back("OSNMA: engine started" + (os.root_hex.empty() ? std::string(" (operational Merkle root)") : " (root override)"));
        }
        if (!have_time_) return;   // the page's GST is needed (even if the receiver time is unknown)
        osnma::Page p;
        p.svid = prn;
        p.gst = static_cast<int64_t>(wn_) * osnma::GST_WEEK_S + k_ref_to_tow(evk);
        bits_pack(w, 128, p.word.data());   // the 128-bit word -> 16 bytes MSB-first
        // OSNMA field = odd bits 18..57 (8 HKROOT bits + 32 MACK bits) -> 5 bytes
        uint8_t of[40];
        std::memcpy(of, odd + 18, 40);
        bits_pack(of, 40, p.osnma.data());
        p.rx_gst = rx_gst_now(*ctx);
        os.eng->add_page(p);
    }
    // the absolute GST (seconds since GST week 0) of the even part at epoch evk
    int64_t k_ref_to_tow(int64_t evk) const {
        double t;
        time_at(evk, &t);
        double tt = std::fmod(t, WEEK_S);
        if (tt < 0) tt += WEEK_S;
        return static_cast<int64_t>(std::llround(tt));
    }

    void collect() {
        // ephemeris: words 1-4 of one issue
        if (words_.count(1) && words_.count(2) && words_.count(3) && words_.count(4)) {
            Ephem e;
            if (nav_inav_impl::decode_eph(words_[1].data(), words_[2].data(), words_[3].data(), words_[4].data(), &e) && words_.count(5)) {
                Iono io;
                nav_inav_impl::decode_word5(words_[5].data(), &e, &io);
                store_eph(e, io);
            } else if (nav_inav_impl::decode_eph(words_[1].data(), words_[2].data(), words_[3].data(), words_[4].data(), &e)) {
                store_eph(e, Iono{});
            }
        }
        // GST-UTC (word 6) -> leap second into ctx->tr
        if (words_.count(6)) {
            Utc u;
            int tw;
            if (nav_inav_impl::decode_word6(words_[6].data(), &u, &tw) && !ctx->tr.leap_known && u.dtls > 0 && u.dtls < 60) {
                ctx->tr.leap = u.dtls;
                ctx->tr.leap_known = true;
            }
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
        // almanac (words 7-10) -> ctx->alm
        if (words_.count(7) && words_.count(8) && words_.count(9) && words_.count(10)) {
            Alm a[3];
            if (nav_inav_impl::decode_alm(words_[7].data(), words_[8].data(), words_[9].data(), words_[10].data(), a) && wn_ >= 0)
                for (const Alm& x : a)
                    if (x.svid >= 1 && x.svid <= 36) {
                        const int k = sat_key(Sys::GAL, x.svid);
                        Eph ae = alm_to_eph(x, k, wn_);
                        ae.t_complete = ctx->host_t;
                        ctx->alm[k] = ae;
                    }
        }
    }

    void store_eph(const Ephem& e, const Iono& io) {
        (void)io;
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
        update_auth(e);
    }

    // SISA index -> metres (SPEC 5.4, Tables 89-90)
    static double sisa_metres(int n) {
        if (n <= 49) return n * 0.01;
        if (n <= 74) return 0.50 + (n - 50) * 0.02;
        if (n <= 99) return 1.00 + (n - 75) * 0.04;
        if (n <= 125) return 2.00 + (n - 100) * 0.16;
        return 0;   // 126-254 spare, 255 NAPA
    }

    // this satellite's ephemeris (ADKD 0, or ADKD 12 slow MAC of the same words) authenticated?
    void update_auth(const Ephem& e) {
        inav::OsnmaState& os = ctx->state<inav::OsnmaState>();
        if (os.off || !os.eng) return;
        if (prn < 1 || prn > osnma::MAX_SVID) return;
        // the 16-byte words WT1..WT5 the ephemeris was built from (as received)
        uint8_t ww[5][16];
        const int wt[5] = {1, 2, 3, 4, 5};
        for (int i = 0; i < 5; i++) {
            if (!words_.count(wt[i])) return;
            bits_pack(words_[wt[i]].data(), 128, ww[i]);
        }
        const uint8_t* wp[5] = {ww[0], ww[1], ww[2], ww[3], ww[4]};
        const uint64_t id = osnma::nav_data_id(0, wp);
        const bool a0 = os.eng->data_authenticated(prn, 0, id);
        const bool a12 = os.eng->data_authenticated(prn, 12, id);
        if (a0 || a12) {
            if (auth <= 0) ctx->notes.push_back(sat_name(key) + ": OSNMA authenticated (ADKD 0, IODnav " + std::to_string(e.iodnav) + ")");
            auth = 1;
            auth_by = "OSNMA";
        } else if (os.eng->state(prn, 0).fail_run >= 2) {
            auth = -1;
            auth_by = "OSNMA";
        }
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
    uint8_t aw7[128], aw8[128], aw9[128], aw10[128];
    nav_inav_impl::encode_word(7, ma, 1, 2, 3, aw7);
    nav_inav_impl::encode_word(8, ma, 1, 2, 3, aw8);
    nav_inav_impl::encode_word(9, ma, 1, 2, 3, aw9);
    nav_inav_impl::encode_word(10, ma, 1, 2, 3, aw10);
    Alm da[3];
    const bool alm_ok = nav_inav_impl::decode_alm(aw7, aw8, aw9, aw10, da) && da[0].svid == 1 && da[1].svid == 2 && da[2].svid == 3 &&
                        near(da[0].dsqrta, -2.5, p2(-9)) && near(da[2].m0, 1.2, SC * p2(-15));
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

void osnma_tick(NavCtx& ctx, bool galileo, std::vector<std::pair<std::string, std::string>>* facts) {
    using namespace osnma;
    OsnmaState& os = ctx.state<OsnmaState>();
    if (facts) facts->clear();
    if (os.off || !os.eng) {
        os.authenticated = false;
        os.sv_auth = 0;
        return;
    }
    Engine& e = *os.eng;
    for (const Event& ev : e.take_events()) {
        // events worth the decoder's log; the rest (page counters) stay inside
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
        case Ev::KeyDisagree:
        case Ev::KrootFailed:
        case Ev::PkrFailed: {
            ctx.notes.push_back("⚠ OSNMA: " + ev.text);
            const int k = ev.blame ? ev.blame : ev.svid;
            ctx.hints.push_back({"osnma_fail", k ? sat_key(Sys::GAL, k) : 0, 3, "OSNMA: " + ev.text});
            break;
        }
        default: break;
        }
    }
    const Summary s = e.summary();
    os.authenticated = s.sv_auth > 0;
    os.sv_auth = s.sv_auth;
    os.last_sf = s.last_sf;
    // "OSNMA expected but absent / stripped": Galileo tracked, OSNMA broadcast (a key in force),
    // but no satellite authenticates - a spoofing hint (medium)
    if (galileo && s.sv_osnma > 0 && s.chain && s.sv_auth == 0 && !s.dont_use && !s.alert)
        ctx.hints.push_back({"osnma_absent", 0, 2, "Galileo OSNMA is broadcast but no satellite authenticates (stripped / forged?)"});
    if (facts) {
        std::string st;
        if (s.alert) st = "⚠ Alert Message - OSNMA stopped";
        else if (s.dont_use) st = "Don't use (authentication unavailable)";
        else if (s.nma_stale) st = "stale (no recent KROOT)";
        else if (s.sv_auth > 0) st = std::to_string(s.sv_auth) + " satellite(s) authenticated";
        else if (s.chain) st = "key in force, waiting for tags";
        else if (s.pks > 0) st = "public key held, waiting for the key chain";
        else st = "waiting for the signal (key window up to 6 h)";
        if (s.pkid >= 0) {
            char b[64];
            snprintf(b, sizeof b, " · PKID %d, chain %d", s.pkid, s.chain_cid);
            st += b;
        }
        if (!os.root_hex.empty()) st += " · root override";
        facts->push_back({"OSNMA", st});
        if (s.tags_ok || s.tags_fail) {
            char b[96];
            snprintf(b, sizeof b, "%lld verified, %lld failed", static_cast<long long>(s.tags_ok), static_cast<long long>(s.tags_fail));
            facts->push_back({"OSNMA tags", b});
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
