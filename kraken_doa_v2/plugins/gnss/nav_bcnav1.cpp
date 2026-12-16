// BeiDou B-CNAV1 on B1C (BDS-SIS-ICD-B1C-1.0 6.2, 7): the field codec of
// nav_bcnav1.hpp and the NavDec of Sig::BDS_B1C.
//
// The receiver hands the decoder one data symbol per 10 ms epoch (the data
// component's prompt, turned onto the real axis by SigDef::data_quad; once the
// pilot's 1800-chip secondary code is synchronised its sign is absolute). A
// frame is 1800 symbols = 18 s, starting at BDT = 0 mod 18 s (6.2.1): subframe 1
// (72 symbols: PRN BCH(21,6) + SOH BCH(51,8)), then the 36 x 48 interleaver of
// subframe 2 (LDPC(200,100) over GF(64), 600 bits incl. CRC-24Q) and subframe 3
// (LDPC(88,44), 264 bits) - ldpc.hpp's bcnav1_decode. Frame sync: subframe 1 of
// this satellite's PRN (its 21 PRN symbols are fixed, its SOH one of 200) found
// at a symbol position, the frame then decoded once complete - a good CRC makes
// it the frame (the secondary code's epoch is a hint: Pocket SDR assumes it is
// the frame start, the ICD doesn't say - the decoder logs whether it is).
// Polarity: from subframe 1's PRN part (both signs tried), so it works before the
// secondary code's sync and whatever the front end's IQ orientation (the ICD's
// relation, eq. 4-11 - data on I, pilot on +Q - read through the receiver's
// data_quad rotation gives the data prompt the NEGATIVE of the symbol's level;
// details() says which was seen). Time: the frame's first chip is BDT
// WN x 604800 + HOW x 3600 + SOH x 18 s (7.3; WN / HOW from subframe 2, SOH from
// subframe 1). Subframe 2 holds the whole ephemeris + clock (every frame);
// subframe 3 one of four pages (ionosphere / BDT-UTC, reduced almanacs, EOP / BGTO,
// a midi almanac).

#include "nav_bcnav1.hpp"

#include "fec.hpp"
#include "ldpc.hpp"
#include "navdec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

namespace gnss {

namespace {
namespace nav_bcnav1_impl {

// ---- field codec ----
double p2(int e) { return std::ldexp(1.0, e); }

// a value v at resolution `scale` into n bits (two's complement when sgn), clamped to the field
void put(uint8_t* b, int pos, int n, bool sgn, double v, double scale) {
    const int64_t lo = sgn ? -(int64_t{1} << (n - 1)) : 0;
    const int64_t hi = sgn ? (int64_t{1} << (n - 1)) - 1 : (int64_t{1} << n) - 1;
    const double q = std::nearbyint(v / scale);
    const int64_t x = q < static_cast<double>(lo) ? lo : q > static_cast<double>(hi) ? hi : static_cast<int64_t>(q);
    bits_put(b, pos, n, static_cast<uint64_t>(x));
}
double get(const uint8_t* b, int pos, int n, bool sgn, double scale) {
    return (sgn ? static_cast<double>(bits_s(b, pos, n)) : static_cast<double>(bits_u(b, pos, n))) * scale;
}
void put_i(uint8_t* b, int pos, int n, int v) { put(b, pos, n, false, v, 1); }
int get_i(const uint8_t* b, int pos, int n) { return static_cast<int>(bits_u(b, pos, n)); }

// the common head of every subframe 3 page (Fig. 6-7 .. 6-11)
void head_put(const Bcnav1Sf3& p, uint8_t* b) {
    put_i(b, 0, 6, p.page);
    put_i(b, 6, 2, p.hs);
    put_i(b, 8, 1, p.dif);
    put_i(b, 9, 1, p.sif);
    put_i(b, 10, 1, p.aif);
    put_i(b, 11, 4, p.sismai);
}
void head_get(const uint8_t* b, Bcnav1Sf3* p) {
    p->page = get_i(b, 0, 6);
    p->hs = get_i(b, 6, 2);
    p->dif = get_i(b, 8, 1);
    p->sif = get_i(b, 9, 1);
    p->aif = get_i(b, 10, 1);
    p->sismai = get_i(b, 11, 4);
}

// a reduced almanac (38 bits, Table 7-16) at pos; A from A_ref + deltaA, Phi0 = M0 + omega
void reduced_put(const Bcnav1Alm& a, uint8_t* b, int pos) {
    put_i(b, pos, 6, a.prn);
    put_i(b, pos + 6, 2, a.sat_type);
    put(b, pos + 8, 8, true, a.sqrta * a.sqrta - bcnav1_aref(a.sat_type), p2(9));
    put(b, pos + 16, 7, true, a.omega0 / PI, p2(-6));
    put(b, pos + 23, 7, true, std::remainder(a.m0 + a.omega, 2 * PI) / PI, p2(-6));
    put_i(b, pos + 30, 8, a.health);
}
void reduced_get(const uint8_t* b, int pos, Bcnav1Alm* a) {
    *a = Bcnav1Alm{};
    a->prn = get_i(b, pos, 6);
    a->sat_type = get_i(b, pos + 6, 2);
    a->sqrta = std::sqrt(std::max(0.0, bcnav1_aref(a->sat_type) + get(b, pos + 8, 8, true, p2(9))));
    a->omega0 = get(b, pos + 16, 7, true, p2(-6)) * PI;
    a->m0 = get(b, pos + 23, 7, true, p2(-6)) * PI;
    a->health = get_i(b, pos + 30, 8);
}

// ---- the decoder ----
constexpr int FRAME = 1800;          // symbols per frame (18 s)
constexpr int SF1_LEN = 72;
constexpr double SYM_S = 0.010;      // one symbol = one primary code period
constexpr size_t MAX_SYMS = 2 * FRAME + SF1_LEN + 8;
constexpr size_t MAX_CAND = 24;
// a frame's LDPC decode runs on the sample path in slices (ldpc.hpp bcnav1_resume): at most
// B1C_SLICE iterations of one subframe a call, one call per receiver step whichever B1C
// satellite (B1cTurn), the frame's other polarity / its tail flipped on the following epochs -
// the same 50 iterations and results as one call. One call took up to 42 ms when a try failed
// (50 iterations of both subframes; the 20-minute roof capture on this desktop, a Pi 5 core
// ~3x slower) and three tries + two satellites in one step up to 89 ms. Frames that decode
// need 0-5 iterations on the roof captures, up to 48 at the threshold (Es/N0 -2 dB): no
// iteration cap or stall rule keeps those (docs/dev/plugin-gnss.md, B-CNAV1 decode budget)
constexpr int B1C_SLICE = 8;
// one B1C frame slice per receiver step, whichever satellite (a NavCtx state)
struct B1cTurn {
    double t = -1;
};

struct Cand {
    int64_t k;                        // the frame's first epoch
    int pol;                          // +1 / -1: the symbols' sign as received vs the ICD's level
};

class Bcnav1 : public NavDec {
public:
    // an ephemeris under this key that B-CNAV1 didn't give (D1 / D2's, kept from the B1I
    // band): its own last one back, else none until B-CNAV1 gives one (navdec.hpp)
    Bcnav1(int key_, NavCtx* ctx_) : NavDec(key_, ctx_) { eph_claim(ctx, key, EphMsg::BDS_BCNAV1, "B1C"); }

