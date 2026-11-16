// GPS / QZSS LNAV: parity, subframe fields, the encoder (IS-GPS-200 20.3), and
// the navigation decoder of GPS L1 C/A (and QZSS L1 C/A, L1C/B): bit sync,
// frame sync, subframes, ephemeris, transmit time (nav_lnav.hpp, navdec.hpp)

#include "nav_lnav.hpp"
#include "navdec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>

namespace gnss {

namespace {
namespace nav_lnav_impl {

// IS-GPS-200 Table 20-XIV: which source bits d1..d24 enter D25..D30
// (bit 23 of the mask = d1), and whether D29* (1) or D30* (0) starts the sum
constexpr uint32_t mk(std::initializer_list<int> bits) {
    uint32_t m = 0;
    for (int b : bits) m |= 1u << (24 - b);
    return m;
}
constexpr uint32_t PMASK[6] = {
    mk({1, 2, 3, 5, 6, 10, 11, 12, 13, 14, 17, 18, 20, 23}),
    mk({2, 3, 4, 6, 7, 11, 12, 13, 14, 15, 18, 19, 21, 24}),
    mk({1, 3, 4, 5, 7, 8, 12, 13, 14, 15, 16, 19, 20, 22}),
    mk({2, 4, 5, 6, 8, 9, 13, 14, 15, 16, 17, 20, 21, 23}),
    mk({1, 3, 5, 6, 7, 9, 10, 14, 15, 16, 17, 18, 21, 22, 24}),
    mk({3, 5, 6, 8, 9, 10, 11, 13, 15, 19, 22, 23, 24}),
};
constexpr int PSTAR[6] = {1, 0, 1, 0, 0, 1};   // 1 = D29*, 0 = D30*

int par(uint32_t v) { return __builtin_popcount(v) & 1; }

// field access: IS-GPS-200 bit number b (1..300) of the subframe, n bits in one word
uint32_t get(const uint32_t d[10], int b, int n) {
    const int w = (b - 1) / 30, p = (b - 1) % 30 + 1;   // p = 1..24
    return (d[w] >> (24 - p - n + 1)) & ((1u << n) - 1);
}
int32_t sget(const uint32_t d[10], int b, int n) {
    uint32_t v = get(d, b, n);
    if (v & (1u << (n - 1))) v |= ~((1u << n) - 1);
    return static_cast<int32_t>(v);
}
// a 32-bit field of 8 MSBs at b1 + 24 LSBs at b2
uint32_t get32(const uint32_t d[10], int b1, int b2) { return (get(d, b1, 8) << 24) | get(d, b2, 24); }
void put(uint32_t d[10], int b, int n, uint32_t v) {
    const int w = (b - 1) / 30, p = (b - 1) % 30 + 1;
    const int sh = 24 - p - n + 1;
    const uint32_t m = ((1u << n) - 1) << sh;
    d[w] = (d[w] & ~m) | ((v << sh) & m);
}
void put32(uint32_t d[10], int b1, int b2, uint32_t v) {
    put(d, b1, 8, v >> 24);
    put(d, b2, 24, v & 0xFFFFFF);
}
int32_t scaled(double v, double lsb) { return static_cast<int32_t>(std::llround(v / lsb)); }

}  // namespace nav_lnav_impl
}  // namespace

uint32_t lnav_parity(uint32_t d24, unsigned prev) {
    using namespace nav_lnav_impl;
    const int d29s = (prev >> 1) & 1, d30s = prev & 1;
    uint32_t p = 0;
    for (int i = 0; i < 6; i++) p = (p << 1) | static_cast<uint32_t>((PSTAR[i] ? d29s : d30s) ^ par(d24 & PMASK[i]));
    return p;
}

uint32_t lnav_encode(uint32_t d24, unsigned prev) {
    d24 &= 0xFFFFFF;
    const uint32_t D = (prev & 1) ? (d24 ^ 0xFFFFFF) : d24;
    return (D << 6) | lnav_parity(d24, prev);
}

uint32_t lnav_encode_nib(uint32_t d24, unsigned prev) {
    for (uint32_t t = 0; t < 4; t++) {
        const uint32_t w = lnav_encode((d24 & ~3u) | t, prev);
        if ((w & 3) == 0) return w;
    }
    return lnav_encode(d24, prev);
}

bool lnav_check(uint32_t w30, unsigned prev, uint32_t* d24) {
    const uint32_t D = (w30 >> 6) & 0xFFFFFF;
    const uint32_t d = (prev & 1) ? (D ^ 0xFFFFFF) : D;
    if (lnav_parity(d, prev) != (w30 & 0x3F)) return false;
    *d24 = d;
    return true;
}

Eph lnav_to_eph(const LnavEph& l, int key) {
    // URA index -> metres (IS-GPS-200 20.3.3.3.1.3: the upper bound of each range)
    static const double URA_M[16] = {2.4, 3.4, 4.85, 6.85, 9.65, 13.65, 24, 48, 96, 192, 384, 768, 1536, 3072, 6144, 0};
    Eph e;
    e.key = key;
    e.sys = sat_sys(key);
    e.toe = l.toe;
    e.toc = l.toc;
    e.sqrta = l.sqrta;
    e.e = l.e;
    e.i0 = l.i0;
    e.omega0 = l.omega0;
    e.omega = l.omega;
    e.m0 = l.m0;
    e.dn = l.dn;
    e.idot = l.idot;
    e.omegadot = l.omegadot;
    e.cuc = l.cuc;
    e.cus = l.cus;
    e.crc = l.crc;
    e.crs = l.crs;
    e.cic = l.cic;
    e.cis = l.cis;
    e.af0 = l.af0;
    e.af1 = l.af1;
    e.af2 = l.af2;
    e.tgd = l.tgd;
    e.week = l.week10 >= 0 ? 2048 + l.week10 : -1;   // weeks 2048.. = 2019-04-07 .. 2038
    e.iode = l.iode2;
    e.iodc = l.iodc;
    e.health = l.health;
    e.ura = l.ura;
    e.ura_m = URA_M[l.ura & 15];
    e.fit4h = l.fit4h;
    e.t_complete = l.t_complete;
    return e;
}

int lnav_subframe(const uint32_t d[10], LnavEph* eph, IonoUtc* iu, int* tow, int* alert) {
    using namespace nav_lnav_impl;
    if ((d[0] >> 16) != 0x8B) return 0;
    *tow = static_cast<int>(get(d, 31, 17));
    if (alert) *alert = static_cast<int>(get(d, 48, 1));
    const int id = static_cast<int>(get(d, 50, 3));
    if (id < 1 || id > 5 || *tow >= 100800) return 0;
    const double P = PI;
    if (id == 1 && eph) {
        eph->week10 = static_cast<int>(get(d, 61, 10));
        eph->l2code = static_cast<int>(get(d, 71, 2));
        eph->ura = static_cast<int>(get(d, 73, 4));
        eph->health = static_cast<int>(get(d, 77, 6));
        eph->iodc = static_cast<int>((get(d, 83, 2) << 8) | get(d, 211, 8));
        eph->tgd = sget(d, 197, 8) * std::ldexp(1.0, -31);
        eph->toc = get(d, 219, 16) * 16.0;
        eph->af2 = sget(d, 241, 8) * std::ldexp(1.0, -55);
        eph->af1 = sget(d, 249, 16) * std::ldexp(1.0, -43);
        eph->af0 = sget(d, 271, 22) * std::ldexp(1.0, -31);
        eph->have1 = true;
    } else if (id == 2 && eph) {
        eph->iode2 = static_cast<int>(get(d, 61, 8));
        eph->crs = sget(d, 69, 16) * std::ldexp(1.0, -5);
        eph->dn = sget(d, 91, 16) * std::ldexp(1.0, -43) * P;
        eph->m0 = static_cast<int32_t>(get32(d, 107, 121)) * std::ldexp(1.0, -31) * P;
        eph->cuc = sget(d, 151, 16) * std::ldexp(1.0, -29);
        eph->e = get32(d, 167, 181) * std::ldexp(1.0, -33);
        eph->cus = sget(d, 211, 16) * std::ldexp(1.0, -29);
        eph->sqrta = get32(d, 227, 241) * std::ldexp(1.0, -19);
        eph->toe = get(d, 271, 16) * 16.0;
        eph->fit4h = get(d, 287, 1) == 0;
        eph->aodo = static_cast<int>(get(d, 288, 5));
        eph->have2 = true;
    } else if (id == 3 && eph) {
        eph->cic = sget(d, 61, 16) * std::ldexp(1.0, -29);
        eph->omega0 = static_cast<int32_t>(get32(d, 77, 91)) * std::ldexp(1.0, -31) * P;
        eph->cis = sget(d, 121, 16) * std::ldexp(1.0, -29);
        eph->i0 = static_cast<int32_t>(get32(d, 137, 151)) * std::ldexp(1.0, -31) * P;
        eph->crc = sget(d, 181, 16) * std::ldexp(1.0, -5);
        eph->omega = static_cast<int32_t>(get32(d, 197, 211)) * std::ldexp(1.0, -31) * P;
        eph->omegadot = sget(d, 241, 24) * std::ldexp(1.0, -43) * P;
        eph->iode3 = static_cast<int>(get(d, 271, 8));
        eph->idot = sget(d, 279, 14) * std::ldexp(1.0, -43) * P;
        eph->have3 = true;
    } else if (id == 4 && iu && get(d, 63, 6) == 56) {   // page 18: ionosphere + UTC
        iu->a[0] = sget(d, 69, 8) * std::ldexp(1.0, -30);
        iu->a[1] = sget(d, 77, 8) * std::ldexp(1.0, -27);
        iu->a[2] = sget(d, 91, 8) * std::ldexp(1.0, -24);
        iu->a[3] = sget(d, 99, 8) * std::ldexp(1.0, -24);
        iu->b[0] = sget(d, 107, 8) * std::ldexp(1.0, 11);
        iu->b[1] = sget(d, 121, 8) * std::ldexp(1.0, 14);
        iu->b[2] = sget(d, 129, 8) * std::ldexp(1.0, 16);
        iu->b[3] = sget(d, 137, 8) * std::ldexp(1.0, 16);
        iu->A1 = sget(d, 151, 24) * std::ldexp(1.0, -50);
        // A0: 24 MSBs in word 7, 8 LSBs in word 8 (the other way round from the ephemeris' 32-bit fields)
        iu->A0 = static_cast<int32_t>((get(d, 181, 24) << 8) | get(d, 211, 8)) * std::ldexp(1.0, -30);
        iu->tot = get(d, 219, 8) * 4096.0;
        iu->wnt = static_cast<int>(get(d, 227, 8));
        iu->dtls = sget(d, 241, 8);
        iu->wnlsf = static_cast<int>(get(d, 249, 8));
        iu->dn = static_cast<int>(get(d, 257, 8));
        iu->dtlsf = sget(d, 271, 8);
        iu->iono = iu->utc = true;
    }
    return id;
}

void lnav_build(int sfid, const LnavEph& e, const IonoUtc& iu, int tow, int week, uint32_t d[10]) {
    using namespace nav_lnav_impl;
    for (int i = 0; i < 10; i++) d[i] = 0;
    put(d, 1, 8, 0x8B);
    put(d, 31, 17, static_cast<uint32_t>(tow));
    put(d, 50, 3, static_cast<uint32_t>(sfid));
    const double P = PI;
    if (sfid == 1) {
        put(d, 61, 10, static_cast<uint32_t>(week % 1024));
        put(d, 71, 2, 1);
        put(d, 73, 4, static_cast<uint32_t>(e.ura));
        put(d, 77, 6, static_cast<uint32_t>(e.health));
        put(d, 83, 2, static_cast<uint32_t>(e.iodc >> 8));
        put(d, 197, 8, static_cast<uint32_t>(scaled(e.tgd, std::ldexp(1.0, -31))));
        put(d, 211, 8, static_cast<uint32_t>(e.iodc & 0xFF));
        put(d, 219, 16, static_cast<uint32_t>(std::llround(e.toc / 16)));
        put(d, 241, 8, static_cast<uint32_t>(scaled(e.af2, std::ldexp(1.0, -55))));
        put(d, 249, 16, static_cast<uint32_t>(scaled(e.af1, std::ldexp(1.0, -43))));
        put(d, 271, 22, static_cast<uint32_t>(scaled(e.af0, std::ldexp(1.0, -31))));
    } else if (sfid == 2) {
        put(d, 61, 8, static_cast<uint32_t>(e.iode2));
        put(d, 69, 16, static_cast<uint32_t>(scaled(e.crs, std::ldexp(1.0, -5))));
        put(d, 91, 16, static_cast<uint32_t>(scaled(e.dn / P, std::ldexp(1.0, -43))));
        put32(d, 107, 121, static_cast<uint32_t>(scaled(e.m0 / P, std::ldexp(1.0, -31))));
        put(d, 151, 16, static_cast<uint32_t>(scaled(e.cuc, std::ldexp(1.0, -29))));
        put32(d, 167, 181, static_cast<uint32_t>(std::llround(e.e / std::ldexp(1.0, -33))));
        put(d, 211, 16, static_cast<uint32_t>(scaled(e.cus, std::ldexp(1.0, -29))));
        put32(d, 227, 241, static_cast<uint32_t>(std::llround(e.sqrta / std::ldexp(1.0, -19))));
        put(d, 271, 16, static_cast<uint32_t>(std::llround(e.toe / 16)));
        put(d, 287, 1, e.fit4h ? 0 : 1);
    } else if (sfid == 3) {
        put(d, 61, 16, static_cast<uint32_t>(scaled(e.cic, std::ldexp(1.0, -29))));
        put32(d, 77, 91, static_cast<uint32_t>(scaled(e.omega0 / P, std::ldexp(1.0, -31))));
        put(d, 121, 16, static_cast<uint32_t>(scaled(e.cis, std::ldexp(1.0, -29))));
        put32(d, 137, 151, static_cast<uint32_t>(scaled(e.i0 / P, std::ldexp(1.0, -31))));
        put(d, 181, 16, static_cast<uint32_t>(scaled(e.crc, std::ldexp(1.0, -5))));
        put32(d, 197, 211, static_cast<uint32_t>(scaled(e.omega / P, std::ldexp(1.0, -31))));
        put(d, 241, 24, static_cast<uint32_t>(scaled(e.omegadot / P, std::ldexp(1.0, -43))));
        put(d, 271, 8, static_cast<uint32_t>(e.iode3));
        put(d, 279, 14, static_cast<uint32_t>(scaled(e.idot / P, std::ldexp(1.0, -43))));
    } else if (sfid == 4) {
        // page 18 (SV ID 56): ionosphere + UTC
        put(d, 61, 2, 1);
        put(d, 63, 6, 56);
        put(d, 69, 8, static_cast<uint32_t>(scaled(iu.a[0], std::ldexp(1.0, -30))));
        put(d, 77, 8, static_cast<uint32_t>(scaled(iu.a[1], std::ldexp(1.0, -27))));
        put(d, 91, 8, static_cast<uint32_t>(scaled(iu.a[2], std::ldexp(1.0, -24))));
        put(d, 99, 8, static_cast<uint32_t>(scaled(iu.a[3], std::ldexp(1.0, -24))));
        put(d, 107, 8, static_cast<uint32_t>(scaled(iu.b[0], std::ldexp(1.0, 11))));
        put(d, 121, 8, static_cast<uint32_t>(scaled(iu.b[1], std::ldexp(1.0, 14))));
        put(d, 129, 8, static_cast<uint32_t>(scaled(iu.b[2], std::ldexp(1.0, 16))));
        put(d, 137, 8, static_cast<uint32_t>(scaled(iu.b[3], std::ldexp(1.0, 16))));
        put(d, 151, 24, static_cast<uint32_t>(scaled(iu.A1, std::ldexp(1.0, -50))));
        const uint32_t a0 = static_cast<uint32_t>(scaled(iu.A0, std::ldexp(1.0, -30)));
        put(d, 181, 24, a0 >> 8);
        put(d, 211, 8, a0 & 0xFF);
        put(d, 219, 8, static_cast<uint32_t>(std::llround(iu.tot / 4096)));
        put(d, 227, 8, static_cast<uint32_t>(iu.wnt & 0xFF));
        put(d, 241, 8, static_cast<uint32_t>(iu.dtls));
        put(d, 249, 8, static_cast<uint32_t>(iu.wnlsf & 0xFF));
        put(d, 257, 8, static_cast<uint32_t>(iu.dn));
        put(d, 271, 8, static_cast<uint32_t>(iu.dtlsf));
    } else {
        // subframe 5: a dummy almanac page (data ID 1, SV ID 51 = health page shape)
        put(d, 61, 2, 1);
        put(d, 63, 6, 51);
    }
}

namespace {
namespace nav_lnav_impl {

constexpr size_t MAX_BITS = 1500;

double wrap_mod(double x, double m) {
    x = std::fmod(x, m);
    return x < 0 ? x + m : x;
}

uint32_t word_at(const std::deque<uint8_t>& b, size_t at) {
    uint32_t w = 0;
    for (size_t i = 0; i < 30; i++) w = (w << 1) | b[at + i];
    return w;
}

// the modules' subframe 4 / 5 readers per system (LnavPageReg)
std::vector<LnavPageFn>* page_hooks() {
    static std::vector<LnavPageFn> t[NUM_SYS];
    return t;
}

// LNAV on a 1 ms code (GPS / QZSS L1 C/A): 50 bit/s = 20 epochs per bit
class Lnav : public NavDec {
public:
    Lnav(int key_, NavCtx* ctx_) : NavDec(key_, ctx_) {}

