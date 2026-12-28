// GPS / QZSS L1C CNAV-2 (nav_cnav2.hpp): the subframe 2 / 3 codec and the
// navigation decoder of the L1C data component (GPS_L1C, QZS_L1C).
//
// The frame: 1800 symbols of 10 ms from the start of the week every 18 s, the
// pilot's L1CO overlay starting with it (IS-GPS-800J Fig. 3.3-1) - the receiver
// synchronises the overlay (secondary_sync: k0 = a frame's first epoch) and
// hands this decoder the data prompts with the pilot's polarity taken off. The
// data / pilot carrier relation is the same phase (IS-GPS-800J 3.2.1.6.1,
// IS-QZSS-PNT-006 Table 3.1.7-1) but its sign has not been settled on air (the
// research measured it modulo 180 deg): each frame is decoded with the last
// good polarity first, then the other - the LDPC + CRC-24Q decide (a
// complemented frame fails the CRC: IS-GPS-800J 3.2.3.3, the all-ones word is
// no code word). Time: the TOI (the 18 s epoch of the NEXT frame in its 2-hour
// interval) + subframe 2's ITOW / WN (3.5.2).
//
// The L1C is not ranged (in_pvt false: the satellite's C/A is): its orbit and
// clock are a CROSS-CHECK of the C/A's LNAV ones - a spoofer that fakes one
// signal of a satellite (simulators rarely make L1C) shows as the two
// disagreeing (a SpoofHint). The ephemeris stays out of NavCtx::eph (the LNAV
// decoder's issue-of-data rules there would read every CNAV-2 write as a
// change).

#include "nav_cnav2.hpp"
#include "fec.hpp"
#include "ldpc.hpp"
#include "navdec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <vector>

namespace gnss {

namespace {
namespace nav_cnav2_impl {

// bit b (1-based, IS-GPS-800J numbering) .. b + n - 1, MSB first, one bit per byte
uint64_t getu(const uint8_t* bits, int b, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 1) | (bits[b - 1 + i] & 1u);
    return v;
}
int64_t gets(const uint8_t* bits, int b, int n) {
    const uint64_t v = getu(bits, b, n);
    return (v >> (n - 1)) & 1 ? static_cast<int64_t>(v) - (int64_t{1} << n) : static_cast<int64_t>(v);
}
void putu(uint8_t* bits, int b, int n, uint64_t v) {
    for (int i = 0; i < n; i++) bits[b - 1 + i] = static_cast<uint8_t>((v >> (n - 1 - i)) & 1u);
}
void put_s(uint8_t* bits, int b, int n, double v, double lsb) {
    putu(bits, b, n, static_cast<uint64_t>(std::llround(v / lsb)) & ((uint64_t{1} << n) - 1));
}
double sc(int64_t v, int e2) { return static_cast<double>(v) * std::ldexp(1.0, e2); }

// what the decoder knows of one satellite's CNAV-2 across channels (a channel
// restarts: the polarity found stays)
struct Shared {
    std::map<int, int> pol;   // key -> +1 / -1
};

class Cnav2 : public NavDec {
public:
    Cnav2(int key_, NavCtx* ctx_) : NavDec(key_, ctx_) {}

    void secondary_sync(int64_t k0, int period) override {
        if (k0 < 0 || period != 1800) {
            k0_ = -1;
            buf_k_ = -1;
            return;
        }
        k0_ = k0;
    }
    void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) override {
        put(k, ok && locked_ms > 0 ? prompt.real() : 0.0f);
        // a standing disagreement with the C/A's orbit is said again every second
        // (hints expire after 15 s, frames come every 18 s)
        if (xbad_ && k % 100 == 0) ctx->hints.push_back({"cnav2_lnav", key, 2, xtext_});
    }
    void gap(int64_t k) override { put(k, 0.0f); }

