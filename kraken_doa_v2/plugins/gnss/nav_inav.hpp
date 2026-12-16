#pragma once

// Galileo E1-B I/NAV (Galileo OS SIS ICD 2.1, section 6 of the research spec
// .tmp/gnss_research/galileo_e1/SPEC.md): the word field codec - shared by the
// decoder (nav_inav.cpp's NavDec) and the generator (tools/gen_gal.hpp) so the
// two can't drift apart - the Eph / almanac conversions, and the OSNMA
// receiver state (osnma.hpp) that every E1-B channel feeds.
//
// A 128-bit word is held as 128 bits (one 0/1 per uint8_t, bit 0 = the MSB of
// the 6-bit type, transmitted first) as every ICD table numbers it; pack() /
// unpack() (fec.hpp) move it to / from the 16-byte form the OSNMA engine takes.
// The page / sub-frame framing, the CS25 sync and the 250-symbol page part are
// the receiver's and fec.hpp's (INAV_SYNC, inav_part_*, inav_page_crc_ok).

#include "eph.hpp"
#include "osnma.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gnss {

struct NavCtx;   // navdec.hpp (osnma_tick's argument)

namespace inav {

constexpr int GAL_GPS_WEEK_OFF = 1024;   // GST week 0 began 1999-08-22 = GPS week 1024
constexpr double A_NOMINAL = 29600000.0;  // almanac / reduced-CED reference semi-major axis (Table 66)
constexpr double I_NOMINAL = 56.0;        // nominal inclination (deg)

// the ephemeris + clock as words 1-5 carry them, in physical units (s, m, rad);
// angles are the ICD's semi-circles times pi
struct Ephem {
    int iodnav = 0;
    double toe = 0, toc = 0;              // GST seconds of week
    double sqrta = 0, e = 0, i0 = 0, omega0 = 0, omega = 0, m0 = 0, dn = 0, idot = 0, omegadot = 0;
    double cuc = 0, cus = 0, crc = 0, crs = 0, cic = 0, cis = 0;
    double af0 = 0, af1 = 0, af2 = 0;
    double bgd_e1e5a = 0, bgd_e1e5b = 0;  // BGD(E1,E5a) for F/NAV, BGD(E1,E5b) for the I/NAV E1 user
    int sisa = 107;                       // SISA(E1,E5b) index (word 3)
    int svid = 0;                         // word 4 SVID
    int e5b_hs = 0, e1b_hs = 0, e5b_dvs = 0, e1b_dvs = 0;   // word 5 health / data validity
    int wn = 0;                           // GST week (word 5 / 0 / 6)
    double tow = 0;                       // GST TOW of the even part carrying word 5 (information only)
};
// ionosphere (word 5): Az = ai0 + ai1 MODIP + ai2 MODIP^2 (sfu), SF1..SF5 storm flags
struct Iono {
    bool ok = false;
    double ai0 = 0, ai1 = 0, ai2 = 0;
    int sf[5] = {};
};
// GST-UTC (word 6) and GST-GPS (word 10) - the fractional system-time relations
struct Utc {
    bool ok = false;
    double a0 = 0, a1 = 0;
    int dtls = 0, t0t = 0, wn0t = 0, wnlsf = 0, dn = 0, dtlsf = 0;
};
struct Ggto {
    bool ok = false;
    double a0g = 0, a1g = 0;
    int t0g = 0, wn0g = 0;
};
// one almanac satellite (words 7-10), in physical units; dsqrta / di relative to
// the nominal sqrt(A) / i (Table 84)
struct Alm {
    bool ok = false;
    int svid = 0;
    double dsqrta = 0, e = 0, omega = 0, di = 0, omega0 = 0, omegadot = 0, m0 = 0, af0 = 0, af1 = 0;
    int e5b_hs = 0, e1b_hs = 0;
    int ioda = 0, wna = 0;
    double t0a = 0;
};

// everything a satellite broadcasts: the generator's encoder input
struct Message {
    Ephem eph;
    Iono iono;
    Utc utc;
    Ggto ggto;
    Alm alm[37];          // index = SVID 1..36 (0 unused)
};

// Word codec (the 128-bit word as 128 bits). encode_word fills w from the
// message for `wt`; the generator schedules word types per Table 38. The
// almanac words 7-10 carry three satellites across a 24-sub-frame frame:
// (sv1, sv2, sv3) are the SVIDs of this triple, chosen by the generator.
void encode_word(int wt, const Message& m, int sv1, int sv2, int sv3, uint8_t w128[128]);

// Decoders of the words the receiver reads (128 bits in). Each returns true
// and fills the field set when `wt` matches.
bool decode_eph(const uint8_t w1[128], const uint8_t w2[128], const uint8_t w3[128], const uint8_t w4[128], Ephem* e);
bool decode_word5(const uint8_t w5[128], Ephem* e, Iono* io);   // BGD / health / GST + ionosphere
bool decode_word6(const uint8_t w6[128], Utc* u, int* tow);
bool decode_word10(const uint8_t w10[128], Ggto* g);
bool decode_word0(const uint8_t w0[128], int* wn, int* tow);    // spare word: GST when time field = '10'
// the almanac (Table 39): SV1 = words 7 + 8 of a sub-frame, SV2 = word 8 + word 9 of the NEXT
// sub-frame, SV3 = words 9 + 10 of that one (t0a / WNa: SV1 from word 7, SV2 and SV3 from word 9).
// decode_alm_sv(1 | 2 | 3, the pair's earlier word, the later, a): false unless the types and the
// pair's IODa fit. decode_alm: the four words of ONE batch (7 + 8 and the 9 + 10 after them)
bool decode_alm_sv(int sv, const uint8_t wa[128], const uint8_t wb[128], Alm* a);
bool decode_alm(const uint8_t w7[128], const uint8_t w8[128], const uint8_t w9[128], const uint8_t w10[128], Alm a[3]);
int word_type(const uint8_t w[128]);

// the Eph (eph.hpp) the ephemeris flies (Galileo Kepler constants; the E1 user's
// BGD(E1,E5b) as tgd); week = the GST week of toe (Eph::week: the system's own)
Eph to_eph(const Ephem& e, int key, int gal_week);
// the Eph of an almanac satellite (the aided acquisition); gal_week = the week t0a is in
Eph alm_to_eph(const Alm& a, int key, int gal_week);

// the ephemeris fields as integers (the message's LSBs) for the tests' field-by-field
// comparison with the generator (the decoder's debug log, the sidecar's "eph")
std::string fields_text(const Ephem& e);

// ---- OSNMA receiver state: one osnma::Engine per NavCtx (osnma_state(ctx): a KEPT state - a
// receiver reset, a retune, keeps the public key / TESLA chain learnt, which another DSM-PKR
// renews only every few hours), fed by every E1-B channel's Inav decoder, read by the fix /
// the spoofing checks ----
struct OsnmaState {
    std::unique_ptr<osnma::Engine> eng;   // built on first use from the osnma_root option
    std::string root_opt;                 // the osnma_root option it was built with
    std::vector<std::string> roots_hex;   // its Merkle roots ([0] = the compiled-in operational one)
    std::map<std::string, int> pkid_floor;   // root (hex) -> the PKID in force when an engine was replaced
    bool authenticated = false;           // a satellite's navigation data in use is authenticated now
    int sv_auth = 0;                      // ... how many (the decoders' verdicts, a fact)
    int64_t last_sf = -1;                 // the engine's newest processed sub-frame (GST)
    // the decoders' verdicts: PRN -> (auth +1 / 0 / -1, or 2 = re-verifying a new data set after an
    // authenticated one - not authenticated; the Host time it was given)
    std::map<int, std::pair<int, double>> sat_auth;
    // osnma_tick's bookkeeping for the "absent" sign and the held findings
    int64_t sf_prev = -1;
    double sf_t = -1e9;                   // when a new sub-frame was last processed
    int no_osnma_sfs = 0;                 // processed sub-frames in a row without OSNMA
    double chain_t = -1;                  // since when the broadcast chain is in force
    double seen_t = -1e9;                 // OSNMA last received in force
    double auth_t = -1e9;                 // a satellite last authenticated
    int64_t keys_prev = -1;               // the engine's verified TESLA keys at the last tick ...
    double key_t = -1e9;                  // ... when that count last grew (a key arrived) ...
    double key_run_t = -1e9;              // ... and since when keys keep arriving (gaps < KEY_GAP_S)
    // the engine's withheld / lost counters (Summary) at each of the last sub-frames processed: the
    // window of the "withheld" test
    struct SfMark {
        int64_t osn = 0, held = 0, lost = 0;
        std::array<int64_t, 15> slot{};
    };
    std::deque<SfMark> sf_marks;
    double repeat_note_t = -1e9;          // the last "still broadcast" note
    bool nmt_noted = false;
    // a DSM-PKR whose Merkle proof matches none of the roots: a tree this receiver doesn't know (the
    // one in force before / after a renewal) - a note, not a finding: a forged one can't pass the proof
    // either, so it can't do harm (genuine December 2023 data under the tree before 2024-01-15: a
    // weight-3 finding 40,000 times, SPOOFING LIKELY for 4 days)
    bool pkr_unknown = false;
    double pkr_note_t = -1e9;
    struct Held {
        std::string check;
        int key = 0, weight = 0;
        std::string text;
        double until = 0;
    };
    std::vector<Held> held;               // findings kept alive (a failure seen once a sub-frame / once)
    OsnmaState();
    ~OsnmaState();
};
OsnmaState& osnma_state(NavCtx& ctx);
const OsnmaState* find_osnma(const NavCtx& ctx);
bool osnma_off(const NavCtx& ctx);   // the osnma option is 0
// For the receiver's slot choice (a Galileo satellite's worth = ranging + the OSNMA data it sends):
// sends_osnma: Galileo PRN prn sends OSNMA - 1 yes, 0 no, -1 not known yet (its first page with a
// non-zero OSNMA field says yes, 8 nominal pages without say no: give a newly acquired Galileo
// satellite ~20 s of pages before judging it useless for data; known across a loss of its signal).
// osnma_needs_data: 0 = none (osnma=0), 1 = the TESLA chain is in force and keys keep coming (one or
// two senders suffice), 2 = every sender helps (no public key, no chain, stale status, keys stopped;
// also before the engine is built). Both cheap and const.
int sends_osnma(const NavCtx& ctx, int prn);
int osnma_needs_data(const NavCtx& ctx);
// the osnma_root option changed (ctx.opt holds the new value): the engine is rebuilt with the new
// roots at the next page, the PKID in force kept as its root's floor ([RG] 4.2.2)
void osnma_root_changed(NavCtx& ctx);

// Drain the OSNMA engine's events (-> ctx->notes), its spoofing findings (-> ctx->hints,
// weighted: a failed tag / key / DSM is strong, held while the failure recurs), and refresh
// the facts snapshot (`facts` <- the "OSNMA" lines). Call once per second from decoder.cpp; a
// no-op without an engine. `galileo` = Galileo satellites are tracked: an "OSNMA absent" sign
// when, with a usable receiver time, OSNMA is broadcast but nothing authenticates for minutes,
// or OSNMA received before is gone from every satellite.
void osnma_tick(NavCtx& ctx, bool galileo, std::vector<std::pair<std::string, std::string>>* facts);

}  // namespace inav
}  // namespace gnss
