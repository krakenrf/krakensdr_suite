// Voice codecs of the digital decoders - see dig_vocoder.hpp.
//
// The IMBE decoder below is a port of mbelib's IMBE 7200x4400 path
// (imbe7200x4400.c, ecc.c, mbelib.c; github.com/szechyjs/mbelib). Changes:
// C++, a per-instance random generator instead of rand() (several decoders
// run on their own threads), float output scaled to +-1 and limited
// (VoiceLimiter) instead of clipped. mbelib's notice:
//
//   Copyright (C) 2010 mbelib Author
//   GPG Key ID: 0xEA5EFE2C (9E7A 5527 9CDC EBF7 BF1B  D772 4F98 E863 EA5E FE2C)
//
//   Permission to use, copy, modify, and/or distribute this software for any
//   purpose with or without fee is hereby granted, provided that the above
//   copyright notice and this permission notice appear in all copies.
//
//   THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH
//   REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
//   MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL ISC BE LIABLE FOR ANY
//   SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
//   WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
//   ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
//   OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

#include "dig_vocoder.hpp"
#include "mbe_tables.hpp"

#include <dlfcn.h>
#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace dig {

using namespace mbe_tables;

namespace {

constexpr float OUT_SCALE = 7.0f / 32768.0f;   // mbelib's short gain, then to +-1

void move_parms(const MbeParms& cur, MbeParms& prev) {
    prev.w0 = cur.w0;
    prev.L = cur.L;
    prev.K = cur.K;
    prev.gamma = cur.gamma;
    prev.repeat = cur.repeat;
    for (int l = 0; l <= 56; l++) {
        prev.Ml[l] = cur.Ml[l];
        prev.Vl[l] = cur.Vl[l];
        prev.log2Ml[l] = cur.log2Ml[l];
        prev.PHIl[l] = cur.PHIl[l];
        prev.PSIl[l] = cur.PSIl[l];
    }
}

void spectral_amp_enhance(MbeParms& mp) {
    float Rm0 = 0, Rm1 = 0, Wl[57];
    for (int l = 1; l <= mp.L; l++) {
        Rm0 += mp.Ml[l] * mp.Ml[l];
        Rm1 += mp.Ml[l] * mp.Ml[l] * std::cos(mp.w0 * l);
    }
    float R2m0 = Rm0 * Rm0, R2m1 = Rm1 * Rm1;
    for (int l = 1; l <= mp.L; l++) {
        if (mp.Ml[l] == 0) continue;
        float den = mp.w0 * Rm0 * (R2m0 - R2m1);
        if (den <= 0) continue;
        Wl[l] = std::sqrt(mp.Ml[l]) *
                std::pow((0.96f * static_cast<float>(M_PI) * ((R2m0 + R2m1) - 2 * Rm0 * Rm1 * std::cos(mp.w0 * l))) / den, 0.25f);
        if (8 * l <= mp.L) {
        } else if (Wl[l] > 1.2f) mp.Ml[l] *= 1.2f;
        else if (Wl[l] < 0.5f) mp.Ml[l] *= 0.5f;
        else mp.Ml[l] *= Wl[l];
    }
    float sum = 0;
    for (int l = 1; l <= mp.L; l++) sum += mp.Ml[l] * mp.Ml[l];
    float gamma = sum == 0 ? 1.0f : std::sqrt(Rm0 / sum);
    for (int l = 1; l <= mp.L; l++) mp.Ml[l] *= gamma;
}

// Golay(23,12) on in[22..0] (in[22] first), mbelib layout; returns errors
int golay2312(const char* in, char* out) {
    long block = 0;
    for (int i = 22; i >= 0; i--) block = (block << 1) + in[i];
    int ecc = 0;
    long mask = 0x400000L;
    for (int i = 0; i < 12; i++) {
        if (block & mask) ecc ^= golayGenerator[i];
        mask >>= 1;
    }
    int syndrome = ecc ^ static_cast<int>(block & 0x7FF);
    long data = (block >> 11) ^ golayMatrix[syndrome];
    for (int i = 22; i >= 11; i--) {
        out[i] = static_cast<char>((data & 2048) >> 11);
        data <<= 1;
    }
    for (int i = 10; i >= 0; i--) out[i] = in[i];
    int errs = 0;
    for (int i = 22; i >= 11; i--) errs += out[i] != in[i];
    return errs;
}

int hamming1511(const char* in, char* out) {
    int block = 0;
    for (int i = 14; i >= 0; i--) block = (block << 1) | in[i];
    int syndrome = 0;
    for (int i = 0; i < 4; i++) {
        syndrome = (syndrome << 1) | (__builtin_popcount(block & hammingGenerator[i]) & 1);
    }
    int errs = 0;
    if (syndrome > 0) {
        errs++;
        block ^= hammingMatrix[syndrome];
    }
    for (int i = 14; i >= 0; i--) {
        out[i] = static_cast<char>((block & 0x4000) >> 14);
        block <<= 1;
    }
    return errs;
}

int bits_lsb_last(const char* b, int from_hi, int to_lo) {   // b[from_hi..to_lo] MSB first
    int v = 0;
    for (int i = from_hi; i >= to_lo; i--) v = (v << 1) | b[i];
    return v;
}

}  // namespace

// ---------------------------------------------------------------------------
// Output limiter (dig_vocoder.hpp)
// ---------------------------------------------------------------------------
void VoiceLimiter::process(float* x, int n) {
    constexpr float CEIL = 0.891251f;   // -1 dBFS
    constexpr float REL = 1.035142f;    // +0.3 dB per 20 ms frame
    constexpr int RAMP = 32;            // the longest attack ramp, 4 ms
    float peak = 0;
    for (int i = 0; i < n; i++) peak = std::max(peak, std::fabs(x[i]));
    if (g_ >= 1.0f && peak <= 1.0f) return;   // idle and within full scale: unchanged
    const float g0 = g_;
    float g1 = std::min(1.0f, g0 * REL);
    if (peak * g1 > CEIL) g1 = CEIL / peak;
    if (g1 >= g0) {
        // release (or hold): every gain of the ramp is <= g1
        for (int i = 0; i < n; i++) x[i] *= g0 + (g1 - g0) * static_cast<float>(i + 1) / static_cast<float>(n);
    } else {
        // attack: ramp down over the leading samples that stay under the
        // ceiling at the old gain, the rest at the new one
        int m = 0;
        while (m < RAMP && m < n && std::fabs(x[m]) * g0 <= CEIL) m++;
        for (int i = 0; i < n; i++)
            x[i] *= i < m ? g0 + (g1 - g0) * static_cast<float>(i + 1) / static_cast<float>(m + 1) : g1;
    }
    g_ = g1;
}