    bool time_at(int64_t k, double* t) const override {
        if (!have_time_) return false;
        *t = ref_t_ + static_cast<double>(k - ref_k_) * 0.010;
        return true;
    }
    bool time_known() const override { return have_time_; }
    int64_t ref_epoch() const override { return have_time_ ? ref_k_ : -1; }
    void drop_time() override { have_time_ = false; }
    int gps_week() const override { return have_time_ ? week_ : -1; }
    const char* state() const override {
        if (frames) return "CNAV-2";
        if (k0_ >= 0) return "overlay sync";
        return "tracking";
    }
    std::vector<std::pair<std::string, std::string>> details() const override {
        std::vector<std::pair<std::string, std::string>> v;
        char b[200];
        if (frames) {
            snprintf(b, sizeof b, "TOI %d, ITOW %d, week %d, L1C %s, data %s the pilot", toi_, itow_, week_, l1c_bad_ ? "UNHEALTHY" : "healthy",
                     pol_ > 0 ? "in phase with" : "opposite");
            v.push_back({"CNAV-2", b});
        }
        if (have_eph_) {
            snprintf(b, sizeof b, "toe %.0f s, sqrt(A) %.3f m^0.5, e %.5f, A-dot %.4f m/s", eph_.toe, eph_.sqrta, eph_.e, eph_.adot);
            v.push_back({"CNAV-2 orbit", b});
        }
        if (std::isfinite(xpos_)) {
            snprintf(b, sizeof b, "orbit %.1f m, clock %+.1f m apart%s", xpos_, xclk_, xbad_ ? " - ⚠ they disagree" : "");
            v.push_back({"CNAV-2 vs LNAV", b});
        }
        if (pages_) {
            snprintf(b, sizeof b, "%d (last page %d)", pages_, page_);
            v.push_back({"CNAV-2 subframe 3", b});
        }
        return v;
    }

private:
    int64_t k0_ = -1;                 // an overlay epoch = a frame's start
    std::vector<float> buf_ = std::vector<float>(1800, 0.0f);
    int64_t buf_k_ = -1;              // the frame being collected began at this epoch
    int pol_ = 1;
    bool have_time_ = false;
    int64_t ref_k_ = 0;
    double ref_t_ = 0;
    int week_ = -1, toi_ = -1, itow_ = -1, pages_ = 0, page_ = -1;
    bool l1c_bad_ = false;
    bool have_eph_ = false;
    Eph eph_;
    double logged_ = -1;
    double xpos_ = NAN, xclk_ = NAN;
    bool xbad_ = false;
    std::string xtext_;

    void put(int64_t k, float v) {
        if (k0_ < 0) return;
        const int64_t i = ((k - k0_) % 1800 + 1800) % 1800;
        if (i == 0) {
            std::fill(buf_.begin(), buf_.end(), 0.0f);
            buf_k_ = k;
        }
        if (buf_k_ < 0 || k - buf_k_ != i) return;   // (the frame began before the sync)
        buf_[static_cast<size_t>(i)] = v;
        if (i == 1799) frame(buf_k_);
    }

