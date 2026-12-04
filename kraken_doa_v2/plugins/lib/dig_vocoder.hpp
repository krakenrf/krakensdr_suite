#pragma once

// Voice codecs of the digital decoders.
//
//  - ImbeDecoder: P25 Phase 1 full-rate IMBE (7200 bit/s with FEC, 4400 voice),
//    built in. A port of the IMBE path of mbelib (ISC licence, see
//    mbe_tables.hpp) with a per-instance random generator.
//  - MbeLib: AMBE (D-STAR, 3600x2400) and AMBE+2 (DMR, 3600x2450; YSF DN from
//    its 49 parameter bits) through a
//    mbelib the USER installed (README "Digital voice codecs"). Loaded at run
//    time with dlopen, so kraken_doa neither ships nor links any AMBE code
//    (Windows: libmbe.dll through dlfcn-win32).
//  - Codec2Lib / Codec2Stream: Codec 2 (M17) through the system's shared
//    libcodec2 (LGPL), loaded at run time.
//  - TetraCodec: TETRA ACELP through the ETSI reference codec programs
//    (cdecoder / sdecoder) the user built (README), run as child processes
//    (Linux: chained through /dev/stdin and /dev/stdout; Windows: a named
//    pipe per file, relayed by the plugin).
//
// All decoders output 8 kHz float audio, nominally +-1. The vocoders run at
// a fixed gain (mbelib's: x7 into 16 bits), so a loud talker's frames exceed
// full scale; ImbeDecoder and AmbeStream pass their output through a
// VoiceLimiter instead of clipping it.

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

