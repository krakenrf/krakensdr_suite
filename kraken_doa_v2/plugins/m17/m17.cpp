// M17 receiver, written from the M17 Protocol Specification Part I - Air
// Interface (v2.1.1 and the v3.0.0 draft's TYPE / META; m17_coding.hpp).
//
// 4FSK at 4800 symbols/s, +-800 / +-2400 Hz, RRC 0.5 at both ends: a 63-tap
// channel filter (-6 dB at 5.5 kHz: fewer FM clicks than a wider one, see
// docs/dev/plugin-m17.md) and the FM discriminator, then the RRC (81 taps,
// 10 samples a symbol), correlated at every sample with the two 8-symbol
// sync templates (LSF = -STREAM, PACKET = -BERT). A correlation peak of
// SYNC_THRESHOLD is a candidate: its sync symbols give the symbol timing and
// the levels (least squares: Hz per level, centre = carrier offset; off the
// grid they must be plausible), and the frame is decoded as each kind the
// sign allows in either polarity (an inverted discriminator turns an LSF
// sync into a stream sync) - the frame's own checks decide. Once a frame
// passed, the next one is expected 40 ms (1920 samples) later and is
// decoded there however weak its sync (at the strongest correlation within
// +-3 samples if that is a sync, else at the grid's own timing), with the
// levels of the last good frames when its own sync fit is off; MAX_MISS
// failures in a row end the grid. Where the frame after the last was
// expected, the End of Transmission pattern ends the transmission.
//
// Transmission: an LSF (CRC) opens it with its link setup data; a stream
// joined late collects the six 40-bit LICH chunks (Golay) of a superframe
// until the reassembled LSF passes its CRC - only then are the callsigns,
// the TYPE (voice / data / encryption) and META taken, so a late stream
// plays only once its type is known. The link setup holds only within one
// continuous stream (timing, frame number and LICH counter each advancing
// with the slots elapsed; a frame that breaks them is held as a candidate
// and the next frame decides) and while no LICH chunk contradicts its
// identity (SUSPECT until the next CRC-passing superframe):
// docs/dev/plugin-m17.md "One continuous stream". Voice: Codec 2 through the system's
// libcodec2 (dig::Codec2Stream), only for unencrypted voice streams, only
// while someone listens.

#include "m17.hpp"
#include "dig_fec.hpp"
#include "kraken_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace m17 {

namespace {

constexpr int64_t FRAME = static_cast<int64_t>(FRAME_SYMS) * SPS;   // 1920 samples = 40 ms
constexpr int WIN = 3;                    // the grid's search window, +- samples
constexpr int RRC_SPAN = 4;               // +-4 symbols = 81 taps ("at least 8 symbols")
constexpr float LIMIT_HZ = 7000.0f;       // discriminator clicks limited
constexpr float MIN_SCALE = 100.0f;       // Hz per level unit below which a fit is noise (nominal 800)
// samples between an input sample and its RRC output: the RRC + the 63-tap channel filter
constexpr int LP_TAPS = 63;
constexpr float FRONT_HZ = 5500.0f;        // the channel filter's -6 dB point
constexpr int64_t DELAY = RRC_SPAN * SPS + (LP_TAPS - 1) / 2;
constexpr size_t MAX_JOBS = 64;
// what a frame read at sync end p touches: its 8 sync symbols (the fit, the
// EoT match from the first one) back to p - READ_BACK, its 184 payload
// symbols (the decode, the level refit) up to p + READ_AHEAD
constexpr int64_t READ_BACK = static_cast<int64_t>(SYNC_SYMS - 1) * SPS;
constexpr int64_t READ_AHEAD = static_cast<int64_t>(PAYLOAD_SYMS) * SPS;
// a sync that may start a transmission (Receiver::run_jobs)
constexpr float ACQ_SCALE_MIN = 400.0f, ACQ_SCALE_MAX = 1300.0f;   // Hz a level step (nominal 800)
constexpr float ACQ_CENTER_MAX = 3000.0f;                           // Hz
constexpr float ACQ_RESID_MAX = 0.7f;                               // rms, in level steps

std::string hex(const uint8_t* b, int n) {
    std::string s;
    char t[4];
    for (int i = 0; i < n; i++) {
        snprintf(t, sizeof t, "%02X", b[i]);
        s += t;
    }
    return s;
}

// bytes as text when they are printable (trailing NULs / spaces off), else hex
std::string text_or_hex(const uint8_t* b, int n) {
    while (n > 0 && (b[n - 1] == 0 || b[n - 1] == ' ')) n--;
    bool printable = n > 0;
    for (int i = 0; i < n; i++) printable &= (b[i] >= 0x20 && b[i] < 0x7F) || b[i] >= 0x80 || b[i] == '\n' || b[i] == '\t';
    if (printable) return "\"" + kp::printable(std::string(reinterpret_cast<const char*>(b), static_cast<size_t>(n))) + "\"";
    return n > 0 ? hex(b, n) : std::string("(empty)");
}

// seconds since 2020-01-01T00:00:00Z -> "YYYY-MM-DD hh:mm:ss UTC" (civil
// calendar without gmtime: the same everywhere)
std::string m17_time(uint32_t s) {
    int64_t days = 18262 + s / 86400;   // 2020-01-01 = day 18262 since 1970
    const int64_t sod = s % 86400;
    days += 719468;
    const int64_t era = days / 146097;
    const int64_t doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const int64_t m = mp < 10 ? mp + 3 : mp - 9;
    const int64_t y = yoe + era * 400 + (m <= 2);
    char b[40];
    snprintf(b, sizeof b, "%04lld-%02lld-%02lld %02lld:%02lld:%02lld UTC", static_cast<long long>(y), static_cast<long long>(m),
             static_cast<long long>(d), static_cast<long long>(sod / 3600), static_cast<long long>(sod / 60 % 60),
             static_cast<long long>(sod % 60));
    return b;
}

// Text as sent (the spec: UTF-8) for the page: kp::wire::clean_text (valid
// UTF-8 only - malformed sequences, overlong forms, surrogates, a character
// cut off at the end dropped; no C0 / DEL / C1 controls), and without the
// bidirectional embedding / override / isolate controls (U+202A..U+202E,
// U+2066..U+2069), which would reorder the text around it on the page
std::string shown_text(const std::string& in) {
    const std::string c = kp::wire::clean_text(in, in.size());
    std::string s;
    s.reserve(c.size());
    for (size_t i = 0; i < c.size(); i++) {
        const auto b = [&](size_t k) { return static_cast<unsigned char>(c[i + k]); };
        if (i + 2 < c.size() && b(0) == 0xE2 && ((b(1) == 0x80 && b(2) >= 0xAA && b(2) <= 0xAE) || (b(1) == 0x81 && b(2) >= 0xA6 && b(2) <= 0xA9))) {
            i += 2;
            continue;
        }
        s += c[i];
    }
    return s;
}

}  // namespace

constexpr int Receiver::MAX_ERR[4];
constexpr int Receiver::MAX_ERR_GRID[4];

Receiver::Receiver(kp::Host& h) : host_(h) {
    taps_ = kp::fir_rrc(SPS, RRC_SPAN, 0.5f);
    lp_ = kp::fir_lowpass(LP_TAPS, FRONT_HZ, 48000.0f);
    lph_.assign(2 * lp_.size(), kp::cf(0, 0));
    hist_.assign(2 * taps_.size(), 0.0f);
    for (int tpl = 0; tpl < 2; tpl++) {
        float s[SYNC_SYMS];
        word_symbols(SYNC_WORD[tpl == 0 ? LSF : PACKET], s);
        float m = 0, e = 0;
        for (float v : s) m += v;
        m /= SYNC_SYMS;
        for (float v : s) e += (v - m) * (v - m);
        for (int k = 0; k < SYNC_SYMS; k++) tmpl_[tpl][k] = (s[k] - m) / std::sqrt(e);
    }
    pcm_.assign(320, 0.0f);
    const char* d = std::getenv("KRAKEN_M17_DUMP");
    dump_ = d && *d && *d != '0';
    host_.table_columns({"Source", "Destination", "Mode", "Text / data"});
    t0_ = host_.time();
}

