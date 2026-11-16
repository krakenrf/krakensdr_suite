// NavIC (IRNSS) L5 SPS navigation (ISRO-IRNSS-ICD-SPS-1.1): the subframe codec
// (nav_irn.hpp, shared with the generator) and the NavDec of Sig::IRN_L5 -
// symbol sync, the 0xEB90 sync word, de-interleaving + Viterbi + CRC-24Q
// (fec.hpp irn_l5_*), TOWC, the ephemeris / clock of SF1 + SF2, the messages of
// SF3 / SF4 (almanac, UTC / GNSS time offsets, ionosphere + EOP, text) into
// NavCtx::state<irn::State>() (irn_corr.cpp applies its ionosphere to the fix).

#include "nav_irn.hpp"

#include "fec.hpp"
#include "navdec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace gnss {

namespace {
namespace nav_irn_impl {

// a field: 1-based ICD bit, width, two's complement, the LSB (1 for counts)
struct Fd {
    int bit, n;
    bool sgn;
    double lsb;
};
double fget(const uint8_t* b, const Fd& f) {
    const double raw = f.sgn ? static_cast<double>(bits_s(b, f.bit - 1, f.n)) : static_cast<double>(bits_u(b, f.bit - 1, f.n));
    return raw * f.lsb;
}
int iget(const uint8_t* b, const Fd& f) { return static_cast<int>(f.sgn ? bits_s(b, f.bit - 1, f.n) : static_cast<int64_t>(bits_u(b, f.bit - 1, f.n))); }
void fput(uint8_t* b, const Fd& f, double v) {
    int64_t raw = std::llround(v / f.lsb);
    const int64_t hi = f.sgn ? (int64_t{1} << (f.n - 1)) - 1 : (int64_t{1} << f.n) - 1, lo = f.sgn ? -(int64_t{1} << (f.n - 1)) : 0;
    raw = std::clamp(raw, lo, hi);
    bits_put(b, f.bit - 1, f.n, static_cast<uint64_t>(raw));
}

// header (5.9.1)
constexpr Fd TLM{1, 8, false, 1}, TOWC{9, 17, false, 1}, ALERT{26, 1, false, 1}, AUTONAV{27, 1, false, 1}, SFID{28, 2, false, 1};
constexpr Fd MSGID{31, 6, false, 1}, PRNID{257, 6, false, 1};
// SF1 (Table 11)
constexpr Fd WN{31, 10, false, 1}, AF0{41, 22, true, 0x1p-31}, AF1{63, 16, true, 0x1p-43}, AF2{79, 8, true, 0x1p-55},
    URAI{87, 4, false, 1}, TOC{91, 16, false, 16}, TGD{107, 8, true, 0x1p-31}, DN{115, 22, true, 0x1p-41},
    IODEC{137, 8, false, 1}, L5FLAG{155, 1, false, 1}, SFLAG{156, 1, false, 1}, CUC{157, 15, true, 0x1p-28},
    CUS{172, 15, true, 0x1p-28}, CIC{187, 15, true, 0x1p-28}, CIS{202, 15, true, 0x1p-28}, CRC{217, 15, true, 0x1p-4},
    CRS{232, 15, true, 0x1p-4}, IDOT{247, 14, true, 0x1p-43};
// SF2 (Table 12)
constexpr Fd M0{31, 32, true, 0x1p-31}, TOE{63, 16, false, 16}, ECC{79, 32, false, 0x1p-33}, SQRTA{111, 32, false, 0x1p-19},
    OMEGA0{143, 32, true, 0x1p-31}, OMEGA{175, 32, true, 0x1p-31}, OMEGADOT{207, 22, true, 0x1p-41}, I0{229, 32, true, 0x1p-31};
// MT7 almanac (Table 15)
constexpr Fd A_WNA{37, 10, false, 1}, A_E{47, 16, false, 0x1p-21}, A_TOA{63, 16, false, 16}, A_I0{79, 24, true, 0x1p-23},
    A_OMEGADOT{103, 16, true, 0x1p-38}, A_SQRTA{119, 24, false, 0x1p-11}, A_OMEGA0{143, 24, true, 0x1p-23},
    A_OMEGA{167, 24, true, 0x1p-23}, A_M0{191, 24, true, 0x1p-23}, A_AF0{215, 11, true, 0x1p-20}, A_AF1{226, 11, true, 0x1p-38},
    A_PRN{237, 6, false, 1}, A_ISC{243, 8, true, 0x1p-31};
// MT9 / MT26 (Tables 16, 20)
constexpr Fd U_A0UTC{37, 16, true, 0x1p-35}, U_A1UTC{53, 13, true, 0x1p-51}, U_A2UTC{66, 7, true, 0x1p-68}, U_DTLS{73, 8, true, 1},
    U_TOUTC{81, 16, false, 16}, U_WNOUTC{97, 10, false, 1}, U_WNLSF{107, 10, false, 1}, U_DN{117, 4, false, 1},
    U_DTLSF{121, 8, true, 1}, U_A0{129, 16, true, 0x1p-35}, U_A1{145, 13, true, 0x1p-51}, U_A2{158, 7, true, 0x1p-68},
    U_TOT{165, 16, false, 16}, U_WNOT{181, 10, false, 1}, U_ID{191, 3, false, 1};
// MT11 (Table 17)
constexpr Fd E_TEOP{37, 16, false, 16}, E_PMX{53, 21, true, 0x1p-20}, E_PMXD{74, 15, true, 0x1p-21}, E_PMY{89, 21, true, 0x1p-20},
    E_PMYD{110, 15, true, 0x1p-21}, E_DUT1{125, 31, true, 0x1p-24}, E_DUT1D{156, 19, true, 0x1p-25};
constexpr Fd E_ALPHA[4] = {{175, 8, true, 0x1p-30}, {183, 8, true, 0x1p-27}, {191, 8, true, 0x1p-24}, {199, 8, true, 0x1p-24}};
constexpr Fd E_BETA[4] = {{207, 8, true, 0x1p11}, {215, 8, true, 0x1p14}, {223, 8, true, 0x1p16}, {231, 8, true, 0x1p16}};
// MT18 (Table 19)
constexpr Fd T_ID{37, 4, false, 1}, T_BLOCKS{41, 8, false, 1}, T_BLOCK{49, 8, false, 1};

// the idle pattern (5.10.3): alternating 0, 1 (the first 0) over bits a .. b
bool is_idle(const uint8_t* s, int a, int b) {
    for (int k = a; k <= b; k++)
        if (s[k - 1] != static_cast<uint8_t>((k - a) & 1)) return false;
    return true;
}
void put_idle(uint8_t* s, int a, int b) {
    for (int k = a; k <= b; k++) s[k - 1] = static_cast<uint8_t>((k - a) & 1);
}

}  // namespace nav_irn_impl
}  // namespace

