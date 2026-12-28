// A road file, read in place: include/roads_file.hpp, docs/dev/nav-road-file.md.

#if !defined(_WIN32) && !defined(_FILE_OFFSET_BITS)
#define _FILE_OFFSET_BITS 64
#endif

#include "roads_file.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include <zlib.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace roads {
namespace {

uint32_t ld32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
           static_cast<uint32_t>(p[3]) << 24;
}
uint64_t ld64(const uint8_t* p) { return static_cast<uint64_t>(ld32(p)) | static_cast<uint64_t>(ld32(p + 4)) << 32; }

constexpr double PI = 3.14159265358979323846;
constexpr double WGS84_A = 6378137.0;
constexpr double WGS84_F = 1.0 / 298.257223563;
constexpr int64_t LAT_MAX = 900000000LL, LON_MAX = 1800000000LL;

// a varint of at most 5 bytes (a 32-bit zigzag value) from [*p, e)
bool varint32(const uint8_t** p, const uint8_t* e, uint64_t* out) {
    uint64_t v = 0;
    for (int i = 0; i < 5; i++) {
        if (*p >= e) return false;
        const uint8_t b = *(*p)++;
        v |= static_cast<uint64_t>(b & 0x7f) << (7 * i);
        if (!(b & 0x80)) {
            *out = v;
            return true;
        }
    }
    return false;
}
int64_t unzig(uint64_t v) { return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1); }

// d (1e-7 degrees of longitude) into [-180, 180) degrees
double wrap_lon(double d) {
    if (d >= 1.8e9 || d < -1.8e9) d -= 3.6e9 * std::floor((d + 1.8e9) / 3.6e9);
    return d;
}

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? static_cast<size_t>(n) : 1u, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}
#endif

// The tangent-plane metric of nearest(): metres per 1e-7 degree of latitude
// and of longitude at the query's latitude (WGS84 radii of curvature).
struct Metric {
    double qlat, qlon;   // 1e-7 degrees
    double ky, kx;
    void set(double lat_deg, double lon_deg) {
        qlat = lat_deg * 1e7;
        qlon = lon_deg * 1e7;
        const double phi = lat_deg * PI / 180.0;
        const double e2 = WGS84_F * (2 - WGS84_F);
        const double s = std::sin(phi);
        const double w = 1 - e2 * s * s;
        const double m = WGS84_A * (1 - e2) / (w * std::sqrt(w));
        const double n = WGS84_A / std::sqrt(w);
        ky = m * PI / 180.0 / 1e7;
        kx = n * std::cos(phi) * PI / 180.0 / 1e7;
        if (kx < 0) kx = 0;
    }
    // the lower bound of the distance to anything inside a box
    double box_bound(int32_t min_lat, int32_t min_lon, int32_t max_lat, int32_t max_lon) const {
        double dy = 0;
        if (qlat < min_lat) dy = (min_lat - qlat) * ky;
        else if (qlat > max_lat) dy = (qlat - max_lat) * ky;
        double dx = 0;
        const bool full = static_cast<int64_t>(min_lon) <= -LON_MAX && static_cast<int64_t>(max_lon) >= LON_MAX;
        if (!full && (qlon < min_lon || qlon > max_lon)) {
            const double a = std::fabs(wrap_lon(qlon - min_lon)), b = std::fabs(wrap_lon(qlon - max_lon));
            dx = (a < b ? a : b) * kx;
        }
        return std::sqrt(dx * dx + dy * dy);
    }
};

}   // namespace

// ---- open / close ----

