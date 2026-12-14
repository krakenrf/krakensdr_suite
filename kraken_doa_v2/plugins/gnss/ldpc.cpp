// LDPC codes of the GNSS navigation messages + the CNAV-2 / NavIC L1 / B-CNAV1
// frames (ldpc.hpp). Decoders: layered normalised min-sum (binary), FFT-BP
// over GF(64) (Davey & MacKay 1998; Barnault & Declercq 2003 - the check node
// as Walsh-Hadamard products, the algorithm the B1C research measured).

#include "ldpc.hpp"

#include "ldpc_tables.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace gnss {

namespace {
namespace ldpc_impl {

// GF(2^6), p(x) = 1 + x + x^6 (B1C ICD Annex 1 (2): power -> vector 1 2 4 8 16 32 3 6 ...)
struct Gf64 {
    uint8_t exp[126];
    uint8_t log[64];
    uint8_t mul[64][64];
    uint8_t inv[64];
};
constexpr Gf64 make_gf64() {
    Gf64 f{};
    unsigned x = 1;
    for (int i = 0; i < 63; ++i) {
        f.exp[i] = static_cast<uint8_t>(x);
        f.log[x] = static_cast<uint8_t>(i);
        x <<= 1;
        if (x & 0x40u) x ^= 0x43u;
    }
    for (int i = 63; i < 126; ++i) f.exp[i] = f.exp[i - 63];
    for (int a = 1; a < 64; ++a) {
        for (int b = 1; b < 64; ++b) f.mul[a][b] = f.exp[f.log[a] + f.log[b]];
        f.inv[a] = f.exp[(63 - f.log[a]) % 63];
    }
    return f;
}
constexpr Gf64 GF = make_gf64();

// in-place Walsh-Hadamard transform of 64 values (its own inverse up to 1/64)
inline void wht64(double* v) {
    for (int h = 1; h < 64; h <<= 1)
        for (int i = 0; i < 64; i += 2 * h)
            for (int j = i; j < i + h; ++j) {
                const double a = v[j], b = v[j + h];
                v[j] = a + b;
                v[j + h] = a - b;
            }
}

// Probability floor RELATIVE to the message's largest entry. The inverse transform's
// rounding leaves an absolute error of ~eps x 64 (sometimes negative): a fixed floor
// (1e-30 before) turned that noise into probability ratios of 1e20+ and broke the
// decoder on LLRs over-scaled 2-4x (tests/fec exp_gf64num: SF2 at Es/N0 -1 dB, LLR x4:
// FER 1.0 float / absolute floor, 0.16 float / 1e-7 relative, 0 double / 1e-12). The
// check node therefore runs in double, every message keeps >= 1e-12 of its maximum
// (= at most ~28 nats per symbol, far above what decoding needs); ~25 % more time.
constexpr double PFLOOR = 1e-12;

// d -> v: v = d / sum(d) with entries below PFLOOR x max raised to it
inline void normalise64(const double* d, float* v) {
    double mx = 0;
    for (int a = 0; a < 64; ++a) mx = std::max(mx, d[a]);
    if (!(mx > 0)) {
        for (int a = 0; a < 64; ++a) v[a] = 1.0f / 64;
        return;
    }
    const double fl = mx * PFLOOR;
    double s = 0;
    for (int a = 0; a < 64; ++a) s += std::max(d[a], fl);
    const double r = 1.0 / s;
    for (int a = 0; a < 64; ++a) v[a] = static_cast<float>(std::max(d[a], fl) * r);
}

// SF2 (576 + 24) and SF3 (250 + 24) through a binary code pair -> the 1748 code symbols
void bin_frame_encode(const LdpcBin& c2, const LdpcBin& c3, const uint8_t* sf2_576, const uint8_t* sf3_250,
                      uint8_t* enc1748) {
    uint8_t s2[600], s3[274];
    std::memcpy(s2, sf2_576, 576);
    crc24q_put(s2, 576);
    std::memcpy(s3, sf3_250, 250);
    crc24q_put(s3, 250);
    c2.encode(s2, enc1748);
    c3.encode(s3, enc1748 + 1200);
}

// agreement of soft code symbols with a binary code word / sum |soft| (0 = no energy)
float agreement(const float* l, const uint8_t* cw, int n) {
    double a = 0, s = 0;
    for (int i = 0; i < n; ++i) {
        a += (cw[i] & 1) ? -l[i] : l[i];
        s += std::fabs(l[i]);
    }
    return s > 0 ? static_cast<float>(a / s) : 0.0f;
}

// a subframe is good: a code word, the CRC, energy, and not the all-zero message (an
// erased subframe decodes to it with a good CRC)
bool subframe_ok(int it, const uint8_t* msg, int nmsg, float corr) {
    return it >= 0 && corr > 0 && crc24q_ok(msg, nmsg) && bits_any(msg, nmsg);
}

void bin_frame_decode(const LdpcBin& c2, const LdpcBin& c3, const float* d1748, uint8_t* sf2_600,
                      uint8_t* sf3_274, int max_iter, FrameResult* r) {
    std::vector<uint8_t> cw(1200);
    r->it2 = c2.decode(d1748, cw.data(), max_iter);
    r->corr2 = agreement(d1748, cw.data(), 1200);
    std::memcpy(sf2_600, cw.data(), 600);
    r->ok2 = subframe_ok(r->it2, sf2_600, 576, r->corr2);
    r->it3 = c3.decode(d1748 + 1200, cw.data(), max_iter);
    r->corr3 = agreement(d1748 + 1200, cw.data(), 548);
    std::memcpy(sf3_274, cw.data(), 274);
    r->ok3 = subframe_ok(r->it3, sf3_274, 250, r->corr3);
}

// the soft symbols after subframe 1 as LLRs: scale > 0 = soft x scale, 0 = estimated
// (bpsk_llr: per window, in transmission order)
void frame_llr(const float* soft, int n, float scale, float* llr) {
    if (scale > 0)
        for (int i = 0; i < n; ++i) llr[i] = soft[i] * scale;
    else
        bpsk_llr(soft, n, llr);
}

// 6 bits MSB first <-> GF(64) symbols
void to_syms(const uint8_t* bits, int nsym, uint8_t* sym) {
    for (int i = 0; i < nsym; ++i) sym[i] = static_cast<uint8_t>(bits_u(bits, 6 * i, 6));
}
void to_bits(const uint8_t* sym, int nsym, uint8_t* bits) {
    for (int i = 0; i < nsym; ++i) bits_put(bits, 6 * i, 6, sym[i]);
}

}  // namespace ldpc_impl
}  // namespace