    void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) override {
        (void)locked_ms;
        // a symbol while the C/N0 is over the tracking's lock limit (else erased): the
        // LDPC codes decode below the phase lock's own limit (data Es/N0 -1 dB = ~25 dB-Hz
        // of the whole signal), its LLRs per 64-symbol window weigh a fade down
        push(k, ok ? prompt.real() : 0.0f);
    }
    void gap(int64_t k) override { push(k, 0.0f); }

    bool time_at(int64_t k, double* t) const override {
        if (!have_time_ || doubt_) return false;
        *t = t_ref_ + static_cast<double>(k - k_ref_) * SYM_S;
        return true;
    }
    bool time_known() const override { return have_time_ && !doubt_; }
    int64_t ref_epoch() const override { return have_time_ ? k_ref_ : -1; }
    void drop_time() override {
        have_time_ = false;
        doubt_ = false;
        fsync_ = false;
        cand_.clear();
        last_pol_ = 0;
    }
    void secondary_sync(int64_t k0, int period) override {
        sec_k0_ = k0 >= 0 && period > 0 ? k0 % period : -1;
        // the secondary code found again at another phase than the time's frame start (the frame
        // starts on its epoch): the signal moved against the time kept - samples lost while it
        // coasted. That time is no longer lent to the fix until a frame confirms it (advance)
        if (have_time_ && sec_k0_ >= 0 && ((k_ref_ - sec_k0_) % FRAME + FRAME) % FRAME != 0 && !doubt_) {
            doubt_ = true;
            doubt_dt_ = NAN;
        }
        // the pilot's polarity becomes known (or unknown again): the data prompts from
        // the next epoch on may have the other sign
        seg_++;
    }
    int gps_week() const override {
        if (!have_time_ || wn_ < 0) return -1;
        return wn_ + 1356 + (t_ref_ + 14.0 >= WEEK_S ? 1 : 0);   // BDT week 0 = GPS week 1356, BDT = GPST - 14 s
    }
    const char* state() const override {
        if (ctx->eph.count(key)) return "ephemeris";
        if (have_time_) return "frame sync";
        if (sec_k0_ >= 0) return "secondary code";
        return "tracking";
    }
    std::vector<std::pair<std::string, std::string>> details() const override {
        std::vector<std::pair<std::string, std::string>> d;
        char b[160];
        if (soh_ >= 0) d.push_back({"SOH", std::to_string(soh_) + " (" + std::to_string(soh_ * 18) + " s of the hour)"});
        if (sat_type_ > 0) d.push_back({"Orbit", sat_type_ == BDS_SAT_MEO ? "MEO" : sat_type_ == BDS_SAT_IGSO ? "IGSO" : "GEO"});
        if (hs_ >= 0) d.push_back({"Health (HS)", hs_ == 0 ? "healthy" : hs_ == 1 ? "unhealthy / in test" : "reserved " + std::to_string(hs_)});
        if (hs_ >= 0) {
            std::string f = dif_ || sif_ || aif_ ? "" : "none set";
            if (sif_) f += "SIF: signal abnormal - not used";
            if (dif_) f += std::string(f.empty() ? "" : "; ") + "DIF: message error over its predicted accuracy - not used";
            if (aif_) f += std::string(f.empty() ? "" : "; ") + "AIF: SISMAI invalid";
            d.push_back({"Integrity flags", f});
        }
        if (iode_ >= 0) {
            snprintf(b, sizeof b, "%d / %d", iode_, iodc_);
            d.push_back({"IODE / IODC", b});
        }
        if (have_tgd_) {
            snprintf(b, sizeof b, "TGD_B1Cp %.2f ns, ISC_B1Cd %.2f ns", tgd_ * 1e9, isc_ * 1e9);
            d.push_back({"Group delay", b});
        }
        if (pol_post_) d.push_back({"Data polarity", pol_post_ < 0 ? "inverted (the ICD's: data I / pilot +Q)" : "upright"});
        if (sec_k0_ >= 0 && sec_frame_ != 0)
            d.push_back({"Secondary code epoch", sec_frame_ > 0 ? "= frame start" : "NOT the frame start"});
        if (last_it_ >= 0) d.push_back({"LDPC iterations", std::to_string(last_it_)});
        return d;
    }

private:
    // the symbols (0 = erased), y_[i] at epoch k0_ + i; seg = the pilot-polarity segment it came in
    std::deque<float> y_;
    std::deque<uint8_t> seg_of_;
    int64_t k0_ = 0;
    uint8_t seg_ = 0;
    int64_t sec_k0_ = -1;             // the secondary code's epoch (mod 1800), -1 = not synchronised
    int sec_frame_ = 0;               // +1 = it was the frame start, -1 = it wasn't (0 = not seen yet)
    std::vector<Cand> cand_;
    // frames waiting for their decode (frame_try) and the one being decoded
    struct Pend {
        int64_t k;
        int pol;
        bool synced;
    };
    std::deque<Pend> jobs_;
    struct Job {
        int64_t s = 0;
        int pol = 0, post = 0, stage = -1;   // stage -1 = none
        bool synced = false, weak = false, running = false;
        int64_t flip = -1;
        std::vector<float> buf;
        Bcnav1Run run;
    };
    Job job_;
    bool fsync_ = false;
    int64_t fk_ = 0;                  // the next frame's first epoch (in sync)
    // time: epoch k_ref_ began at BDT t_ref_ (s of week) of BDT week wn_
    bool have_time_ = false;
    int64_t k_ref_ = -1;
    double t_ref_ = 0;
    int wn_ = -1;
    // a frame's time off the running one without a clear SOH / HOW (advance): the running time is
    // no longer trusted - out of the fix (time_known false) until a decoded SOH fits it again or
    // the next frame says the same step (then the step is the signal's)
    bool doubt_ = false;
    double doubt_dt_ = 0;
    // what the table shows
    int soh_ = -1, sat_type_ = 0, hs_ = -1, iode_ = -1, iodc_ = -1, last_it_ = -1, pol_post_ = 0;
    int dif_ = 0, sif_ = 0, aif_ = 0;  // subframe 3's integrity flags (Table 7-23), the latest page
    int last_pol_ = 0;                // the last good frame's polarity after its subframe 1 (0 = none yet)
    int quad_bad_ = 0;                // frames in a row whose data / pilot relation was the wrong way round
    bool have_tgd_ = false;
    double tgd_ = 0, isc_ = 0;

    float sym(int64_t k) const { return y_[static_cast<size_t>(k - k0_)]; }