bool RoadFile::open(const std::string& path, std::string* why) {
    close();
    auto fail = [&](const char* s) {
        close();
        if (why) *why = s;
        return false;
    };
    // the preamble first, from the file: its sentence for a file too short to map
    {
        Preamble p;
        std::string w;
        if (!preamble_read(path, &p, &w)) {
            if (why) *why = w;
            return false;
        }
    }
#ifdef _WIN32
    HANDLE f = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (f == INVALID_HANDLE_VALUE) return fail("can't be read");
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < static_cast<LONGLONG>(SECTIONS_AT) ||
        static_cast<unsigned long long>(sz.QuadPart) > static_cast<unsigned long long>(SIZE_MAX)) {
        CloseHandle(f);
        return fail(sz.QuadPart < static_cast<LONGLONG>(SECTIONS_AT) ? "cut short" : "can't be read");
    }
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(f);
    if (!m) return fail("can't be read");
    void* v = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(m);
    if (!v) return fail("can't be read");
    base_ = static_cast<const uint8_t*>(v);
    size_ = static_cast<uint64_t>(sz.QuadPart);
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail("can't be read");
    struct stat st {};
    if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(SECTIONS_AT) ||
        static_cast<unsigned long long>(st.st_size) > static_cast<unsigned long long>(SIZE_MAX)) {
        const bool short_file = st.st_size < static_cast<off_t>(SECTIONS_AT);
        ::close(fd);
        return fail(short_file ? "cut short" : "can't be read");
    }
    void* v = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (v == MAP_FAILED) return fail("can't be read");
    // a route touches a few pages here and there: no read-ahead of the rest
    posix_madvise(v, static_cast<size_t>(st.st_size), POSIX_MADV_RANDOM);
    base_ = static_cast<const uint8_t*>(v);
    size_ = static_cast<uint64_t>(st.st_size);