void Receiver::reset() {
    std::fill(lph_.begin(), lph_.end(), kp::cf(0, 0));
    lpos_ = 0;
    lprev_ = kp::cf(1, 0);
    std::fill(hist_.begin(), hist_.end(), 0.0f);
    hpos_ = 0;
    buf_ = dig::SampleBuf();
    pk_ = Peak();
    jobs_.clear();
    std::memset(cring_, 0, sizeof cring_);
    expect_ = -1;
    cand_ = Cand();
    misses_ = 0;
    last_sync_ = -1;
    expect_kind_ = STREAM;
    pol_ = 1.0f;
    trk_scale_ = trk_center_ = 0;
    // the host resets its own talker state together with ours
    tx_ = Tx();
    talker_id_.clear();
    c2_.reset();
    facts_.clear();
    t0_ = host_.time();
}

void Receiver::fact(const std::string& k, const std::string& v) {
    auto it = facts_.find(k);
    if (it != facts_.end() && it->second == v) return;
    if (it == facts_.end() && v.empty()) return;
    facts_[k] = v;
    host_.fact(k, v);
}

// every event, with the dump also before the host's dedup (which runs on
// the host's clock: block-granular offline, wall time live)
void Receiver::event(const std::string& text, double dedup_s) {
    if (dump_) fprintf(stderr, "M17-EVENT dedup=%g %s\n", dedup_s, text.c_str());
    host_.event(text, dedup_s);
}

// --- sync search ----------------------------------------------------------------
void Receiver::correlate() {
    const int64_t last = buf_.end() - 1;
    const int64_t first = last - static_cast<int64_t>(SYNC_SYMS - 1) * SPS;
    if (first < buf_.begin()) return;
    float w[SYNC_SYMS], m = 0;
    for (int k = 0; k < SYNC_SYMS; k++) {
        w[k] = buf_.at(first + k * SPS);
        m += w[k];
    }
    m /= SYNC_SYMS;
    float e = 0, c[2] = {0, 0};
    for (int k = 0; k < SYNC_SYMS; k++) {
        const float v = w[k] - m;
        e += v * v;
        c[0] += tmpl_[0][k] * v;
        c[1] += tmpl_[1][k] * v;
    }
    if (e > 1e-3f) {
        const float inv = 1.0f / std::sqrt(e);
        c[0] *= inv;
        c[1] *= inv;
    } else {
        c[0] = c[1] = 0;
    }
    cring_[0][last & 31] = c[0];
    cring_[1][last & 31] = c[1];
    const int tpl = std::fabs(c[1]) > std::fabs(c[0]) ? 1 : 0;
    const float best = c[tpl];
    if (pk_.active) {
        pk_.age++;
        if (std::fabs(best) > std::fabs(pk_.best)) {
            pk_.best = best;
            pk_.idx = last;
            pk_.tpl = tpl;
        }
        if (pk_.age >= SPS) {   // a peak window of one symbol
            pk_.active = false;
            add_job(pk_.idx, pk_.tpl, pk_.best > 0 ? 1.0f : -1.0f);
        }
    } else if (std::fabs(best) >= SYNC_THRESHOLD) {
        pk_ = Peak{true, best, last, tpl, 0};
    }
}

void Receiver::add_job(int64_t idx, int tpl, float sign) {
    for (const auto& j : jobs_)
        if (std::llabs(j.sync_end - idx) <= WIN + 2) return;
    if (last_sync_ >= 0 && std::llabs(idx - last_sync_) <= WIN + 2) return;
    if (jobs_.size() >= MAX_JOBS) return;
    jobs_.push_back({idx, tpl, sign, false});
}

// The next frame on the 40 ms grid, however weak its sync: at the strongest
// correlation of the expected sync within +-WIN samples when that is a
// sync (SYNC_THRESHOLD), else where the grid puts it (a damaged sync's best
// match is anywhere in the window)
void Receiver::tracked_job() {
    if (trk_scale_ == 0) return;
    for (const auto& j : jobs_)
        if (std::llabs(j.sync_end - expect_) <= WIN + 2) return;
    const int tpl = (expect_kind_ == LSF || expect_kind_ == STREAM) ? 0 : 1;
    const float sign = (expect_kind_ == LSF || expect_kind_ == PACKET) ? pol_ : -pol_;
    int64_t best = expect_;
    float bc = -2.0f;
    for (int64_t k = expect_ - WIN; k <= expect_ + WIN; k++) {
        const float c = sign * cring_[tpl][k & 31];
        if (c > bc) {
            bc = c;
            best = k;
        }
    }
    if (bc < SYNC_THRESHOLD) best = expect_;
    if (jobs_.size() < MAX_JOBS) jobs_.push_back({best, tpl, sign, true});
}

// least squares fit of the sync symbols: y = scale * pol * s + center
// THE one test of whether a frame at sync end p can be read: every sample
// fit(), check_eot(), try_frame() and its level refit read lies in
// [p - READ_BACK, p + READ_AHEAD], and all of it must be in the buffer.
// run_jobs() waits until this holds for every position a job may read
// (its own and, near the grid, expect_ +- 2); the readers check it again.
bool Receiver::readable(int64_t p) const {
    return p - READ_BACK >= buf_.begin() && p + READ_AHEAD < buf_.end();
}

bool Receiver::fit(int64_t sync_end, int kind, float pol, float* scale, float* center, float* resid) const {
    const int64_t f0 = sync_end - READ_BACK;
    if (!readable(sync_end)) return false;
    float s[SYNC_SYMS];
    word_symbols(SYNC_WORD[kind], s);
    float sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (int k = 0; k < SYNC_SYMS; k++) {
        const float y = buf_.at(f0 + k * SPS), x = pol * s[k];
        sx += x;
        sy += y;
        sxx += x * x;
        sxy += x * y;
    }
    const float den = SYNC_SYMS * sxx - sx * sx;
    if (std::fabs(den) < 1e-6f) return false;
    *scale = (SYNC_SYMS * sxy - sx * sy) / den;
    *center = (sy - *scale * sx) / SYNC_SYMS;
    if (*scale < MIN_SCALE) return false;
    if (resid) {
        float e = 0;
        for (int k = 0; k < SYNC_SYMS; k++) {
            const float r = buf_.at(f0 + k * SPS) - (*scale * pol * s[k] + *center);
            e += r * r;
        }
        *resid = std::sqrt(e / SYNC_SYMS) / *scale;
    }
    return true;
}

// The End of Transmission pattern where the next frame was expected: 24
// symbols (from the frame's first) sliced to the 4 levels, at least 22 equal
// to 0x555D repeated (a carrier sitting at +3 matches only 21 of them)
bool Receiver::check_eot(int64_t sync_end) {
    if (trk_scale_ == 0 || !readable(sync_end)) return false;
    const int64_t f0 = sync_end - READ_BACK;
    float p[8];
    word_symbols(EOT_WORD, p);
    int match = 0;
    for (int k = 0; k < 24; k++) {
        const float v = pol_ * (buf_.at(f0 + k * SPS) - trk_center_) / trk_scale_;
        const float sl = v >= 2 ? 3.0f : v >= 0 ? 1.0f : v >= -2 ? -1.0f : -3.0f;
        match += sl == p[k % 8];
    }
    return match >= 22;
}

