#pragma once

// Galileo E1 for gnss_gen.cpp (band L1; gen_core.hpp is the interface): E1-B
// (data, I/NAV) and E1-C (pilot, CS25), both as a BAND-LIMITED sine-phased
// BOC(1,1) waveform - the code x BOC(1,1)'s Fourier series over one 4 ms code
// period, the harmonics within +-1.2 MHz kept (like replica.cpp; a sampled
// square-wave subcarrier would alias), at 16 entries a chip. The two enter the
// one carrier in phase, the pilot with a minus sign, half the power each
// (ICD Eq. 11; the BOC(6,1) part lies outside 2.4 MHz). The I/NAV message is
// the plugin's encoder (nav_inav.cpp: words 1-5 ephemeris / clock / BGD / GST /
// ionosphere, 6 GST-UTC, 7-10 the almanac of the scene's satellites + GGTO, 0
// the spare word's GST), encoded page part by page part (fec.hpp inav_part_encode:
// conv FEC + 30x8 interleaver, CRC-24Q over the 196 covered bits). The orbit it
// flies = its message decoded back (words 1-4), so the receiver's fix is exact.
//
// The 40-bit OSNMA field is OFF by default (zeros = a satellite not distributing
// OSNMA); --gal-osnma installs a TEST OSNMA chain (gal_osnma_gen.hpp: a test
// ECDSA P-256 key pair + Merkle tree + DSM-KROOT / DSM-PKR + TESLA chain + MACK
// with tags over the satellites' real nav data) - the plugin authenticates every
// satellite with --opt osnma_root=<the test root printed in the sidecar>.
// Forgeries for spoofing tests: --gal-osnma-forge tag|nav|key|kroot|replay|strip - every
// satellite's (a whole-constellation simulator), or with --spoofer only the spoofer's copies'
// (the genuine satellites keep the real chain).
//
// Options:
//   --gal-osnma            on: the test OSNMA chain (off: a 40-bit zero field = no OSNMA)
//   --gal-osnma-forge K     tag|nav|key|kroot|replay|strip (with --spoofer --spoof-sys GAL: its copies')
//   --gal-bw HZ            the band-limiting low-pass cut-off (default 1.2e6)
//   --gal-ggto NS          GST - GPST (ns; default 0) - the signals' time and the broadcast GGTO
//   --gal-ggto-bcast NS    ... the broadcast GGTO alone (default --gal-ggto's): a GGTO the signals contradict

#include "../nav_inav.cpp"

