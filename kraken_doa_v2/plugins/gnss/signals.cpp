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
// 5.1, NavIC SPS ICD 1.1). The column order is SigDef's; the rows are in Sig order
// (checked by the self-test). Not const: a module's SigTuneReg changes its own
// row's tuning values at static initialisation (constinit: the table is filled
// before any of that runs).
//   sym: the loops' prompt's shortest steady stretch before a wipe-off (ms; 0 = a pilot)
//   quad: data in quadrature with the pilot; share: the loops' component's power share;
//   xc: the code family's cross-correlation level (dB under the peak); bw: the replica's band;
//   list / ls: the acquisition list (budget share) it is searched in
//                       sig           sys        name               carrier  fdma     chip_hz  chips  ms  mod         bl     pilot  data   prn      pvt    max_off  from blk kc  retry   sum noise          np  dll_d sym quad   share xc  bw      list          ls
constinit SigDef SIGS[NUM_SIG] = {
    {Sig::GPS_CA,  Sys::GPS,  "GPS L1 C/A",      L1_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, false, true,  1,  32,  true,  0.69e6, 0, 0,  10, 20000, 10, Sig::GPS_CA, 36, 0,    20, false, 1,    21, 1.2e6, Sig::GPS_CA,  2},
    // SBAS: geostationary, seldom weak - from the second pass, 20 x 1 ms; 500 symbols / s
    {Sig::SBAS_L1, Sys::SBAS, "SBAS L1",         L1_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, false, true,  120, 158, false, 0.69e6, 1, 20, 1,  60000, 2,  Sig::GPS_CA, 36, 0,    2,  false, 1,    21, 1.2e6, Sig::GPS_CA,  2},
    {Sig::QZS_CA,  Sys::QZSS, "QZSS L1 C/A",     L1_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, false, true,  193, 202, true,  0.69e6, 0, 0,  10, 20000, 10, Sig::GPS_CA, 36, 0,    20, false, 1,    21, 1.2e6, Sig::GPS_CA,  2},
    // E1-B (data, I/NAV 250 sps) + E1-C (pilot, CS25 secondary code: 8 ms sums once it is wiped)
    {Sig::GAL_E1,  Sys::GAL,  "Galileo E1",      L1_HZ,   0,       1.023e6, 4092,  4, Mod::BOC11, true,  true,  true,  1,  36,  true,  0.18e6, 0, 0,  1,  20000, 2,  Sig::GAL_E1, 0, 0.15, 0,  false, 0.5,  33, 1.2e6, Sig::GAL_E1,  1},
    // B1C data (B-CNAV1, in phase) + pilot (quadrature, 1800-chip secondary code); BDS-3 satellites
    {Sig::BDS_B1C, Sys::BDS,  "BeiDou B1C",      L1_HZ,   0,       1.023e6, 10230, 10, Mod::BOC11, true,  true,  true,  1,  63,  true,  0.18e6, 0, 0,  1,  20000, 1,  Sig::BDS_B1C, 0, 0.15, 0,  true,  0.75, 37, 1.2e6, Sig::BDS_B1C, 1},
    // L1C pilot only (presence, C/N0, DoA - aided by the same PRN's C/A: a TODO of its module)
    {Sig::GPS_L1C, Sys::GPS,  "GPS L1C",         L1_HZ,   0,       1.023e6, 10230, 10, Mod::BOC11, true,  true,  false, 1,  32,  false, 0.18e6, 0, 0,  1,  20000, 1,  Sig::GPS_L1C, 0, 0.15, 0,  false, 0.75, 37, 1.2e6, Sig::GPS_L1C, 1},
    {Sig::QZS_L1C, Sys::QZSS, "QZSS L1C",        L1_HZ,   0,       1.023e6, 10230, 10, Mod::BOC11, true,  true,  false, 193, 202, false, 0.18e6, 0, 0,  1,  20000, 1,  Sig::QZS_L1C, 0, 0.15, 0,  false, 0.75, 37, 1.2e6, Sig::GPS_L1C, 1},
    // BPSK(2): its main lobe is wider than 2.4 MHz - band-limited replica; D1: NH code (a secondary code,
    // 20 ms bits once it is wiped), D2 (GEO): 500 symbols / s
    {Sig::BDS_B1I, Sys::BDS,  "BeiDou B1I",      B1I_HZ,  0,       2.046e6, 2046,  1, Mod::BPSK,  true,  false, true,  1,  63,  true,  0.2e6,  0, 0,  1,  20000, 10, Sig::BDS_B1I, 0, 0.25, 2,  false, 1,    27, 1.2e6, Sig::BDS_B1I, 1},
    // one 511-chip code for every satellite, FDMA; 10 ms meander + 50 bit/s (a 5 ms block: a meander edge
    // inside half of them, not three quarters)
    {Sig::GLO_G1,  Sys::GLO,  "GLONASS L1OF",    G1_HZ,   562.5e3, 0.511e6, 511,   1, Mod::BPSK,  false, false, true,  -7, 6,   true,  0.85e6, 0, 0,  5,  20000, 10, Sig::GPS_CA, 36, 0,    10, false, 1,    24, 1.2e6, Sig::GLO_G1,  1},
    {Sig::IRN_L5,  Sys::IRN,  "NavIC L5 SPS",    L5_HZ,   0,       1.023e6, 1023,  1, Mod::BPSK,  false, false, true,  1,  14,  true,  0.69e6, 0, 0,  10, 20000, 10, Sig::GPS_CA, 36, 0,    20, false, 1,    21, 1.2e6, Sig::IRN_L5,  1},
};

struct CodeEntry {
    CodeFn primary = nullptr, secondary = nullptr;
};
CodeEntry* code_table() {
    static CodeEntry t[NUM_SIG];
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
    }
    *why = std::to_string(NUM_SIG) + " signals";
    return true;
}
const SelftestReg st_signals("signals", selftest);

}  // namespace signals_impl
}  // namespace

const SigDef& sig_def(Sig s) { return signals_impl::SIGS[sig_index(s)]; }

SigTuneReg::SigTuneReg(Sig s, SigTuneFn fn) {
    if (fn) fn(signals_impl::SIGS[sig_index(s)]);
}

int key_of(const SigDef& d, int prn) {
    if (d.sys == Sys::GLO) return glo_fcn_key(prn);
    return sat_key(d.sys, prn);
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
