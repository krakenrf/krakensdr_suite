// The C++ mobile DF engine (src/rdf_engine.cpp) on records written by
// tools/replay_validate.mjs, for comparing its JavaScript port (the ⏯ log
// replay's worker in kraken_doa.html) with it:
//   g++ -std=c++20 -O2 -Iinclude tools/rdf_cmp.cpp src/rdf_engine.cpp -o rdf_cmp
//   node tools/replay_validate.mjs --cpp ./rdf_cmp
// rdf_cmp RECS OUTDIR: RECS = u32 n, then per record f64 t, lat, lon, f32 conf,
// i32 frames, f32 p[720]. Writes OUTDIR/est.txt (after each record: valid lat
// lon r50 r95 a b ang mass edge fine + the coarse window's centre lat lon),
// OUTDIR/coarse.bin + fine.bin (the final rasters, 12 nats) and prints the
// final offset.
// rdf_cmp --gate EVENTS OUTDIR MODE M S: the record gate (rdf::Gate) with
// GateCfg mode (distance | time), fixed_gate_m M, period_s S on EVENTS = u32
// n, then per event u8 kind: 0 = a frame (f64 t, lat, lon, est. range R, f32
// conf, f32 p[720]: Gate::add), 1 = a poll (f64 t: Gate::poll). Writes
// OUTDIR/gate.bin: per record u32 event index, f64 t, lat, lon, f32 conf, i32
// frames, f32 p[720]; prints the records, late() and far()
// rdf_cmp --gate2 EVENTS OUTDIR MODE M S MIN_FRAMES: the recorder's gate
// (GateCfg::keep, aux_n 3): per event u8 kind: 0 = a frame (f64 t, lat, lon
// (NaN: none), R, f32 conf, u8 has-lobe, [f32 p[720]], f64 aux[3]), 1 = a
// poll (f64 t), 2 = a flush (f64 t: Gate::flush). gate.bin: per record u32
// event index, f64 t, lat, lon, f32 conf, i32 frames, i32 all_frames, u8
// lobe, u8 map, f64 aux[3], f32 p[720]
// rdf_cmp --row IN OUT: per record (f64 heading, f32 p[720]) -> f64
// spec[360] (lobe_to_row), u8 u[360] + f64 smax (the store's quantizer),
// i32 m, i32 q[360] (row_q_u8), f32 lobe[720] (row_to_lobe)
#include "rdf_engine.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

static int gate_cmp(int argc, char** argv) {
    if (argc < 7) { std::fprintf(stderr, "usage: rdf_cmp --gate EVENTS OUTDIR distance|time M S\n"); return 2; }
    FILE* f = std::fopen(argv[2], "rb");
    if (!f) { std::perror(argv[2]); return 1; }
    rdf::GateCfg c;
    c.mode = std::strcmp(argv[4], "time") == 0 ? rdf::GateMode::TIME : rdf::GateMode::DISTANCE;
    c.fixed_gate_m = std::atof(argv[5]);
    c.period_s = std::atof(argv[6]);
    rdf::Gate g(c);
    FILE* o = std::fopen((std::string(argv[3]) + "/gate.bin").c_str(), "wb");
    if (!o) return 1;
    uint32_t n = 0, recs = 0;
    if (std::fread(&n, 4, 1, f) != 1) return 1;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t kind;
        double t;
        if (std::fread(&kind, 1, 1, f) != 1 || std::fread(&t, 8, 1, f) != 1) return 1;
        rdf::Record r;
        bool got;
        if (kind == 0) {
            double lat, lon, R;
            float conf;
            rdf::Lobe p;
            if (std::fread(&lat, 8, 1, f) != 1 || std::fread(&lon, 8, 1, f) != 1 || std::fread(&R, 8, 1, f) != 1 ||
                std::fread(&conf, 4, 1, f) != 1 || std::fread(p.data(), 4, rdf::BINS, f) != static_cast<size_t>(rdf::BINS))
                return 1;
            got = g.add(static_cast<int64_t>(t), lat, lon, p, conf, R, &r);
        } else {
            got = g.poll(static_cast<int64_t>(t), &r);
        }
        if (!got) continue;
        recs++;
        const double rt = static_cast<double>(r.t_ms);
        std::fwrite(&i, 4, 1, o);
        std::fwrite(&rt, 8, 1, o);
        std::fwrite(&r.lat, 8, 1, o);
        std::fwrite(&r.lon, 8, 1, o);
        std::fwrite(&r.conf, 4, 1, o);
        std::fwrite(&r.frames, 4, 1, o);
        std::fwrite(r.p.data(), 4, rdf::BINS, o);
    }
    std::fclose(o);
    std::fclose(f);
    std::printf("%u %d %d\n", recs, g.late(), g.beyond());
    return 0;
}