    void push(int64_t k, float v) {
        push_sym(k, v);
        if (job_.stage < 0 && !jobs_.empty()) {
            job_.running = false;
            job_.weak = false;
            job_.flip = -1;
            job_.s = jobs_.front().k;
            job_.pol = jobs_.front().pol;
            job_.synced = jobs_.front().synced;
            job_.stage = 0;
            jobs_.pop_front();
        }
        if (job_.stage < 0) return;
        B1cTurn& turn = ctx->state<B1cTurn>();
        if (turn.t == ctx->host_t) return;   // (another satellite's try this step)
        turn.t = ctx->host_t;
        frame_try();
    }

    void push_sym(int64_t k, float v) {
        if (!y_.empty() && k != k0_ + static_cast<int64_t>(y_.size())) {
            const int64_t nxt = k0_ + static_cast<int64_t>(y_.size());
            if (k < nxt || k - nxt > FRAME) {   // out of order / a long hole: start over (the frame sync too)
                y_.clear();
                seg_of_.clear();
                cand_.clear();
                jobs_.clear();
                job_.stage = -1;
                job_.running = false;
                fsync_ = false;
            } else {
                while (k0_ + static_cast<int64_t>(y_.size()) < k) {
                    y_.push_back(0.0f);
                    seg_of_.push_back(seg_);
                }
            }
        }
        if (y_.empty()) k0_ = k;
        // a finding is sent again while it holds (it expires 15 s after the last)
        if (quad_bad_ >= 2 && k % 100 == 0)
            ctx->hints.push_back({"b1c_quad", key, 2, sat_name(key) + ": B1C data / pilot phase not the ICD's (data on I, pilot on +Q)"});
        y_.push_back(v);
        seg_of_.push_back(seg_);
        while (y_.size() > MAX_SYMS) {
            y_.pop_front();
            seg_of_.pop_front();
            k0_++;
        }
        const int64_t end = k0_ + static_cast<int64_t>(y_.size());   // one past the newest
        if (fsync_) {
            if (fk_ < k0_) {   // fell out of the buffer
                fsync_ = false;
            } else if (end >= fk_ + FRAME) {
                jobs_.push_back({fk_, 0, true});
                fk_ += FRAME;
            }
            return;
        }
        // candidates whose frame is complete now
        for (size_t i = 0; i < cand_.size();) {
            if (cand_[i].k < k0_) {
                cand_.erase(cand_.begin() + static_cast<long>(i));
                continue;
            }
            if (end >= cand_[i].k + FRAME) {
                const Cand c = cand_[i];
                cand_.erase(cand_.begin() + static_cast<long>(i));
                bool queued = false;
                for (const Pend& q : jobs_) queued = queued || q.k == c.k;
                if (!queued && !(job_.stage >= 0 && job_.s == c.k)) jobs_.push_back({c.k, c.pol, false});
                continue;
            }
            i++;
        }
        if (end - SF1_LEN >= k0_) search(end - SF1_LEN);
    }

    // subframe 1 of this PRN starting at epoch s? -> a candidate frame start
    void search(int64_t s) {
        if (prn < 1 || prn > 63) return;
        uint8_t cw[21];
        short_encode(BDS_SF1_PRN, static_cast<uint32_t>(prn), cw);
        double c = 0, a = 0;
        for (int j = 0; j < 21; j++) {
            const double v = sym(s + j);
            c += cw[j] ? -v : v;
            a += std::fabs(v);
        }
        if (a <= 0) return;
        // the secondary code's epoch is the frame start if Pocket SDR's assumption holds:
        // a weaker subframe 1 there is enough to try (the CRC decides)
        const bool hint = sec_k0_ >= 0 && ((s - sec_k0_) % FRAME + FRAME) % FRAME == 0;
        if (std::fabs(c) < (hint ? 0.3 : 0.6) * a) return;
        const int pol = c >= 0 ? 1 : -1;
        float soh_sym[51];
        for (int j = 0; j < 51; j++) soh_sym[j] = static_cast<float>(pol) * sym(s + 21 + j);
        const MlResult soh = short_decode(BDS_SF1_SOH, soh_sym, 0, 200);
        if (soh.value < 0 || soh.corr < (hint ? 0.3f : 0.55f)) return;
        for (const Cand& o : cand_)
            if (o.k == s) return;
        if (cand_.size() >= MAX_CAND) cand_.erase(cand_.begin());
        cand_.push_back({s, pol});
    }

    // the frame job_ (starting at epoch s; pol 0 = from its subframe 1): one decode try, the
    // next on the next epoch (stage 0: the polarity from subframe 1 / the last frame's; 1: the
    // other one, when subframe 1 was too weak to say; 2: the symbols after the pilot's polarity
    // became known inside the frame flipped)
    void frame_try() {
        Job& j = job_;
        if (!j.running) {
            if (!frame_prep()) return;
            bcnav1_begin(j.run, j.buf.data(), prn, 0);
            j.running = true;
        }
        if (!bcnav1_resume(j.run, B1C_SLICE)) return;   // (more on the next epoch)
        j.running = false;
        const FrameResult& r = j.run.r;
        if (!r.ok2 && !r.ok3) {
            const int next = j.stage == 0 && j.weak ? 1 : j.stage < 2 && j.flip > SF1_LEN ? 2 : -1;
            if (next > 0) {
                j.stage = next;
                return;
            }
        }
        j.stage = -1;
        frame_done(r, j.run.sf2, j.run.sf3);
    }

    // the symbols of job_'s stage; false = the frame is gone from the buffer
    bool frame_prep() {
        Job& j = job_;
        const int64_t s = j.s;
        if (j.stage == 0) {
            if (s < k0_ || s + FRAME > k0_ + static_cast<int64_t>(y_.size())) {
                j.stage = -1;
                return false;
            }
            uint8_t cw[21];
            short_encode(BDS_SF1_PRN, static_cast<uint32_t>(prn), cw);
            // (in sync: a subframe 1 erased - a calibration gap, a fade - or too weak to say
            // reads ~0: the previous frame's polarity, stable once the pilot's is known; the
            // other one tried too if that fails - c >= 0 took +1 and lost the frame)
            if (j.pol == 0) {
                double c = 0, a = 0;
                for (int i = 0; i < 21; i++) {
                    c += cw[i] ? -sym(s + i) : sym(s + i);
                    a += std::fabs(sym(s + i));
                }
                j.weak = !(a > 0) || std::fabs(c) < 0.3 * a;
                j.pol = j.weak && last_pol_ ? last_pol_ : c >= 0 ? 1 : -1;
            }
            j.buf.resize(FRAME);
            for (int i = 0; i < FRAME; i++) j.buf[static_cast<size_t>(i)] = static_cast<float>(j.pol) * sym(s + i);
            // the pilot's polarity became known inside the frame: the symbols after that
            // may have the other sign
            j.flip = -1;
            for (int i = 1; i < FRAME; i++)
                if (seg_of_[static_cast<size_t>(s + i - k0_)] != seg_of_[static_cast<size_t>(s - k0_)]) {
                    j.flip = i;
                    break;
                }
            j.post = j.pol;
        } else if (j.stage == 1) {
            j.pol = -j.pol;
            j.post = j.pol;
            for (float& x : j.buf) x = -x;
        } else {
            for (int i = static_cast<int>(j.flip); i < FRAME; i++) j.buf[static_cast<size_t>(i)] = -j.buf[static_cast<size_t>(i)];
            j.post = -j.pol;
        }
        return true;
    }

