// A prepared road file: opened, and everything in it asked for
#include "roads_file.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace {
// the two checksums and the size made right again (a crafted file has them right)
void put32(std::string& t, size_t at, uint32_t v) { memcpy(&t[at], &v, 4); }
void seal(std::string& t) {
    const size_t crc_at = roads::SECTION_TABLE_AT + roads::SECTION_TABLE_BYTES - 8;
    if (t.size() < crc_at + 8) return;
    const auto* b = reinterpret_cast<const Bytef*>(t.data());
    const uint64_t n = t.size();
    memcpy(&t[16], &n, 8);
    put32(t, 124, static_cast<uint32_t>(crc32(crc32(0, b, 124), b + 128, 128)));
    put32(t, crc_at, static_cast<uint32_t>(crc32(0, b + roads::SECTION_TABLE_AT, static_cast<uInt>(crc_at - roads::SECTION_TABLE_AT))));
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const std::string p = std::string(getenv("KT_OUT") ? getenv("KT_OUT") : ".") + "/in-" + std::to_string(getpid()) + ".roads";
    {
        std::string t(reinterpret_cast<const char*>(data), size);
        seal(t);
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(t.data(), static_cast<std::streamsize>(t.size()));
    }
    roads::RoadFile r;
    std::string why;
    if (r.open(p, &why)) {
        volatile uint64_t sum = 0;
        const uint32_t N = std::min<uint32_t>(r.nodes(), 300), E = std::min<uint32_t>(r.edge_id_limit(), 600);
        std::vector<roads::Pos> pts;
        std::vector<roads::Restriction> rs;
        std::vector<roads::Snap> sn;
        for (uint32_t n = 0; n < N; n++) {
            roads::Pos q;
            uint32_t a = 0, b = 0;
            if (r.node_pos(n, &q)) r.nearest(q.lat_e7 * 1e-7, q.lon_e7 * 1e-7, 300, 8, &sn);
            r.node_flags(n);
            if (r.node_exit(n, &a, &b)) sum += r.str(a).size() + r.str(b).size();
            auto see = [&](const roads::EdgeRef& e) { sum += e.edge; return true; };
            r.out_edges(n, see);
            r.in_edges(n, see);
            r.restrictions(n, &rs);
        }
        for (uint32_t e = 0; e < E; e++) {
            roads::EdgeInfo i;
            if (r.edge(e, &i)) {
                roads::Attr at;
                if (r.attr(i.attr, &at)) sum += r.str(at.name).size() + r.str(at.ref).size() + r.str(at.destination).size();
            }
            r.edge_shape(e, &pts);
        }
        for (uint32_t s = 0; s < std::min<uint32_t>(r.strings(), 500); s++)
            for (char c : r.str(s)) sum += static_cast<unsigned char>(c);
    }
    r.close();
    unlink(p.c_str());
    return 0;
}