// ---------------------------------------------------------------------------
// IMBE
// ---------------------------------------------------------------------------
void ImbeDecoder::reset() {
    reset_codec();
    lim_.reset();
}

void ImbeDecoder::reset_codec() {
    prev_ = MbeParms{};
    prev_.w0 = 0.09378f;
    prev_.L = 30;
    prev_.K = 10;
    for (int l = 0; l <= 56; l++) prev_.PSIl[l] = static_cast<float>(M_PI) / 2;
    move_parms(prev_, cur_);
    move_parms(prev_, prev_enh_);
}

int ImbeDecoder::decode_params(const char* d) {
    cur_.repeat = prev_.repeat;
    int b0 = (d[0] << 7) | (d[1] << 6) | (d[2] << 5) | (d[3] << 4) | (d[4] << 3) | (d[5] << 2) | (d[85] << 1) | d[86];
    if (b0 > 207) return 1;   // silence / invalid pitch
    cur_.w0 = 4 * static_cast<float>(M_PI) / (b0 + 39.5f);
    int L = static_cast<int>(0.9254 * static_cast<int>((M_PI / cur_.w0) + 0.25));
    if (L > 56 || L < 9) return 1;
    cur_.L = L;
    const int L9 = L - 9;
    int K = L < 37 ? (L + 2) / 3 : 12;
    cur_.K = K;

    char bb[58][12] = {{0}};
    for (int i = 6; i < 85; i++) bb[bo[L9][i - 6][0]][bo[L9][i - 6][1]] = d[i];

    // voiced/unvoiced per band of 3 harmonics
    for (int i = 1, j = 1, k = K - 1; i <= L; i++) {
        cur_.Vl[i] = bb[1][k];
        if (j == 3) { j = 1; if (k > 0) k--; } else j++;
    }
    float Gm[7], Ri[7], Cik[7][11] = {{0}};
    Gm[1] = B2[bits_lsb_last(bb[2], 5, 0)];
    for (int i = 2; i < 7; i++) {
        int nb = static_cast<int>(ba[L9][i - 2][0]);
        int bm = nb ? bits_lsb_last(bb[i + 1], nb - 1, 0) : 0;
        Gm[i] = ba[L9][i - 2][1] * (bm - std::pow(2.0f, nb - 1) + 0.5f);
    }
    for (int i = 1; i <= 6; i++) {
        float sum = 0;
        for (int m = 1; m <= 6; m++)
            sum += (m == 1 ? 1 : 2) * Gm[m] * std::cos(static_cast<float>(M_PI) * (m - 1) * (i - 0.5f) / 6);
        Ri[i] = sum;
    }
    int m = 8;
    for (int i = 1; i <= 6; i++) {
        Cik[i][1] = Ri[i];
        for (int k = 2; k <= ImbeJi[L9][i - 1]; k++, m++) {
            int Bm = hoba[L9][m - 8];
            if (Bm == 0) { Cik[i][k] = 0; continue; }
            int bm = bits_lsb_last(bb[m], Bm - 1, 0);
            Cik[i][k] = quantstep[Bm - 1] * standdev[k - 2] * (bm - std::pow(2.0f, Bm - 1) + 0.5f);
        }
    }
    float Tl[57];
    for (int i = 1, l = 1; i <= 6; i++) {
        int ji = ImbeJi[L9][i - 1];
        for (int j = 1; j <= ji; j++, l++) {
            float sum = 0;
            for (int k = 1; k <= ji; k++)
                sum += (k == 1 ? 1 : 2) * Cik[i][k] * std::cos(static_cast<float>(M_PI) * (k - 1) * (j - 0.5f) / ji);
            Tl[l] = sum;
        }
    }
    float rho = cur_.L <= 15 ? 0.4f : (cur_.L <= 24 ? 0.03f * cur_.L - 0.05f : 0.7f);
    if (cur_.L > prev_.L) {
        for (int l = prev_.L + 1; l <= cur_.L; l++) {
            prev_.Ml[l] = prev_.Ml[prev_.L];
            prev_.log2Ml[l] = prev_.log2Ml[prev_.L];
        }
    }
    float flokl[57], deltal[57], sum77 = 0;
    int intkl[57];
    for (int l = 1; l <= cur_.L; l++) {
        flokl[l] = static_cast<float>(prev_.L) / cur_.L * l;
        intkl[l] = static_cast<int>(flokl[l]);
        deltal[l] = flokl[l] - intkl[l];
        sum77 += (1 - deltal[l]) * prev_.log2Ml[intkl[l]] + deltal[l] * prev_.log2Ml[std::min(intkl[l] + 1, 56)];
    }
    sum77 *= rho / cur_.L;
    for (int l = 1; l <= cur_.L; l++) {
        float c1 = rho * (1 - deltal[l]) * prev_.log2Ml[intkl[l]];
        float c2 = rho * deltal[l] * prev_.log2Ml[std::min(intkl[l] + 1, 56)];
        cur_.log2Ml[l] = Tl[l] + c1 + c2 - sum77;
        cur_.Ml[l] = std::pow(2.0f, cur_.log2Ml[l]);
    }
    return 0;
}

