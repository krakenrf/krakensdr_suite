// Downloading road data: docs/dev/navigation.md section 6a (rules S19 - S31), design notes and tests
// in docs/dev/nav-road-download.md. See include/roads_fetch.hpp.
#include "roads_fetch.hpp"
#include "roads_store.hpp"
#include "config.hpp"
#include "https_client.hpp"
#include "networking/websocket_server.hpp"
#include "utils/fs_compat.hpp"
#include "utils/json_escape.hpp"
#include "utils/log_sanitize.hpp"
#include "utils/parse_num.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <pthread.h>
#endif

namespace roads {
namespace fetch {
namespace {

constexpr const char* CAT_FILE = "roads/catalog.json";
constexpr int REDIRECTS_MAX = 3;               // rule S20
constexpr int HERE_MAX = 64;                   // ids in `here` (the page shows 4)
constexpr size_t OUTLINE_MAX_POINTS = 2000;    // rule S22's outline
constexpr int64_t RETRY_AFTER_MAX_S = 120;     // rule S24
constexpr int64_t BACKOFF_FIRST_MS = 2000, BACKOFF_MAX_MS = 60000;   // rule S24
constexpr int64_t FAIL_GAP_MS = 60000;         // a failed catalogue fetch is not tried again sooner
constexpr size_t MAX_JOBS = 64;
constexpr int64_t POINTS_MAX = 4000000;        // positions read from a catalogue (16 MiB holds ~1M)
constexpr double R_KM = 6371.0088;
constexpr double PI = 3.14159265358979323846;
const char* const UA = "kraken_doa";

int64_t wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::string L(std::string_view s) { return sanitize_for_terminal(s.substr(0, 300)); }
std::string mb(int64_t b) { return std::to_string((std::max<int64_t>(0, b) + 500000) / 1000000) + " MB"; }

// YYYY-MM-DD (UTC) of Unix seconds (the civil calendar from days: no gmtime, the same everywhere)
std::string utc_date(int64_t s) {
    const int64_t z = (s >= 0 ? s : s - 86399) / 86400 + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const int64_t m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    char b[64];
    std::snprintf(b, sizeof b, "%04d-%02d-%02d", static_cast<int>(std::clamp<int64_t>(y, 0, 9999)), static_cast<int>(m), static_cast<int>(d));
    return b;
}

// an HTTP date ("Mon, 21 Dec 2026 00:01:22 GMT", RFC 7231's IMF-fixdate) -> "YYYY-MM-DD", "" when not one
std::string http_date(std::string_view v) {
    static const char* const MON[12] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
    const size_t c = v.find(',');
    if (c == std::string_view::npos) return "";
    std::string_view r = v.substr(c + 1);
    while (!r.empty() && r.front() == ' ') r.remove_prefix(1);
    int day = 0, year = 0, mon = -1;
    size_t i = 0;
    while (i < r.size() && r[i] >= '0' && r[i] <= '9' && i < 2) day = day * 10 + (r[i++] - '0');
    if (i == 0 || i >= r.size() || r[i] != ' ' || i + 4 > r.size()) return "";
    std::string m(r.substr(i + 1, 3));
    for (auto& ch : m) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    for (int k = 0; k < 12; k++) if (m == MON[k]) mon = k;
    i += 4;
    if (mon < 0 || i >= r.size() || r[i] != ' ') return "";
    i++;
    size_t yd = 0;
    while (i < r.size() && r[i] >= '0' && r[i] <= '9' && yd < 4) { year = year * 10 + (r[i++] - '0'); yd++; }
    if (yd != 4 || day < 1 || day > 31) return "";
    char b[40];   // (room for any int: no truncation warning)
    std::snprintf(b, sizeof b, "%04d-%02d-%02d", year, mon + 1, day);
    return b;
}

bool valid_req(std::string_view s) {
    if (s.empty() || s.size() > 32) return false;
    for (char c : s) if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    return true;
}

// --- a small JSON reader (pull style over the whole text; nothing kept that is not asked for) ---------
class JR {
public:
    explicit JR(std::string_view s) : s_(s) {}
    bool bad() const { return bad_; }
    void fail() { bad_ = true; p_ = s_.size(); }
    void ws() {
        while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\n' || s_[p_] == '\r')) p_++;
    }
    char peek() {
        ws();
        return p_ < s_.size() ? s_[p_] : '\0';
    }
    bool eat(char c) {
        if (peek() != c) return false;
        p_++;
        return true;
    }
    bool at_end() { ws(); return p_ >= s_.size(); }
    // the '[' at the read position and the ones right after it, before a number ("[[[1" = 3); not consumed
    int open_depth() {
        size_t q = p_;
        int n = 0;
        for (;;) {
            while (q < s_.size() && (s_[q] == ' ' || s_[q] == '\t' || s_[q] == '\n' || s_[q] == '\r')) q++;
            if (q < s_.size() && s_[q] == '[') { n++; q++; continue; }
            return n;
        }
    }
    // an object's next member: first call right after '{'. false = its '}' (or a fault: bad())
    bool member(bool* first, std::string* key) {
        if (bad_) return false;
        if (*first) {
            *first = false;
            if (eat('}')) return false;
        } else {
            if (eat('}')) return false;
            if (!eat(',')) { fail(); return false; }
        }
        if (peek() != '"' || !str(key) || !eat(':')) { fail(); return false; }
        return true;
    }
    // an array's next element: first call right after '['. false = its ']' (or a fault)
    bool element(bool* first) {
        if (bad_) return false;
        if (*first) {
            *first = false;
            if (eat(']')) return false;
            return true;
        }
        if (eat(']')) return false;
        if (!eat(',')) { fail(); return false; }
        return true;
    }
    bool str(std::string* out) {
        out->clear();
        if (!eat('"')) { fail(); return false; }
        while (p_ < s_.size()) {
            const char c = s_[p_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) break;
            if (c != '\\') { *out += c; continue; }
            if (p_ >= s_.size()) break;
            const char e = s_[p_++];
            switch (e) {
                case '"': *out += '"'; break;
                case '\\': *out += '\\'; break;
                case '/': *out += '/'; break;
                case 'b': *out += '\b'; break;
                case 'f': *out += '\f'; break;
                case 'n': *out += '\n'; break;
                case 'r': *out += '\r'; break;
                case 't': *out += '\t'; break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!hex4(&cp)) { fail(); return false; }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {   // a surrogate pair
                        uint32_t lo = 0;
                        if (p_ + 1 < s_.size() && s_[p_] == '\\' && s_[p_ + 1] == 'u') {
                            p_ += 2;
                            if (!hex4(&lo)) { fail(); return false; }
                            if (lo >= 0xDC00 && lo <= 0xDFFF) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            else cp = 0xFFFD;
                        } else {
                            cp = 0xFFFD;
                        }
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        cp = 0xFFFD;
                    }
                    utf8(cp, out);
                    break;
                }
                default: fail(); return false;
            }
        }
        fail();
        return false;
    }
    // a JSON number (no floating-point from_chars: Apple clang 14); digits past 19 only scale
    bool num(double* out) {
        ws();
        bool neg = false;
        if (p_ < s_.size() && s_[p_] == '-') { neg = true; p_++; }
        uint64_t mant = 0;
        int digits = 0, exp10 = 0;
        bool any = false;
        if (p_ < s_.size() && s_[p_] == '0') { p_++; any = true; }
        else
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') {
                any = true;
                if (digits < 19) { mant = mant * 10 + static_cast<uint64_t>(s_[p_] - '0'); if (mant) digits++; }
                else exp10++;
                p_++;
            }
        if (!any) { fail(); return false; }
        if (p_ < s_.size() && s_[p_] == '.') {
            p_++;
            bool fd = false;
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') {
                fd = true;
                if (digits < 19) { mant = mant * 10 + static_cast<uint64_t>(s_[p_] - '0'); if (mant) digits++; exp10--; }
                p_++;
            }
            if (!fd) { fail(); return false; }
        }
        if (p_ < s_.size() && (s_[p_] == 'e' || s_[p_] == 'E')) {
            p_++;
            bool en = false;
            if (p_ < s_.size() && (s_[p_] == '+' || s_[p_] == '-')) en = s_[p_++] == '-';
            int e = 0;
            bool ed = false;
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') { ed = true; if (e < 10000) e = e * 10 + (s_[p_] - '0'); p_++; }
            if (!ed) { fail(); return false; }
            exp10 += en ? -e : e;
        }
        static const double P10[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
        double v = static_cast<double>(mant);
        // (a coordinate: one exact division, so "180.0" is 180; -ffast-math's v / pow() came out 1 ulp low)
        if (mant && exp10 < 0 && -exp10 <= 22 && mant <= (uint64_t(1) << 53)) v = v / P10[-exp10];
        else if (mant && exp10) v = exp10 > 0 ? v * std::pow(10.0, std::min(exp10, 400)) : v / std::pow(10.0, std::min(-exp10, 400));
        *out = neg ? -v : v;
        return true;
    }
    bool skip(int depth = 0) {
        if (depth > 64) { fail(); return false; }
        const char c = peek();
        if (c == '{') {
            p_++;
            bool first = true;
            std::string k;
            while (member(&first, &k)) if (!skip(depth + 1)) return false;
            return !bad_;
        }
        if (c == '[') {
            p_++;
            bool first = true;
            while (element(&first)) if (!skip(depth + 1)) return false;
            return !bad_;
        }
        if (c == '"') { std::string t; return str(&t); }
        if (c == 't') return word("true");
        if (c == 'f') return word("false");
        if (c == 'n') return word("null");
        double d;
        return num(&d);
    }
    bool word(const char* w) {
        const size_t n = std::strlen(w);
        if (s_.substr(p_, n) != w) { fail(); return false; }
        p_ += n;
        return true;
    }
    bool null_here() {
        if (peek() == 'n') return word("null");
        return false;
    }

private:
    bool hex4(uint32_t* v) {
        if (p_ + 4 > s_.size()) return false;
        *v = 0;
        for (int i = 0; i < 4; i++) {
            const char c = s_[p_++];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            *v = *v * 16 + static_cast<uint32_t>(d);
        }
        return true;
    }
    static void utf8(uint32_t cp, std::string* o) {
        if (cp == 0) cp = 0xFFFD;
        if (cp < 0x80) *o += static_cast<char>(cp);
        else if (cp < 0x800) { *o += static_cast<char>(0xC0 | (cp >> 6)); *o += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            *o += static_cast<char>(0xE0 | (cp >> 12)); *o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); *o += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            *o += static_cast<char>(0xF0 | (cp >> 18)); *o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            *o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); *o += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    std::string_view s_;
    size_t p_ = 0;
    bool bad_ = false;
};

