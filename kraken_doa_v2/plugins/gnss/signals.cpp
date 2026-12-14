// The signal table, the bands, the code / self-test / tuning registries (signals.hpp)

#include "signals.hpp"

#include <cmath>

namespace gnss {

namespace {
namespace signals_impl {

constexpr double B1I_HZ = 1561.098e6;   // 1526 x 1.023 MHz (BDS-SIS-ICD-B1I 4.2.1)
constexpr double G1_HZ = 1602.0e6;      // GLONASS ICD 5.1 3.3.1.1: 1602 MHz + k x 562.5 kHz
constexpr double L5_HZ = 1176.45e6;     // NavIC SPS ICD 1.1: L5 1176.45 MHz

// Parameters from the public ICDs (IS-GPS-200, RTCA DO-229 / SBAS SIS, IS-QZSS-PNT,
// Galileo OS SIS ICD 2.1, BDS-SIS-ICD-B1C 1.0 / -B1I 3.0, IS-GPS-800, GLONASS ICD
// 5.1, NavIC SPS ICD 1.1 / L1 SPS ICD) and the research notes
// (.tmp/gnss_research/<family>/SPEC.md). The column order is SigDef's; the rows
// are in Sig order (checked by the self-test). Not const: a module's SigTuneReg
// changes its own row's tuning values at static initialisation (constinit: the
// table is filled before any of that runs).
//   tag: a second signal's name suffix; key: SigDef::key_off; bl: band-limited replica
//   from / blk / kc / retry: acquisition (first pass, deep blocks, coherent periods, retry ms)
//   sum: coherent epochs once the sign is steady; noise / np: the noise correlator's code
//   dll_d: E / L (chips); sym: the loops' prompt's shortest steady stretch (ms; 0 = a pilot)
//   quad: data in quadrature with the pilot; share: the loops' component's in-band power share
//   xcl: the C/A family's line-based cross-correlation guards; bw: the replica's half band
//   list / ls: the acquisition list (budget share) it is searched in; aid: AcqAid
// Row notes (the research's numbers):
// - SBAS / L1S: geostationary / few, seldom weak - from the second pass, 20 x 1 ms; 500 symbols / s
// - E1: E1-B (data, I/NAV 250 sps) + E1-C (pilot, CS25: 8 ms sums once it is wiped), in phase
// - B1C: data (B-CNAV1, 100 sps) on I, the pilot's BOC(1,1) (1800-chip secondary code) on Q;
//   in band: pilot 29/44, data 1/4 of the power (QMBOC's BOC(6,1) part is outside 2.4 MHz)
// - L1C (GPS / QZSS): pilot + data in phase, pilot 75 % (-1.07 / -5.26 dB vs C/A in band);
//   data false until a CNAV-2 decoder; searched only beside the satellite's C/A (AcqAid::ONLY)
// - B1I: BPSK(2), its main lobe wider than 2.4 MHz - band-limited; D1: NH code (a secondary code:
//   20 ms bits once it is wiped), D2 (GEO): 500 symbols / s, no NH
// - GLONASS: one 511-chip code for every satellite, FDMA (k -7..+6, +7 on a test satellite);
//   10 ms meander + 50 bit/s: a 5 ms coherent block holds a meander edge in half of them
// - QZSS L1C/B: the C/A code (PRN 203-206) x BOC(1,1), LNAV, sent instead of the satellite's L1C/A
//   (the two never at once); its key: KEY_MAP below (203 / 204 / 205 / 206 = QZS-1R / 5 / 6 / 7)
// - QZSS L1S: C/A codes 184-189 of QZS-2 / 4 / 1R / 3 - their keys = the satellites' C/A PRNs
//   194 / 195 / 196 / 199 (PRN + 10)
// - NavIC L1 (NVS-01 only, its transmission unconfirmed in 2026): SBOC, pilot on I, data on Q,
//   in band pilot 6/11, data 4/11
// - E / L of the BOC rows at +-0.125 chip (2 table entries): inside the main peak (<= 0.3 chip total)
//                       sig           sys        name               tag      carrier  fdma     chip_hz  chips  ms  mod         pilot  key  bl     data   prn       pvt    max_off  from blk kc  retry   sum noise          np  dll_d  sym quad   share  xcl    bw     list          ls    aid
constinit SigDef SIGS[NUM_SIG] = {
    {Sig::GPS_CA,  Sys::GPS,  "GPS L1 C/A",      "C/A",   L1_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, 0,   false, true,  1,   32,  true,  0.69e6, 0, 0,  10, 20000, 10, Sig::GPS_CA,  36, 0,     20, false, 1,     true,  1.2e6, Sig::GPS_CA,  2,    AcqAid::NO},
    {Sig::SBAS_L1, Sys::SBAS, "SBAS L1",         "L1",    L1_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, 0,   false, true,  120, 158, false, 0.69e6, 1, 20, 1,  60000, 2,  Sig::GPS_CA,  36, 0,     2,  false, 1,     true,  1.2e6, Sig::GPS_CA,  2,    AcqAid::NO},
    {Sig::QZS_CA,  Sys::QZSS, "QZSS L1 C/A",     "C/A",   L1_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, 0,   false, true,  193, 202, true,  0.69e6, 0, 0,  10, 20000, 10, Sig::GPS_CA,  36, 0,     20, false, 1,     true,  1.2e6, Sig::QZS_CA,  0.5,  AcqAid::YES},
    {Sig::GAL_E1,  Sys::GAL,  "Galileo E1",      "E1",    L1_HZ,   0,       1.023e6, 4092,  4, Mod::BOC11, true,  0,   true,  true,  1,   36,  true,  0.18e6, 0, 0,  1,  20000, 2,  Sig::GAL_E1,  0,  0.125, 0,  false, 0.5,   false, 1.2e6, Sig::GAL_E1,  1,    AcqAid::YES},
    {Sig::BDS_B1C, Sys::BDS,  "BeiDou B1C",      "B1C",   L1_HZ,   0,       1.023e6, 10230, 10, Mod::BOC11, true, 0,   true,  true,  1,   63,  true,  0.18e6, 0, 0,  1,  20000, 1,  Sig::BDS_B1C, 0,  0.125, 0,  true,  0.725, false, 1.2e6, Sig::BDS_B1C, 1,    AcqAid::YES},
    {Sig::GPS_L1C, Sys::GPS,  "GPS L1C",         "L1C",   L1_HZ,   0,       1.023e6, 10230, 10, Mod::BOC11, true, 0,   true,  false, 1,   32,  false, 0.18e6, 0, 0,  1,  20000, 1,  Sig::GPS_L1C, 0,  0.125, 0,  false, 0.725, false, 1.2e6, Sig::GPS_L1C, 0.5,  AcqAid::ONLY},
    {Sig::QZS_L1C, Sys::QZSS, "QZSS L1C",        "L1C",   L1_HZ,   0,       1.023e6, 10230, 10, Mod::BOC11, true, 0,   true,  false, 193, 202, false, 0.18e6, 0, 0,  1,  20000, 1,  Sig::QZS_L1C, 0,  0.125, 0,  false, 0.725, false, 1.2e6, Sig::GPS_L1C, 0.5,  AcqAid::ONLY},
    {Sig::BDS_B1I, Sys::BDS,  "BeiDou B1I",      "B1I",   B1I_HZ,  0,       2.046e6, 2046,  1, Mod::BPSK,  false, 0,   true,  true,  1,   63,  true,  0.2e6,  0, 0,  1,  20000, 10, Sig::BDS_B1I, 0,  0.25,  2,  false, 1,     false, 1.2e6, Sig::BDS_B1I, 1,    AcqAid::YES},
    {Sig::GLO_G1,  Sys::GLO,  "GLONASS L1OF",    "L1OF",  G1_HZ,   562.5e3, 0.511e6, 511,   1, Mod::BPSK,  false, 0,   false, true,  -7,  7,   true,  0.85e6, 0, 0,  5,  20000, 10, Sig::GPS_CA,  36, 0,     10, false, 1,     false, 1.2e6, Sig::GLO_G1,  1,    AcqAid::YES},
    {Sig::IRN_L5,  Sys::IRN,  "NavIC L5 SPS",    "L5",    L5_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, 0,   false, true,  1,   14,  true,  0.69e6, 0, 0,  10, 20000, 10, Sig::GPS_CA,  36, 0,     20, false, 1,     true,  1.2e6, Sig::IRN_L5,  1,    AcqAid::YES},
    {Sig::QZS_CB,  Sys::QZSS, "QZSS L1C/B",      "L1C/B", L1_HZ,   0,       1.023e6, 1023,  1, Mod::BOC11, false, 0,   true,  true,  203, 206, true,  0.18e6, 0, 0,  10, 20000, 10, Sig::QZS_CB,  0,  0.125, 20, false, 1,     false, 1.2e6, Sig::QZS_CA,  0.5,  AcqAid::YES},
    {Sig::QZS_L1S, Sys::QZSS, "QZSS L1S",        "L1S",   L1_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, 10,  false, true,  184, 189, false, 0.69e6, 1, 20, 1,  60000, 2,  Sig::GPS_CA,  36, 0,     2,  false, 1,     true,  1.2e6, Sig::QZS_CA,  0.5,  AcqAid::YES},
    {Sig::IRN_L1,  Sys::IRN,  "NavIC L1 SPS",    "L1",    L1_HZ,   0,       1.023e6, 10230, 10, Mod::BOC11, true, 0,   true,  true,  1,   14,  true,  0.18e6, 0, 0,  1,  20000, 1,  Sig::IRN_L1,  0,  0.125, 0,  true,  0.6,   false, 1.2e6, Sig::IRN_L1,  0.25, AcqAid::YES},
};

// a signal whose satellites' keys no one offset gives (SigDef::key_off): per PRN
// the satellite's own (its C/A PRN). QZSS L1C/B (IS-QZSS-PNT Table 3.2.1-1, the
// research's 3.1 / 3.3): 203 QZS-1R = C/A 196, 204 QZS-5 = 197, 205 QZS-6 = 200,
// 206 QZS-7 = 201 - with -7 QZS-6 became J06 and QZS-7 QZS-3's J07
struct KeyMap {
    Sig sig;
    int prn, num;
};
constexpr KeyMap KEY_MAP[] = {
    {Sig::QZS_CB, 203, 196}, {Sig::QZS_CB, 204, 197}, {Sig::QZS_CB, 205, 200}, {Sig::QZS_CB, 206, 201},
};

struct CodeEntry {
    CodeFn primary = nullptr, secondary = nullptr;
    int regs = 0;   // CodeRegs of the signal (the self-test refuses two: which one won would be the link order's)
};
CodeEntry* code_table() {
    static CodeEntry t[NUM_SIG];
    return t;
}
int* tune_count() {   // SigTuneRegs per row (one module per row)
    static int t[NUM_SIG] = {};
    return t;
}
struct TestEntry {
    const char* name;
    SelftestFn fn;
};
std::vector<TestEntry>& test_table() {
    static std::vector<TestEntry> v;
    return v;
}

// the table's own consistency: rows in Sig order, chips / chip rate = the period,
// every acquisition list led by a signal that is its own leader
bool selftest(std::string* why) {
    for (int i = 0; i < NUM_SIG; i++) {
        const SigDef& d = SIGS[i];
        if (sig_index(d.sig) != i) {
            *why = std::string(d.name) + ": row out of order";
            return false;
        }
        if (std::fabs(d.chips / d.chip_hz * 1000 - d.period_ms) > 1e-9) {
            *why = std::string(d.name) + ": chips / chip rate is not the period";
            return false;
        }
        if (period_samples(d) * d.chip_hz != FS * d.chips) {
            *why = std::string(d.name) + ": the period is not a whole number of samples";
            return false;
        }
        if (SIGS[sig_index(d.acq_with)].acq_with != d.acq_with) {
            *why = std::string(d.name) + ": its acquisition list's leader is in another list";
            return false;
        }
        if (d.pilot ? d.sym_ms != 0 : d.sym_ms <= 0) {
            *why = std::string(d.name) + ": sym_ms is for the data symbols of a signal without a pilot";
            return false;
        }
        // the noise correlator's table must be read at the loops' table's index
        const SigDef& nd = SIGS[sig_index(d.noise_sig)];
        if (d.bandlimit && (d.noise_prn != 0 || nd.chips != d.chips)) {
            *why = std::string(d.name) + ": a band-limited signal's noise code is a pseudo-random one of its length (noise_prn 0)";
            return false;
        }
        if (!d.tag || !*d.tag || d.loop_share <= 0 || d.loop_share > 1 || (!d.pilot && d.data_quad) || d.prn_lo > d.prn_hi) {
            *why = std::string(d.name) + ": tag / loop share / data_quad / PRN range";
            return false;
        }
        // searched only beside the satellite's other signal, which ranges: this one can't
        // (the acquisition skips a satellite tracked on a ranging signal for another ranging
        // one - QZSS C/A or C/B -, and two rows / talkers would carry one name)
        if (d.acq_aid == AcqAid::ONLY && d.in_pvt) {
            *why = std::string(d.name) + ": a signal searched only beside another (AcqAid::ONLY) must keep in_pvt false";
            return false;
        }
        if (code_table()[i].regs > 1 || tune_count()[i] > 1) {
            *why = std::string(d.name) + (code_table()[i].regs > 1 ? ": two CodeRegs" : ": two SigTuneRegs") +
                   " (which one counts would be the link order's)";
            return false;
        }
    }
    // the per-PRN keys: inside the signal's PRN range, onto a PRN of a ranging signal of its
    // system that names its satellites by its own PRNs (QZSS C/A), one satellite each
    for (const KeyMap& k : KEY_MAP) {
        const SigDef& d = SIGS[sig_index(k.sig)];
        bool twice = false, onto = false;
        for (const KeyMap& o : KEY_MAP) twice = twice || (&o != &k && o.sig == k.sig && (o.prn == k.prn || o.num == k.num));
        for (const SigDef& o : SIGS) onto = onto || (o.sig != k.sig && o.sys == d.sys && o.in_pvt && o.key_off == 0 && k.num >= o.prn_lo && k.num <= o.prn_hi);
        if (k.prn < d.prn_lo || k.prn > d.prn_hi || twice || !onto || key_of(d, k.prn) != sat_key(d.sys, k.num)) {
            *why = std::string(d.name) + ": KEY_MAP entry for PRN " + std::to_string(k.prn);
            return false;
        }
    }
    *why = std::to_string(NUM_SIG) + " signals";
    return true;
}
const SelftestReg st_signals("signals", selftest);

}  // namespace signals_impl
}  // namespace

const SigDef& sig_def(Sig s) { return signals_impl::SIGS[sig_index(s)]; }

SigTuneReg::SigTuneReg(Sig s, SigTuneFn fn) {
    if (!fn) return;
    signals_impl::tune_count()[sig_index(s)]++;
    SigDef& d = signals_impl::SIGS[sig_index(s)];
    const SigDef id = d;
    fn(d);
    // the identity stays the ICD's (signals.hpp)
    d.sig = id.sig;
    d.sys = id.sys;
    d.name = id.name;
    d.tag = id.tag;
    d.carrier_hz = id.carrier_hz;
    d.fdma_step_hz = id.fdma_step_hz;
    d.chip_hz = id.chip_hz;
    d.chips = id.chips;
    d.period_ms = id.period_ms;
    d.mod = id.mod;
    d.pilot = id.pilot;
    d.key_off = id.key_off;
}

int key_of(const SigDef& d, int prn) {
    if (d.sys == Sys::GLO) return glo_fcn_key(prn);
    for (const signals_impl::KeyMap& k : signals_impl::KEY_MAP)
        if (k.sig == d.sig && k.prn == prn) return sat_key(d.sys, k.num);
    return sat_key(d.sys, prn + d.key_off);
}

bool carrier_in_band(const SigDef& d, double carrier_hz, double rf_hz) {
    return std::isfinite(rf_hz) && std::fabs(carrier_hz - rf_hz) <= d.max_off_hz;
}

std::vector<int> fdma_in_band(const SigDef& d, double rf_hz) {
    std::vector<int> k;
    for (int p = d.prn_lo; p <= d.prn_hi; p++)
        if (carrier_in_band(d, carrier_of(d, p), rf_hz)) k.push_back(p);
    return k;
}

std::vector<Sig> sigs_in_band(double rf_hz) {
    std::vector<Sig> v;
    for (const SigDef& d : signals_impl::SIGS) {
        const bool in = d.fdma_step_hz != 0 ? !fdma_in_band(d, rf_hz).empty() : carrier_in_band(d, d.carrier_hz, rf_hz);
        if (in) v.push_back(d.sig);
    }
    return v;
}

const std::vector<Band>& bands() {
    static const std::vector<Band> b = {
        {"L1", "L1 1575.42 MHz (GPS, Galileo, BeiDou B1C, QZSS, SBAS)", L1_HZ},
        {"B1I", "BeiDou B1I 1561.098 MHz", signals_impl::B1I_HZ},
        // 4 FDMA channels per 2.4 MHz (k = -2..+1, each within +-0.85 MHz: <= 0.32 dB of its main lobe lost;
        // the research's best 4-channel window - most satellites in view on average)
        {"G1", "GLONASS L1OF 1601.719 MHz (channels k = -2..+1)", 1601.71875e6},
        {"L5", "NavIC L5 1176.45 MHz", signals_impl::L5_HZ},
    };
    return b;
}

const Band* band_by_key(const std::string& key) {
    for (const Band& b : bands())
        if (key == b.key) return &b;
    return nullptr;
}

CodeReg::CodeReg(Sig s, CodeFn primary, CodeFn secondary) {
    signals_impl::code_table()[sig_index(s)].regs++;
    signals_impl::code_table()[sig_index(s)].primary = primary;
    signals_impl::code_table()[sig_index(s)].secondary = secondary;
}

bool code_available(Sig s) { return signals_impl::code_table()[sig_index(s)].primary != nullptr; }

std::vector<int8_t> primary_code(Sig s, int prn, bool pilot) {
    const CodeFn f = signals_impl::code_table()[sig_index(s)].primary;
    return f ? f(prn, pilot) : std::vector<int8_t>{};
}

std::vector<int8_t> secondary_code(Sig s, int prn, bool pilot) {
    const CodeFn f = signals_impl::code_table()[sig_index(s)].secondary;
    return f ? f(prn, pilot) : std::vector<int8_t>{};
}

SelftestReg::SelftestReg(const char* name, SelftestFn fn) { signals_impl::test_table().push_back({name, fn}); }

int run_selftests(std::vector<std::string>* report) {
    int fails = 0;
    for (const signals_impl::TestEntry& t : signals_impl::test_table()) {
        std::string why;
        const bool ok = t.fn(&why);
        if (!ok) fails++;
        if (report) report->push_back(std::string(ok ? "ok    " : "FAILED ") + t.name + (why.empty() ? "" : ": " + why));
    }
    return fails;
}

}  // namespace gnss