static int gate2_cmp(int argc, char** argv) {
    if (argc < 8) { std::fprintf(stderr, "usage: rdf_cmp --gate2 EVENTS OUTDIR distance|time M S MIN_FRAMES\n"); return 2; }
    FILE* f = std::fopen(argv[2], "rb");
    if (!f) { std::perror(argv[2]); return 1; }
    rdf::GateCfg c;
    c.mode = std::strcmp(argv[4], "time") == 0 ? rdf::GateMode::TIME : rdf::GateMode::DISTANCE;
    c.fixed_gate_m = std::atof(argv[5]);
    c.period_s = std::atof(argv[6]);
    c.min_frames = std::atoi(argv[7]);
    c.keep = true;
    c.aux_n = 3;
    rdf::Gate g(c);
    // (the identity: the gate without keep on the usable frames - its records against the keep gate's bearings
    // of the map, in order, bit for bit; meaningful for events without flushes)
    rdf::GateCfg c0 = c;
    c0.keep = false;
    c0.aux_n = 0;
    rdf::Gate g0(c0);
    std::vector<rdf::Record> r0, rm;
    FILE* o = std::fopen((std::string(argv[3]) + "/gate.bin").c_str(), "wb");
    if (!o) return 1;
    uint32_t n = 0, recs = 0;
    if (std::fread(&n, 4, 1, f) != 1) return 1;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t kind;
        double t;
        if (std::fread(&kind, 1, 1, f) != 1 || std::fread(&t, 8, 1, f) != 1) return 1;
        rdf::Record r;
        bool got;
        if (kind == 0) {
            double lat, lon, R, aux[3];
            float conf;
            uint8_t has;
            rdf::Lobe p;
            if (std::fread(&lat, 8, 1, f) != 1 || std::fread(&lon, 8, 1, f) != 1 || std::fread(&R, 8, 1, f) != 1 ||
                std::fread(&conf, 4, 1, f) != 1 || std::fread(&has, 1, 1, f) != 1)
                return 1;
            if (has && std::fread(p.data(), 4, rdf::BINS, f) != static_cast<size_t>(rdf::BINS)) return 1;
            if (std::fread(aux, 8, 3, f) != 3) return 1;
            got = g.add(static_cast<int64_t>(t), lat, lon, has ? &p : nullptr, conf, R, &r, aux);
            rdf::Record a;
            if (has && g0.add(static_cast<int64_t>(t), lat, lon, p, conf, R, &a)) r0.push_back(a);
        } else if (kind == 1) {
            got = g.poll(static_cast<int64_t>(t), &r);
            rdf::Record a;
            if (g0.poll(static_cast<int64_t>(t), &a)) r0.push_back(a);
        } else {
            got = g.flush(&r);
        }
        if (!got) continue;
        if (r.map) rm.push_back(r);
        recs++;
        const double rt = static_cast<double>(r.t_ms);
        const uint8_t lobe = r.lobe ? 1 : 0, map = r.map ? 1 : 0;
        std::fwrite(&i, 4, 1, o);
        std::fwrite(&rt, 8, 1, o);
        std::fwrite(&r.lat, 8, 1, o);
        std::fwrite(&r.lon, 8, 1, o);
        std::fwrite(&r.conf, 4, 1, o);
        std::fwrite(&r.frames, 4, 1, o);
        std::fwrite(&r.all_frames, 4, 1, o);
        std::fwrite(&lobe, 1, 1, o);
        std::fwrite(&map, 1, 1, o);
        std::fwrite(r.aux.data(), 8, 3, o);
        std::fwrite(r.p.data(), 4, rdf::BINS, o);
    }
    std::fclose(o);
    std::fclose(f);
    int differ = 0;
    for (size_t k = 0; k < std::max(r0.size(), rm.size()); k++) {
        if (k >= r0.size() || k >= rm.size()) { differ++; continue; }
        const rdf::Record &a = r0[k], &b = rm[k];
        if (a.t_ms != b.t_ms || std::memcmp(&a.lat, &b.lat, 8) || std::memcmp(&a.lon, &b.lon, 8) || std::memcmp(&a.conf, &b.conf, 4) ||
            a.frames != b.frames || std::memcmp(a.p.data(), b.p.data(), sizeof(float) * rdf::BINS))
            differ++;
    }
    std::printf("%u %d %d %zu %d\n", recs, g.late(), g.beyond(), r0.size(), differ);
    return 0;
}