void ImbeDecoder::synthesize(float* out, MbeParms& cur, MbeParms& prev) {
    const int N = 160;
    const int uvq = 3;
    const float uvthreshold = 2700.0f * static_cast<float>(M_PI) / 4000.0f;
    const float uvsine = 1.3591409f * static_cast<float>(M_E);
    const float uvrand = 2.0f;
    const float qfactor = std::log(static_cast<float>(uvq)) / uvq;
    const float uvstep = 1.0f / uvq;
    const float uvoffset = uvstep * (uvq - 1) / 2;
    auto rphase = [this] { return rnd() * 2 * static_cast<float>(M_PI) - static_cast<float>(M_PI); };

    int numUv = 0;
    for (int l = 1; l <= cur.L; l++) numUv += cur.Vl[l] == 0;
    const float cw0 = cur.w0, pw0 = prev.w0;
    for (int n = 0; n < N; n++) out[n] = 0;
    int maxl;
    if (cur.L > prev.L) {
        maxl = cur.L;
        for (int l = prev.L + 1; l <= maxl; l++) { prev.Ml[l] = 0; prev.Vl[l] = 1; }
    } else {
        maxl = prev.L;
        for (int l = cur.L + 1; l <= maxl; l++) { cur.Ml[l] = 0; cur.Vl[l] = 1; }
    }
    for (int l = 1; l <= 56; l++) {
        cur.PSIl[l] = prev.PSIl[l] + (pw0 + cw0) * (static_cast<float>(l * N) / 2);
        cur.PHIl[l] = l <= cur.L / 4 ? cur.PSIl[l] : cur.PSIl[l] + numUv * rphase() / cur.L;
    }
    float rp[64], rp2[64];
    for (int l = 1; l <= maxl; l++) {
        const float cw0l = cw0 * l, pw0l = pw0 * l;
        auto multisine = [&](float w, float wl, int n, const float* ph) {
            float c = 0;
            for (int i = 0; i < uvq; i++) {
                c += std::cos(w * n * (l + i * uvstep - uvoffset) + ph[i]);
                if (wl > uvthreshold) c += (wl - uvthreshold) * uvrand * rnd();
            }
            return c;
        };
        if (cur.Vl[l] == 0 && prev.Vl[l] == 1) {
            for (int i = 0; i < uvq; i++) rp[i] = rphase();
            for (int n = 0; n < N; n++) {
                float C1 = Ws[n + N] * prev.Ml[l] * std::cos(pw0l * n + prev.PHIl[l]);
                float C3 = multisine(cw0, cw0l, n, rp) * uvsine * Ws[n] * cur.Ml[l] * qfactor;
                out[n] += C1 + C3;
            }
        } else if (cur.Vl[l] == 1 && prev.Vl[l] == 0) {
            for (int i = 0; i < uvq; i++) rp[i] = rphase();
            for (int n = 0; n < N; n++) {
                float C1 = Ws[n] * cur.Ml[l] * std::cos(cw0l * (n - N) + cur.PHIl[l]);
                float C3 = multisine(pw0, pw0l, n, rp) * uvsine * Ws[n + N] * prev.Ml[l] * qfactor;
                out[n] += C1 + C3;
            }
        } else if (cur.Vl[l] == 1 || prev.Vl[l] == 1) {
            for (int n = 0; n < N; n++) {
                float C1 = Ws[n + N] * prev.Ml[l] * std::cos(pw0l * n + prev.PHIl[l]);
                float C2 = Ws[n] * cur.Ml[l] * std::cos(cw0l * (n - N) + cur.PHIl[l]);
                out[n] += C1 + C2;
            }
        } else {
            for (int i = 0; i < uvq; i++) rp[i] = rphase();
            for (int i = 0; i < uvq; i++) rp2[i] = rphase();
            for (int n = 0; n < N; n++) {
                float C3 = multisine(pw0, pw0l, n, rp) * uvsine * Ws[n + N] * prev.Ml[l] * qfactor;
                float C4 = multisine(cw0, cw0l, n, rp2) * uvsine * Ws[n] * cur.Ml[l] * qfactor;
                out[n] += C3 + C4;
            }
        }
    }
}

int ImbeDecoder::decode(char fr[8][23], float* out) {
    // C0: Golay(23,12); its 12 data bits seed the PN that whitens c1..c6
    char tmp[23];
    int errs = golay2312(fr[0], tmp);
    std::memcpy(fr[0], tmp, 23);
    int seed = bits_lsb_last(fr[0], 22, 11);
    uint16_t pr[115];
    pr[0] = static_cast<uint16_t>(16 * seed);
    for (int i = 1; i < 115; i++) pr[i] = static_cast<uint16_t>((173 * pr[i - 1] + 13849) % 65536);
    for (int i = 1; i < 115; i++) pr[i] = pr[i] / 32768;
    int k = 1;
    for (int i = 1; i < 4; i++)
        for (int j = 22; j >= 0; j--) fr[i][j] ^= static_cast<char>(pr[k++]);
    for (int i = 4; i < 7; i++)
        for (int j = 14; j >= 0; j--) fr[i][j] ^= static_cast<char>(pr[k++]);
    // FEC -> 88 data bits
    char d[88], *p = d;
    for (int i = 0; i < 4; i++) {
        if (i > 0) {
            errs += golay2312(fr[i], tmp);
            for (int j = 22; j > 10; j--) *p++ = tmp[j];
        } else {
            for (int j = 22; j > 10; j--) *p++ = fr[i][j];
        }
    }
    for (int i = 4; i < 7; i++) {
        errs += hamming1511(fr[i], tmp);
        for (int j = 14; j >= 4; j--) *p++ = tmp[j];
    }
    for (int j = 6; j >= 0; j--) *p++ = fr[7][j];

    int bad = decode_params(d);
    bool use = !(bad || errs > 5);
    if (!use) {
        // repeat the previous frame (up to 3 times), then mute
        cur_ = prev_;
        cur_.repeat++;
    } else {
        cur_.repeat = 0;
    }
    if (cur_.repeat <= 3) {
        move_parms(cur_, prev_);
        spectral_amp_enhance(cur_);
        synthesize(out, cur_, prev_enh_);
        move_parms(cur_, prev_enh_);
        for (int n = 0; n < 160; n++) out[n] *= OUT_SCALE;
    } else {
        for (int n = 0; n < 160; n++) out[n] = 0;
        reset_codec();
    }
    lim_.process(out, 160);
    return use ? errs : -1;
}