void Receiver::run_jobs() {
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        // a job near the grid may also read the grid's own timing (expect_,
        // expect_ +- 2 for the EoT): it waits until all of them are readable
        int64_t lo = it->sync_end, hi = it->sync_end;
        if (expect_ >= 0 && std::llabs(it->sync_end - expect_) <= WIN + 2) {
            lo = std::min(lo, expect_ - 2);
            hi = std::max(hi, expect_ + 2);
        }
        if (!readable(hi)) {
            ++it;
            continue;
        }
        if (!readable(lo)) {   // gone (only before the first samples): nothing to read, ever
            it = jobs_.erase(it);
            continue;
        }
        const Job j = *it;
        it = jobs_.erase(it);
        if (last_sync_ >= 0 && std::llabs(j.sync_end - last_sync_) <= WIN + 2) continue;   // decoded already
        const bool near = expect_ >= 0 && std::llabs(j.sync_end - expect_) <= WIN + 2;
        // the kinds this sync can be: [kind, polarity]
        struct Cand { int kind; float pol; };
        Cand c[3];
        int nc = 0;
        auto add = [&](int kind, float pol) {
            for (int i = 0; i < nc; i++)
                if (c[i].kind == kind && c[i].pol == pol) return;
            c[nc++] = {kind, pol};
        };
        if (near) add(expect_kind_, pol_);
        if (!j.tracked) {
            const int up = j.tpl == 0 ? (j.sign > 0 ? LSF : STREAM) : (j.sign > 0 ? PACKET : BERT);
            const int down = up ^ 1;   // LSF <-> STREAM, PACKET <-> BERT
            if (pol_ < 0) {
                add(down, -1.0f);
                add(up, 1.0f);
            } else {
                add(up, 1.0f);
                add(down, -1.0f);
            }
        }
        // while the grid is locked (its last frame passed), a sync elsewhere
        // is the payload looking like one: not tried
        if (!near && expect_ >= 0 && misses_ == 0) continue;
        bool ok = false;
        for (int i = 0; i < nc && !ok; i++) {
            const bool grid = near && c[i].kind == expect_kind_ && c[i].pol == pol_;
            if (!grid && MAX_ERR[c[i].kind] < 0) continue;   // packet frames: only on a packet LSF's grid
            float scale = 0, center = 0, resid = 0;
            const bool f = fit(j.sync_end, c[i].kind, c[i].pol, &scale, &center, &resid);
            // a new signal: its sync must look like one (levels near the
            // nominal 800 Hz a step, carrier within +-3 kHz, the 8 symbols on
            // their levels) - noise and other modulations' data seldom do
            const bool plausible = f && scale >= ACQ_SCALE_MIN && scale <= ACQ_SCALE_MAX && std::fabs(center) <= ACQ_CENTER_MAX &&
                                   resid <= ACQ_RESID_MAX;
            if (dump_ && f && !grid && !plausible)
                fprintf(stderr, "M17-ACQ t=%.4f kind=%s pol=%+d scale=%.0f center=%.0f resid=%.2f rejected\n",
                        static_cast<double>(j.sync_end) / 48000.0, kind_name(c[i].kind), c[i].pol > 0 ? 1 : -1, scale, center, resid);
            if (f && (grid || plausible)) ok = try_frame(j.sync_end, c[i].kind, c[i].pol, scale, center, grid);
            // on the grid: the levels of the last good frames when this sync's own are off
            if (!ok && grid && trk_scale_ != 0 &&
                (!f || scale / trk_scale_ < 0.6f || scale / trk_scale_ > 1.6f || std::fabs(center - trk_center_) > 0.5f * trk_scale_))
                ok = try_frame(j.sync_end, c[i].kind, c[i].pol, trk_scale_, trk_center_, grid);
        }
        // a sync too damaged to place the frame: the grid's own timing
        if (!ok && near && j.sync_end != expect_ && trk_scale_ != 0)
            ok = try_frame(expect_, expect_kind_, pol_, trk_scale_, trk_center_, true);
        if (!ok && near) {
            // the End of Transmission pattern: at the grid's own timing (the
            // sync search's best match of a frame sync in it may be off)
            if (check_eot(expect_) || check_eot(expect_ - 2) || check_eot(expect_ + 2)) {
                if (dump_) fprintf(stderr, "M17-EOT t=%.4f\n", static_cast<double>(expect_) / 48000.0);
                frame_a_ = expect_ - static_cast<int64_t>((SYNC_SYMS - 1) * SPS + SPS / 2) - DELAY;
                end_tx("end of transmission");
                cand_.active = false;
                expect_ = -1;
            } else if (++misses_ >= MAX_MISS) {
                expect_ = -1;
            } else {
                expect_ += FRAME;
            }
        }
    }
}

bool Receiver::try_frame(int64_t sync_end, int kind, float pol, float scale, float center, bool grid) {
    if (!readable(sync_end)) return false;   // run_jobs() waits for this: never taken
    const int max_err = grid ? MAX_ERR_GRID[kind] : MAX_ERR[kind];
    float soft[PAYLOAD_BITS], t3[PAYLOAD_BITS];
    const float inv = 1.0f / scale;
    for (int j = 0; j < PAYLOAD_SYMS; j++) {
        const float v = pol * (buf_.at(sync_end + static_cast<int64_t>(j + 1) * SPS) - center) * inv;
        soft[2 * j] = v;                       // MSB: + -> 0
        soft[2 * j + 1] = 2.0f - std::fabs(v); // LSB: inner -> 0, outer -> 1
    }
    payload_to_type3(soft, t3);
    uint8_t bits[LSF_BITS];
    uint8_t lich[48] = {0};
    int err = 0, chk = 0;
    bool ok = false;
    switch (kind) {
        case LSF: {
            err = conv_decode(t3, PAYLOAD_BITS, LSF_BITS, Punct::P1, bits);
            uint8_t b[30];
            dig::pack_bits(bits, LSF_BITS, b);
            chk = crc16(b, 30);
            ok = err <= max_err && chk == 0;
            break;
        }
        case STREAM: {
            uint8_t h[96];
            for (int i = 0; i < 96; i++) h[i] = t3[i] < 0;
            chk = lich_decode(h, lich);
            err = conv_decode(t3 + 96, PAYLOAD_BITS - 96, STREAM_BITS, Punct::P2, bits);
            const int cnt = static_cast<int>(dig::bits_to_u32(lich + 40, 3));
            ok = chk >= 0 && chk <= LICH_MAX_ERR && err <= max_err && cnt <= 5;
            // a frame taken only at the grid's grade must continue the stream
            // (or the candidate): frame number, counter and timing. At the
            // search grade it is taken whatever it continues - on_stream()
            // decides whose it is
            if (ok && err > MAX_ERR[STREAM]) {
                SFrame f;
                f.sync = sync_end;
                f.fn = static_cast<int>(dig::bits_to_u32(bits, 16));
                f.cnt = cnt;
                ok = stream_continues(f);
            }
            break;
        }
        case PACKET: {
            err = conv_decode(t3, PAYLOAD_BITS, PACKET_BITS, Punct::P3, bits);
            const int cnt = static_cast<int>(dig::bits_to_u32(bits + 201, 5));
            chk = bits[200] ? cnt : 0;
            ok = max_err >= 0 && err <= max_err && (!bits[200] || (cnt >= 1 && cnt <= 25));
            break;
        }
        default: {
            err = conv_decode(t3, PAYLOAD_BITS, BERT_BITS, Punct::P2, bits);
            // a PRBS9 continues itself: b[n] = b[n-9] ^ b[n-5]
            for (int n = 9; n < BERT_BITS; n++) chk += bits[n] != (bits[n - 9] ^ bits[n - 5]);
            ok = err <= max_err && chk <= BERT_MAX_CHK;
            break;
        }
    }
    if (dump_)
        fprintf(stderr, "M17-TRY t=%.4f kind=%s pol=%+d grid=%d scale=%.0f center=%.0f err=%d chk=%d ok=%d\n",
                static_cast<double>(sync_end) / 48000.0, kind_name(kind), pol > 0 ? 1 : -1, grid ? 1 : 0, scale, center, err, chk,
                ok ? 1 : 0);
    if (!ok) return false;

    // this frame's samples (its first sync symbol is centred SYNC_SYMS - 1
    // symbols before the sync end), back to the input's sample count
    frame_a_ = sync_end - static_cast<int64_t>((SYNC_SYMS - 1) * SPS + SPS / 2) - DELAY;
    frame_b_ = frame_a_ + FRAME;
    // levels from the frame's payload as it was sent (the decoded bits
    // encoded again; the sync is left out - on the grid it may be damaged):
    // least squares over its 184 symbols, smoothed over the frames
    {
        uint8_t pay[PAYLOAD_BITS];
        encode_payload(kind, bits, lich, pay);
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (int j = 0; j < PAYLOAD_SYMS; j++) {
            const double x = pol * symbol((pay[2 * j] << 1) | pay[2 * j + 1]);
            const double y = buf_.at(sync_end + static_cast<int64_t>(j + 1) * SPS);
            sx += x;
            sy += y;
            sxx += x * x;
            sxy += x * y;
        }
        const double den = PAYLOAD_SYMS * sxx - sx * sx;
        if (den > 1e-6) {
            const float a = static_cast<float>((PAYLOAD_SYMS * sxy - sx * sy) / den);
            const float b = static_cast<float>((sy - a * sx) / PAYLOAD_SYMS);
            if (a >= MIN_SCALE) {
                if (trk_scale_ == 0 || std::fabs(a / trk_scale_ - 1) > 0.5f) {
                    trk_scale_ = a;
                    trk_center_ = b;
                } else {
                    trk_scale_ = 0.5f * (trk_scale_ + a);
                    trk_center_ = 0.5f * (trk_center_ + b);
                }
            }
        }
    }
    last_sync_ = sync_end;
    expect_ = sync_end + FRAME;
    misses_ = 0;
    pol_ = pol;
    host_.valid(t(frame_a_), t(frame_b_));
    host_.freq_error(trk_center_);
    switch (kind) {
        case LSF: on_lsf(bits); break;
        case STREAM:
            expect_kind_ = STREAM;
            on_stream(lich, bits);
            break;
        case PACKET: expect_kind_ = PACKET; on_packet(bits); break;
        default: expect_kind_ = BERT; on_bert(bits); break;
    }
    return true;
}