bool irn_sub_parse(const uint8_t* s, IrnSub* sub) {
    using namespace nav_irn_impl;
    if (!irn_l5_crc_ok(s)) return false;
    IrnSub r;
    r.tlm = iget(s, TLM);
    r.towc = iget(s, TOWC);
    r.alert = iget(s, ALERT);
    r.autonav = iget(s, AUTONAV);
    r.sfid = iget(s, SFID) + 1;
    IrnEph& e = r.eph;
    if (r.sfid == 1) {
        e.wn = iget(s, WN);
        r.idle = r.alert && is_idle(s, 41, 262);
        e.af0 = fget(s, AF0);
        e.af1 = fget(s, AF1);
        e.af2 = fget(s, AF2);
        e.urai = iget(s, URAI);
        e.toc = fget(s, TOC);
        e.tgd = fget(s, TGD);
        e.dn = fget(s, DN);
        e.iodec = iget(s, IODEC);
        e.l5flag = iget(s, L5FLAG);
        e.sflag = iget(s, SFLAG);
        e.cuc = fget(s, CUC);
        e.cus = fget(s, CUS);
        e.cic = fget(s, CIC);
        e.cis = fget(s, CIS);
        e.crc = fget(s, CRC);
        e.crs = fget(s, CRS);
        e.idot = fget(s, IDOT);
    } else if (r.sfid == 2) {
        r.idle = r.alert && is_idle(s, 31, 262);
        e.m0 = fget(s, M0);
        e.toe = fget(s, TOE);
        e.e = fget(s, ECC);
        e.sqrta = fget(s, SQRTA);
        e.omega0 = fget(s, OMEGA0);
        e.omega = fget(s, OMEGA);
        e.omegadot = fget(s, OMEGADOT);
        e.i0 = fget(s, I0);
    } else {
        IrnMsg& m = r.msg;
        m.id = iget(s, MSGID);
        m.prn = iget(s, PRNID);
        if (m.id == 7) {
            IrnAlm& a = m.alm;
            a.wna = iget(s, A_WNA);
            a.e = fget(s, A_E);
            a.toa = fget(s, A_TOA);
            a.i0 = fget(s, A_I0);
            a.omegadot = fget(s, A_OMEGADOT);
            a.sqrta = fget(s, A_SQRTA);
            a.omega0 = fget(s, A_OMEGA0);
            a.omega = fget(s, A_OMEGA);
            a.m0 = fget(s, A_M0);
            a.af0 = fget(s, A_AF0);
            a.af1 = fget(s, A_AF1);
            a.prn = iget(s, A_PRN);
            a.isc = fget(s, A_ISC);
        } else if (m.id == 9 || m.id == 26) {
            IrnUtc& u = m.utc;
            u.a0utc = fget(s, U_A0UTC);
            u.a1utc = fget(s, U_A1UTC);
            u.a2utc = fget(s, U_A2UTC);
            u.dtls = iget(s, U_DTLS);
            u.toutc = fget(s, U_TOUTC);
            u.wnoutc = iget(s, U_WNOUTC);
            u.wnlsf = iget(s, U_WNLSF);
            u.dn = iget(s, U_DN);
            u.dtlsf = iget(s, U_DTLSF);
            u.a0 = fget(s, U_A0);
            u.a1 = fget(s, U_A1);
            u.a2 = fget(s, U_A2);
            u.tot = fget(s, U_TOT);
            u.wnot = iget(s, U_WNOT);
            u.id = iget(s, U_ID);
        } else if (m.id == 11) {
            IrnEop& o = m.eop;
            o.teop = fget(s, E_TEOP);
            o.pmx = fget(s, E_PMX);
            o.pmxd = fget(s, E_PMXD);
            o.pmy = fget(s, E_PMY);
            o.pmyd = fget(s, E_PMYD);
            o.dut1 = fget(s, E_DUT1);
            o.dut1d = fget(s, E_DUT1D);
            for (int i = 0; i < 4; i++) {
                o.alpha[i] = fget(s, E_ALPHA[i]);
                o.beta[i] = fget(s, E_BETA[i]);
            }
        } else if (m.id == 18) {
            IrnText& t = m.text;
            t.id = iget(s, T_ID);
            t.blocks = iget(s, T_BLOCKS);
            t.block = iget(s, T_BLOCK);
            for (int k = 0; k < 25; k++) t.ch[k] = static_cast<char>(bits_u(s, 56 + 8 * k, 8));
            t.ch[25] = 0;
        }
    }
    *sub = r;
    return true;
}