// ---------------------------------------------------------------- binary LDPC

LdpcBin::LdpcBin(int n, int m, int g, const uint16_t* row, const uint16_t* col, float alpha)
    : n_(n), m_(m), g_(g), alpha_(alpha) {
    row_.assign(row, row + m + 1);
    col_.assign(col, col + row[m]);
    const int k = n - m, mg = m - g;
    enc_ok_ = g >= 1 && g <= 64 && mg > 0 && k > 0;
    // T = rows 0..mg-1, columns k+g..n-1: lower triangular, unit diagonal
    for (int r = 0; r < mg && enc_ok_; ++r) {
        bool diag = false;
        for (int e = row_[r]; e < row_[r + 1]; ++e) {
            const int tc = col_[e] - (k + g);
            if (tc > r) enc_ok_ = false;
            if (tc == r) diag = true;
        }
        enc_ok_ = enc_ok_ && diag;
    }
    if (!enc_ok_) return;
    auto tsolve = [&](std::vector<uint8_t>& x) {   // x = T^-1 x (forward substitution)
        for (int r = 0; r < mg; ++r) {
            uint8_t v = x[r];
            for (int e = row_[r]; e < row_[r + 1]; ++e) {
                const int tc = col_[e] - (k + g);
                if (tc >= 0 && tc < r) v ^= x[tc];
            }
            x[r] = v;
        }
    };
    // phi = E T^-1 B + D (g x g, bit j of row i = phi[i][j])
    std::vector<std::vector<uint8_t>> tb(g, std::vector<uint8_t>(mg, 0));
    for (int r = 0; r < mg; ++r)
        for (int e = row_[r]; e < row_[r + 1]; ++e)
            if (col_[e] >= k && col_[e] < k + g) tb[col_[e] - k][r] = 1;
    for (auto& v : tb) tsolve(v);
    std::vector<uint64_t> phi(g, 0), inv(g, 0);
    for (int i = 0; i < g; ++i) {
        for (int e = row_[mg + i]; e < row_[mg + i + 1]; ++e) {
            const int c = col_[e];
            if (c >= k && c < k + g) phi[i] ^= 1ull << (c - k);
            if (c >= k + g)
                for (int j = 0; j < g; ++j)
                    if (tb[j][c - k - g]) phi[i] ^= 1ull << j;
        }
        inv[i] = 1ull << i;
    }
    for (int c = 0; c < g; ++c) {   // Gauss-Jordan over ldpc_impl::GF(2)
        int p = c;
        while (p < g && !((phi[p] >> c) & 1u)) ++p;
        if (p == g) {
            enc_ok_ = false;
            return;
        }
        std::swap(phi[p], phi[c]);
        std::swap(inv[p], inv[c]);
        for (int r = 0; r < g; ++r)
            if (r != c && ((phi[r] >> c) & 1u)) {
                phi[r] ^= phi[c];
                inv[r] ^= inv[c];
            }
    }
    phi_inv_ = inv;
}