namespace {
namespace gen_gal_impl {

using namespace gen;

constexpr int OS = 16;                 // waveform entries per chip
constexpr int NCH = GAL_E1_CODE_CHIPS;   // 4092
constexpr double GAL_MU = 3.986004418e14, GAL_WE = 7.2921151467e-5;

// the sine-phased BOC(1,1) pulse's Fourier transform at u cycles per chip (replica.cpp):
// 0.5 e^{-j pi u/2} sinc(u/2) (1 - e^{-j pi u}); conjugate-symmetric (a real waveform)
cd boc11_ft(double u) {
    auto sinc = [](double x) { return std::fabs(x) < 1e-12 ? 1.0 : std::sin(M_PI * x) / (M_PI * x); };
    return 0.5 * std::polar(1.0, -M_PI * u / 2) * sinc(u / 2) * (1.0 - std::polar(1.0, -M_PI * u));
}

// one code period of chips x BOC(1,1), band-limited to +-bw: the waveform's Fourier
// series w(x) = sum_k a_k e^{j 2pi k x / N}, a_k = X_k boc11_ft(k/N) / N, X_k = sum c_n
// e^{-j 2pi k n / N}; |k / T| <= bw (T = N chips / 1.023 MHz = 4 ms, so |k| <= bw * 4 ms).
// Real (conjugate-symmetric), 16 entries a chip, the last = the first (interpolation wraps)
std::shared_ptr<const std::vector<float>> bl_table(const std::vector<int8_t>& c, double bw_hz) {
    const int N = static_cast<int>(c.size());
    const int K = static_cast<int>(std::floor(bw_hz * N / 1.023e6 + 1e-9));   // 1.2 MHz -> 4800
    std::vector<cd> a(static_cast<size_t>(K) + 1);
    for (int k = 0; k <= K; k++) {
        cd X = 0;
        const cd st = std::polar(1.0, -2 * M_PI * (k % N) / N);
        cd z = 1;
        for (int n = 0; n < N; n++) {
            if ((n & 255) == 0) z = std::polar(1.0, -2 * M_PI * static_cast<double>(k % N) * n / N);
            X += static_cast<double>(c[static_cast<size_t>(n)]) * z;
            z *= st;
        }
        a[static_cast<size_t>(k)] = X * boc11_ft(static_cast<double>(k) / N) / static_cast<double>(N);
    }
    auto t = std::make_shared<std::vector<float>>(static_cast<size_t>(N) * OS + 1);
    for (size_t i = 0; i < t->size(); i++) {
        const double x = static_cast<double>(i) / OS;
        const cd st = std::polar(1.0, 2 * M_PI * x / N);
        cd z = st;
        double v = a[0].real();
        for (int k = 1; k <= K; k++) {
            if ((k & 127) == 0) z = std::polar(1.0, 2 * M_PI * x * k / N);
            v += 2 * (a[static_cast<size_t>(k)] * z).real();
            z *= st;
        }
        (*t)[i] = static_cast<float>(v);
    }
    return t;
}
double rms_of(const std::vector<float>& t) {
    double s = 0;
    for (size_t i = 0; i + 1 < t.size(); i++) s += static_cast<double>(t[i]) * t[i];
    return std::sqrt(s / static_cast<double>(t.size() - 1));
}

// ---- the OSNMA field provider (gal_osnma_gen.hpp, included below after GalSat / inav::Message) ----
bool osnma_active();   // --gal-osnma given and the chain built
// the 40-bit OSNMA field of satellite `sv` in page j (0..14) of sub-frame gst_sf (zeros when off);
// spoofed = the spoofer's copy of it (with --spoofer a forge mode is the spoofer's alone)
void osnma_field(int64_t gst_sf, int sv, int j, bool spoofed, uint8_t out40[40]);
// a forge mode changes a word the satellite transmits (gal_osnma_gen.hpp): e.g. Crs of word 3
void osnma_nav_forge(int sv, bool spoofed, inav::Message* m);
// build the test OSNMA chain (--gal-osnma) over the satellites' real nav data; prints the test
// Merkle root (a sidecar line for --opt osnma_root=...). svs = the Galileo SVIDs, msgs their messages
void osnma_build(const GenEnv& env, const std::vector<int>& svs, const std::map<int, inav::Message>& msgs);

// the I/NAV word type of page j (0..14) of a 30 s sub-frame: the ephemeris (words 1-4) and word 5
// (health / BGD / GST / ionosphere - the decoder takes no ephemeris before its health) twice, 6
// (GST-UTC), the almanac in pages 6 / 7 - words 7 + 8 in one sub-frame, 9 + 10 (+ GGTO) in the
// next, as ICD Table 39 has them (ALM_A / ALM_B: SV1 = 7 + 8, SV2 = word 8 + the next sub-frame's
// word 9, SV3 = 9 + 10 - the decoder must pair them so), 0 (the spare word's GST). The receiver
// reads by word type, not by position (SPEC 4.5)
constexpr int ALM_A = -1, ALM_B = -2;
constexpr int WORD_SCHED[15] = {1, 2, 3, 4, 5, 6, ALM_A, ALM_B, 0, 0, 5, 1, 2, 3, 4};

struct Page {
    std::array<uint8_t, 500> sym{};   // even part (250) then odd part (250), levels 0/1 (level = 1 - 2*bit)
};

struct GalSat : SatGenOf<GalSat> {
    int prn = 0;
    std::shared_ptr<const std::vector<float>> tb, tc;   // band-limited E1-B / E1-C code periods
    std::vector<int8_t> cs25;                           // the pilot's CS25 (one chip per 4 ms period)
    double ab = 0, ac = 0;                              // amplitudes (half the in-band power each)
    inav::Message msg;                                  // what it broadcasts (quantised)
    std::shared_ptr<std::vector<inav::Alm>> alm;        // the scene's Galileo satellites (ready())
    int gal_week = 0;
    FrameCache<Page> pages;
    const Page* cur = nullptr;
    int64_t cur_even_sec = -1;