#endif
    std::string w;
    if (!preamble_decode(base_, size_, &pre_, &w)) {
        close();
        if (why) *why = w;
        return false;
    }
    // the section table
    const uint8_t* t = base_ + SECTION_TABLE_AT;
    if (ld32(t) != SECTION_MAGIC || ld32(t + 4) != SECTION_COUNT) return fail("damaged");
    const uint32_t crc_at = static_cast<uint32_t>(SECTION_TABLE_BYTES - 8);
    if (ld32(t + crc_at) != static_cast<uint32_t>(crc32(crc32(0L, Z_NULL, 0), t, crc_at))) return fail("damaged");
    struct Sec {
        uint64_t off, bytes, count;
    } s[SECTION_COUNT];
    for (uint32_t i = 0; i < SECTION_COUNT; i++) {
        s[i].off = ld64(t + 8 + 24 * i);
        s[i].bytes = ld64(t + 8 + 24 * i + 8);
        s[i].count = ld64(t + 8 + 24 * i + 16);
        if (s[i].bytes == 0) {   // (never read: no offset from the file to add up either)
            s[i].off = 0;
            continue;
        }
        if (s[i].off < SECTIONS_AT || s[i].off > size_ || s[i].bytes > size_ - s[i].off) return fail("damaged");
    }
    auto rec = [&](uint32_t i, uint64_t sz) { return s[i].count <= (UINT64_MAX / sz) && s[i].bytes == s[i].count * sz; };
    if (!rec(SEC_NODE_POS, 8) || !rec(SEC_NODE_FLAGS, 1) || !rec(SEC_NODE_INC, 4) || !rec(SEC_INC, 4) ||
        !rec(SEC_PIECES, 16) || !rec(SEC_SHAPE_OFF, 4) || !rec(SEC_SHAPE, 1) || !rec(SEC_ATTRS, 20) ||
        !rec(SEC_STR_OFF, 4) || !rec(SEC_STR, 1) || !rec(SEC_JUNCTIONS, 12) || !rec(SEC_RESTR, 16) ||
        !rec(SEC_RTREE, 16))
        return fail("damaged");
    const uint64_t nn = s[SEC_NODE_POS].count, np = s[SEC_PIECES].count;
    if (nn != pre_.nodes || nn >= NO_NODE || s[SEC_NODE_FLAGS].count != nn || s[SEC_NODE_INC].count != nn + 1 ||
        np > 0x7FFFFFFFu || s[SEC_INC].count != 2 * np || s[SEC_SHAPE_OFF].count != np + 1 ||
        s[SEC_SHAPE].count > 0xFFFFFFFFu || s[SEC_ATTRS].count > 0x3FFFFFFFu || s[SEC_STR_OFF].count < 2 ||
        s[SEC_STR_OFF].count > 0xFFFFFFFFu || s[SEC_STR].count > 0xFFFFFFFFu ||
        s[SEC_STR_OFF].count - 2 != pre_.names || pre_.edges > 2 * np || s[SEC_JUNCTIONS].count > 0xFFFFFFFFu ||
        s[SEC_RESTR].count > 0xFFFFFFFFu)
        return fail("damaged");
    nodes_ = static_cast<uint32_t>(nn);
    pieces_ = static_cast<uint32_t>(np);
    inc_count_ = static_cast<uint32_t>(2 * np);
    attrs_ = static_cast<uint32_t>(s[SEC_ATTRS].count);
    strings_ = static_cast<uint32_t>(s[SEC_STR_OFF].count - 1);
    shape_bytes_ = static_cast<uint32_t>(s[SEC_SHAPE].count);
    str_bytes_ = static_cast<uint32_t>(s[SEC_STR].count);
    junctions_ = static_cast<uint32_t>(s[SEC_JUNCTIONS].count);
    restr_ = static_cast<uint32_t>(s[SEC_RESTR].count);
    node_pos_ = base_ + s[SEC_NODE_POS].off;
    node_flags_ = base_ + s[SEC_NODE_FLAGS].off;
    node_inc_ = base_ + s[SEC_NODE_INC].off;
    inc_ = base_ + s[SEC_INC].off;
    pieces_p_ = base_ + s[SEC_PIECES].off;
    shape_off_ = base_ + s[SEC_SHAPE_OFF].off;
    shape_ = base_ + s[SEC_SHAPE].off;
    attrs_p_ = base_ + s[SEC_ATTRS].off;
    str_off_ = base_ + s[SEC_STR_OFF].off;
    str_ = base_ + s[SEC_STR].off;
    junc_ = base_ + s[SEC_JUNCTIONS].off;
    restr_p_ = base_ + s[SEC_RESTR].off;
    rtree_ = base_ + s[SEC_RTREE].off;
    // the CSR arrays' ends (the middles are checked at use)
    if (ld32(node_inc_) != 0 || ld32(node_inc_ + 4ull * nn) != inc_count_) return fail("damaged");
    if (ld32(shape_off_) != 0 || ld32(shape_off_ + 4ull * np) != shape_bytes_) return fail("damaged");
    if (ld32(str_off_) != 0 || ld32(str_off_ + 4) != 0 || ld32(str_off_ + 4ull * strings_) != str_bytes_)
        return fail("damaged");
    // the R-tree's levels follow from the piece count
    rt_levels_ = 0;
    uint64_t at = 0, n = (np + RTREE_FANOUT - 1) / RTREE_FANOUT;
    while (n > 0) {
        if (rt_levels_ >= static_cast<uint32_t>(RT_MAX_LEVELS)) return fail("damaged");
        rt_first_[rt_levels_] = static_cast<uint32_t>(at);
        rt_count_[rt_levels_] = static_cast<uint32_t>(n);
        rt_levels_++;
        at += n;
        if (n == 1) break;
        n = (n + RTREE_FANOUT - 1) / RTREE_FANOUT;
    }
    if (at != s[SEC_RTREE].count) return fail("damaged");
    return true;
}

void RoadFile::close() {
    if (base_) {
#ifdef _WIN32
        UnmapViewOfFile(base_);
#else
        munmap(const_cast<uint8_t*>(base_), static_cast<size_t>(size_));
#endif
    }
    base_ = nullptr;
    size_ = 0;
    pre_ = Preamble();
    nodes_ = pieces_ = attrs_ = strings_ = inc_count_ = 0;
    junctions_ = restr_ = shape_bytes_ = str_bytes_ = 0;
    rt_levels_ = 0;
}

// ---- lookups ----

bool RoadFile::node_exit(uint32_t n, uint32_t* ref, uint32_t* name) const {
    if (n >= nodes_) return false;
    uint32_t lo = 0, hi = junctions_;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (ld32(junc_ + 12ull * mid) < n) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= junctions_ || ld32(junc_ + 12ull * lo) != n) return false;
    const uint32_t r = ld32(junc_ + 12ull * lo + 4), nm = ld32(junc_ + 12ull * lo + 8);
    if (r >= strings_ || nm >= strings_) return false;
    *ref = r;
    *name = nm;
    return true;
}