// Channel filter + FM discriminator: a 63-tap low-pass (FRONT_HZ at -6 dB)
// on the complex input, then the phase step between samples in Hz
void Receiver::front(const kp::cf* x, size_t n) {
    const size_t nt = lp_.size();
    disc_.resize(n);
    const float k = static_cast<float>(48000.0 / (2.0 * M_PI));
    for (size_t i = 0; i < n; i++) {
        // history twice over: the newest nt samples are contiguous from lpos_
        lph_[lpos_] = lph_[lpos_ + nt] = x[i];
        lpos_ = lpos_ == 0 ? nt - 1 : lpos_ - 1;
        const kp::cf* h = &lph_[lpos_ + 1];
        float re = 0, im = 0;
        for (size_t j = 0; j < nt; j++) {
            re += lp_[j] * h[j].real();
            im += lp_[j] * h[j].imag();
        }
        const kp::cf y(re, im);
        disc_[i] = std::arg(y * std::conj(lprev_)) * k;
        lprev_ = y;
    }
}

void Receiver::process(const kp::cf* x, size_t n) {
    front(x, n);
    const auto& d = disc_;
    const size_t nt = taps_.size();
    for (size_t i = 0; i < n; i++) {
        // history twice over, newest first from hpos_ (the RRC is symmetric)
        hist_[hpos_] = hist_[hpos_ + nt] = std::clamp(d[i], -LIMIT_HZ, LIMIT_HZ);
        const float* h = &hist_[hpos_];
        float acc = 0;
        for (size_t k = 0; k < nt; k++) acc += taps_[k] * h[k];
        hpos_ = hpos_ == 0 ? nt - 1 : hpos_ - 1;
        buf_.push(acc);
        correlate();
        if (expect_ >= 0 && buf_.end() - 1 == expect_ + WIN + SPS + 1) tracked_job();
        if (!jobs_.empty()) run_jobs();
        // the 1 s rule when nothing comes, at every sample: judged at a
        // horizon no frame still to be decoded can start before (a frame's
        // own start decides it otherwise, gap_end()) - so neither the result
        // nor its order depends on where the host's blocks end
        if (tx_.active || cand_.active) {
            int64_t horizon = buf_.end() - DELAY - READ_AHEAD - READ_BACK - 2 * FRAME;
            for (const auto& j : jobs_) horizon = std::min(horizon, j.sync_end - READ_BACK - FRAME - DELAY);
            if (expect_ >= 0) horizon = std::min(horizon, expect_ - READ_BACK - FRAME - DELAY);
            tick(horizon);
        }
    }
    int64_t keep = buf_.end() - 2 * FRAME;
    for (const auto& j : jobs_) keep = std::min(keep, j.sync_end - 25 * SPS);
    if (expect_ >= 0) keep = std::min(keep, expect_ - 25 * SPS);
    if (keep > buf_.begin() + 8192) buf_.trim_before(keep);
}

// --- transmissions ----------------------------------------------------------------
std::string Receiver::who() const {
    if (!tx_.desc.empty()) return tx_.desc;
    return "M17";
}

void Receiver::begin_tx(int kind, bool from_lsf, int64_t a, int64_t b) {
    if (tx_.active) end_tx(kind == tx_.kind ? "a new transmission" : "another mode");
    tx_ = Tx();
    tx_.active = true;
    tx_.kind = kind;
    tx_.start = tx_.span_start = a;
    tx_.last_end = tx_.last_b = b;
    tx_.from_lsf = from_lsf;
    c2_.reset();
    for (const char* k : {"Source", "Destination", "Mode", "Encryption", "CAN", "TYPE", "Signed", "Text", "Position", "Originator",
                          "Reflector", "Stream data", "Signature", "Frames"})
        fact(k, "");
}

void Receiver::end_tx(const char* why) {
    if (!tx_.active) return;
    std::string e;
    if (tx_.kind == STREAM) {
        if (tx_.announced) {
            e = "Call ended: " + tx_.desc + " (" + std::to_string(tx_.frames) + " frames";
            if (tx_.lost) e += ", " + std::to_string(tx_.lost) + " lost";
            e += std::string(why && *why ? ", " + std::string(why) : "") + ")";
        } else if (tx_.frames >= 6) {
            e = "Stream ended, link setup not received (" + std::to_string(tx_.frames) + " frames" +
                std::string(why && *why ? ", " + std::string(why) : "") + ")";
        }
        if (tx_.data_bytes > 0)
            event("Stream data from " + who() + ": " + std::to_string(tx_.data_bytes) + " bytes", 1.0);
    } else if (tx_.kind == PACKET) {
        if (!tx_.pkt.empty()) e = "Packet from " + who() + " incomplete (" + std::to_string(tx_.pkt.size()) + " bytes)";
    } else if (tx_.kind == BERT && tx_.bert_bits > 0) {
        char b[160];
        snprintf(b, sizeof b, "BERT ended: %lld bits, %lld errors (BER %.2e)", static_cast<long long>(tx_.bert_bits),
                 static_cast<long long>(tx_.bert_errs), static_cast<double>(tx_.bert_errs) / static_cast<double>(tx_.bert_bits));
        e = b;
    }
    if (!e.empty()) event(e, 1.0);
    if (!talker_id_.empty()) {
        // the span ends with the last frame credited to it (before a
        // suspect frame: SUSPECT freezes it)
        host_.talker_end(t(tx_.last_end));
        if (dump_) fprintf(stderr, "M17-SPANEND id=%s b=%lld\n", talker_id_.c_str(), static_cast<long long>(tx_.last_end));
    }
    talker_id_.clear();
    fact("Current call", "");
    host_.voice_state("");
    tx_.active = false;
}

void Receiver::tick(int64_t now) {
    gap_end(now);
}

// More than GAP (1 s) after the last frame: the transmission is over and a
// held candidate forgotten - judged in stream time at the frame being
// handled (or at tick()'s horizon), before anything else is done with it
void Receiver::gap_end(int64_t a) {
    if (tx_.active && a - tx_.last_b > GAP) end_tx("signal lost");
    if (cand_.active && a - cand_.f.b > GAP) cand_.active = false;
}

// a frame credited to the transmission's source: the talker's span grows
void Receiver::talker_frame(int64_t b) {
    tx_.last_end = std::max(tx_.last_end, b);
    tx_.last_b = std::max(tx_.last_b, b);
    if (!tx_.src_call) return;
    talker_id_ = tx_.src;
    kp::Talker tk;
    tk.id = tx_.src;
    std::string label = "→ " + tx_.dst;
    if (!tx_.type.valid) label += " · unknown type";
    else if (tx_.type.content == Content::VOICE_3200 || tx_.type.content == Content::VOICE_1600_DATA) label += " · voice";
    else if (tx_.type.content == Content::PACKET) label += " · packet";
    else if (tx_.type.content == Content::DATA) label += " · data";
    if (tx_.type.enc != Enc::NONE) label += " · encrypted";
    if (!tx_.orig.empty()) label += " · from " + tx_.orig;
    if (label.size() > 64) label.resize(64);
    tk.label = label;
    tk.start_s = t(tx_.span_start);
    tk.end_s = t(b);
    host_.talker(tk);
    if (dump_)
        fprintf(stderr, "M17-SPAN id=%s a=%lld b=%lld\n", tk.id.c_str(), static_cast<long long>(tx_.span_start), static_cast<long long>(b));
}

