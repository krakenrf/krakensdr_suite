// NavIC L1 SPS (ISRO-NAVIC-ICD-SPS-L1-1.0; NVS-01 / NVS-02): the SF2 / SF3 field codec
// (nav_irn_l1.hpp, shared with the generator) and the NavDec of Sig::IRN_L1's data
// component. The receiver tracks the pilot (its 1800-chip overlay synced and wiped:
// the data prompt's sign is absolute) and says where the overlay starts - overlay
// chip 1 at the 18 s frame's start is ASSUMED (as GPS L1C; the ICD says only "time
// synchronized"). Each frame: SF1 = the TOI (BCH(52,9), ML), SF2 / SF3 LDPC + CRC
// (ldpc.hpp irn_l1_decode). The interleaver's orientation is not settled (L1 ICD 5.4
// read literally, or the GPS-L1C-like transpose Pocket SDR uses): both are tried with
// both polarities until one passes the LDPC + CRC, then kept. Never seen on air: the
// whole chain is checked against the research's independent encoder only.

#include "nav_irn_l1.hpp"

#include "ldpc.hpp"
#include "navdec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <string>

namespace gnss {

namespace {
namespace nav_irn_l1_impl {

struct Fd {
    int bit, n;
    bool sgn;
    double lsb;
};
double fget(const uint8_t* b, const Fd& f) {
    return (f.sgn ? static_cast<double>(bits_s(b, f.bit - 1, f.n)) : static_cast<double>(bits_u(b, f.bit - 1, f.n))) * f.lsb;
}
int iget(const uint8_t* b, const Fd& f) { return static_cast<int>(std::llround(fget(b, f))); }
void fput(uint8_t* b, const Fd& f, double v) {
    int64_t raw = std::llround(v / f.lsb);
    const int64_t hi = f.sgn ? (int64_t{1} << (f.n - 1)) - 1 : (int64_t{1} << f.n) - 1, lo = f.sgn ? -(int64_t{1} << (f.n - 1)) : 0;
    raw = std::clamp(raw, lo, hi);
    bits_put(b, f.bit - 1, f.n, static_cast<uint64_t>(raw));
}

// SF2 (L1 ICD Fig. 21, Table 13)
constexpr Fd WN{1, 13, false, 1}, ITOW{14, 8, false, 1}, ALERT{22, 1, false, 1}, HEALTH{23, 1, false, 1}, IODEC{24, 4, false, 1},
    URAI{28, 5, true, 1}, TOEC{33, 11, false, 300}, DA{44, 26, true, 0x1p-9}, ADOT{70, 26, true, 0x1p-21}, DN0{96, 19, true, 0x1p-44},
    DN0DOT{115, 23, true, 0x1p-57}, M0{138, 33, true, 0x1p-32}, ECC{171, 33, false, 0x1p-34}, OMEGA{204, 33, true, 0x1p-32},
    OMEGA0{237, 33, true, 0x1p-32}, OMEGADOT{270, 25, true, 0x1p-44}, I0{295, 33, true, 0x1p-32}, IDOT{328, 15, true, 0x1p-44},
    CIS{343, 16, true, 0x1p-30}, CIC{359, 16, true, 0x1p-30}, CRS{375, 24, true, 0x1p-8}, CRC{399, 24, true, 0x1p-8},
    CUS{423, 21, true, 0x1p-30}, CUC{444, 21, true, 0x1p-30}, AF0{465, 29, true, 0x1p-35}, AF1{494, 22, true, 0x1p-50},
    AF2{516, 15, true, 0x1p-66}, TGD{531, 12, true, 0x1p-35}, ISC1{543, 12, true, 0x1p-35}, ISCD{555, 12, true, 0x1p-35},
    RSF{567, 1, false, 1}, PRN{571, 6, false, 1};
// SF3 (Fig. 22) + MT17 (Table 27 as the research transcribed it: navic_l1_nav.py)
constexpr Fd MSGID{1, 6, false, 1}, INVALID{7, 1, false, 1};
constexpr Fd T_DTLS{32, 8, true, 1}, T_A0UTC{65, 16, true, 0x1p-35}, T_A1UTC{81, 13, true, 0x1p-51};
constexpr Fd T_GNSS[3] = {{138, 3, false, 1}, {171, 3, false, 1}, {204, 3, false, 1}};
constexpr Fd T_VALID[3] = {{141, 1, false, 1}, {174, 1, false, 1}, {207, 1, false, 1}};
constexpr Fd T_A0G[3] = {{142, 16, true, 0x1p-35}, {175, 16, true, 0x1p-35}, {208, 16, true, 0x1p-35}};
constexpr Fd T_A1G[3] = {{158, 13, true, 0x1p-51}, {191, 13, true, 0x1p-51}, {224, 13, true, 0x1p-51}};

}  // namespace nav_irn_l1_impl
}  // namespace

void irn_l1_sf2_build(const IrnL1Eph& e, uint8_t* s) {
    using namespace nav_irn_l1_impl;
    std::fill(s, s + 576, uint8_t{0});
    fput(s, WN, e.wn);
    fput(s, ITOW, e.itow);
    fput(s, ALERT, e.alert);
    fput(s, HEALTH, e.health);
    fput(s, IODEC, e.iodec);
    fput(s, URAI, e.urai);
    fput(s, TOEC, e.toec);
    fput(s, DA, e.da);
    fput(s, ADOT, e.adot);
    fput(s, DN0, e.dn0);
    fput(s, DN0DOT, e.dn0dot);
    fput(s, M0, e.m0);
    fput(s, ECC, e.e);
    fput(s, OMEGA, e.omega);
    fput(s, OMEGA0, e.omega0);
    fput(s, OMEGADOT, e.omegadot);
    fput(s, I0, e.i0);
    fput(s, IDOT, e.idot);
    fput(s, CIS, e.cis);
    fput(s, CIC, e.cic);
    fput(s, CRS, e.crs);
    fput(s, CRC, e.crc);
    fput(s, CUS, e.cus);
    fput(s, CUC, e.cuc);
    fput(s, AF0, e.af0);
    fput(s, AF1, e.af1);
    fput(s, AF2, e.af2);
    fput(s, TGD, e.tgd);
    fput(s, ISC1, e.isc1);
    fput(s, ISCD, e.isc_l1d);
    fput(s, RSF, e.rsf);
    fput(s, PRN, e.prn);
}

void irn_l1_sf2_parse(const uint8_t* s, IrnL1Eph* o) {
    using namespace nav_irn_l1_impl;
    IrnL1Eph e;
    e.wn = iget(s, WN);
    e.itow = iget(s, ITOW);
    e.alert = iget(s, ALERT);
    e.health = iget(s, HEALTH);
    e.iodec = iget(s, IODEC);
    e.urai = iget(s, URAI);
    e.toec = fget(s, TOEC);
    e.da = fget(s, DA);
    e.adot = fget(s, ADOT);
    e.dn0 = fget(s, DN0);
    e.dn0dot = fget(s, DN0DOT);
    e.m0 = fget(s, M0);
    e.e = fget(s, ECC);
    e.omega = fget(s, OMEGA);
    e.omega0 = fget(s, OMEGA0);
    e.omegadot = fget(s, OMEGADOT);
    e.i0 = fget(s, I0);
    e.idot = fget(s, IDOT);
    e.cis = fget(s, CIS);
    e.cic = fget(s, CIC);
    e.crs = fget(s, CRS);
    e.crc = fget(s, CRC);
    e.cus = fget(s, CUS);
    e.cuc = fget(s, CUC);
    e.af0 = fget(s, AF0);
    e.af1 = fget(s, AF1);
    e.af2 = fget(s, AF2);
    e.tgd = fget(s, TGD);
    e.isc1 = fget(s, ISC1);
    e.isc_l1d = fget(s, ISCD);
    e.rsf = iget(s, RSF);
    e.prn = iget(s, PRN);
    *o = e;
}

void irn_l1_sf3_build(const IrnL1Msg& m, uint8_t* s) {
    using namespace nav_irn_l1_impl;
    std::fill(s, s + 250, uint8_t{0});
    fput(s, MSGID, m.id);
    fput(s, INVALID, m.invalid);
    if (m.id == 17) {
        fput(s, T_DTLS, m.dtls);
        fput(s, T_A0UTC, m.a0utc);
        fput(s, T_A1UTC, m.a1utc);
        for (int i = 0; i < 3; i++) {
            fput(s, T_GNSS[i], std::max(0, m.gnss[i]));
            fput(s, T_VALID[i], m.valid[i]);
            fput(s, T_A0G[i], m.a0g[i]);
            fput(s, T_A1G[i], m.a1g[i]);
        }
    } else if (m.id == 0) {
        for (int k = 8; k <= 250; k++) s[k - 1] = static_cast<uint8_t>((k - 8) & 1);   // null: alternating from bit 8
    }
}

void irn_l1_sf3_parse(const uint8_t* s, IrnL1Msg* o) {
    using namespace nav_irn_l1_impl;
    IrnL1Msg m;
    m.id = iget(s, MSGID);
    m.invalid = iget(s, INVALID);
    if (m.id == 17) {
        m.dtls = iget(s, T_DTLS);
        m.a0utc = fget(s, T_A0UTC);
        m.a1utc = fget(s, T_A1UTC);
        for (int i = 0; i < 3; i++) {
            m.gnss[i] = iget(s, T_GNSS[i]);
            m.valid[i] = iget(s, T_VALID[i]);
            m.a0g[i] = fget(s, T_A0G[i]);
            m.a1g[i] = fget(s, T_A1G[i]);
        }
    }
    *o = m;
}

Eph irn_l1_to_eph(const IrnL1Eph& n, int key) {
    // URA index (L1 ICD Table 22: -16 .. 15, GPS CNAV's scale: 2^(1 + N/2) up to N 6, 2^(N - 2) above)
    const double P = PI;
    Eph e;
    e.key = key;
    e.sys = Sys::IRN;
    e.msg = EphMsg::IRN_L1;
    e.toe = e.toc = n.toec;
    e.sqrta = std::sqrt(IRN_L1_A_REF + n.da);
    e.adot = n.adot;
    e.dn = n.dn0 * P;
    e.dndot = n.dn0dot * P;
    e.e = n.e;
    e.i0 = n.i0 * P;
    e.omega0 = n.omega0 * P;
    e.omega = n.omega * P;
    e.m0 = n.m0 * P;
    e.idot = n.idot * P;
    e.omegadot = n.omegadot * P;
    e.cuc = n.cuc;
    e.cus = n.cus;
    e.crc = n.crc;
    e.crs = n.crs;
    e.cic = n.cic;
    e.cis = n.cis;
    e.af0 = n.af0;
    e.af1 = n.af1;
    e.af2 = n.af2;
    // an L1P (pilot) user, App. C: RSF 1 - TGD = S - L5, ISC_L1P = S - L1P: dt_sv - TGD + ISC_L1P;
    // RSF 0 - TGD = L1P - L5: dt_sv - TGD (the field is then ISC_S)
    e.tgd = n.rsf ? n.tgd - n.isc1 : n.tgd;
    e.week = n.wn;
    e.iode = e.iodc = n.iodec;
    e.health = n.health;
    e.ura = n.urai;
    const int u = n.urai;
    e.ura_m = u <= 6 ? std::pow(2.0, 1 + u / 2.0) : u < 15 ? std::pow(2.0, u - 2) : 0;
    return e;
}

namespace {
namespace nav_irn_l1_impl {

constexpr int FRAME = 1800;   // symbols (= 10 ms epochs) per 18 s frame

class IrnL1 : public NavDec {
public:
    // an ephemeris under this key that the L1 SPS message didn't give (L5's, kept from the L5
    // band): L1's last one back, else none until L1 gives one (navdec.hpp)
    IrnL1(int key_, NavCtx* ctx_) : NavDec(key_, ctx_) { eph_claim(ctx, key, EphMsg::IRN_L1, "L1"); }