bool RoadFile::edge(uint32_t e, EdgeInfo* out) const {
    uint32_t a, b, len, at, dirs;
    if (!piece_raw(e >> 1, &a, &b, &len, &at, &dirs)) return false;
    const uint32_t dir = e & 1u;
    if (!(dirs & (1u << dir))) return false;
    out->edge = e;
    out->piece = e >> 1;
    out->from = dir ? b : a;
    out->to = dir ? a : b;
    out->length_cm = len;
    out->attr = at;
    out->twin_exists = (dirs & (1u << (dir ^ 1u))) != 0;
    return true;
}

bool RoadFile::attr(uint32_t a, Attr* out) const {
    if (a >= attrs_) return false;
    const uint8_t* r = attrs_p_ + 20ull * a;
    out->road_class = r[0];
    out->maxspeed_kmh = r[1] == 255 ? -1 : static_cast<int16_t>(r[1]);
    out->flags = static_cast<uint16_t>(r[2] | r[3] << 8);
    out->name = ld32(r + 4);
    out->ref = ld32(r + 8);
    out->destination = ld32(r + 12);
    out->destination_ref = ld32(r + 16);
    if (out->name >= strings_ || out->ref >= strings_ || out->destination >= strings_ ||
        out->destination_ref >= strings_)
        return false;
    return true;
}

std::string_view RoadFile::str(uint32_t id) const {
    if (id == 0 || id >= strings_) return std::string_view();
    const uint32_t b = ld32(str_off_ + 4ull * id), e = ld32(str_off_ + 4ull * id + 4);
    if (b > e || e > str_bytes_ || e - b > STR_MAX_BYTES) return std::string_view();
    return std::string_view(reinterpret_cast<const char*>(str_ + b), e - b);
}

bool RoadFile::shape_points(uint32_t p, std::vector<Pos>* pts) const {
    pts->clear();
    uint32_t a, b, len, at, dirs;
    if (!piece_raw(p, &a, &b, &len, &at, &dirs)) return false;
    const uint32_t sb = ld32(shape_off_ + 4ull * p), se = ld32(shape_off_ + 4ull * p + 4);
    // the format's bound before anything is allocated (rule F4): at most
    // SHAPE_MAX_POINTS - 2 inner points of at most 10 bytes each
    if (sb > se || se > shape_bytes_ || se - sb > SHAPE_MAX_BYTES) return false;
    Pos pa, pb;
    node_pos(a, &pa);
    node_pos(b, &pb);
    pts->reserve(std::min<uint32_t>(2 + (se - sb) / 2, SHAPE_MAX_POINTS));
    pts->push_back(pa);
    int64_t lat = pa.lat_e7, lon = pa.lon_e7;
    const uint8_t* q = shape_ + sb;
    const uint8_t* qe = shape_ + se;
    while (q < qe) {
        uint64_t dla, dlo;
        if (pts->size() + 1 >= SHAPE_MAX_POINTS || !varint32(&q, qe, &dla) || !varint32(&q, qe, &dlo)) {
            pts->clear();
            return false;
        }
        lat += unzig(dla);
        lon += unzig(dlo);
        if (lat < -LAT_MAX || lat > LAT_MAX || lon < -LON_MAX || lon > LON_MAX) {
            pts->clear();
            return false;
        }
        Pos x;
        x.lat_e7 = static_cast<int32_t>(lat);
        x.lon_e7 = static_cast<int32_t>(lon);
        pts->push_back(x);
    }
    pts->push_back(pb);
    return true;
}

bool RoadFile::edge_shape(uint32_t e, std::vector<Pos>* pts) const {
    if (!shape_points(e >> 1, pts)) return false;
    if (e & 1u) std::reverse(pts->begin(), pts->end());
    return true;
}