    void epoch(int64_t k, cf prompt, bool lk, int64_t locked_ms) override {
        const uint64_t e = static_cast<uint64_t>(k);
        const double I = prompt.real();
        // a bit is only refused for a gap or a lost signal: the words' parity judges the rest
        if (bit_phase_ < 0) {
            // the prompts are kept until the bit edges are known: the bits are then
            // rebuilt back to the lock (a subframe 1 that began meanwhile isn't lost)
            if (ih_.empty() || ih_ms0_ + ih_.size() != e) {
                ih_.clear();
                ih_ok_.clear();
                ih_ms0_ = e;
            }
            ih_.push_back(static_cast<float>(I));
            ih_ok_.push_back(lk ? 1 : 0);
            if (ih_.size() > 8000) {
                ih_.pop_front();
                ih_ok_.pop_front();
                ih_ms0_++;
            }
            // bit sync: the 20 ms windows without a bit edge inside sum the most
            // energy (a data transition inside one cancels part of it). Tried every
            // 200 ms over up to 3 s of the prompts since the phase lock; the same
            // phase three times in a row. (Counting 1 ms sign changes - the usual
            // way - fails under ~38 dB-Hz: noise flips every ~10 ms there)
            if (locked_ms < 100) {
                bs_hits_ = 0;
                return;
            }
            if (e % 200 != 0) return;
            const uint64_t locked = std::min<uint64_t>(static_cast<uint64_t>(locked_ms), 3000);
            const uint64_t a0 = std::max<uint64_t>(ih_ms0_, e + 1 - std::min<uint64_t>(locked, e + 1));
            if (e + 1 - a0 < 600) return;
            double En[20] = {};
            for (uint64_t k2 = 0; k2 < 20; k2++) {
                uint64_t s = a0 + (k2 + 20 - a0 % 20) % 20;
                int nbits = 0;
                for (; s + 20 <= e + 1; s += 20) {
                    double acc = 0;
                    bool ok = true;
                    for (uint64_t q = s; q < s + 20; q++) {
                        acc += ih_[static_cast<size_t>(q - ih_ms0_)];
                        ok = ok && ih_ok_[static_cast<size_t>(q - ih_ms0_)];
                    }
                    if (!ok) continue;
                    En[k2] += acc * acc;
                    nbits++;
                }
                if (nbits) En[k2] /= nbits;
            }
            int b = 0;
            double mean = 0, lo = 1e300;
            for (int k2 = 0; k2 < 20; k2++) {
                if (En[k2] > En[b]) b = k2;
                mean += En[k2] / 20;
                lo = std::min(lo, En[k2]);
            }
            // a peak, and enough data transitions to tell (not all bits alike)
            const bool peak = En[b] > En[(b + 1) % 20] && En[b] > En[(b + 19) % 20] && En[b] >= 1.15 * mean && lo <= 0.85 * En[b];
            if (!peak) bs_hits_ = 0;
            else if (bs_cand_ == b) bs_hits_++;
            else {
                bs_cand_ = b;
                bs_hits_ = 1;
            }
            if (bs_hits_ < 3) return;
            bit_phase_ = b;
            // the bits since the history began, then the one in progress
            uint64_t s = ih_ms0_;
            while (static_cast<int>(s % 20) != b) s++;
            for (; s + 20 <= e + 1; s += 20) {
                double acc = 0;
                bool ok = true;
                for (uint64_t q = s; q < s + 20; q++) {
                    acc += ih_[static_cast<size_t>(q - ih_ms0_)];
                    ok = ok && ih_ok_[static_cast<size_t>(q - ih_ms0_)];
                }
                nav_bit(acc < 0 ? 1 : 0, ok, s);
            }
            bit_acc_ = 0;
            bit_cnt_ = 0;
            bit_bad_ = false;
            for (uint64_t q = s; q <= e; q++) {
                bit_acc_ += ih_[static_cast<size_t>(q - ih_ms0_)];
                bit_cnt_++;
                bit_bad_ = bit_bad_ || !ih_ok_[static_cast<size_t>(q - ih_ms0_)];
            }
            ih_.clear();
            ih_ok_.clear();
            return;
        }
        if (static_cast<int>(e % 20) == bit_phase_) {
            bit_acc_ = 0;
            bit_cnt_ = 0;
            bit_bad_ = !lk;
        }
        bit_acc_ += I;
        bit_cnt_++;
        if (!lk) bit_bad_ = true;
        if (bit_cnt_ == 20) nav_bit(bit_acc_ < 0 ? 1 : 0, !bit_bad_, e - 19);
    }

