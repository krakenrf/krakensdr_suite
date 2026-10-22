#pragma once

// The signals the receiver knows (one table, SigDef), which of them a VFO's
// 2.4 MHz holds, and their spreading codes. The codes come from one file per
// system (codes_<sys>.cpp) that registers its generators with a CodeReg - no
// shared file changes when a system's codes are added:
//
//   // codes_gal.cpp
//   namespace gnss { namespace { namespace codes_gal_impl {
//   std::vector<int8_t> e1(int prn, bool pilot) { ... }        // +1 / -1, chip 0 first; empty = no such PRN
//   std::vector<int8_t> e1_sec(int prn, bool pilot) { ... }    // one chip per primary period; empty = none
//   bool selftest(std::string* why) { ... ICD check values ... }
//   void tune(SigDef& d) { d.sum_epochs = 2; }                  // (optional) this signal's tuning values
//   const CodeReg reg_codes_gal_e1(Sig::GAL_E1, e1, e1_sec);
//   const SigTuneReg tune_codes_gal_e1(Sig::GAL_E1, tune);
//   const SelftestReg st_codes_gal("codes_gal", selftest);
//   } } }
//
// Names: tools/gnss_gen.cpp is ONE translation unit that #includes plugin
// .cpp files, so their anonymous namespaces merge - keep a file's helpers in
// a namespace of its own (<file>_impl) and give its registrations unique names.
// A signal whose primary code generator isn't registered is not searched
// (code_available() false), nor is a PRN whose generator returns no code.
// Registration happens at static initialisation; the registries are
// function-local statics (the table is constant-initialised), so the order of
// the files doesn't matter.

#include "gnss.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace gnss {

// The rows are in this order (signals.cpp); new signals go at the end (the
// indexes key caches and registries)
enum class Sig : int {
    GPS_CA,    // GPS L1 C/A
    SBAS_L1,   // SBAS L1 (C/A family, 250 bit/s FEC-coded messages)
    QZS_CA,    // QZSS L1 C/A (PRN 193-202, GPS LNAV)
    GAL_E1,    // Galileo E1-B (data, I/NAV) + E1-C (pilot, CS25)
    BDS_B1C,   // BeiDou B1C data (B-CNAV1) + pilot (1800-chip secondary code)
    GPS_L1C,   // GPS L1C (pilot tracked beside the satellite's C/A)
    QZS_L1C,   // QZSS L1C
    BDS_B1I,   // BeiDou B1I (its own band: D1 with the NH code, D2 on the GEOs)
    GLO_G1,    // GLONASS L1OF (FDMA, its own band)
    IRN_L5,    // NavIC L5 SPS (its own band)
    QZS_CB,    // QZSS L1C/B: the C/A code (PRN 203-206) x BOC(1,1), LNAV - sent instead of L1C/A by QZS-1R / 6 / 7
    QZS_L1S,   // QZSS L1S (SLAS, C/A codes 184-189, SBAS-like 250 bit/s messages)
    IRN_L1,    // NavIC L1 SPS (NVS-01: BOC(1,1) data on Q + pilot on I with an 1800-chip overlay)
    COUNT
};
constexpr int NUM_SIG = static_cast<int>(Sig::COUNT);
inline int sig_index(Sig s) { return static_cast<int>(s); }

// BOC11: what a 2.4 MHz receiver sees of CBOC (Galileo E1), TMBOC (GPS /
// QZSS L1C), QMBOC (BeiDou B1C) and SBOC (NavIC L1): their BOC(6,1) part lies
// outside +-1.2 MHz
enum class Mod { BPSK, BOC11 };

// the acquisition's aid for a signal (receiver.hpp): NO = searched blind, as the
// GPS receiver this was (GPS C/A, SBAS - their output stays bit-identical); YES =
// aided when it can be - its Doppler predicted from an ephemeris / almanac and the
// receiver's position and time (a narrow, cheap search; a satellite below the
// horizon is not searched), or from the same satellite tracked on another signal;
// ONLY = searched only beside the same satellite on another signal (L1C: its C/A
// gives the Doppler); FIX = searched only once the receiver has its OWN fix and
// only around the Doppler its orbit predicts there (an ephemeris / almanac, else
// SigDef::nominal), never blind, never under the horizon - its list isn't even
// there before (GPS keeps its scheduler): an optional satellite that mustn't
// take the budget of a cold start (NavIC L1: NVS-01 alone, on one GEO slot)
enum class AcqAid { NO, YES, ONLY, FIX };