bool RoadFile::restrictions(uint32_t n, std::vector<Restriction>* out) const {
    out->clear();
    if (n >= nodes_) return false;
    uint32_t lo = 0, hi = restr_;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (ld32(restr_p_ + 16ull * mid) < n) lo = mid + 1;
        else hi = mid;
    }
    const uint32_t limit = edge_id_limit();
    for (uint32_t i = lo; i < restr_ && ld32(restr_p_ + 16ull * i) == n; i++) {
        if (out->size() >= NODE_MAX_LIST) {   // no real node has that many
            out->clear();
            return false;
        }
        const uint8_t* r = restr_p_ + 16ull * i;
        Restriction x;
        x.from_edge = ld32(r + 4);
        x.to_edge = ld32(r + 8);
        const uint32_t k = ld32(r + 12);
        x.type = static_cast<uint8_t>(k & 0xFF);
        x.only = (k >> 8) & 1u;
        if (x.from_edge >= limit || x.to_edge >= limit || x.type < TURN_LEFT || x.type > TURN_EXIT) {
            out->clear();
            return false;
        }
        out->push_back(x);
    }
    return true;
}

// ---- lengths ----

double RoadFile::segment_m(Pos a, Pos b) {
    if (a.lat_e7 == b.lat_e7 && a.lon_e7 == b.lon_e7) return 0.0;
    const double f = WGS84_F, A = WGS84_A, B = WGS84_A * (1 - WGS84_F);
    const double d2r = PI / 180.0 / 1e7;
    const double phi1 = a.lat_e7 * d2r, phi2 = b.lat_e7 * d2r;
    int64_t dl = static_cast<int64_t>(b.lon_e7) - a.lon_e7;
    if (dl > LON_MAX) dl -= 2 * LON_MAX;
    else if (dl < -LON_MAX) dl += 2 * LON_MAX;
    const double L = static_cast<double>(dl) * d2r;
    const double u1 = std::atan((1 - f) * std::tan(phi1)), u2 = std::atan((1 - f) * std::tan(phi2));
    const double su1 = std::sin(u1), cu1 = std::cos(u1), su2 = std::sin(u2), cu2 = std::cos(u2);
    double lambda = L, sin_sigma = 0, cos_sigma = 0, sigma = 0, cos2_alpha = 0, cos_2sm = 0;
    bool converged = false;
    for (int it = 0; it < 200; it++) {
        const double sl = std::sin(lambda), cl = std::cos(lambda);
        const double t1 = cu2 * sl, t2 = cu1 * su2 - su1 * cu2 * cl;
        sin_sigma = std::sqrt(t1 * t1 + t2 * t2);
        if (sin_sigma == 0) return 0.0;
        cos_sigma = su1 * su2 + cu1 * cu2 * cl;
        sigma = std::atan2(sin_sigma, cos_sigma);
        const double sin_alpha = cu1 * cu2 * sl / sin_sigma;
        cos2_alpha = 1 - sin_alpha * sin_alpha;
        cos_2sm = cos2_alpha != 0 ? cos_sigma - 2 * su1 * su2 / cos2_alpha : 0;
        const double C = f / 16 * cos2_alpha * (4 + f * (4 - 3 * cos2_alpha));
        const double prev = lambda;
        lambda = L + (1 - C) * f * sin_alpha *
                         (sigma + C * sin_sigma * (cos_2sm + C * cos_sigma * (-1 + 2 * cos_2sm * cos_2sm)));
        if (std::fabs(lambda - prev) < 1e-12) {
            converged = true;
            break;
        }
    }
    if (!converged) {
        // nearly antipodal (no road has such a segment): the sphere of the mean radius
        const double dphi = phi2 - phi1;
        const double h = std::sin(dphi / 2) * std::sin(dphi / 2) +
                         std::cos(phi1) * std::cos(phi2) * std::sin(L / 2) * std::sin(L / 2);
        return 2 * 6371008.8 * std::asin(std::sqrt(std::min(1.0, h)));
    }
    const double u_sq = cos2_alpha * (A * A - B * B) / (B * B);
    const double AA = 1 + u_sq / 16384 * (4096 + u_sq * (-768 + u_sq * (320 - 175 * u_sq)));
    const double BB = u_sq / 1024 * (256 + u_sq * (-128 + u_sq * (74 - 47 * u_sq)));
    const double ds =
        BB * sin_sigma *
        (cos_2sm + BB / 4 *
                       (cos_sigma * (-1 + 2 * cos_2sm * cos_2sm) -
                        BB / 6 * cos_2sm * (-3 + 4 * sin_sigma * sin_sigma) * (-3 + 4 * cos_2sm * cos_2sm)));
    return B * AA * (sigma - ds);
}