bool LdpcBin::encode(const uint8_t* s, uint8_t* cw) const {
    if (!enc_ok_) return false;
    const int k = n_ - m_, g = g_, mg = m_ - g_;
    std::vector<uint8_t> a(static_cast<size_t>(mg), 0), y;
    uint64_t z = 0;
    for (int r = 0; r < m_; ++r) {
        uint8_t v = 0;
        for (int e = row_[r]; e < row_[r + 1]; ++e)
            if (col_[e] < k) v ^= s[col_[e]] & 1u;
        if (r < mg)
            a[r] = v;
        else
            z ^= static_cast<uint64_t>(v) << (r - mg);   // C s
    }
    auto tsolve = [&](std::vector<uint8_t>& x) {
        for (int r = 0; r < mg; ++r) {
            uint8_t v = x[r];
            for (int e = row_[r]; e < row_[r + 1]; ++e) {
                const int tc = col_[e] - (k + g);
                if (tc >= 0 && tc < r) v ^= x[tc];
            }
            x[r] = v;
        }
    };
    y = a;
    tsolve(y);   // T^-1 A s
    for (int i = 0; i < g; ++i)
        for (int e = row_[mg + i]; e < row_[mg + i + 1]; ++e)
            if (col_[e] >= k + g && y[col_[e] - k - g]) z ^= 1ull << i;
    uint8_t p1[64];
    for (int i = 0; i < g; ++i) p1[i] = static_cast<uint8_t>(std::popcount(phi_inv_[i] & z) & 1);
    for (int r = 0; r < mg; ++r)
        for (int e = row_[r]; e < row_[r + 1]; ++e)
            if (col_[e] >= k && col_[e] < k + g) a[r] ^= p1[col_[e] - k];
    tsolve(a);   // p2 = T^-1 (A s + B p1)
    std::memcpy(cw, s, static_cast<size_t>(k));
    std::memcpy(cw + k, p1, static_cast<size_t>(g));
    std::memcpy(cw + k + g, a.data(), static_cast<size_t>(mg));
    return true;
}

bool LdpcBin::check(const uint8_t* cw) const {
    for (int r = 0; r < m_; ++r) {
        uint8_t v = 0;
        for (int e = row_[r]; e < row_[r + 1]; ++e) v ^= cw[col_[e]];
        if (v & 1u) return false;
    }
    return true;
}

