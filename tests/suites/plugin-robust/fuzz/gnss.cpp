// GNSS: every navigation message behind its parity / CRC, then the orbits, clocks and time relations it gives
#include "fuzz.hpp"
#include "gnss/nav_bcnav1.cpp"
#include "gnss/nav_cnav2.cpp"
#include "gnss/nav_d1d2.cpp"
#include "gnss/nav_glo.cpp"
#include "gnss/nav_inav.cpp"
#include "gnss/nav_irn.cpp"
#include "gnss/nav_irn_l1.cpp"
#include "gnss/nav_lnav.cpp"
#include "gnss/nav_sbas.cpp"
#include "gnss/osnma.hpp"
using namespace gnss;

static void use(NavCtx& c, double t) {
    for (auto* m : {&c.eph, &c.alm})
        for (auto& [k, e] : *m) {
            Vec3 p, v;
            double dt;
            sat_pos(e, t, &p, &dt, &v);
            sat_clock(e, t);
            eph_stale(e, t);
        }
    for (int s = 0; s < NUM_SYS; s++) gpst_to_sys(static_cast<Sys>(s), sys_to_gpst(static_cast<Sys>(s), t, c.tr), c.tr);
    klobuchar(c.iu, 0.5, 0.5, 1, 0.5, t);
    for (const auto& n : c.notes) FuzzHost::text("note", n);
    for (const auto& h : c.hints) FuzzHost::text("hint", h.text);
    for (const auto& n : c.log) FuzzHost::text("log", n);
    c.notes.clear(), c.hints.clear(), c.log.clear();
}
template <class T> static T* dec(NavCtx& c, Sig s, int key, int prn) {
    static std::map<int, std::unique_ptr<NavDec>> m;
    auto& d = m[static_cast<int>(s) * 10000 + key];
    if (!d) d = make_navdec(s, key, prn, &c);
    return static_cast<T*>(d.get());
}
// Galileo OSNMA: pages of 1 - 4 satellites; the DSM blocks, tags and keys in them are the input's
static void osnma_pages(In& in) {
    static osnma::Engine e;
    static int64_t sf = 1267ll * 604800 / 30;
    if (in.u8() & 1) e.reset();
    const int nma = in.u8();
    while (in.left()) {
        const int k = in.u8(), sats = 1 + (k & 3);
        const auto block = in.bytes(1 + 15 * 5);   // DSM ID + block number, then HKROOT / MACK of the 15 pages
        const auto words = in.bytes(16);
        sf += k & 4 ? 1 + (k >> 4) : 1;
        for (int pg = 0; pg < 15; pg++)
            for (int s = 1; s <= sats; s++) {
                osnma::Page p;
                p.svid = s;
                p.gst = sf * 30 + 2 * pg + 1;
                p.rx_gst = static_cast<double>(p.gst + 2);
                p.word = {};
                std::copy(words.begin(), words.end(), p.word.begin());
                p.word[0] = static_cast<uint8_t>((pg + 1) << 2 | (words[0] & 3));
                std::copy_n(block.begin() + 1 + 5 * pg, 5, p.osnma.begin());
                if (pg == 0) p.osnma[0] = static_cast<uint8_t>(nma);
                if (pg == 1) p.osnma[0] = static_cast<uint8_t>((block[0] & 0xF0) | ((block[0] + s) & 15));
                e.add_page(p);
            }
    }
    e.flush();
    for (const auto& v : e.take_events()) FuzzHost::text("osnma", v.text);
    e.summary();
}
void fuzz_one(In& in) {
    static NavCtx c;
    static uint64_t bit_at = 0;
    static int64_t k_at = 0;
    const int first = in.u8();
    if (first >= 0xC0) return osnma_pages(in);
    if (first & 1) c.reset();
    while (in.left()) {
        const int kind = in.u8(), sv = 1 + (kind >> 4) % 3;
        c.host_t += kind & 0x80 ? 6 : 1;
        switch (kind & 15) {
            case 0: case 1: case 2: {   // GPS / QZSS LNAV: subframes with their parity
                const bool q = (kind & 15) == 2;
                auto* d = dec<nav_lnav_impl::Lnav>(c, q ? Sig::QZS_CA : Sig::GPS_CA, sat_key(q ? Sys::QZSS : Sys::GPS, sv), q ? 192 + sv : sv);
                static uint32_t tow = 0;
                const int sf = kind & 0x40 ? in.u8() % 5 : static_cast<int>(tow % 5);
                tow = (tow / 5 * 5 + static_cast<uint32_t>(sf) + (kind & 0x40 ? 5u : 1u)) % 100800;
                const auto b = in.bytes(24);
                unsigned prev = 0;
                for (int w = 0; w < 10; w++) {
                    uint32_t v = w == 0 ? 0x8B0000u : w == 1 ? tow << 7 | ((tow + 100799) % 5 + 1) << 2
                                        : static_cast<uint32_t>(b[3 * (w - 2)] << 16 | b[3 * (w - 2) + 1] << 8 | b[3 * (w - 2) + 2]);
                    const uint32_t s = w == 1 || w == 9 ? lnav_encode_nib(v & ~3u, prev) : lnav_encode(v, prev);
                    prev = s & 3;
                    for (int i = 29; i >= 0; i--) d->nav_bit(s >> i & 1, true, bit_at), bit_at += 20;
                }
                break;
            }
            case 3: case 4: {   // Galileo I/NAV
                auto* d = dec<nav_inav_impl::Inav>(c, Sig::GAL_E1, sat_key(Sys::GAL, sv), sv);
                auto e = in.bits(120), o = in.bits(120);
                if (kind & 0x40)
                    for (int i = 0; i < 6; i++) e[2 + i] = (kind & 15 ? sv + 1 + (kind >> 7) * 4 : 0) >> (5 - i) & 1;
                e[0] = 0, o[0] = 1, e[1] = o[1] = 0;
                inav_page_put_crc(e.data(), o.data());
                d->page(e.data(), o.data(), k_at += 500);
                break;
            }
            case 5: case 6: {   // BeiDou D1 / D2
                const bool geo = (kind & 15) == 6;
                auto* d = dec<nav_d1d2_impl::D1D2>(c, Sig::BDS_B1I, sat_key(Sys::BDS, geo ? sv : 10 + sv), geo ? sv : 10 + sv);
                const auto L = in.bits(300);
                const int fr = 1 + in.u8() % 5, sow = static_cast<int>(in.u32() % 604800);
                if (geo) d->d2_content(L.data(), fr, sow, true);
                else d->d1_content(L.data(), fr, sow, true);
                break;
            }
            case 7: case 8: {   // GLONASS strings
                auto* d = dec<nav_glo_impl::GloNav>(c, Sig::GLO_G1, glo_fcn_key(sv), sv);
                const auto s = in.bits(86);
                d->string_done(s.data(), GloHam::OK, k_at += 2000, 20, false);
                break;
            }
            case 9: {   // NavIC L5
                auto* d = dec<nav_irn_impl::IrnL5>(c, Sig::IRN_L5, sat_key(Sys::IRN, sv), sv);
                auto b = in.bits(292);
                irn_l5_put_crc(b.data());
                uint8_t sym[600];
                irn_l5_encode(b.data(), sym);
                d->syms_.clear();
                for (uint8_t x : sym) d->syms_.push_back(x ? -1.0f : 1.0f);
                d->sym_k0_ = static_cast<decltype(d->sym_k0_)>(k_at += 12000);
                d->frame_search(0);
                break;
            }
            case 10: {   // NavIC L1
                auto* d = dec<nav_irn_l1_impl::IrnL1>(c, Sig::IRN_L1, sat_key(Sys::IRN, 1 + sv), 1 + sv);
                uint8_t sym[1800];
                const auto a = in.bits(576), b = in.bits(250);
                irn_l1_encode(1 + in.u8(), a.data(), b.data(), sym, ILV_IRN_L1_ICD);
                d->syms_.assign(1800, 0);
                for (int i = 0; i < 1800; i++) d->syms_[static_cast<size_t>(i)] = sym[i] ? -1.0f : 1.0f;
                d->k_first_ = k_at += 1800;
                d->frame(k_at);
                break;
            }
            case 11: {   // GPS L1C CNAV-2
                auto* d = dec<nav_cnav2_impl::Cnav2>(c, Sig::GPS_L1C, sat_key(Sys::GPS, 10 + sv), 10 + sv);
                uint8_t sym[1800];
                const auto a = in.bits(576), b = in.bits(250);
                cnav2_encode(in.u16() % 400, a.data(), b.data(), sym);
                d->buf_.clear();
                for (int i = 0; i < 1800; i++) d->buf_.push_back(sym[i] ? -1.0f : 1.0f);
                d->frame(k_at += 1800);
                break;
            }
            case 12: {   // BeiDou B-CNAV1
                auto* d = dec<nav_bcnav1_impl::Bcnav1>(c, Sig::BDS_B1C, sat_key(Sys::BDS, 20 + sv), 20 + sv);
                const auto a = in.bits(600), b = in.bits(264);
                FrameResult r;
                r.sf1 = in.u8() % 200, r.sf1_corr = 1, r.prn = 20 + sv, r.ok2 = !(kind & 0x40), r.ok3 = true;
                d->job_.s = k_at += 1800, d->job_.synced = true, d->job_.post = 1;
                d->job_.buf.assign(1800, 1.0f);
                d->frame_done(r, a.data(), b.data());
                break;
            }
            default: {   // SBAS, QZSS SLAS
                const bool l1s = (kind & 15) == 15;
                auto* d = dec<nav_sbas_impl::SbasDec>(c, l1s ? Sig::QZS_L1S : Sig::SBAS_L1, l1s ? sat_key(Sys::QZSS, sv) : sat_key(Sys::SBAS, 119 + sv), l1s ? 183 + sv : 119 + sv);
                static const int MT[] = {0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 12, 17, 18, 24, 25, 26, 27, 28, 62, 47, 48, 49, 50, 51};
                auto m = in.bits(250);
                if (kind & 0x40)
                    for (int i = 0, t = MT[in.u8() % 24]; i < 6; i++) m[8 + i] = t >> (5 - i) & 1;
                sbas_msg_put_crc(m.data());
                d->message(m.data(), static_cast<int>(k_at / 1000 % 3), k_at += 1000, 0);
            }
        }
        for (double t : {0.0, 302400.0, 604799.0}) use(c, t);
    }
}