    void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) override {
        (void)locked_ms;
        push(k, ok ? prompt.real() : 0.0f);
    }
    void gap(int64_t k) override { push(k, 0.0f); }
    void secondary_sync(int64_t k0, int period) override {
        k0_ = period == FRAME ? k0 : -1;
        if (k0_ < 0) frame_ok_ = false;
    }
    bool time_at(int64_t k, double* t) const override {
        if (!have_time_) return false;
        *t = tow_ref_ + static_cast<double>(k - ep_ref_) * 0.01;
        return true;
    }
    bool time_known() const override { return have_time_; }
    int64_t ref_epoch() const override { return have_time_ ? ep_ref_ : -1; }
    void drop_time() override { have_time_ = false; }
    int gps_week() const override { return week_; }
    const char* state() const override {
        if (ctx->eph.count(key)) return "ephemeris";
        if (have_time_) return "frame sync";
        if (k0_ >= 0) return "overlay sync";
        return "tracking";
    }
    std::vector<std::pair<std::string, std::string>> details() const override {
        std::vector<std::pair<std::string, std::string>> d;
        if (ilv_ >= 0)
            d.push_back({"L1 interleaver", ilv_ == 0 ? "46 x 38 as the L1 ICD reads (5.4)" : "38 x 46, GPS-L1C-like (Pocket SDR's reading)"});
        if (toi_ > 0) d.push_back({"TOI / ITOW", std::to_string(toi_) + " / " + (itow_ >= 0 ? std::to_string(itow_) : "?")});
        if (bad_ || toi_only_)
            d.push_back({"Frames", std::to_string(frames) + " decoded, " + std::to_string(toi_only_) + " TOI only, " + std::to_string(bad_) +
                                       " not decoded"});
        return d;
    }

private:
    std::deque<float> syms_;
    int64_t k_first_ = 0;        // epoch of syms_[0]
    int64_t k0_ = -1;            // the overlay's start epoch (the frame's, assumed)
    bool frame_ok_ = false;
    int ilv_ = -1, pol_ = 0;     // the interleaver / polarity that passed (-1 / 0 = not yet)
    int toi_ = 0, itow_ = -1, week_ = -1;
    int bad_ = 0, toi_only_ = 0;
    bool have_time_ = false;
    int64_t ep_ref_ = 0;
    double tow_ref_ = 0;