int LdpcBin::decode(const float* llr, uint8_t* cw, int max_iter, float alpha) const {
    if (!(alpha > 0)) alpha = alpha_;
    std::vector<float> L(llr, llr + n_), R(col_.size(), 0.0f);
    int wmax = 0;
    for (int r = 0; r < m_; ++r) wmax = std::max(wmax, row_[r + 1] - row_[r]);
    std::vector<float> q(static_cast<size_t>(wmax));
    for (int i = 0; i < n_; ++i) cw[i] = L[i] < 0 ? 1 : 0;
    if (check(cw)) return 0;
    for (int it = 1; it <= max_iter; ++it) {
        for (int r = 0; r < m_; ++r) {
            const int e0 = row_[r], e1 = row_[r + 1];
            float min1 = 1e30f, min2 = 1e30f;
            int imin = -1;
            bool neg = false;
            for (int e = e0; e < e1; ++e) {
                const float v = L[col_[e]] - R[e];
                q[e - e0] = v;
                const float a = std::fabs(v);
                if (v < 0) neg = !neg;
                if (a < min1) {
                    min2 = min1;
                    min1 = a;
                    imin = e;
                } else if (a < min2) {
                    min2 = a;
                }
            }
            for (int e = e0; e < e1; ++e) {
                const float v = q[e - e0];
                const bool sn = neg != (v < 0);   // sign of the product of the OTHER edges
                const float mag = alpha * (e == imin ? min2 : min1);
                const float nr = sn ? -mag : mag;
                R[e] = nr;
                L[col_[e]] = v + nr;
            }
        }
        for (int i = 0; i < n_; ++i) cw[i] = L[i] < 0 ? 1 : 0;
        if (check(cw)) return it;
    }
    return -1;
}

const LdpcBin& ldpc_l1c(int sf) {
    using namespace ldpc_tab;
    static const LdpcBin c2(L1C_SF2_N, L1C_SF2_M, L1C_SF2_G, L1C_SF2_ROW, L1C_SF2_COL);
    static const LdpcBin c3(L1C_SF3_N, L1C_SF3_M, L1C_SF3_G, L1C_SF3_ROW, L1C_SF3_COL);
    return sf == 3 ? c3 : c2;
}

const LdpcBin& ldpc_irn_l1(int sf) {
    using namespace ldpc_tab;
    static const LdpcBin c2(IRN_L1_SF2_N, IRN_L1_SF2_M, IRN_L1_SF2_G, IRN_L1_SF2_ROW, IRN_L1_SF2_COL, 0.8f);
    static const LdpcBin c3(IRN_L1_SF3_N, IRN_L1_SF3_M, IRN_L1_SF3_G, IRN_L1_SF3_ROW, IRN_L1_SF3_COL, 0.9f);
    return sf == 3 ? c3 : c2;
}

// ---------------------------------------------------------------- ldpc_impl::GF(64) LDPC

uint8_t gf64_mul(uint8_t a, uint8_t b) { return ldpc_impl::GF.mul[a & 63][b & 63]; }
uint8_t gf64_inv(uint8_t a) { return ldpc_impl::GF.inv[a & 63]; }

LdpcGf64::LdpcGf64(int n, int m, const uint16_t* row, const uint8_t* col, const uint8_t* ele) : n_(n), m_(m) {
    row_.assign(row, row + m + 1);
    col_.assign(col, col + row[m]);
    ele_.assign(ele, ele + row[m]);
    col_edges_.assign(static_cast<size_t>(n), {});
    for (int e = 0; e < row[m]; ++e) col_edges_[col_[e]].push_back(e);
    // P = H2^-1 H1 by Gauss-Jordan on [H2 | H1] (H2 = the parity columns, invertible
    // for both B-CNAV1 codes)
    const int k = n - m;
    std::vector<uint8_t> a(static_cast<size_t>(m) * n, 0);   // row r: [H2 (m) | H1 (k)]
    for (int r = 0; r < m; ++r)
        for (int e = row_[r]; e < row_[r + 1]; ++e) {
            const int c = col_[e];
            a[static_cast<size_t>(r) * n + (c >= k ? c - k : m + c)] = ele_[e];
        }
    auto at = [&](int r, int c) -> uint8_t& { return a[static_cast<size_t>(r) * n + c]; };
    for (int c = 0; c < m; ++c) {
        int p = c;
        while (p < m && !at(p, c)) ++p;
        if (p == m) return;   // singular: encode() unavailable (par_ empty)
        if (p != c)
            for (int j = 0; j < n; ++j) std::swap(at(p, j), at(c, j));
        const uint8_t iv = ldpc_impl::GF.inv[at(c, c)];
        for (int j = 0; j < n; ++j) at(c, j) = ldpc_impl::GF.mul[iv][at(c, j)];
        for (int r = 0; r < m; ++r) {
            const uint8_t f = at(r, c);
            if (r == c || !f) continue;
            for (int j = 0; j < n; ++j) at(r, j) ^= ldpc_impl::GF.mul[f][at(c, j)];
        }
    }
    par_.resize(static_cast<size_t>(m) * k);
    for (int r = 0; r < m; ++r)
        for (int j = 0; j < k; ++j) par_[static_cast<size_t>(r) * k + j] = at(r, m + j);
}