    void frame_done(const FrameResult& r, const uint8_t* sf2, const uint8_t* sf3) {
        const Job& j = job_;
        const int64_t s = j.s;
        const bool synced = j.synced;
        const int post = j.post;
        const float* buf = j.buf.data();
        const bool good = r.ok2 || r.ok3;
        if (!good) {
            if (synced) frame_fail++;
            if (synced && have_time_) advance(s, -1, 0.0f, nullptr);
            return;
        }
        if (!synced) {   // a candidate decoded: the frame sync
            fsync_ = true;
            fk_ = s + FRAME;
            cand_.clear();
            jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [](const Pend& q) { return !q.synced; }), jobs_.end());
        }
        last_pol_ = post;   // (the next frame's subframe 1 comes after the flip, if any)
        last_it_ = std::max(r.it2, r.it3);
        // with the secondary code synchronised: is its epoch the frame start (Pocket SDR's
        // assumption, not in the ICD), and the data's sign then - absolute, from the
        // pilot's (the ICD's relation read through data_quad: inverted)
        if (sec_k0_ >= 0) {
            pol_post_ = post;
            // the ICD's relation (data on I, pilot on +Q: eq. 4-11) reads as -1 here - on the
            // air too (Pocket SDR's 2022 recording, every satellite); +1 = the data's carrier
            // 180 deg from where the ICD puts it against the pilot's: a signal not made as a
            // satellite makes it (two frames in a row - spoof.cpp scores the hint)
            quad_bad_ = post > 0 ? quad_bad_ + 1 : 0;
            const int at = ((s - sec_k0_) % FRAME + FRAME) % FRAME == 0 ? 1 : -1;
            if (at != sec_frame_) {
                char b[160];
                snprintf(b, sizeof b, "%s: B1C secondary code epoch %s the B-CNAV1 frame start; data polarity %s", sat_name(key).c_str(),
                         at > 0 ? "=" : "!=", post < 0 ? "inverted" : "upright");
                ctx->log.push_back(b);
                sec_frame_ = at;
            }
        }
        // the SOH word's clearness against the frame's level (fec.hpp word_clear: erased symbols
        // count nothing - a noise burst over subframe 1 left 2 of its 72 symbols, whose "SOH"
        // then read 1.000 by MlResult::corr and moved the time 1782 s)
        float soh_clear = 0;
        if (r.sf1 >= 0) {
            uint8_t w[51];
            short_encode(BDS_SF1_SOH, static_cast<uint32_t>(r.sf1), w);
            soh_clear = word_clear(w, buf + 21, 51, typical_amp(buf, FRAME));
        }
        const int soh = r.sf1 >= 0 && soh_clear >= 0.3f ? r.sf1 : -1;
        Bcnav1Sf2 f2;
        if (r.ok2) bcnav1_sf2_decode(sf2, &f2);
        advance(s, soh, soh_clear, r.ok2 ? &f2 : nullptr);
        frames += (r.ok2 ? 1 : 0) + (r.ok3 ? 1 : 0);
        if (!r.ok2 || !r.ok3) frame_fail++;
        last_frame_t = ctx->host_t;
        if (r.ok2) ephemeris(f2);
        if (r.ok3) {
            Bcnav1Sf3 p;
            bcnav1_sf3_decode(sf3, &p);
            page(p);
        }
    }

    // the time of the frame starting at epoch s: from its SOH (+ HOW / WN of subframe 2), else
    // carried on from the reference
    void advance(int64_t s, int soh, float soh_corr, const Bcnav1Sf2* f2) {
        if (soh >= 0) soh_ = soh;
        const bool how_ok = f2 && f2->how >= 0 && f2->how <= 167 && soh >= 0 && soh <= 199;
        // (the first time only from a clear SOH: its CRC-less word is all that places the frame in the hour)
        if (!have_time_ && !(how_ok && soh_corr >= 0.6f)) return;
        double pred = 0;
        if (have_time_) {
            pred = t_ref_ + static_cast<double>(s - k_ref_) * SYM_S;
            if (pred >= WEEK_S) {   // the week turned since the reference
                pred -= WEEK_S;
                if (wn_ >= 0) wn_++;
            }
        }
        double t;
        if (how_ok) {
            t = f2->how * 3600.0 + soh * 18.0;
        } else if (have_time_ && soh >= 0) {
            // SOH gives the time within the hour; the hour from the reference
            t = std::floor(pred / 3600.0) * 3600.0 + soh * 18.0;
            if (t - pred > 1800) t -= 3600;
            else if (pred - t > 1800) t += 3600;
            t = std::fmod(t + WEEK_S, WEEK_S);
        } else if (have_time_) {
            t = pred;
        } else {
            return;   // no time yet (subframe 2 needed)
        }
        if (have_time_) {
            const double dt = wrap_week(t - pred);
            // a jump only from a clear subframe 1 with a good subframe 2 (its CRC doesn't
            // cover the SOH: a weak SOH word that decoded wrong must not read as a jump), or
            // a doubtful step the next frame says again - one whose subframe 2 passed its CRC
            // (a frame without one has no time of its own to confirm with)
            const bool twice = doubt_ && how_ok && std::fabs(dt - doubt_dt_) <= 0.0005;
            if (std::fabs(dt) > 0.0005 && !(soh_corr >= 0.6f && how_ok) && !twice) {
                // (doubtful: a weak SOH word that decoded wrong, or samples lost - kept as the
                // reference to compare the next frame with, not lent to the fix)
                doubt_ = true;
                doubt_dt_ = dt;
                t = pred;
            } else if (std::fabs(dt) > 0.0005) {
                doubt_ = false;
                time_jumps++;
                last_jump_s = dt;
                char b[160];
                snprintf(b, sizeof b, "%s: transmit time jumped %+.3f s (B-CNAV1 frame says BDT %.0f s of week)", sat_name(key).c_str(), dt, t);
                ctx->notes.push_back(b);
            } else if (soh >= 0) {
                doubt_ = false;   // (a decoded SOH that fits)
            }
        }
        if (how_ok) wn_ = f2->wn;
        have_time_ = true;
        k_ref_ = s;
        t_ref_ = t;
    }