    void gap(int64_t k) override {
        bit_bad_ = true;
        // the bit clock keeps running through the gap
        if (bit_phase_ >= 0) {
            const uint64_t e = static_cast<uint64_t>(k);
            if (static_cast<int>(e % 20) == bit_phase_) {
                bit_acc_ = 0;
                bit_cnt_ = 0;
                bit_bad_ = true;
            }
            bit_cnt_++;
            if (bit_cnt_ == 20) nav_bit(0, false, e - 19);
        }
    }

    bool time_at(int64_t k, double* t) const override {
        if (!have_time_) return false;
        *t = tow_ref_ + static_cast<double>(k - static_cast<int64_t>(ms_ref_)) / 1000.0;
        return true;
    }
    bool time_known() const override { return have_time_; }
    int64_t ref_epoch() const override { return have_time_ ? static_cast<int64_t>(ms_ref_) : -1; }
    void drop_time() override {
        have_time_ = false;
        frame_ = false;
    }
    int sym_phase() const override { return bit_phase_; }
    int sym_epochs() const override { return 20; }
    // (10 bits: in the era of another system's / the PC's week - TimeRefs::full_week - else 2019-2038)
    int gps_week() const override { return week_near(week_, ctx->tr); }
    const char* state() const override {
        if (ctx->eph.count(key)) return "ephemeris";
        if (have_time_) return "frame sync";
        if (bit_phase_ >= 0) return "bit sync";
        return "tracking";
    }

private:
    // bit sync
    std::deque<float> ih_;          // prompts (I) until the bit edges are known
    std::deque<uint8_t> ih_ok_;
    uint64_t ih_ms0_ = 0;
    int bit_phase_ = -1;
    int bs_cand_ = -1, bs_hits_ = 0; // the bit phase the last energy tests agreed on, how often
    double bit_acc_ = 0;
    int bit_cnt_ = 0;
    bool bit_bad_ = false;          // a coasted epoch inside the bit
    // navigation bits (raw sign, 1 = negative), with the epoch index of each bit's start
    std::deque<uint8_t> bits_;
    std::deque<uint8_t> bit_ok_;
    uint64_t bit_ms0_ = 0;          // epoch index of bits[0]
    bool frame_ = false;
    size_t sf_pos_ = 0;             // index in bits of the next subframe's first bit
    int sf_fail_ = 0;
    // transmit time: epoch ms_ref began at tow_ref (GPS seconds of week)
    bool have_time_ = false;
    uint64_t ms_ref_ = 0;
    double tow_ref_ = 0;
    int week_ = -1;
    // the time's confirmation: the reference followed by a subframe that agreed; a jump waiting
    // for the next subframe (its size, subframe, TOW and the time before it)
    bool ref_ok_ = false, pend_jump_ = false;
    double pend_dt_ = 0, pend_ts_ = 0, old_tow_ = 0;
    int pend_sfid_ = 0;
    uint64_t old_ms_ = 0;
    LnavEph eph_new_;               // being collected