    void push(int64_t k, float v) {
        if (syms_.empty() || k_first_ + static_cast<int64_t>(syms_.size()) != k) {
            syms_.clear();
            k_first_ = k;
        }
        syms_.push_back(v);
        while (syms_.size() > static_cast<size_t>(FRAME) + 200) {
            syms_.pop_front();
            k_first_++;
        }
        if (k0_ < 0) return;
        const int64_t start = k + 1 - FRAME;
        if (start >= k_first_ && ((start - k0_) % FRAME + FRAME) % FRAME == 0) frame(start);
    }

    void frame(int64_t start) {
        float soft[FRAME];
        int erased = 0;
        for (int i = 0; i < FRAME; i++) {
            soft[i] = syms_[static_cast<size_t>(start - k_first_ + i)];
            erased += soft[i] == 0;
        }
        if (erased > FRAME / 2) return;
        uint8_t sf2[600], sf3[274];
        FrameResult r;
        bool done = false;
        static const Ilv ILV[2] = {ILV_IRN_L1_ICD, ILV_IRN_L1_L1C};
        for (int a = 0; a < 2 && !done; a++)
            for (int p = 0; p < 2 && !done; p++) {
                const int il = ilv_ >= 0 ? ilv_ : a, po = pol_ != 0 ? pol_ : (p ? -1 : 1);
                if ((ilv_ >= 0 && a) || (pol_ != 0 && p)) continue;
                float s[FRAME];
                for (int i = 0; i < FRAME; i++) s[i] = po * soft[i];
                r = irn_l1_decode(s, sf2, sf3, ILV[il]);
                if (r.ok2) {
                    if (ilv_ < 0 || pol_ == 0) {
                        char b[160];
                        snprintf(b, sizeof b, "%s: NavIC L1 frame decoded - interleaver %s, data polarity %s", sat_name(key).c_str(),
                                 il == 0 ? "46 x 38 (the ICD's reading)" : "38 x 46 (GPS-L1C-like)", po > 0 ? "as the pilot's" : "inverted");
                        ctx->log.push_back(b);
                    }
                    ilv_ = il;
                    pol_ = po;
                    done = true;
                }
            }
        // the TOI word's clearness against the frame's level (fec.hpp word_clear: erased symbols
        // count nothing - MlResult::corr reads a word of a few symbols left as clean)
        float toi_clear = 0;
        if (r.sf1 >= 0 && pol_ != 0) {
            uint8_t w[52];
            float s[FRAME];
            for (int i = 0; i < FRAME; i++) s[i] = pol_ * soft[i];
            short_encode(IRN_L1_TOI, static_cast<uint32_t>(r.sf1), w);
            toi_clear = word_clear(w, s, 52, typical_amp(s, FRAME));
        }
        if (!done) {
            // the TOI alone (BCH, its own check) keeps the time once ITOW is known
            if (pol_ != 0 && itow_ >= 0 && r.sf1 >= 1 && r.sf1 <= 400 && toi_clear > 0.6f) {
                if (r.sf1 < toi_) itow_ = (itow_ + 1) % 84;
                toi_ = r.sf1;
                toi_only_++;
                set_time(start, itow_ * 7200.0 + (toi_ - 1) * 18.0);
            } else {
                bad_++;
                frame_fail++;
            }
            return;
        }
        IrnL1Eph e;
        irn_l1_sf2_parse(sf2, &e);
        if (r.sf1 < 1 || r.sf1 > 400 || e.itow > 83) {
            frame_fail++;
            return;
        }
        // (a TOI not clear: the time runs on - none taken from it, none started)
        if (toi_clear >= 0.6f) {
            toi_ = r.sf1;
            itow_ = e.itow;
            // TOI x 18 s = the next frame's start in the 2-hour ITOW epoch (5.6, 6.2.1): this one began 18 s before
            set_time(start, e.itow * 7200.0 + (toi_ - 1) * 18.0);
        }
        week_ = e.wn + 1024;   // the 13-bit IRNSS week as a GPS week
        frames++;
        last_frame_t = ctx->host_t;
        {
            Eph n = irn_l1_to_eph(e, key);
            n.t_complete = ctx->host_t;
            const Eph* o = eph_last(ctx, key, EphMsg::IRN_L1);   // (like with like: not L5's)
            if (o && o->iode == n.iode && o->toe == n.toe) {
                if (o->sqrta != n.sqrta || o->m0 != n.m0 || o->af0 != n.af0 || o->e != n.e || o->omega0 != n.omega0) {
                    eph_mismatch++;
                    ctx->notes.push_back(sat_name(key) + ": NavIC L1 ephemeris changed without a new issue of data (IODEC " +
                                         std::to_string(n.iode) + ")");
                }
                n.t_complete = o->t_complete;
            } else {
                ctx->notes.push_back(sat_name(key) + ": NavIC L1 ephemeris decoded (IODEC " + std::to_string(n.iode) + ")");
                char b[700];
                snprintf(b, sizeof b,
                         "%s NavIC L1 ephemeris: wn %d itow %d toec %.17g da %.17g adot %.17g dn0 %.17g dn0dot %.17g m0 %.17g e %.17g "
                         "omega %.17g omega0 %.17g omegadot %.17g i0 %.17g idot %.17g af0 %.17g af1 %.17g tgd %.17g isc1 %.17g",
                         sat_name(key).c_str(), e.wn, e.itow, e.toec, e.da, e.adot, e.dn0, e.dn0dot, e.m0, e.e, e.omega, e.omega0,
                         e.omegadot, e.i0, e.idot, e.af0, e.af1, e.tgd, e.isc1);
                ctx->log.push_back(b);
            }
            eph_store(ctx, n);
        }
        if (r.ok3) {
            IrnL1Msg m;
            irn_l1_sf3_parse(sf3, &m);
            if (m.id == 17 && !m.invalid) {
                for (int i = 0; i < 3; i++)
                    if (m.valid[i] && m.gnss[i] == 0) {   // NavIC - GPS (L1 ICD Table 28: GNSS ID 0)
                        ctx->tr.irgp = true;
                        ctx->tr.irgp_a0 = m.a0g[i];
                        ctx->tr.irgp_a1 = m.a1g[i];
                    }
                if (m.dtls > 0 && m.dtls < 64) {
                    note_leap(ctx->tr, m.dtls, key, 2);
                }
            }
        }
    }