    void frame(int64_t kf) {
        std::vector<float> soft(1800);
        uint8_t sf2[600], sf3[274];
        FrameResult r;
        Shared& sh = ctx->state<Shared>();
        if (sh.pol.count(key)) pol_ = sh.pol[key];
        int pol = 0;
        for (int p : {pol_, -pol_}) {
            for (size_t i = 0; i < soft.size(); i++) soft[i] = static_cast<float>(p) * buf_[i];
            r = cnav2_decode(soft.data(), sf2, sf3);
            if (r.ok2 && r.sf1 >= 0 && r.sf1 < 400) {
                pol = p;
                break;
            }
        }
        if (!pol) {
            frame_fail++;
            return;
        }
        pol_ = sh.pol[key] = pol;
        Cnav2Sf2 s;
        cnav2_sf2_decode(sf2, &s);
        double tf = cnav2_frame_tow(s.itow, r.sf1);
        // the TOI (BCH, no CRC over it) only when clear against the frame's level (fec.hpp
        // word_clear: erased symbols count nothing); else the time runs on - none taken from it
        uint8_t tw[52];
        l1c_toi_encode(r.sf1, tw);
        const bool toi_clear = word_clear(tw, soft.data(), 52, typical_amp(soft.data(), 1800)) >= 0.6f;
        if (!have_time_ && !toi_clear) return;
        if (have_time_) {
            const double pred = std::fmod(ref_t_ + static_cast<double>(kf - ref_k_) * 0.010, WEEK_S);
            if (!toi_clear) tf = pred;
            // the TOI word inverted whole is another TOI's - 256 off (its 9th bit inverts the
            // rest, IS-GPS-800J 3.2.3.2): a half-cycle slip between subframes 1 and 2 reads the
            // TOI so while subframe 2 decodes upright. The one that continues the time is it
            if (std::fabs(wrap_week(cnav2_frame_tow(s.itow, r.sf1 ^ 256) - pred)) <= 0.0005) {
                tf = pred;
                r.sf1 ^= 256;
                ctx->log.push_back(sat_name(key) + "-L1C: CNAV-2 TOI read inverted (" + std::to_string(r.sf1 ^ 256) + " for " +
                                   std::to_string(r.sf1) + ") - its subframe 1's polarity was the other");
            }
            const double dt = wrap_week(tf - pred);
            if (std::fabs(dt) > 0.0005) {
                time_jumps++;
                last_jump_s = dt;
                char b[160];
                snprintf(b, sizeof b, "%s-L1C: CNAV-2 time jumped %+.3f s (TOI %d, ITOW %d)", sat_name(key).c_str(), dt, r.sf1, s.itow);
                ctx->notes.push_back(b);
            }
        }
        have_time_ = true;
        ref_k_ = kf;
        ref_t_ = tf;
        week_ = s.wn;
        toi_ = r.sf1;
        itow_ = s.itow;
        l1c_bad_ = s.l1c_health != 0;
        frames++;
        last_frame_t = ctx->host_t;
        const Sys sys = sat_sys(key);
        eph_ = cnav2_eph(s, sys, key);
        eph_.t_complete = ctx->host_t;
        have_eph_ = true;
        if (frames == 1) ctx->notes.push_back(sat_name(key) + "-L1C: CNAV-2 decoded (week " + std::to_string(s.wn) + ")");
        // its fields at full precision once per issue (the offline tests compare them with the generator's)
        if (logged_ != eph_.toe + s.top * 1e-6) {
            logged_ = eph_.toe + s.top * 1e-6;
            char b[1000];
            snprintf(b, sizeof b,
                     "%s-L1C: CNAV-2 ephemeris WN %d ITOW %d TOI %d top %.0f toe %.0f sqrta %.17g adot %.17g dn %.17g dndot %.17g e %.17g "
                     "i0 %.17g omega0 %.17g omega %.17g m0 %.17g omegadot %.17g idot %.17g cis %.17g cic %.17g crs %.17g crc %.17g "
                     "cus %.17g cuc %.17g af0 %.17g af1 %.17g af2 %.17g tgd %.17g",
                     sat_name(key).c_str(), s.wn, s.itow, r.sf1, s.top, eph_.toe, eph_.sqrta, eph_.adot, eph_.dn, eph_.dndot, eph_.e,
                     eph_.i0, eph_.omega0, eph_.omega, eph_.m0, eph_.omegadot, eph_.idot, eph_.cis, eph_.cic, eph_.crs, eph_.crc,
                     eph_.cus, eph_.cuc, eph_.af0, eph_.af1, eph_.af2, eph_.tgd);
            ctx->log.push_back(b);
        }
        cross_check(tf);
        if (r.ok3) {
            pages_++;
            int prn = 0;
            page_ = cnav2_sf3_page(sf3, &prn);
            Cnav2Utc u;
            // UTC page (GPS 1; QZSS 1 / 61 - UTC(NICT), Japan-area ionosphere): the leap seconds
            if ((page_ == 1 || (sys == Sys::QZSS && page_ == 61)) && cnav2_sf3p1_decode(sf3, &u) && u.dtls > 0 && u.dtls < 64) {
                note_leap(ctx->tr, u.dtls, key, sys == Sys::GPS ? 3 : 2);
            }
        }
    }

