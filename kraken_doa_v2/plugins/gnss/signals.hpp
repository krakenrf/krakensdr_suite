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

enum class Sig : int { GPS_CA, SBAS_L1, QZS_CA, GAL_E1, BDS_B1C, GPS_L1C, QZS_L1C, BDS_B1I, GLO_G1, IRN_L5, COUNT };
constexpr int NUM_SIG = static_cast<int>(Sig::COUNT);
inline int sig_index(Sig s) { return static_cast<int>(s); }

// BOC11: what a 2.4 MHz receiver sees of CBOC (Galileo E1), TMBOC (GPS /
// QZSS L1C) and QMBOC (BeiDou B1C): their BOC(6,1) part lies outside +-1.2 MHz
enum class Mod { BPSK, BOC11 };

struct SigDef {
    Sig sig;
    Sys sys;
    const char* name;            // "Galileo E1"
    double carrier_hz;           // nominal RF; GLONASS: channel k = 0 (1602 MHz)
    double fdma_step_hz;         // GLONASS: carrier_hz + k * this (562.5 kHz); else 0
    double chip_hz;              // primary chips / s
    int chips;                   // primary code length
    int period_ms;               // one code period = one tracking epoch (1, 4, 10 ms)
    Mod mod;
    bool bandlimit;              // tracked with the band-limited replica table (replica.hpp), not hard chips
    bool pilot;                  // a pilot component: the loops track it, the data component feeds the NavDec
    bool data;                   // a data component with a navigation message (L1C: false - presence, C/N0, DoA only)
    int prn_lo, prn_hi;          // search range (GLONASS: the FDMA channels k)
    bool in_pvt;                 // its pseudoranges go into the fix (SBAS, L1C: no)
    double max_off_hz;           // usable while |carrier - the VFO's RF| <= this (enough of the main lobe inside 2.4 MHz)
    // acquisition
    int acq_from_pass;           // searched from this pass on (SBAS: 1 - after the quick sweep)
    int acq_blocks_deep;         // blocks per search in passes >= 1 (0 = the receiver's 8; SBAS 20)
    int acq_kc_max;              // coherent code periods per block at most (data / secondary code flips limit it)
    double retry_ms;             // a deep pass that missed it searches it again after this
    // tracking
    int sum_epochs;              // FLL-assist and phase-lock sums span this many epochs (<= 10 ms) once the
                                 // loops' prompt keeps its sign that long (a secondary code wiped, the symbols known)
    Sig noise_sig;               // the noise correlator's code: a code nobody sends ...
    int noise_prn;               // ... (0 = a fixed pseudo-random chip sequence, band-limited signals)
    double dll_d_chips;          // band-limited: early / late at +-this many chips (hard chips: +-1 sample)
    int sym_ms;                  // the loops' prompt keeps its sign at least this long before any wipe-off: the
                                 // data symbols of a signal without a pilot (SBAS 2, GLONASS 10 = the meander,
                                 // B1I 2 = D2; its NH code is a secondary code); 0 = a pilot (no data on it).
                                 // Its NavDec's sym_epochs() takes over once there is one
    bool data_quad;              // the data component in quadrature with the pilot (B1C): D turned by -90 deg
    double loop_share;           // the loops' component's share of the signal's power (C/N0 = the whole signal's)
    double xcorr_db;             // how far under its peak a code of this family correlates with another (the
                                 // cross-correlation guards; C/A 21 dB, longer codes more)
    double rep_bw_hz;            // band-limited: the replica keeps +-this around the carrier (the 2.4 MHz band)
    Sig acq_with;                // searched in the acquisition list of this signal (the C/A family: GPS_CA) ...
    double acq_share;            // ... whose share of the acquisition budget this is (the leader's row counts)
};

const SigDef& sig_def(Sig s);
// a signal's tuning values (acquisition / tracking, never its identity: carrier,
// codes, PRNs) changed by its module from its own file - applied at static
// initialisation, before anything reads the table
using SigTuneFn = void (*)(SigDef& d);
struct SigTuneReg {
    SigTuneReg(Sig s, SigTuneFn fn);
};
// the period in samples at FS (one tracking epoch)
inline int period_samples(const SigDef& d) { return static_cast<int>(FS * d.period_ms / 1000 + 0.5); }
// a satellite's carrier (GLONASS: channel k = prn)
inline double carrier_of(const SigDef& d, int prn) { return d.fdma_step_hz != 0 ? d.carrier_hz + prn * d.fdma_step_hz : d.carrier_hz; }
// the key of a satellite found by a search for prn of signal d (GLONASS: its FDMA channel's key)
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