    void ephemeris(const Bcnav1Sf2& f) {
        sat_type_ = f.sat_type;
        tgd_ = f.tgd_b1cp;
        isc_ = f.isc_b1cd;
        have_tgd_ = true;
        // IODE / IODC a matched pair only when IODE = the 8 LSBs of IODC (7.4.3): while
        // they differ (an upload in progress) keep the previous one
        if ((f.iodc & 0xFF) != f.iode) {
            ctx->log.push_back(sat_name(key) + ": IODE / IODC not a pair (" + std::to_string(f.iode) + " / " + std::to_string(f.iodc) + ") - kept the previous ephemeris");
            return;
        }
        Eph e = bcnav1_eph(f, key);
        e.health = health();
        e.t_complete = ctx->host_t;
        // (like with like: B-CNAV1's last one - a D1 / D2 one of the same number is another
        // issue count, AODE)
        const Eph* o = eph_last(ctx, key, EphMsg::BDS_BCNAV1);
        if (o && o->iode == e.iode && o->iodc == e.iodc) {
            // the same issue of data again: it must not have changed
            const bool same = o->toe == e.toe && o->sqrta == e.sqrta && o->m0 == e.m0 && o->omega0 == e.omega0 && o->e == e.e &&
                              o->i0 == e.i0 && o->af0 == e.af0 && o->af1 == e.af1 && o->adot == e.adot && o->dndot == e.dndot;
            if (!same) {
                eph_mismatch++;
                ctx->notes.push_back(sat_name(key) + ": ephemeris changed without a new issue of data (IODE " + std::to_string(e.iode) + ")");
            }
        } else {
            ctx->notes.push_back(sat_name(key) + (!o ? ": ephemeris decoded (IODE " : ": new ephemeris (IODE ") + std::to_string(e.iode) + ")");
            // every field at full precision (debug: the tests compare them with the generator's)
            char b[700];
            snprintf(b, sizeof b,
                     "%s: B-CNAV1 eph %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g "
                     "%.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g type %d week %d",
                     sat_name(key).c_str(), e.toe, e.toc, e.sqrta, e.e, e.i0, e.omega0, e.omega, e.m0, e.dn, e.idot, e.omegadot, e.cuc,
                     e.cus, e.crc, e.crs, e.cic, e.cis, e.adot, e.dndot, e.af0, e.af1, e.af2, e.tgd, f.sat_type, e.week);
            ctx->log.push_back(b);
        }
        iode_ = e.iode;
        iodc_ = e.iodc;
        eph_store(ctx, e);
    }

    // Eph::health (0 = usable): HS (Table 7-22), else 4 = DIF - the message's error exceeds the
    // predicted accuracy - or 8 = SIF - the signal is abnormal (Table 7-23). AIF only says
    // whether SISMAI is valid (an integrity index, unpublished) - shown, not used
    int health() const { return (hs_ > 0 ? hs_ : 0) | (dif_ ? 4 : 0) | (sif_ ? 8 : 0); }

    void page(const Bcnav1Sf3& p) {
        hs_ = p.hs;
        dif_ = p.dif;
        sif_ = p.sif;
        aif_ = p.aif;
        auto it = ctx->eph.find(key);
        if (it != ctx->eph.end() && it->second.msg == EphMsg::BDS_BCNAV1) it->second.health = health();
        if (Eph* l = eph_last(ctx, key, EphMsg::BDS_BCNAV1)) l->health = health();
        char b[200];
        switch (p.page) {
        case 1:
            // BDT - UTC (Table 7-20): GPS - UTC = BDT - UTC + 14 s
            if (p.dtls > 0 && p.dtls < 60) {
                note_leap(ctx->tr, p.dtls + 14, key, 2);
            }
            // BDGIM for the fix (bdgim_corr.cpp), dated by this frame (BDT -> GPS time: +14 s)
            if (have_time_ && wn_ >= 0) {
                bds::Iono& io = ctx->state<bds::Iono>();
                const bool news = !io.ok || !std::equal(p.alpha, p.alpha + 9, io.alpha);
                std::copy(p.alpha, p.alpha + 9, io.alpha);
                const double tg = t_ref_ + 14.0;
                io.gps_ref = std::fmod(tg, WEEK_S);
                io.mjd_ref = 44244.0 + 7.0 * (wn_ + 1356 + (tg >= WEEK_S ? 1 : 0)) + io.gps_ref / 86400;   // (GPS week 0 = MJD 44244)
                io.ok = true;
                io.key = key;
                if (news) {
                    snprintf(b, sizeof b, "%s: BDGIM alpha %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f TECu", sat_name(key).c_str(), p.alpha[0],
                             p.alpha[1], p.alpha[2], p.alpha[3], p.alpha[4], p.alpha[5], p.alpha[6], p.alpha[7], p.alpha[8]);
                    ctx->log.push_back(b);
                }
            }
            break;
        case 2:
        case 4:
            for (int i = 0; i < p.n_alm; i++) {
                const Bcnav1Alm& a = p.alm[i];
                if (a.prn < 1 || a.prn > 63 || a.sat_type < BDS_SAT_GEO || a.sqrta <= 0) continue;
                const int k = sat_key(Sys::BDS, a.prn);
                // a reduced almanac (page 2) doesn't replace a midi one (page 4) of the same toa
                auto o = ctx->alm.find(k);
                if (!a.midi && o != ctx->alm.end() && o->second.e != 0 && o->second.toe == a.toa) continue;
                Eph e = bcnav1_alm_eph(a, k);
                e.t_complete = ctx->host_t;
                ctx->alm[k] = e;
            }
            break;
        case 3:
            // BGTO (Table 7-21, eq. 7-30): t_BD - t_GNSS, the fraction beyond the whole seconds
            if (p.bgto_id == 1) {
                const double dt = have_time_ ? wrap_week(t_ref_ - p.bgto_t0) + WEEK_S * (wn_ >= 0 ? wn_ - p.bgto_wn : 0) : 0;
                ctx->tr.bdgp = true;
                ctx->tr.bdgp_a0 = p.bgto_a0 + p.bgto_a1 * dt + p.bgto_a2 * dt * dt;
                ctx->tr.bdgp_a1 = p.bgto_a1;
            }
            if (p.bgto_id >= 1 && p.bgto_id <= 3) {
                snprintf(b, sizeof b, "%s: BDT - %s %+.2f ns (BGTO)", sat_name(key).c_str(), p.bgto_id == 1 ? "GPST" : p.bgto_id == 2 ? "GST" : "GLONASST",
                         p.bgto_a0 * 1e9);
                ctx->log.push_back(b);
            }
            break;
        default: break;
        }
    }
};

std::unique_ptr<NavDec> make_bcnav1(int key, NavCtx* ctx) { return std::make_unique<Bcnav1>(key, ctx); }