struct Eph;

struct SigDef {
    // ---- identity (a module's SigTuneReg can't change these) ----
    Sig sig;
    Sys sys;
    const char* name;            // "Galileo E1"
    const char* tag;             // short: "E1"; a satellite's second signal (not its ranging one) is named "G05-L1C"
    double carrier_hz;           // nominal RF; GLONASS: channel k = 0 (1602 MHz)
    double fdma_step_hz;         // GLONASS: carrier_hz + k * this (562.5 kHz); else 0
    double chip_hz;              // primary chips / s
    int chips;                   // primary code length
    int period_ms;               // one code period = one tracking epoch (1, 4, 10 ms)
    Mod mod;
    bool pilot;                  // a pilot component: the loops track it, the data component feeds the NavDec
    int key_off;                 // the satellite's key = sat_key(sys, prn + this): a signal on its own PRN numbers
                                 // (QZSS L1S 184 -> J02 = 194: +10). One no offset fits (QZSS L1C/B: 203 / 204 /
                                 // 205 / 206 = the C/A PRNs 196 / 197 / 200 / 201) takes a per-PRN map in
                                 // signals.cpp (KEY_MAP) instead, its row 0
    // ---- the rest: a module may tune its own row (SigTuneReg) ----
    bool bandlimit;              // tracked with the band-limited replica table (replica.hpp), not hard chips
    bool data;                   // a data component with a navigation message for its NavDec (L1C: false until a
                                 // CNAV-2 module - the acquisition then also searches the data code)
    int prn_lo, prn_hi;          // search range (GLONASS: the FDMA channels k); a PRN whose code
                                 // generator returns no code isn't searched
    bool in_pvt;                 // its pseudoranges go into the fix (SBAS, L1C, L1S: no)
    double max_off_hz;           // usable while |carrier - the VFO's RF| <= this (enough of the main lobe inside 2.4 MHz)
    // acquisition
    int acq_from_pass;           // searched from this pass on (SBAS: 1 - after the quick sweep)
    int acq_blocks_deep;         // blocks per search in passes >= 1 (0 = 8 x the pass's integration time)
    int acq_kc_max;              // coherent code periods per block at most (data / secondary code flips limit it)
    double retry_ms;             // a deep pass that missed it searches it again after this
    // tracking
    int sum_epochs;              // FLL-assist and phase-lock sums span this many epochs (<= 10 ms) once the
                                 // loops' prompt keeps its sign that long (a secondary code wiped, the symbols known)
    Sig noise_sig;               // the noise correlator's code: a code nobody sends ...
    int noise_prn;               // ... (0 = a fixed pseudo-random chip sequence, band-limited signals)
    double dll_d_chips;          // band-limited: early / late at +-this many chips (rounded to the table's 1/16 chip;
                                 // hard chips: +-1 sample)
    int sym_ms;                  // the loops' prompt keeps its sign at least this long before any wipe-off: the
                                 // data symbols of a signal without a pilot (SBAS 2, GLONASS 10 = the meander,
                                 // B1I 2 = D2; its NH code is a secondary code); 0 = a pilot (no data on it).
                                 // Its NavDec's sym_epochs() takes over once there is one
    bool data_quad;              // the data component in quadrature with the pilot (B1C, NavIC L1): D turned by -90 deg
    double loop_share;           // the loops' component's share of the signal's in-band power (the C/N0 reported
                                 // is the whole signal's: E1-C 0.5, the B1C / L1C pilot's BOC(1,1) 29/44 of 0.909)
    bool xc_lines;               // the cross-correlation guards: true = the C/A family's (lines 1 kHz apart, the
                                 // GPS thresholds - both signals must be such); false = the predicted cross-
                                 // correlation of the two codes themselves at their code offset and frequency
    double rep_bw_hz;            // band-limited: the replica keeps +-this around the VFO's centre (the 2.4 MHz band;
                                 // the real RTL's edge may want less - to be checked on recordings)
    Sig acq_with;                // searched in the acquisition list of this signal ...
    double acq_share;            // ... whose share of the acquisition budget this is (the leader's row counts)
    AcqAid acq_aid;
    // (not in the table's columns: these defaults, a module's SigTuneReg sets them)
    // a satellite's orbit before anything of it was decoded (a GEO's slot): fills *e (an
    // LNAV-type Kepler set, toe in GPS seconds of week) and returns the Doppler uncertainty
    // of what it predicts (Hz: the aided search's half span); 0 = none for this PRN
    double (*nominal)(int prn, Eph* e) = nullptr;
    // a 1 ms code with 20 ms symbols found in coarse bins (500 Hz: the interpolated peak up to
    // ~60 Hz off) gets its carrier refined from neighbouring periods before the pull-in (whose
    // 5 ms FLL holds +-50 Hz); a tracked channel with C/N0 but no phase lock for 3 s - a false
    // lock a multiple of 1 / 2T of the FLL's sums off - gets its carrier refined and moved
    // there (receiver.cpp, Receiver::false_lock; GPS / QZSS C/A get it beside other lists -
    // Receiver::pull_refine -, GPS + SBAS alone keep the GPS receiver's behaviour, bit-identical)
    bool pull_refine = false;
    // a second signal of one of its satellites (the spoofing check) counts only when the next
    // search of it - right after - finds it again where the first one did: with GEO / IGSO
    // satellites every other one's Doppler is inside the +-1.5 kHz search, the sum of their
    // cross-correlations gives one-off peaks over the threshold (NavIC: 3 in 900 s of a clean
    // sky, 6 PRNs on a real recording; GPS C/A keeps the one-search rule, bit-identical)
    bool second_twice = false;
};