    void nav_bit(uint8_t bit, bool ok, uint64_t start) {
        if (bits_.empty()) bit_ms0_ = start;
        else if (bit_ms0_ + 20 * bits_.size() != start) {   // a hole: start over
            bits_.clear();
            bit_ok_.clear();
            bit_ms0_ = start;
            frame_ = false;
        }
        bits_.push_back(bit);
        bit_ok_.push_back(ok ? 1 : 0);
        bit_bad_ = false;
        while (bits_.size() > MAX_BITS) {
            bits_.pop_front();
            bit_ok_.pop_front();
            bit_ms0_ += 20;
            if (sf_pos_ > 0) sf_pos_--;
            else frame_ = false;
        }
        if (!frame_) frame_search();
        while (frame_ && bits_.size() >= sf_pos_ + 300) {
            const size_t at = sf_pos_;
            sf_pos_ += 300;
            subframe(at);
        }
    }

    void frame_search() {
        if (bits_.size() < 62) return;
        const size_t s = bits_.size() - 60;
        for (size_t i = s - 2; i < bits_.size(); i++)
            if (!bit_ok_[i]) return;
        const unsigned prev = (static_cast<unsigned>(bits_[s - 2]) << 1) | bits_[s - 1];
        uint32_t d1 = 0, d2 = 0;
        const uint32_t w1 = word_at(bits_, s), w2 = word_at(bits_, s + 30);
        if (!lnav_check(w1, prev, &d1) || (d1 >> 16) != 0x8B) return;
        if (!lnav_check(w2, w1 & 3, &d2)) return;
        const int sfid = static_cast<int>((d2 >> 2) & 7);
        const int tow = static_cast<int>(d2 >> 7);
        if (sfid < 1 || sfid > 5 || tow >= 100800) return;
        // a data word whose first 8 bits happen to be the preamble (1 in 256 - every word passes
        // parity: an offset of whole words keeps it): QZSS J04's first "subframe 3" began 7 words
        // before the real TLM and said TOW 258 s -> a -259444 s "jump" (a replay finding) 6 s later.
        // A real TLM / HOW: the subframe ID follows from the HOW's TOW count (frames start on the
        // 30 s), and the HOW and the word before the TLM (word 10) end in their t bits' 00
        if ((tow + 100799) % 5 + 1 != sfid || (prev != 0 && prev != 3) || ((w2 & 3) != 0 && (w2 & 3) != 3)) return;
        frame_ = true;
        sf_pos_ = s;
        sf_fail_ = 0;
    }