    // the page whose even part starts at GST second `even_sec` (an odd GST second; counted from
    // the start of gal_week, NOT wrapped - a scene may cross the week's end)
    void build(int64_t even_sec, Page& pg) const {
        const int64_t sub0 = ((even_sec - 1) / 30) * 30;   // the sub-frame's T0
        const int j = static_cast<int>((even_sec - 1 - sub0) / 2);   // page 0..14
        inav::Message m = msg;
        if (spoof) osnma_nav_forge(prn, true, &m);   // (a nav forgery with a spoofer: its copies only)
        // the week turns at TOW 604800 (WN 12 bits): the words' WN / TOW as the satellites send them
        m.eph.wn = static_cast<int>((gal_week + even_sec / 604800) % 4096);
        m.eph.tow = static_cast<double>(even_sec % 604800);
        // the almanac triple of this sub-frame pair (words 7 + 8, then 9 + 10: Table 39)
        int sv1 = 0, sv2 = 0, sv3 = 0;
        const int64_t sfi = (even_sec - 1) / 30;
        if (alm && !alm->empty()) {
            const int64_t tri = sfi / 2;
            const int n = static_cast<int>(alm->size());
            sv1 = (*alm)[static_cast<size_t>((3 * tri) % n)].svid;
            sv2 = (*alm)[static_cast<size_t>((3 * tri + 1) % n)].svid;
            sv3 = (*alm)[static_cast<size_t>((3 * tri + 2) % n)].svid;
            m.alm[sv1] = (*alm)[static_cast<size_t>((3 * tri) % n)];
            m.alm[sv2] = (*alm)[static_cast<size_t>((3 * tri + 1) % n)];
            m.alm[sv3] = (*alm)[static_cast<size_t>((3 * tri + 2) % n)];
        }
        int wt = WORD_SCHED[j];
        if (wt == ALM_A) wt = sfi % 2 == 0 ? 7 : 9;
        else if (wt == ALM_B) wt = sfi % 2 == 0 ? 8 : 10;
        uint8_t w[128];
        inav::encode_word(wt, m, sv1, sv2, sv3, w);
        // even part: [0,0] + word[0:112] + tail; odd part: [1,0] + word[112:128] + OSNMA(40)
        // + SAR(22) + spare(2) + CRC(24) + SSP(8) + tail(6)
        uint8_t even[120] = {}, odd[120] = {};
        even[0] = 0;
        even[1] = 0;
        std::memcpy(even + 2, w, 112);
        odd[0] = 1;
        odd[1] = 0;
        std::memcpy(odd + 2, w + 112, 16);
        uint8_t of[40] = {};
        // absolute GST sub-frame (WN * 604800 + TOW), matching the decoder's osnma::Page::gst
        osnma_field(static_cast<int64_t>(gal_week) * 604800 + sub0, prn, j, spoof, of);
        std::memcpy(odd + 18, of, 40);
        // SAR = start bit 1 + 21 spare (Table 64), spare 0, SSP 0 (not CRC-covered)
        odd[58] = 1;
        inav_page_put_crc(even, odd);
        uint8_t es[250], os[250];
        inav_part_encode(even, es);
        inav_part_encode(odd, os);
        for (int i = 0; i < 250; i++) {
            pg.sym[static_cast<size_t>(i)] = es[i];
            pg.sym[static_cast<size_t>(250 + i)] = os[i];
        }
    }