// --- the catalogue ---------------------------------------------------------------------------------
// A ring as GeoJSON gives it, its longitudes walked (each next one the value nearest the one before,
// +-360 - so a ring across 180 degrees is one piece; an edge with both ends on +-180 is taken as given)
struct Ring {
    std::vector<double> ll;   // lon, lat, lon, lat ... (closed: the last point = the first)
    double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    double area = 0;          // km2 (spherical)
};
struct Poly {
    std::vector<Ring> rings;  // [0] the outer ring, then its holes
};
struct Entry {
    std::string cid, id, name, parent, url;
    std::vector<Poly> polys;
    double area = 0;          // the outer rings less the holes, km2
};
struct Catalog {
    std::vector<Entry> e;
    std::map<std::string, size_t> by_cid;
    std::string src;          // the address it came from
    int64_t fetched_ms = 0;   // wall clock
    std::string list_json;    // [{"id","name","parent"} ...] (built once)
};
using CatalogP = std::shared_ptr<const Catalog>;

double ring_area_km2(const std::vector<double>& ll) {
    // a polygon on the sphere: sum of (lon2 - lon1) (2 + sin lat1 + sin lat2), times R^2 / 2
    const double r = PI / 180.0;
    double s = 0;
    for (size_t i = 0; i + 3 < ll.size(); i += 2)
        s += (ll[i + 2] - ll[i]) * r * (2 + std::sin(ll[i + 1] * r) + std::sin(ll[i + 3] * r));
    return std::fabs(s) * R_KM * R_KM / 2.0;
}

// ring from positions (lon, lat): walked, closed, its box and area. false = not usable (under 4 points)
bool make_ring(std::vector<double>&& raw, Ring* out) {
    if (raw.size() < 8) return false;
    if (raw[0] != raw[raw.size() - 2] || raw[1] != raw[raw.size() - 1]) { raw.push_back(raw[0]); raw.push_back(raw[1]); }
    std::vector<double> w(raw.size());
    w[0] = raw[0];
    w[1] = raw[1];
    for (size_t i = 2; i < raw.size(); i += 2) {
        const double pr = raw[i - 2], pw = w[i - 2], x = raw[i];
        if (std::fabs(std::fabs(pr) - 180.0) < 1e-9 && std::fabs(std::fabs(x) - 180.0) < 1e-9) w[i] = pw + (x - pr);   // along the 180th meridian: as given
        else w[i] = x + 360.0 * std::round((pw - x) / 360.0);
        w[i + 1] = raw[i + 1];
    }
    out->x0 = out->x1 = w[0];
    out->y0 = out->y1 = w[1];
    for (size_t i = 0; i < w.size(); i += 2) {
        out->x0 = std::min(out->x0, w[i]); out->x1 = std::max(out->x1, w[i]);
        out->y0 = std::min(out->y0, w[i + 1]); out->y1 = std::max(out->y1, w[i + 1]);
    }
    out->area = ring_area_km2(w);
    out->ll = std::move(w);
    return true;
}

// even-odd: is (x, y) inside the ring as walked (x is tried as given and 360 degrees either way)
bool in_ring(const Ring& r, double x, double y) {
    if (y < r.y0 || y > r.y1) return false;
    for (double sx : {x, x - 360.0, x + 360.0}) {
        if (sx < r.x0 || sx > r.x1) continue;
        bool in = false;
        const auto& p = r.ll;
        for (size_t i = 0, j = p.size() - 2; i < p.size(); j = i, i += 2) {
            const double xi = p[i], yi = p[i + 1], xj = p[j], yj = p[j + 1];
            if ((yi > y) != (yj > y) && sx < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
        }
        if (in) return true;
    }
    return false;
}

bool in_entry(const Entry& e, double lon, double lat) {
    for (const Poly& p : e.polys) {
        if (p.rings.empty() || !in_ring(p.rings[0], lon, lat)) continue;
        bool hole = false;
        for (size_t k = 1; k < p.rings.size() && !hole; k++) hole = in_ring(p.rings[k], lon, lat);
        if (!hole) return true;
    }
    return false;
}

// rule S2's cleaning of a stem (lower case, [a-z0-9._-] else '-', a leading . or - as x, at most 48)
std::string clean_id(std::string_view stem) {
    std::string id;
    for (size_t i = 0; i < stem.size();) {
        const unsigned char c = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(stem[i])));
        size_t n = 1;
        if (c >= 0x80) { n = json_utf8_len(stem, i); if (n == 0) n = 1; }
        id += (n == 1 && ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) ? static_cast<char>(c) : '-';
        i += n;
    }
    if (id.empty()) return "";
    if (id[0] == '.' || id[0] == '-') id[0] = 'x';
    if (id.size() > 48) id.resize(48);
    return id;
}

bool same_host(const https::Url& a, const https::Url& b) {
    if (a.port != b.port || a.host.size() != b.host.size()) return false;
    for (size_t i = 0; i < a.host.size(); i++)
        if (std::tolower(static_cast<unsigned char>(a.host[i])) != std::tolower(static_cast<unsigned char>(b.host[i]))) return false;
    return true;
}

// a geometry's "coordinates": Polygon (depth 3) or MultiPolygon (depth 4) into polys. false: a fault
// in the JSON (bad()); an unusable shape leaves polys empty
bool read_coords(JR& j, int depth, std::vector<Poly>* polys, int64_t* points, const std::atomic<bool>* stop) {
    auto read_ring = [&](std::vector<double>* raw, bool* usable) {
        bool f1 = true;
        if (!j.eat('[')) { j.fail(); return false; }
        while (j.element(&f1)) {
            if ((*points & 0xFFFF) == 0 && stop && stop->load()) { j.fail(); return false; }   // (rule S40: the stop flag)
            if (!j.eat('[')) { j.fail(); return false; }
            bool f2 = true;
            double v[2] = {0, 0};
            int n = 0;
            while (j.element(&f2)) {
                double d = 0;
                if (!j.num(&d)) return false;
                if (n < 2) v[n] = d;
                n++;
            }
            if (j.bad()) return false;
            if (n < 2 || !is_finite_value(v[0]) || !is_finite_value(v[1]) || std::fabs(v[0]) > 540 || std::fabs(v[1]) > 90) *usable = false;
            if (++*points > POINTS_MAX) *usable = false;
            if (*usable) { raw->push_back(v[0]); raw->push_back(v[1]); }
        }
        return !j.bad();
    };
    auto read_poly = [&](Poly* p, bool* usable) {
        bool f = true;
        if (!j.eat('[')) { j.fail(); return false; }
        while (j.element(&f)) {
            std::vector<double> raw;
            if (!read_ring(&raw, usable)) return false;
            Ring r;
            if (*usable && make_ring(std::move(raw), &r)) p->rings.push_back(std::move(r));
            else if (p->rings.empty()) *usable = false;   // (no outer ring: the polygon is not used; a bad hole is left out)
        }
        return !j.bad();
    };
    bool usable = true;
    std::vector<Poly> out;
    if (depth == 3) {
        Poly p;
        if (!read_poly(&p, &usable)) return false;
        if (usable && !p.rings.empty()) out.push_back(std::move(p));
    } else if (depth == 4) {
        bool f = true;
        if (!j.eat('[')) { j.fail(); return false; }
        while (j.element(&f)) {
            Poly p;
            bool u = true;
            if (!read_poly(&p, &u)) return false;
            if (u && !p.rings.empty()) out.push_back(std::move(p));
        }
        if (j.bad()) return false;
    } else {
        return j.skip();
    }
    if (usable) *polys = std::move(out);
    return true;
}

