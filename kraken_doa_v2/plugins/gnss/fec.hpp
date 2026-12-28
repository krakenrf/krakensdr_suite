#pragma once

// Forward error correction and framing of the GNSS navigation messages: the
// encoders (tools/gnss_gen.cpp) and the decoders (the nav_<msg>.cpp NavDecs)
// share these, so the two can't drift apart. LDPC codes and the frames built on
// them: ldpc.hpp. Standard library only (no plugin headers), no I/O.
//
// Conventions everywhere:
//  - bits: one bit (0 / 1) per uint8_t, element 0 = the first transmitted (MSB
//    first, as every ICD numbers them)
//  - soft symbols: float (or int16), > 0 = logic 0 = signal level +1 (the mapping
//    of every ICD), any scale unless a function says otherwise
//  - code / channel symbols: 0 / 1 per uint8_t, in transmission order
//  - ERASURES: a soft value of exactly 0 = no information (an epoch the tracking
//    didn't correlate: calibration burst, input gap). Every code here is linear and
//    CRC-24Q's register starts at 0, so an all-zero (erased) block decodes to the
//    all-zero message with a GOOD CRC. The message-level checks below therefore
//    refuse an all-zero message (no ICD message is all zero: SBAS preamble, I/NAV
//    even/odd flag, NavIC TOWC >= 1, a GLONASS string number >= 1 ...) and report
//    the soft symbols' agreement (corr = 0 for an erased block). The plain CRC
//    primitives (crc24q_ok) and the hard-decision B1I functions do NOT: check the
//    preamble there.
//  - NOISE THAT CHANGES WITHIN A BLOCK (a jammer burst, a fade): every soft input is
//    best given as an LLR, y * 2A / sigma^2(t) with the tracking's own noise
//    estimate of that symbol; the scale-free decoders (Viterbi, min-sum, correlation)
//    need only the relative weight 1 / sigma^2(t). Equal weights over a frame whose
//    noise rose 6 dB for 30 % of it cost 1-2 dB (tests/verify_fec v_cnav2_burst:
//    CNAV-2 at Eb/N0 3 dB 3 / 300 frames unweighted, 235 / 300 weighted).
//    bpsk_llr() estimates such weights from the symbols themselves (the frame
//    decoders of ldpc.hpp use it by default).

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gnss {

// ---------------------------------------------------------------- bit fields

uint64_t bits_u(const uint8_t* b, int pos, int n);          // n <= 64 bits from b[pos], MSB first
int64_t bits_s(const uint8_t* b, int pos, int n);           // the same, two's complement
void bits_put(uint8_t* b, int pos, int n, uint64_t v);      // the n LSBs of v into b[pos..]
void bits_pack(const uint8_t* b, int n, uint8_t* bytes);    // MSB first; the last byte zero-filled
void bits_unpack(const uint8_t* bytes, int n, uint8_t* b);

// ---------------------------------------------------------------- CRCs

// CRC-24Q, g(X) = (1 + X) P(X) = 0x1864CFB, register 0, no reflection / final
// XOR (= CRC-24/LTE-A, check("123456789") = 0xCDE703): GPS CNAV / CNAV-2
// (IS-GPS-800J 3.2.3.3), Galileo I/NAV (OS SIS ICD 5.1.9.4), SBAS, BeiDou
// B-CNAV1 (B1C ICD 6.1.2), NavIC L5 / L1. Bit 23 of the result = p1 (sent first).
uint32_t crc24q(const uint8_t* bits, int n);
uint32_t crc24q_packed(const uint8_t* bytes, int64_t start_bit, int64_t nbits);   // MSB-first bytes
// bits[n .. n+23] hold the CRC of bits[0 .. n-1]. The plain CRC: an all-zero block passes
bool crc24q_ok(const uint8_t* bits, int n);
void crc24q_put(uint8_t* bits, int n);         // writes it there
bool bits_any(const uint8_t* bits, int n);     // any bit 1 (false = an all-zero, e.g. erased, message)
// Galileo ISM CRC-32 (OS SIS ICD 5.2.2, Annex G): 0x1814141AB, register 0
uint32_t crc32_ism(const uint8_t* bits, int n);

// ---------------------------------------------------------------- convolutional code

// Rate 1/2, K = 7, G1 = 171, G2 = 133 (octal) - the code of SBAS / QZSS L1S, Galileo
// I/NAV + F/NAV and NavIC L5. The NEWEST bit sits on the polynomials' MSB tap
// (reg7 = bit << 6 | six previous bits, newest at bit 5): G1 = in + D1 + D2 + D3 + D6.
// That reproduces Galileo Annex D.1 / D.2 and Table 83 bit for bit and is what the
// SBAS (QZSS L1S IS 4.1.1.4) and NavIC L5 (ICD Fig. 9) figures draw.
struct ConvCode {
    bool invert_g2 = false;   // Galileo: "the second branch is inverted" (OS SIS ICD 4.1.4.1)
    bool g2_first = false;    // symbol order G2, G1 (no GNSS uses it; G1 first everywhere)
};
inline constexpr ConvCode CONV_GAL{true, false};   // Galileo I/NAV, F/NAV
inline constexpr ConvCode CONV_STD{false, false};  // SBAS, QZSS L1S, NavIC L5 (no inversion)

// n bits -> 2n symbols. state (optional): the 6 previous bits (bit 5 = the newest) -
// 0 at a block start, carried across calls for a continuous stream (SBAS)
void conv_encode(const uint8_t* bits, int n, uint8_t* sym, ConvCode cc = {}, unsigned* state = nullptr);

struct ViterbiResult {
    // correlation of the soft symbols with the decoded code word / sum |soft|:
    // 1 = every symbol agrees (noiseless); measured (tests/fec t_awgn, right blocks)
    // 0.90 at Es/N0 -2 dB, 0.95 at 0 dB, 0.97 at +1 dB; 0 = an erased (all-zero) input
    float corr = 0;
    // metric gap to the closest other path through the trellis (the smallest
    // add-compare-select difference along the decoded path, and the second end
    // state when the end is free) in units of the mean |soft|: 20 (= 2 x the free
    // distance 10) on a clean terminated block; below ~2 a bit error is likely (at
    // Es/N0 0 dB it flags 94-96 % of the wrong I/NAV parts and 3.5 % of the right
    // ones); 0 for an erased input
    float margin = 0;
    int end_state = 0;
};
// Block decoder (soft decision, 64 states): 2n soft symbols -> n bits (tail included).
// start_state / end_state: 0..63, -1 = unknown / free (0 = the 6 zero tail bits).
// Scale-free (any soft unit, float or int16); erased symbols (0) are simply skipped.
ViterbiResult viterbi_decode(const float* soft, int n, uint8_t* bits, ConvCode cc = {},
                             int start_state = 0, int end_state = 0);
ViterbiResult viterbi_decode(const int16_t* soft, int n, uint8_t* bits, ConvCode cc = {},
                             int start_state = 0, int end_state = 0);

// Continuous decoder for an unblocked stream (SBAS / QZSS L1S 250 bit/s: the encoder
// never resets). A bit is decided `depth` bits after it was received (traceback from
// the best state; 64 = 9 K is ample at the 2 dB a message needs; depth >= 8). Which
// symbol of a pair is G1 is not known in advance: run two instances one symbol apart
// and keep the one whose preambles / CRCs check (quality() helps to choose early: the
// right pairing gave 0.89-0.96, the wrong 0.80-0.83 at Es/N0 -2 .. +1 dB). The CRC is
// the message's verdict.
class ViterbiStream {
public:
    explicit ViterbiStream(ConvCode cc = {}, int depth = 64);
    void reset();
    // one symbol pair in transmission order; returns 1 with the bit `depth` bits back,
    // else 0. rel (optional): that bit's reliability, the smallest metric gap of a
    // competing path that merged into the decoded one after the bit (within the
    // decision depth: the SOVA bound, without checking that the competitor differs in
    // that very bit - so it is conservative), in units of the mean |soft|. 20 (= 2 x
    // d_free) on a clean stream, down to 10 for the first ~16 bits (the start state is
    // unknown; tests/fec exp_relstart.log); < ~2 marks a likely wrong bit (t_awgn, Es/N0
    // 0 dB: 93 % of the wrong bits, 2 % of the right ones; -1 dB: 88 % / 11 %).
    int push(float s1, float s2, uint8_t* bit, float* rel = nullptr);
    int push(int16_t s1, int16_t s2, uint8_t* bit, float* rel = nullptr);
    // end of data: the not yet decided bits of the best path, oldest first; returns
    // their count (<= depth). Their rel also counts the paths into the other end states
    // (the end is free) for the bits those differ in.
    int flush(uint8_t* bits, float* rel = nullptr);
    int64_t pairs_in() const { return nin_; }
    int64_t bits_out() const { return nout_; }   // stream index of the next bit output
    // survivor-vs-symbol agreement averaged over ~100 bits (1 = clean; noise or the
    // wrong pairing lower it)
    float quality() const { return q_; }

private:
    int pred(int64_t t, int s) const;
    float dlt(int64_t t, int s) const;
    ConvCode cc_;
    int depth_, len_;
    float pm_[64];
    std::vector<uint64_t> dec_;   // decisions per step (ring of len_)
    std::vector<float> dlt_;      // ACS differences per step and state (ring)
    std::vector<float> path_;     // flush(): the ACS differences along the best path
    std::vector<uint8_t> st_;     // flush(): its states
    int64_t nin_ = 0, nout_ = 0;
    float mabs_ = 0, q_ = 0;
};

// ---------------------------------------------------------------- block interleavers

// Written column by column (nrow symbols each), read row by row:
// out[r * ncol + c] = in[c * nrow + r]
struct Ilv {
    int ncol, nrow;
};
inline constexpr Ilv ILV_GAL_INAV{30, 8};     // Galileo I/NAV (OS SIS ICD 4.1.4.2, Annex D.2)
inline constexpr Ilv ILV_GAL_FNAV{61, 8};     // Galileo F/NAV (Annex D.1)
inline constexpr Ilv ILV_IRN_L5{73, 8};       // NavIC L5 SPS (ICD 5.3: tx[r*73 + c] = enc[c*8 + r])
// GPS / QZSS L1C CNAV-2 (IS-GPS-800J 3.2.3.5): 38 rows of 46 written row by row, read
// column by column - out[k] = in[(k % 38) * 46 + k / 38], the first outputs are inputs 0, 46, 92
inline constexpr Ilv ILV_L1C{38, 46};
// NavIC L1 SPS: "46 columns x 38 rows, written in columns, read in rows" read literally
// (L1 ICD 5.4) - or the GPS-L1C-like transpose Pocket SDR uses. Not settled on live
// data: decode both, keep the one whose LDPC / CRC pass.
inline constexpr Ilv ILV_IRN_L1_ICD{46, 38};
inline constexpr Ilv ILV_IRN_L1_L1C{38, 46};

template <class T>
void interleave(const T* in, T* out, Ilv v) {
    for (int c = 0; c < v.ncol; ++c)
        for (int r = 0; r < v.nrow; ++r) out[r * v.ncol + c] = in[c * v.nrow + r];
}
template <class T>
void deinterleave(const T* in, T* out, Ilv v) {
    for (int c = 0; c < v.ncol; ++c)
        for (int r = 0; r < v.nrow; ++r) out[c * v.nrow + r] = in[r * v.ncol + c];
}

// BeiDou B-CNAV1 (B1C ICD 6.2.2.4): 36 rows x 48 written row by row - (SF2, SF2, SF3)
// x 11, then the last 144 SF2 symbols in rows 34-36 - read column by column. Symbol t
// (0..1727, frame symbol 72 + t) is symbol `return` of subframe *sf (2 / 3).
inline int bcnav1_ilv(int t, int* sf) {
    const int c = t / 36, r = t % 36;
    if (r < 33 && r % 3 == 2) {
        *sf = 3;
        return (r / 3) * 48 + c;
    }
    *sf = 2;
    return r < 33 ? ((r / 3) * 2 + r % 3) * 48 + c : (22 + r - 33) * 48 + c;
}
template <class T>
void bcnav1_interleave(const T* sf2_1200, const T* sf3_528, T* out1728) {
    for (int t = 0, sf = 0; t < 1728; ++t) {
        const int i = bcnav1_ilv(t, &sf);
        out1728[t] = sf == 2 ? sf2_1200[i] : sf3_528[i];
    }
}
template <class T>
void bcnav1_deinterleave(const T* in1728, T* sf2_1200, T* sf3_528) {
    for (int t = 0, sf = 0; t < 1728; ++t) {
        const int i = bcnav1_ilv(t, &sf);
        (sf == 2 ? sf2_1200 : sf3_528)[i] = in1728[t];
    }
}

// ---------------------------------------------------------------- BeiDou B1I D1 / D2 words

// BCH(15,11,1), g(X) = 1 + X + X^4 (B1I ICD 5.1.3): bit 10 of info / bit 14 of a code
// word = the first transmitted. Encoder = the Fig. 5-2 circuit (parity D3 D2 D1 D0 last).
uint16_t bds_bch_encode(uint16_t info11);
// Fig. 5-4 syndrome -> Table 5-2 error pattern; corrects one error, cannot see a
// second (a double error is "corrected" into a wrong word - check preamble / FraID / SOW).
// The complement of a code word is a code word: the preamble (11100010010 or its
// complement) gives the polarity, invert the bits before decoding. Hard decisions: an
// all-zero (erased) subframe decodes clean - the preamble check refuses it.
uint16_t bds_bch_decode(uint16_t cw15, bool* corrected = nullptr);
// A 30-bit word, bit 29 = the first sent. LAYOUT order = the ICD's bit numbering of the
// subframe figures: word 1 = 15 plain bits + 11 info + 4 parity; words 2-10 = info 1..22,
// then parity P1(1..4), P2(1..4). SENT order: word 1 the same; words 2-10 bit-interleaved
// X1(1) X2(1) X1(2) ... X2(11) P1(1) P2(1) ... P2(4) (ICD p. 16). Encoding computes the
// parity (the layout's parity bits are ignored).
uint32_t bds_word_encode(uint32_t layout30, bool word1);
uint32_t bds_word_decode(uint32_t sent30, bool word1, int* ncorr = nullptr);   // -> layout order
// 300-bit subframes (unpacked bits) in the two orders; decode returns the corrected blocks
void bds_subframe_encode(const uint8_t* layout300, uint8_t* sent300);
int bds_subframe_decode(const uint8_t* sent300, uint8_t* layout300);

// ---------------------------------------------------------------- GLONASS strings

// An 85-bit string in transmission order: str[0] = bit 85 (the idle 0), str[k] = string
// bit 85 - k, str[77..84] = the Hamming check bits beta8 .. beta1 (L1OF ICD 4.3.3, 4.7).
enum class GloHam : int8_t {
    ERASED = -1,     // detected but not correctable: drop the string
    OK = 0,          // every checksum 0
    CHECKBIT = 1,    // one check bit beta1..beta7 wrong, the data are right (rule a)
    CORRECTED = 2,   // one data bit inverted back (rule b)
    CHASE = 3,       // glo_string_decode: clean after flipping weak relative bits
};
void glo_hamming_encode(uint8_t* str85);    // sets beta1..beta8 from bits 85..9
// Applies the ICD 4.7 decision rules - rule a) as corrected by the research ("all C = 0
// and C_sum = 0, or exactly one of C1..C7 = 1 with C_sum = 1": correct) - and repairs a
// single error in place (a check bit, rule a, or a data bit, rule b); *bit = the string
// bit number inverted (CORRECTED: 9..85, CHECKBIT: the check bit beta_k = string bit
// k, 1..7; 0 = none). Hard decisions: an all-zero string passes (OK).
GloHam glo_hamming_check(uint8_t* str85, int* bit = nullptr);
// Relative (differential) code restarting each string (c85 = 0, c_i = b_i ^ c_i+1) and
// the meander (c, not c): the 170 data symbols of a string (the 30-chip time mark follows)
void glo_string_symbols(const uint8_t* str85, uint8_t* sym170);
// Inverse, polarity-free: soft relative bit j = s[2j] - s[2j+1], then the Hamming rules,
// restricted to what ONE wrong relative bit can do: it inverts two adjacent string bits
// - or one at the ends, bit 84 (the first relative bit) or beta1 (the last) - so a
// single correction elsewhere (rule b at bit != 84, rule a at beta2..7) is ERASED: those
// were wrong 99.5 % / 95 % of the time (tests/verify_fec v_dec). An erased input (no
// energy) and an all-zero string are ERASED too.
// The code stays weak against the relative code's errors: two wrong relative bits =
// two pairs of adjacent errors, whose checksum patterns often cancel. Measured (random
// strings, BPSK + AWGN per 10 ms symbol, tests/fec t_awgn): accepted-but-WRONG strings
// 8.4 % at Es/N0 0 dB, 1.7 % at +2 dB, 0.42 % at +3 dB, 0.04 % at +4 dB (before the
// restriction 10.7 / 2.0 / 0.47 / 0.04 %; good strings 14 / 61 / 82 / 93 %, unchanged)
// - a decoder must confirm strings (repeats, string number, time mark) before using
// them. weak (optional) = the least reliable relative bit / the mean |soft relative
// bit| (0 = erased): gating on weak >= 0.1 removes ~85 % of the wrong strings and 10-40 %
// of the good ones at +2 .. +4 dB.
// chase > 0: an erased string is retried with combinations of the `chase` (<= 8) least
// reliable relative bits flipped (clean checksum only -> CHASE). More strings, more
// wrong ones (chase 1 at +3 dB: good 82 -> 94 %, wrong 0.42 -> 1.4 %) - off by default.
GloHam glo_string_decode(const float* soft170, uint8_t* str85, int chase = 0, float* weak = nullptr);

// ---------------------------------------------------------------- short LFSR block codes

// k information symbols (MSB first) followed by n - k symbols of the recurrence
// s[i] = XOR of s[i - t] over the taps t (bit t-1 of `taps`) - the k-stage LFSR
// circuits of the subframe-1 codes. Codes of n <= 64.
struct ShortCode {
    int n, k;
    uint32_t taps;
};
// BeiDou B-CNAV1 subframe 1 (B1C ICD 6.2.2.1, Table 6-1, Fig. 6-2): PRN BCH(21,6) with
// x^6 + x^4 + x^2 + x + 1 (s[i] = s[i-2]^s[i-4]^s[i-5]^s[i-6]), SOH BCH(51,8) with
// x^8 + x^7 + x^4 + x^3 + x^2 + x + 1 (s[i] = s[i-1]^s[i-4]^...^s[i-8])
inline constexpr ShortCode BDS_SF1_PRN{21, 6, 0x3Au};
inline constexpr ShortCode BDS_SF1_SOH{51, 8, 0xF9u};
// GPS / QZSS L1C TOI: the 8 LSBs' BCH(51,8) (IS-GPS-800J Fig. 3.2-4: 1 + X + X^4 + X^5
// + X^6 + X^7 + X^8, output stage 8) - the same recurrence as BDS_SF1_SOH
inline constexpr ShortCode L1C_TOI8{51, 8, 0xF9u};
// NavIC L1 SPS subframe 1 TOI: BCH(52,9), g = 1767 octal (L1 ICD 5.2, Fig. 17, MSB in
// the output stage: s[i] = s[i-1]^s[i-2]^s[i-4]^...^s[i-9])
inline constexpr ShortCode IRN_L1_TOI{52, 9, 0x1FBu};

uint64_t short_encode(ShortCode c, uint32_t info);              // bit n-1 = the first symbol
void short_encode(ShortCode c, uint32_t info, uint8_t* sym);

struct MlResult {
    int value = -1;     // -1 = none: an empty range or an erased input (no energy)
    float corr = 0;     // correlation with the chosen code word / sum |soft| (1 = clean)
    float margin = 0;   // (best - second best correlation) / mean |soft|
};
// maximum likelihood by correlation with the code words of info values lo .. lo+count-1
// (lo < 0 -> 0; count <= 0 = up to 2^k); polarity must be known (the signed correlation
// is maximised)
MlResult short_decode(ShortCode c, const float* soft, int lo = 0, int count = 0);

// GPS / QZSS L1C CNAV-2 subframe 1 (IS-GPS-800J 3.2.3.2): TOI (9 bits) -> 52 symbols
// [b9, BCH(51,8)(8 LSBs) ^ b9]. Complementing a word toggles b9, so the ICD's decoder
// (largest |correlation| over the 256 MSB = 0 words, its sign = b9) is the ML decoder
// over all 512 for a known polarity - the L1CD's, from the pilot.
void l1c_toi_encode(int toi, uint8_t* sym52);
MlResult l1c_toi_decode(const float* soft52, int lo = 0, int count = 512);

// How clearly n soft symbols carry one code word (bits, 1 = the -1 level), against amp - the
// frame's typical |symbol| (typical_amp: the median): each symbol clipped at +-amp, their
// correlation with the word over n x amp. An erased symbol (0) counts nothing, a burst's few huge
// ones no more than one each - unlike MlResult::corr, which is over the symbols' own sum |soft|: a
// B-CNAV1 SOH word with 49 of its 51 symbols erased by a noise burst read 1.000 there (the key-window
// capture, 1066.7 s: C30's frame then said its time jumped -1782 s). Clean: ~0.9-1; erased: 0
float word_clear(const uint8_t* word, const float* soft, int n, float amp);
float typical_amp(const float* soft, int n);

// ---------------------------------------------------------------- soft-symbol scale

// LLR scale 2A / s^2 of BPSK soft symbols y = +-A + N(0, s^2) of unknown A and s, from
// the 2nd and 4th moments (A^4 = (3 M2^2 - M4) / 2): llr = scale * y. Probability-domain
// decoders need it (ldpc.hpp GF(64)); Viterbi, min-sum and correlation don't. 0 when
// the moments say "no signal"; exact zeros (erased) are not counted. One scale for the
// whole block: the noise must not change within it (else bpsk_llr).
float bpsk_llr_scale(const float* y, int n);
// LLRs of raw BPSK soft symbols whose noise or signal level may change within the block
// (a jammer burst, a fade), per window of ~win symbols in transmission order: the
// block's amplitude A from the windows' median, its noise; a window within 2.5 standard
// errors of the shared noise level shares it (steady noise: one level, as
// bpsk_llr_scale), one with clearly MORE power keeps A with its own noise (a burst), one
// with clearly LESS keeps the shared noise with its own amplitude (a fade - the noise
// floor doesn't drop); 4 EM steps (tanh posteriors); llr[i] = 2 a_w y[i] / s_w.
// Frames decoded (tests/fec exp_llr_final.log, exp_llr3_v5.log; these LLRs / one scale /
// the true LLRs): steady noise the same as one scale (B-CNAV1 Es/N0 -2 dB 419 / 420 / 424
// of 600, CNAV-2 Eb/N0 1.5 dB 501 / 510 / 506); 10 % of the frame 15 dB noisier: B-CNAV1
// -1 dB 96 / 0 / 124 of 150, CNAV-2 Eb/N0 3 dB 144 / 0 / 149; 10 % 15 dB weaker: B-CNAV1
// -1 dB 115 / 43 / 131, CNAV-2 2 dB 69 / 26 / 106; 30 % 15 dB weaker, B-CNAV1 +2 dB:
// 110 / 4 / 143. Raw symbols only: input already weighted (both its amplitude and noise
// change) is misread - pass LLRs as LLRs (CNAV-2 3 dB, 30 % weighted down 4x: 0 decoded,
// 123 with one scale). The tracking's own per-symbol noise estimate, where there is one,
// is better still. Exact zeros are erasures (LLR 0, not counted). ~30 us per 1728
// symbols (this PC). Returns the mean scale; 0 = no signal (llr all 0). y and llr may be
// the same array.
float bpsk_llr(const float* y, int n, float* llr, int win = 64);

// ---------------------------------------------------------------- Galileo I/NAV

// The I/NAV sync pattern, coding, SSP code words (Table 83) and FEC2 Reed-Solomon code
// are from the European GNSS (Galileo) Open Service Signal-In-Space ICD (Issue 2.1 /
// 2.2), (c) European Union - used under its Annex H authorisation.
//
// Page part (OS SIS ICD 4.3.2): 120 bits (114 + 6 tail zeros) -> 250 symbols = the
// sync pattern 0101100000 + interleave_30x8(conv(G2 inverted))
extern const uint8_t INAV_SYNC[10];
void inav_part_encode(const uint8_t* part120, uint8_t* sym250);
// soft240 = the 240 symbols after the sync with the polarity resolved (the sync gives
// it): de-interleave, Viterbi (start and end state 0) -> 120 bits (corr 0 = erased)
ViterbiResult inav_part_decode(const float* soft240, uint8_t* part120);
// CRC-24Q of a nominal (or dummy) page: even[0..113] + odd[0..81] (196 bits), parity in
// odd[82..105]. Alert pages (odd part first, the even part one second later) cover the
// same fields - pass that pair; their bit order is not checked on real data.
uint32_t inav_page_crc(const uint8_t* even120, const uint8_t* odd120);
// the page is valid: CRC good AND even/odd flags 0 / 1 AND the same page type in both
// parts (every page type - nominal, alert, dummy - has them; an erased all-zero pair
// has a good CRC but odd flag 0)
bool inav_page_crc_ok(const uint8_t* even120, const uint8_t* odd120);
void inav_page_put_crc(const uint8_t* even120, uint8_t* odd120);
// Encoded secondary synchronisation pattern (5.1.9.5, Table 83): the last 16 code
// symbols of an odd part, taken from soft240 (as received): 1..3 = SSP1..3 when all 16
// hard decisions match, 0 = none (legacy satellites send another sequence)
int inav_ssp(const float* soft240);

// FEC2 Reed-Solomon (OS SIS ICD 5.1.13, Annex F): GF(256), x^8 + x^4 + x^3 + x^2 + 1,
// narrow-sense RS(255,195) shortened to (118,58). Words are 128-bit (16 bytes, word
// bit 0 = the MSB of byte 0). The check only: parity recomputed from words 1-4 and
// compared with a word 17-20 - a forged ephemeris must forge its parity too.
// info c[58]: c0 = word type 000001 + IODnav's 2 LSBs, c1 = IODnav's 8 MSBs, then bits
// 16..127 of words 1, 2, 3, 4 (14 octets each); c_j = the coefficient of x^j
void gal_rs_info(const uint8_t* w1, const uint8_t* w2, const uint8_t* w3, const uint8_t* w4, uint8_t* c58);
void gal_rs_parity(const uint8_t* c58, uint8_t* gamma60);     // gamma_j of x^j of c(x) x^60 mod g(x)
// word type 17 + i carries gamma_15i in bits 6..13, IODnav's 2 LSBs in 14..15 and
// gamma_15i+1 .. gamma_15i+14 in 16..127. true = it matches words 1-4 (same IODnav LSBs)
// AND words 2-4 carry word 1's IODnav (bits 6..15 - not covered by the parity, but a
// set of mixed issues is no set). Associate a parity word only with the NEWEST complete
// words 1-4 set: IODnav N and N+4 share their LSBs (SPEC 4.7 pitfall).
bool gal_rs_check(const uint8_t* const w1to4[4], const uint8_t* fec_word);
void gal_rs_word(int wtype, const uint8_t* gamma60, int iodnav, uint8_t* word16);   // builds word 17..20

// ---------------------------------------------------------------- SBAS / QZSS L1S

// 250-bit message (QZSS L1S IS 4.1.1; ICAO Annex 10): preamble 8 (0x53 / 0x9A / 0xC6
// in turn), type 6, data 212, CRC-24Q over bits 0..225 (preamble included) in 226..249
inline constexpr uint8_t SBAS_PREAMBLE[3] = {0x53, 0x9A, 0xC6};
// CRC good AND the preamble one of the three: its index 0..2; -1 = not a message (CRC
// bad, or another first byte - e.g. an erased all-zero block, whose CRC is good). The
// CRC also resolves the polarity: a complemented message never passes, so with inv
// given the complement is tried too (*inv = 1 when that passed - the caller inverts).
int sbas_msg_check(const uint8_t* bits250, int* inv = nullptr);
void sbas_msg_put_crc(uint8_t* bits250);

// ---------------------------------------------------------------- NavIC L5 SPS

// Subframe (L5 ICD 5): 292 bits (262 + CRC 24 + 6 tail zeros) -> 600 symbols = sync
// 0xEB90 + interleave_73x8(conv: G1 first, no inversion)
extern const uint8_t IRN_L5_SYNC[16];
void irn_l5_encode(const uint8_t* sf292, uint8_t* sym600);
ViterbiResult irn_l5_decode(const float* soft584, uint8_t* sf292);   // the 584 after the sync
// CRC over bits 1-262 in 263-286 (1-based) good and the subframe not all zero (TOWC >= 1:
// an erased subframe's CRC is good)
bool irn_l5_crc_ok(const uint8_t* sf292);
void irn_l5_put_crc(uint8_t* sf292);

}  // namespace gnss
