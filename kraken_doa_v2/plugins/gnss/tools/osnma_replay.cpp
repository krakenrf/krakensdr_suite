// The OSNMA engine fed again with the I/NAV pages a decoder logged (GNSS_OSNMA_PAGES=<file> on
// `decoder --file ...`: one line per page given to osnma::Engine - "P svid gst rx_gst host_t
// <word hex32> <osnma hex10>"), optionally with every page's OSNMA field zeroed between A and B s
// after the first page (no satellite carrying OSNMA then: the one sender set or lost). Prints the
// summary every S s of GST, the accessors the slot rule reads, every event but the per-tag ones,
// and an END line. README *Galileo E1*, "Chain expiry".
// Build from kraken_doa_v2/plugins:
//   g++ -std=c++20 -O2 -Ignss -o osnma_replay gnss/tools/osnma_replay.cpp gnss/osnma.cpp gnss/crypto.cpp
//   ./osnma_replay PAGELOG [--zero A B] [--root HEX] [--every S]
// The chain-expiry test (generated sky, test chain's root 776532CE...BA87):
//   gnss_gen g.cu8 --seconds 1500 --channels 1 --sats 6 --gal-osnma --sky E01:40:60,E08:100:35,...
//   GNSS_OSNMA_PAGES=pages.txt decoder --file g.cu8 ... --opt pc_clock=0 --opt osnma_cold_start=1 --opt osnma_root=<root>
//   ./osnma_replay pages.txt --root <root> --zero 250 1200     -> END chain 1, tags growing after 1250 s
#include "osnma.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
using namespace gnss::osnma;

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s PAGELOG [--zero A B] [--root HEX] [--every S]\n", argv[0]);
        return 2;
    }
    double za = -1, zb = -1;
    int every = 60;
    Config cfg;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--zero") && i + 2 < argc) {
            za = atof(argv[++i]);
            zb = atof(argv[++i]);
        } else if (!strcmp(argv[i], "--every") && i + 1 < argc) {
            every = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
            MerkleRoot r;
            if (!parse_merkle_root(argv[++i], &r)) {
                fprintf(stderr, "bad root\n");
                return 2;
            }
            cfg.roots.push_back(r);
        }
    }
    FILE* f = fopen(argv[1], "r");
    if (!f) {
        perror(argv[1]);
        return 1;
    }
    Engine e(cfg);
    char ln[512];
    long long g0 = -1, next = -1, nz = 0;
    auto events = [&]() {
        for (const Event& ev : e.take_events())
            printf("ev %7lld %-14s sv %2d id %2d %s\n", static_cast<long long>(ev.gst - g0), ev_name(ev.type), ev.svid, ev.id,
                   ev.text.c_str());
    };
    while (fgets(ln, sizeof ln, f)) {
        int sv;
        long long gst;
        double rx, host;
        char w[64], o[16];
        if (sscanf(ln, "P %d %lld %lf %lf %40s %12s", &sv, &gst, &rx, &host, w, o) != 6 || strlen(w) != 32 || strlen(o) != 10) continue;
        if (g0 < 0) g0 = next = gst;
        Page p;
        p.svid = sv;
        p.gst = gst;
        p.rx_gst = rx;
        for (int i = 0; i < 16; i++) p.word[static_cast<size_t>(i)] = static_cast<uint8_t>(strtol(std::string(w + 2 * i, 2).c_str(), nullptr, 16));
        for (int i = 0; i < 5; i++) p.osnma[static_cast<size_t>(i)] = static_cast<uint8_t>(strtol(std::string(o + 2 * i, 2).c_str(), nullptr, 16));
        const double rel = static_cast<double>(gst - g0);
        if (rel >= za && rel < zb) {
            p.osnma.fill(0);
            nz++;
        }
        e.add_page(p);
        events();
        if (gst >= next) {
            next += every;
            const Summary s = e.summary();
            printf("sum %7.0f chain %d cid %d hdrcid %d pks %d pkid %d stale %d sv_osnma %d sv_auth %d tags %lld/%lld keys %lld kroot_age %lld\n",
                   rel, s.chain, s.chain_cid, s.cid, s.pks, s.pkid, s.nma_stale, s.sv_osnma, s.sv_auth, static_cast<long long>(s.tags_ok),
                   static_cast<long long>(s.tags_fail), static_cast<long long>(s.keys_ok),
                   s.kroot_gst >= 0 ? static_cast<long long>(s.last_sf - s.kroot_gst) : -1LL);
            printf("    needs %d sends", e.needs_data());
            for (int v = 1; v <= 36; v++)
                if (e.sends_osnma(v) >= 0) printf(" E%02d:%d", v, e.sends_osnma(v));
            printf("\n");
        }
    }
    fclose(f);
    e.flush();
    events();
    const Summary s = e.summary();
    printf("END chain %d cid %d pks %d pkid %d stale %d sv_auth %d tags %lld/%lld keys %lld zeroed pages %lld\n", s.chain, s.chain_cid, s.pks,
           s.pkid, s.nma_stale, s.sv_auth, static_cast<long long>(s.tags_ok), static_cast<long long>(s.tags_fail),
           static_cast<long long>(s.keys_ok), nz);
    return 0;
}