// The index (rule S19): a GeoJSON FeatureCollection; from each feature properties.id / name / parent /
// urls.pbf and its outline. `base`: the catalogue's own address (an extract's must be https on its
// host, rule S20). Also reads the receiver's own copy (its "kraken" member: src, fetched_ms).
// false = not such a list (*why for the log)
bool parse_catalog(std::string_view text, const https::Url& base, Catalog* out, std::string* why, std::string* saved_src = nullptr,
                   int64_t* saved_ms = nullptr, const std::atomic<bool>* stop = nullptr) {
    JR j(text);
    std::set<std::string> ids;   // store ids taken (two catalogue ids, one store id: the first)
    if (!j.eat('{')) { *why = "not a JSON object"; return false; }
    bool first = true, had_features = false;
    std::string key;
    int64_t points = 0;
    int dropped = 0;
    while (j.member(&first, &key)) {
        if (key == "kraken" && saved_src && j.peek() == '{') {
            j.eat('{');
            bool f = true;
            std::string k;
            while (j.member(&f, &k)) {
                if (k == "src" && j.peek() == '"') j.str(saved_src);
                else if (k == "fetched_ms" && j.peek() != '"') { double d = 0; if (j.num(&d) && saved_ms) *saved_ms = static_cast<int64_t>(d); }
                else j.skip();
            }
            continue;
        }
        if (key != "features") { j.skip(); continue; }
        if (!j.eat('[')) { *why = "features is not a list"; return false; }
        had_features = true;
        bool ff = true;
        while (j.element(&ff)) {
            if (stop && stop->load()) { *why = "stopped"; return false; }
            if (j.peek() != '{') { j.skip(); dropped++; continue; }
            j.eat('{');
            Entry e;
            bool has_props = false;
            bool fo = true;
            std::string k;
            while (j.member(&fo, &k)) {
                if (k == "properties" && j.peek() == '{') {
                    has_props = true;
                    j.eat('{');
                    bool fp = true;
                    std::string pk;
                    while (j.member(&fp, &pk)) {
                        const char c = j.peek();
                        if ((pk == "id" || pk == "name" || pk == "parent") && c == '"') {
                            std::string v;
                            j.str(&v);
                            (pk == "id" ? e.cid : pk == "name" ? e.name : e.parent) = std::move(v);
                        } else if (pk == "urls" && c == '{') {
                            j.eat('{');
                            bool fu = true;
                            std::string uk;
                            while (j.member(&fu, &uk)) {
                                if (uk == "pbf" && j.peek() == '"') j.str(&e.url);
                                else j.skip();
                            }
                        } else {
                            j.skip();
                        }
                    }
                } else if (k == "geometry" && j.peek() == '{') {
                    j.eat('{');
                    bool fg = true;
                    std::string gk, gtype;
                    std::vector<Poly> polys;
                    int depth = 0;
                    while (j.member(&fg, &gk)) {
                        if (gk == "type" && j.peek() == '"') j.str(&gtype);
                        else if (gk == "coordinates" && j.peek() == '[') {
                            depth = j.open_depth();
                            if (!read_coords(j, depth, &polys, &points, stop)) break;
                        } else {
                            j.skip();
                        }
                    }
                    if ((gtype == "Polygon" && depth == 3) || (gtype == "MultiPolygon" && depth == 4)) e.polys = std::move(polys);
                } else {
                    j.skip();
                }
            }
            if (j.bad()) break;
            // an entry without an id, a name or a usable address is left out (rule S19)
            // (rule S40: cut to what can be kept before anything is rewritten - linear in the text)
            if (e.name.size() > 800) e.name.resize(800);
            if (e.parent.size() > 800) e.parent.resize(800);
            if (e.cid.size() > 101) e.cid.resize(101);
            {   // the index's own line breaks, e.g. "Województwo dolnośląskie<br />(Lower Silesian Voivodeship)": one pass
                std::string nm;
                nm.reserve(e.name.size());
                for (size_t q = 0; q < e.name.size();) {
                    size_t m = 0;
                    for (const char* br : {"<br />", "<br/>", "<br>"})
                        if (e.name.compare(q, std::strlen(br), br) == 0) { m = std::strlen(br); break; }
                    if (m) { nm += ' '; q += m; }
                    else nm += e.name[q++];
                }
                e.name = std::move(nm);
            }
            e.name = clean_text_of(e.name, 100);
            e.parent = clean_text_of(e.parent, 100);
            bool ok = has_props && !e.cid.empty() && e.cid.size() <= 100 && !e.name.empty() && e.cid == clean_text_of(e.cid, 100);
            if (ok) {
                e.id = id_of(e.cid);
                https::Url u;
                std::string err;
                ok = !e.id.empty() && https::parse_url(e.url, &u, &err) && same_host(u, base) && fs_portable_name(e.id + ".osm.pbf");
            }
            if (ok && out->by_cid.count(e.cid)) ok = false;
            if (ok && ids.count(e.id)) ok = false;
            if (!ok) { dropped++; continue; }
            if (static_cast<int>(out->e.size()) >= ROADS_CATALOG_MAX) { dropped++; continue; }
            for (const Poly& p : e.polys) {
                if (p.rings.empty()) continue;
                double a = p.rings[0].area;
                for (size_t q = 1; q < p.rings.size(); q++) a -= p.rings[q].area;
                e.area += std::max(0.0, a);
            }
            out->by_cid[e.cid] = out->e.size();
            ids.insert(e.id);
            out->e.push_back(std::move(e));
        }
    }
    if (j.bad()) { *why = "not valid JSON"; return false; }
    if (!had_features) { *why = "no features"; return false; }
    if (out->e.empty()) { *why = "no usable region (" + std::to_string(dropped) + " left out)"; return false; }
    std::ostringstream o;
    o << '[';
    for (size_t i = 0; i < out->e.size(); i++) {
        const Entry& e = out->e[i];
        o << (i ? "," : "") << "{\"id\":\"" << json_escape(e.cid) << "\",\"name\":\"" << json_escape(e.name) << "\",\"parent\":\""
          << json_escape(e.parent) << "\"}";
    }
    o << ']';
    out->list_json = o.str();
    return true;
}

// a coordinate as the saved copy has it: 7 places, trailing zeros dropped ("174.5", "-36")
void put_coord(std::ostringstream& o, double v) {
    char b[48];
    std::snprintf(b, sizeof b, "%.7f", v);
    size_t n = std::strlen(b);
    while (n > 0 && b[n - 1] == '0') n--;
    if (n > 0 && b[n - 1] == '.') n--;
    if (n == 2 && b[0] == '-' && b[1] == '0') { b[0] = '0'; n = 1; }
    o.write(b, static_cast<std::streamsize>(n));
}
// the points of a ring a stride keeps: every `stride`-th and the closing one, at least 4 (or all)
template <class F> void ring_stride(size_t n, size_t stride, F f) {
    if (n <= 4 || stride <= 1) { for (size_t k = 0; k < n; k++) f(k); return; }
    const size_t st = std::max<size_t>(1, std::min(stride, (n - 1) / 3));
    for (size_t k = 0; k + 1 < n; k += st) f(k);
    f(n - 1);
}

// the receiver's own copy (rule S19's roads/catalog.json): itself a FeatureCollection of the entries
// kept (their walked rings), with "kraken":{"src","fetched_ms"}. stride > 1: every stride-th point of a
// ring (rule S41: what is saved stays under what the loader takes); 0: no outlines at all
std::string catalog_file_text(const Catalog& c, size_t stride = 1) {
    std::ostringstream o;
    o << "{\"type\":\"FeatureCollection\",\"kraken\":{\"src\":\"" << json_escape(c.src) << "\",\"fetched_ms\":" << c.fetched_ms << "},\"features\":[";
    for (size_t i = 0; i < c.e.size(); i++) {
        const Entry& e = c.e[i];
        o << (i ? ",\n" : "\n") << "{\"type\":\"Feature\",\"properties\":{\"id\":\"" << json_escape(e.cid) << "\",\"name\":\"" << json_escape(e.name)
          << "\",\"parent\":\"" << json_escape(e.parent) << "\",\"urls\":{\"pbf\":\"" << json_escape(e.url) << "\"}},\"geometry\":";
        if (e.polys.empty() || stride == 0) { o << "null}"; continue; }
        o << "{\"type\":\"MultiPolygon\",\"coordinates\":[";
        for (size_t p = 0; p < e.polys.size(); p++) {
            o << (p ? ",[" : "[");
            for (size_t r = 0; r < e.polys[p].rings.size(); r++) {
                o << (r ? ",[" : "[");
                const auto& ll = e.polys[p].rings[r].ll;
                bool f1 = true;
                ring_stride(ll.size() / 2, stride, [&](size_t k) {
                    o << (f1 ? "[" : ",[");
                    f1 = false;
                    put_coord(o, ll[2 * k]);
                    o << ',';
                    put_coord(o, ll[2 * k + 1]);
                    o << ']';
                });
                o << ']';
            }
            o << ']';
        }
        o << "]}}";
    }
    o << "\n]}\n";
    return o.str();
}

