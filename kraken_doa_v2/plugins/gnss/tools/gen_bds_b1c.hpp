#pragma once

// BeiDou B1C for gnss_gen.cpp (band L1; gen_core.hpp is the interface): the data
// (B-CNAV1, BOC(1,1) on I) and the pilot's BOC(1,1) part (on +Q, with its 1800-chip
// secondary code), BDS-SIS-ICD-B1C-1.0 eq. 4-11 - the pilot's BOC(6,1) part lies
// outside the 2.4 MHz and is left out. Both are BAND-LIMITED here (a windowed-sinc
// low-pass of the chips x subcarrier, per PRN and code period, like a receiver's
// front end; hard BOC chips would alias into the band), their powers 1/4 : 29/44 as
// in the ICD, the two scaled to a mean power 1 together INSIDE the band - so the C/N0
// asked is what a receiver measures of data + pilot in its 2.4 MHz (the plugin's
// C/N0 is that, SigDef::loop_share). The message: B-CNAV1 frames from the plugin's
// encoders (nav_bcnav1.cpp: subframe 2 = the satellite's ephemeris / clock / group
// delays at the message's resolution, encoded and decoded back for the orbit it flies;
// subframe 3 pages 1-4 in turn: BDGIM + BDT-UTC, the scene's BeiDou satellites as
// reduced almanacs, EOP + BGTO, midi almanacs; ldpc.hpp bcnav1_encode: BCH, LDPC,
// interleaver, CRC). Frames start at BDT = 0 mod 18 s; the pilot's secondary code
// starts with them (Pocket SDR's assumption - the ICD doesn't say).
// Orbits: MEO (ORBIT_BDS_MEO) or IGSO (ORBIT_BDS_IGSO: C06-C10, C56 - the 2026
// PRN assignment), with A-dot / delta-n-dot. GEOs (C01-C05, C59-C63) send no B1C.
// --const BDS: 24 MEO (Walker 24/3/1, C19-C42) + 3 IGSO (C06-C08).
// Options: --bds-bw HZ (the band-limiting low-pass's cut-off, 1.1e6), --bds-iono A1,...
// (BDGIM alpha1..9 in TECu for page 1; default: fitted to the scene's ionosphere - GPS's
// Klobuchar, which the core gives every satellite - so a receiver applying BDGIM sees
// what it would of Klobuchar), --bds-sif PRN (that satellite's pages say SIF = 1: signal
// abnormal, Table 7-23 - the receiver leaves it out of the fix)

#include "../bdgim.cpp"
#include "../nav_bcnav1.cpp"