    // the CNAV-2 orbit + clock against the LNAV ones of the same satellite (both
    // fresh): broadcast from one control segment upload they agree to ~1 m
    // (different fits); 100 m apart = one of the two signals isn't the satellite's
    void cross_check(double t) {
        auto it = ctx->eph.find(key);
        xbad_ = false;
        xpos_ = xclk_ = NAN;
        if (it == ctx->eph.end() || it->second.kind != Eph::Kind::KEPLER || eph_stale(it->second, t) || eph_stale(eph_, t)) return;
        Vec3 a, b;
        double ca, cb;
        sat_pos(it->second, t, &a, &ca);
        sat_pos(eph_, t, &b, &cb);
        xpos_ = norm(a - b);
        xclk_ = C * (cb - ca);
        if (!(xpos_ <= 100) || !(std::fabs(xclk_) <= 100)) {
            xbad_ = true;
            char m[200];
            snprintf(m, sizeof m, "%s: its L1C (CNAV-2) orbit / clock %.0f m / %+.0f m from its C/A's (LNAV) - one of the two signals is not the satellite's",
                     sat_name(key).c_str(), xpos_, xclk_);
            xtext_ = m;
            ctx->hints.push_back({"cnav2_lnav", key, 2, xtext_});
        }
    }
};

std::unique_ptr<NavDec> make(int key, NavCtx* ctx) { return std::make_unique<Cnav2>(key, ctx); }
const NavReg reg_nav_cnav2_gps(Sig::GPS_L1C, make);
const NavReg reg_nav_cnav2_qzss(Sig::QZS_L1C, make);

// subframe 2 / 3 round trips, a whole frame through the FEC both ways round, the
// orbit (A_REF of each system)
bool selftest(std::string* why) {
    char b[200];
    Eph e;
    e.sys = Sys::QZSS;
    e.key = sat_key(Sys::QZSS, 194);
    e.toe = e.toc = 345600;
    e.sqrta = std::sqrt(42164200.0 + 1234.5);
    e.e = 0.0751;
    e.i0 = 0.72;
    e.omega0 = -2.1;
    e.omega = -1.5708;
    e.m0 = 0.7;
    e.dn = 1.2e-10;
    e.dndot = 3e-17;
    e.adot = 0.0123;
    e.omegadot = -6.7e-10 * PI;
    e.idot = 2.5e-11;
    e.cuc = 1e-6;
    e.cus = -2e-6;
    e.crc = 120;
    e.crs = -80;
    e.cic = 3e-8;
    e.cis = -4e-8;
    e.af0 = 1.7e-4;
    e.af1 = -3e-12;
    e.tgd = -2e-9;
    const Cnav2Sf2 s0 = cnav2_sf2_of(e, Sys::QZSS, 2390, 47);
    uint8_t bits[576];
    cnav2_sf2_encode(s0, bits);
    Cnav2Sf2 s;
    cnav2_sf2_decode(bits, &s);
    const Eph d = cnav2_eph(s, Sys::QZSS, e.key);
    Vec3 p0, p1;
    double c0, c1;
    for (double dt : {-3600.0, 0.0, 3600.0}) {
        sat_pos(e, e.toe + dt, &p0, &c0);
        sat_pos(d, e.toe + dt, &p1, &c1);
        if (norm(p0 - p1) > 0.5 || std::fabs(c0 - c1) * C > 0.1 || s.wn != 2390 || s.itow != 47) {
            snprintf(b, sizeof b, "CNAV-2 subframe 2 round trip: %.2f m / %.2f m apart at toe %+.0f s", norm(p0 - p1), (c0 - c1) * C, dt);
            *why = b;
            return false;
        }
    }
    Cnav2Utc u;
    u.prn = 194;
    u.dtls = u.dtlsf = 18;
    u.a0 = 3e-9;
    u.alpha[0] = 1.1176e-8;
    u.beta[2] = -196608;
    u.tot = 61440;
    u.wnot = 2390;
    uint8_t p3[250];
    cnav2_sf3p1_encode(u, p3);
    Cnav2Utc v;
    if (!cnav2_sf3p1_decode(p3, &v) || v.dtls != 18 || v.prn != 194 || std::fabs(v.alpha[0] - u.alpha[0]) > 1e-12 ||
        v.beta[2] != u.beta[2] || std::fabs(v.a0 - u.a0) > 1e-10) {
        *why = "CNAV-2 subframe 3 page 1 round trip";
        return false;
    }
    // the frame, through the channel coding, the right way up and complemented
    uint8_t sym[1800], o2[600], o3[274];
    cnav2_encode(123, bits, p3, sym);
    std::vector<float> soft(1800);
    for (int pol : {1, -1}) {
        for (int i = 0; i < 1800; i++) soft[static_cast<size_t>(i)] = static_cast<float>(pol * (sym[i] ? -1.0 : 1.0));
        const FrameResult r = cnav2_decode(soft.data(), o2, o3);
        const bool good = r.ok2 && r.ok3 && r.sf1 == 123;
        if (good != (pol > 0)) {
            *why = pol > 0 ? "CNAV-2 frame: not decoded" : "CNAV-2 frame: decoded complemented (the CRC should refuse it)";
            return false;
        }
    }
    if (cnav2_frame_tow(47, 1) != 47 * 7200.0 || cnav2_frame_tow(47, 0) != 47 * 7200.0 + 399 * 18) {
        *why = "CNAV-2 frame time from TOI / ITOW";
        return false;
    }
    *why = "subframe 2 (QZSS A_REF) / subframe 3 page 1 round trip, a frame through the FEC both ways up, TOI time";
    return true;
}
const SelftestReg st_nav_cnav2("nav_cnav2", selftest);

}  // namespace nav_cnav2_impl
}  // namespace