bool LdpcGf64::encode(const uint8_t* info, uint8_t* cw) const {
    if (!can_encode()) return false;
    const int k = n_ - m_;
    std::memcpy(cw, info, static_cast<size_t>(k));
    for (int r = 0; r < m_; ++r) {
        uint8_t acc = 0;
        const uint8_t* p = &par_[static_cast<size_t>(r) * k];
        for (int j = 0; j < k; ++j) acc ^= ldpc_impl::GF.mul[p[j]][info[j] & 63];
        cw[k + r] = acc;
    }
    return true;
}

bool LdpcGf64::check(const uint8_t* cw) const {
    for (int r = 0; r < m_; ++r) {
        uint8_t acc = 0;
        for (int e = row_[r]; e < row_[r + 1]; ++e) acc ^= ldpc_impl::GF.mul[ele_[e]][cw[col_[e]] & 63];
        if (acc) return false;
    }
    return true;
}

int LdpcGf64::decode(const float* llr, uint8_t* cw, int max_iter) const {
    const size_t E = col_.size();
    // messages: probability vectors in float (>= PFLOOR x their max); the arithmetic
    // on them in double (no rounding noise in the transforms, no float underflow in the
    // variable nodes' products)
    std::vector<float> prior(static_cast<size_t>(n_) * 64), v2c(E * 64), c2v(E * 64);
    double tmp[64];
    const double lfloor = std::log(ldpc_impl::PFLOOR);
    for (int c = 0; c < n_; ++c) {   // log P(a) = -sum of the LLRs of a's one bits
        const float* l = llr + 6 * c;
        double mx = -1e300;
        for (int a = 0; a < 64; ++a) {
            double lp = 0;
            for (int b = 0; b < 6; ++b)
                if ((a >> (5 - b)) & 1) lp -= l[b];
            tmp[a] = lp;
            mx = std::max(mx, lp);
        }
        int best = 0;
        for (int a = 0; a < 64; ++a) {
            tmp[a] = std::exp(std::max(tmp[a] - mx, lfloor));
            if (tmp[a] > tmp[best]) best = a;
        }
        ldpc_impl::normalise64(tmp, &prior[static_cast<size_t>(c) * 64]);
        cw[c] = static_cast<uint8_t>(best);
    }
    if (check(cw)) return 0;
    for (size_t e = 0; e < E; ++e)
        std::memcpy(&v2c[e * 64], &prior[static_cast<size_t>(col_[e]) * 64], 64 * sizeof(float));
    int wmax = 0;
    for (int r = 0; r < m_; ++r) wmax = std::max(wmax, row_[r + 1] - row_[r]);
    std::vector<double> F(static_cast<size_t>(wmax) * 64), pre(static_cast<size_t>(wmax + 1) * 64),
        suf(static_cast<size_t>(wmax + 1) * 64);
    double o[64];
    for (int it = 1; it <= max_iter; ++it) {
        // check nodes: y = h x per edge, the others' xor-convolution in the WHT domain
        for (int r = 0; r < m_; ++r) {
            const int e0 = row_[r], dc = row_[r + 1] - e0;
            for (int i = 0; i < dc; ++i) {
                const int e = e0 + i;
                const uint8_t* mh = ldpc_impl::GF.mul[ele_[e]];
                double* f = &F[static_cast<size_t>(i) * 64];
                const float* v = &v2c[static_cast<size_t>(e) * 64];
                for (int a = 0; a < 64; ++a) f[mh[a]] = v[a];
                ldpc_impl::wht64(f);
            }
            for (int a = 0; a < 64; ++a) {
                pre[a] = 1.0;
                suf[static_cast<size_t>(dc) * 64 + a] = 1.0;
            }
            for (int i = 0; i < dc; ++i)
                for (int a = 0; a < 64; ++a)
                    pre[static_cast<size_t>(i + 1) * 64 + a] = pre[static_cast<size_t>(i) * 64 + a] * F[static_cast<size_t>(i) * 64 + a];
            for (int i = dc - 1; i >= 0; --i)
                for (int a = 0; a < 64; ++a)
                    suf[static_cast<size_t>(i) * 64 + a] = suf[static_cast<size_t>(i + 1) * 64 + a] * F[static_cast<size_t>(i) * 64 + a];
            for (int i = 0; i < dc; ++i) {
                const int e = e0 + i;
                for (int a = 0; a < 64; ++a)
                    tmp[a] = pre[static_cast<size_t>(i) * 64 + a] * suf[static_cast<size_t>(i + 1) * 64 + a];
                ldpc_impl::wht64(tmp);
                const uint8_t* mh = ldpc_impl::GF.mul[ele_[e]];
                for (int a = 0; a < 64; ++a) o[a] = tmp[mh[a]];
                ldpc_impl::normalise64(o, &c2v[static_cast<size_t>(e) * 64]);
            }
        }
        // variable nodes + decisions
        for (int c = 0; c < n_; ++c) {
            const std::vector<int>& es = col_edges_[c];
            const float* p = &prior[static_cast<size_t>(c) * 64];
            for (int a = 0; a < 64; ++a) tmp[a] = p[a];
            for (int e : es)
                for (int a = 0; a < 64; ++a) tmp[a] *= c2v[static_cast<size_t>(e) * 64 + a];
            cw[c] = static_cast<uint8_t>(std::max_element(tmp, tmp + 64) - tmp);
            for (int e : es) {
                for (int a = 0; a < 64; ++a) o[a] = p[a];
                for (int e2 : es)
                    if (e2 != e)
                        for (int a = 0; a < 64; ++a) o[a] *= c2v[static_cast<size_t>(e2) * 64 + a];
                ldpc_impl::normalise64(o, &v2c[static_cast<size_t>(e) * 64]);
            }
        }
        if (check(cw)) return it;
    }
    return -1;
}