// encode -> decode round trips of both subframes, the Eph conversion
bool selftest(std::string* why) {
    Bcnav1Sf2 f;
    f.wn = 1085;
    f.how = 95;
    f.iodc = 0x2A7;
    f.iode = 0xA7;
    f.sat_type = BDS_SAT_MEO;
    f.toe = 345600;
    f.da = -1234.5;
    f.adot = 0.0123;
    f.dn0 = 3.1e-9;
    f.dn0dot = -2.5e-14;
    f.m0 = -2.1;
    f.e = 0.00071;
    f.omega = 1.2;
    f.omega0 = -0.7;
    f.i0 = 0.96;
    f.omegadot = -6.6e-9;
    f.idot = 2e-10;
    f.cis = 1.1e-7;
    f.cic = -3e-8;
    f.crs = 21.5;
    f.crc = -180.25;
    f.cus = 7e-6;
    f.cuc = -2e-6;
    f.toc = 345600;
    f.a0 = -3.21e-4;
    f.a1 = 1.1e-11;
    f.a2 = 0;
    f.tgd_b2ap = -2e-9;
    f.isc_b1cd = 1.5e-9;
    f.tgd_b1cp = -5.5e-9;
    uint8_t b[600] = {};
    bcnav1_sf2_encode(f, b);
    Bcnav1Sf2 g;
    bcnav1_sf2_decode(b, &g);
    const auto near = [](double a, double c, double tol) { return std::fabs(a - c) <= tol; };
    const bool ok2 = g.wn == f.wn && g.how == f.how && g.iodc == f.iodc && g.iode == f.iode && g.sat_type == f.sat_type &&
                     g.toe == f.toe && near(g.da, f.da, p2(-10)) && near(g.adot, f.adot, p2(-22)) &&
                     near(g.dn0, f.dn0, PI * p2(-45)) && near(g.dn0dot, f.dn0dot, PI * p2(-58)) && near(g.m0, f.m0, PI * p2(-33)) &&
                     near(g.e, f.e, p2(-35)) && near(g.i0, f.i0, PI * p2(-33)) && near(g.crc, f.crc, p2(-9)) &&
                     near(g.a0, f.a0, p2(-35)) && near(g.tgd_b1cp, f.tgd_b1cp, p2(-35));
    // encode(decode(x)) = x bit for bit
    uint8_t b2[600] = {};
    bcnav1_sf2_encode(g, b2);
    const Eph e = bcnav1_eph(g, sat_key(Sys::BDS, 30));
    const bool eph_ok = e.adot == g.adot && e.dndot == g.dn0dot && near(e.sqrta * e.sqrta, BCNAV1_AREF_MEO + g.da, 1e-6) &&
                        e.tgd == g.tgd_b1cp && !e.geo && e.sys == Sys::BDS && e.msg == EphMsg::BDS_BCNAV1;
    // a D1 / D2 ephemeris under its key (kept over a band switch): a starting B-CNAV1
    // decoder drops it, or puts its own last one back (Eph::msg, navdec.hpp eph_claim)
    bool claim_ok;
    {
        NavCtx cx;
        Eph d12 = e;
        d12.msg = EphMsg::BDS_D1D2;
        d12.tgd = 7e-9;
        cx.eph[e.key] = d12;
        auto dec = make_bcnav1(e.key, &cx);
        const bool dropped = !cx.eph.count(e.key);
        eph_store(&cx, e);
        cx.eph[e.key] = d12;
        dec = make_bcnav1(e.key, &cx);
        claim_ok = dropped && cx.eph.count(e.key) && cx.eph[e.key].msg == EphMsg::BDS_BCNAV1 && cx.eph[e.key].tgd == e.tgd;
    }
    Bcnav1Sf3 p;
    p.page = 4;
    p.hs = 0;
    p.sisai_oc = 0x12345;
    p.n_alm = 1;
    p.alm[0].midi = true;
    p.alm[0].prn = 23;
    p.alm[0].sat_type = BDS_SAT_MEO;
    p.alm[0].wna = 1085;
    p.alm[0].toa = 344064;
    p.alm[0].e = 0.0007;
    p.alm[0].di = 0.03;
    p.alm[0].sqrta = 5282.6;
    p.alm[0].omega0 = 1.1;
    p.alm[0].omegadot = -6.5e-9;
    p.alm[0].omega = -0.4;
    p.alm[0].m0 = 2.0;
    p.alm[0].af0 = 2e-4;
    p.alm[0].af1 = 1e-11;
    uint8_t c[264] = {}, c2[264] = {};
    bcnav1_sf3_encode(p, c);
    Bcnav1Sf3 q;
    bcnav1_sf3_decode(c, &q);
    bcnav1_sf3_encode(q, c2);
    const bool ok3 = q.page == 4 && q.n_alm == 1 && q.alm[0].prn == 23 && q.alm[0].wna == 1085 && q.alm[0].toa == 344064 &&
                     near(q.alm[0].sqrta, 5282.6, 0.04) && near(q.alm[0].m0, 2.0, PI * p2(-15)) && q.sisai_oc == 0x12345;
    if (!ok2 || !eph_ok || !ok3 || !std::equal(b, b + 576, b2) || !std::equal(c, c + 240, c2)) {
        *why = std::string("B-CNAV1 field codec: ") + (!ok2 ? "subframe 2 " : "") + (!eph_ok ? "Eph " : "") + (!ok3 ? "subframe 3 " : "") +
               "round trip differs";
        return false;
    }
    if (!claim_ok) {
        *why = "a D1 / D2 ephemeris under a B1C key";
        return false;
    }
    *why = "B-CNAV1 subframe 2 / 3 (page 4) field round trips, Eph; another message's ephemeris";
    return true;
}

const NavReg reg_nav_bcnav1(Sig::BDS_B1C, make_bcnav1);
const SelftestReg st_nav_bcnav1("nav_bcnav1", selftest);

}  // namespace nav_bcnav1_impl
}  // namespace

// ---- subframe 2 (Fig. 6-6, Tables 7-2, 7-5, 7-6, 7-8; offsets = tables/bcnav1_fields.csv) ----
void bcnav1_sf2_encode(const Bcnav1Sf2& f, uint8_t* b) {
    using namespace nav_bcnav1_impl;
    std::fill(b, b + 576, uint8_t{0});
    put_i(b, 0, 13, f.wn);
    put_i(b, 13, 8, f.how);
    put_i(b, 21, 10, f.iodc);
    put_i(b, 31, 8, f.iode);
    put(b, 39, 11, false, f.toe, 300);
    put_i(b, 50, 2, f.sat_type);
    put(b, 52, 26, true, f.da, p2(-9));
    put(b, 78, 25, true, f.adot, p2(-21));
    put(b, 103, 17, true, f.dn0 / PI, p2(-44));
    put(b, 120, 23, true, f.dn0dot / PI, p2(-57));
    put(b, 143, 33, true, f.m0 / PI, p2(-32));
    put(b, 176, 33, false, f.e, p2(-34));
    put(b, 209, 33, true, f.omega / PI, p2(-32));
    put(b, 242, 33, true, f.omega0 / PI, p2(-32));
    put(b, 275, 33, true, f.i0 / PI, p2(-32));
    put(b, 308, 19, true, f.omegadot / PI, p2(-44));
    put(b, 327, 15, true, f.idot / PI, p2(-44));
    put(b, 342, 16, true, f.cis, p2(-30));
    put(b, 358, 16, true, f.cic, p2(-30));
    put(b, 374, 24, true, f.crs, p2(-8));
    put(b, 398, 24, true, f.crc, p2(-8));
    put(b, 422, 21, true, f.cus, p2(-30));
    put(b, 443, 21, true, f.cuc, p2(-30));
    put(b, 464, 11, false, f.toc, 300);
    put(b, 475, 25, true, f.a0, p2(-34));
    put(b, 500, 22, true, f.a1, p2(-50));
    put(b, 522, 11, true, f.a2, p2(-66));
    put(b, 533, 12, true, f.tgd_b2ap, p2(-34));
    put(b, 545, 12, true, f.isc_b1cd, p2(-34));
    put(b, 557, 12, true, f.tgd_b1cp, p2(-34));
    // 569-575: reserved (0)
}

