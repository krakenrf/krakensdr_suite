#pragma once

// LDPC codes of the GNSS navigation messages and the frames built on them:
//  - binary LDPC, Richardson-Urbanke form: GPS / QZSS L1C CNAV-2 subframes 2 / 3
//    (IS-GPS-800J 3.2.3.4) and NavIC L1 SPS subframes 2 / 3 (L1 ICD 5.3, App. J)
//  - 64-ary LDPC over GF(2^6): BeiDou B1C B-CNAV1 subframes 2 / 3 (B1C ICD 6.2.2)
//  - the 1800-symbol frames: CNAV-2, NavIC L1, B-CNAV1 (subframe 1 + interleaver +
//    LDPC + CRC-24Q), encode and decode
// Conventions as fec.hpp (bits 0 / 1 per uint8_t, soft > 0 = logic 0). Standard
// library + fec.hpp only, no I/O. The matrices: ldpc_tables.hpp.

#include "fec.hpp"

#include <cstdint>
#include <vector>

namespace gnss {

// ---------------------------------------------------------------- binary LDPC

// H = [[A B T], [C D E]] with gap g (T lower triangular with a unit diagonal); code
// word = (s, p1, p2): p1 = phi^-1 (E T^-1 A + C) s, p2 = T^-1 (A s + B p1),
// phi = E T^-1 B + D.
class LdpcBin {
public:
    // compressed rows: row[r] .. row[r+1]-1 index col (column numbers of the ones);
    // alpha = the code's min-sum normalisation (decode()'s default)
    LdpcBin(int n, int m, int g, const uint16_t* row, const uint16_t* col, float alpha = 0.8f);
    int n() const { return n_; }
    int m() const { return m_; }
    int k() const { return n_ - m_; }
    int edges() const { return static_cast<int>(col_.size()); }
    bool can_encode() const { return enc_ok_; }   // RU form found and phi invertible
    bool encode(const uint8_t* s, uint8_t* cw) const;   // k bits -> n; false (cw untouched) without an encoder
    bool check(const uint8_t* cw) const;                // H cw = 0
    // Layered normalised min-sum (scale-free: soft values in any unit, 0 = erased). cw =
    // the n hard decisions; returns the iterations used (0 = the input was a code word
    // already - an all-zero input is: the all-zero word), -1 = no code word within
    // max_iter (cw = the last decisions). alpha <= 0: the code's own (measured best,
    // tests/fec exp_ldpc: L1C 0.8, NavIC SF2 0.8, SF3 0.9 - 0.75 left NavIC SF3 an error
    // floor of ~0.5 % at Eb/N0 3 dB). A converged word is not proof: NavIC SF3 has code
    // words of weight 9-19, ~1 frame in 1500 between Eb/N0 1.5 and 2.5 dB converged to a
    // wrong one (tests/verify_fec) - the CRC decides.
    int decode(const float* llr, uint8_t* cw, int max_iter = 50, float alpha = 0) const;

private:
    int n_, m_, g_;
    float alpha_;
    std::vector<int> row_;
    std::vector<uint16_t> col_;
    bool enc_ok_ = false;
    std::vector<uint64_t> phi_inv_;   // g rows of g bits (g <= 64)
};
const LdpcBin& ldpc_l1c(int sf);      // GPS / QZSS L1C CNAV-2 subframe 2 (1200,600) / 3 (548,274), gap 1
const LdpcBin& ldpc_irn_l1(int sf);   // NavIC L1 SPS subframe 2 (1200,600, gap 50) / 3 (548,274, gap 23)

// ---------------------------------------------------------------- GF(64) LDPC

// GF(2^6) with p(x) = 1 + x + x^6, alpha = 2; an element is its vector
// representation b5..b0 (b5 = the coefficient of x^5 = its first bit in the stream)
uint8_t gf64_mul(uint8_t a, uint8_t b);
uint8_t gf64_inv(uint8_t a);

class LdpcGf64 {
public:
    LdpcGf64(int n, int m, const uint16_t* row, const uint8_t* col, const uint8_t* ele);
    int n() const { return n_; }
    int m() const { return m_; }
    int k() const { return n_ - m_; }
    // systematic [info, parity], p^T = H2^-1 H1 info^T (ICD Annex 1); symbols 0..63;
    // false (cw untouched) when H2 is singular (not for the B-CNAV1 codes)
    bool can_encode() const { return !par_.empty(); }
    bool encode(const uint8_t* info, uint8_t* cw) const;
    bool check(const uint8_t* cw) const;
    // FFT-BP (probability domain; check node by Walsh-Hadamard transforms, in double),
    // from bit LLRs: 6 per symbol MSB first, LLR = log P(0) / P(1) - e.g. bpsk_llr(y).
    // It needs about the true scale: within x0.5 .. x4 of it nearly as good (Es/N0 -1 dB:
    // SF2 0 %, SF3 <= 3.5 % frame errors, vs 0 / 0.25 % at x1 - tests/fec t_awgn,
    // exp_gf64num); x8 loses 25-40 %, x0.25 fails. Every message keeps >= 1e-12 of its
    // largest entry. Returns the iterations used (0 = the hard decisions were a code word -
    // an all-zero input is), -1 = not converged.
    int decode(const float* llr_bits, uint8_t* cw, int max_iter = 50) const;
    // the same decode in slices (the decoder thread's budget: a call on the sample path may
    // run only so many iterations): begin() sets the priors, each resume() runs at most
    // `iters` more iterations; Run::result -2 = not decided yet, else decode()'s value
    struct Run {
        std::vector<float> prior, v2c, c2v;
        std::vector<uint8_t> cw;
        int it = 0, result = -2;
    };
    void begin(Run& r, const float* llr_bits) const;
    int resume(Run& r, int iters, int max_iter = 50) const;

private:
    int n_, m_;
    std::vector<int> row_;
    std::vector<uint8_t> col_, ele_;
    std::vector<std::vector<int>> col_edges_;
    std::vector<uint8_t> par_;   // m x k: H2^-1 H1
};
const LdpcGf64& ldpc_bcnav1(int sf);   // B-CNAV1 subframe 2 (200,100) / 3 (88,44)

// ---------------------------------------------------------------- frames

// Frame decoders' common rules:
//  - soft1800: the frame's 1800 soft symbols in transmission order, polarity resolved
//    (from the pilot + its overlay code), 0 = erased
//  - llr_scale > 0: soft x llr_scale are the LLRs (pass LLRs and 1 when the tracking
//    knows each symbol's noise - the best input under a changing noise level); 0 = the
//    LLRs are estimated from the frame's own symbols after subframe 1 (fec.hpp bpsk_llr:
//    per ~64-symbol window, so a jammer burst or a fade within the frame weighs less;
//    under steady noise the same as one scale). Do NOT leave it 0 for input that is
//    already weighted: the estimate assumes raw soft symbols. The binary min-sum decoders
//    use only the relative weights, B-CNAV1's probability-domain decoder the scale too.
//  - the subframe outputs get the decoded subframe incl. its CRC, also when the checks
//    fail; okN = the LDPC converged AND the CRC is good AND the message is not all zero
//    (an erased subframe decodes to it with a good CRC) AND corrN > 0.
struct FrameResult {
    int sf1 = -1;         // TOI (CNAV-2, NavIC L1) / SOH field (B-CNAV1), -1 = none (erased)
    float sf1_corr = 0;   // its normalised correlation (fec.hpp MlResult)
    float sf1_margin = 0;
    int prn = -1;         // B-CNAV1: the PRN of subframe 1 (decoded or given; -1 = erased)
    bool ok2 = false, ok3 = false;   // subframe 2 / 3 good (above)
    int it2 = -1, it3 = -1;          // LDPC iterations (-1 = not converged)
    // agreement of the subframe's LLRs with the decoded code word / sum |LLR|: 1 =
    // clean, 0 = erased; CNAV-2 SF2 0.92 at its threshold (Eb/N0 1.5 - 2 dB), 0.95 at 3 dB
    float corr2 = 0, corr3 = 0;
};

// GPS / QZSS L1C CNAV-2 (IS-GPS-800J 3.2.3): TOI 52 | interleave_38x46(LDPC(SF2 576 + CRC),
// LDPC(SF3 250 + CRC)) = 1800 symbols, 100 sps, starting at week + k * 18 s
void cnav2_encode(int toi, const uint8_t* sf2_576, const uint8_t* sf3_250, uint8_t* sym1800);
// TOI decoded over 0..511 (sf1); sf2_600 / sf3_274: the subframes incl. CRC
FrameResult cnav2_decode(const float* soft1800, uint8_t* sf2_600, uint8_t* sf3_274, float llr_scale = 0,
                         int max_iter = 50);

// NavIC L1 SPS (L1 ICD 5): TOI BCH(52,9) | interleave(LDPC(SF2 576 + CRC), LDPC(SF3
// 250 + CRC)), TOI decoded over 0..511. The interleaver orientation is not settled
// (fec.hpp ILV_IRN_L1_*): decode with both, keep the one that passes (the wrong one
// never passed in tests).
void irn_l1_encode(int toi, const uint8_t* sf2_576, const uint8_t* sf3_250, uint8_t* sym1800,
                   Ilv ilv = ILV_IRN_L1_ICD);
FrameResult irn_l1_decode(const float* soft1800, uint8_t* sf2_600, uint8_t* sf3_274, Ilv ilv,
                          float llr_scale = 0, int max_iter = 50);

// BeiDou B-CNAV1 (B1C ICD 6.2): SF1 = PRN BCH(21,6) + SOH BCH(51,8) (72) | the 36 x 48
// interleaver of LDPC64(SF2: 576 + CRC = 600 bits) and LDPC64(SF3: 240 + CRC = 264)
void bcnav1_encode(int prn, int soh, const uint8_t* sf2_576, const uint8_t* sf3_240, uint8_t* sym1800);
// prn > 0: known (the tracked code's), else decoded from SF1 over 1..63 (BCH(21,6) alone:
// ~1 % word errors at Es/N0 -1 dB - prefer the known PRN); SOH decoded over 0..199
FrameResult bcnav1_decode(const float* soft1800, uint8_t* sf2_600, uint8_t* sf3_264, int prn = 0,
                          float llr_scale = 0, int max_iter = 50);
// ... in slices of LDPC iterations (subframe 2, then 3): bcnav1_begin, then bcnav1_resume
// until it returns true - the same result as bcnav1_decode, `iters` iterations a call at most
struct Bcnav1Run {
    FrameResult r;
    std::vector<float> d2, d3;
    LdpcGf64::Run s2, s3;
    int phase = 0;   // 0 subframe 2, 1 subframe 3, 2 done
    uint8_t sf2[600] = {}, sf3[264] = {};
};
void bcnav1_begin(Bcnav1Run& b, const float* soft1800, int prn = 0, float llr_scale = 0);
bool bcnav1_resume(Bcnav1Run& b, int iters, int max_iter = 50);

}  // namespace gnss