// ---------------------------------------------------------------------------
// mbelib (user-installed) for AMBE / AMBE+2
// ---------------------------------------------------------------------------
MbeLib& MbeLib::instance() {
    static MbeLib m;
    return m;
}

MbeLib::MbeLib() {
    std::vector<std::string> names;
    if (const char* e = std::getenv("KRAKEN_MBELIB")) {
        std::string v = e;
        if (v == "none" || v == "off") {   // explicitly disabled
            status_ = "disabled (KRAKEN_MBELIB=" + v + ")";
            return;
        }
        names.push_back(v);
    }
#ifdef _WIN32
    // Windows: a DLL (a MinGW / CMake build of mbelib makes libmbe.dll) next
    // to the plugin, in the system folders or on the PATH - dlopen() is
    // dlfcn-win32's LoadLibrary; KRAKEN_MBELIB may name its full path
    for (const char* n : {"libmbe.dll", "mbe.dll", "libmbe-1.dll"})
#else
    for (const char* n : {"libmbe.so.1", "libmbe.so", "/usr/local/lib/libmbe.so.1", "/usr/local/lib/libmbe.so"})
#endif
        names.push_back(n);
    void* h = nullptr;
    std::string used;
    for (const auto& n : names) {
        h = dlopen(n.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (h) { used = n; break; }
    }
    if (!h) {
        status_ = "not installed (see README: Digital voice codecs)";
        return;
    }
    init_ = reinterpret_cast<decltype(init_)>(dlsym(h, "mbe_initMbeParms"));
    ambe2450_ = reinterpret_cast<decltype(ambe2450_)>(dlsym(h, "mbe_processAmbe3600x2450Framef"));
    ambe2400_ = reinterpret_cast<decltype(ambe2400_)>(dlsym(h, "mbe_processAmbe3600x2400Framef"));
    // optional (YSF DN): the 49 parameter bits without the 72-bit frame's FEC
    ambe49_ = reinterpret_cast<decltype(ambe49_)>(dlsym(h, "mbe_processAmbe2450Dataf"));
    auto ver = reinterpret_cast<void (*)(char*)>(dlsym(h, "mbe_printVersion"));
    if (!init_ || !ambe2450_ || !ambe2400_) {
        status_ = used + " lacks the AMBE functions";
        return;
    }
    char v[64] = "?";
    if (ver) ver(v);
    status_ = used + " (mbelib " + v + ")";
    ok_ = true;
}

void MbeLib::init_state(void* state) const {
    if (!ok_) return;
    std::memset(state, 0, STATE_BYTES);
    uint8_t* s = static_cast<uint8_t*>(state);
    init_(s, s + 4096, s + 8192);
}

int MbeLib::decode(bool dstar, char fr[4][24], void* state, float* out) const {
    if (!ok_) return -1;
    uint8_t* s = static_cast<uint8_t*>(state);
    int errs = 0, errs2 = 0;
    char err_str[64];
    char ambe_d[49];
    (dstar ? ambe2400_ : ambe2450_)(out, &errs, &errs2, err_str, fr, ambe_d, s, s + 4096, s + 8192, 3);
    for (int n = 0; n < 160; n++) out[n] *= OUT_SCALE;
    return errs2;
}

int MbeLib::decode49(const char d[49], int errs, void* state, float* out) const {
    if (!has_ambe49()) return -1;
    uint8_t* s = static_cast<uint8_t*>(state);
    // mbelib writes one err_str character per error (+ a marker): keep it short
    int e = std::clamp(errs, 0, 32), e2 = e;
    char err_str[64];
    char ambe_d[49];
    std::memcpy(ambe_d, d, 49);
    ambe49_(out, &e, &e2, err_str, ambe_d, s, s + 4096, s + 8192, 3);
    for (int n = 0; n < 160; n++) out[n] *= OUT_SCALE;
    return e2;
}

AmbeStream::AmbeStream(bool dstar) : dstar_(dstar), state_(MbeLib::STATE_BYTES) { reset(); }
AmbeStream::~AmbeStream() = default;
void AmbeStream::reset() {
    MbeLib::instance().init_state(state_.data());
    lim_.reset();
}
int AmbeStream::decode(char fr[4][24], float* out) {
    const int r = MbeLib::instance().decode(dstar_, fr, state_.data(), out);
    if (r >= 0) lim_.process(out, 160);
    return r;
}
int AmbeStream::decode49(const char d[49], int errs, float* out) {
    const int r = MbeLib::instance().decode49(d, errs, state_.data(), out);
    if (r >= 0) lim_.process(out, 160);
    return r;
}

// ---------------------------------------------------------------------------
// Codec 2 (the system's libcodec2, loaded at run time) - dig_vocoder.hpp
// ---------------------------------------------------------------------------
Codec2Lib& Codec2Lib::instance() {
    static Codec2Lib c;
    return c;
}

Codec2Lib::Codec2Lib() {
    std::vector<std::string> names;
    if (const char* e = std::getenv("KRAKEN_CODEC2_LIB")) {
        std::string v = e;
        if (v == "none" || v == "off") {
            status_ = "disabled (KRAKEN_CODEC2_LIB=" + v + ")";
            return;
        }
        if (!v.empty()) names.push_back(v);
    }
#if defined(_WIN32)
    // dlfcn-win32's LoadLibrary: next to the plugin's working directory
    // (kraken_doa_v2, like libmbe.dll), the system folders, PATH
    for (const char* n : {"libcodec2.dll"})
#elif defined(__APPLE__)
    // Homebrew's codec2: lib/libcodec2.dylib (-> libcodec2.<version>.dylib),
    // under /opt/homebrew (Apple silicon) or /usr/local (Intel)
    for (const char* n : {"libcodec2.dylib", "/opt/homebrew/lib/libcodec2.dylib", "/usr/local/lib/libcodec2.dylib",
                          "libcodec2.1.2.dylib", "/opt/homebrew/lib/libcodec2.1.2.dylib", "/usr/local/lib/libcodec2.1.2.dylib",
                          "libcodec2.1.1.dylib", "/opt/homebrew/lib/libcodec2.1.1.dylib", "/usr/local/lib/libcodec2.1.1.dylib"})
#else
    // Debian / Ubuntu name the runtime package libcodec2-<version> and its
    // file libcodec2.so.<version> (no plain libcodec2.so without -dev)
    for (const char* n : {"libcodec2.so.1.2", "libcodec2.so.1.1", "libcodec2.so.1.0", "libcodec2.so.0.9", "libcodec2.so"})
#endif
        names.push_back(n);
    void* h = nullptr;
    std::string used;
    for (const auto& n : names) {
        h = dlopen(n.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (h) { used = n; break; }
    }
    if (!h) {
        status_ = "not installed (libcodec2)";
#if defined(_WIN32)
        // MSYS2's libcodec2.dll imports libgcc_s_seh-1.dll (-> libwinpthread-1.dll):
        // copied alone it fails to load just like a missing file - tell them apart
        // ("lacks the": the page shows the Voice codec fact in red, digCodecFactBad)
        if (FILE* f = std::fopen("libcodec2.dll", "rb")) {
            std::fclose(f);
            status_ = "libcodec2.dll found, but it lacks the DLLs it needs beside it (libgcc_s_seh-1.dll, libwinpthread-1.dll)";
        }
#endif
        return;
    }
    // only the file name in the status (a KRAKEN_CODEC2_LIB path may be long)
    std::string shown = used;
    const size_t sl = shown.find_last_of("/\\");
    if (sl != std::string::npos) shown = shown.substr(sl + 1);
    create_ = reinterpret_cast<decltype(create_)>(dlsym(h, "codec2_create"));
    destroy_ = reinterpret_cast<decltype(destroy_)>(dlsym(h, "codec2_destroy"));
    decode_ = reinterpret_cast<decltype(decode_)>(dlsym(h, "codec2_decode"));
    samples_ = reinterpret_cast<decltype(samples_)>(dlsym(h, "codec2_samples_per_frame"));
    bits_ = reinterpret_cast<decltype(bits_)>(dlsym(h, "codec2_bits_per_frame"));
    if (!create_ || !destroy_ || !decode_ || !samples_ || !bits_) {
        status_ = shown + " lacks the Codec 2 functions";
        return;
    }
    // The modes by behaviour: codec2.h's CODEC2_MODE_3200 = 0 and
    // CODEC2_MODE_1600 = 2 (stable since the 0.x releases; checked against
    // libcodec2 1.0.1), taken only when the library says 64 bits make 160
    // (3200) / 320 (1600) samples - another numbering would be refused
    // rather than decoded with the wrong mode
    auto probe = [&](int mode, int samples) {
        void* st = create_(mode);
        if (!st) return false;
        const bool ok = bits_(st) == 64 && samples_(st) == samples;
        destroy_(st);
        return ok;
    };
    if (probe(0, 160)) mode3200_ = 0;
    if (probe(2, 320)) mode1600_ = 2;
    if (mode3200_ < 0 || mode1600_ < 0) {
        status_ = shown + " lacks the Codec 2 3200 / 1600 modes";
        return;
    }
    status_ = shown;
    ok_ = true;
}

void* Codec2Lib::create(int rate) const {
    if (!ok_ || (rate != 3200 && rate != 1600)) return nullptr;
    return create_(rate == 3200 ? mode3200_ : mode1600_);
}

void Codec2Lib::destroy(void* st) const {
    if (ok_ && st) destroy_(st);
}

void Codec2Lib::decode(void* st, int16_t* out, const uint8_t* bytes8) const {
    if (ok_ && st) decode_(st, reinterpret_cast<short*>(out), bytes8);
}

Codec2Stream::Codec2Stream(int rate) : rate_(rate == 1600 ? 1600 : 3200) {
    st_ = Codec2Lib::instance().create(rate_);
    pcm_.assign(static_cast<size_t>(samples()), 0);
}

Codec2Stream::~Codec2Stream() { Codec2Lib::instance().destroy(st_); }

void Codec2Stream::reset() {
    // Codec 2 keeps its synthesis state (phases, the previous frame's
    // parameters for 1600's interpolation): a new state per transmission
    if (st_) {
        Codec2Lib::instance().destroy(st_);
        st_ = Codec2Lib::instance().create(rate_);
    }
    lim_.reset();
}

int Codec2Stream::decode(const uint8_t* bytes8, float* out) {
    const int n = samples();
    if (!st_) {
        std::fill(out, out + n, 0.0f);
        return -1;
    }
    Codec2Lib::instance().decode(st_, pcm_.data(), bytes8);
    for (int i = 0; i < n; i++) out[i] = static_cast<float>(pcm_[static_cast<size_t>(i)]) * (1.0f / 32768.0f);
    lim_.process(out, n);
    return n;
}

}  // namespace dig

// ---------------------------------------------------------------------------
// TETRA ACELP: the ETSI reference codec programs, user-built (README).
//   us --(690-word blocks)--> cdecoder --(2 x 138 words)--> sdecoder --> PCM
// Both programs take two file names (fopen "rb" / "wb", then sequential
// fread / fwrite). Linux: /dev/stdin and /dev/stdout make them filters.
// Windows has no file name for a process's own standard input / output, so
// the plugin creates a named pipe for each of the four files and relays
// cdecoder's output to sdecoder itself. Their stdio buffering adds ~0.5 s of
// latency.
// ---------------------------------------------------------------------------
namespace dig {

namespace {
// the codec's test-frame format: markers 0x6B21.. every 115 words,
// soft bits +127 = 0 / -127 = 1, 0 = erasure (t4 == nullptr: flush)
void tetra_block(const uint8_t* t4, int16_t block[690]) {
    std::memset(block, 0, 690 * sizeof(int16_t));
    for (int i = 0; i < 6; i++) block[115 * i] = static_cast<int16_t>(0x6B21 + i);
    auto sb = [t4](int i) -> int16_t { return t4 ? (t4[i] ? -127 : 127) : 0; };
    for (int i = 0; i < 114; i++) block[1 + i] = sb(i);
    for (int i = 0; i < 114; i++) block[116 + i] = sb(114 + i);
    for (int i = 0; i < 114; i++) block[231 + i] = sb(228 + i);
    for (int i = 0; i < 90; i++) block[346 + i] = sb(342 + i);
}

// sdecoder's 16-bit samples in carry -> out (an odd last byte stays)
void tetra_pcm(std::vector<uint8_t>& carry, std::vector<float>& out) {
    size_t ns = carry.size() / 2;
    for (size_t i = 0; i < ns; i++) {
        int16_t v;
        std::memcpy(&v, carry.data() + 2 * i, 2);
        out.push_back(v / 32768.0f);
    }
    carry.erase(carry.begin(), carry.begin() + static_cast<long>(ns * 2));
}

bool find_codec(std::string& cdec, std::string& sdec);   // per platform, below
}  // namespace

bool TetraCodec::available() {
    std::string c, s;
    return find_codec(c, s);
}

std::string TetraCodec::status() {
    std::string c, s;
    return find_codec(c, s) ? c + " + " + s : "not installed (see README: Digital voice codecs)";
}

TetraCodec::TetraCodec() = default;
TetraCodec::~TetraCodec() { stop(); }

}  // namespace dig

#ifdef _WIN32
#include <windows.h>
#include <atomic>
#include <chrono>
#include <random>
#include <thread>

#include "utils/process.hpp"   // kproc (kraken_doa_v2/include, linked into libkrakendig.a)

namespace dig {

namespace {
// $KRAKEN_TETRA_CODEC_DIR\{cdecoder,sdecoder}.exe, else tetra-cdecoder.exe /
// tetra-sdecoder.exe in the kraken_doa_v2 folder (the plugins' working
// directory - where libmbe.dll goes too), else on the PATH
bool find_codec(std::string& cdec, std::string& sdec) {
    if (const char* d = std::getenv("KRAKEN_TETRA_CODEC_DIR")) {
        std::string dir = d;
        if (!dir.empty() && dir.back() != '\\' && dir.back() != '/') dir += '\\';
        cdec = dir + "cdecoder.exe";
        sdec = dir + "sdecoder.exe";
        if (kproc::is_executable(cdec) && kproc::is_executable(sdec)) return true;
    }
    std::vector<char> cwd(32768);
    DWORD n = GetCurrentDirectoryA(static_cast<DWORD>(cwd.size()), cwd.data());   // UTF-8 (app.manifest)
    if (n > 0 && n < cwd.size()) {
        std::string dir(cwd.data(), n);
        if (dir.back() != '\\') dir += '\\';
        cdec = dir + "tetra-cdecoder.exe";
        sdec = dir + "tetra-sdecoder.exe";
        if (kproc::is_executable(cdec) && kproc::is_executable(sdec)) return true;
    }
    cdec = kproc::find_in_path("tetra-cdecoder");
    sdec = kproc::find_in_path("tetra-sdecoder");
    return !cdec.empty() && !sdec.empty();
}

int64_t steady_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// One file of a codec program: a named pipe whose server end is ours
// (overlapped) and which the program opens by its name (its fopen). Unique
// name (pid, counter, 64 random bits), one instance, local clients only, and
// the client is checked by its process ID before any data goes through.
struct CodecPipe {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::string name;
    CodecPipe() = default;
    CodecPipe(const CodecPipe&) = delete;
    CodecPipe& operator=(const CodecPipe&) = delete;
    ~CodecPipe() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    bool create(bool we_write) {
        static std::atomic<unsigned> counter{0};
        static std::mt19937_64 rng = [] {
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            uint64_t seed = static_cast<uint64_t>(q.QuadPart) ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32);
            try {
                std::random_device rd;
                seed ^= (static_cast<uint64_t>(rd()) << 32) ^ rd();
            } catch (...) {
            }
            return std::mt19937_64(seed);
        }();
        static std::mutex rng_mu;
        for (int attempt = 0; attempt < 8; attempt++) {
            uint64_t r;
            {
                std::lock_guard<std::mutex> lk(rng_mu);
                r = rng();
            }
            char nm[128];
            std::snprintf(nm, sizeof nm, "\\\\.\\pipe\\krakensdr-tetra-%lu-%u-%016llx",
                          static_cast<unsigned long>(GetCurrentProcessId()), ++counter, static_cast<unsigned long long>(r));
            h = CreateNamedPipeA(nm, (we_write ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) | FILE_FLAG_OVERLAPPED |
                                         FILE_FLAG_FIRST_PIPE_INSTANCE,
                                 PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536,
                                 65536, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                name = nm;
                return true;
            }
            DWORD e = GetLastError();
            if (e != ERROR_ACCESS_DENIED && e != ERROR_PIPE_BUSY) return false;   // else: the name is taken
        }
        return false;
    }
};

// An overlapped operation on h that returned ERROR_IO_PENDING: waits for it,
// or for the stop event, which cancels it. true = done, *n bytes
bool ov_wait(HANDLE h, OVERLAPPED& ov, HANDLE stop, DWORD* n) {
    HANDLE w[2] = {ov.hEvent, stop};
    if (WaitForMultipleObjects(2, w, FALSE, INFINITE) != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, n, TRUE);   // the buffer is ours again
        return false;
    }
    return GetOverlappedResult(h, &ov, n, FALSE) != 0;
}

// Waits until the program with process ID pid has opened the pipe; anything
// else connecting first fails it (the name is unguessable - a backstop)
bool ov_connect(CodecPipe& p, HANDLE ev, HANDLE stop, long pid) {
    OVERLAPPED ov{};
    ov.hEvent = ev;
    ResetEvent(ev);
    DWORD n = 0;
    if (!ConnectNamedPipe(p.h, &ov)) {
        DWORD e = GetLastError();
        if (e == ERROR_IO_PENDING) {
            if (!ov_wait(p.h, ov, stop, &n)) return false;
        } else if (e != ERROR_PIPE_CONNECTED) {
            return false;
        }
    }
    ULONG client = 0;
    return GetNamedPipeClientProcessId(p.h, &client) && static_cast<long>(client) == pid;
}

// true + *n (0 is possible) = read; false = stopped, the program closed its
// end (ERROR_BROKEN_PIPE) or an error
bool ov_read(HANDLE h, HANDLE ev, HANDLE stop, void* p, DWORD len, DWORD* n) {
    OVERLAPPED ov{};
    ov.hEvent = ev;
    ResetEvent(ev);
    if (ReadFile(h, p, len, nullptr, &ov)) return GetOverlappedResult(h, &ov, n, FALSE) != 0;
    return GetLastError() == ERROR_IO_PENDING && ov_wait(h, ov, stop, n);
}

bool ov_write_all(HANDLE h, HANDLE ev, HANDLE stop, const uint8_t* p, size_t len) {
    while (len > 0) {
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len, 1u << 20)), n = 0;
        bool ok = WriteFile(h, p, chunk, nullptr, &ov) ? GetOverlappedResult(h, &ov, &n, FALSE) != 0
                                                       : GetLastError() == ERROR_IO_PENDING && ov_wait(h, ov, stop, &n);
        if (!ok || n == 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

struct Event {
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);   // manual reset
    ~Event() {
        if (h) CloseHandle(h);
    }
};
}  // namespace