void cnav2_sf2_encode(const Cnav2Sf2& s, uint8_t* bits) {
    using namespace nav_cnav2_impl;
    const double P = PI;
    for (int i = 0; i < 576; i++) bits[i] = 0;
    putu(bits, 1, 13, static_cast<uint64_t>(s.wn & 0x1FFF));
    putu(bits, 14, 8, static_cast<uint64_t>(s.itow));
    putu(bits, 22, 11, static_cast<uint64_t>(std::llround(s.top / 300)));
    putu(bits, 33, 1, static_cast<uint64_t>(s.l1c_health & 1));
    put_s(bits, 34, 5, s.ura_ed, 1);
    putu(bits, 39, 11, static_cast<uint64_t>(std::llround(s.toe / 300)));
    put_s(bits, 50, 26, s.da, std::ldexp(1.0, -9));
    put_s(bits, 76, 25, s.adot, std::ldexp(1.0, -21));
    put_s(bits, 101, 17, s.dn0 / P, std::ldexp(1.0, -44));
    put_s(bits, 118, 23, s.dn0dot / P, std::ldexp(1.0, -57));
    put_s(bits, 141, 33, s.m0 / P, std::ldexp(1.0, -32));
    putu(bits, 174, 33, static_cast<uint64_t>(std::llround(s.e / std::ldexp(1.0, -34))));
    put_s(bits, 207, 33, s.omega / P, std::ldexp(1.0, -32));
    put_s(bits, 240, 33, s.omega0 / P, std::ldexp(1.0, -32));
    put_s(bits, 273, 33, s.i0 / P, std::ldexp(1.0, -32));
    put_s(bits, 306, 17, s.domegadot / P, std::ldexp(1.0, -44));
    put_s(bits, 323, 15, s.idot / P, std::ldexp(1.0, -44));
    put_s(bits, 338, 16, s.cis, std::ldexp(1.0, -30));
    put_s(bits, 354, 16, s.cic, std::ldexp(1.0, -30));
    put_s(bits, 370, 24, s.crs, std::ldexp(1.0, -8));
    put_s(bits, 394, 24, s.crc, std::ldexp(1.0, -8));
    put_s(bits, 418, 21, s.cus, std::ldexp(1.0, -30));
    put_s(bits, 439, 21, s.cuc, std::ldexp(1.0, -30));
    put_s(bits, 460, 5, s.ura_ned0, 1);
    putu(bits, 465, 3, static_cast<uint64_t>(s.ura_ned1 & 7));
    putu(bits, 468, 3, static_cast<uint64_t>(s.ura_ned2 & 7));
    put_s(bits, 471, 26, s.af0, std::ldexp(1.0, -35));
    put_s(bits, 497, 20, s.af1, std::ldexp(1.0, -48));
    put_s(bits, 517, 10, s.af2, std::ldexp(1.0, -60));
    put_s(bits, 527, 13, s.tgd, std::ldexp(1.0, -35));
    put_s(bits, 540, 13, s.isc_l1cp, std::ldexp(1.0, -35));
    put_s(bits, 553, 13, s.isc_l1cd, std::ldexp(1.0, -35));
    putu(bits, 566, 1, static_cast<uint64_t>(s.isf & 1));
    putu(bits, 567, 8, static_cast<uint64_t>(s.wnop & 0xFF));
}