void Receiver::lsd_facts() {
    const TypeInfo& ty = tx_.type;
    fact("Source", tx_.src);
    fact("Destination", tx_.dst);
    fact("Mode", type_name(ty));
    fact("Encryption", enc_name(ty));
    fact("CAN", std::to_string(ty.can));
    char b[64];
    snprintf(b, sizeof b, "%04X (%s%s)", ty.raw, ty.version == 3 ? "v3.0 draft layout" : "v2 layout", ty.valid ? "" : ", not valid");
    fact("TYPE", b);
    fact("Signed", ty.is_signed ? "yes" : "");
}

void Receiver::announce() {
    if (tx_.announced || !tx_.have_lsd) return;
    tx_.announced = true;
    tx_.desc = tx_.src + " → " + tx_.dst;
    std::string e = tx_.desc + ", " + type_name(tx_.type);
    if (tx_.type.enc != Enc::NONE) e += ", encrypted (" + enc_name(tx_.type) + ")";
    if (tx_.type.is_signed) e += ", signed";
    e += ", CAN " + std::to_string(tx_.type.can);
    if (!tx_.from_lsf) e += " (joined late)";
    if (tx_.kind == STREAM) event("Call: " + e, 1.0);
    fact("Current call", e);
    if (tx_.src_call)
        host_.table_row(tx_.src, {tx_.src, tx_.dst, type_name(tx_.type) + (tx_.type.enc != Enc::NONE ? " (encrypted)" : ""), ""});
}

// An address as shown and as a talker id: leading spaces are characters of
// the address (" AB" is 40 x "AB", another station), shown as '_' - not in
// the M17 alphabet, so two addresses never share an id
static std::string addr_shown(const uint8_t* six, AddrKind* kind) {
    std::string s = addr_decode(addr_from_bytes(six), kind);
    for (char& ch : s) {
        if (ch != ' ') break;
        ch = '_';
    }
    return s;
}

void Receiver::apply_lsd(const uint8_t* lsd, bool from_lsf) {
    std::memcpy(tx_.lsd, lsd, 30);
    tx_.have_lsd = true;
    tx_.type = parse_type(static_cast<uint16_t>((lsd[12] << 8) | lsd[13]));
    AddrKind sk, dk;
    tx_.dst = addr_shown(lsd, &dk);
    tx_.src = addr_shown(lsd + 6, &sk);
    // a source that is a callsign names the transmitter (the spec: "always
    // the callsign of the station transmitting"); the reserved / broadcast /
    // extended values name nobody: no talker, no map point, no table row
    tx_.src_call = sk == AddrKind::CALLSIGN && !tx_.src.empty();
    if (!from_lsf && !tx_.from_lsf && dump_) fprintf(stderr, "M17-LATE t=%.4f src=%s\n", t(frame_a_), tx_.src.c_str());
    lsd_facts();
    announce();
    meta(lsd + 14, tx_.type.meta);
    if (host_.raw_wanted()) host_.raw(std::string(from_lsf ? "LSF " : "LICH-LSF ") + hex(lsd, 30));
}

void Receiver::on_lsf(const uint8_t* bits) {
    uint8_t b[30];
    dig::pack_bits(bits, LSF_BITS, b);
    const TypeInfo ty = parse_type(static_cast<uint16_t>((b[12] << 8) | b[13]));
    // an LSF (CRC) always starts a transmission
    gap_end(frame_a_);
    if (dump_) fprintf(stderr, "M17-FRAME kind=LSF a=%lld b=%lld\n", static_cast<long long>(frame_a_), static_cast<long long>(frame_b_));
    cand_.active = false;
    begin_tx(ty.stream() ? STREAM : PACKET, true, frame_a_, frame_b_);
    expect_kind_ = ty.stream() ? STREAM : PACKET;
    // its first stream frame follows one slot later with frame number 0 and
    // LICH counter 0 (the spec): slot k after the LSF expects number k - 1
    // and counter (k - 1) mod 6 - as if the LSF were frame 7FFF, counter 5.
    // A transmitter that starts elsewhere goes the candidate way (a new
    // transmission named from its LICH)
    tx_.ref_sync = last_sync_;
    tx_.ref_fn = 0x7FFF;
    tx_.ref_cnt = 5;
    tx_.frames++;
    apply_lsd(b, true);
    talker_frame(frame_b_);
}

// --- one continuous stream (docs/dev/plugin-m17.md "One continuous stream") ------------
int Receiver::slots(int64_t ref_sync, int ref_fn, int ref_cnt, bool signed_ok, const SFrame& f) const {
    if (ref_sync < 0) return 0;
    const int64_t d = f.sync - ref_sync;
    if (d <= FRAME / 2) return 0;
    const int64_t k = (d + FRAME / 2) / FRAME;
    // (a) on the grid: +-5 samples of sync timing, +k/4 for +-100 ppm of clock
    if (k > MAX_SLOTS || std::llabs(d - k * FRAME) > 5 + k / 4) return 0;
    // (c) the LICH counter. Every reference sets all three together (an
    // LSF's too: as frame 7FFF, counter 5), so none is ever skipped; an unset
    // reference (ref_sync -1) matches nothing, above
    if (f.cnt != static_cast<int>((ref_cnt + k) % 6)) return 0;
    // (b) the frame number (15 bits; a trusted signed stream jumps to its Authentication Frame)
    const int fn15 = f.fn & 0x7FFF;
    if (fn15 != static_cast<int>((ref_fn + k) & 0x7FFF) && !(signed_ok && fn15 == 0x7FFB)) return 0;
    return static_cast<int>(k);
}

bool Receiver::stream_continues(const SFrame& f) const {
    if (tx_.active && tx_.kind == STREAM && slots(tx_.ref_sync, tx_.ref_fn, tx_.ref_cnt, tx_.have_lsd && tx_.type.is_signed, f)) return true;
    return cand_.active && slots(cand_.f.sync, cand_.f.fn & 0x7FFF, cand_.f.cnt, false, f);
}

void Receiver::on_stream(const uint8_t* lich, const uint8_t* bits) {
    SFrame f;
    f.sync = last_sync_;
    f.a = frame_a_;
    f.b = frame_b_;
    f.cnt = static_cast<int>(dig::bits_to_u32(lich + 40, 3));
    f.fn = static_cast<int>(dig::bits_to_u32(bits, 16));
    dig::pack_bits(lich, 40, f.chunk);
    dig::pack_bits(bits + 16, 128, f.pay);
    gap_end(f.a);
    const bool live = tx_.active && tx_.kind == STREAM;
    const int kl = live ? slots(tx_.ref_sync, tx_.ref_fn, tx_.ref_cnt, tx_.have_lsd && tx_.type.is_signed, f) : 0;
    if (kl) {
        // the stream goes on (a candidate since was a bad frame: dropped)
        cand_.active = false;
        stream_frame(f, kl);
        return;
    }
    const int kc = cand_.active ? slots(cand_.f.sync, cand_.f.fn & 0x7FFF, cand_.f.cnt, false, f) : 0;
    if (kc) {
        // the break is confirmed: the stream before ends at its last good
        // frame, a new transmission (link setup unknown) starts AT the candidate
        const SFrame c = cand_.f;
        cand_.active = false;
        if (live) end_tx("another transmission");
        if (dump_) fprintf(stderr, "M17-BREAK a=%lld\n", static_cast<long long>(c.a));
        begin_tx(STREAM, false, c.a, c.b);
        stream_frame(c, 0);
        stream_frame(f, kc);
        return;
    }
    if (!live && !cand_.active) {
        // nothing before it: a transmission joined late
        begin_tx(STREAM, false, f.a, f.b);
        stream_frame(f, 0);
        return;
    }
    // it continues neither: not played, not credited - held as the possible
    // first frame of a new transmission, decided by the next stream frame.
    // Two in a row that continue nothing: the stream before ends at its last
    // good frame
    if (live && cand_.active) end_tx("signal lost");
    cand_.active = true;
    cand_.f = f;
    if (dump_)
        fprintf(stderr, "M17-SF a=%lld fn=%d cnt=%d k=0 disp=cand src=-\n", static_cast<long long>(f.a), f.fn, f.cnt);
}