// cdecoder c_in c_out, sdecoder s_in s_out. Three threads, each blocked in
// its pipe I/O (overlapped, ended by the stop event): writer (feed_slot's
// blocks -> c_in), relay (c_out -> s_in) and reader (s_out -> pcm), so data
// moves through both programs as on Linux, not only when feed_slot runs
struct TetraCodec::Win {
    Event stop_ev, data_ev;           // data_ev: in has data (set by feed_slot, reset by the writer)
    CodecPipe c_in, c_out, s_in, s_out;
    kproc::Process pc, ps;
    std::thread writer, relay, reader;
    std::mutex mu;                    // in, pcm
    std::vector<uint8_t> in;          // blocks for cdecoder
    std::vector<uint8_t> pcm;         // sdecoder's output not yet taken
    std::atomic<bool> failed{false};  // a program exited / closed a pipe, or an error

    void run_writer() {
        Event ev;
        if (!ov_connect(c_in, ev.h, stop_ev.h, pc.pid())) return fail();
        std::vector<uint8_t> chunk;
        for (;;) {
            {
                std::lock_guard<std::mutex> lk(mu);
                chunk.swap(in);
                if (chunk.empty()) ResetEvent(data_ev.h);
            }
            if (chunk.empty()) {
                HANDLE w[2] = {data_ev.h, stop_ev.h};
                if (WaitForMultipleObjects(2, w, FALSE, INFINITE) != WAIT_OBJECT_0) return;
                continue;
            }
            if (!ov_write_all(c_in.h, ev.h, stop_ev.h, chunk.data(), chunk.size())) return fail();
            chunk.clear();
        }
    }
    void run_relay() {
        Event ev;
        if (!ov_connect(c_out, ev.h, stop_ev.h, pc.pid()) || !ov_connect(s_in, ev.h, stop_ev.h, ps.pid())) return fail();
        std::vector<uint8_t> buf(8192);
        for (;;) {
            DWORD n = 0;
            if (!ov_read(c_out.h, ev.h, stop_ev.h, buf.data(), static_cast<DWORD>(buf.size()), &n)) return fail();
            if (n > 0 && !ov_write_all(s_in.h, ev.h, stop_ev.h, buf.data(), n)) return fail();
        }
    }
    void run_reader() {
        Event ev;
        if (!ov_connect(s_out, ev.h, stop_ev.h, ps.pid())) return fail();
        std::vector<uint8_t> buf(8192);
        for (;;) {
            DWORD n = 0;
            if (!ov_read(s_out.h, ev.h, stop_ev.h, buf.data(), static_cast<DWORD>(buf.size()), &n)) return fail();
            std::lock_guard<std::mutex> lk(mu);
            pcm.insert(pcm.end(), buf.data(), buf.data() + n);
            if (pcm.size() > (1u << 20)) pcm.erase(pcm.begin(), pcm.end() - (1u << 20));   // nobody takes it
        }
    }
    void fail() {
        if (WaitForSingleObject(stop_ev.h, 0) != WAIT_OBJECT_0) failed = true;   // not a stop of ours
    }
    void shutdown() {
        SetEvent(stop_ev.h);
        for (std::thread* t : {&writer, &relay, &reader})
            if (t->joinable()) t->join();
        // the programs are ended (kill + reap) by ~Process, the pipes closed by ~CodecPipe
    }
};