    void set_time(int64_t start, double ts) {
        if (have_time_) {
            const double run = tow_ref_ + static_cast<double>(start - ep_ref_) * 0.01;
            const double dt = wrap_week(ts - std::fmod(run, WEEK_S));
            if (std::fabs(dt) > 0.0005) {
                time_jumps++;
                last_jump_s = dt;
                char b[160];
                snprintf(b, sizeof b, "%s: transmit time jumped %+.3f s (NavIC L1 TOI %d)", sat_name(key).c_str(), dt, toi_);
                ctx->notes.push_back(b);
            }
            if (week_ >= 0 && run >= WEEK_S && std::fabs(dt) < 1) week_ += static_cast<int>(run / WEEK_S);
        }
        have_time_ = true;
        ep_ref_ = start;
        tow_ref_ = ts;
    }
};

std::unique_ptr<NavDec> make(int key, NavCtx* ctx) { return std::make_unique<IrnL1>(key, ctx); }
const NavReg reg_nav_irn_l1(Sig::IRN_L1, make);

// the codec against the research's independent encoder (navic_l1_nav.py through
// tests/fec/dump_vectors.py: SF2 of the test values, MT17, TOI 24): SF2 bit for bit,
// both interleavers' 1800 symbols, the frame decoded back with each
uint8_t hexbit(const char* h, int i) {
    const char c = h[i / 4];
    const int v = c <= '9' ? c - '0' : c - 'a' + 10;
    return static_cast<uint8_t>((v >> (3 - i % 4)) & 1);
}
bool selftest(std::string* why) {
    static const char* SF2_REF =
        "2c48c020480303999800a3d8149dc00003e3333333401797cc4045a1cac970a3d70ffaa19c0560418bf5d403300230013300046903fb126009a6"
        "08feac47ef9e00003e400880d20a";
    static const char* SF3_REF = "44cc0b12240897120145ffd00ffbcffe800803a0010ffc34010bfd85fef0000";
    static const char* SYM_REF[2] = {
        "0c035ee545bd1060e65a34430121901dd14a8f8f204205b8349133ec126a3155b498d7e0c6b8bbd36b2d3c533f8c2c34d570da34f4354b7cf69c30"
        "755adf8b3229354e7e3c0cb885e4faac0a158ac1f28648950fb20a220b058579a068aa1087c89e5e18e322b22c32063781510f4008ad4bae9810"
        "23db05b71129bfd133749442337b2ff6538817f8178cd2422bfd17710d8648635b59680b4098f4c789439467882e01decd97e364af420e7056baee"
        "f399a64820bd3d61e0aa09dac5a6e38a005b6e2c6da2762d98590613dbfb610cbe80c17f02bb004a1182b84e670fd0b430",
        "0c035ee545bd17e0a396bd101d185ae387b3a57128324f1e24e93101381c6641e338130f0796d720a40dba0d2596ad2c1a3f52c4ecc2404103c070"
        "1d2964430be63613885758eb1e0d4169b948a48e936f239b260e92c13ed828df3e44a53d0ccc860f3728e3428931c4dc10efa03e40af15c80802"
        "0f3921314756bea7078e4f923384125a22781972d789d115ec7ca507cbd5d6f20207708a8c7056b3ebd0d081c4ae6149b333fa4820fa69e8008b"
        "a46a0c023d7cbac0a83da63a046d5cbde83014a255e4c274b5d8573834eda564f2a1d41dd895725e33fecced7e5d00ebf586"};
    IrnL1Eph e;
    e.wn = 1417;
    e.itow = 24;
    e.iodec = 1;
    e.toec = 172800;
    e.da = 12345.6;
    e.adot = 0.01;
    e.dn0 = 1.2e-9;
    e.dn0dot = 7 * 0x1p-57;
    e.m0 = -0.45;
    e.e = 7.2e-4;
    e.omega = 0.017;
    e.omega0 = -0.82;
    e.omegadot = -5e-9;
    e.i0 = 0.0105;
    e.idot = -3.7e-11;
    e.cis = 1.9e-7;
    e.cic = 1.3e-7;
    e.crs = 76.75;
    e.crc = 282.25;
    e.cus = -9.4e-6;
    e.cuc = 2.3e-6;
    e.af0 = 5.49e-4;
    e.af1 = -2.98e-11;
    e.tgd = -3.26e-9;
    e.isc1 = 1.0e-9;
    e.isc_l1d = 1.5e-9;
    e.rsf = 1;
    e.prn = 10;
    uint8_t sf2[576], sf3[250];
    irn_l1_sf2_build(e, sf2);
    for (int i = 0; i < 576; i++)
        if (sf2[i] != hexbit(SF2_REF, i)) {
            *why = "SF2 bit " + std::to_string(i + 1) + " differs from the reference encoder";
            return false;
        }
    for (int i = 0; i < 250; i++) sf3[i] = hexbit(SF3_REF, i);
    IrnL1Msg m;
    irn_l1_sf3_parse(sf3, &m);
    if (m.id != 17 || m.dtls != 18 || m.gnss[0] != 0 || !m.valid[0] || std::fabs(m.a0g[0] - 3.38e-9) > 0x1p-36) {
        *why = "MT17 fields read wrong";
        return false;
    }
    static const Ilv ILV[2] = {ILV_IRN_L1_ICD, ILV_IRN_L1_L1C};
    for (int v = 0; v < 2; v++) {
        uint8_t sym[1800];
        irn_l1_encode(24, sf2, sf3, sym, ILV[v]);
        for (int i = 0; i < 1800; i++)
            if (sym[i] != hexbit(SYM_REF[v], i)) {
                *why = std::string(v ? "GPS-L1C-like" : "ICD") + " frame symbol " + std::to_string(i) + " differs from the reference";
                return false;
            }
        float soft[1800];
        for (int i = 0; i < 1800; i++) soft[i] = sym[i] ? -1.0f : 1.0f;
        uint8_t o2[600], o3[274], x2[600], x3[274];
        const FrameResult r = irn_l1_decode(soft, o2, o3, ILV[v]);
        const FrameResult w = irn_l1_decode(soft, x2, x3, ILV[1 - v]);
        IrnL1Eph b;
        irn_l1_sf2_parse(o2, &b);
        if (!r.ok2 || !r.ok3 || r.sf1 != 24 || w.ok2 || b.toec != e.toec || std::fabs(b.da - e.da) > 0x1p-10) {
            char t[200];
            snprintf(t, sizeof t, "%s frame: decoded ok2 %d ok3 %d TOI %d, the other interleaver ok2 %d, toec %.0f, dA %.6f",
                     v ? "GPS-L1C-like" : "ICD", r.ok2, r.ok3, r.sf1, w.ok2, b.toec, b.da);
            *why = t;
            return false;
        }
    }
    *why = "SF2 = the reference encoder bit for bit, MT17, both interleavers' frames (TOI 24) encoded and decoded";
    return true;
}
const SelftestReg st_nav_irn_l1("nav_irn_l1", selftest);

}  // namespace nav_irn_l1_impl
}  // namespace

}  // namespace gnss