const LdpcGf64& ldpc_bcnav1(int sf) {
    using namespace ldpc_tab;
    static const LdpcGf64 c2(BDS_SF2_N, BDS_SF2_M, BDS_SF2_ROW, BDS_SF2_COL, BDS_SF2_ELE);
    static const LdpcGf64 c3(BDS_SF3_N, BDS_SF3_M, BDS_SF3_ROW, BDS_SF3_COL, BDS_SF3_ELE);
    return sf == 3 ? c3 : c2;
}

// ---------------------------------------------------------------- frames

void cnav2_encode(int toi, const uint8_t* sf2_576, const uint8_t* sf3_250, uint8_t* sym1800) {
    uint8_t enc[1748];
    ldpc_impl::bin_frame_encode(ldpc_l1c(2), ldpc_l1c(3), sf2_576, sf3_250, enc);
    l1c_toi_encode(toi, sym1800);
    interleave(enc, sym1800 + 52, ILV_L1C);
}

FrameResult cnav2_decode(const float* soft1800, uint8_t* sf2_600, uint8_t* sf3_274, float llr_scale, int max_iter) {
    FrameResult r;
    const MlResult t = l1c_toi_decode(soft1800);
    r.sf1 = t.value;
    r.sf1_corr = t.corr;
    r.sf1_margin = t.margin;
    std::vector<float> l(1748), d(1748);
    ldpc_impl::frame_llr(soft1800 + 52, 1748, llr_scale, l.data());
    deinterleave(l.data(), d.data(), ILV_L1C);
    ldpc_impl::bin_frame_decode(ldpc_l1c(2), ldpc_l1c(3), d.data(), sf2_600, sf3_274, max_iter, &r);
    return r;
}