// --- the outline for ROADS_ASK: the outer rings, at most OUTLINE_MAX_POINTS points in all ------------
// In bounded time (rule S40): an entry of more than ROADS_OUTLINE_IN_MAX points gets its bounding box;
// otherwise the rings (the largest first, at most budget / 4 of them) are first thinned to at most
// OUTLINE_PRE_MAX points by an even stride, then one Douglas-Peucker pass gives every point its weight
// (the distance at which it would be kept, never more than its parent span's), and the heaviest points
// up to the budget are kept. Each ring keeps at least 4 points (its first and closing point, the point
// farthest from the first, the point farthest from that line). The stop flag is looked at as it goes.
constexpr size_t OUTLINE_PRE_MAX = 10000;
constexpr double OUTLINE_MIN_W = 1e-6;   // (degrees: a point nearer its line than that is not seen at 5 places - dropped)

std::string ring_json(const std::vector<std::pair<double, double>>& pts) {
    std::ostringstream o;
    char b[64];
    o << '[';
    for (size_t k = 0; k < pts.size(); k++) {
        std::snprintf(b, sizeof b, "%s[%.5f,%.5f]", k ? "," : "", pts[k].first, pts[k].second);
        o << b;
    }
    o << ']';
    return o.str();
}

std::string outline_box(const Entry& e) {
    const Ring* big = nullptr;
    for (const Poly& p : e.polys)
        if (!p.rings.empty() && (!big || p.rings[0].area > big->area)) big = &p.rings[0];
    if (!big) return "[]";
    const double cx = (big->x0 + big->x1) / 2;
    double x0 = big->x0, x1 = big->x1, y0 = big->y0, y1 = big->y1;
    for (const Poly& p : e.polys) {
        if (p.rings.empty()) continue;
        const Ring& r = p.rings[0];
        const double sh = 360.0 * std::round((cx - (r.x0 + r.x1) / 2) / 360.0);   // (the copy nearest the largest ring)
        x0 = std::min(x0, r.x0 + sh); x1 = std::max(x1, r.x1 + sh);
        y0 = std::min(y0, r.y0); y1 = std::max(y1, r.y1);
    }
    return "[" + ring_json({{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}, {x0, y0}}) + "]";
}

std::string outline_json(const Entry& e, const std::atomic<bool>* stop) {
    int64_t all = 0;
    for (const Poly& p : e.polys)
        for (const Ring& r : p.rings) all += static_cast<int64_t>(r.ll.size() / 2);
    if (all > ROADS_OUTLINE_IN_MAX) return outline_box(e);
    std::vector<const Ring*> rings;
    for (const Poly& p : e.polys) if (!p.rings.empty() && p.rings[0].ll.size() >= 8) rings.push_back(&p.rings[0]);
    std::sort(rings.begin(), rings.end(), [](const Ring* a, const Ring* b) { return a->area > b->area; });
    if (rings.size() > OUTLINE_MAX_POINTS / 4) rings.resize(OUTLINE_MAX_POINTS / 4);
    size_t total = 0;
    for (const Ring* r : rings) total += r->ll.size() / 2;
    const size_t stride = total > OUTLINE_PRE_MAX ? (total + OUTLINE_PRE_MAX - 1) / OUTLINE_PRE_MAX : 1;
    struct R { std::vector<std::pair<double, double>> p; std::vector<double> w; };
    std::vector<R> rs(rings.size());
    constexpr double FORCED = 1e300;
    int64_t work = 0;
    bool stopped = false;
    for (size_t ri = 0; ri < rings.size() && !stopped; ri++) {
        const auto& ll = rings[ri]->ll;
        auto& P = rs[ri].p;
        ring_stride(ll.size() / 2, stride, [&](size_t k) { P.push_back({ll[2 * k], ll[2 * k + 1]}); });
        const size_t n = P.size();
        auto& W = rs[ri].w;
        W.assign(n, -1.0);
        if (n <= 4) { W.assign(n, FORCED); continue; }
        double lat = 0;
        for (auto& q : P) lat += q.second;
        const double kx = std::cos(lat / static_cast<double>(n) * PI / 180.0);
        auto dist = [&](size_t a, size_t b, size_t i) {
            const double ax = P[a].first * kx, ay = P[a].second, dx = P[b].first * kx - ax, dy = P[b].second - ay, l2 = dx * dx + dy * dy;
            const double px = P[i].first * kx - ax, py = P[i].second - ay;
            const double t = l2 > 0 ? std::clamp((px * dx + py * dy) / l2, 0.0, 1.0) : 0.0;
            const double ex = t * dx - px, ey = t * dy - py;
            return std::sqrt(ex * ex + ey * ey);
        };
        size_t far_i = 1;
        double fd = -1;
        for (size_t i = 1; i + 1 < n; i++) {
            const double dx = (P[i].first - P[0].first) * kx, dy = P[i].second - P[0].second, d = dx * dx + dy * dy;
            if (d > fd) { fd = d; far_i = i; }
        }
        W[0] = W[n - 1] = W[far_i] = FORCED;
        std::vector<std::tuple<size_t, size_t, double>> st = {{0, far_i, FORCED}, {far_i, n - 1, FORCED}};
        bool third = false;   // (the first split of all: the point farthest from the line first - far_i, either half)
        size_t tb = 0;
        double td = -1;
        for (size_t i = 1; i + 1 < n; i++) {
            if (i == far_i) continue;
            const double d = dist(0, far_i, i);
            if (d > td) { td = d; tb = i; third = true; }
        }
        if (third) W[tb] = FORCED;
        while (!st.empty()) {
            const auto [a, b, bound] = st.back();
            st.pop_back();
            if (b <= a + 1) continue;
            size_t best = a + 1;
            double bd = -1;
            for (size_t i = a + 1; i < b; i++) {
                const double d = dist(a, b, i);
                if (d > bd) { bd = d; best = i; }
            }
            work += static_cast<int64_t>(b - a);
            if (work > (int64_t(1) << 20)) { work = 0; if (stop && stop->load()) { stopped = true; break; } }
            const double w = W[best] >= FORCED ? FORCED : std::min(bd, bound);
            W[best] = w;
            st.push_back({a, best, w});
            st.push_back({best, b, w});
        }
    }
    if (stopped) return "[]";
    // the budget: the forced points, then the heaviest of the rest
    size_t forced = 0;
    std::vector<double> rest;
    for (auto& r : rs)
        for (double w : r.w) { if (w >= FORCED) forced++; else if (w >= OUTLINE_MIN_W) rest.push_back(w); }
    double thr = -1;
    size_t ties = SIZE_MAX;   // points of weight == thr still taken
    if (forced + rest.size() > OUTLINE_MAX_POINTS) {
        const size_t room = OUTLINE_MAX_POINTS > forced ? OUTLINE_MAX_POINTS - forced : 0;
        if (room == 0) thr = FORCED;
        else {
            std::nth_element(rest.begin(), rest.begin() + static_cast<std::ptrdiff_t>(room - 1), rest.end(), std::greater<double>());
            thr = rest[room - 1];
            size_t above = 0;
            for (double w : rest) if (w > thr) above++;
            ties = room - above;
        }
    }
    std::ostringstream o;
    o << '[';
    for (size_t ri = 0; ri < rs.size(); ri++) {
        std::vector<std::pair<double, double>> keep;
        for (size_t k = 0; k < rs[ri].p.size(); k++) {
            const double w = rs[ri].w[k];
            bool take = w >= FORCED || (w > thr && w >= OUTLINE_MIN_W);
            if (!take && w == thr && ties > 0) { take = true; ties--; }
            if (take) keep.push_back(rs[ri].p[k]);
        }
        o << (ri ? "," : "") << ring_json(keep);
    }
    o << ']';
    return o.str();
}

// --- requests to the extract server ----------------------------------------------------------------
std::string catalog_url() {
    if (const char* e = std::getenv("KRAKEN_ROADS_CATALOG"); e && *e) return e;
    return ROADS_CATALOG_URL;
}
int idle_timeout_s() {
    // (KRAKEN_ROADS_GET_TIMEOUT_S: tests only - a lower no-byte timeout)
    if (const char* e = std::getenv("KRAKEN_ROADS_GET_TIMEOUT_S"); e && *e) {
        const long long v = std::atoll(e);
        if (v > 0 && v < 3600) return static_cast<int>(v);
    }
    return ROADS_GET_TIMEOUT_S;
}
int64_t backoff_scale_pct() {
    // (KRAKEN_ROADS_BACKOFF_PCT: tests only - the waits between tries, in % of rule S24's)
    if (const char* e = std::getenv("KRAKEN_ROADS_BACKOFF_PCT"); e && *e) {
        const long long v = std::atoll(e);
        if (v > 0 && v <= 100) return v;
    }
    return 100;
}