    // the I/NAV symbol level (logic 0 -> +1) for the 4 ms period p (GST seconds p * 0.004)
    double symbol(int64_t p) {
        const int64_t sec = p / 250;             // the GST second (250 periods = 1 s)
        const int sip = static_cast<int>(p - sec * 250);   // symbol within the part
        const int64_t even_sec = (sec & 1) ? sec : sec - 1;   // the page's even-part second
        const bool is_even = (sec & 1) != 0;
        if (cur_even_sec != even_sec || !cur) {
            cur = &pages.get(even_sec, [&](int64_t s, Page& o) { build(s, o); });
            cur_even_sec = even_sec;
        }
        const int idx = (is_even ? 0 : 250) + sip;
        return cur->sym[static_cast<size_t>(idx)] ? -1.0 : 1.0;
    }

    void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
        const float* pb = tb->data();
        const float* pc = tc->data();
        const size_t L = static_cast<size_t>(NCH) * OS;
        for (size_t k = k0; k < k0 + n; k++) {
            const double t = t0 + k * dt;        // GST seconds (not wrapped)
            const double tp = t / 0.004;         // code periods
            const int64_t p = static_cast<int64_t>(std::floor(tp));
            const double ph = (tp - static_cast<double>(p)) * static_cast<double>(L);   // table phase
            const size_t i0 = std::min(L - 1, static_cast<size_t>(ph));
            const float f = static_cast<float>(ph - static_cast<double>(i0));
            const double vb = pb[i0] + f * (pb[i0 + 1] - pb[i0]);
            const double vc = pc[i0] + f * (pc[i0 + 1] - pc[i0]);
            const double d = symbol(p);
            const double cs = cs25[static_cast<size_t>(((p % 25) + 25) % 25)] < 0 ? -1.0 : 1.0;
            // E1-B data in phase, E1-C pilot with the minus sign (Eq. 11), real, mean power 1
            out[k - k0] = cd(ab * d * vb - ac * cs * vc, 0.0);
        }
    }

