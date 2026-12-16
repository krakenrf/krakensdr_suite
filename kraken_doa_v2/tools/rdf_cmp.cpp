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
#include "rdf_engine.hpp"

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
    std::printf("%u %d %d\n", recs, g.late(), g.far());
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--gate") == 0) return gate_cmp(argc, argv);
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