namespace {
namespace gen_bds_b1c_impl {

using namespace gen;

constexpr int OS = 32;       // table entries per chip
constexpr int HALF = 12;     // the low-pass's half length (chips)
constexpr int NCH = BDS_B1C_CODE_CHIPS;

// the band-limited BOC(1,1) chip: a +1 / -1 half-chip pair through a Blackman-windowed
// sinc low-pass of cut-off bw, sampled at OS points per chip over [-HALF, HALF + 1] chips
std::vector<double> boc_pulse(double bw) {
    const double tc = 1.0 / 1.023e6, T = HALF * tc;
    auto h = [&](double t) {
        if (std::fabs(t) >= T) return 0.0;
        const double x = 2 * bw * t;
        const double s = x == 0 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
        const double w = 0.42 + 0.5 * std::cos(M_PI * t / T) + 0.08 * std::cos(2 * M_PI * t / T);
        return 2 * bw * s * w;
    };
    constexpr int SUB = 64;
    std::vector<double> p(static_cast<size_t>((2 * HALF + 1) * OS + 1));
    for (size_t j = 0; j < p.size(); j++) {
        const double u = static_cast<double>(j) / OS - HALF;   // chips after the chip's start
        double acc = 0;
        for (int q = 0; q < SUB; q++) {
            const double v = (q + 0.5) / SUB;                  // within the chip
            acc += (v < 0.5 ? 1.0 : -1.0) * h((u - v) * tc);
        }
        p[j] = acc * tc / SUB;
    }
    return p;
}
// one code period of chips x BOC(1,1), band-limited: OS entries per chip (+1 wrap entry)
std::shared_ptr<const std::vector<float>> bl_table(const std::vector<int8_t>& c, const std::vector<double>& p) {
    auto t = std::make_shared<std::vector<float>>(static_cast<size_t>(NCH * OS + 1));
    for (int i = 0; i < NCH * OS; i++) {
        const int n = i / OS, r = i % OS;
        double acc = 0;
        for (int m = n - HALF - 1; m <= n + HALF; m++) {
            const int j = (n - m) * OS + r + HALF * OS;
            if (j < 0 || j >= static_cast<int>(p.size())) continue;
            acc += c[static_cast<size_t>(((m % NCH) + NCH) % NCH)] * p[static_cast<size_t>(j)];
        }
        (*t)[static_cast<size_t>(i)] = static_cast<float>(acc);
    }
    (*t)[static_cast<size_t>(NCH * OS)] = (*t)[0];
    return t;
}
double rms_of(const std::vector<float>& t) {
    double s = 0;
    for (size_t i = 0; i + 1 < t.size(); i++) s += static_cast<double>(t[i]) * t[i];
    return std::sqrt(s / static_cast<double>(t.size() - 1));
}

// the 2026 PRN assignment's BDS-3 IGSO (IGSMAIL-8677 .. 8688; C09 / C10 BDS-2 IGSO, C56 BDS-3S)
bool is_igso(int prn) { return (prn >= 6 && prn <= 10) || prn == 56; }
bool is_geo(int prn) { return (prn >= 1 && prn <= 5) || (prn >= 59 && prn <= 63); }

struct Frame {
    std::array<uint8_t, 1800> sym{};
};
// the frame fill() is in (a pointer into the satellite's own FrameCache: a copy - the
// spoofer's clone() - starts without it)
struct FrameRef {
    const Frame* p = nullptr;
    int64_t fi = 0;
    FrameRef() = default;
    FrameRef(const FrameRef&) {}
    FrameRef& operator=(const FrameRef&) {
        p = nullptr;
        return *this;
    }
};

struct B1cSat : SatGenOf<B1cSat> {
    int prn = 0, sat_type = BDS_SAT_MEO;
    int64_t week_ep0 = 0;                       // the BDT epoch count (10 ms) at the start of BDT week 0 of the scene's week
    Bcnav1Sf2 f2;                               // its subframe 2 (WN / HOW set per frame)
    std::shared_ptr<const std::vector<float>> td, tp;   // band-limited data / pilot code periods
    std::vector<int8_t> sec;
    double ad = 0, ap = 0;                      // amplitudes: data 1/4, pilot 29/44 of the in-band power
    std::shared_ptr<std::vector<Bcnav1Alm>> alm;   // the scene's BeiDou satellites (ready())
    double alpha[9] = {};
    int dtls = 4, sif = 0;
    FrameCache<Frame> frames;
    FrameRef cur;