enum class Fail { None, Net, Cert, CertDates, NotHttp, Status, Redirect, TooLarge, Cancel, Timeout, Body };
struct Answer {
    bool ok = false;               // an answer (not 3xx) came and its body was read as asked
    https::Response head;
    https::StreamResult res;
    std::string url;               // the address that answered
    Fail fail = Fail::None;
    std::string err;               // (for the log)
};

// a Content-Length's value: -1 when there is none, it is not a number or does not fit (rule S42)
int64_t length_of(const https::Response& h) {
    const std::string cl = https::header(h, "content-length");
    if (cl.empty() || cl.size() > 18 || cl.find_first_not_of("0123456789") != std::string::npos) return -1;
    int64_t v = 0;
    for (char ch : cl) v = v * 10 + (ch - '0');
    return v;
}

// what went wrong with a request that has no answer of use (rule S36: a certificate failure only by the
// check's own verdict; a connection that broke after it was made is a break, not "no internet")
Fail fail_of(const https::StreamResult& r) {
    if (r.cancelled) return Fail::Cancel;
    if (r.cert == 1) return Fail::CertDates;
    if (r.cert) return Fail::Cert;
    if (r.not_http) return Fail::NotHttp;
    if (r.timed_out) return Fail::Timeout;
    return r.connected ? Fail::Body : Fail::Net;
}

// a request that follows a redirect at most REDIRECTS_MAX times, only to https on the base's host
// (rule S20); deadline_ms (steady, 0 = none) for the whole chain (rule S40). on_head: the answer's head
// (not a 3xx); false = its body is not read
void ask(const std::string& method, std::string url, const https::Url& base, std::vector<std::pair<std::string, std::string>> extra,
         const std::atomic<bool>* cancel, int64_t deadline_ms, const std::function<bool(const https::Response&)>& on_head,
         const std::function<bool(const char*, size_t)>& on_body, Answer* a) {
    *a = Answer();
    for (int hop = 0;; hop++) {
        https::Url u;
        std::string perr;
        if (!https::parse_url(url, &u, &perr) || !same_host(u, base)) { a->fail = Fail::Redirect; a->err = "not on the list's server: " + url; return; }
        https::StreamRequest rq;
        rq.method = method;
        rq.url = url;
        rq.headers = {{"User-Agent", UA}, {"Accept-Encoding", "identity"}};
        for (auto& h : extra) rq.headers.push_back(h);
        rq.cancel = cancel;
        rq.idle_timeout_s = idle_timeout_s();
        rq.head_timeout_s = idle_timeout_s();   // (a head dripped a byte at a time ends too)
        rq.deadline_ms = deadline_ms;
        bool redirect = false;
        rq.on_head = [&](const https::Response& h) {
            if (h.status >= 300 && h.status < 400 && h.status != 304) { redirect = true; return false; }
            return on_head ? on_head(h) : true;
        };
        rq.on_body = on_body;
        std::string err;
        const bool got = https::stream(rq, &a->head, &a->res, &err);
        a->url = url;
        if (!a->res.answered || a->res.not_http) {
            a->err = err;
            a->fail = fail_of(a->res);
            return;
        }
        if (redirect) {
            if (hop >= REDIRECTS_MAX) { a->fail = Fail::Redirect; a->err = "too many redirects"; return; }
            std::string loc = https::header(a->head, "location");
            if (loc.size() > 1 && loc[0] == '/' && loc[1] != '/')
                loc = "https://" + (u.host.find(':') != std::string::npos ? "[" + u.host + "]" : u.host) + (u.port != 443 ? ":" + std::to_string(u.port) : "") + loc;
            https::Url nu;
            if (!https::parse_url(loc, &nu, &perr) || !same_host(nu, base)) { a->fail = Fail::Redirect; a->err = "a redirect to " + loc; return; }
            url = loc;
            continue;
        }
        if (!got) {
            a->err = err;
            a->fail = a->res.cancelled ? Fail::Cancel : a->res.timed_out ? Fail::Timeout : Fail::Body;
            return;
        }
        a->ok = true;
        return;
    }
}

// the sentence for the page when there is no answer of use (no catalogue, a size not known; rule S36's table)
std::string sentence(const Answer& a, const char* what) {
    switch (a.fail) {
        case Fail::Net: return "The receiver has no internet connection.";
        case Fail::Timeout: return std::string(what) + "'s server did not answer.";
        case Fail::Cert: return "The server's certificate can't be checked.";
        case Fail::CertDates: return "The server's certificate is not valid now - check the receiver's clock.";
        case Fail::NotHttp: return "The server's answer was not understood.";
        case Fail::Redirect: return std::string(what) + "'s server sent it to another address.";
        case Fail::TooLarge: return std::string(what) + " is too large.";
        case Fail::Cancel: return "Cancelled.";
        case Fail::Body: return std::string(what) + " was cut off - try again.";
        default: break;
    }
    if (a.head.status) return std::string(what) + "'s server answered " + std::to_string(a.head.status) + ".";
    return std::string(what) + " can't be read.";
}

// --- the threads' shared state ----------------------------------------------------------------------
// Made once and never freed: a thread the receiver's stop did not wait for (rule S39: it waits 3 s at
// most) may still look at it while the process ends. After the stop closes the gate, no thread here
// calls the store, the pages or the log again (gated()).
constexpr size_t DL_LIVE_MAX = 3;      // download threads alive at once (a cancelled one can outlive its Cancel)
struct State {
    std::mutex gate_mu;
    bool closed = false;
    // the fetch thread's queue
    std::mutex jmu;
    std::condition_variable jcv;
    std::deque<std::function<void()>> jobs;
    // the download threads alive (one at work, cancelled ones still ending), the fetch thread's end
    std::mutex dmu;
    std::condition_variable dcv;
    std::vector<DownloadP> live;
    bool fetch_done = false;
    // the catalogue as the uWS loop sees it (ROADS_GET: rule S35 needs no request)
    std::mutex cmu;
    CatalogP cat_pub;
    // (the fetch thread only)
    CatalogP cat;
    std::string cat_why;               // the last fetch's sentence
    int64_t cat_fail_ms = 0;           // when the last fetch failed (steady)
    bool file_looked = false;
    std::map<std::string, std::string> outlines;   // cid -> its outline JSON (for cat)
};
State& S() {
    static State* s = new State;
    return *s;
}
template <class F> bool gated(F&& f) {
    State& s = S();
    std::lock_guard<std::mutex> lk(s.gate_mu);
    if (s.closed) return false;
    f();
    return true;
}

std::thread g_thread;
std::atomic<bool> g_run{false};
std::atomic<bool> g_cancel{false};     // the receiver stops: cuts a running fetch

void set_cat(CatalogP c) {
    State& s = S();
    s.cat = c;
    s.outlines.clear();
    std::lock_guard<std::mutex> lk(s.cmu);
    s.cat_pub = std::move(c);
}
CatalogP cat_now() {
    State& s = S();
    std::lock_guard<std::mutex> lk(s.cmu);
    return s.cat_pub;
}

void block_sigpipe() {
#ifndef _WIN32
    // a server that resets the connection: EPIPE from the write, never SIGPIPE (which ends the process
    // unless something ignored it). Only this thread's mask
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &s, nullptr);
#endif
}

constexpr int64_t LOAD_MAX = ROADS_CATALOG_MAX_BYTES * 2;   // the saved copy the loader takes (rule S41)

bool load_file(const https::Url& base, const std::string& url) {
    std::ifstream f(CAT_FILE, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const int64_t size = static_cast<int64_t>(f.tellg());
    if (size < 0 || size > LOAD_MAX) {
        std::cerr << "Road data: the saved region list is not used (" << mb(size) << ", more than " << mb(LOAD_MAX) << ")" << std::endl;
        return false;
    }
    f.seekg(0, std::ios::beg);
    std::string text(static_cast<size_t>(size), '\0');
    f.read(text.data(), size);
    text.resize(static_cast<size_t>(std::max<std::streamsize>(0, f.gcount())));
    auto c = std::make_shared<Catalog>();
    std::string why, src;
    int64_t ms = 0;
    if (!parse_catalog(text, base, c.get(), &why, &src, &ms, &g_cancel) || src != url || ms <= 0) {
        if (!g_cancel.load())
            std::cerr << "Road data: the saved region list is not used (" << L(!why.empty() ? why : src != url ? "another address" : "no date") << ")" << std::endl;
        return false;
    }
    c->src = src;
    c->fetched_ms = ms;
    set_cat(c);
    return true;
}

void save_file(const Catalog& c) {
    // rule S41: what is saved stays under what the loader takes - every 2nd, 4th ... point of the outlines
    // if need be, at the last the list without them
    std::string text;
    for (size_t stride : {1, 2, 4, 8, 16, 64, 0}) {
        text = catalog_file_text(c, stride);
        if (static_cast<int64_t>(text.size()) <= LOAD_MAX) {
            if (stride != 1) std::cout << "Road data: the region list is saved with " << (stride ? "every " + std::to_string(stride) + "th point of its outlines" : "no outlines") << std::endl;
            break;
        }
    }
    const std::string tmp = std::string(CAT_FILE) + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << text;
        if (!f) { std::cerr << "Road data: can't write " << CAT_FILE << std::endl; return; }
    }
    if (fs_replace(tmp, CAT_FILE) != 0) {
        std::cerr << "Road data: can't write " << CAT_FILE << ": " << std::strerror(errno) << std::endl;
        std::remove(tmp.c_str());
    }
}

