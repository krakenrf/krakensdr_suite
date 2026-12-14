// QZSS LNAV pages (nav_qzss.hpp): the codec and the reader of every
// parity-checked subframe 4 / 5 of a QZS (an LnavPageReg - the LNAV decoder
// itself is the core's, nav_lnav.cpp, registered for L1C/A and L1C/B)

#include "nav_qzss.hpp"
#include "nav_lnav.hpp"
#include "navdec.hpp"

#include <cmath>
#include <cstdio>
#include <map>

namespace gnss {

namespace {
namespace nav_qzss_impl {

uint32_t get(const uint32_t d[10], int b, int n) {
    const int w = (b - 1) / 30, p = (b - 1) % 30 + 1;
    return (d[w] >> (24 - p - n + 1)) & ((1u << n) - 1);
}
int32_t sget(const uint32_t d[10], int b, int n) {
    uint32_t v = get(d, b, n);
    if (v & (1u << (n - 1))) v |= ~((1u << n) - 1);
    return static_cast<int32_t>(v);
}
void put(uint32_t d[10], int b, int n, uint32_t v) {
    const int w = (b - 1) / 30, p = (b - 1) % 30 + 1;
    const int sh = 24 - p - n + 1;
    const uint32_t m = ((1u << n) - 1) << sh;
    d[w] = (d[w] & ~m) | ((v << sh) & m);
}
uint32_t scaled(double v, double lsb) { return static_cast<uint32_t>(static_cast<int32_t>(std::llround(v / lsb))); }

// the page's TLM / HOW + data ID 3 + SV ID (the rest zero)
void head(int sfid, int tow, int svid, uint32_t d[10]) {
    for (int i = 0; i < 10; i++) d[i] = 0;
    put(d, 1, 8, 0x8B);
    put(d, 31, 17, static_cast<uint32_t>(tow));
    put(d, 50, 3, static_cast<uint32_t>(sfid));
    put(d, 61, 2, 3);
    put(d, 63, 6, static_cast<uint32_t>(svid));
}

// Table 4.1.2-15 / 5.7.1-3: the almanac's reference eccentricity / inclination
double e_ref(int svid) { return qzs_svid_geo(svid) ? 0.0 : 0.06; }
double i_ref(int svid) { return qzs_svid_geo(svid) ? 0.0 : 0.25 * PI; }

// what the page reader keeps per NavCtx (this file's only)
struct State {
    double toa51 = -1;                   // SV ID 51: the almanac epoch ...
    int wna = -1;
    int health51[10] = {};
    std::map<int, double> logged;        // satellite -> the ephemeris (toe + IODE) last written to the debug log
    std::map<int, int> qznma;            // satellite -> QZNMA segments seen
    bool test_told = false;
    std::map<int, std::string> text;     // SV ID 55
};

void page(const uint32_t d[10], int key, NavCtx* ctx) {
    const int svid = qzs_page_svid(d);
    if (svid < 0) return;
    State& s = ctx->state<State>();
    char b[1000];
    // the satellite's ephemeris at full precision, once per issue (the offline
    // tests compare it with the generator's - the core's LNAV decoder stores it)
    if (auto it = ctx->eph.find(key); it != ctx->eph.end()) {
        const Eph& e = it->second;
        const double tag = e.toe * 1000 + e.iode;
        if (s.logged[key] != tag) {
            s.logged[key] = tag;
            snprintf(b, sizeof b,
                     "%s: LNAV ephemeris IODE %d IODC %d health %d URA %d toe %.0f toc %.0f sqrta %.17g e %.17g i0 %.17g omega0 %.17g "
                     "omega %.17g m0 %.17g dn %.17g idot %.17g omegadot %.17g cuc %.17g cus %.17g crc %.17g crs %.17g cic %.17g cis %.17g "
                     "af0 %.17g af1 %.17g af2 %.17g tgd %.17g",
                     sat_name(key).c_str(), e.iode, e.iodc, e.health, e.ura, e.toe, e.toc, e.sqrta, e.e, e.i0, e.omega0, e.omega, e.m0,
                     e.dn, e.idot, e.omegadot, e.cuc, e.cus, e.crc, e.crs, e.cic, e.cis, e.af0, e.af1, e.af2, e.tgd);
            ctx->log.push_back(b);
        }
        // the satellite's health names the signal it sends (L1C/A or L1C/B: the other's
        // bit is 1, nav_lnav.cpp): its own bit set on the one tracked (the MSB clear)
        // = a signal it says it doesn't send - a simulator's, as a rule
        const int h = e.health & 0x3F;
        if (h && !(h & 0x20) && ((h & 0x10) != 0) != ((h & 0x01) != 0))
            ctx->hints.push_back({"qzss_sig", key, 1,
                                  sat_name(key) + ((h & 0x10) ? ": tracked on L1C/A, which its health says it doesn't send (L1C/B)"
                                                              : ": tracked on L1C/B, which its health says it doesn't send (L1C/A)")});
    }
    if (svid == 0) {
        if (!s.test_told) ctx->notes.push_back(sat_name(key) + ": QZSS test-mode page (SV ID 0) - not used");
        s.test_told = true;
        return;
    }
    QzsAlm a;
    if (qzs_alm_parse(d, &a)) {
        Eph e = qzs_alm_eph(a);
        e.t_complete = ctx->host_t;
        const int k = qzs_svid_key(a.svid);
        auto it = ctx->alm.find(k);
        if (it == ctx->alm.end()) {
            snprintf(b, sizeof b, "%s: QZS almanac of %s (toa %.0f s, health %02X)", sat_name(key).c_str(), sat_name(k).c_str(), a.toa, a.health);
            ctx->log.push_back(b);
        }
        ctx->alm[k] = e;
        return;
    }
    double toa;
    int wna, hh[10];
    if (qzs_p51_parse(d, &toa, &wna, hh)) {
        s.toa51 = toa;
        s.wna = wna;
        for (int i = 0; i < 10; i++) s.health51[i] = hh[i];
        return;
    }
    if (svid == 56 || svid == 61) {
        // UTC(NICT) - QZSST: the leap seconds (= GPS's: QZSST = GPST)
        const int dtls = sget(d, 241, 8);
        if (dtls > 0 && dtls < 64) {
            note_leap(ctx->tr, dtls, key, 2);
        }
        return;
    }
    if (svid == 55) {
        // word 3's first 16 bits 0x2929 ("))"): no text - the SV configuration (4.1.2.6.4; real J02 /
        // J03 / J07 in 2025 were logged as the "special message" "))abbboobooo???...")
        const bool cfg = get(d, 69, 16) == 0x2929;
        const std::string t = cfg ? std::string("\x01") : qzs_text_parse(d);
        if (s.text[key] != t) {
            s.text[key] = t;
            ctx->log.push_back(sat_name(key) + (cfg ? ": QZSS SV configuration page (page 55, not text)" : ": QZSS special message \"" + t + "\""));
        }
        return;
    }
    if (svid == 60) s.qznma[key]++;
}

const LnavPageReg reg_nav_qzss_pages(Sys::QZSS, page);

// every page's codec round trip, the almanac's orbit
bool selftest(std::string* why) {
    char b[200];
    QzsAlm a;
    a.svid = 2;
    a.toa = 61440;
    a.e = 0.0752;
    a.i0 = 0.2290 * PI;
    a.omegadot = -2.9e-9;
    a.sqrta = 6493.4;
    a.omega0 = -1.1;
    a.omega = -1.57;
    a.m0 = 2.2;
    a.af0 = -3.1e-4;
    a.af1 = -1.0e-11;
    a.health = 0;
    uint32_t d[10];
    qzs_alm_build(a, 5, 100, d);
    QzsAlm r;
    if (!qzs_alm_parse(d, &r) || r.svid != 2 || std::fabs(r.e - a.e) > 1e-6 || std::fabs(r.i0 - a.i0) > 1e-5 || std::fabs(r.sqrta - a.sqrta) > 1e-3 ||
        std::fabs(r.m0 - a.m0) > 1e-6 || std::fabs(r.af0 - a.af0) > 1e-6 || r.toa != a.toa) {
        *why = "QZS almanac: encode / decode";
        return false;
    }
    // a GEO's e / i are absolute (e_REF = i_REF = 0)
    a.svid = 7;
    a.e = 0.0001;
    a.i0 = 0.02;
    qzs_alm_build(a, 5, 100, d);
    if (!qzs_alm_parse(d, &r) || std::fabs(r.e - a.e) > 1e-6 || std::fabs(r.i0 - a.i0) > 1e-5) {
        *why = "QZS almanac: a GEO's e / i";
        return false;
    }
    const Eph e = qzs_alm_eph(r);
    Vec3 p;
    double dt;
    sat_pos(e, a.toa, &p, &dt);
    const double A = r.sqrta * r.sqrta;
    if (std::fabs(norm(p) - A) > A * r.e + 1e3 || std::fabs(p.z) > 1e3 + A * std::sin(r.i0) || e.key != qzs_svid_key(7) || e.sys != Sys::QZSS) {
        snprintf(b, sizeof b, "QZS almanac orbit: |r| %.0f km", norm(p) / 1e3);
        *why = b;
        return false;
    }
    const int h[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 63};
    int hh[10];
    double toa;
    int wna;
    qzs_p51_build(61440, 0x55, h, 4, 101, d);
    if (!qzs_p51_parse(d, &toa, &wna, hh) || toa != 61440 || wna != 0x55) {
        *why = "QZSS page 51";
        return false;
    }
    for (int i = 0; i < 10; i++)
        if (hh[i] != h[i]) {
            *why = "QZSS page 51 health";
            return false;
        }
    qzs_text_build("KRAKENSDR QZSS TEST", 4, 102, d);
    if (qzs_text_parse(d) != "KRAKENSDR QZSS TEST" || qzs_page_svid(d) != 55) {
        *why = "QZSS page 55 text: \"" + qzs_text_parse(d) + "\"";
        return false;
    }
    IonoUtc iu;
    iu.dtls = 18;
    qzs_iono_build(iu, 56, 4, 103, d);
    if (qzs_page_svid(d) != 56 || sget(d, 241, 8) != 18) {
        *why = "QZSS page 56";
        return false;
    }
    *why = "QZS almanac (QZO / GEO e_REF, i_REF), pages 51 / 55 / 56 round trip";
    return true;
}
const SelftestReg st_nav_qzss("nav_qzss", selftest);

}  // namespace nav_qzss_impl
}  // namespace

int qzs_page_svid(const uint32_t d[10]) {
    using namespace nav_qzss_impl;
    if (get(d, 61, 2) != 3) return -1;
    return static_cast<int>(get(d, 63, 6));
}

void qzs_alm_build(const QzsAlm& a, int sfid, int tow, uint32_t d[10]) {
    using namespace nav_qzss_impl;
    head(sfid, tow, a.svid, d);
    put(d, 69, 16, static_cast<uint32_t>(std::llround((a.e - e_ref(a.svid)) / std::ldexp(1.0, -21))));
    put(d, 91, 8, static_cast<uint32_t>(std::llround(a.toa / 4096)));
    put(d, 99, 16, scaled((a.i0 - i_ref(a.svid)) / PI, std::ldexp(1.0, -19)));
    put(d, 121, 16, scaled(a.omegadot / PI, std::ldexp(1.0, -38)));
    put(d, 137, 8, static_cast<uint32_t>(a.health));
    put(d, 151, 24, static_cast<uint32_t>(std::llround(a.sqrta / std::ldexp(1.0, -11))));
    put(d, 181, 24, scaled(a.omega0 / PI, std::ldexp(1.0, -23)));
    put(d, 211, 24, scaled(a.omega / PI, std::ldexp(1.0, -23)));
    put(d, 241, 24, scaled(a.m0 / PI, std::ldexp(1.0, -23)));
    const uint32_t af0 = scaled(a.af0, std::ldexp(1.0, -20));
    put(d, 271, 8, (af0 >> 3) & 0xFF);
    put(d, 279, 11, scaled(a.af1, std::ldexp(1.0, -38)));
    put(d, 290, 3, af0 & 7);
}

bool qzs_alm_parse(const uint32_t d[10], QzsAlm* a) {
    using namespace nav_qzss_impl;
    const int svid = qzs_page_svid(d);
    if (svid < 1 || svid > 10) return false;
    a->svid = svid;
    a->e = e_ref(svid) + get(d, 69, 16) * std::ldexp(1.0, -21);   // (unsigned: Table 4.1.2-10 marks no sign)
    a->toa = get(d, 91, 8) * 4096.0;
    a->i0 = i_ref(svid) + sget(d, 99, 16) * std::ldexp(1.0, -19) * PI;
    a->omegadot = sget(d, 121, 16) * std::ldexp(1.0, -38) * PI;
    a->health = static_cast<int>(get(d, 137, 8));
    a->sqrta = get(d, 151, 24) * std::ldexp(1.0, -11);
    a->omega0 = sget(d, 181, 24) * std::ldexp(1.0, -23) * PI;
    a->omega = sget(d, 211, 24) * std::ldexp(1.0, -23) * PI;
    a->m0 = sget(d, 241, 24) * std::ldexp(1.0, -23) * PI;
    uint32_t af0 = (get(d, 271, 8) << 3) | get(d, 290, 3);
    if (af0 & 0x400) af0 |= ~0x7FFu;
    a->af0 = static_cast<int32_t>(af0) * std::ldexp(1.0, -20);
    a->af1 = sget(d, 279, 11) * std::ldexp(1.0, -38);
    return a->sqrta > 1000;
}

Eph qzs_alm_eph(const QzsAlm& a) {
    Eph e;
    e.key = qzs_svid_key(a.svid);
    e.sys = Sys::QZSS;
    e.toe = e.toc = a.toa;
    e.sqrta = a.sqrta;
    e.e = a.e;
    e.i0 = a.i0;
    e.omega0 = a.omega0;
    e.omega = a.omega;
    e.m0 = a.m0;
    e.omegadot = a.omegadot;
    e.af0 = a.af0;
    e.af1 = a.af1;
    e.health = a.health;
    return e;
}

void qzs_p51_build(double toa, int wna, const int health[10], int sfid, int tow, uint32_t d[10]) {
    using namespace nav_qzss_impl;
    head(sfid, tow, 51, d);
    put(d, 69, 8, static_cast<uint32_t>(std::llround(toa / 4096)));
    put(d, 77, 8, static_cast<uint32_t>(wna & 0xFF));
    // 4 x 6 bits per word from word 4 on, as GPS's page 25 (Fig. 4.1.2-7)
    for (int i = 0; i < 10; i++) put(d, 91 + 30 * (i / 4) + 6 * (i % 4), 6, static_cast<uint32_t>(health[i] & 0x3F));
    // the 84 reserved bits (the rest of word 6, words 7-10): alternating ones and zeros, as
    // LNAV's spare bits are filled (an all-zero page has no bit transitions: the receiver's
    // bit sync can't find the edges in it)
    put(d, 163, 12, 0xAAA);
    for (int w = 7; w <= 9; w++) put(d, 30 * (w - 1) + 1, 24, 0xAAAAAA);
    put(d, 271, 22, 0x2AAAAA);
}

bool qzs_p51_parse(const uint32_t d[10], double* toa, int* wna, int health[10]) {
    using namespace nav_qzss_impl;
    if (qzs_page_svid(d) != 51) return false;
    *toa = get(d, 69, 8) * 4096.0;
    *wna = static_cast<int>(get(d, 77, 8));
    for (int i = 0; i < 10; i++) health[i] = static_cast<int>(get(d, 91 + 30 * (i / 4) + 6 * (i % 4), 6));
    return true;
}

void qzs_iono_build(const IonoUtc& iu, int svid, int sfid, int tow, uint32_t d[10]) {
    using namespace nav_qzss_impl;
    lnav_build(4, LnavEph{}, iu, tow, 0, d);   // GPS page 18's layout (Fig. 4.1.2-9)
    put(d, 50, 3, static_cast<uint32_t>(sfid));
    put(d, 61, 2, 3);
    put(d, 63, 6, static_cast<uint32_t>(svid));
}

void qzs_text_build(const std::string& text, int sfid, int tow, uint32_t d[10]) {
    using namespace nav_qzss_impl;
    head(sfid, tow, 55, d);
    // 22 characters: 2 in word 3 after the IDs, 3 in each of words 4-9, 2 in word 10
    for (int i = 0; i < 22; i++) {
        const uint32_t c = static_cast<unsigned char>(i < static_cast<int>(text.size()) ? text[static_cast<size_t>(i)] : ' ');
        const int b = i < 2 ? 69 + 8 * i : i < 20 ? 91 + 30 * ((i - 2) / 3) + 8 * ((i - 2) % 3) : 271 + 8 * (i - 20);
        put(d, b, 8, c);
    }
}

std::string qzs_text_parse(const uint32_t d[10]) {
    using namespace nav_qzss_impl;
    std::string t;
    for (int i = 0; i < 22; i++) {
        const int b = i < 2 ? 69 + 8 * i : i < 20 ? 91 + 30 * ((i - 2) / 3) + 8 * ((i - 2) % 3) : 271 + 8 * (i - 20);
        const char c = static_cast<char>(get(d, b, 8));
        t += c >= 0x20 && c < 0x7F ? c : '?';
    }
    while (!t.empty() && t.back() == ' ') t.pop_back();
    return t;
}

void qzs_lnav_patch(int sfid, uint32_t d[10]) {
    using namespace nav_qzss_impl;
    if (sfid == 1) {
        put(d, 71, 2, 0);
        put(d, 91, 1, 1);
    } else if (sfid == 2) {
        put(d, 288, 5, 0x1F);
    }
}

}  // namespace gnss