    void subframe(size_t at) {
        if (at < 2) {
            frame_ = false;
            return;
        }
        uint32_t d[10];
        unsigned prev = (static_cast<unsigned>(bits_[at - 2]) << 1) | bits_[at - 1];
        bool all = true, tlm_how = true;
        for (int w = 0; w < 10; w++) {
            const size_t p = at + 30 * static_cast<size_t>(w);
            bool ok = true;
            for (size_t i = 0; i < 30; i++) ok = ok && bit_ok_[p + i];
            const uint32_t raw = word_at(bits_, p);
            if (!ok || !lnav_check(raw, prev, &d[w])) {
                all = false;
                if (w < 2) tlm_how = false;
                d[w] = 0;
            }
            prev = raw & 3;
        }
        if (!tlm_how || (d[0] >> 16) != 0x8B) {
            frame_fail++;
            if (++sf_fail_ >= 2) frame_ = false;
            return;
        }
        sf_fail_ = 0;
        if (!all) frame_fail++;
        // QZSS: the HOW's alert flag = don't use the signal (IS-QZSS-PNT-006 5.4.1) - its
        // default message on an error (Table 4.1.1-4) sends it with words 3-10 failing
        // parity, so it is read from a good TLM / HOW alone
        if (sat_sys(key) == Sys::QZSS) qzss_alert(((d[1] >> 6) & 1) != 0);
        int tow = 0, alert = 0;
        const int sfid = static_cast<int>((d[1] >> 2) & 7);
        // the subframe's first bit: its start epoch and GPS time
        const uint64_t ms_sf = bit_ms0_ + 20 * at;
        const int tw = static_cast<int>(d[1] >> 7);
        double ts = (tw - 1) * 6.0;
        if (ts < 0) ts += WEEK_S;
        if (have_time_) {
            const double run = tow_ref_ + static_cast<double>(ms_sf - ms_ref_) / 1000.0;
            const double pred = wrap_mod(run, WEEK_S);
            const double dt = wrap_week(ts - pred);
            // a jump is reported once the next subframe follows the new time, and only from a time
            // the subframes had confirmed: a reference from ONE subframe that the next contradicts
            // was a false frame sync, corrected without a word (a "jump" from it raised a replay
            // finding on a genuine QZSS satellite); a single bad subframe that the next one
            // contradicts again (back on the old time) is no jump either. (The reference is always
            // the latest subframe - set below)
            if (pend_jump_) {
                pend_jump_ = false;
                if (std::fabs(dt) <= 0.0005) {
                    time_jumps++;
                    last_jump_s = pend_dt_;
                    char b[160];
                    snprintf(b, sizeof b, "%s: transmit time jumped %+.3f s (subframe %d says TOW %.0f s)", sat_name(key).c_str(), pend_dt_,
                             pend_sfid_, pend_ts_);
                    ctx->notes.push_back(b);
                    ref_ok_ = true;
                } else {
                    ref_ok_ = std::fabs(wrap_week(ts - wrap_mod(old_tow_ + static_cast<double>(ms_sf - old_ms_) / 1000.0, WEEK_S))) <= 0.0005;
                }
            } else if (std::fabs(dt) > 0.0005) {
                if (ref_ok_) {
                    pend_jump_ = true;
                    pend_dt_ = dt;
                    pend_sfid_ = sfid;
                    pend_ts_ = ts;
                    old_ms_ = ms_ref_;
                    old_tow_ = tow_ref_;
                }
                ref_ok_ = false;
            } else {
                ref_ok_ = true;
            }
            // the week turned (TOW 0) since the last subframe: the week of the time
            // reference follows - else the fix is dated a week early until the
            // next subframe 1 (gps_week: the week of time_at(ref_epoch()))
            if (week_ >= 0 && run >= WEEK_S && std::fabs(dt) < 1) week_ += static_cast<int>(run / WEEK_S);
        }
        if (!have_time_) ref_ok_ = pend_jump_ = false;
        have_time_ = true;
        ms_ref_ = ms_sf;
        tow_ref_ = ts;
        frames++;
        if (!all) return;   // the fields only from a whole subframe
        // QZSS's page 18 holds its own (Japan-area) ionosphere: GPS's alone goes
        // into ctx->iu - the leap seconds are the same from either
        IonoUtc qz;
        const bool gps = sat_sys(key) == Sys::GPS;
        IonoUtc& iu = gps ? ctx->iu : qz;
        if (sfid >= 1 && sfid <= 3) dup_check(sfid, tw, d);
        const int id = lnav_subframe(d, &eph_new_, &iu, &tow, &alert);
        if (id == 4 || id == 5)
            for (LnavPageFn fn : page_hooks()[static_cast<size_t>(sat_sys(key))]) fn(d, key, ctx);
        if (id == 4 && iu.utc) note_leap(ctx->tr, iu.dtls, key, gps ? 3 : 2);   // (QZSS's: another system's)
        if (id == 1 && eph_new_.week10 >= 0) week_ = 2048 + eph_new_.week10;   // weeks 2048.. = 2019-04-07 .. 2038
        if (id >= 1 && id <= 3 && eph_new_.complete() && !foreign(eph_new_.sqrta)) {
            LnavEph n = eph_new_;
            n.prn = sat_num(key);
            auto it = ctx->eph.find(key);
            const bool have = it != ctx->eph.end();
            if (have && it->second.iode == n.iode2) {
                // the same issue of data again: it must not have changed
                const Eph& o = it->second;
                const bool same = std::fabs(o.sqrta - n.sqrta) < 1e-6 && std::fabs(o.m0 - n.m0) < 1e-9 &&
                                  std::fabs(o.omega0 - n.omega0) < 1e-9 && std::fabs(o.toe - n.toe) < 1 &&
                                  std::fabs(o.af0 - n.af0) < 1e-12 && std::fabs(o.e - n.e) < 1e-10;
                if (!same) {
                    eph_mismatch++;
                    ctx->notes.push_back(sat_name(key) + ": ephemeris changed without a new issue of data (IODE " +
                                         std::to_string(n.iode2) + ")");
                }
            } else {
                if (!have) ctx->notes.push_back(sat_name(key) + ": ephemeris decoded (IODE " + std::to_string(n.iode2) + ")");
                else ctx->notes.push_back(sat_name(key) + ": new ephemeris (IODE " + std::to_string(n.iode2) + ")");
            }
            n.t_complete = ctx->host_t;
            Eph eph = lnav_to_eph(n, key);
            if (sat_sys(key) == Sys::QZSS) eph.health = qzss_health(n.health);
            ctx->eph[key] = eph;
        }
        last_frame_t = ctx->host_t;
    }