// the catalogue as rule S19 has it: a copy younger than ROADS_CATALOG_MAX_AGE_S as it is, else asked for;
// an older one when the request fails (*stale). null + *why: none
CatalogP catalog(bool* stale, std::string* why) {
    State& s = S();
    *stale = false;
    const std::string url = catalog_url();
    https::Url base;
    std::string perr;
    if (!https::parse_url(url, &base, &perr)) { *why = "The region list's address can't be used."; return nullptr; }
    if (s.cat && s.cat->src != url) { set_cat(nullptr); s.file_looked = false; }
    if (!s.cat && !s.file_looked) {
        s.file_looked = true;
        load_file(base, url);
    }
    const int64_t now = wall_ms();
    auto fresh = [&](const CatalogP& c) { return c && now >= c->fetched_ms && now - c->fetched_ms < ROADS_CATALOG_MAX_AGE_S * 1000; };
    if (fresh(s.cat)) return s.cat;
    if (s.cat_fail_ms && steady_ms() - s.cat_fail_ms < FAIL_GAP_MS) {   // (tried a moment ago)
        if (s.cat) { *stale = true; return s.cat; }
        *why = s.cat_why;
        return nullptr;
    }
    std::string body;
    bool too_large = false;
    Answer a;
    const int64_t t0 = steady_ms();
    ask("GET", url, base, {}, &g_cancel, t0 + int64_t(ROADS_CATALOG_TIMEOUT_S) * 1000, [&](const https::Response& h) {
            if (h.status != 200) return false;
            if (length_of(h) > ROADS_CATALOG_MAX_BYTES || (length_of(h) < 0 && !https::header(h, "content-length").empty() &&
                                                           https::header(h, "content-length").find_first_not_of("0123456789") == std::string::npos)) {
                too_large = true;   // (a length too large to be read as one is too large too)
                return false;
            }
            return true;
        },
        [&](const char* p, size_t n) {
            if (body.size() + n > static_cast<size_t>(ROADS_CATALOG_MAX_BYTES)) { too_large = true; return false; }
            body.append(p, n);
            return true;
        },
        &a);
    std::string fail;
    if (too_large) { a.fail = Fail::TooLarge; a.ok = false; }
    if (a.ok && a.head.status != 200) a.ok = false;
    auto c = std::make_shared<Catalog>();
    std::string pwhy;
    if (a.ok && !parse_catalog(body, base, c.get(), &pwhy, nullptr, nullptr, &g_cancel)) {
        a.ok = false;
        a.fail = Fail::None;
        a.head.status = 0;
        fail = "The region list can't be read.";
    }
    std::string().swap(body);
    if (g_cancel.load()) { *why = "Road data is not running"; return nullptr; }   // (the receiver stops: nothing said, nothing kept)
    if (!a.ok) {
        if (fail.empty()) fail = sentence(a, "The region list");
        s.cat_why = fail;
        s.cat_fail_ms = steady_ms();
        std::cerr << "Road data: the region list could not be fetched - " << L(a.err.empty() ? (pwhy.empty() ? fail : pwhy) : a.err)
                  << (a.head.status ? " (HTTP " + std::to_string(a.head.status) + ")" : "") << (s.cat ? " - the copy of " + utc_date(s.cat->fetched_ms / 1000) + " is used" : "")
                  << std::endl;
        if (s.cat) { *stale = true; return s.cat; }
        *why = fail;
        return nullptr;
    }
    c->src = url;
    c->fetched_ms = wall_ms();
    s.cat_fail_ms = 0;
    set_cat(c);
    save_file(*c);
    std::cout << "Road data: the region list was fetched (" << c->e.size() << " regions, " << (steady_ms() - t0) << " ms)" << std::endl;
    return s.cat;
}

void to_page(uint64_t page, const std::string& json) {
    gated([&] { WebSocketServer::send_to_page(page, json); });
}
void ack(const std::string& req, bool ok, const std::string& why) {
    gated([&] { post_ack(req, ok, why); });
}

std::string fail_json(const char* key, const std::string& req, const std::string& why) {
    return std::string("{\"") + key + "\":{\"req\":\"" + json_escape(req) + "\",\"ok\":false,\"error\":\"" + json_escape(why) + "\"}}";
}

void job_cat(uint64_t page, const std::string& req, bool has_at, double lat, double lon) {
    bool stale = false;
    std::string why;
    CatalogP c = catalog(&stale, &why);
    if (!c) { to_page(page, fail_json("roads_cat", req, why)); return; }
    std::vector<std::pair<double, const Entry*>> here;
    if (has_at)
        for (const Entry& e : c->e)
            if (!e.polys.empty() && in_entry(e, lon, lat)) here.push_back({e.area, &e});
    std::sort(here.begin(), here.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : a.second->cid < b.second->cid; });
    if (here.size() > static_cast<size_t>(HERE_MAX)) here.resize(HERE_MAX);
    std::string h = "[";
    for (size_t i = 0; i < here.size(); i++) h += (i ? ",\"" : "\"") + json_escape(here[i].second->cid) + "\"";
    h += "]";
    to_page(page, "{\"roads_cat\":{\"req\":\"" + json_escape(req) + "\",\"ok\":true,\"date\":\"" + utc_date(c->fetched_ms / 1000) +
                      "\",\"stale\":" + (stale ? "true" : "false") + ",\"list\":" + c->list_json + ",\"here\":" + h + "}}");
}

// one HEAD of an extract (rule S22's ROADS_ASK; a download's first look): its length, date, identity
struct Head {
    bool ok = false, cancelled = false;
    int64_t bytes = -1;
    std::string date, etag, lastmod, why;
};
Head head_of(const std::string& url, const https::Url& base, const std::atomic<bool>* cancel) {
    Head h;
    Answer a;
    ask("HEAD", url, base, {}, cancel, steady_ms() + int64_t(ROADS_ASK_TIMEOUT_S) * 1000, nullptr, nullptr, &a);
    if (a.fail == Fail::Cancel) { h.cancelled = true; return h; }
    if (!a.ok) { h.why = sentence(a, "The extract"); return h; }
    if (a.head.status == 404 || a.head.status == 410) { h.why = "The server has no such file (" + std::to_string(a.head.status) + ")."; return h; }
    if (a.head.status != 200) { h.why = "The server answered " + std::to_string(a.head.status) + "."; return h; }
    if (a.res.length < 0) { h.why = "The server sent no file size."; return h; }
    h.ok = true;
    h.bytes = a.res.length;
    h.lastmod = https::header(a.head, "last-modified");
    h.date = http_date(h.lastmod);
    h.etag = https::header(a.head, "etag");
    return h;
}

const Entry* find_entry(const CatalogP& c, const std::string& cid) {
    auto it = c->by_cid.find(cid);
    return it == c->by_cid.end() ? nullptr : &c->e[it->second];
}

void job_ask(uint64_t page, const std::string& req, const std::string& cid) {
    State& s = S();
    bool stale = false;
    std::string why;
    CatalogP c = catalog(&stale, &why);
    if (!c) { to_page(page, fail_json("roads_ask", req, why)); return; }
    const Entry* e = find_entry(c, cid);
    if (!e) { to_page(page, fail_json("roads_ask", req, "No such region in the list.")); return; }
    https::Url base;
    std::string perr;
    https::parse_url(c->src, &base, &perr);
    const Head h = head_of(e->url, base, &g_cancel);
    if (h.cancelled || g_cancel.load()) return;
    if (!h.ok) { to_page(page, fail_json("roads_ask", req, h.why)); return; }
    int64_t need = 0;
    std::string nofit;
    gated([&] { nofit = room_for(e->id, h.bytes, &need); });
    auto it = s.outlines.find(cid);
    if (it == s.outlines.end()) {
        std::string o = outline_json(*e, &g_cancel);
        if (g_cancel.load()) return;
        it = s.outlines.emplace(cid, std::move(o)).first;
    }
    to_page(page, "{\"roads_ask\":{\"req\":\"" + json_escape(req) + "\",\"ok\":true,\"id\":\"" + json_escape(cid) + "\",\"bytes\":" +
                      std::to_string(h.bytes) + ",\"date\":\"" + h.date + "\",\"need_bytes\":" + std::to_string(need) + ",\"fits\":" +
                      (nofit.empty() ? "true" : "false") + ",\"why\":\"" + json_escape(nofit) + "\",\"outline\":" + it->second + "}}");
}