static int row_cmp(char** argv) {
    FILE* f = std::fopen(argv[2], "rb");
    FILE* o = std::fopen(argv[3], "wb");
    if (!f || !o) return 1;
    double h;
    rdf::Lobe p;
    while (std::fread(&h, 8, 1, f) == 1 && std::fread(p.data(), 4, rdf::BINS, f) == static_cast<size_t>(rdf::BINS)) {
        double spec[360];
        rdf::lobe_to_row(p, h, spec);
        // the store's quantizer (doa_logger.cpp doa_spectrum_u8)
        double smax = 0;
        for (double v : spec) smax = std::max(smax, v);
        uint8_t u[360] = {};
        if (smax > 1e-12)
            for (int d = 0; d < 360; d++) u[d] = static_cast<uint8_t>(std::clamp(std::lround(spec[d] / smax * 255.0), 0L, 255L));
        int q[360], m;
        rdf::row_q_u8(u, smax, q, &m);
        rdf::Lobe l{};
        rdf::row_to_lobe(q, m, h, &l);
        std::fwrite(spec, 8, 360, o);
        std::fwrite(u, 1, 360, o);
        std::fwrite(&smax, 8, 1, o);
        std::fwrite(&m, 4, 1, o);
        std::fwrite(q, 4, 360, o);
        std::fwrite(l.data(), 4, rdf::BINS, o);
    }
    std::fclose(f);
    std::fclose(o);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--gate") == 0) return gate_cmp(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--gate2") == 0) return gate2_cmp(argc, argv);
    if (argc > 3 && std::strcmp(argv[1], "--row") == 0) return row_cmp(argv);
    if (argc < 3) { std::fprintf(stderr, "usage: rdf_cmp RECS OUTDIR | rdf_cmp --gate EVENTS OUTDIR MODE M S\n"); return 2; }
    FILE* f = std::fopen(argv[1], "rb");
    if (!f) { std::perror(argv[1]); return 1; }
    const std::string dir = argv[2];
    uint32_t n = 0;
    if (std::fread(&n, 4, 1, f) != 1) return 1;
    rdf::Solver s({}, 10, 256);
    FILE* o = std::fopen((dir + "/est.txt").c_str(), "w");
    if (!o) return 1;
    for (uint32_t i = 0; i < n; i++) {
        double t, lat, lon;
        float conf;
        int32_t frames;
        rdf::Record r;
        if (std::fread(&t, 8, 1, f) != 1 || std::fread(&lat, 8, 1, f) != 1 || std::fread(&lon, 8, 1, f) != 1 ||
            std::fread(&conf, 4, 1, f) != 1 || std::fread(&frames, 4, 1, f) != 1 ||
            std::fread(r.p.data(), 4, rdf::BINS, f) != static_cast<size_t>(rdf::BINS))
            return 1;
        r.t_ms = static_cast<int64_t>(t);
        r.lat = lat;
        r.lon = lon;
        r.conf = conf;
        r.frames = frames;
        s.add(r);
        const rdf::Estimate& e = s.estimate();
        double cla = 0, clo = 0;
        if (s.coarse()) s.coarse()->centre(&cla, &clo);
        std::fprintf(o, "%d %.9f %.9f %.3f %.3f %.3f %.3f %.3f %.6f %d %d %.9f %.9f\n", e.valid, e.lat, e.lon, e.r50_m, e.r95_m, e.ell_a_m,
                     e.ell_b_m, e.ell_ang_deg, e.mode_mass, e.at_edge, s.fine() ? 1 : 0, cla, clo);
    }
    std::fclose(o);
    std::fclose(f);
    for (const auto& [g, name] : {std::pair{s.coarse(), "/coarse.bin"}, std::pair{s.fine(), "/fine.bin"}}) {
        FILE* b = std::fopen((dir + name).c_str(), "wb");
        if (!b) return 1;
        if (g) {
            const auto ras = g->raster(12);
            std::fwrite(ras.data(), 1, ras.size(), b);
        }
        std::fclose(b);
    }
    std::printf("%.4f %.4f\n", s.estimate().offset_deg, s.estimate().offset_sd_deg);
    return 0;
}