void cnav2_sf2_decode(const uint8_t* bits, Cnav2Sf2* s) {
    using namespace nav_cnav2_impl;
    const double P = PI;
    s->wn = static_cast<int>(getu(bits, 1, 13));
    s->itow = static_cast<int>(getu(bits, 14, 8));
    s->top = getu(bits, 22, 11) * 300.0;
    s->l1c_health = static_cast<int>(getu(bits, 33, 1));
    s->ura_ed = static_cast<int>(gets(bits, 34, 5));
    s->toe = getu(bits, 39, 11) * 300.0;
    s->da = sc(gets(bits, 50, 26), -9);
    s->adot = sc(gets(bits, 76, 25), -21);
    s->dn0 = sc(gets(bits, 101, 17), -44) * P;
    s->dn0dot = sc(gets(bits, 118, 23), -57) * P;
    s->m0 = sc(gets(bits, 141, 33), -32) * P;
    s->e = static_cast<double>(getu(bits, 174, 33)) * std::ldexp(1.0, -34);
    s->omega = sc(gets(bits, 207, 33), -32) * P;
    s->omega0 = sc(gets(bits, 240, 33), -32) * P;
    s->i0 = sc(gets(bits, 273, 33), -32) * P;
    s->domegadot = sc(gets(bits, 306, 17), -44) * P;
    s->idot = sc(gets(bits, 323, 15), -44) * P;
    s->cis = sc(gets(bits, 338, 16), -30);
    s->cic = sc(gets(bits, 354, 16), -30);
    s->crs = sc(gets(bits, 370, 24), -8);
    s->crc = sc(gets(bits, 394, 24), -8);
    s->cus = sc(gets(bits, 418, 21), -30);
    s->cuc = sc(gets(bits, 439, 21), -30);
    s->ura_ned0 = static_cast<int>(gets(bits, 460, 5));
    s->ura_ned1 = static_cast<int>(getu(bits, 465, 3));
    s->ura_ned2 = static_cast<int>(getu(bits, 468, 3));
    s->af0 = sc(gets(bits, 471, 26), -35);
    s->af1 = sc(gets(bits, 497, 20), -48);
    s->af2 = sc(gets(bits, 517, 10), -60);
    s->tgd = sc(gets(bits, 527, 13), -35);
    s->isc_l1cp = sc(gets(bits, 540, 13), -35);
    s->isc_l1cd = sc(gets(bits, 553, 13), -35);
    s->isf = static_cast<int>(getu(bits, 566, 1));
    s->wnop = static_cast<int>(getu(bits, 567, 8));
}

Eph cnav2_eph(const Cnav2Sf2& s, Sys sys, int key) {
    Eph e;
    e.key = key;
    e.sys = sys;
    e.toe = e.toc = s.toe;   // (IS-GPS-800J 3.5.3.7.1: toe replaces toc in the clock algorithm)
    e.sqrta = std::sqrt(cnav2_aref(sys) + s.da);
    e.adot = s.adot;
    e.dn = s.dn0;
    e.dndot = s.dn0dot;
    e.m0 = s.m0;
    e.e = s.e;
    e.omega = s.omega;
    e.omega0 = s.omega0;
    e.i0 = s.i0;
    e.omegadot = CNAV2_OMEGADOT_REF * PI + s.domegadot;
    e.idot = s.idot;
    e.cis = s.cis;
    e.cic = s.cic;
    e.crs = s.crs;
    e.crc = s.crc;
    e.cus = s.cus;
    e.cuc = s.cuc;
    e.af0 = s.af0;
    e.af1 = s.af1;
    e.af2 = s.af2;
    e.tgd = s.tgd;
    e.week = s.wn;
    e.health = s.l1c_health;
    e.ura = s.ura_ed;
    return e;
}

Cnav2Sf2 cnav2_sf2_of(const Eph& e, Sys sys, int wn, int itow) {
    Cnav2Sf2 s;
    s.wn = wn;
    s.itow = itow;
    s.top = e.toe;
    s.toe = e.toe;
    s.da = e.sqrta * e.sqrta - cnav2_aref(sys);
    s.adot = e.adot;
    s.dn0 = e.dn;
    s.dn0dot = e.dndot;
    s.m0 = e.m0;
    s.e = e.e;
    s.omega = e.omega;
    s.omega0 = e.omega0;
    s.i0 = e.i0;
    s.domegadot = e.omegadot - CNAV2_OMEGADOT_REF * PI;
    s.idot = e.idot;
    s.cis = e.cis;
    s.cic = e.cic;
    s.crs = e.crs;
    s.crc = e.crc;
    s.cus = e.cus;
    s.cuc = e.cuc;
    s.af0 = e.af0;
    s.af1 = e.af1;
    s.af2 = e.af2;
    s.tgd = e.tgd;
    return s;
}