// --- the download (its own thread; rules S23 - S27, S35 - S38) -------------------------------------
std::string strip_weak(std::string t) { return t.compare(0, 2, "W/") == 0 ? t.substr(2) : t; }

// "bytes a-b/total" -> a, total (-1 when not so)
bool content_range(const std::string& v, int64_t* a, int64_t* total) {
    long long x = -1, y = -1, t = -1;
    if (std::sscanf(v.c_str(), "bytes %lld-%lld/%lld", &x, &y, &t) != 3 || x < 0 || y < x || t <= y) return false;
    *a = x;
    *total = t;
    return true;
}

void sleep_cancel(int64_t ms, const DownloadP& d) {
    const int64_t end = steady_ms() + ms;
    while (!d->cancel.load() && !g_cancel.load() && steady_ms() < end) std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

// The download's thread. Its file of <id>.upload is touched (opened, removed, read, put in place) only
// while the download is still the store's (rule S38: a Cancel that gave up waiting for it sets
// `abandoned` under the same lock - from then a later upload or download of the id owns the name)
void dl_main(DownloadP d, https::Url base) {
    block_sigpipe();
    const std::string part = download_path(d->id);
    FILE* f = nullptr;
    std::string why;
    bool ok = false;
    int64_t held = 0, total = -1;
    auto own = [&](const std::function<void()>& fn) {
        std::lock_guard<std::mutex> lk(d->fmu);
        if (d->abandoned.load()) return false;
        fn();
        return true;
    };
    auto stopped = [&] { return d->cancel.load() || g_cancel.load(); };
    auto open_part = [&]() {   // (from the start: the first answer, or the file at the server changed)
        if (f) { std::fclose(f); f = nullptr; }
        held = 0;
        d->got.store(0);
        int e = 0;
        if (!own([&] { f = std::fopen(part.c_str(), "wb"); e = errno; })) return false;   // (left behind: nothing more)
        if (!f) { why = std::string("Can't write the file: ") + std::strerror(e); return false; }
        return true;
    };
    // the server's first answer (rule S35): the size; what it forbids makes the row `failed`
    const Head first = head_of(d->url, base, &d->cancel);
    std::string etag, lastmod;
    bool etag_weak = false;
    if (!first.cancelled && !stopped()) {
        if (!first.ok) why = first.why;
        else {
            int64_t need = 0;
            std::string nofit;
            gated([&] { nofit = room_for(d->id, first.bytes, &need); });
            if (!nofit.empty()) why = nofit;
            else {
                total = first.bytes;
                d->total.store(total);
                gated([&] { download_total(d, total); });
                etag = strip_weak(first.etag);
                etag_weak = first.etag.compare(0, 2, "W/") == 0;
                lastmod = first.lastmod;
            }
        }
    }
    // rule S37: the file held is the server's file only when the validator held is the answer's (the
    // ETag, else Last-Modified) - a 206 as a 200
    auto same_file = [&](const std::string& tag, const std::string& lm) {
        if (!etag.empty()) return tag == etag;
        if (!lastmod.empty()) return lm == lastmod;
        return true;
    };
    int breaks = 0;
    int64_t backoff = BACKOFF_FIRST_MS * backoff_scale_pct() / 100;
    while (total >= 0 && why.empty() && !ok) {
        if (stopped()) break;
        std::vector<std::pair<std::string, std::string>> hd;
        if (held > 0) {
            hd.push_back({"Range", "bytes=" + std::to_string(held) + "-"});
            if (!etag.empty() && !etag_weak) hd.push_back({"If-Range", etag});
            else if (!lastmod.empty()) hd.push_back({"If-Range", lastmod});
        }
        enum { GoOn, Again } after = GoOn;
        std::string breakwhy;
        int64_t wait_ms = -1;
        bool body_ok = false;   // the body that comes is the file's next bytes
        Answer a;
        ask("GET", d->url, base, hd, &d->cancel, 0,
            [&](const https::Response& h) {
                const std::string rawtag = https::header(h, "etag"), tag = strip_weak(rawtag), lm = https::header(h, "last-modified");
                if (h.status == 200) {
                    const int64_t len = length_of(h);
                    if (len < 0) { why = "The server sent no file size."; return false; }
                    const bool same = len == total && same_file(tag, lm);
                    if (held > 0 || !same || !f) {
                        if (held > 0) std::cout << "Road data: " << L(d->id) << " - the server sends the whole file again" << (same ? "" : " (it changed)") << std::endl;
                        if (!open_part()) return false;
                    }
                    if (len != total) {
                        int64_t need = 0;
                        std::string nofit;
                        gated([&] { nofit = room_for(d->id, len, &need); });
                        if (!nofit.empty()) { why = nofit; return false; }
                        total = len;
                        d->total.store(len);
                        gated([&] { download_total(d, len); });
                    }
                    etag = tag;
                    etag_weak = rawtag.compare(0, 2, "W/") == 0;
                    lastmod = lm;
                    body_ok = true;
                    return true;
                }
                if (h.status == 206) {
                    int64_t from = -1, t = -1;
                    const bool cr = content_range(https::header(h, "content-range"), &from, &t);
                    const bool same = f && held > 0 && cr && from == held && t == total && same_file(tag, lm);
                    if (!same) {   // another file, or not the bytes asked for: from the start
                        std::cout << "Road data: " << L(d->id) << " - the file at the server changed, it starts again from 0" << std::endl;
                        open_part();
                        after = Again;
                        breakwhy = "the file changed";
                        return false;
                    }
                    body_ok = true;
                    return true;
                }
                if (h.status == 416) {
                    open_part();
                    after = Again;
                    breakwhy = "the file changed";
                    return false;
                }
                if (h.status == 429 || h.status == 503) {
                    const std::string ra = https::header(h, "retry-after");
                    int64_t s = -1;
                    if (!ra.empty() && ra.size() <= 9 && ra.find_first_not_of("0123456789") == std::string::npos) s = std::atoll(ra.c_str());
                    wait_ms = s >= 0 ? std::min<int64_t>(s, RETRY_AFTER_MAX_S) * 1000 : -1;   // (the server's own wait: never scaled)
                    after = Again;
                    breakwhy = "the server is busy (" + std::to_string(h.status) + ")";
                    return false;
                }
                why = h.status == 404 || h.status == 410 ? "The server has no such file (" + std::to_string(h.status) + ")."
                                                         : "The server answered " + std::to_string(h.status) + ".";
                return false;
            },
            [&](const char* p, size_t n) {
                if (!body_ok || !f) return false;
                if (held + static_cast<int64_t>(n) > total) { why = "The server sent more than the file's size."; return false; }
                if (std::fwrite(p, 1, n, f) != n) {
                    why = errno == ENOSPC ? "The drive is full." : "Writing the file failed.";
                    return false;
                }
                held += static_cast<int64_t>(n);
                d->got.store(held);
                if (breaks) { breaks = 0; backoff = BACKOFF_FIRST_MS * backoff_scale_pct() / 100; }   // a block came: the count starts again
                return true;
            },
            &a);
        if (!why.empty()) break;
        if (stopped() || a.fail == Fail::Cancel) break;
        if (a.ok && after == GoOn) {
            if (held == total && f) { ok = true; break; }
            if (a.res.stopped) break;   // (a write failed: why set; left behind: nothing more)
            breakwhy = "the answer ended early";
        } else if (after == GoOn) {
            if (a.fail == Fail::Redirect) { why = "The extract's server sent it to another address."; break; }
            // rule S36: only the certificate check's own verdict fails at once; a close, a reset or
            // something else in the handshake is a break like any other
            if (a.fail == Fail::Cert || a.fail == Fail::CertDates) { why = sentence(a, "The extract"); break; }
            breakwhy = a.err.empty() ? "no answer" : a.err;
        }
        // a break (rule S24): asked again after 2 s, doubling to 60 s, at most ROADS_GET_RETRIES times in a row
        if (++breaks > ROADS_GET_RETRIES) {
            why = "The download broke off " + std::to_string(breaks) + " times - try again.";
            break;
        }
        const int64_t w = wait_ms >= 0 ? wait_ms : backoff;
        if (wait_ms < 0) backoff = std::min<int64_t>(backoff * 2, BACKOFF_MAX_MS * backoff_scale_pct() / 100);
        std::cout << "Road data: download of " << L(d->id) << " broke off at " << mb(held) << " of " << mb(total) << " (" << L(breakwhy)
                  << ") - asking again in " << (w + 500) / 1000 << " s (" << breaks << " of " << ROADS_GET_RETRIES << ")" << std::endl;
        sleep_cancel(w, d);
    }
    if (f && ok) {
        if (std::fflush(f) != 0 || fdatasync(fileno(f)) != 0) { ok = false; why = "Writing the file failed."; }
    }
    if (f) std::fclose(f);
    if (ok && !stopped()) {   // rule S4's test of the first bytes
        int s = 0;
        own([&] {
            std::ifstream in(part, std::ios::binary);
            std::string h(4 + 65535, '\0');
            in.read(h.data(), static_cast<std::streamsize>(h.size()));
            h.resize(static_cast<size_t>(std::max<std::streamsize>(0, in.gcount())));
            s = sniff_extract(h);
        });
        if (s != 1 && !d->abandoned.load()) { ok = false; why = "Not an OpenStreetMap extract (.osm.pbf)"; }
    }
    if (stopped()) { ok = false; why.clear(); }
    const bool cancelled = !ok && why.empty();
    if (!ok) own([&] { std::remove(part.c_str()); });
    gated([&] {
        if (ok) std::cout << "Road data: downloaded " << L(d->id) << " (" << mb(held) << " in " << (steady_ms() - d->t0_ms + 500) / 1000 << " s)" << std::endl;
        else if (cancelled) std::cout << "Road data: download of " << L(d->id) << " cancelled at " << mb(held) << std::endl;
        else std::cerr << "Road data: download of " << L(d->id) << " failed at " << mb(held) << " of " << mb(total) << " - " << L(why) << std::endl;
        download_end(d, ok, cancelled ? std::string() : why);
    });
    State& st = S();
    {
        std::lock_guard<std::mutex> lk(st.dmu);
        st.live.erase(std::remove(st.live.begin(), st.live.end(), d), st.live.end());
    }
    st.dcv.notify_all();
}

// ROADS_GET past the catalogue (rule S35): what needs no request refuses with the ack; otherwise the row
// `downloading` exists from the ack on and the download's thread asks the server - so Cancel works from
// the press on. On the uWS loop when the catalogue is in memory, else on the fetch thread after it
void begin_get(const std::string& req, const CatalogP& c, const std::string& cid) {
    const Entry* e = find_entry(c, cid);
    if (!e) { ack(req, false, "No such region in the list."); return; }
    https::Url base;
    std::string perr;
    https::parse_url(c->src, &base, &perr);
    auto d = std::make_shared<Download>();
    d->id = e->id;
    d->name = e->name;
    d->src = e->cid;
    d->url = e->url;
    d->total.store(0);
    d->t0_ms = steady_ms();
    State& s = S();
    std::lock_guard<std::mutex> lk(s.dmu);
    if (!g_run.load()) { ack(req, false, "Road data is not running"); return; }
    if (s.live.size() >= DL_LIVE_MAX) { ack(req, false, "The last download is still stopping - try again."); return; }
    bool refused = true;
    gated([&] { refused = !download_begin(req, d).empty(); });   // (refused: its ack published)
    if (refused) return;
    s.live.push_back(d);
    try {
        std::thread(dl_main, d, base).detach();
    } catch (...) {
        s.live.pop_back();
        gated([&] { download_end(d, false, "The receiver is busy - try again"); });
    }
}

void job_get(const std::string& req, const std::string& cid) {
    bool stale = false;
    std::string why;
    CatalogP c = catalog(&stale, &why);
    if (!c) { ack(req, false, why); return; }
    begin_get(req, c, cid);
}

void fetch_main() {
    block_sigpipe();
    State& s = S();
    for (;;) {
        std::function<void()> j;
        {
            std::unique_lock<std::mutex> lk(s.jmu);
            s.jcv.wait(lk, [&] { return !s.jobs.empty() || !g_run.load(); });
            if (!g_run.load()) break;
            j = std::move(s.jobs.front());
            s.jobs.pop_front();
        }
        try {
            j();
        } catch (const std::exception& e) {
            gated([&] { std::cerr << "Road data: " << L(e.what()) << std::endl; });
        } catch (...) {
            gated([&] { std::cerr << "Road data: an error in the downloader" << std::endl; });
        }
    }
    {
        std::lock_guard<std::mutex> lk(s.dmu);
        s.fetch_done = true;
    }
    s.dcv.notify_all();
}

bool post(std::function<void()> fn) {
    State& s = S();
    {
        std::lock_guard<std::mutex> lk(s.jmu);
        if (!g_run.load() || s.jobs.size() >= MAX_JOBS) return false;
        s.jobs.push_back(std::move(fn));
    }
    s.jcv.notify_all();
    return true;
}

}  // namespace