// a frame of the transmission's own continuous stream, k slots after the
// last (0 = its first)
void Receiver::stream_frame(const SFrame& f, int k) {
    if (!tx_.active || tx_.kind != STREAM) {
        begin_tx(STREAM, false, f.a, f.b);
        k = 0;
    }
    if (k > 1) tx_.lost += k - 1;
    tx_.ref_sync = f.sync;
    tx_.ref_fn = f.fn & 0x7FFF;
    tx_.ref_cnt = f.cnt;
    tx_.last_b = f.b;
    tx_.frames++;
    const int cnt = f.cnt;
    bool confirm = false;
    // every identity chunk against the trusted link setup's: one that
    // differs makes the stream SUSPECT - no voice from this frame on, the
    // span frozen before it - until the next superframe that passes the CRC
    // settles it (below)
    if (tx_.have_lsd && cnt <= 2 && !tx_.suspect && !chunk_identity_equal(cnt, f.chunk, tx_.lsd)) {
        tx_.suspect = true;
        tx_.sus_a = f.a;
        tx_.sus_end = tx_.last_end;
        tx_.sus_frames = 0;
        tx_.sus_mask = 0;
        if (dump_) fprintf(stderr, "M17-SUSPECT a=%lld cnt=%d\n", static_cast<long long>(f.a), cnt);
    }
    std::memcpy(tx_.chunk[cnt], f.chunk, 5);
    tx_.chunk_mask |= 1 << cnt;
    if (cnt <= 2) {
        IdRec r{f.a, cnt, {0}};
        std::memcpy(r.c, f.chunk, 5);
        tx_.id_hist.push_back(r);
        if (tx_.id_hist.size() > 64) {
            tx_.id_hist.pop_front();
            tx_.id_hist_cut = true;
        }
    }
    if (tx_.suspect) {
        std::memcpy(tx_.sus_chunk[cnt], f.chunk, 5);
        tx_.sus_mask |= 1 << cnt;
        tx_.sus_frames++;
    }
    // a superframe's six chunks -> the link setup, checked by its CRC (META
    // may change between superframes: chunks of two may fail it; the next
    // full set is tried)
    if (tx_.chunk_mask == 0x3F) {
        uint8_t l[30];
        for (int c = 0; c < 6; c++) std::memcpy(l + 5 * c, tx_.chunk[c], 5);
        if (crc16(l, 30) == 0) {
            tx_.chunk_mask = 0;
            if (!tx_.have_lsd) {
                trust_lich(l);
            } else if (lsd_identity_equal(l, tx_.lsd)) {
                if (tx_.suspect) {
                    // the same identity: the chunk was a Golay miscorrection
                    tx_.suspect = false;
                    if (dump_) fprintf(stderr, "M17-CLEAR a=%lld\n", static_cast<long long>(f.a));
                }
                // the same call: its META under this superframe's own META kind
                std::memcpy(tx_.lsd + 14, l + 14, 16);
                meta(l + 14, parse_type(static_cast<uint16_t>((l[12] << 8) | l[13])).meta);
            } else {
                confirm = true;   // another identity: another transmission
            }
        }
    }
    if (confirm && tx_.suspect) confirm_suspect(f);

    if (tx_.have_lsd && !tx_.suspect) talker_frame(f.b);
    fact("Frames", std::to_string(tx_.frames) + (tx_.lost ? " (" + std::to_string(tx_.lost) + " lost)" : ""));
    if (host_.raw_wanted())
        host_.raw("STREAM fn=" + std::to_string(f.fn) + " lich=" + std::to_string(cnt) + " " + hex(f.pay, 16));
    const int fn15 = f.fn & 0x7FFF;
    const char* disp = "none";
    if (!tx_.have_lsd) {
        disp = "late";
        if (host_.voice_wanted()) host_.voice_state("M17: joined late - waiting for the link setup (LICH)");
    } else if (tx_.suspect) {
        disp = "suspect";
        if (host_.voice_wanted()) host_.voice_state(who() + ": a LICH chunk contradicts the link setup - not played");
    } else if (tx_.type.is_signed && fn15 >= 0x7FFB) {
        // a signed stream's Authentication Frame (FN 7FFB) and the signature (7FFC .. 7FFE, FFFF)
        disp = "auth";
        if (fn15 == 0x7FFB) {
            tx_.signer = addr_decode(addr_from_bytes(f.pay));
            const uint32_t ts = (static_cast<uint32_t>(f.pay[12]) << 24) | (f.pay[13] << 16) | (f.pay[14] << 8) | f.pay[15];
            // the spec: a warning when the signer is not the stream's
            // originator (the extended callsign data's, else SRC)
            const std::string orig = !tx_.orig.empty() ? tx_.orig : tx_.src;
            fact("Signature", "signed by " + tx_.signer + " for " + addr_decode(addr_from_bytes(f.pay + 6)) + ", " + m17_time(ts) +
                                  " - not verified (no public key)" + (tx_.signer != orig ? " - NOT the originator " + orig : ""));
        }
    } else if (tx_.type.content == Content::VOICE_3200 || tx_.type.content == Content::VOICE_1600_DATA) {
        disp = voice(f.pay) ? "voice" : "muted";
        if (tx_.type.content == Content::VOICE_1600_DATA && tx_.type.valid && tx_.type.enc == Enc::NONE) stream_data(f.pay + 8, 8);
    } else if (tx_.type.content == Content::DATA && tx_.type.valid && tx_.type.enc == Enc::NONE) {
        disp = "data";
        stream_data(f.pay, 16);
    }
    if (dump_)
        fprintf(stderr, "M17-SF a=%lld fn=%d cnt=%d k=%d disp=%s src=%s\n", static_cast<long long>(f.a), f.fn, cnt, k, disp,
                tx_.have_lsd ? tx_.src.c_str() : "-");
    if (f.fn & 0x8000) end_tx("end of stream");
}

// The link setup from the stream's own LICH (no LSF): trusted for this
// continuous stream. The talker span begins where its identity chunks
// began to agree with it - after the last one that disagrees, at the first
// that agrees (else at the stream's start)
void Receiver::trust_lich(const uint8_t* l) {
    int64_t start = tx_.start;
    bool bad = false;
    for (const auto& r : tx_.id_hist) {
        if (!chunk_identity_equal(r.cnt, r.c, l)) {
            bad = true;
        } else if (bad) {
            start = r.a;
            bad = false;
        }
    }
    if (tx_.id_hist_cut && start == tx_.start && !tx_.id_hist.empty()) start = tx_.id_hist.front().a;
    tx_.span_start = std::max(start, tx_.start);
    apply_lsd(l, false);
}

// SUSPECT confirmed: the suspect frame began another transmission. The old
// talker ends with the last frame before it; the new transmission starts AT
// it, its link setup unknown, with the chunks received since as its own
void Receiver::confirm_suspect(const SFrame& f) {
    const int64_t a = tx_.sus_a;
    uint8_t ch[6][5];
    std::memcpy(ch, tx_.sus_chunk, sizeof ch);
    const int mask = tx_.sus_mask, frames = tx_.sus_frames;
    const int64_t rs = tx_.ref_sync;
    const int rf = tx_.ref_fn, rc = tx_.ref_cnt;
    std::deque<IdRec> h;
    for (const auto& r : tx_.id_hist)
        if (r.a >= a) h.push_back(r);
    if (dump_) fprintf(stderr, "M17-CONFIRM a=%lld\n", static_cast<long long>(a));
    tx_.last_end = tx_.sus_end;
    end_tx("another transmission");
    begin_tx(STREAM, false, a, f.b);
    tx_.ref_sync = rs;
    tx_.ref_fn = rf;
    tx_.ref_cnt = rc;
    tx_.frames = frames;
    std::memcpy(tx_.chunk, ch, sizeof ch);
    tx_.chunk_mask = mask;
    tx_.id_hist = h;
    if (mask == 0x3F) {
        uint8_t l[30];
        for (int c = 0; c < 6; c++) std::memcpy(l + 5 * c, ch[c], 5);
        if (crc16(l, 30) == 0) {
            tx_.chunk_mask = 0;
            trust_lich(l);
        }
    }
}