bool TetraCodec::start() {
    if (steady_ms() < retry_ms_) return false;
    std::string cdec, sdec;
    if (!find_codec(cdec, sdec)) return false;
    auto w = std::make_unique<Win>();
    retry_ms_ = steady_ms() + 2000;   // until it is running: no new attempt for every slot
    if (!w->stop_ev.h || !w->data_ev.h || !w->c_in.create(true) || !w->c_out.create(false) || !w->s_in.create(true) ||
        !w->s_out.create(false))
        return false;
    auto spawn = [](kproc::Process& p, const std::string& prog, const std::string& in, const std::string& out) {
        kproc::SpawnOptions o;
        o.argv = {prog, in, out};
        o.in = o.out = o.err = kproc::Stdio::Null;   // they log every frame on stderr
        o.console = kproc::Console::None;
        std::string err;
        return p.spawn(o, &err);
    };
    if (!spawn(w->pc, cdec, w->c_in.name, w->c_out.name) || !spawn(w->ps, sdec, w->s_in.name, w->s_out.name)) {
        w->shutdown();
        return false;
    }
    Win* p = w.get();
    try {
        w->writer = std::thread([p] { p->run_writer(); });
        w->relay = std::thread([p] { p->run_relay(); });
        w->reader = std::thread([p] { p->run_reader(); });
    } catch (...) {
        w->shutdown();
        return false;
    }
    win_ = std::move(w);
    retry_ms_ = 0;
    return true;
}