const SigDef& sig_def(Sig s);
// a signal's tuning values (everything below "identity" in SigDef: acquisition,
// tracking, PRN range, in_pvt, data ...) changed by its module from its own file -
// applied at static initialisation, before anything reads the table. The identity
// fields are put back after the function (a module can't move a carrier or a code
// length). One module per row: two tuners of one row run in an unspecified order,
// so the self-test fails on it (as on two CodeRegs / NavRegs of one signal)
using SigTuneFn = void (*)(SigDef& d);
struct SigTuneReg {
    SigTuneReg(Sig s, SigTuneFn fn);
};
// the period in samples at FS (one tracking epoch)
inline int period_samples(const SigDef& d) { return static_cast<int>(FS * d.period_ms / 1000 + 0.5); }
// a satellite's carrier (GLONASS: channel k = prn)
inline double carrier_of(const SigDef& d, int prn) { return d.fdma_step_hz != 0 ? d.carrier_hz + prn * d.fdma_step_hz : d.carrier_hz; }
// the key of a satellite found by a search for prn of signal d (GLONASS: its FDMA
// channel's key; SigDef::key_off / signals.cpp's KEY_MAP: the satellite's own number)
int key_of(const SigDef& d, int prn);
bool carrier_in_band(const SigDef& d, double carrier_hz, double rf_hz);
// every signal with a carrier inside the VFO's band (rf_hz = the VFO's RF), whether
// its code is registered or not, in Sig order
std::vector<Sig> sigs_in_band(double rf_hz);
// FDMA signals: the channels k whose carrier is inside the band
std::vector<int> fdma_in_band(const SigDef& d, double rf_hz);

// The bands one VFO can sit on (the `band` option); fixed_freq_hz is L1's
struct Band {
    const char* key;
    const char* name;
    double centre_hz;
};
const std::vector<Band>& bands();
const Band* band_by_key(const std::string& key);

// ---- codes ----
using CodeFn = std::vector<int8_t> (*)(int prn, bool pilot);
struct CodeReg {
    // primary: the chips of the primary code, +1 / -1 (ICD logic 0 -> +1 unless
    // the ICD says otherwise), chip 0 first, empty for a PRN it doesn't know;
    // pilot = the pilot component's (signals with SigDef::pilot). secondary:
    // the secondary (overlay) code, one entry per primary period, or nullptr
    CodeReg(Sig s, CodeFn primary, CodeFn secondary = nullptr);
};
bool code_available(Sig s);
std::vector<int8_t> primary_code(Sig s, int prn, bool pilot = false);
std::vector<int8_t> secondary_code(Sig s, int prn, bool pilot = false);   // empty = none
// a GPS-family Gold code (G1 xor G2 delayed by g2_delay chips; IS-GPS-200
// 3.3.2.3): GPS / SBAS / QZSS C/A - codes_gps.cpp
std::vector<int8_t> gps_ca_gold(int g2_delay);

// ---- self-tests (ICD check values; run offline: GNSS_SELFTEST=1 decoder --file ...) ----
using SelftestFn = bool (*)(std::string* why);
struct SelftestReg {
    SelftestReg(const char* name, SelftestFn fn);
};
// runs every registered test; one line per test into *report; the failures' count
int run_selftests(std::vector<std::string>* report);

}  // namespace gnss