    // frame index fi (BDT seconds / 18 since BDT week 0)
    void build(int64_t fi, Frame& f) const {
        const int64_t sec18 = fi * 18;
        const int wn = static_cast<int>(sec18 / 604800);
        const int sow = static_cast<int>(sec18 % 604800);
        Bcnav1Sf2 s2 = f2;
        s2.wn = wn;
        s2.how = sow / 3600;
        const int soh = (sow % 3600) / 18;
        uint8_t b2[576], b3[240];
        bcnav1_sf2_encode(s2, b2);
        Bcnav1Sf3 p;
        p.page = static_cast<int>(fi % 4) + 1;
        p.hs = 0;
        p.sif = sif;
        const int na = alm ? static_cast<int>(alm->size()) : 0;
        switch (p.page) {
        case 1:
            for (int i = 0; i < 9; i++) p.alpha[i] = alpha[i];
            p.dtls = p.dtlsf = dtls;
            p.wnot = wn;
            p.wnlsf = wn;
            p.dn = 1;
            p.tot = 0;
            break;
        case 2:
            if (na) {
                const Bcnav1Alm& a0 = (*alm)[0];
                p.wna = a0.wna;
                p.toa = a0.toa;
                p.n_alm = std::min(4, na);
                for (int i = 0; i < p.n_alm; i++) {
                    p.alm[i] = (*alm)[static_cast<size_t>((fi / 4 * 4 + i) % na)];
                    p.alm[i].midi = false;
                }
            }
            break;
        case 3:
            p.bgto_id = 1;   // GPS: BDT = GPST - 14 s exactly in these scenes
            p.bgto_wn = wn;
            p.bgto_t0 = std::floor(sow / 16.0) * 16;
            break;
        case 4:
            if (na) {
                p.n_alm = 1;
                p.alm[0] = (*alm)[static_cast<size_t>((fi / 4) % na)];
                p.alm[0].midi = true;
            }
            break;
        }
        bcnav1_sf3_encode(p, b3);
        bcnav1_encode(prn, soh, b2, b3, f.sym.data());
    }