void TetraCodec::stop() {
    if (win_) {
        win_->shutdown();
        win_.reset();
    }
    pending_.clear();
    carry_.clear();
}

void TetraCodec::feed_slot(const uint8_t* t4, std::vector<float>& out) {
    out.clear();
    if (!win_ && !start()) return;
    kproc::ExitStatus st;
    if (win_->failed || win_->pc.try_wait(&st) || win_->ps.try_wait(&st)) {   // codec died
        stop();
        retry_ms_ = steady_ms() + 2000;
        return;
    }
    int16_t block[690];
    tetra_block(t4, block);
    const uint8_t* b = reinterpret_cast<const uint8_t*>(block);
    {
        std::lock_guard<std::mutex> lk(win_->mu);
        std::vector<uint8_t>& in = win_->in;
        in.insert(in.end(), b, b + sizeof block);
        if (in.size() > 64 * sizeof block) in.erase(in.begin(), in.end() - 64 * sizeof block);
        SetEvent(win_->data_ev.h);
        carry_.insert(carry_.end(), win_->pcm.begin(), win_->pcm.end());
        win_->pcm.clear();
    }
    tetra_pcm(carry_, out);
}

}  // namespace dig

#else  // POSIX
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace dig {

namespace {
// cdecoder / sdecoder locations: $KRAKEN_TETRA_CODEC_DIR/{cdecoder,sdecoder},
// else tetra-cdecoder / tetra-sdecoder on the PATH (README installs those)
bool find_codec(std::string& cdec, std::string& sdec) {
    auto exe = [](const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && (st.st_mode & S_IXUSR); };
    if (const char* d = std::getenv("KRAKEN_TETRA_CODEC_DIR")) {
        cdec = std::string(d) + "/cdecoder";
        sdec = std::string(d) + "/sdecoder";
        if (exe(cdec) && exe(sdec)) return true;
    }
    const char* path = std::getenv("PATH");
    std::string ps = path ? path : "/usr/local/bin:/usr/bin";
    size_t a = 0;
    while (a <= ps.size()) {
        size_t b = ps.find(':', a);
        std::string dir = ps.substr(a, b == std::string::npos ? std::string::npos : b - a);
        if (!dir.empty() && exe(dir + "/tetra-cdecoder") && exe(dir + "/tetra-sdecoder")) {
            cdec = dir + "/tetra-cdecoder";
            sdec = dir + "/tetra-sdecoder";
            return true;
        }
        if (b == std::string::npos) break;
        a = b + 1;
    }
    return false;
}
}  // namespace

bool TetraCodec::start() {
    std::string cdec, sdec;
    if (!find_codec(cdec, sdec)) return false;
    signal(SIGPIPE, SIG_IGN);
    int p1[2], p2[2], p3[2];
    if (pipe2(p1, O_CLOEXEC) || pipe2(p2, O_CLOEXEC) || pipe2(p3, O_CLOEXEC)) return false;
    int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
    auto spawn = [&](const std::string& prog, int in, int out, pid_t* pid) {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, in, 0);
        posix_spawn_file_actions_adddup2(&fa, out, 1);
        posix_spawn_file_actions_adddup2(&fa, devnull, 2);
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
        // nothing of the plugin's own beyond stderr (its protocol pipe to kraken_doa)
        posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
        char* argv[] = {const_cast<char*>(prog.c_str()), const_cast<char*>("/dev/stdin"),
                        const_cast<char*>("/dev/stdout"), nullptr};
        int rc = posix_spawn(pid, prog.c_str(), &fa, nullptr, argv, environ);
        posix_spawn_file_actions_destroy(&fa);
        return rc == 0;
    };
    pid_t pc = -1, ps = -1;
    bool ok = spawn(cdec, p1[0], p2[1], &pc) && spawn(sdec, p2[0], p3[1], &ps);
    close(p1[0]); close(p2[0]); close(p2[1]); close(p3[1]);
    if (devnull >= 0) close(devnull);
    if (!ok) {
        close(p1[1]); close(p3[0]);
        if (pc > 0) { kill(pc, SIGTERM); waitpid(pc, nullptr, 0); }
        return false;
    }
    fcntl(p1[1], F_SETFL, O_NONBLOCK);
    fcntl(p3[0], F_SETFL, O_NONBLOCK);
    to_cdec_ = p1[1];
    from_sdec_ = p3[0];
    pid_c_ = pc;
    pid_s_ = ps;
    return true;
}