namespace dig {

// MBE model parameters (layout identical to mbelib's mbe_parms)
struct MbeParms {
    float w0;
    int L;
    int K;
    int Vl[57];
    float Ml[57];
    float log2Ml[57];
    float PHIl[57];
    float PSIl[57];
    float gamma;
    int un;
    int repeat;
};

// Peak limiter for one voice stream, 160-sample (20 ms) frames. While it is
// idle a frame that stays within +-1 passes unchanged (bit for bit); a frame
// that would exceed full scale sets the gain so that it peaks at -1 dBFS
// (ramped over the leading samples that allow it - up to 4 ms -, else at
// the frame's start), and the gain recovers at 15 dB/s, ramped over each
// frame, never above what keeps the frame at -1 dBFS. Nothing is clipped and
// no sample is delayed. Measured on a real P25 Phase 2 call: 149 of the
// talker's 486 AMBE+2 frames (all error-free) reached +6 to +18 dB over full
// scale - mbelib's own 16-bit output clips the same 5 % of samples.
class VoiceLimiter {
public:
    void reset() { g_ = 1.0f; }
    void process(float* x, int n);
    float gain() const { return g_; }
private:
    float g_ = 1.0f;
};

class ImbeDecoder {
public:
    ImbeDecoder() { reset(); }
    void reset();
    // fr: the 144 frame bits in mbelib's [8][23] layout (P25 deinterleave
    // with iW..iZ). Writes 160 samples (limited, VoiceLimiter). Returns the
    // corrected bit count, or -1 when the frame was unusable (repeat / mute
    // applied).
    int decode(char fr[8][23], float* out160);
private:
    VoiceLimiter lim_;
    void reset_codec();   // the codec state only (also its mute after repeated bad frames)
    MbeParms cur_{}, prev_{}, prev_enh_{};
    std::minstd_rand rng_{12345};
#ifdef DIG_IMBE_TEST_RAND   // bit-exact comparison with mbelib (tests only)
    float rnd() { return static_cast<float>(rand()) / static_cast<float>(RAND_MAX); }
#else
    float rnd() { return std::uniform_real_distribution<float>(0.0f, 1.0f)(rng_); }
#endif
    int decode_params(const char* d);
    void synthesize(float* out, MbeParms& cur, MbeParms& prev);
};

// mbelib loaded at run time (AMBE / AMBE+2). One AmbeStream per voice
// channel (DMR timeslot, D-STAR stream) keeps the codec state.
class MbeLib {
public:
    static MbeLib& instance();
    bool available() const { return ok_; }
    const std::string& status() const { return status_; }   // e.g. "libmbe.so.1 (mbelib 1.3.0)"
    // ambe_fr in mbelib's [4][24] layout; dstar = 3600x2400 (D-STAR), else
    // 3600x2450 (DMR). out: 160 samples at 8 kHz, scaled to +-1 as mbelib's
    // 16-bit output but NOT limited (AmbeStream limits). Returns mbelib's
    // errs2, -1 without mbelib (out untouched).
    int decode(bool dstar, char fr[4][24], void* state, float* out160) const;
    // AMBE+2 3600x2450 from its 49 parameter bits alone, without the 72-bit
    // frame's FEC (YSF V/D mode 2 protects them its own way): mbelib's
    // mbe_processAmbe2450Dataf, optional - false = this mbelib lacks it.
    // errs = bit errors the caller's own FEC saw (mbelib repeats the last
    // frame above 3). Returns errs as mbelib took it, -1 if unavailable.
    // Not limited either.
    bool has_ambe49() const { return ok_ && ambe49_ != nullptr; }
    int decode49(const char d[49], int errs, void* state, float* out160) const;
    void init_state(void* state) const;
    static constexpr size_t STATE_BYTES = 3 * 4096;   // 3 mbe_parms, generously sized
private:
    MbeLib();
    bool ok_ = false;
    std::string status_;
    void (*init_)(void*, void*, void*) = nullptr;
    void (*ambe2450_)(float*, int*, int*, char*, char[4][24], char*, void*, void*, void*, int) = nullptr;
    void (*ambe2400_)(float*, int*, int*, char*, char[4][24], char*, void*, void*, void*, int) = nullptr;
    void (*ambe49_)(float*, int*, int*, char*, char*, void*, void*, void*, int) = nullptr;
};

class AmbeStream {
public:
    explicit AmbeStream(bool dstar);
    ~AmbeStream();
    void reset();
    // MbeLib::decode / decode49 on this stream's state, output limited (VoiceLimiter)
    int decode(char fr[4][24], float* out160);
    int decode49(const char d[49], int errs, float* out160);
private:
    bool dstar_;
    std::vector<uint8_t> state_;
    VoiceLimiter lim_;
};

// Codec 2 (M17 voice: 3200 bit/s, and 1600 bit/s + data) through the
// system's shared libcodec2 (LGPL-2.1), loaded at run time like mbelib:
// nothing of Codec 2 is vendored, linked or copied - not even its header;
// the few functions used are declared here and found with dlsym. Their
// mode numbers are checked by behaviour when the library loads (a 3200
// frame: 64 bits -> 160 samples, a 1600 frame: 64 bits -> 320 samples).
//   KRAKEN_CODEC2_LIB = a full path to the library; "none" / "off" = off.
//   Without it: Linux libcodec2.so.1.2, .so.1.1, .so.1.0, .so.0.9,
//   libcodec2.so; macOS libcodec2.dylib (and Homebrew's); Windows
//   libcodec2.dll (the kraken_doa_v2 folder, the system folders, PATH).
class Codec2Lib {
public:
    static Codec2Lib& instance();
    bool available() const { return ok_; }
    // the library's file name; "not installed (libcodec2)"; "disabled
    // (KRAKEN_CODEC2_LIB=none)"; "<file> lacks the Codec 2 functions" ...
    const std::string& status() const { return status_; }
    // rate 3200 or 1600 (bit/s) -> a decoder state (nullptr: unavailable)
    void* create(int rate) const;
    void destroy(void* st) const;
    // one frame: 8 bytes (64 bits, first bit = MSB of byte 0) -> samples()
    // 16-bit samples at 8 kHz
    void decode(void* st, int16_t* out, const uint8_t* bytes8) const;
private:
    Codec2Lib();
    bool ok_ = false;
    std::string status_;
    int mode3200_ = -1, mode1600_ = -1;
    void* (*create_)(int) = nullptr;
    void (*destroy_)(void*) = nullptr;
    void (*decode_)(void*, short*, const unsigned char*) = nullptr;
    int (*samples_)(void*) = nullptr;
    int (*bits_)(void*) = nullptr;
};

// One Codec 2 voice stream (an M17 transmission) at 3200 or 1600 bit/s:
// 8-byte frames -> 160 (3200) / 320 (1600) samples at 8 kHz, float within
// +-1 through a VoiceLimiter (like AmbeStream). Without the library
// ok() is false and decode() writes silence.
class Codec2Stream {
public:
    explicit Codec2Stream(int rate);
    ~Codec2Stream();
    Codec2Stream(const Codec2Stream&) = delete;
    Codec2Stream& operator=(const Codec2Stream&) = delete;
    bool ok() const { return st_ != nullptr; }
    int rate() const { return rate_; }
    int samples() const { return rate_ == 1600 ? 320 : 160; }
    // the codec's state back to a fresh stream's (a new transmission)
    void reset();
    // one 8-byte frame -> samples() floats; returns samples(), or -1 without
    // the library (out filled with silence)
    int decode(const uint8_t* bytes8, float* out);
private:
    int rate_;
    void* st_ = nullptr;
    VoiceLimiter lim_;
    std::vector<int16_t> pcm_;
};

// TETRA ACELP through the user-built ETSI codec (cdecoder | sdecoder).
class TetraCodec {
public:
    TetraCodec();
    ~TetraCodec();
    static bool available();          // both programs found
    static std::string status();
    // One TCH/S traffic slot: 432 type-4 bits (descrambled), or nullptr for
    // an all-erasure slot (flushes the pipes). Returns the decoded audio
    // that is ready (8 kHz), possibly delayed by the pipes.
    void feed_slot(const uint8_t* type4_432, std::vector<float>& out);
    void stop();
private:
#ifdef _WIN32
    struct Win;                      // the programs, their pipes and relay threads
    std::unique_ptr<Win> win_;
    int64_t retry_ms_ = 0;           // no new start before this (steady ms) after a failure
#else
    int to_cdec_ = -1, from_sdec_ = -1;
    int pid_c_ = -1, pid_s_ = -1;
#endif
    bool start();
    std::vector<uint8_t> pending_;   // blocks not yet accepted by the pipe
    std::vector<uint8_t> carry_;     // odd byte of a PCM sample
};

}  // namespace dig