    std::string truth() const override {
        const Eph& e = ge;
        char b[800];
        snprintf(b, sizeof b,
                 ", \"iodnav\": %d%s, \"eph\": [%.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, "
                 "%.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g]",
                 e.iode, osnma_active() ? ", \"osnma\": true" : "", e.toe, e.toc, e.sqrta, e.e, e.i0, e.omega0, e.omega, e.m0, e.dn,
                 e.idot, e.omegadot, e.cuc, e.cus, e.crc, e.crs, e.cic, e.cis, e.af0, e.af1, e.af2);
        return b;
    }
};

double g_bw = 0;
std::map<int, std::shared_ptr<const std::vector<float>>> g_tb, g_tc;   // code tables per PRN (cached)

// the ephemeris the message carries (physical units at the words' resolution)
inav::Ephem ephem_of(const KeplerSet& k, double toe, int prn, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(0, 1);
    inav::Ephem e;
    e.iodnav = (37 * prn + 11) & 0x3FF;
    e.toe = toe;
    e.toc = toe;
    e.sqrta = k.sqrta;
    e.e = k.e;
    e.i0 = k.i0;
    e.omega0 = k.omega0;
    e.omega = k.omega;
    e.m0 = k.m0;
    e.dn = k.dn;
    e.idot = k.idot;
    e.omegadot = k.omegadot;
    e.cuc = 3e-6 * (U(rng) - 0.5);
    e.cus = 1.2e-5 * (U(rng) - 0.5);
    e.crc = 300 * (U(rng) - 0.5);
    e.crs = 150 * (U(rng) - 0.5);
    e.cic = 2e-7 * (U(rng) - 0.5);
    e.cis = 2e-7 * (U(rng) - 0.5);
    e.af0 = 5e-4 * (U(rng) - 0.5);
    e.af1 = 2e-11 * (U(rng) - 0.5);
    e.af2 = 0;
    e.bgd_e1e5a = 5e-9 * (U(rng) - 0.5);
    e.bgd_e1e5b = 5e-9 * (U(rng) - 0.5);
    e.sisa = 107;   // 3.12 m, as the 2023 data
    e.svid = prn;
    e.e1b_hs = e.e5b_hs = e.e1b_dvs = e.e5b_dvs = 0;
    return e;
}

std::unique_ptr<SatGen> make_sat(const GenEnv& env, int prn, const KeplerSet& k, double toe, std::mt19937& rng) {
    auto s = std::make_unique<GalSat>();
    s->prn = prn;
    s->key = sat_key(Sys::GAL, prn);
    s->sig = Sig::GAL_E1;
    s->fc = sig_def(Sig::GAL_E1).carrier_hz;
    // --gal-ggto NS: GST runs NS ns ahead of GPS time (the broadcast GGTO says so, unless
    // --gal-ggto-bcast NS makes it say another value - the receiver's GGTO check)
    const double ggto_ns = env.opt_d("--gal-ggto", 0);
    s->t_off = sys_offset_s(Sys::GAL, env.leap()) + ggto_ns * 1e-9;
    s->real = true;
    int gw;
    double sow;
    sys_time(Sys::GAL, env.week, env.tow0, env.leap(), &gw, &sow);
    s->gal_week = gw;
    // the message's ephemeris, encoded and decoded back for the orbit it flies
    inav::Ephem raw = ephem_of(k, toe, prn, rng);
    uint8_t w1[128], w2[128], w3[128], w4[128], w5[128];
    inav::Message mm{};
    mm.eph = raw;
    inav::encode_word(1, mm, 0, 0, 0, w1);
    inav::encode_word(2, mm, 0, 0, 0, w2);
    inav::encode_word(3, mm, 0, 0, 0, w3);
    inav::encode_word(4, mm, 0, 0, 0, w4);
    inav::encode_word(5, mm, 0, 0, 0, w5);
    inav::Ephem q{};
    inav::Iono io{};
    inav::decode_eph(w1, w2, w3, w4, &q);
    inav::decode_word5(w5, &q, &io);
    q.svid = prn;
    s->msg.eph = q;
    // GST-UTC + GGTO (GST = GPST unless --gal-ggto)
    s->msg.utc.ok = true;
    s->msg.utc.dtls = env.leap();
    s->msg.utc.dtlsf = env.leap();
    s->msg.utc.wn0t = gw % 256;
    s->msg.utc.dn = 1;
    s->msg.ggto.ok = true;
    s->msg.ggto.wn0g = gw & 0x3F;
    s->msg.ggto.a0g = env.opt_d("--gal-ggto-bcast", ggto_ns) * 1e-9;
    s->ge = inav::to_eph(q, s->key, gw);
    // codes, band-limited (cached per PRN)
    const double bw = env.opt_d("--gal-bw", 1.2e6);
    if (bw != g_bw) {
        g_tb.clear();
        g_tc.clear();
        g_bw = bw;
    }
    if (!g_tb.count(prn)) {
        g_tb[prn] = bl_table(gal_e1b_code(prn), bw);
        g_tc[prn] = bl_table(gal_e1c_code(prn), bw);
    }
    s->tb = g_tb[prn];
    s->tc = g_tc[prn];
    s->cs25 = gal_e1c_secondary();
    s->ab = std::sqrt(0.5) / rms_of(*s->tb);
    s->ac = std::sqrt(0.5) / rms_of(*s->tc);
    return s;
}

// the toe of the scene: the Galileo (= GPS) 2-hour boundary before the scene start
double gal_toe(const GenEnv& env) {
    int gw;
    double sow;
    sys_time(Sys::GAL, env.week, env.tow0, env.leap(), &gw, &sow);
    return std::floor(sow / 7200.0) * 7200.0;   // Galileo t0e is a multiple of 60 s; 2 h is a round boundary
}

std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
    if (w.num < 1 || w.num > 36) {
        *why = "Galileo PRN 1-36";
        return nullptr;
    }
    int gw;
    double sow;
    sys_time(Sys::GAL, env.week, env.tow0, env.leap(), &gw, &sow);
    const double toe = gal_toe(env);
    const KeplerSet k = orbit_through(ORBIT_GAL, env.rx, w.az, w.el, sow, toe, rng);
    return make_sat(env, w.num, k, toe, rng);
}