    // subframes 1-3 (the satellite's own clock and orbit) bit for bit those of another
    // satellite at the same TOW: one of the two channels is the other's cross-correlation - a
    // carrier that the false-lock watchdog moved onto a strong satellite's line (+995 / +994 Hz:
    // QZSS J01 on GPS G05 at 57 dB-Hz, 26 dB weaker) passed the acquisition's check and decoded
    // its data as its own. dup_key for the receiver (the weaker one dropped)
    struct DupState {
        std::map<int, std::pair<int, std::array<uint32_t, 8>>> sf[3];   // key -> (TOW count, words 3-10)
    };
    void dup_check(int sfid, int tw, const uint32_t d[10]) {
        DupState& s = ctx->state<DupState>();
        std::array<uint32_t, 8> w;
        for (int i = 0; i < 8; i++) w[static_cast<size_t>(i)] = d[i + 2];
        auto& m = s.sf[sfid - 1];
        for (const auto& [k, v] : m)
            if (k != key && v.first == tw && v.second == w) dup_key = k;
        m[key] = {tw, w};
    }
    // an orbit the satellite's system doesn't fly (sqrt A, m^1/2: GPS MEO 5153.6, QZSS
    // 6493.4 - QZO and GEO): another satellite's data, read through a cross-correlation.
    // Not stored; foreign_orbit for the receiver (once)
    bool foreign(double sqrta) {
        const bool qz = sat_sys(key) == Sys::QZSS;
        const double lo = qz ? 6400 : 5100, hi = qz ? 6600 : 5210;
        if (sqrta >= lo && sqrta <= hi) return false;
        if (!foreign_orbit) {
            char b[200];
            snprintf(b, sizeof b, "%s: ephemeris not used - its orbit (sqrt A %.1f) is not a %s orbit (another satellite's data: a cross-correlation?)",
                     sat_name(key).c_str(), sqrta, qz ? "QZSS" : "GPS");
            ctx->notes.push_back(b);
        }
        foreign_orbit = true;
        return true;
    }