// ---- nearest ----

namespace {

// the nearest point of a polyline (pts, 1e-7 degrees) to the metric's query
// point: distance, segment index, fraction along it, the point (unwrapped)
struct Near {
    double d = std::numeric_limits<double>::infinity();
    size_t seg = 0;
    double t = 0;
    double lat = 0, lon = 0;   // 1e-7 degrees, lon maybe outside +-180
};

Near polyline_near(const Metric& m, const std::vector<Pos>& pts) {
    Near best;
    if (pts.empty()) return best;
    // x / y in metres from the query: the first point wrapped to the
    // query's side, the others following it by their own short deltas
    double lon0 = m.qlon + wrap_lon(pts[0].lon_e7 - m.qlon);
    double px = (lon0 - m.qlon) * m.kx, py = (pts[0].lat_e7 - m.qlat) * m.ky;
    double plon = lon0;
    if (pts.size() == 1) {
        best.d = std::sqrt(px * px + py * py);
        best.lat = pts[0].lat_e7;
        best.lon = lon0;
        return best;
    }
    for (size_t i = 1; i < pts.size(); i++) {
        const double nlon = plon + wrap_lon(static_cast<double>(pts[i].lon_e7) - pts[i - 1].lon_e7);
        const double qx = (nlon - m.qlon) * m.kx, qy = (pts[i].lat_e7 - m.qlat) * m.ky;
        const double dx = qx - px, dy = qy - py;
        const double l2 = dx * dx + dy * dy;
        double t = 0;
        if (l2 > 0) {
            t = -(px * dx + py * dy) / l2;
            if (t < 0) t = 0;
            else if (t > 1) t = 1;
        }
        const double cx = px + t * dx, cy = py + t * dy;
        const double d = std::sqrt(cx * cx + cy * cy);
        if (d < best.d) {
            best.d = d;
            best.seg = i - 1;
            best.t = t;
            best.lat = pts[i - 1].lat_e7 + t * (static_cast<double>(pts[i].lat_e7) - pts[i - 1].lat_e7);
            best.lon = plon + t * (nlon - plon);
        }
        px = qx;
        py = qy;
        plon = nlon;
    }
    return best;
}

bool fill_snap(const RoadFile& rf, uint32_t p, const std::vector<Pos>& pts, const Near& nr, Snap* out) {
    uint32_t a, b, len, at, dirs;
    if (!rf.piece(p, &a, &b, &len, &at, &dirs)) return false;
    out->piece = p;
    out->node_a = a;
    out->node_b = b;
    out->edge_ab = (dirs & 1u) ? p * 2 : NO_EDGE;
    out->edge_ba = (dirs & 2u) ? p * 2 + 1 : NO_EDGE;
    out->length_cm = len;
    double along = 0;
    for (size_t i = 0; i < nr.seg && i + 1 < pts.size(); i++) along += RoadFile::segment_m(pts[i], pts[i + 1]);
    if (nr.seg + 1 < pts.size()) along += nr.t * RoadFile::segment_m(pts[nr.seg], pts[nr.seg + 1]);
    out->along_m = along;
    out->lat = nr.lat / 1e7;
    out->lon = wrap_lon(nr.lon) / 1e7;
    out->distance_m = nr.d;
    return true;
}

}   // namespace

bool RoadFile::piece_distance(uint32_t p, double lat, double lon, Snap* out) const {
    if (!std::isfinite(lat) || !std::isfinite(lon) || lat < -90 || lat > 90 || lon < -180 || lon > 180) return false;
    std::vector<Pos> pts;
    if (!shape_points(p, &pts)) return false;
    Metric m;
    m.set(lat, lon);
    return fill_snap(*this, p, pts, polyline_near(m, pts), out);
}