void irn_sub_build(const IrnSub& r, uint8_t* s) {
    using namespace nav_irn_impl;
    std::fill(s, s + 292, uint8_t{0});
    fput(s, TLM, r.tlm);
    fput(s, TOWC, r.towc);
    fput(s, ALERT, r.alert);
    fput(s, AUTONAV, r.autonav);
    fput(s, SFID, r.sfid - 1);
    const IrnEph& e = r.eph;
    bool bad_crc = false;
    if (r.sfid == 1) {
        fput(s, WN, e.wn);
        if (r.idle) put_idle(s, 41, 262);
        else {
            fput(s, AF0, e.af0);
            fput(s, AF1, e.af1);
            fput(s, AF2, e.af2);
            fput(s, URAI, e.urai);
            fput(s, TOC, e.toc);
            fput(s, TGD, e.tgd);
            fput(s, DN, e.dn);
            fput(s, IODEC, e.iodec);
            fput(s, L5FLAG, e.l5flag);
            fput(s, SFLAG, e.sflag);
            fput(s, CUC, e.cuc);
            fput(s, CUS, e.cus);
            fput(s, CIC, e.cic);
            fput(s, CIS, e.cis);
            fput(s, CRC, e.crc);
            fput(s, CRS, e.crs);
            fput(s, IDOT, e.idot);
        }
    } else if (r.sfid == 2) {
        if (r.idle) put_idle(s, 31, 262);
        else {
            fput(s, M0, e.m0);
            fput(s, TOE, e.toe);
            fput(s, ECC, e.e);
            fput(s, SQRTA, e.sqrta);
            fput(s, OMEGA0, e.omega0);
            fput(s, OMEGA, e.omega);
            fput(s, OMEGADOT, e.omegadot);
            fput(s, I0, e.i0);
        }
    } else {
        const IrnMsg& m = r.msg;
        fput(s, MSGID, m.id);
        fput(s, PRNID, m.prn);
        if (r.idle || m.id == 0) {
            put_idle(s, 37, 256);
            bad_crc = r.idle;
        } else if (m.id == 7) {
            const IrnAlm& a = m.alm;
            fput(s, A_WNA, a.wna);
            fput(s, A_E, a.e);
            fput(s, A_TOA, a.toa);
            fput(s, A_I0, a.i0);
            fput(s, A_OMEGADOT, a.omegadot);
            fput(s, A_SQRTA, a.sqrta);
            fput(s, A_OMEGA0, a.omega0);
            fput(s, A_OMEGA, a.omega);
            fput(s, A_M0, a.m0);
            fput(s, A_AF0, a.af0);
            fput(s, A_AF1, a.af1);
            fput(s, A_PRN, a.prn);
            fput(s, A_ISC, a.isc);
        } else if (m.id == 9 || m.id == 26) {
            const IrnUtc& u = m.utc;
            fput(s, U_A0UTC, u.a0utc);
            fput(s, U_A1UTC, u.a1utc);
            fput(s, U_A2UTC, u.a2utc);
            fput(s, U_DTLS, u.dtls);
            fput(s, U_TOUTC, u.toutc);
            fput(s, U_WNOUTC, u.wnoutc);
            fput(s, U_WNLSF, u.wnlsf);
            fput(s, U_DN, u.dn);
            fput(s, U_DTLSF, u.dtlsf);
            fput(s, U_A0, u.a0);
            fput(s, U_A1, u.a1);
            fput(s, U_A2, u.a2);
            fput(s, U_TOT, u.tot);
            fput(s, U_WNOT, u.wnot);
            fput(s, U_ID, u.id);
        } else if (m.id == 11) {
            const IrnEop& o = m.eop;
            fput(s, E_TEOP, o.teop);
            fput(s, E_PMX, o.pmx);
            fput(s, E_PMXD, o.pmxd);
            fput(s, E_PMY, o.pmy);
            fput(s, E_PMYD, o.pmyd);
            fput(s, E_DUT1, o.dut1);
            fput(s, E_DUT1D, o.dut1d);
            for (int i = 0; i < 4; i++) {
                fput(s, E_ALPHA[i], o.alpha[i]);
                fput(s, E_BETA[i], o.beta[i]);
            }
        } else if (m.id == 18) {
            const IrnText& t = m.text;
            fput(s, T_ID, t.id);
            fput(s, T_BLOCKS, t.blocks);
            fput(s, T_BLOCK, t.block);
            for (int k = 0; k < 25; k++) bits_put(s, 56 + 8 * k, 8, static_cast<uint8_t>(t.ch[k]));
        }
    }
    irn_l5_put_crc(s);
    if (bad_crc) s[262] ^= 1u;   // the SF3 / SF4 idle pattern's CRC is wrong on purpose
}

Eph irn_to_eph(const IrnEph& n, int key) {
    // URA index -> metres (L5 ICD Table 23: the upper bound of each range; 15 = no prediction)
    static const double URA_M[16] = {2.4, 3.4, 4.85, 6.85, 9.65, 13.65, 24, 48, 96, 192, 384, 768, 1536, 3072, 6144, 0};
    const double P = PI;   // semicircles (the GPS value; the ICD gives none - its real ephemerides fit it)
    Eph e;
    e.key = key;
    e.sys = Sys::IRN;
    e.msg = EphMsg::IRN_L5;
    e.toe = n.toe;
    e.toc = n.toc;
    e.sqrta = n.sqrta;
    e.e = n.e;
    e.i0 = n.i0 * P;
    e.omega0 = n.omega0 * P;
    e.omega = n.omega * P;
    e.m0 = n.m0 * P;
    e.dn = n.dn * P;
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
    e.tgd = IRN_GAMMA * n.tgd;
    e.week = 1024 + n.wn;
    e.iode = e.iodc = n.iodec;
    e.health = n.l5flag;
    e.ura = n.urai;
    e.ura_m = URA_M[n.urai & 15];
    return e;
}

Eph irn_alm_to_eph(const IrnAlm& a, int key) {
    const double P = PI;
    Eph e;
    e.key = key;
    e.sys = Sys::IRN;
    e.toe = e.toc = a.toa;
    e.sqrta = a.sqrta;
    e.e = a.e;
    e.i0 = a.i0 * P;
    e.omega0 = a.omega0 * P;
    e.omega = a.omega * P;
    e.m0 = a.m0 * P;
    e.omegadot = a.omegadot * P;
    e.af0 = a.af0;
    e.af1 = a.af1;
    e.week = 1024 + a.wna;
    return e;
}