void TetraCodec::stop() {
    if (to_cdec_ >= 0) close(to_cdec_);
    if (from_sdec_ >= 0) close(from_sdec_);
    to_cdec_ = from_sdec_ = -1;
    for (int* p : {&pid_c_, &pid_s_}) {
        if (*p > 0) {
            kill(*p, SIGTERM);
            waitpid(*p, nullptr, 0);
            *p = -1;
        }
    }
    pending_.clear();
    carry_.clear();
}

void TetraCodec::feed_slot(const uint8_t* t4, std::vector<float>& out) {
    out.clear();
    if (to_cdec_ < 0 && !start()) return;
    int16_t block[690];
    tetra_block(t4, block);
    const uint8_t* b = reinterpret_cast<const uint8_t*>(block);
    pending_.insert(pending_.end(), b, b + sizeof block);
    if (pending_.size() > 64 * sizeof block) pending_.erase(pending_.begin(), pending_.end() - 64 * sizeof block);
    while (!pending_.empty()) {
        ssize_t w = write(to_cdec_, pending_.data(), pending_.size());
        if (w > 0) { pending_.erase(pending_.begin(), pending_.begin() + w); continue; }
        if (w < 0 && errno == EAGAIN) break;
        stop();   // codec died
        return;
    }
    uint8_t buf[8192];
    for (;;) {
        ssize_t r = read(from_sdec_, buf, sizeof buf);
        if (r <= 0) break;
        carry_.insert(carry_.end(), buf, buf + r);
    }
    tetra_pcm(carry_, out);
}

}  // namespace dig

#endif  // POSIX
