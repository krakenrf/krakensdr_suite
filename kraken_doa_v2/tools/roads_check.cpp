// roads_check: a road file's figures, its invariants checked, and the test
// searches of docs/dev/nav-road-file.md (not part of kraken_doa).
//   roads_check FILE                      figures + every invariant (exit 0 = all hold)
//   roads_check FILE --dump               the graph as text (nodes, edges, restrictions), for tests
//   roads_check FILE --nearest N [SEED]   nearest() against brute force at N random points, k 1 and 8
//   roads_check FILE --search N KM [SEED] Dijkstra from N random nodes, every node within KM by road:
//                                         the mapping's MB brought in (mincore, Linux) and the time warm;
//                                         KM 0 = the whole graph
//   roads_check FILE --queries N [SEED]   N random calls of every reader function (damaged-file tests)
//   roads_check FILE --snap               nearest() for each stdin line "lat lon r k": one line per snap
// Build (from kraken_doa_v2):
//   g++ -std=c++20 -O2 -Iinclude tools/roads_check.cpp src/roads_file.cpp src/roads_preamble.cpp -lz -pthread
//       -o roads_check
// Windows (MSYS2 UCRT64): the same plus -D_WIN32_WINNT=0x0A00 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -static
// (--search's mincore figures are Linux only).

#include "roads_file.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <queue>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace roads;