    // QZSS's 6 health bits (IS-QZSS-PNT-006 4.1.2.3 (4), Tables 4.1.2-5-1 / -2): the L1
    // health of the signal sent (MSB) + L1C/A, L2C, L5, L1C, L1C/B - the bit of the one
    // NOT sent is always 1 (L1C/B's while L1C/A is sent, and the other way round): the
    // ranging signal is usable when the MSB and its own bit are 0 (Eph::health 0 then;
    // else the 6 bits). + QZ_ALERT while the HOW's alert flag is set
    static constexpr int QZ_ALERT = 0x40;
    int qzss_health(int raw) const {
        const int own = sig == Sig::QZS_CB ? 0x01 : 0x10;
        return ((raw & (0x20 | own)) ? raw : 0) | (qz_alert_ ? QZ_ALERT : 0);
    }
    void qzss_alert(bool on) {
        if (on != qz_alert_)
            ctx->notes.push_back(sat_name(key) + (on ? ": alert flag set - not used (IS-QZSS-PNT 5.4.1)" : ": alert flag cleared"));
        qz_alert_ = on;
        auto it = ctx->eph.find(key);
        if (it != ctx->eph.end()) it->second.health = on ? (it->second.health | QZ_ALERT) : (it->second.health & ~QZ_ALERT);
    }
    bool qz_alert_ = false;
};

std::unique_ptr<NavDec> make_lnav(int key, NavCtx* ctx) { return std::make_unique<Lnav>(key, ctx); }

const NavReg reg_nav_lnav_gps(Sig::GPS_CA, make_lnav);
const NavReg reg_nav_lnav_qzss(Sig::QZS_CA, make_lnav);
const NavReg reg_nav_lnav_qzss_cb(Sig::QZS_CB, make_lnav);   // L1C/B: the same LNAV on a BOC(1,1) C/A code

}  // namespace nav_lnav_impl
}  // namespace

LnavPageReg::LnavPageReg(Sys s, LnavPageFn fn) {
    if (fn) nav_lnav_impl::page_hooks()[static_cast<size_t>(s)].push_back(fn);
}

}  // namespace gnss