// Codec 2 voice; false when the TYPE forbids playing it (encrypted, or no
// valid reading)
bool Receiver::voice(const uint8_t* p) {
    const TypeInfo& ty = tx_.type;
    if (!ty.valid || ty.enc != Enc::NONE) {
        if (!tx_.muted_said || host_.voice_wanted())
            host_.voice_state(who() + (ty.valid ? ": encrypted (" + enc_name(ty) + ") - not played" : ": " + type_name(ty) + " - not played"));
        tx_.muted_said = true;
        return false;
    }
    if (!host_.voice_wanted()) return true;
    const auto& lib = dig::Codec2Lib::instance();
    if (!lib.available()) {
        const std::string& s = lib.status();
        // the page marks "codec not installed / disabled / not usable" red
        // (digVoiceStateBad)
        std::string why;
        if (s.rfind("disabled", 0) == 0) why = "Codec 2 voice codec " + s;   // "disabled (KRAKEN_CODEC2_LIB=none)"
        else if (s.rfind("not installed", 0) == 0) why = "Codec 2 voice codec not installed (libcodec2)";
        else why = "Codec 2 voice codec not usable: " + s;
        host_.voice_state(who() + ": " + why);
        return true;
    }
    const int rate = ty.content == Content::VOICE_3200 ? 3200 : 1600;
    if (!c2_ || c2_->rate() != rate) c2_ = std::make_unique<dig::Codec2Stream>(rate);
    if (rate == 3200) {
        c2_->decode(p, pcm_.data());
        c2_->decode(p + 8, pcm_.data() + 160);
    } else {
        c2_->decode(p, pcm_.data());
    }
    host_.audio(pcm_.data(), 320);
    tx_.voice_frames++;
    host_.voice_state(who() + ": playing (Codec 2 " + std::to_string(rate) + ")");
    return true;
}

void Receiver::stream_data(const uint8_t* b, int n) {
    tx_.data.append(reinterpret_cast<const char*>(b), static_cast<size_t>(n));
    if (tx_.data.size() > 64) tx_.data.erase(0, tx_.data.size() - 64);
    tx_.data_bytes += n;
    fact("Stream data", std::to_string(tx_.data_bytes) + " bytes, last: " +
                            text_or_hex(reinterpret_cast<const uint8_t*>(tx_.data.data()), static_cast<int>(tx_.data.size())));
}

// --- META ------------------------------------------------------------------------------
// META of the link setup or of a superframe, under that superframe's own META
// kind (a round robin of text / GNSS is one call); each kind is reported once
// per change of its content
void Receiver::meta(const uint8_t* m, Meta kind) {
    switch (kind) {
        case Meta::TEXT_V2: meta_text(m, false); break;
        case Meta::TEXT_V3: meta_text(m, true); break;
        case Meta::GNSS:
            if (tx_.gnss_seen && std::memcmp(m, tx_.gnss_last, 14) == 0) break;
            std::memcpy(tx_.gnss_last, m, 14);
            tx_.gnss_seen = true;
            gnss(m);
            break;
        case Meta::EXT_CALLSIGN: {
            if (tx_.ecd_seen && std::memcmp(m, tx_.ecd_last, 14) == 0) break;
            std::memcpy(tx_.ecd_last, m, 14);
            tx_.ecd_seen = true;
            AddrKind k1, k2;
            const std::string a = addr_shown(m, &k1), b = addr_shown(m + 6, &k2);
            const std::string was = tx_.orig;
            tx_.orig = k1 == AddrKind::CALLSIGN ? a : "";
            tx_.refl = k2 == AddrKind::CALLSIGN ? b : "";
            fact("Originator", tx_.orig);
            fact("Reflector", tx_.refl);
            // a position received before (a round robin of GNSS and extended
            // callsign data) goes under the originator now
            if (tx_.orig != was && tx_.gnss_seen) gnss(tx_.gnss_last);
            break;
        }
        default: break;
    }
}

// Text Data. v2: control byte = a bitmap of the blocks the message needs
// (high nibble: 1 / 3 / 7 / 15) and this block's bit (low nibble: 1 / 2 /
// 4 / 8), 4 x 13 bytes padded with spaces. v3 draft: the number of blocks
// (1..15) and this block's number (1..n), 15 x 13 bytes padded with NULs.
// A text is shown only from blocks all received since it last changed, each
// of them twice: a block count other than the stored blocks' or a block that
// differs from the one stored in its place is another text - the stored
// blocks are dropped. (A change whose new blocks fall only where no block of
// the old text was received can't be seen; receiving each block twice makes
// a text mixed from two rare - docs/dev/plugin-m17.md "META text")
void Receiver::meta_text(const uint8_t* m, bool v3) {
    const int ctrl = m[0];
    if (ctrl == 0) return;
    int n = 0, slot = -1;
    if (!v3) {
        const int need = ctrl >> 4, blk = ctrl & 0xF;
        if (need != 1 && need != 3 && need != 7 && need != 15) return;
        if (blk != 1 && blk != 2 && blk != 4 && blk != 8) return;
        if (!(need & blk)) return;
        n = dig::popcount64(static_cast<uint64_t>(need));
        slot = blk == 1 ? 0 : blk == 2 ? 1 : blk == 4 ? 2 : 3;
    } else {
        n = ctrl >> 4;
        const int idx = ctrl & 0xF;
        if (n < 1 || idx < 1 || idx > n) return;
        slot = idx - 1;
    }
    if (n != tx_.text_n || ((tx_.text_have >> slot & 1) && std::memcmp(tx_.text[slot], m + 1, 13) != 0)) {
        tx_.text_have = 0;
        tx_.text_n = n;
        std::memset(tx_.text_seen, 0, sizeof tx_.text_seen);
    }
    std::memcpy(tx_.text[slot], m + 1, 13);
    tx_.text_have |= 1 << slot;
    if (tx_.text_seen[slot] < 2) tx_.text_seen[slot]++;
    if ((tx_.text_have & ((1 << n) - 1)) != (1 << n) - 1) return;
    for (int i = 0; i < n; i++)
        if (tx_.text_seen[i] < 2) return;
    std::string s;
    for (int i = 0; i < n; i++) s.append(reinterpret_cast<const char*>(tx_.text[i]), 13);
    const size_t z = s.find('\0');
    if (z != std::string::npos) s.resize(z);
    std::string shown = shown_text(s);   // (a character cut off at the end is dropped first)
    while (!shown.empty() && shown.back() == ' ') shown.pop_back();
    if (shown.empty() || shown == tx_.text_done) return;
    tx_.text_done = shown;
    fact("Text", shown);
    event("Text from " + (tx_.src.empty() ? std::string("?") : tx_.src) + ": " + shown, 30.0);
    if (tx_.src_call)
        host_.table_row(tx_.src, {tx_.src, tx_.dst, content_name(tx_.type.content), shown});
}