    void fill(double t0, double dt, size_t k0, size_t n, cd* out) override {
        const size_t N = static_cast<size_t>(NCH) * OS;
        const float* d = td->data();
        const float* pl = tp->data();
        for (size_t k = k0; k < k0 + n; k++) {
            const double t = t0 + k * dt;            // BDT s of the scene's week (not wrapped)
            const double x = t * 100;                // code periods
            const double xf = std::floor(x);
            const int64_t ep = week_ep0 + static_cast<int64_t>(xf);
            const double ph = (x - xf) * static_cast<double>(N);
            const size_t i0 = std::min(N - 1, static_cast<size_t>(ph));
            const float w = static_cast<float>(ph - static_cast<double>(i0));
            const int64_t fi = ep >= 0 ? ep / 1800 : -((-ep + 1799) / 1800);
            const int s = static_cast<int>(ep - fi * 1800);
            if (!cur.p || cur.fi != fi) {
                cur.p = &frames.get(fi, [&](int64_t i, Frame& o) { build(i, o); });
                cur.fi = fi;
            }
            const double ds = cur.p->sym[static_cast<size_t>(s)] ? -1.0 : 1.0;
            const double sp = sec[static_cast<size_t>(s)];
            const double vd = d[i0] + w * (d[i0 + 1] - d[i0]);
            const double vp = pl[i0] + w * (pl[i0 + 1] - pl[i0]);
            out[k - k0] = cd(ad * ds * vd, ap * sp * vp);
        }
    }
    // + the ephemeris as broadcast (the decoder logs the same fields: the tests compare them)
    std::string truth() const override {
        const Eph& e = ge;
        char b[800];
        snprintf(b, sizeof b,
                 ", \"orbit\": \"%s\", \"iode\": %d, \"eph\": [%.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, "
                 "%.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g, %.17g]",
                 sat_type == BDS_SAT_IGSO ? "IGSO" : "MEO", f2.iode, e.toe, e.toc, e.sqrta, e.e, e.i0, e.omega0, e.omega, e.m0, e.dn, e.idot,
                 e.omegadot, e.cuc, e.cus, e.crc, e.crs, e.cic, e.cis, e.adot, e.dndot, e.af0, e.af1, e.af2, e.tgd);
        return b;
    }
};

std::vector<double> g_pulse;
double g_pulse_bw = 0;

// the satellite with its ephemeris (true elements k at toe, BDT): the message's fields
// at their resolution, the orbit it flies = those decoded back
std::unique_ptr<SatGen> make_sat(const GenEnv& env, int prn, int sat_type, const KeplerSet& k, double toe, std::mt19937& rng) {
    std::uniform_real_distribution<double> U(0, 1);
    auto s = std::make_unique<B1cSat>();
    s->prn = prn;
    s->sat_type = sat_type;
    s->key = sat_key(Sys::BDS, prn);
    s->sig = Sig::BDS_B1C;
    s->fc = sig_def(Sig::BDS_B1C).carrier_hz;
    s->t_off = sys_offset_s(Sys::BDS, env.leap());
    s->real = false;
    Eph e = kepler_eph(Sys::BDS, s->key, k, toe);
    // CNAV-type terms and harmonics of a BDS-3 orbit's size; the clock
    e.adot = 0.02 * (U(rng) - 0.5);
    e.dndot = 2e-13 * (U(rng) - 0.5);
    e.cuc = 3e-6 * (U(rng) - 0.5);
    e.cus = 1.2e-5 * (U(rng) - 0.5);
    e.crc = 300 * (U(rng) - 0.5);
    e.crs = 150 * (U(rng) - 0.5);
    e.cic = 2e-7 * (U(rng) - 0.5);
    e.cis = 2e-7 * (U(rng) - 0.5);
    e.idot = 2e-10 * (U(rng) - 0.5);
    e.af0 = 6e-4 * (U(rng) - 0.5);
    e.af1 = 2e-11 * (U(rng) - 0.5);
    e.tgd = 2e-8 * (U(rng) - 0.5);
    const double isc = 4e-9 * (U(rng) - 0.5), tgd2 = 2e-8 * (U(rng) - 0.5);
    const int iodc = (37 * prn + 5) & 0x3FF;
    // the BDT week of the scene's first sample
    int wn;
    double sow;
    sys_time(Sys::BDS, env.week, env.tow0, env.leap(), &wn, &sow);
    s->week_ep0 = static_cast<int64_t>(env.week - 1356) * 60480000;   // t counts BDT from GPS week env.week's start - 14 s
    uint8_t b[576];
    const Bcnav1Sf2 raw = bcnav1_sf2_of(e, sat_type, wn, static_cast<int>(sow / 3600), iodc, iodc & 0xFF, tgd2, isc);
    bcnav1_sf2_encode(raw, b);
    bcnav1_sf2_decode(b, &s->f2);
    s->ge = bcnav1_eph(s->f2, s->key);
    // codes, band-limited
    const double bw = env.opt_d("--bds-bw", 1.1e6);
    if (g_pulse.empty() || g_pulse_bw != bw) {
        g_pulse = boc_pulse(bw);
        g_pulse_bw = bw;
    }
    s->td = bl_table(bds_b1c_data_code(prn), g_pulse);
    s->tp = bl_table(bds_b1c_pilot_code(prn), g_pulse);
    s->sec = bds_b1c_pilot_secondary(prn);
    s->ad = std::sqrt(0.25 / (0.25 + 29.0 / 44)) / rms_of(*s->td);
    s->ap = std::sqrt((29.0 / 44) / (0.25 + 29.0 / 44)) / rms_of(*s->tp);
    // BDGIM page 1: --bds-iono, else fitted to the scene's Klobuchar (ready())
    const std::string io = env.opt_s("--bds-iono", "");
    if (!io.empty()) {
        size_t a0 = 0;
        for (int i = 0; i < 9 && a0 < io.size(); i++) {
            size_t b0 = io.find(',', a0);
            if (b0 == std::string::npos) b0 = io.size();
            s->alpha[i] = atof(io.substr(a0, b0 - a0).c_str());
            a0 = b0 + 1;
        }
    }
    s->dtls = env.leap() - 14;
    s->sif = static_cast<int>(env.opt_d("--bds-sif", 0)) == prn ? 1 : 0;
    return s;
}

// the BDT toe of the scene: the hour before its first sample
double bdt_toe(const GenEnv& env) {
    double t0 = env.tow0 + sys_offset_s(Sys::BDS, env.leap());
    if (t0 < 0) t0 += WEEK_S;
    return std::floor(t0 / 3600.0) * 3600.0;
}

std::unique_ptr<SatGen> place(const GenEnv& env, const SkySat& w, std::mt19937& rng, std::string* why) {
    if (w.num < 1 || w.num > 63) {
        *why = "BeiDou PRN 1-63";
        return nullptr;
    }
    if (is_geo(w.num)) {
        *why = "a BeiDou GEO PRN - the GEOs send no B1C";
        return nullptr;
    }
    const bool igso = is_igso(w.num);
    const double toe = bdt_toe(env);
    double t0 = env.tow0 + sys_offset_s(Sys::BDS, env.leap());
    if (t0 < 0) t0 += WEEK_S;
    const KeplerSet k = orbit_through(igso ? ORBIT_BDS_IGSO : ORBIT_BDS_MEO, env.rx, w.az, w.el, t0, toe, rng);
    return make_sat(env, w.num, igso ? BDS_SAT_IGSO : BDS_SAT_MEO, k, toe, rng);
}

// 24 MEO (Walker 24/3/1 at 55 deg, C19-C42) + 3 IGSO (C06-C08, 118 / 95 / 140 E nodes)
std::vector<std::unique_ptr<SatGen>> constellation(const GenEnv& env, std::mt19937& rng) {
    std::vector<std::unique_ptr<SatGen>> v;
    std::uniform_real_distribution<double> U(0, 1);
    const double toe = bdt_toe(env);
    const double A = ORBIT_BDS_MEO.a_m, n0 = std::sqrt(ORBIT_BDS_MEO.mu / (A * A * A));
    for (int i = 0; i < 24; i++) {
        const int pl = i / 8, sl = i % 8;
        KeplerSet k;
        k.sqrta = std::sqrt(A);
        k.e = 0.0005 + 0.001 * U(rng);
        k.i0 = (55.0 + 1.0 * (U(rng) - 0.5)) * PI / 180;
        k.omega0 = std::remainder((pl * 120.0 + 25) * PI / 180, 2 * PI);
        k.omega = (360 * U(rng) - 180) * PI / 180;
        k.m0 = std::remainder((sl * 45.0 + pl * 15.0) * PI / 180 - k.omega, 2 * PI);
        k.omegadot = ORBIT_BDS_MEO.omegadot;
        (void)n0;
        v.push_back(make_sat(env, 19 + i, BDS_SAT_MEO, k, toe, rng));
    }
    const double node[3] = {118, 95, 140};
    for (int i = 0; i < 3; i++) {
        KeplerSet k;
        const double Ai = ORBIT_BDS_IGSO.a_m;
        k.sqrta = std::sqrt(Ai);
        k.e = 0.002 + 0.002 * U(rng);
        k.i0 = 55.0 * PI / 180;
        k.omega = (360 * U(rng) - 180) * PI / 180;
        // ascending node at that longitude when the satellite crosses the equator
        const double tk = 0;
        k.omegadot = ORBIT_BDS_IGSO.omegadot;
        k.omega0 = std::remainder(node[i] * PI / 180 + ORBIT_BDS_IGSO.omega_e * toe - (k.omegadot - ORBIT_BDS_IGSO.omega_e) * tk, 2 * PI);
        k.m0 = std::remainder(i * 120.0 * PI / 180 - k.omega, 2 * PI);
        v.push_back(make_sat(env, 6 + i, BDS_SAT_IGSO, k, toe, rng));
    }
    return v;
}

// BDGIM alpha1..9 matching the scene's ionosphere: least squares on the slant delays of
// GPS's Klobuchar (g_iu - the core delays every satellite by it) seen from the station
// (az every 30 deg, el 10-90 deg) at the scene's start, +10 and +20 min, each alpha inside
// its field (Table 7-10: alpha1 / 3 / 4 >= 0, alpha5 <= 0 - its scale is -2^-3 -, the
// ranges): a primal active-set solution of the bounded problem, a whisper of ridge on
// alpha2..9 (over one station's cap the low-degree terms are nearly collinear). *rms: the
// residual after the message's 0.125 TECu steps (m, at L1)
void fit_alpha(const GenEnv& env, double al[9], double* rms) {
    const double lo[9] = {0, -16, 0, 0, -31.875, -16, -16, -16, -16}, hi[9] = {127.875, 15.875, 31.875, 31.875, 0, 15.875, 15.875, 15.875, 15.875};
    const double d2r = PI / 180, k = 40.28e16 / (L1_HZ * L1_HZ);
    struct Row {
        double a[9], y;
    };
    std::vector<Row> rows;
    for (double dt : {0.0, 600.0, 1200.0})
        for (double el = 10; el <= 90; el += 10)
            for (double az = 0; az < 360; az += el >= 90 ? 360 : 30) {
                const double t = env.tow0 + dt;
                const double mjd = 44244.0 + 7.0 * env.week + t / 86400;
                double a0, a[9], mf;
                bdgim_terms(env.lat * d2r, env.lon * d2r, az * d2r, el * d2r, mjd, &a0, a, &mf);
                Row r;
                for (int i = 0; i < 9; i++) r.a[i] = mf * k * a[i];
                r.y = C * klobuchar(g_iu, env.lat, env.lon, az, el, wrap_week(t)) - mf * k * a0;
                rows.push_back(r);
            }
    // the normal equations Q x = g
    double Q[9][9] = {}, g[9] = {};
    for (const Row& r : rows)
        for (int i = 0; i < 9; i++) {
            g[i] += r.a[i] * r.y;
            for (int j = 0; j < 9; j++) Q[i][j] += r.a[i] * r.a[j];
        }
    for (int i = 1; i < 9; i++) Q[i][i] += 1e-6 * static_cast<double>(rows.size());
    // the free ones' x with the bound ones held (Gauss-Jordan on the free block)
    auto solve_free = [&](const bool* fr, const double* x, double* z) {
        int idx[9], n = 0;
        for (int i = 0; i < 9; i++) {
            z[i] = x[i];
            if (fr[i]) idx[n++] = i;
        }
        double M[9][10] = {};
        for (int p = 0; p < n; p++) {
            double b = g[idx[p]];
            for (int j = 0; j < 9; j++)
                if (!fr[j]) b -= Q[idx[p]][j] * x[j];
            for (int q = 0; q < n; q++) M[p][q] = Q[idx[p]][idx[q]];
            M[p][n] = b;
        }
        for (int c = 0; c < n; c++) {
            int pv = c;
            for (int r = c + 1; r < n; r++)
                if (std::fabs(M[r][c]) > std::fabs(M[pv][c])) pv = r;
            for (int q = 0; q <= n; q++) std::swap(M[c][q], M[pv][q]);
            if (M[c][c] == 0) continue;
            for (int r = 0; r < n; r++) {
                if (r == c) continue;
                const double f = M[r][c] / M[c][c];
                for (int q = c; q <= n; q++) M[r][q] -= f * M[c][q];
            }
        }
        for (int p = 0; p < n; p++) z[idx[p]] = M[p][p] != 0 ? M[p][n] / M[p][p] : 0;
    };
    double x[9] = {};   // (0 is inside every field)
    bool fr[9];
    std::fill(fr, fr + 9, true);
    for (int it = 0; it < 60; it++) {
        double z[9];
        solve_free(fr, x, z);
        // the step towards z as far as the bounds allow; a free one reaching its bound is held
        double step = 1;
        int hit = -1;
        for (int i = 0; i < 9; i++) {
            if (!fr[i] || z[i] == x[i]) continue;
            const double b = z[i] < lo[i] ? lo[i] : z[i] > hi[i] ? hi[i] : z[i];
            if (b == z[i]) continue;
            const double s = (b - x[i]) / (z[i] - x[i]);
            if (s < step) {
                step = s;
                hit = i;
            }
        }
        for (int i = 0; i < 9; i++)
            if (fr[i]) x[i] += step * (z[i] - x[i]);
        if (hit >= 0) {
            x[hit] = z[hit] < lo[hit] ? lo[hit] : hi[hit];
            fr[hit] = false;
            continue;
        }
        // at the free ones' optimum: release the held one whose gradient points inside the most
        int rel = -1;
        double worst = 1e-12;
        for (int i = 0; i < 9; i++) {
            if (fr[i]) continue;
            double gr = -g[i];
            for (int j = 0; j < 9; j++) gr += Q[i][j] * x[j];
            const double v = x[i] <= lo[i] ? -gr : gr;   // > 0: moving inside lowers the cost
            if (v > worst) {
                worst = v;
                rel = i;
            }
        }
        if (rel < 0) break;
        fr[rel] = true;
    }
    double ss = 0;
    for (const Row& r : rows) {
        double m = 0;
        for (int i = 0; i < 9; i++) m += r.a[i] * std::round(x[i] * 8) / 8;
        ss += (m - r.y) * (m - r.y);
    }
    *rms = std::sqrt(ss / static_cast<double>(rows.size()));
    for (int i = 0; i < 9; i++) al[i] = x[i];
}

// the almanacs of the scene's BeiDou satellites, into every B1C satellite's page 2 / 4;
// page 1's BDGIM fitted to the scene (unless --bds-iono)
void ready(const GenEnv& env, const std::vector<SatGen*>& sats) {
    if (env.opt_s("--bds-iono", "").empty()) {
        double al[9], rms = 0;
        bool any = false;
        for (SatGen* g : sats) any = any || dynamic_cast<B1cSat*>(g);
        if (any) {
            fit_alpha(env, al, &rms);
            for (SatGen* g : sats)
                if (auto* s = dynamic_cast<B1cSat*>(g)) std::copy(al, al + 9, s->alpha);
            fprintf(stderr, "B1C: BDGIM alpha %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f TECu - the scene's Klobuchar within %.2f m rms (L1)\n", al[0],
                    al[1], al[2], al[3], al[4], al[5], al[6], al[7], al[8], rms);
        }
    }
    auto list = std::make_shared<std::vector<Bcnav1Alm>>();
    int wn;
    double sow;
    sys_time(Sys::BDS, env.week, env.tow0, env.leap(), &wn, &sow);
    const double toa = std::floor(sow / 4096.0) * 4096.0;
    for (SatGen* g : sats) {
        auto* s = dynamic_cast<B1cSat*>(g);
        if (!s) continue;
        const Eph& e = s->ge;
        Bcnav1Alm a;
        a.prn = s->prn;
        a.sat_type = s->sat_type;
        a.wna = wn;
        a.toa = toa;
        const double dt = wrap_week(toa - e.toe);
        const double n = std::sqrt(3.986004418e14 / std::pow(e.sqrta, 6)) + e.dn;
        a.sqrta = e.sqrta;
        a.e = e.e;
        a.di = e.i0 - 0.30 * PI;
        a.omega0 = std::remainder(e.omega0 + e.omegadot * dt, 2 * PI);
        a.omegadot = e.omegadot;
        a.omega = e.omega;
        a.m0 = std::remainder(e.m0 + n * dt, 2 * PI);
        a.af0 = e.af0 + e.af1 * wrap_week(toa - e.toc);
        a.af1 = e.af1;
        list->push_back(a);
    }
    for (SatGen* g : sats)
        if (auto* s = dynamic_cast<B1cSat*>(g)) s->alm = list;
}

const GenReg reg_gen_bds_b1c(Sys::BDS, "L1", place, constellation, ready);

}  // namespace gen_bds_b1c_impl
}  // namespace