// the default constellation without --sky: 24 MEO (Walker 24/3/1, i 56 deg, E01-E24)
std::vector<std::unique_ptr<SatGen>> constellation(const GenEnv& env, std::mt19937& rng) {
    std::vector<std::unique_ptr<SatGen>> v;
    std::uniform_real_distribution<double> U(0, 1);
    const double toe = gal_toe(env);
    const double A = ORBIT_GAL.a_m, n0 = std::sqrt(GAL_MU / (A * A * A));
    (void)n0;
    for (int i = 0; i < 24; i++) {
        const int pl = i / 8, sl = i % 8;
        KeplerSet k;
        k.sqrta = std::sqrt(A);
        k.e = 0.0002 + 0.0004 * U(rng);
        k.i0 = (56.0 + 1.0 * (U(rng) - 0.5)) * PI / 180;
        k.omega0 = std::remainder((pl * 120.0 + 20) * PI / 180, 2 * PI);
        k.omega = (360 * U(rng) - 180) * PI / 180;
        k.m0 = std::remainder((sl * 45.0 + pl * 15.0) * PI / 180 - k.omega, 2 * PI);
        k.omegadot = ORBIT_GAL.omegadot;
        v.push_back(make_sat(env, i + 1, k, toe, rng));
    }
    return v;
}

// the almanacs of the scene's Galileo satellites into every satellite's words 7-10; the test
// OSNMA chain (if --gal-osnma) built once with the real nav data
void ready(const GenEnv& env, const std::vector<SatGen*>& sats) {
    auto list = std::make_shared<std::vector<inav::Alm>>();
    std::vector<int> svs;
    std::map<int, inav::Message> msgs;
    for (SatGen* g : sats) {
        auto* s = dynamic_cast<GalSat*>(g);
        if (!s) continue;
        const Eph& e = s->ge;
        inav::Alm a;
        a.svid = s->prn;
        a.ioda = 5;
        a.wna = s->gal_week % 4;
        a.t0a = std::floor(e.toe / 600.0) * 600.0;
        a.dsqrta = e.sqrta - std::sqrt(inav::A_NOMINAL);
        a.e = e.e;
        a.di = e.i0 - inav::I_NOMINAL * (M_PI / 180.0);
        a.omega0 = e.omega0;
        a.omegadot = e.omegadot;
        a.omega = e.omega;
        a.m0 = e.m0;
        a.af0 = e.af0;
        a.af1 = e.af1;
        a.e1b_hs = a.e5b_hs = 0;
        list->push_back(a);
        svs.push_back(s->prn);
        msgs[s->prn] = s->msg;
    }
    for (SatGen* g : sats)
        if (auto* s = dynamic_cast<GalSat*>(g)) s->alm = list;
    if (env.opt_f("--gal-osnma")) {
        osnma_build(env, svs, msgs);   // over the genuine nav data
        // the nav forgery changes the words a satellite transmits AFTER the tags are made (without
        // a spoofer here, every satellite's; with one, build() changes its copies' only)
        for (SatGen* g : sats)
            if (auto* s = dynamic_cast<GalSat*>(g)) osnma_nav_forge(s->prn, false, &s->msg);
    }
}

const GenReg reg_gen_gal(Sys::GAL, "L1", place, constellation, ready);

}  // namespace gen_gal_impl
}  // namespace

#include "gal_osnma_gen.hpp"
