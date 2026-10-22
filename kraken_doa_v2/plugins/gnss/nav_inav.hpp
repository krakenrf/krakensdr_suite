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
bool decode_alm(const uint8_t w7[128], const uint8_t w8[128], const uint8_t w9[128], const uint8_t w10[128], Alm a[3]);
int word_type(const uint8_t w[128]);

// the Eph (eph.hpp) the ephemeris flies (Galileo Kepler constants; the E1 user's
// BGD(E1,E5b) as tgd); week = the GPS week of toe
Eph to_eph(const Ephem& e, int key, int gal_week);
// the Eph of an almanac satellite (the aided acquisition); gal_week = the week t0a is in
Eph alm_to_eph(const Alm& a, int key, int gal_week);

// the ephemeris fields as integers (the message's LSBs) for the tests' field-by-field
// comparison with the generator (the decoder's debug log, the sidecar's "eph")
std::string fields_text(const Ephem& e);

// ---- OSNMA receiver state: one osnma::Engine per NavCtx (ctx->state<OsnmaState>()),
// fed by every E1-B channel's Inav decoder, read by the fix / the spoofing checks ----
struct OsnmaState {
    std::unique_ptr<osnma::Engine> eng;   // built on first use (reads the osnma_root option)
    bool off = false;                     // osnma option 0: not run
    std::string root_hex;                 // the root it was built with ("" = compiled-in operational)
    bool authenticated = false;           // at least one satellite's ADKD-0 data is authenticated now
    int sv_auth = 0;                      // satellites authenticated in the last 10 min (a fact)
    int64_t last_sf = -1;                 // its newest processed sub-frame (GST)
    OsnmaState();
    ~OsnmaState();
};

// Drain the OSNMA engine's events (-> ctx->notes), its spoofing findings (-> ctx->hints,
// weighted: a failed tag / key is strong), and refresh the facts snapshot (`facts` <- the
// "OSNMA" lines). Call once per second from decoder.cpp; a no-op without an engine. `galileo`
// = Galileo satellites are tracked; `authed_any` = any satellite authenticated now (an
// "OSNMA expected but absent" hint when Galileo is tracked, OSNMA was broadcast and nothing
// authenticates).
void osnma_tick(NavCtx& ctx, bool galileo, std::vector<std::pair<std::string, std::string>>* facts);

}  // namespace inav
}  // namespace gnss