namespace {
namespace nav_irn_impl {

using IrnState = irn::State;

std::string ns_text(double s) {
    char b[48];
    snprintf(b, sizeof b, "%+.1f ns", s * 1e9);
    return b;
}

// the symbols: 50 sps (25 bit/s after the rate-1/2 code), 20 code epochs each, edges on
// code-epoch starts (3.6) - found by energy as LNAV's bits are; then 600-symbol subframes
class IrnL5 : public NavDec {
public:
    // an ephemeris under this key that L5 didn't give (the L1 SPS message's, kept from the L1
    // band): L5's last one back, else none until L5 gives one (navdec.hpp)
    IrnL5(int key_, NavCtx* ctx_) : NavDec(key_, ctx_) { eph_claim(ctx, key, EphMsg::IRN_L5, "L5"); }

    void epoch(int64_t k, cf prompt, bool lk, int64_t locked_ms) override {
        const uint64_t e = static_cast<uint64_t>(k);
        const double I = prompt.real();
        if (sym_phase_ < 0) {
            // the prompts are kept until the symbol edges are known: the symbols are then
            // rebuilt back to the lock (a subframe that began meanwhile isn't lost)
            if (ih_.empty() || ih_k0_ + ih_.size() != e) {
                ih_.clear();
                ih_ok_.clear();
                ih_k0_ = e;
            }
            ih_.push_back(static_cast<float>(I));
            ih_ok_.push_back(lk ? 1 : 0);
            if (ih_.size() > 16000) {
                ih_.pop_front();
                ih_ok_.pop_front();
                ih_k0_++;
            }
            // the 20 ms windows without a symbol edge inside sum the most energy (the coded
            // symbols change sign about every second one); every 200 ms over up to 3 s since
            // the phase lock, the same phase three times in a row
            if (locked_ms < 100) {
                ss_hits_ = 0;
                return;
            }
            if (e % 200 != 0) return;
            const uint64_t locked = std::min<uint64_t>(static_cast<uint64_t>(locked_ms), 3000);
            const uint64_t a0 = std::max<uint64_t>(ih_k0_, e + 1 - std::min<uint64_t>(locked, e + 1));
            if (e + 1 - a0 < 600) return;
            double En[SYM] = {};
            for (uint64_t ph = 0; ph < SYM; ph++) {
                int n = 0;
                for (uint64_t s = a0 + (ph + SYM - a0 % SYM) % SYM; s + SYM <= e + 1; s += SYM) {
                    double acc = 0;
                    bool ok = true;
                    for (uint64_t q = s; q < s + SYM; q++) {
                        acc += ih_[static_cast<size_t>(q - ih_k0_)];
                        ok = ok && ih_ok_[static_cast<size_t>(q - ih_k0_)];
                    }
                    if (!ok) continue;
                    En[ph] += acc * acc;
                    n++;
                }
                if (n) En[ph] /= n;
            }
            int b = 0;
            double mean = 0, lo = 1e300;
            for (int p = 0; p < SYM; p++) {
                if (En[p] > En[b]) b = p;
                mean += En[p] / SYM;
                lo = std::min(lo, En[p]);
            }
            const bool peak = En[b] > En[(b + 1) % SYM] && En[b] > En[(b + SYM - 1) % SYM] && En[b] >= 1.15 * mean && lo <= 0.85 * En[b];
            if (!peak) ss_hits_ = 0;
            else if (ss_cand_ == b) ss_hits_++;
            else {
                ss_cand_ = b;
                ss_hits_ = 1;
            }
            if (ss_hits_ < 3) return;
            sym_phase_ = b;
            uint64_t s = ih_k0_;
            while (static_cast<int>(s % SYM) != b) s++;
            for (; s + SYM <= e + 1; s += SYM) {
                double acc = 0;
                bool ok = true;
                for (uint64_t q = s; q < s + SYM; q++) {
                    acc += ih_[static_cast<size_t>(q - ih_k0_)];
                    ok = ok && ih_ok_[static_cast<size_t>(q - ih_k0_)];
                }
                symbol(static_cast<float>(acc), ok, s);
            }
            acc_ = 0;
            cnt_ = 0;
            bad_ = false;
            for (uint64_t q = s; q <= e; q++) {
                acc_ += ih_[static_cast<size_t>(q - ih_k0_)];
                cnt_++;
                bad_ = bad_ || !ih_ok_[static_cast<size_t>(q - ih_k0_)];
            }
            ih_.clear();
            ih_ok_.clear();
            return;
        }
        if (static_cast<int>(e % SYM) == sym_phase_) {
            acc_ = 0;
            cnt_ = 0;
            bad_ = !lk;
        }
        acc_ += I;
        cnt_++;
        if (!lk) bad_ = true;
        if (cnt_ == SYM) symbol(static_cast<float>(acc_), !bad_, e - (SYM - 1));
    }

    void gap(int64_t k) override {
        bad_ = true;
        if (sym_phase_ < 0) return;
        const uint64_t e = static_cast<uint64_t>(k);
        if (static_cast<int>(e % SYM) == sym_phase_) {
            acc_ = 0;
            cnt_ = 0;
        }
        cnt_++;
        if (cnt_ == SYM) symbol(0, false, e - (SYM - 1));
    }