void cnav2_sf3p1_encode(const Cnav2Utc& u, uint8_t* bits) {
    using namespace nav_cnav2_impl;
    for (int i = 0; i < 250; i++) bits[i] = 0;
    putu(bits, 1, 8, static_cast<uint64_t>(u.prn & 0xFF));
    putu(bits, 9, 6, 1);
    put_s(bits, 15, 16, u.a0, std::ldexp(1.0, -35));
    put_s(bits, 31, 13, u.a1, std::ldexp(1.0, -51));
    put_s(bits, 44, 7, u.a2, std::ldexp(1.0, -68));
    put_s(bits, 51, 8, u.dtls, 1);
    putu(bits, 59, 16, static_cast<uint64_t>(std::llround(u.tot / 16)));
    putu(bits, 75, 13, static_cast<uint64_t>(u.wnot & 0x1FFF));
    putu(bits, 88, 13, static_cast<uint64_t>(u.wnlsf & 0x1FFF));
    putu(bits, 101, 4, static_cast<uint64_t>(u.dn & 15));
    put_s(bits, 105, 8, u.dtlsf, 1);
    static const int ea[4] = {-30, -27, -24, -24}, eb[4] = {11, 14, 16, 16};
    for (int i = 0; i < 4; i++) {
        put_s(bits, 113 + 8 * i, 8, u.alpha[i], std::ldexp(1.0, ea[i]));
        put_s(bits, 145 + 8 * i, 8, u.beta[i], std::ldexp(1.0, eb[i]));
    }
    put_s(bits, 177, 13, u.isc_l1ca, std::ldexp(1.0, -35));
    put_s(bits, 190, 13, u.isc_l2c, std::ldexp(1.0, -35));
    put_s(bits, 203, 13, u.isc_l5i5, std::ldexp(1.0, -35));
    put_s(bits, 216, 13, u.isc_l5q5, std::ldexp(1.0, -35));
}

bool cnav2_sf3p1_decode(const uint8_t* bits, Cnav2Utc* u) {
    using namespace nav_cnav2_impl;
    u->prn = static_cast<int>(getu(bits, 1, 8));
    u->page = static_cast<int>(getu(bits, 9, 6));
    if (u->page != 1 && u->page != 61) return false;
    u->a0 = sc(gets(bits, 15, 16), -35);
    u->a1 = sc(gets(bits, 31, 13), -51);
    u->a2 = sc(gets(bits, 44, 7), -68);
    u->dtls = static_cast<int>(gets(bits, 51, 8));
    u->tot = getu(bits, 59, 16) * 16.0;
    u->wnot = static_cast<int>(getu(bits, 75, 13));
    u->wnlsf = static_cast<int>(getu(bits, 88, 13));
    u->dn = static_cast<int>(getu(bits, 101, 4));
    u->dtlsf = static_cast<int>(gets(bits, 105, 8));
    static const int ea[4] = {-30, -27, -24, -24}, eb[4] = {11, 14, 16, 16};
    for (int i = 0; i < 4; i++) {
        u->alpha[i] = sc(gets(bits, 113 + 8 * i, 8), ea[i]);
        u->beta[i] = sc(gets(bits, 145 + 8 * i, 8), eb[i]);
    }
    u->isc_l1ca = sc(gets(bits, 177, 13), -35);
    u->isc_l2c = sc(gets(bits, 190, 13), -35);
    u->isc_l5i5 = sc(gets(bits, 203, 13), -35);
    u->isc_l5q5 = sc(gets(bits, 216, 13), -35);
    return true;
}

int cnav2_sf3_page(const uint8_t* bits, int* prn) {
    using namespace nav_cnav2_impl;
    if (prn) *prn = static_cast<int>(getu(bits, 1, 8));
    return static_cast<int>(getu(bits, 9, 6));
}

}  // namespace gnss