void Receiver::gnss(const uint8_t* m) {
    const Gnss g = parse_gnss(m);
    if (!g.layout) return;
    std::string info;
    if (g.pos_ok && std::isfinite(g.lat) && std::isfinite(g.lon)) {
        char b[96];
        snprintf(b, sizeof b, "%.5f, %.5f", g.lat, g.lon);
        std::string pos = b;
        if (g.radius_ok) pos += " (±" + std::to_string(static_cast<int>(g.radius_m)) + " m)";
        fact("Position", pos);
        // filed under a callsign only (the originator's, else the source's
        // when that is one): the addresses that name no talker get no map point
        const std::string id = !tx_.orig.empty() ? tx_.orig : tx_.src_call ? tx_.src : std::string();
        if (!tx_.map_id.empty() && tx_.map_id != id) host_.map_remove(tx_.map_id);
        tx_.map_id = id;
        if (!id.empty()) {
            kp::MapPoint p;
            p.id = id;
            p.lat = g.lat;
            p.lon = g.lon;
            p.label = id;
            p.kind = g.station == 0 ? "station" : g.station == 1 ? "vehicle" : g.station == 2 ? "person" : "point";
            if (g.vel_ok) {
                p.heading = static_cast<float>(g.bearing);
                p.speed_kmh = static_cast<float>(g.speed_kmh);
            }
            if (g.alt_ok) p.altitude_m = static_cast<float>(g.alt_m);
            info = "Callsign: " + id;
            if (id != tx_.src) info += "\nVia: " + tx_.src;
            info += "\nStation: " + gnss_station_name(g.station);
            info += std::string("\nSource: ") + (g.source == 0 ? "M17 client" : g.source == 1 ? "OpenRTX" : "other");
            if (g.radius_ok) info += "\nRadius: " + std::to_string(static_cast<int>(g.radius_m)) + " m";
            if (g.alt_ok) {
                snprintf(b, sizeof b, "\nAltitude: %.1f m", g.alt_m);
                info += b;
            }
            if (g.vel_ok) {
                snprintf(b, sizeof b, "\nSpeed: %.1f km/h, bearing %.0f°", g.speed_kmh, g.bearing);
                info += b;
            }
            info += g.layout == 1 ? "\nFormat: M17 v1 GNSS" : "\nFormat: M17 v2 GNSS";
            p.info = info;
            p.ttl_s = 1800;
            host_.map_point(p);
            event("Position from " + id + ": " + pos, 30.0);
        }
    }
    if (g.alt_ok) {
        char b[48];
        snprintf(b, sizeof b, "%.1f m", g.alt_m);
        fact("Altitude", b);
    }
    if (g.vel_ok) {
        char b[64];
        snprintf(b, sizeof b, "%.1f km/h, %.0f°", g.speed_kmh, g.bearing);
        fact("Speed / bearing", b);
    }
}

// --- packets ---------------------------------------------------------------------------
void Receiver::on_packet(const uint8_t* bits) {
    uint8_t d[25];
    dig::pack_bits(bits, 200, d);
    const bool eof = bits[200];
    const int cnt = static_cast<int>(dig::bits_to_u32(bits + 201, 5));
    gap_end(frame_a_);
    if (dump_) fprintf(stderr, "M17-FRAME kind=PACKET a=%lld b=%lld\n", static_cast<long long>(frame_a_), static_cast<long long>(frame_b_));
    if (!tx_.active || tx_.kind != PACKET) {
        cand_.active = false;
        begin_tx(PACKET, false, frame_a_, frame_b_);
    }
    tx_.frames++;
    talker_frame(frame_b_);
    if (tx_.pkt.size() + 25 > 33 * 25) {   // more than 33 frames: not one packet
        end_tx("too long");
        return;
    }
    if (!eof) {
        if (cnt != tx_.pkt_next) tx_.pkt_gap = true;
        tx_.pkt.insert(tx_.pkt.end(), d, d + 25);
        tx_.pkt_next = cnt + 1;
        return;
    }
    tx_.pkt.insert(tx_.pkt.end(), d, d + cnt);
    packet_done();
    tx_.pkt.clear();
    end_tx(nullptr);
}

void Receiver::packet_done() {
    const auto& p = tx_.pkt;
    const int n = static_cast<int>(p.size());
    const std::string from = tx_.have_lsd ? tx_.desc.empty() ? tx_.src + " → " + tx_.dst : tx_.desc : std::string("? (no link setup)");
    if (n < 3 || tx_.pkt_gap || crc16(p.data(), static_cast<size_t>(n)) != 0) {
        event("Packet from " + from + ": " + (tx_.pkt_gap ? "frames missing" : "CRC error") + " (" + std::to_string(n) + " bytes)", 5.0);
        return;
    }
    const int len = n - 2;   // without the CRC
    // data type specifier: UTF-8 style, 1..4 bytes
    uint32_t dt = p[0];
    int hl = 1;
    if (p[0] >= 0xF0 && len >= 4) { dt = ((p[0] & 7u) << 18) | ((p[1] & 0x3Fu) << 12) | ((p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu); hl = 4; }
    else if (p[0] >= 0xE0 && len >= 3) { dt = ((p[0] & 0xFu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu); hl = 3; }
    else if (p[0] >= 0xC0 && len >= 2) { dt = ((p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu); hl = 2; }
    // the spec's protocol identifiers (v2.1.1: 00 .. 06)
    static const char* names[7] = {"raw", "AX.25", "APRS", "6LoWPAN", "IPv4", "SMS", "Winlink"};
    const std::string tn = dt < 7 ? names[dt] : "type " + std::to_string(dt);
    const uint8_t* body = p.data() + hl;
    int bl = len - hl;
    std::string shown;
    if (dt == 5 || dt == 2) {
        // text (SMS: null-terminated UTF-8)
        int e = 0;
        while (e < bl && body[e]) e++;
        shown = "\"" + shown_text(std::string(reinterpret_cast<const char*>(body), static_cast<size_t>(e))) + "\"";
    } else {
        shown = hex(body, std::min(bl, 64)) + (bl > 64 ? "…" : "") + " (" + std::to_string(bl) + " bytes)";
    }
    event("Packet " + from + ": " + tn + " " + shown, 1.0);
    fact("Last packet", from + ": " + tn + " " + shown);
    if (tx_.src_call) host_.table_row(tx_.src, {tx_.src, tx_.dst, "packet (" + tn + ")", shown});
    if (host_.raw_wanted()) host_.raw("PACKET " + std::string(tx_.have_lsd ? hex(tx_.lsd, 30) : "-") + " " + hex(p.data(), n));
}

// --- BERT --------------------------------------------------------------------------------
// The spec's receiver: the PRBS9 synchronizes on 18 good bits in a row, then
// counts errors against the free-running generator; more than 18 errors in
// 128 bits start the synchronization again
void Receiver::on_bert(const uint8_t* bits) {
    gap_end(frame_a_);
    if (dump_) fprintf(stderr, "M17-FRAME kind=BERT a=%lld b=%lld\n", static_cast<long long>(frame_a_), static_cast<long long>(frame_b_));
    if (!tx_.active || tx_.kind != BERT) {
        cand_.active = false;
        begin_tx(BERT, false, frame_a_, frame_b_);
        event("BERT transmission", 10.0);
        fact("Mode", "BERT");
    }
    tx_.frames++;
    talker_frame(frame_b_);
    for (int i = 0; i < BERT_BITS; i++) {
        const int b = bits[i];
        if (!tx_.bert_sync) {
            const int fb = ((tx_.prbs.state >> 8) ^ (tx_.prbs.state >> 4)) & 1;
            tx_.prbs.state = static_cast<uint16_t>(((tx_.prbs.state << 1) | b) & 0x1FF);
            tx_.bert_good = fb == b ? tx_.bert_good + 1 : 0;
            if (tx_.bert_good >= 18) {
                tx_.bert_sync = true;
                tx_.bert.clear();
            }
            continue;
        }
        const int e = b != tx_.prbs.next();
        tx_.bert_bits++;
        tx_.bert_errs += e;
        tx_.bert.push_back(static_cast<uint8_t>(e));
        if (tx_.bert.size() > 128) tx_.bert.erase(tx_.bert.begin());
        int w = 0;
        for (uint8_t x : tx_.bert) w += x;
        if (w > 18) {
            tx_.bert_sync = false;
            tx_.bert_good = 0;
            tx_.bert.clear();
        }
    }
    char b[128];
    snprintf(b, sizeof b, "%lld bits, %lld errors (BER %.2e)%s", static_cast<long long>(tx_.bert_bits), static_cast<long long>(tx_.bert_errs),
             tx_.bert_bits ? static_cast<double>(tx_.bert_errs) / static_cast<double>(tx_.bert_bits) : 0.0,
             tx_.bert_sync ? "" : " - synchronizing");
    fact("BERT", b);
}

}  // namespace m17