    bool time_at(int64_t k, double* t) const override {
        if (!have_time_) return false;
        *t = tow_ref_ + static_cast<double>(k - static_cast<int64_t>(ep_ref_)) / 1000.0;
        return true;
    }
    bool time_known() const override { return have_time_; }
    int64_t ref_epoch() const override { return have_time_ ? static_cast<int64_t>(ep_ref_) : -1; }
    void drop_time() override {
        have_time_ = false;
        frame_ = false;
    }
    int sym_phase() const override { return sym_phase_; }
    int sym_epochs() const override { return SYM; }
    // (NavIC L5's 10-bit week: as LNAV's - TimeRefs::full_week)
    int gps_week() const override { return week_near(week_, ctx->tr); }
    const char* state() const override {
        if (ctx->eph.count(key)) return "ephemeris";
        if (idle_ || (idle34_ && !frames)) return "no navigation data (idle)";
        if (have_time_) return "frame sync";
        if (sym_phase_ >= 0) return "symbol sync";
        return "tracking";
    }
    std::vector<std::pair<std::string, std::string>> details() const override {
        std::vector<std::pair<std::string, std::string>> d;
        char b[200];
        if (week_ >= 0 && have_time_) {
            snprintf(b, sizeof b, "week %d (GPS %d), TOWC %d", week_ - 1024, week_, last_towc_);
            d.push_back({"IRNSS time", b});
        }
        if (sf_order_) d.push_back({"⚠ Subframe order", std::to_string(sf_order_) + " out of the SF1-SF4 cycle"});
        if (sync_bad_) d.push_back({"Sync words without a valid subframe", std::to_string(sync_bad_)});
        if (idle34_)
            d.push_back({"Idle subframes", std::to_string(idle34_) + " (SF3 / SF4 idle pattern, CRC wrong on purpose - no message)"});
        if (alert_) d.push_back({"⚠ Alert", "set: use the navigation data at your own risk (5.9.1.3)"});
        if (idle_) d.push_back({"Navigation data", "idle pattern in SF1 / SF2 (no ephemeris broadcast)"});
        if (const auto* e = ctx->eph.count(key) ? &ctx->eph.at(key) : nullptr) {
            snprintf(b, sizeof b, "IODEC %d, toe %.0f s, L5 flag %d, TGD x gamma %.1f ns", e->iode, e->toe, e->health, e->tgd * 1e9);
            d.push_back({"NavIC ephemeris", b});
        }
        if (const IrnState* s = ctx->find_state<IrnState>()) {
            std::string m;
            for (const auto& [id, n] : s->mt) m += (m.empty() ? "" : ", ") + std::string("MT") + std::to_string(id) + " x" + std::to_string(n);
            if (!m.empty()) d.push_back({"Messages (NavIC)", m});
            auto it = s->ts.find(0);
            if (it != s->ts.end()) d.push_back({"NavIC - GPS time", ns_text(it->second.a0)});
            if (s->iono) {
                snprintf(b, sizeof b, "alpha %.2e %.2e %.2e %.2e, beta %.0f %.0f %.0f %.0f (the L5 delay)", s->eop.alpha[0], s->eop.alpha[1],
                         s->eop.alpha[2], s->eop.alpha[3], s->eop.beta[0], s->eop.beta[1], s->eop.beta[2], s->eop.beta[3]);
                d.push_back({"Ionosphere (NavIC MT11)", b});
            }
        }
        return d;
    }

private:
    static constexpr int SYM = 20;     // epochs per symbol
    static constexpr int SF = 600;     // symbols per subframe
    // symbol sync
    std::deque<float> ih_;
    std::deque<uint8_t> ih_ok_;
    uint64_t ih_k0_ = 0;
    int sym_phase_ = -1;
    int ss_cand_ = -1, ss_hits_ = 0;
    double acc_ = 0;
    int cnt_ = 0;
    bool bad_ = false;
    // symbols (soft, the prompt's raw sign) with the epoch of syms_[0]'s start
    std::deque<float> syms_;
    uint64_t sym_k0_ = 0;
    bool frame_ = false;
    size_t sf_pos_ = 0;                // index in syms_ of the next subframe's sync
    int pol_ = 1;                      // the symbols' polarity (Costas leaves it open; the sync tells)
    int sf_fail_ = 0;
    // time: epoch ep_ref began at tow_ref (IRNSS seconds of week)
    bool have_time_ = false;
    uint64_t ep_ref_ = 0;
    double tow_ref_ = 0;
    int week_ = -1;                    // GPS week of the time reference
    int last_towc_ = 0, last_sfid_ = 0;
    uint64_t last_ep_ = 0;             // epoch of the last good subframe
    int sf_order_ = 0;
    bool sf12_seen_ = false;   // an SF1 / SF2 came (a satellite in message-only mode sends none)
    int sync_bad_ = 0;                 // sync words found whose subframe failed the CRC
    int idle34_ = 0;                   // SF3 / SF4 idle patterns (CRC corrupted on purpose)
    bool alert_ = false, idle_ = false;
    IrnEph sf1_, sf2_;
    bool have1_ = false, have2_ = false;

    void symbol(float v, bool ok, uint64_t start) {
        if (syms_.empty()) sym_k0_ = start;
        else if (sym_k0_ + SYM * syms_.size() != start) {   // a hole: start over
            syms_.clear();
            sym_k0_ = start;
            frame_ = false;
        }
        syms_.push_back(ok ? v : 0.0f);
        bad_ = false;
        while (syms_.size() > 3 * SF) {
            syms_.pop_front();
            sym_k0_ += SYM;
            if (sf_pos_ > 0) sf_pos_--;
            else frame_ = false;
        }
        if (!frame_ && syms_.size() >= SF) frame_search(syms_.size() - SF);
        while (frame_ && syms_.size() >= sf_pos_ + SF) {
            const size_t at = sf_pos_;
            sf_pos_ += SF;
            subframe(at, false);
        }
    }

    // the sync word's agreement at symbol index at: + = upright, - = inverted (16 = all)
    int sync_match(size_t at) const {
        int m = 0;
        for (int i = 0; i < 16; i++) {
            const float v = syms_[at + static_cast<size_t>(i)];
            if (v == 0) return 0;
            m += (v > 0) == (IRN_L5_SYNC[i] == 0) ? 1 : -1;
        }
        return m;
    }

    void frame_search(size_t at) {
        const int m = sync_match(at);
        if (std::abs(m) < 14) return;   // at most one symbol wrong (the CRC decides)
        pol_ = m > 0 ? 1 : -1;
        if (subframe(at, true)) {
            frame_ = true;
            sf_pos_ = at + SF;
            sf_fail_ = 0;
        }
    }