void bcnav1_sf2_decode(const uint8_t* b, Bcnav1Sf2* f) {
    using namespace nav_bcnav1_impl;
    f->wn = get_i(b, 0, 13);
    f->how = get_i(b, 13, 8);
    f->iodc = get_i(b, 21, 10);
    f->iode = get_i(b, 31, 8);
    f->toe = get(b, 39, 11, false, 300);
    f->sat_type = get_i(b, 50, 2);
    f->da = get(b, 52, 26, true, p2(-9));
    f->adot = get(b, 78, 25, true, p2(-21));
    f->dn0 = get(b, 103, 17, true, p2(-44)) * PI;
    f->dn0dot = get(b, 120, 23, true, p2(-57)) * PI;
    f->m0 = get(b, 143, 33, true, p2(-32)) * PI;
    f->e = get(b, 176, 33, false, p2(-34));
    f->omega = get(b, 209, 33, true, p2(-32)) * PI;
    f->omega0 = get(b, 242, 33, true, p2(-32)) * PI;
    f->i0 = get(b, 275, 33, true, p2(-32)) * PI;
    f->omegadot = get(b, 308, 19, true, p2(-44)) * PI;
    f->idot = get(b, 327, 15, true, p2(-44)) * PI;
    f->cis = get(b, 342, 16, true, p2(-30));
    f->cic = get(b, 358, 16, true, p2(-30));
    f->crs = get(b, 374, 24, true, p2(-8));
    f->crc = get(b, 398, 24, true, p2(-8));
    f->cus = get(b, 422, 21, true, p2(-30));
    f->cuc = get(b, 443, 21, true, p2(-30));
    f->toc = get(b, 464, 11, false, 300);
    f->a0 = get(b, 475, 25, true, p2(-34));
    f->a1 = get(b, 500, 22, true, p2(-50));
    f->a2 = get(b, 522, 11, true, p2(-66));
    f->tgd_b2ap = get(b, 533, 12, true, p2(-34));
    f->isc_b1cd = get(b, 545, 12, true, p2(-34));
    f->tgd_b1cp = get(b, 557, 12, true, p2(-34));
}

Eph bcnav1_eph(const Bcnav1Sf2& f, int key) {
    Eph e;
    e.key = key;
    e.sys = Sys::BDS;
    e.msg = EphMsg::BDS_BCNAV1;
    e.kind = Eph::Kind::KEPLER;
    e.geo = f.sat_type == BDS_SAT_GEO;
    e.toe = f.toe;
    e.toc = f.toc;
    e.sqrta = std::sqrt(std::max(0.0, bcnav1_aref(f.sat_type) + f.da));
    e.e = f.e;
    e.i0 = f.i0;
    e.omega0 = f.omega0;
    e.omega = f.omega;
    e.m0 = f.m0;
    e.dn = f.dn0;
    e.idot = f.idot;
    e.omegadot = f.omegadot;
    e.cuc = f.cuc;
    e.cus = f.cus;
    e.crc = f.crc;
    e.crs = f.crs;
    e.cic = f.cic;
    e.cis = f.cis;
    e.adot = f.adot;
    e.dndot = f.dn0dot;
    e.af0 = f.a0;
    e.af1 = f.a1;
    e.af2 = f.a2;
    e.tgd = f.tgd_b1cp;   // B1C pilot: dt_sv - TGD_B1Cp (eq. 7-4)
    e.week = f.wn;
    e.iode = f.iode;
    e.iodc = f.iodc;
    return e;
}

Bcnav1Sf2 bcnav1_sf2_of(const Eph& e, int sat_type, int wn, int how, int iodc, int iode, double tgd_b2ap, double isc_b1cd) {
    Bcnav1Sf2 f;
    f.wn = wn;
    f.how = how;
    f.iodc = iodc;
    f.iode = iode;
    f.sat_type = sat_type;
    f.toe = e.toe;
    f.da = e.sqrta * e.sqrta - bcnav1_aref(sat_type);
    f.adot = e.adot;
    f.dn0 = e.dn;
    f.dn0dot = e.dndot;
    f.m0 = e.m0;
    f.e = e.e;
    f.omega = e.omega;
    f.omega0 = e.omega0;
    f.i0 = e.i0;
    f.omegadot = e.omegadot;
    f.idot = e.idot;
    f.cis = e.cis;
    f.cic = e.cic;
    f.crs = e.crs;
    f.crc = e.crc;
    f.cus = e.cus;
    f.cuc = e.cuc;
    f.toc = e.toc;
    f.a0 = e.af0;
    f.a1 = e.af1;
    f.a2 = e.af2;
    f.tgd_b2ap = tgd_b2ap;
    f.isc_b1cd = isc_b1cd;
    f.tgd_b1cp = e.tgd;
    return f;
}

// ---- subframe 3 (Fig. 6-8 .. 6-11, 6-15 .. 6-21; Tables 7-10, 7-13, 7-16 .. 7-21) ----
void bcnav1_sf3_encode(const Bcnav1Sf3& p, uint8_t* b) {
    using namespace nav_bcnav1_impl;
    std::fill(b, b + 240, uint8_t{0});
    head_put(p, b);
    switch (p.page) {
    case 1:
        put_i(b, 15, 5, p.sisai_oe);
        put_i(b, 20, 22, p.sisai_oc);
        put(b, 42, 10, false, p.alpha[0], p2(-3));
        put(b, 52, 8, true, p.alpha[1], p2(-3));
        put(b, 60, 8, false, p.alpha[2], p2(-3));
        put(b, 68, 8, false, p.alpha[3], p2(-3));
        put(b, 76, 8, false, p.alpha[4], -p2(-3));   // printed as unsigned with scale -2^-3 (Table 7-10)
        for (int i = 5; i < 9; i++) put(b, 84 + 8 * (i - 5), 8, true, p.alpha[i], p2(-3));
        put(b, 116, 16, true, p.a0utc, p2(-35));
        put(b, 132, 13, true, p.a1utc, p2(-51));
        put(b, 145, 7, true, p.a2utc, p2(-68));
        put(b, 152, 8, true, p.dtls, 1);
        put(b, 160, 16, false, p.tot, 16);
        put_i(b, 176, 13, p.wnot);
        put_i(b, 189, 13, p.wnlsf);
        put_i(b, 202, 3, p.dn);
        put(b, 205, 8, true, p.dtlsf, 1);
        break;
    case 2:
        put_i(b, 15, 22, p.sisai_oc);
        put_i(b, 37, 13, p.wna);
        put(b, 50, 8, false, p.toa, 4096);
        for (int i = 0; i < 4 && i < p.n_alm; i++) reduced_put(p.alm[i], b, 58 + 38 * i);
        break;
    case 3:
        put_i(b, 15, 5, p.sisai_oe);
        put(b, 20, 16, false, p.t_eop, 16);
        put(b, 36, 21, true, p.pm_x, p2(-20));
        put(b, 57, 15, true, p.pm_xdot, p2(-21));
        put(b, 72, 21, true, p.pm_y, p2(-20));
        put(b, 93, 15, true, p.pm_ydot, p2(-21));
        put(b, 108, 31, true, p.dut1, p2(-24));
        put(b, 139, 19, true, p.dut1dot, p2(-25));
        put_i(b, 158, 3, p.bgto_id);
        put_i(b, 161, 13, p.bgto_wn);
        put(b, 174, 16, false, p.bgto_t0, 16);
        put(b, 190, 16, true, p.bgto_a0, p2(-35));
        put(b, 206, 13, true, p.bgto_a1, p2(-51));
        put(b, 219, 7, true, p.bgto_a2, p2(-68));
        break;
    case 4:
        if (p.n_alm >= 1) {
            const Bcnav1Alm& a = p.alm[0];
            put_i(b, 15, 22, p.sisai_oc);
            put_i(b, 37, 6, a.prn);
            put_i(b, 43, 2, a.sat_type);
            put_i(b, 45, 13, a.wna);
            put(b, 58, 8, false, a.toa, 4096);
            put(b, 66, 11, false, a.e, p2(-16));
            put(b, 77, 11, true, a.di / PI, p2(-14));
            put(b, 88, 17, false, a.sqrta, p2(-4));
            put(b, 105, 16, true, a.omega0 / PI, p2(-15));
            put(b, 121, 11, true, a.omegadot / PI, p2(-33));
            put(b, 132, 16, true, a.omega / PI, p2(-15));
            put(b, 148, 16, true, a.m0 / PI, p2(-15));
            put(b, 164, 11, true, a.af0, p2(-20));
            put(b, 175, 10, true, a.af1, p2(-37));
            put_i(b, 185, 8, a.health);
        }
        break;
    default: break;
    }
}