namespace {

int g_errors = 0;
void bad(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void bad(const char* fmt, ...) {
    if (g_errors < 40) {
        va_list ap;
        va_start(ap, fmt);
        std::printf("FAIL ");
        std::vprintf(fmt, ap);
        std::printf("\n");
        va_end(ap);
    }
    g_errors++;
}

uint32_t ld32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
           static_cast<uint32_t>(p[3]) << 24;
}
uint64_t ld64(const uint8_t* p) { return static_cast<uint64_t>(ld32(p)) | static_cast<uint64_t>(ld32(p + 4)) << 32; }

const char* SEC_NAMES[SECTION_COUNT] = {"node_pos", "node_flags", "node_inc", "inc",   "pieces",   "shape_off",
                                        "shape",    "attrs",      "str_off",  "str",   "junctions", "restr",
                                        "rtree",    "-",          "-",        "-"};

uint64_t hilbert(int32_t lat_e7, int32_t lon_e7) {
    uint32_t x = static_cast<uint32_t>(static_cast<int64_t>(lon_e7) + 1800000000LL);
    uint32_t y = static_cast<uint32_t>(static_cast<int64_t>(lat_e7) + 900000000LL);
    uint64_t d = 0;
    for (uint32_t s = 1u << 31; s > 0; s >>= 1) {
        const uint32_t rx = (x & s) ? 1u : 0u, ry = (y & s) ? 1u : 0u;
        d += static_cast<uint64_t>(s) * s * ((3u * rx) ^ ry);
        if (ry == 0) {
            if (rx == 1) {
                x = ~x;
                y = ~y;
            }
            std::swap(x, y);
        }
    }
    return d;
}

// The preamble box's longitudes: min > max crosses 180 degrees (rule F2).
// Its width in 1e-7 degrees (360e7 for -180 .. 180), and whether a
// longitude is inside (+180 and -180 are one meridian).
constexpr int64_t LON_C = 3600000000LL;
int64_t box_width(const Preamble& p) {
    if (p.min_lon_e7 == -1800000000 && p.max_lon_e7 == 1800000000) return LON_C;
    return ((static_cast<int64_t>(p.max_lon_e7) - p.min_lon_e7) % LON_C + LON_C) % LON_C;
}
bool lon_in_box(const Preamble& p, int64_t lon) {
    return ((lon - p.min_lon_e7) % LON_C + LON_C) % LON_C <= box_width(p);
}

void figures(const RoadFile& rf) {
    const Preamble& p = rf.preamble();
    std::printf("name \"%s\" version %u bytes %" PRIu64 " made %" PRId64 " osm_time %" PRId64 " left %d\n", p.name.c_str(),
                p.version, p.file_bytes, p.created_ms, p.osm_time_s, p.left_hand ? 1 : 0);
    std::printf("bbox %.7f %.7f %.7f %.7f%s\n", p.min_lat_e7 / 1e7, p.min_lon_e7 / 1e7, p.max_lat_e7 / 1e7,
                p.max_lon_e7 / 1e7, p.min_lon_e7 > p.max_lon_e7 ? " (crosses 180)" : "");
    std::printf("nodes %" PRIu64 " pieces %u edges %" PRIu64 " km %.1f names %" PRIu64 " restrictions %" PRIu64
                " attrs %u\n",
                p.nodes, rf.pieces(), p.edges, p.metres / 1000.0, p.names, p.restrictions, rf.attrs());
    const uint8_t* t = rf.map_data() + SECTION_TABLE_AT;
    std::printf("sections (MB):");
    for (uint32_t i = 0; i < SECTION_COUNT; i++) {
        const uint64_t b = ld64(t + 8 + 24 * i + 8);
        if (b) std::printf(" %s %.2f", SEC_NAMES[i], b / 1e6);
    }
    std::printf("\n");
}

// every invariant of the file (docs/dev/nav-road-file.md "roads_check")
void verify(const RoadFile& rf) {
    const Preamble& pre = rf.preamble();
    const uint32_t N = rf.nodes(), P = rf.pieces();
    int64_t mnla = INT64_MAX, mxla = INT64_MIN;
    auto in_box = [&](const Pos& q) {
        return q.lat_e7 >= pre.min_lat_e7 && q.lat_e7 <= pre.max_lat_e7 && lon_in_box(pre, q.lon_e7);
    };
    // each piece's stretch of longitude, its shape unwrapped: [start, end]
    // east of -180, cut in two where it passes +180 (for the narrowest box)
    std::vector<std::pair<int64_t, int64_t>> stretches;
    // nodes: position in the box, Hilbert order
    uint64_t prev_h = 0;
    for (uint32_t n = 0; n < N; n++) {
        Pos q;
        if (!rf.node_pos(n, &q)) {
            bad("node %u: no position", n);
            continue;
        }
        if (!in_box(q)) bad("node %u outside the box", n);
        const uint64_t h = hilbert(q.lat_e7, q.lon_e7);
        if (n && h < prev_h) bad("node %u out of Hilbert order", n);
        prev_h = h;
        if (rf.node_flags(n) < 0) bad("node %u: no flags", n);
    }
    // out / in lists: every existing edge exactly once in each, at the right node
    std::vector<uint8_t> seen_out(rf.edge_id_limit(), 0), seen_in(rf.edge_id_limit(), 0);
    uint64_t outs = 0;
    for (uint32_t n = 0; n < N; n++) {
        bool ok = rf.out_edges(n, [&](const EdgeRef& r) {
            EdgeInfo e;
            if (!rf.edge(r.edge, &e)) bad("node %u: out edge %u has no info", n, r.edge);
            else if (e.from != n || e.to != r.other || e.length_cm != r.length_cm || e.attr != r.attr)
                bad("node %u: out edge %u disagrees with edge()", n, r.edge);
            if (seen_out[r.edge]++) bad("edge %u twice in out lists", r.edge);
            outs++;
        });
        ok = rf.in_edges(n, [&](const EdgeRef& r) {
            EdgeInfo e;
            if (!rf.edge(r.edge, &e)) bad("node %u: in edge %u has no info", n, r.edge);
            else if (e.to != n || e.from != r.other) bad("node %u: in edge %u disagrees", n, r.edge);
            if (seen_in[r.edge]++) bad("edge %u twice in in lists", r.edge);
        }) && ok;
        if (!ok) bad("node %u: adjacency fails", n);
        const int fl = rf.node_flags(n);
        if (fl >= 0 && (fl & NODE_BARRIER)) {   // a barrier node: one piece
            int k = 0;
            rf.out_edges(n, [&](const EdgeRef&) { k++; });
            rf.in_edges(n, [&](const EdgeRef&) { k++; });
            if (k > 2) bad("barrier node %u has %d edges", n, k);
        }
    }
    if (outs != pre.edges) bad("edges %" PRIu64 " in lists, %" PRIu64 " in the preamble", outs, pre.edges);
    // pieces: ends, lengths from shapes, twins, the box
    uint64_t len_sum = 0, edges = 0;
    std::vector<Pos> s0, s1;
    for (uint32_t p = 0; p < P; p++) {
        uint32_t a, b, len, at, dirs;
        if (!rf.piece(p, &a, &b, &len, &at, &dirs)) {
            bad("piece %u unreadable", p);
            continue;
        }
        if (dirs == 0) bad("piece %u has no direction", p);
        for (uint32_t d = 0; d < 2; d++) {
            const uint32_t e = p * 2 + d;
            const bool ex = (dirs >> d) & 1u;
            if (ex != rf.edge_exists(e)) bad("edge %u existence", e);
            if (ex != (seen_out[e] == 1) || ex != (seen_in[e] == 1)) bad("edge %u in lists %d/%d", e, seen_out[e], seen_in[e]);
            if (ex) edges++;
        }
        if (!rf.edge_shape(p * 2, &s0) || !rf.edge_shape(p * 2 + 1, &s1)) {
            bad("piece %u: no shape", p);
            continue;
        }
        Pos pa, pb;
        rf.node_pos(a, &pa);
        rf.node_pos(b, &pb);
        if (s0.size() < 2 || s0.front().lat_e7 != pa.lat_e7 || s0.front().lon_e7 != pa.lon_e7 ||
            s0.back().lat_e7 != pb.lat_e7 || s0.back().lon_e7 != pb.lon_e7)
            bad("piece %u: shape ends are not its nodes", p);
        std::reverse(s1.begin(), s1.end());
        if (s0.size() != s1.size()) bad("piece %u: twin shapes differ", p);
        else
            for (size_t i = 0; i < s0.size(); i++)
                if (s0[i].lat_e7 != s1[i].lat_e7 || s0[i].lon_e7 != s1[i].lon_e7) {
                    bad("piece %u: twin shapes differ", p);
                    break;
                }
        double m = 0;
        for (size_t i = 0; i + 1 < s0.size(); i++) m += RoadFile::segment_m(s0[i], s0[i + 1]);
        const double cm = std::floor(m * 100 + 0.5);
        if (std::fabs(cm - len) > 1.0) bad("piece %u: length %u cm, shape %.0f cm", p, len, cm);
        len_sum += len;
        int64_t u = s0.empty() ? 0 : s0[0].lon_e7, umin = u, umax = u;
        for (size_t i = 0; i < s0.size(); i++) {
            const Pos& q = s0[i];
            if (!in_box(q)) bad("piece %u: a point outside the box", p);
            mnla = std::min<int64_t>(mnla, q.lat_e7);
            mxla = std::max<int64_t>(mxla, q.lat_e7);
            if (i) {
                int64_t d = static_cast<int64_t>(q.lon_e7) - s0[i - 1].lon_e7;
                if (d > LON_C / 2) d -= LON_C;
                if (d < -LON_C / 2) d += LON_C;
                u += d;
                umin = std::min(umin, u);
                umax = std::max(umax, u);
            }
        }
        if (!s0.empty()) {
            const int64_t a = ((umin + LON_C / 2) % LON_C + LON_C) % LON_C, w = std::min(umax - umin, LON_C);
            if (a + w <= LON_C) stretches.push_back({a, a + w});
            else {
                stretches.push_back({a, LON_C});
                stretches.push_back({0, a + w - LON_C});
            }
        }
        Attr ar;
        if (!rf.attr(at, &ar)) bad("piece %u: attr %u unreadable", p, at);
        else if (ar.road_class < CLASS_MOTORWAY || ar.road_class > CLASS_FERRY) bad("attr %u: class %u", at, ar.road_class);
    }
    if (edges != pre.edges) bad("edges counted %" PRIu64 ", preamble %" PRIu64, edges, pre.edges);
    if ((len_sum + 50) / 100 != pre.metres) bad("metres %" PRIu64 ", preamble %" PRIu64, (len_sum + 50) / 100, pre.metres);
    if (P && (mnla != pre.min_lat_e7 || mxla != pre.max_lat_e7)) bad("the box's latitudes are not the roads'");
    // the narrowest box: its width is 360 degrees less the longest stretch
    // with no road; it crosses 180 only if no such stretch touches 180
    if (P && stretches.empty()) bad("no piece's shape can be read");
    else if (P) {
        std::sort(stretches.begin(), stretches.end());
        std::vector<std::pair<int64_t, int64_t>> m;   // merged, disjoint
        for (const auto& st : stretches) {
            if (!m.empty() && st.first <= m.back().second) m.back().second = std::max(m.back().second, st.second);
            else m.push_back(st);
        }
        int64_t gap = 0;
        bool plain_ok = false;
        const int64_t wrap = LON_C - m.back().second + m.front().first;   // the gap across +-180
        for (size_t i = 0; i + 1 < m.size(); i++) gap = std::max(gap, m[i + 1].first - m[i].second);
        gap = std::max(gap, wrap);
        if (gap > 0) {
            plain_ok = wrap == gap;
            for (size_t i = 0; i + 1 < m.size(); i++)
                if (m[i + 1].first - m[i].second == gap && m[i].second == 0) plain_ok = true;   // starts at -180
        }
        const int64_t want = gap > 0 ? LON_C - gap : LON_C;
        if (box_width(pre) != want)
            bad("the box is %.7f degrees wide, the narrowest is %.7f", box_width(pre) / 1e7, want / 1e7);
        if (pre.min_lon_e7 > pre.max_lon_e7 && plain_ok) bad("the box crosses 180 where one as narrow does not");
        if (pre.min_lon_e7 < -1800000000 || pre.max_lon_e7 > 1800000000) bad("the box's longitudes are out of range");
    }
    // strings: sorted, distinct, no NUL; every attr's ids resolve
    for (uint32_t i = 2; i < rf.strings(); i++) {
        const std::string_view a = rf.str(i - 1), b = rf.str(i);
        if (!(a < b)) bad("strings %u, %u not in order", i - 1, i);
    }
    for (uint32_t i = 1; i < rf.strings(); i++)
        if (rf.str(i).empty() || rf.str(i).find('\0') != std::string_view::npos) bad("string %u empty or has a NUL", i);
    if (rf.strings() != pre.names + 1) bad("strings %u, names %" PRIu64, rf.strings(), pre.names);
    // restrictions: at their node, flag set exactly there
    std::vector<Restriction> rs;
    uint64_t rcount = 0;
    for (uint32_t n = 0; n < N; n++) {
        if (!rf.restrictions(n, &rs)) {
            bad("node %u: restrictions unreadable", n);
            continue;
        }
        const bool flag = (rf.node_flags(n) & NODE_RESTRICTIONS) != 0;
        if (flag != !rs.empty()) bad("node %u: restriction flag %d, %zu entries", n, flag ? 1 : 0, rs.size());
        for (size_t i = 0; i < rs.size(); i++) {
            const Restriction& r = rs[i];
            EdgeInfo f, t;
            if (!rf.edge(r.from_edge, &f) || f.to != n) bad("node %u: restriction from %u not arriving here", n, r.from_edge);
            if (!rf.edge(r.to_edge, &t) || t.from != n) bad("node %u: restriction to %u not leaving here", n, r.to_edge);
            if (i && (rs[i - 1].from_edge > r.from_edge ||
                      (rs[i - 1].from_edge == r.from_edge && rs[i - 1].to_edge > r.to_edge)))
                bad("node %u: restrictions not sorted", n);
        }
        rcount += rs.size();
        uint32_t ref, name;
        const bool ex = rf.node_exit(n, &ref, &name);
        if (ex && !(rf.node_flags(n) & NODE_JUNCTION)) bad("node %u: exit without the junction flag", n);
        if (ex && ref == 0 && name == 0) bad("node %u: exit with no text", n);
    }
    // relations kept against entries: equal relations give the same entries once
    if ((pre.restrictions == 0) != (rcount == 0))
        bad("restrictions %" PRIu64 " kept, %" PRIu64 " entries", pre.restrictions, rcount);
    // the R-tree: each leaf holds its pieces, each box its children
    {
        const uint8_t* t = rf.map_data() + SECTION_TABLE_AT;
        const uint64_t off = ld64(t + 8 + 24 * SEC_RTREE), cnt = ld64(t + 8 + 24 * SEC_RTREE + 16);
        const uint8_t* r = rf.map_data() + off;
        std::vector<uint64_t> first, count;
        uint64_t at = 0, n = (P + RTREE_FANOUT - 1) / RTREE_FANOUT;
        while (n > 0) {
            first.push_back(at);
            count.push_back(n);
            at += n;
            if (n == 1) break;
            n = (n + RTREE_FANOUT - 1) / RTREE_FANOUT;
        }
        if (at != cnt) bad("rtree count");
        auto box = [&](uint64_t i, int32_t* b) {
            for (int k = 0; k < 4; k++) b[k] = static_cast<int32_t>(ld32(r + 16 * i + 4 * k));
        };
        for (uint32_t p = 0; p < P && at == cnt; p++) {
            int32_t b[4];
            box(first[0] + p / RTREE_FANOUT, b);
            rf.edge_shape(p * 2, &s0);
            for (const Pos& q : s0)
                if (q.lat_e7 < b[0] || q.lat_e7 > b[2] || q.lon_e7 < b[1] || q.lon_e7 > b[3])
                    bad("piece %u outside its leaf box", p);
        }
        for (size_t L = 1; L < first.size() && at == cnt; L++)
            for (uint64_t j = 0; j < count[L - 1]; j++) {
                int32_t c[4], b[4];
                box(first[L - 1] + j, c);
                box(first[L] + j / RTREE_FANOUT, b);
                if (c[0] < b[0] || c[1] < b[1] || c[2] > b[2] || c[3] > b[3]) bad("rtree level %zu box %" PRIu64, L, j);
            }
    }
}

void dump(const RoadFile& rf) {
    std::printf("left %d nodes %u pieces %u edges %" PRIu64 " restrictions %" PRIu64 "\n",
                rf.preamble().left_hand ? 1 : 0, rf.nodes(), rf.pieces(), rf.preamble().edges,
                rf.preamble().restrictions);
    for (uint32_t n = 0; n < rf.nodes(); n++) {
        Pos q;
        rf.node_pos(n, &q);
        uint32_t ref = 0, name = 0;
        const bool ex = rf.node_exit(n, &ref, &name);
        std::printf("N %u %d %d %d", n, q.lat_e7, q.lon_e7, rf.node_flags(n));
        if (ex) std::printf(" exit \"%.*s\" \"%.*s\"", static_cast<int>(rf.str(ref).size()), rf.str(ref).data(),
                            static_cast<int>(rf.str(name).size()), rf.str(name).data());
        std::printf("\n");
    }
    std::vector<Pos> s;
    for (uint32_t p = 0; p < rf.pieces(); p++) {
        uint32_t a, b, len, at, dirs;
        rf.piece(p, &a, &b, &len, &at, &dirs);
        Attr ar;
        rf.attr(at, &ar);
        rf.edge_shape(p * 2, &s);
        std::printf("P %u %u %u len %u dirs %u class %u speed %d flags %u name \"%.*s\" ref \"%.*s\" dest \"%.*s\" "
                    "destref \"%.*s\" shape",
                    p, a, b, len, dirs, ar.road_class, ar.maxspeed_kmh, ar.flags, static_cast<int>(rf.str(ar.name).size()),
                    rf.str(ar.name).data(), static_cast<int>(rf.str(ar.ref).size()), rf.str(ar.ref).data(),
                    static_cast<int>(rf.str(ar.destination).size()), rf.str(ar.destination).data(),
                    static_cast<int>(rf.str(ar.destination_ref).size()), rf.str(ar.destination_ref).data());
        for (const Pos& q : s) std::printf(" %d,%d", q.lat_e7, q.lon_e7);
        std::printf("\n");
    }
    std::vector<Restriction> rs;
    for (uint32_t n = 0; n < rf.nodes(); n++) {
        rf.restrictions(n, &rs);
        for (const Restriction& r : rs)
            std::printf("R %u from %u to %u %s %u\n", n, r.from_edge, r.to_edge, r.only ? "only" : "no", r.type);
    }
}

double frand(std::mt19937_64& g) { return std::uniform_real_distribution<double>(0.0, 1.0)(g); }

// nearest() against every piece, at random points in and around the box
int nearest_test(const RoadFile& rf, int count, uint64_t seed) {
    const Preamble& p = rf.preamble();
    std::mt19937_64 g(seed);
    struct Q {
        double lat, lon, r;
        int k;
    };
    std::vector<Q> qs;
    const double margin = 0.05;
    // a box that crosses 180 degrees: points near its roads' longitudes
    for (int i = 0; i < count; i++) {
        double lat = p.min_lat_e7 / 1e7 - margin + frand(g) * ((p.max_lat_e7 - p.min_lat_e7) / 1e7 + 2 * margin);
        double lon;
        if (i % 2 == 0 && rf.nodes()) {   // half near a random node (on land), half anywhere in the box
            Pos q;
            rf.node_pos(static_cast<uint32_t>(g() % rf.nodes()), &q);
            lat = q.lat_e7 / 1e7 + (frand(g) - 0.5) * 0.02;
            lon = q.lon_e7 / 1e7 + (frand(g) - 0.5) * 0.02;
        } else {
            lon = p.min_lon_e7 / 1e7 - margin + frand(g) * (box_width(p) / 1e7 + 2 * margin);
        }
        lat = std::clamp(lat, -90.0, 90.0);
        if (lon > 180) lon -= 360;
        if (lon < -180) lon += 360;
        const double radii[3] = {200.0, 2000.0, 20000.0};
        qs.push_back(Q{lat, lon, radii[i % 3], 1});
        qs.push_back(Q{lat, lon, radii[(i + 1) % 3], 8});
    }
    std::atomic<int> next{0}, mismatches{0};
    std::atomic<int64_t> found{0};
    const unsigned th = std::max(1u, std::thread::hardware_concurrency());
    std::vector<std::thread> ts;
    for (unsigned t = 0; t < th; t++)
        ts.emplace_back([&]() {
            std::vector<Snap> got;
            std::vector<std::pair<double, uint32_t>> all;
            for (;;) {
                const int i = next++;
                if (i >= static_cast<int>(qs.size())) return;
                const Q& q = qs[static_cast<size_t>(i)];
                const int n = rf.nearest(q.lat, q.lon, q.r, q.k, &got);
                all.clear();
                for (uint32_t pc = 0; pc < rf.pieces(); pc++) {
                    Snap s;
                    if (rf.piece_distance(pc, q.lat, q.lon, &s) && s.distance_m <= q.r) all.push_back({s.distance_m, pc});
                }
                std::sort(all.begin(), all.end());
                if (all.size() > static_cast<size_t>(q.k)) all.resize(static_cast<size_t>(q.k));
                bool ok = n == static_cast<int>(all.size());
                for (size_t j = 0; ok && j < all.size(); j++)
                    ok = got[j].piece == all[j].second && got[j].distance_m == all[j].first;
                if (!ok) {
                    if (mismatches++ < 10)
                        std::printf("FAIL nearest %.7f %.7f r %.0f k %d: got %d, brute force %zu\n", q.lat, q.lon, q.r,
                                    q.k, n, all.size());
                }
                found += n > 0 ? n : 0;
            }
        });
    for (auto& t : ts) t.join();
    std::printf("nearest: %zu queries, %d mismatches, %" PRId64 " snaps found\n", qs.size(), mismatches.load(),
                static_cast<int64_t>(found.load()));
    return mismatches.load() ? 1 : 0;
}

#ifdef __linux__
double mapped_mb(const RoadFile& rf) {
    const long ps = sysconf(_SC_PAGESIZE);
    const size_t n = (rf.map_size() + ps - 1) / ps;
    std::vector<unsigned char> v(n);
    if (mincore(const_cast<uint8_t*>(rf.map_data()), rf.map_size(), v.data()) != 0) return -1;
    size_t k = 0;
    for (unsigned char c : v) k += c & 1;
    return k * static_cast<double>(ps) / 1e6;
}
#endif

// Dijkstra from a node: settles every node within max_cm (0 = all)
uint64_t settle(const RoadFile& rf, uint32_t start, uint64_t max_cm, std::vector<uint64_t>& dist) {
    std::fill(dist.begin(), dist.end(), UINT64_MAX);
    using E = std::pair<uint64_t, uint32_t>;
    std::priority_queue<E, std::vector<E>, std::greater<E>> q;
    dist[start] = 0;
    q.push({0, start});
    uint64_t settled = 0;
    while (!q.empty()) {
        const E e = q.top();
        q.pop();
        if (e.first != dist[e.second]) continue;
        settled++;
        rf.out_edges(e.second, [&](const EdgeRef& r) {
            const uint64_t d = e.first + r.length_cm;
            if (max_cm && d > max_cm) return;
            if (d < dist[r.other]) {
                dist[r.other] = d;
                q.push({d, r.other});
            }
        });
    }
    return settled;
}

int search_test(const std::string& path, int count, double km, uint64_t seed) {
    std::mt19937_64 g(seed);
    for (int i = 0; i < count; i++) {
#ifdef __linux__
        {   // the file out of the page cache first: what one search brings in
            const int fd = open(path.c_str(), O_RDONLY);
            if (fd >= 0) {
                posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
                close(fd);
            }
        }
#endif
        RoadFile rf;
        std::string why;
        if (!rf.open(path, &why)) {
            std::printf("FAIL open: %s\n", why.c_str());
            return 1;
        }
        std::vector<uint64_t> dist(rf.nodes());
        const uint32_t start = static_cast<uint32_t>(g() % rf.nodes());
        const uint64_t max_cm = static_cast<uint64_t>(km * 100000.0);
#ifdef __linux__
        const double before = mapped_mb(rf);
#else
        const double before = 0;
#endif
        auto t0 = std::chrono::steady_clock::now();
        const uint64_t settled = settle(rf, start, max_cm, dist);
        const double cold = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
#ifdef __linux__
        const double after = mapped_mb(rf);
#else
        const double after = -1;
#endif
        t0 = std::chrono::steady_clock::now();
        settle(rf, start, max_cm, dist);
        const double warm = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("search start %u settled %" PRIu64 " mapping_mb %.2f (before %.2f) cold_ms %.1f warm_ms %.1f\n", start,
                    settled, after, before, cold * 1e3, warm * 1e3);
    }
    return 0;
}

// random calls of every function (for damaged files: none may crash)
void queries(const RoadFile& rf, int count, uint64_t seed) {
    std::mt19937_64 g(seed);
    std::vector<Pos> s;
    std::vector<Snap> sn;
    std::vector<Restriction> rs;
    uint64_t sink = 0;
    const uint32_t N = rf.nodes() + 3, E = rf.edge_id_limit() + 5;
    for (int i = 0; i < count; i++) {
        const uint32_t n = static_cast<uint32_t>(g() % N), e = static_cast<uint32_t>(g() % E);
        Pos q;
        if (rf.node_pos(n, &q)) sink += static_cast<uint32_t>(q.lat_e7);
        sink += static_cast<uint32_t>(rf.node_flags(n));
        rf.out_edges(n, [&](const EdgeRef& r) { sink += r.edge + r.other; });
        rf.in_edges(n, [&](const EdgeRef& r) { sink += r.edge + r.other; });
        EdgeInfo ei;
        if (rf.edge(e, &ei)) sink += ei.length_cm;
        if (rf.edge_shape(e, &s)) sink += s.size();
        Attr a;
        if (rf.attr(static_cast<uint32_t>(g() % (rf.attrs() + 3)), &a)) sink += a.name;
        sink += rf.str(static_cast<uint32_t>(g() % (rf.strings() + 3))).size();
        uint32_t r1, r2;
        if (rf.node_exit(n, &r1, &r2)) sink += r1;
        if (rf.restrictions(n, &rs)) sink += rs.size();
        const Preamble& p = rf.preamble();
        const double lat = std::clamp((p.min_lat_e7 + frand(g) * (static_cast<double>(p.max_lat_e7) - p.min_lat_e7)) / 1e7, -90.0, 90.0);
        double lon = (p.min_lon_e7 + frand(g) * static_cast<double>(box_width(p))) / 1e7;
        if (lon > 180) lon -= 360;
        if (i % 8 == 0) sink += static_cast<uint64_t>(rf.nearest(lat, lon, 5000, 8, &sn) + 1);
    }
    std::printf("queries %d done (%" PRIu64 ")\n", count, sink & 0xFF);
}

}   // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: roads_check FILE [--dump | --nearest N [SEED] | --search N KM [SEED] | --queries N [SEED] | --snap]\n");
        return 2;
    }
    const std::string path = argv[1];
    const std::string mode = argc > 2 ? argv[2] : "";
    if (mode == "--search") {
        const int n = argc > 3 ? std::atoi(argv[3]) : 20;
        const double km = argc > 4 ? std::atof(argv[4]) : 30;
        const uint64_t seed = argc > 5 ? std::strtoull(argv[5], nullptr, 10) : 1;
        return search_test(path, n, km, seed);
    }
    RoadFile rf;
    std::string why;
    if (!rf.open(path, &why)) {
        std::printf("open failed: %s\n", why.c_str());
        return 3;
    }
    if (mode == "--dump") {
        dump(rf);
        return 0;
    }
    if (mode == "--nearest") {
        const int n = argc > 3 ? std::atoi(argv[3]) : 100;
        const uint64_t seed = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 1;
        return nearest_test(rf, n, seed);
    }
    if (mode == "--snap") {
        double lat, lon, r;
        int k;
        std::vector<Snap> got;
        while (std::scanf("%lf %lf %lf %d", &lat, &lon, &r, &k) == 4) {
            const int n = rf.nearest(lat, lon, r, k, &got);
            std::printf("Q %.7f %.7f %d\n", lat, lon, n);
            for (int i = 0; i < n; i++) {
                const Snap& s = got[static_cast<size_t>(i)];
                std::printf("S %u %.9f %.9f %.4f %.4f %u %u\n", s.piece, s.lat, s.lon, s.distance_m, s.along_m,
                            s.length_cm, s.edge_ab);
            }
        }
        return 0;
    }
    if (mode == "--queries") {
        const int n = argc > 3 ? std::atoi(argv[3]) : 1000;
        const uint64_t seed = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 1;
        queries(rf, n, seed);
        verify(rf);
        std::printf("verify: %d failures\n", g_errors);
        return 0;
    }
    figures(rf);
    const auto t0 = std::chrono::steady_clock::now();
    verify(rf);
    std::printf("verify: %d failures (%.1f s)\n", g_errors,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    return g_errors ? 1 : 0;
}