int RoadFile::nearest(double lat, double lon, double radius_m, int k, std::vector<Snap>* out) const {
    out->clear();
    if (!base_ || !std::isfinite(lat) || !std::isfinite(lon) || !std::isfinite(radius_m) || lat < -90 || lat > 90 ||
        lon < -180 || lon > 180 || radius_m < 0 || radius_m > 100000 || k < 1 || k > 64)
        return -1;
    if (pieces_ == 0 || rt_levels_ == 0) return 0;
    Metric m;
    m.set(lat, lon);
    struct Item {
        double lb;
        uint32_t level, index;
    };
    auto worse = [](const Item& a, const Item& b) {   // a min-heap on lb
        if (a.lb != b.lb) return a.lb > b.lb;
        if (a.level != b.level) return a.level > b.level;
        return a.index > b.index;
    };
    std::vector<Item> heap;
    struct Best {
        double d;
        uint32_t p;
        Near nr;
    };
    std::vector<Best> best;   // sorted by (d, p), at most k
    auto box_lb = [&](uint32_t level, uint32_t i, double* lb) {
        if (level >= rt_levels_ || i >= rt_count_[level]) return false;
        const uint8_t* r = rtree_ + 16ull * (rt_first_[level] + i);
        *lb = m.box_bound(static_cast<int32_t>(ld32(r)), static_cast<int32_t>(ld32(r + 4)),
                          static_cast<int32_t>(ld32(r + 8)), static_cast<int32_t>(ld32(r + 12)));
        return true;
    };
    const uint32_t top = rt_levels_ - 1;
    for (uint32_t i = 0; i < rt_count_[top]; i++) {
        double lb;
        if (!box_lb(top, i, &lb)) return -1;
        if (lb <= radius_m) {
            heap.push_back(Item{lb, top, i});
            std::push_heap(heap.begin(), heap.end(), worse);
        }
    }
    std::vector<Pos> pts;
    // a damaged tree could ask for much: bound the work by the tree's size
    uint64_t budget = 4ull * (rt_first_[top] + rt_count_[top]) + 64;
    while (!heap.empty()) {
        std::pop_heap(heap.begin(), heap.end(), worse);
        const Item it = heap.back();
        heap.pop_back();
        if (it.lb > radius_m) break;
        if (best.size() == static_cast<size_t>(k) && it.lb > best.back().d) break;
        if (budget-- == 0) {
            out->clear();
            return -1;
        }
        if (it.level == 0) {
            const uint64_t p0 = static_cast<uint64_t>(it.index) * RTREE_FANOUT;
            const uint64_t p1 = std::min<uint64_t>(p0 + RTREE_FANOUT, pieces_);
            for (uint64_t p = p0; p < p1; p++) {
                if (!shape_points(static_cast<uint32_t>(p), &pts)) return -1;
                const Near nr = polyline_near(m, pts);
                if (!(nr.d <= radius_m)) continue;
                if (best.size() == static_cast<size_t>(k) &&
                    (nr.d > best.back().d || (nr.d == best.back().d && p > best.back().p)))
                    continue;
                Best bb{nr.d, static_cast<uint32_t>(p), nr};
                auto pos = std::lower_bound(best.begin(), best.end(), bb, [](const Best& x, const Best& y) {
                    return x.d < y.d || (x.d == y.d && x.p < y.p);
                });
                best.insert(pos, bb);
                if (best.size() > static_cast<size_t>(k)) best.pop_back();
            }
        } else {
            const uint64_t c0 = static_cast<uint64_t>(it.index) * RTREE_FANOUT;
            const uint64_t c1 = std::min<uint64_t>(c0 + RTREE_FANOUT, rt_count_[it.level - 1]);
            for (uint64_t c = c0; c < c1; c++) {
                double lb;
                if (!box_lb(it.level - 1, static_cast<uint32_t>(c), &lb)) return -1;
                if (lb > radius_m) continue;
                if (best.size() == static_cast<size_t>(k) && lb > best.back().d) continue;
                heap.push_back(Item{lb, it.level - 1, static_cast<uint32_t>(c)});
                std::push_heap(heap.begin(), heap.end(), worse);
            }
        }
    }
    for (const Best& b : best) {
        if (!shape_points(b.p, &pts)) {
            out->clear();
            return -1;
        }
        Snap s;
        if (!fill_snap(*this, b.p, pts, b.nr, &s)) {
            out->clear();
            return -1;
        }
        out->push_back(s);
    }
    return static_cast<int>(out->size());
}

}   // namespace roads