void bcnav1_sf3_decode(const uint8_t* b, Bcnav1Sf3* p) {
    using namespace nav_bcnav1_impl;
    *p = Bcnav1Sf3{};
    head_get(b, p);
    switch (p->page) {
    case 1:
        p->sisai_oe = get_i(b, 15, 5);
        p->sisai_oc = get_i(b, 20, 22);
        p->alpha[0] = get(b, 42, 10, false, p2(-3));
        p->alpha[1] = get(b, 52, 8, true, p2(-3));
        p->alpha[2] = get(b, 60, 8, false, p2(-3));
        p->alpha[3] = get(b, 68, 8, false, p2(-3));
        p->alpha[4] = get(b, 76, 8, false, -p2(-3));
        for (int i = 5; i < 9; i++) p->alpha[i] = get(b, 84 + 8 * (i - 5), 8, true, p2(-3));
        p->a0utc = get(b, 116, 16, true, p2(-35));
        p->a1utc = get(b, 132, 13, true, p2(-51));
        p->a2utc = get(b, 145, 7, true, p2(-68));
        p->dtls = static_cast<int>(bits_s(b, 152, 8));
        p->tot = get(b, 160, 16, false, 16);
        p->wnot = get_i(b, 176, 13);
        p->wnlsf = get_i(b, 189, 13);
        p->dn = get_i(b, 202, 3);
        p->dtlsf = static_cast<int>(bits_s(b, 205, 8));
        break;
    case 2:
        p->sisai_oc = get_i(b, 15, 22);
        p->wna = get_i(b, 37, 13);
        p->toa = get(b, 50, 8, false, 4096);
        p->n_alm = 4;
        for (int i = 0; i < 4; i++) {
            reduced_get(b, 58 + 38 * i, &p->alm[i]);
            p->alm[i].wna = p->wna;
            p->alm[i].toa = p->toa;
        }
        break;
    case 3:
        p->sisai_oe = get_i(b, 15, 5);
        p->t_eop = get(b, 20, 16, false, 16);
        p->pm_x = get(b, 36, 21, true, p2(-20));
        p->pm_xdot = get(b, 57, 15, true, p2(-21));
        p->pm_y = get(b, 72, 21, true, p2(-20));
        p->pm_ydot = get(b, 93, 15, true, p2(-21));
        p->dut1 = get(b, 108, 31, true, p2(-24));
        p->dut1dot = get(b, 139, 19, true, p2(-25));
        p->bgto_id = get_i(b, 158, 3);
        p->bgto_wn = get_i(b, 161, 13);
        p->bgto_t0 = get(b, 174, 16, false, 16);
        p->bgto_a0 = get(b, 190, 16, true, p2(-35));
        p->bgto_a1 = get(b, 206, 13, true, p2(-51));
        p->bgto_a2 = get(b, 219, 7, true, p2(-68));
        break;
    case 4: {
        p->sisai_oc = get_i(b, 15, 22);
        Bcnav1Alm& a = p->alm[0];
        p->n_alm = 1;
        a.midi = true;
        a.prn = get_i(b, 37, 6);
        a.sat_type = get_i(b, 43, 2);
        a.wna = get_i(b, 45, 13);
        a.toa = get(b, 58, 8, false, 4096);
        a.e = get(b, 66, 11, false, p2(-16));
        a.di = get(b, 77, 11, true, p2(-14)) * PI;
        a.sqrta = get(b, 88, 17, false, p2(-4));
        a.omega0 = get(b, 105, 16, true, p2(-15)) * PI;
        a.omegadot = get(b, 121, 11, true, p2(-33)) * PI;
        a.omega = get(b, 132, 16, true, p2(-15)) * PI;
        a.m0 = get(b, 148, 16, true, p2(-15)) * PI;
        a.af0 = get(b, 164, 11, true, p2(-20));
        a.af1 = get(b, 175, 10, true, p2(-37));
        a.health = get_i(b, 185, 8);
        p->wna = a.wna;
        p->toa = a.toa;
        break;
    }
    default: break;
    }
}

Eph bcnav1_alm_eph(const Bcnav1Alm& a, int key) {
    Eph e;
    e.key = key;
    e.sys = Sys::BDS;
    e.kind = Eph::Kind::KEPLER;
    e.geo = a.sat_type == BDS_SAT_GEO;
    e.toe = e.toc = a.toa;
    e.week = a.wna;
    e.sqrta = a.sqrta;
    e.e = a.e;
    // Table 7-15: i = i0 + delta_i, i0 = 0.30 pi (MEO / IGSO), 0 (GEO); the reduced
    // almanac's reference is 55 deg / 0 (7.10.2) - both as printed
    if (a.midi) e.i0 = (a.sat_type == BDS_SAT_GEO ? 0.0 : 0.30 * PI) + a.di;
    else e.i0 = a.sat_type == BDS_SAT_GEO ? 0.0 : 55.0 * PI / 180;
    e.omega0 = a.omega0;
    e.omegadot = a.omegadot;
    e.omega = a.omega;
    e.m0 = a.m0;
    e.af0 = a.af0;
    e.af1 = a.af1;
    e.health = a.health;
    return e;
}

}  // namespace gnss