std::string id_of(std::string_view cid) {
    std::string s(cid);
    for (auto& ch : s) if (ch == '/') ch = '-';
    return clean_id(s);
}

void start() {
    if (g_run.load()) return;
    State& s = S();
    {
        std::lock_guard<std::mutex> lk(s.gate_mu);
        s.closed = false;
    }
    {
        std::lock_guard<std::mutex> lk(s.dmu);
        s.fetch_done = false;
    }
    g_cancel.store(false);
    g_run.store(true);
    g_thread = std::thread(fetch_main);
}

// rule S39: at most 3 s for the fetching part, whatever it is doing; a thread still at work after that
// (a drive that takes seconds to sync) is left - the gate closes, and it touches nothing more
void stop() {
    if (!g_run.load()) return;
    State& s = S();
    g_cancel.store(true);
    {
        std::lock_guard<std::mutex> lk(s.jmu);
        g_run.store(false);
        s.jobs.clear();
    }
    s.jcv.notify_all();
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    bool fetch_ended = false;
    size_t left = 0;
    {
        std::unique_lock<std::mutex> lk(s.dmu);
        for (auto& d : s.live) d->cancel.store(true);
        fetch_ended = s.dcv.wait_until(lk, end, [&] { return s.fetch_done; });
        s.dcv.wait_until(lk, end, [&] { return s.live.empty(); });
        left = s.live.size();
    }
    if (g_thread.joinable()) {
        if (fetch_ended) g_thread.join();
        else g_thread.detach();
    }
    {
        std::lock_guard<std::mutex> lk(s.gate_mu);
        s.closed = true;
    }
    if (!fetch_ended || left)
        std::cerr << "Road data: " << (fetch_ended ? "" : "the region list's request ") << (left ? std::to_string(left) + " download(s) " : "")
                  << "did not end within 3 s - left to end by themselves" << std::endl;
}

bool is_command(std::string_view m) { return m.starts_with("ROADS_CAT:") || m.starts_with("ROADS_ASK:") || m.starts_with("ROADS_GET:"); }

std::string handle_command(std::string_view m, bool from_page, uint64_t page) {
    const size_t c = m.find(':');
    const std::string_view verb = m.substr(0, c), arg = m.substr(c + 1);
    std::string req, cid;
    bool has_at = false, parsed = true;
    double at[2] = {0, 0};
    {
        JR j(arg);
        bool first = true;
        std::string k;
        if (!j.eat('{')) parsed = false;
        while (parsed && j.member(&first, &k)) {
            if (k == "req" && j.peek() == '"') j.str(&req);
            else if (k == "id" && j.peek() == '"') j.str(&cid);
            else if (k == "at" && j.peek() == '[') {
                j.eat('[');
                bool f = true;
                int n = 0;
                while (j.element(&f)) {
                    double v = 0;
                    if (!j.num(&v)) break;
                    if (n < 2) at[n] = v;
                    n++;
                }
                has_at = n == 2 && is_finite_value(at[0]) && is_finite_value(at[1]) && std::fabs(at[0]) <= 90 && std::fabs(at[1]) <= 1e6;
            } else {
                j.skip();
            }
        }
        if (j.bad() || !j.at_end()) parsed = false;
    }
    if (!valid_req(req)) req.clear();
    const char* key = verb == "ROADS_CAT" ? "roads_cat" : verb == "ROADS_ASK" ? "roads_ask" : "";
    // a refusal: logged; ROADS_CAT / ROADS_ASK answered to the asking page also without a usable req (its
    // "req" then "", as NAV_* answer a bad req with their state), ROADS_GET acked only with one (as ROADS_DEL)
    auto refuse = [&](const std::string& why) {
        if (!*key && !req.empty()) post_ack(req, false, why);   // (its log line there)
        else std::cout << "Road data: refused " << L(verb) << " - " << L(why) << std::endl;
        if (*key && from_page && page) to_page(page, fail_json(key, req, why));
        return why;
    };
    if (!from_page || !page) return refuse("Only the page's Road data panel can download road data");
    if (!parsed || req.empty()) return refuse("Bad request");
    if (verb != "ROADS_CAT" && (cid.empty() || cid.size() > 100)) return refuse("No such region in the list.");
    if (!g_run.load()) return refuse("Road data is not running");
    double lon = std::fmod(at[1], 360.0);
    if (lon >= 180) lon -= 360;
    if (lon < -180) lon += 360;
    bool ok = false;
    if (verb == "ROADS_CAT") ok = post([page, req, has_at, lat = at[0], lon] { job_cat(page, req, has_at, lat, lon); });
    else if (verb == "ROADS_ASK") ok = post([page, req, cid] { job_ask(page, req, cid); });
    else if (CatalogP cat = cat_now()) { begin_get(req, cat, cid); ok = true; }   // (rule S35: at once, here)
    else ok = post([req, cid] { job_get(req, cid); });   // (no list in memory yet: after it, on the fetch thread)
    if (!ok) return refuse("The receiver is busy - try again");
    return "";
}

}  // namespace fetch
}  // namespace roads