void irn_l1_encode(int toi, const uint8_t* sf2_576, const uint8_t* sf3_250, uint8_t* sym1800, Ilv ilv) {
    uint8_t enc[1748];
    ldpc_impl::bin_frame_encode(ldpc_irn_l1(2), ldpc_irn_l1(3), sf2_576, sf3_250, enc);
    short_encode(IRN_L1_TOI, static_cast<uint32_t>(toi), sym1800);
    interleave(enc, sym1800 + 52, ilv);
}

FrameResult irn_l1_decode(const float* soft1800, uint8_t* sf2_600, uint8_t* sf3_274, Ilv ilv, float llr_scale,
                          int max_iter) {
    FrameResult r;
    const MlResult t = short_decode(IRN_L1_TOI, soft1800);
    r.sf1 = t.value;
    r.sf1_corr = t.corr;
    r.sf1_margin = t.margin;
    std::vector<float> l(1748), d(1748);
    ldpc_impl::frame_llr(soft1800 + 52, 1748, llr_scale, l.data());
    deinterleave(l.data(), d.data(), ilv);
    ldpc_impl::bin_frame_decode(ldpc_irn_l1(2), ldpc_irn_l1(3), d.data(), sf2_600, sf3_274, max_iter, &r);
    return r;
}

void bcnav1_encode(int prn, int soh, const uint8_t* sf2_576, const uint8_t* sf3_240, uint8_t* sym1800) {
    short_encode(BDS_SF1_PRN, static_cast<uint32_t>(prn), sym1800);
    short_encode(BDS_SF1_SOH, static_cast<uint32_t>(soh), sym1800 + 21);
    uint8_t s2[600], s3[264], m2[100], m3[44], c2[200], c3[88], b2[1200], b3[528];
    std::memcpy(s2, sf2_576, 576);
    crc24q_put(s2, 576);
    std::memcpy(s3, sf3_240, 240);
    crc24q_put(s3, 240);
    ldpc_impl::to_syms(s2, 100, m2);
    ldpc_impl::to_syms(s3, 44, m3);
    ldpc_bcnav1(2).encode(m2, c2);
    ldpc_bcnav1(3).encode(m3, c3);
    ldpc_impl::to_bits(c2, 200, b2);
    ldpc_impl::to_bits(c3, 88, b3);
    bcnav1_interleave(b2, b3, sym1800 + 72);
}

FrameResult bcnav1_decode(const float* soft1800, uint8_t* sf2_600, uint8_t* sf3_264, int prn, float llr_scale,
                          int max_iter) {
    FrameResult r;
    if (prn > 0) {
        r.prn = prn;
    } else {
        r.prn = short_decode(BDS_SF1_PRN, soft1800, 1, 63).value;
    }
    const MlResult soh = short_decode(BDS_SF1_SOH, soft1800 + 21, 0, 200);   // SOH 0..199 (Table 7-2)
    r.sf1 = soh.value;
    r.sf1_corr = soh.corr;
    r.sf1_margin = soh.margin;
    std::vector<float> l(1728), d2(1200), d3(528);
    ldpc_impl::frame_llr(soft1800 + 72, 1728, llr_scale, l.data());
    bcnav1_deinterleave(l.data(), d2.data(), d3.data());
    uint8_t c2[200], c3[88], b2[1200], b3[528];
    r.it2 = ldpc_bcnav1(2).decode(d2.data(), c2, max_iter);
    ldpc_impl::to_bits(c2, 200, b2);
    r.corr2 = ldpc_impl::agreement(d2.data(), b2, 1200);
    std::memcpy(sf2_600, b2, 600);
    r.ok2 = ldpc_impl::subframe_ok(r.it2, sf2_600, 576, r.corr2);
    r.it3 = ldpc_bcnav1(3).decode(d3.data(), c3, max_iter);
    ldpc_impl::to_bits(c3, 88, b3);
    r.corr3 = ldpc_impl::agreement(d3.data(), b3, 528);
    std::memcpy(sf3_264, b3, 264);
    r.ok3 = ldpc_impl::subframe_ok(r.it3, sf3_264, 240, r.corr3);
    return r;
}

}  // namespace gnss