    // decodes the subframe whose sync starts at symbol index at; search: only a good
    // one counts (no failure counted)
    bool subframe(size_t at, bool search) {
        if (!search) {
            // a half-cycle slip since the last subframe turns the symbols over: the sync says
            const int m = sync_match(at);
            if (m * pol_ <= -12) pol_ = -pol_;
        }
        float soft[584];
        for (int i = 0; i < 584; i++) soft[i] = pol_ * syms_[at + 16 + static_cast<size_t>(i)];
        uint8_t bits[292];
        irn_l5_decode(soft, bits);
        IrnSub sub;
        if (!irn_sub_parse(bits, &sub) || sub.towc < 1 || sub.towc > 50400) {
            // an SF3 / SF4 idle pattern: its CRC is wrong on purpose (5.10.3) - 220 bits of
            // the pattern say it is one. A satellite without navigation data sends only
            // these (the real 2019 IRNSS-1A: every subframe "SF4", Alert set, idle). It keeps
            // the frame sync; its TOWC isn't taken (no CRC)
            const int towc = static_cast<int>(bits_u(bits, 8, 17)), sfid = static_cast<int>(bits_u(bits, 27, 2)) + 1;
            if (sfid >= 3 && towc >= 1 && towc <= 50400 && is_idle(bits, 37, 256)) {
                idle34_++;
                sf_fail_ = 0;
                return true;
            }
            if (!search) {
                frame_fail++;
                if (++sf_fail_ >= 2) frame_ = false;
            } else {
                sync_bad_++;   // a sync word whose subframe fails (noise ...): the table shows how often
            }
            return false;
        }
        sf_fail_ = 0;
        const uint64_t ep_sf = sym_k0_ + static_cast<uint64_t>(SYM) * at;
        // TOWC x 12 s is the start of the NEXT subframe (5.9.1.2): this one began 12 s before
        double ts = (sub.towc - 1) * 12.0;
        if (have_time_) {
            const double run = tow_ref_ + static_cast<double>(ep_sf - ep_ref_) / 1000.0;
            const double pred = std::fmod(run, WEEK_S);
            const double dt = wrap_week(ts - pred);
            if (std::fabs(dt) > 0.0005) {
                time_jumps++;
                last_jump_s = dt;
                char b[160];
                snprintf(b, sizeof b, "%s: transmit time jumped %+.3f s (subframe %d says TOWC %d)", sat_name(key).c_str(), dt, sub.sfid,
                         sub.towc);
                ctx->notes.push_back(b);
            }
            // the week turned since the last subframe (TOW 0)
            if (week_ >= 0 && run >= WEEK_S && std::fabs(dt) < 1) week_ += static_cast<int>(run / WEEK_S);
        }
        // the master frame: SF1 .. SF4 in turn, TOWC + 1 each (5.9, Fig. 10) - not from a satellite
        // that sends messages only (never SF1 / SF2) or with its Alert flag set: real I05 / I07 in
        // 2025 sent nothing but CRC-valid SF4s with Alert set ("out of the SF1-SF4 order")
        if (sub.sfid <= 2) sf12_seen_ = true;
        if (last_sfid_ && sf12_seen_ && !sub.alert && ep_sf == last_ep_ + static_cast<uint64_t>(SYM * SF)) {
            if (sub.sfid != last_sfid_ % 4 + 1) {
                sf_order_++;
                ctx->hints.push_back({"irn_sf_order", key, 1, sat_name(key) + ": NavIC subframes out of the SF1-SF4 order"});
            }
        }
        last_sfid_ = sub.sfid;
        last_towc_ = sub.towc;
        last_ep_ = ep_sf;
        have_time_ = true;
        ep_ref_ = ep_sf;
        tow_ref_ = ts;
        frames++;
        last_frame_t = ctx->host_t;
        alert_ = sub.alert != 0;
        IrnState& st = ctx->state<IrnState>();
        if (sub.sfid == 1 || sub.sfid == 2) {
            // the idle pattern: a satellite that sends no navigation data (no PNT)
            if (sub.idle) {
                if (!idle_) ctx->notes.push_back(sat_name(key) + ": no NavIC ephemeris broadcast (idle pattern in subframe " +
                                                 std::to_string(sub.sfid) + ")");
                idle_ = true;
                if (sub.sfid == 1) week_ = 2048 + sub.eph.wn;   // (WN is kept in it)
                return true;
            }
            idle_ = false;
            if (sub.sfid == 1) {
                sf1_ = sub.eph;
                have1_ = true;
                // 10-bit WN: weeks 2048 .. as GPS weeks = IRNSS 1024 .. (2019-04-07 .. 2038-11-20)
                week_ = 2048 + sub.eph.wn;
            } else {
                sf2_ = sub.eph;
                have2_ = true;
            }
            // a set: SF1's toc = SF2's toe (L5 ICD Table 12 note)
            if (have1_ && have2_ && sf1_.toc == sf2_.toe) {
                IrnEph n = sf1_;
                n.m0 = sf2_.m0;
                n.toe = sf2_.toe;
                n.e = sf2_.e;
                n.sqrta = sf2_.sqrta;
                n.omega0 = sf2_.omega0;
                n.omega = sf2_.omega;
                n.omegadot = sf2_.omegadot;
                n.i0 = sf2_.i0;
                Eph e = irn_to_eph(n, key);
                e.t_complete = ctx->host_t;
                const Eph* o = eph_last(ctx, key, EphMsg::IRN_L5);   // (like with like: not the L1 message's)
                const bool have = o != nullptr;
                if (have && o->iode == e.iode && o->toe == e.toe) {
                    const bool same = o->sqrta == e.sqrta && o->m0 == e.m0 && o->omega0 == e.omega0 && o->af0 == e.af0 && o->e == e.e &&
                                      o->i0 == e.i0 && o->omega == e.omega && o->af1 == e.af1;
                    if (!same) {
                        eph_mismatch++;
                        ctx->notes.push_back(sat_name(key) + ": ephemeris changed without a new issue of data (IODEC " +
                                             std::to_string(e.iode) + ")");
                    }
                    e.t_complete = o->t_complete;   // (the same set again)
                } else {
                    ctx->notes.push_back(sat_name(key) + (have ? ": new ephemeris (IODEC " : ": ephemeris decoded (IODEC ") +
                                         std::to_string(e.iode) + ")");
                    // every field as broadcast (ICD units, semicircles) - the offline tests compare them
                    char b[900];
                    snprintf(b, sizeof b,
                             "%s NavIC ephemeris: wn %d af0 %.17g af1 %.17g af2 %.17g urai %d toc %.17g tgd %.17g dn %.17g iodec %d "
                             "l5flag %d sflag %d cuc %.17g cus %.17g cic %.17g cis %.17g crc %.17g crs %.17g idot %.17g m0 %.17g "
                             "toe %.17g e %.17g sqrta %.17g omega0 %.17g omega %.17g omegadot %.17g i0 %.17g",
                             sat_name(key).c_str(), n.wn, n.af0, n.af1, n.af2, n.urai, n.toc, n.tgd, n.dn, n.iodec, n.l5flag, n.sflag,
                             n.cuc, n.cus, n.cic, n.cis, n.crc, n.crs, n.idot, n.m0, n.toe, n.e, n.sqrta, n.omega0, n.omega,
                             n.omegadot, n.i0);
                    ctx->log.push_back(b);
                }
                eph_store(ctx, e);
            }
            return true;
        }
        // subframes 3 / 4: a message (6.1.3)
        const IrnMsg& m = sub.msg;
        st.mt[m.id]++;
        if (m.id == 7 && m.alm.prn >= 1 && m.alm.prn <= 14) {
            Eph a = irn_alm_to_eph(m.alm, sat_key(Sys::IRN, m.alm.prn));
            a.t_complete = ctx->host_t;
            ctx->alm[a.key] = a;
        } else if (m.id == 9 || m.id == 26) {
            // MT9: IRNSS - UTC + IRNSS - GNSS (GNSS ID 0 = GPS); MT26: one time scale (Table 30)
            const int scale = m.id == 9 ? (m.utc.id == 0 ? 0 : 10 + m.utc.id) : m.utc.id;
            st.ts[scale] = m.utc;
            st.ts[8] = m.utc;   // (the UTC part is in both)
            if (scale == 0) {
                ctx->tr.irgp = true;
                ctx->tr.irgp_a0 = m.utc.a0;
                ctx->tr.irgp_a1 = m.utc.a1;
                // a NavIC - GPS offset far from the few ns broadcast normally (8.2 #5)
                if (std::fabs(m.utc.a0) > 1e-6)
                    ctx->hints.push_back({"irn_irgp", key, 1, sat_name(key) + ": NavIC - GPS time offset " + ns_text(m.utc.a0) +
                                                                 " (normally a few ns)"});
            }
            // IRNSST is aligned with GPS time (5.7: 13 s ahead of UTC at its epoch, as GPS): its
            // leap-second count is GPS's (a GPS satellite's page 18 sets it the same)
            if (m.utc.dtls > 0 && m.utc.dtls < 64) {
                note_leap(ctx->tr, m.utc.dtls, key, 2);
            }
        } else if (m.id == 11) {
            st.iono = true;
            st.eop = m.eop;
            st.eop_t = ctx->host_t;
        } else if (m.id == 18) {
            IrnState::Text& t = st.text[m.text.id];
            t.blocks = m.text.blocks;
            std::string s(m.text.ch, 25);
            for (char& c : s)
                if (c < 32 || c > 126) c = ' ';   // the character set isn't stated (ASCII assumed)
            t.part[m.text.block] = s;
            if (t.blocks > 0 && static_cast<int>(t.part.size()) >= t.blocks) {
                std::string all;
                for (const auto& [i, p] : t.part) all += p;
                while (!all.empty() && all.back() == ' ') all.pop_back();
                if (all != t.done) ctx->notes.push_back(sat_name(key) + ": NavIC text message: " + all);
                t.done = all;
                t.part.clear();
            }
        }
        return true;
    }
};

std::unique_ptr<NavDec> make(int key, NavCtx* ctx) { return std::make_unique<IrnL5>(key, ctx); }
const NavReg reg_nav_irn_l5(Sig::IRN_L5, make);

// the codec against the research's independent encoder (navic_l5_nav.py, I10's real
// 2026-10-20 values, TOWC 14424, PRN 10): SF1, SF2, MT26, MT11, MT0 bit for bit; their
// fields back; the FEC round trip; an idle pattern
bool selftest(std::string* why) {
    static const char* REF[5] = {
        "001c2c018947ee2ffbe8008a8c3e402e200000004e1d8a4012003223481333eb80baa62800",
        "001c2c0b130a2e24a8c00178ae8f2badad665a4d90ac08ca1407fd4a90159bfbe12ce31c00",
        "001c2c11a0145ffd00122a42624897120074002062a4262400000000000000002995eff000",
        "001c2c18b2a4213643f5df28e80fe83ffeb6b4dd7bf4f4ef4a0940b605fc000028ddd44c00",
        "001c2c10055555555555555555555555555555555555555555555555555555552bcc0aec00",
    };
    const double P = 3.1415926535898;
    IrnSub sub[5];
    for (auto& s : sub) s.towc = 14424;
    IrnEph& a = sub[0].eph;
    sub[0].sfid = 1;
    a.wn = 393;
    a.af0 = 5.487850867212e-04;
    a.af1 = -2.978595148306e-11;
    a.urai = 2;
    a.toc = 172800;
    a.tgd = -3.259629011154e-09;
    a.dn = 1.686927410155e-08 / P;
    a.cuc = 2.324581146240e-06;
    a.cus = -9.384006261826e-06;
    a.cic = 1.341104507446e-07;
    a.cis = 1.862645149231e-07;
    a.crc = 282.25;
    a.crs = 76.75;
    a.idot = -1.171477368163e-10 / P;
    IrnEph& b = sub[1].eph;
    sub[1].sfid = 2;
    b.m0 = -1.453969782420 / P;
    b.toe = 172800;
    b.e = 7.184635614976e-04;
    b.sqrta = 6.493427415848e+03;
    b.omega0 = -2.587500454157 / P;
    b.omega = 5.393088607216e-02 / P;
    b.omegadot = -1.585066024362e-08 / P;
    b.i0 = 3.314826953562e-02 / P;
    sub[2].sfid = 3;
    sub[2].msg.id = 26;
    sub[2].msg.prn = 10;
    IrnUtc& u = sub[2].msg.utc;
    u.a0utc = 9.458744898438e-09;
    u.a1utc = -2.664535259100e-15;
    u.dtls = 18;
    u.toutc = 173088;
    u.wnoutc = 393;
    u.wnlsf = 137;
    u.dn = 7;
    u.dtlsf = 18;
    u.a0 = 3.376044332981e-09;
    u.a1 = 1.776356839400e-15;
    u.a2 = 2.032879073410e-20;
    u.tot = 173088;
    u.wnot = 393;
    sub[3].sfid = 4;
    sub[3].msg.id = 11;
    sub[3].msg.prn = 10;
    IrnEop& o = sub[3].msg.eop;
    o.teop = 173088;
    o.pmx = 0.1514959335327;
    o.pmxd = -1.236438751221e-03;
    o.pmy = 0.3195810317993;
    o.pmyd = -1.816749572754e-04;
    o.dut1 = -4.019701480865e-02;
    o.dut1d = -1.228421926498e-03;
    const double al[4] = {5.681067705154e-08, 4.395842552185e-07, -2.741813659668e-06, -7.510185241699e-06};
    const double be[4] = {163840, 737280, -8323072, 8323072};
    for (int i = 0; i < 4; i++) {
        o.alpha[i] = al[i];
        o.beta[i] = be[i];
    }
    sub[4].sfid = 3;
    sub[4].msg.id = 0;
    sub[4].msg.prn = 10;
    char w[160];
    for (int t = 0; t < 5; t++) {
        uint8_t s292[296] = {}, ref[296] = {};
        irn_sub_build(sub[t], s292);
        for (int i = 0; i < 74; i++) {
            const char c = REF[t][i];
            const int v = c <= '9' ? c - '0' : c - 'a' + 10;
            for (int j = 0; j < 4; j++) ref[4 * i + j] = static_cast<uint8_t>((v >> (3 - j)) & 1);
        }
        for (int i = 0; i < 292; i++)
            if (s292[i] != ref[i]) {
                snprintf(w, sizeof w, "test %d (SF%d MT%d): bit %d differs from the reference encoder", t, sub[t].sfid, sub[t].msg.id, i + 1);
                *why = w;
                return false;
            }
        // the FEC chain and back (a few symbols wrong)
        uint8_t sym[600], back[292];
        irn_l5_encode(s292, sym);
        float soft[584];
        for (int i = 0; i < 584; i++) soft[i] = (sym[16 + i] ? -1.0f : 1.0f) * ((i % 97 == 5) ? -0.5f : 1.0f);
        irn_l5_decode(soft, back);
        IrnSub r;
        if (!irn_sub_parse(back, &r) || r.sfid != sub[t].sfid || r.towc != 14424) {
            snprintf(w, sizeof w, "test %d: the decoded subframe fails", t);
            *why = w;
            return false;
        }
        // the fields back to within half an LSB
        bool ok = true;
        if (t == 0) ok = r.eph.wn == 393 && std::fabs(r.eph.af0 - a.af0) <= 0x1p-32 && std::fabs(r.eph.dn - a.dn) <= 0x1p-42 &&
                         std::fabs(r.eph.crc - a.crc) <= 0x1p-5 && r.eph.urai == 2 && r.eph.toc == 172800;
        if (t == 1) ok = std::fabs(r.eph.sqrta - b.sqrta) <= 0x1p-20 && std::fabs(r.eph.e - b.e) <= 0x1p-34 && r.eph.toe == 172800 &&
                         std::fabs(r.eph.i0 - b.i0) <= 0x1p-32;
        if (t == 2) ok = r.msg.id == 26 && r.msg.utc.dtls == 18 && std::fabs(r.msg.utc.a0 - u.a0) <= 0x1p-36 && r.msg.prn == 10;
        if (t == 3) ok = r.msg.id == 11 && std::fabs(r.msg.eop.alpha[3] - al[3]) <= 0x1p-25 && r.msg.eop.beta[2] == be[2];
        if (!ok) {
            snprintf(w, sizeof w, "test %d: a field read back wrong", t);
            *why = w;
            return false;
        }
    }
    // idle patterns: SF1 / SF2 with Alert and a good CRC (recognised), SF3 with a bad one
    IrnSub idle;
    idle.towc = 2;
    idle.alert = 1;
    idle.idle = true;
    idle.sfid = 1;
    idle.eph.wn = 393;
    uint8_t s292[292];
    irn_sub_build(idle, s292);
    IrnSub r;
    if (!irn_sub_parse(s292, &r) || !r.idle || r.eph.wn != 393) {
        *why = "the SF1 idle pattern isn't recognised";
        return false;
    }
    idle.sfid = 3;
    irn_sub_build(idle, s292);
    if (irn_sub_parse(s292, &r)) {
        *why = "the SF3 idle pattern's CRC passes";
        return false;
    }
    // gamma: (2492.028 / 1176.45)^2 (6.2.1.5: 4.48703)
    if (std::fabs(IRN_GAMMA - 4.48703) > 1e-5) {
        *why = "gamma";
        return false;
    }
    *why = "SF1 / SF2 / MT26 / MT11 / MT0 = the reference encoder bit for bit, fields + FEC round trip, idle patterns";
    return true;
}
const SelftestReg st_nav_irn("nav_irn", selftest);

}  // namespace nav_irn_impl
}  // namespace

}  // namespace gnss
