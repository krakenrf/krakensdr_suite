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

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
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
    char b[16];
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
bool read_coords(JR& j, int depth, std::vector<Poly>* polys, int64_t* points) {
    auto read_ring = [&](std::vector<double>* raw, bool* usable) {
        bool f1 = true;
        if (!j.eat('[')) { j.fail(); return false; }
        while (j.element(&f1)) {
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
            if (n < 2 || !std::isfinite(v[0]) || !std::isfinite(v[1]) || std::fabs(v[0]) > 540 || std::fabs(v[1]) > 90) *usable = false;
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
                   int64_t* saved_ms = nullptr) {
    JR j(text);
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
                            if (!read_coords(j, depth, &polys, &points)) break;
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
            for (const char* br : {"<br />", "<br/>", "<br>"})   // (the index's own line breaks, e.g. "Województwo dolnośląskie<br />(Lower Silesian Voivodeship)")
                for (size_t q; (q = e.name.find(br)) != std::string::npos;) e.name.replace(q, std::strlen(br), " ");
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
            if (ok)
                for (const Entry& o : out->e) if (o.id == e.id) { ok = false; break; }   // (two catalogue ids, one store id: the first)
            if (!ok) { dropped++; continue; }
            if (static_cast<int>(out->e.size()) >= ROADS_CATALOG_MAX) { dropped++; continue; }
            for (const Poly& p : e.polys) {
                if (p.rings.empty()) continue;
                double a = p.rings[0].area;
                for (size_t q = 1; q < p.rings.size(); q++) a -= p.rings[q].area;
                e.area += std::max(0.0, a);
            }
            out->by_cid[e.cid] = out->e.size();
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

// the receiver's own copy (rule S19's roads/catalog.json): itself a FeatureCollection of the entries
// kept (their walked rings), with "kraken":{"src","fetched_ms"}
std::string catalog_file_text(const Catalog& c) {
    std::ostringstream o;
    char b[64];
    o << "{\"type\":\"FeatureCollection\",\"kraken\":{\"src\":\"" << json_escape(c.src) << "\",\"fetched_ms\":" << c.fetched_ms << "},\"features\":[";
    for (size_t i = 0; i < c.e.size(); i++) {
        const Entry& e = c.e[i];
        o << (i ? ",\n" : "\n") << "{\"type\":\"Feature\",\"properties\":{\"id\":\"" << json_escape(e.cid) << "\",\"name\":\"" << json_escape(e.name)
          << "\",\"parent\":\"" << json_escape(e.parent) << "\",\"urls\":{\"pbf\":\"" << json_escape(e.url) << "\"}},\"geometry\":";
        if (e.polys.empty()) { o << "null}"; continue; }
        o << "{\"type\":\"MultiPolygon\",\"coordinates\":[";
        for (size_t p = 0; p < e.polys.size(); p++) {
            o << (p ? ",[" : "[");
            for (size_t r = 0; r < e.polys[p].rings.size(); r++) {
                o << (r ? ",[" : "[");
                const auto& ll = e.polys[p].rings[r].ll;
                for (size_t k = 0; k < ll.size(); k += 2) {
                    std::snprintf(b, sizeof b, "%s[%.7f,%.7f]", k ? "," : "", ll[k], ll[k + 1]);
                    o << b;
                }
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
// Douglas-Peucker per ring (a closed ring split at its first point and the point farthest from it),
// the tolerance found by halving so that the whole stays within the budget; each ring keeps at least
// 4 points (3 corners + the closing one); with more rings than the budget allows, the largest first
size_t dp_mark(const std::vector<double>& ll, double eps, std::vector<char>* keep) {
    const size_t n = ll.size() / 2;
    keep->assign(n, 0);
    if (n < 4) { keep->assign(n, 1); return n; }
    double lat = 0;
    for (size_t i = 0; i < n; i++) lat += ll[2 * i + 1];
    const double kx = std::cos(lat / static_cast<double>(n) * PI / 180.0);
    auto X = [&](size_t i) { return ll[2 * i] * kx; };
    auto Y = [&](size_t i) { return ll[2 * i + 1]; };
    auto dist = [&](size_t a, size_t b, size_t i) {
        const double dx = X(b) - X(a), dy = Y(b) - Y(a), l2 = dx * dx + dy * dy;
        double t = l2 > 0 ? ((X(i) - X(a)) * dx + (Y(i) - Y(a)) * dy) / l2 : 0;
        t = std::clamp(t, 0.0, 1.0);
        const double ex = X(a) + t * dx - X(i), ey = Y(a) + t * dy - Y(i);
        return std::sqrt(ex * ex + ey * ey);
    };
    size_t far = 1;
    double fd = -1;
    for (size_t i = 1; i + 1 < n; i++) {
        const double dx = X(i) - X(0), dy = Y(i) - Y(0), d = dx * dx + dy * dy;
        if (d > fd) { fd = d; far = i; }
    }
    (*keep)[0] = (*keep)[n - 1] = (*keep)[far] = 1;
    // the third corner: the point farthest from the line first - far (either half)
    size_t third = far == 1 ? 2 : 1;
    double td = -1;
    for (size_t i = 1; i + 1 < n; i++) {
        if (i == far) continue;
        const double d = dist(0, far, i);
        if (d > td) { td = d; third = i; }
    }
    (*keep)[third] = 1;
    std::vector<std::pair<size_t, size_t>> st = {{0, far}, {far, n - 1}};
    while (!st.empty()) {
        const auto [a, b] = st.back();
        st.pop_back();
        if (b <= a + 1) continue;
        size_t best = a;
        double bd = -1;
        for (size_t i = a + 1; i < b; i++) {
            const double d = dist(a, b, i);
            if (d > bd) { bd = d; best = i; }
        }
        if (bd > eps || (*keep)[best]) {
            (*keep)[best] = 1;
            st.push_back({a, best});
            st.push_back({best, b});
        } else {
            // the forced third corner may lie inside a dropped span: split there too
            for (size_t i = a + 1; i < b; i++)
                if ((*keep)[i]) { st.push_back({a, i}); st.push_back({i, b}); break; }
        }
    }
    size_t c = 0;
    for (char k : *keep) c += k ? 1 : 0;
    return c;
}

std::string outline_json(const Entry& e) {
    std::vector<const Ring*> rings;
    for (const Poly& p : e.polys) if (!p.rings.empty() && p.rings[0].ll.size() >= 8) rings.push_back(&p.rings[0]);
    std::sort(rings.begin(), rings.end(), [](const Ring* a, const Ring* b) { return a->area > b->area; });
    if (rings.size() > OUTLINE_MAX_POINTS / 4) rings.resize(OUTLINE_MAX_POINTS / 4);
    size_t total = 0;
    for (const Ring* r : rings) total += r->ll.size() / 2;
    std::vector<std::vector<char>> keep(rings.size());
    auto count = [&](double eps) {
        size_t t = 0;
        for (size_t i = 0; i < rings.size(); i++) t += dp_mark(rings[i]->ll, eps, &keep[i]);
        return t;
    };
    if (total > OUTLINE_MAX_POINTS) {
        double lo = 0, hi = 0;
        for (const Ring* r : rings) hi = std::max({hi, r->x1 - r->x0, r->y1 - r->y0});
        hi = std::max(hi, 1e-6);
        for (int it = 0; it < 40; it++) {
            const double mid = (lo + hi) / 2;
            if (count(mid) > OUTLINE_MAX_POINTS) lo = mid;
            else hi = mid;
        }
        count(hi);
    } else {
        for (size_t i = 0; i < rings.size(); i++) keep[i].assign(rings[i]->ll.size() / 2, 1);
    }
    std::ostringstream o;
    char b[64];
    o << '[';
    for (size_t i = 0; i < rings.size(); i++) {
        o << (i ? ",[" : "[");
        bool f = true;
        const auto& ll = rings[i]->ll;
        for (size_t k = 0; k < keep[i].size(); k++) {
            if (!keep[i][k]) continue;
            std::snprintf(b, sizeof b, "%s[%.5f,%.5f]", f ? "" : ",", ll[2 * k], ll[2 * k + 1]);
            o << b;
            f = false;
        }
        o << ']';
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

enum class Fail { None, Net, Cert, Status, Redirect, TooLarge, Cancel, Timeout, Body };
struct Answer {
    bool ok = false;               // an answer (not 3xx) came and its body was read as asked
    https::Response head;
    https::StreamResult res;
    std::string url;               // the address that answered
    Fail fail = Fail::None;
    std::string err;               // (for the log)
};

// a request that follows a redirect at most REDIRECTS_MAX times, only to https on the base's host
// (rule S20). on_head: the answer's head (not a 3xx); false = its body is not read
void ask(const std::string& method, std::string url, const https::Url& base, std::vector<std::pair<std::string, std::string>> extra,
         const std::atomic<bool>* cancel, const std::function<bool(const https::Response&)>& on_head,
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
        bool redirect = false;
        rq.on_head = [&](const https::Response& h) {
            if (h.status >= 300 && h.status < 400 && h.status != 304) { redirect = true; return false; }
            return on_head ? on_head(h) : true;
        };
        rq.on_body = on_body;
        std::string err;
        const bool got = https::stream(rq, &a->head, &a->res, &err);
        a->url = url;
        if (!a->res.answered) {
            a->err = err;
            a->fail = a->res.cancelled ? Fail::Cancel : a->res.timed_out ? Fail::Timeout
                    : err.find("certificate") != std::string::npos || err.find("TLS") != std::string::npos ? Fail::Cert : Fail::Net;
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

// the sentence for the page when there is no answer of use (no catalogue, a size not known)
std::string sentence(const Answer& a, const char* what) {
    switch (a.fail) {
        case Fail::Net: return "The receiver has no internet connection.";
        case Fail::Timeout: return std::string(what) + "'s server did not answer.";
        case Fail::Cert: return "The server's certificate can't be checked.";
        case Fail::Redirect: return std::string(what) + "'s server sent it to another address.";
        case Fail::TooLarge: return std::string(what) + " is too large.";
        case Fail::Cancel: return "Cancelled.";
        case Fail::Body: return std::string(what) + " was cut off - try again.";
        default: break;
    }
    if (a.head.status) return std::string(what) + "'s server answered " + std::to_string(a.head.status) + ".";
    return std::string(what) + " can't be read.";
}

// --- the fetch thread -------------------------------------------------------------------------------
std::mutex g_jmu;
std::condition_variable g_jcv;
std::deque<std::function<void()>> g_jobs;
std::thread g_thread;
std::atomic<bool> g_run{false};
std::atomic<bool> g_cancel{false};     // the receiver stops: cuts a running fetch
// (the fetch thread only)
CatalogP g_cat;
std::string g_cat_why;                 // the last fetch's sentence
int64_t g_cat_fail_ms = 0;             // when the last fetch failed (steady)
bool g_file_looked = false;
std::map<std::string, std::string> g_outlines;   // cid -> its outline JSON (for g_cat)

// a download running (its thread): one at a time (rule S23)
std::mutex g_dmu;
std::condition_variable g_dcv;
DownloadP g_dl;
int g_dl_threads = 0;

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

bool load_file(const https::Url& base, const std::string& url) {
    std::ifstream f(CAT_FILE, std::ios::binary);
    if (!f) return false;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (text.size() > static_cast<size_t>(ROADS_CATALOG_MAX_BYTES) * 2) return false;
    auto c = std::make_shared<Catalog>();
    std::string why, src;
    int64_t ms = 0;
    if (!parse_catalog(text, base, c.get(), &why, &src, &ms) || src != url || ms <= 0) {
        std::cerr << "Road data: the saved region list is not used (" << L(why.empty() ? "another address" : why) << ")" << std::endl;
        return false;
    }
    c->src = src;
    c->fetched_ms = ms;
    g_cat = c;
    g_outlines.clear();
    return true;
}

void save_file(const Catalog& c) {
    const std::string tmp = std::string(CAT_FILE) + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << catalog_file_text(c);
        if (!f) { std::cerr << "Road data: can't write " << CAT_FILE << std::endl; return; }
    }
    if (fs_replace(tmp, CAT_FILE) != 0) {
        std::cerr << "Road data: can't write " << CAT_FILE << ": " << std::strerror(errno) << std::endl;
        std::remove(tmp.c_str());
    }
}

// the catalogue as rule S19 has it: a copy younger than a day as it is, else asked for; an older one
// when the request fails (*stale). null + *why: none
CatalogP catalog(bool* stale, std::string* why) {
    *stale = false;
    const std::string url = catalog_url();
    https::Url base;
    std::string perr;
    if (!https::parse_url(url, &base, &perr)) { *why = "The region list's address can't be used."; return nullptr; }
    if (g_cat && g_cat->src != url) { g_cat.reset(); g_outlines.clear(); g_file_looked = false; }
    if (!g_cat && !g_file_looked) {
        g_file_looked = true;
        load_file(base, url);
    }
    const int64_t now = wall_ms();
    auto fresh = [&](const CatalogP& c) { return c && now >= c->fetched_ms && now - c->fetched_ms < ROADS_CATALOG_MAX_AGE_S * 1000; };
    if (fresh(g_cat)) return g_cat;
    if (g_cat_fail_ms && steady_ms() - g_cat_fail_ms < FAIL_GAP_MS) {   // (tried a moment ago)
        if (g_cat) { *stale = true; return g_cat; }
        *why = g_cat_why;
        return nullptr;
    }
    std::string body;
    bool too_large = false;
    Answer a;
    const int64_t t0 = steady_ms();
    ask("GET", url, base, {}, &g_cancel, [&](const https::Response& h) {
            if (h.status != 200) return false;
            const std::string cl = https::header(h, "content-length");
            if (!cl.empty() && cl.size() <= 18 && std::atoll(cl.c_str()) > ROADS_CATALOG_MAX_BYTES) { too_large = true; return false; }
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
    if (a.ok && !parse_catalog(body, base, c.get(), &pwhy)) {
        a.ok = false;
        a.fail = Fail::None;
        a.head.status = 0;
        fail = "The region list can't be read.";
    }
    std::string().swap(body);
    if (!a.ok) {
        if (fail.empty()) fail = sentence(a, "The region list");
        g_cat_why = fail;
        g_cat_fail_ms = steady_ms();
        std::cerr << "Road data: the region list could not be fetched - " << L(a.err.empty() ? (pwhy.empty() ? fail : pwhy) : a.err)
                  << (a.head.status ? " (HTTP " + std::to_string(a.head.status) + ")" : "") << (g_cat ? " - the copy of " + utc_date(g_cat->fetched_ms / 1000) + " is used" : "")
                  << std::endl;
        if (g_cat) { *stale = true; return g_cat; }
        *why = fail;
        return nullptr;
    }
    c->src = url;
    c->fetched_ms = wall_ms();
    g_cat_fail_ms = 0;
    g_cat = c;
    g_outlines.clear();
    save_file(*c);
    std::cout << "Road data: the region list was fetched (" << c->e.size() << " regions, " << (steady_ms() - t0) << " ms)" << std::endl;
    return g_cat;
}

void to_page(uint64_t page, const std::string& json) { WebSocketServer::send_to_page(page, json); }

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

// one HEAD of an entry's extract (rule S22's ROADS_ASK; ROADS_GET's first look): its length, date, identity
struct Head {
    bool ok = false;
    int64_t bytes = -1;
    std::string date, etag, lastmod, why;
};
Head head_of(const Entry& e, const https::Url& base, const std::atomic<bool>* cancel) {
    Head h;
    Answer a;
    ask("HEAD", e.url, base, {}, cancel, nullptr, nullptr, &a);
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
    bool stale = false;
    std::string why;
    CatalogP c = catalog(&stale, &why);
    if (!c) { to_page(page, fail_json("roads_ask", req, why)); return; }
    const Entry* e = find_entry(c, cid);
    if (!e) { to_page(page, fail_json("roads_ask", req, "No such region in the list.")); return; }
    https::Url base;
    std::string perr;
    https::parse_url(c->src, &base, &perr);
    const Head h = head_of(*e, base, &g_cancel);
    if (!h.ok) { to_page(page, fail_json("roads_ask", req, h.why)); return; }
    int64_t need = 0;
    const std::string nofit = room_for(e->id, h.bytes, &need);
    auto it = g_outlines.find(cid);
    if (it == g_outlines.end()) it = g_outlines.emplace(cid, outline_json(*e)).first;
    to_page(page, "{\"roads_ask\":{\"req\":\"" + json_escape(req) + "\",\"ok\":true,\"id\":\"" + json_escape(cid) + "\",\"bytes\":" +
                      std::to_string(h.bytes) + ",\"date\":\"" + h.date + "\",\"need_bytes\":" + std::to_string(need) + ",\"fits\":" +
                      (nofit.empty() ? "true" : "false") + ",\"why\":\"" + json_escape(nofit) + "\",\"outline\":" + it->second + "}}");
}

// --- the download (its own thread; rules S23 - S27) -------------------------------------------------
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

void dl_main(DownloadP d, https::Url base, Head first) {
    block_sigpipe();
    const std::string part = download_path(d->id);
    FILE* f = std::fopen(part.c_str(), "wb");
    std::string why;
    bool ok = false;
    int64_t held = 0;
    std::string etag = strip_weak(first.etag), lastmod = first.lastmod;
    int64_t total = first.bytes;
    int breaks = 0;
    int64_t backoff = BACKOFF_FIRST_MS * backoff_scale_pct() / 100;
    if (!f) why = std::string("Can't write the file: ") + std::strerror(errno);
    auto restart = [&]() {   // the file at the server changed: from the start
        std::fclose(f);
        f = std::fopen(part.c_str(), "wb");
        if (!f) { why = "Writing the file failed"; return false; }
        held = 0;
        d->got.store(0);
        return true;
    };
    while (f && why.empty() && !ok) {
        if (d->cancel.load() || g_cancel.load()) break;
        std::vector<std::pair<std::string, std::string>> hd;
        if (held > 0) {
            hd.push_back({"Range", "bytes=" + std::to_string(held) + "-"});
            if (!etag.empty() && first.etag.compare(0, 2, "W/") != 0) hd.push_back({"If-Range", etag});
            else if (!lastmod.empty()) hd.push_back({"If-Range", lastmod});
        }
        enum { GoOn, Again, Stop } after = GoOn;
        std::string breakwhy;
        int64_t wait_ms = -1;
        bool body_ok = false;   // the body that comes is the file's next bytes
        Answer a;
        const int64_t held0 = held;
        ask("GET", d->url, base, hd, &d->cancel,
            [&](const https::Response& h) {
                const std::string tag = strip_weak(https::header(h, "etag")), lm = https::header(h, "last-modified");
                const std::string cl = https::header(h, "content-length");
                if (h.status == 200) {
                    if (cl.empty()) { why = "The server sent no file size"; return false; }
                    const int64_t len = std::atoll(cl.c_str());
                    const bool same = len == total && (tag.empty() || etag.empty() ? (lm.empty() || lastmod.empty() || lm == lastmod) : tag == etag);
                    if (held > 0 || !same) {
                        if (held > 0) std::cout << "Road data: " << L(d->id) << " - the server sends the whole file again" << (same ? "" : " (it changed)") << std::endl;
                        if (!restart()) return false;
                    }
                    if (len != total) {
                        int64_t need = 0;
                        const std::string nofit = room_for(d->id, len, &need);
                        if (!nofit.empty()) { why = nofit; return false; }
                        total = len;
                        d->total.store(len);
                        download_total(d, len);
                    }
                    etag = tag;
                    lastmod = lm;
                    body_ok = true;
                    return true;
                }
                if (h.status == 206) {
                    int64_t from = -1, t = -1;
                    const bool cr = content_range(https::header(h, "content-range"), &from, &t);
                    const bool same = cr && from == held && t == total && (tag.empty() || etag.empty() || tag == etag);
                    if (!same) {   // another file, or not the bytes asked for: from the start
                        std::cout << "Road data: " << L(d->id) << " - the file at the server changed, it starts again from 0" << std::endl;
                        restart();
                        after = Again;
                        breakwhy = "the file changed";
                        return false;
                    }
                    body_ok = true;
                    return true;
                }
                if (h.status == 416) {
                    restart();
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
                why = h.status == 404 || h.status == 410 ? "The server has no such file (" + std::to_string(h.status) + ")"
                                                         : "The server answered " + std::to_string(h.status);
                return false;
            },
            [&](const char* p, size_t n) {
                if (!body_ok) return false;
                if (held + static_cast<int64_t>(n) > total) { why = "The server sent more than the file's size"; return false; }
                if (std::fwrite(p, 1, n, f) != n) {
                    why = errno == ENOSPC ? "The drive is full" : "Writing the file failed";
                    return false;
                }
                held += static_cast<int64_t>(n);
                d->got.store(held);
                if (breaks) { breaks = 0; backoff = BACKOFF_FIRST_MS * backoff_scale_pct() / 100; }   // a block came: the count starts again
                return true;
            },
            &a);
        if (!why.empty()) break;
        if (d->cancel.load() || g_cancel.load() || a.fail == Fail::Cancel) break;
        if (a.ok && after == GoOn) {
            if (held == total) { ok = true; break; }
            if (a.res.stopped) break;   // (a write failed: why set)
            breakwhy = "the answer ended early";
        } else if (after == GoOn) {
            if (a.fail == Fail::Redirect) { why = "The extract's server sent it to another address."; break; }
            if (a.fail == Fail::Cert) { why = "The receiver can't check the server's certificate"; break; }
            breakwhy = a.err.empty() ? "no answer" : a.err;
        }
        // a break (rule S24): asked again after 2 s, doubling to 60 s, at most ROADS_GET_RETRIES times in a row
        if (++breaks > ROADS_GET_RETRIES) {
            why = "The download broke off " + std::to_string(breaks) + " times - try again";
            break;
        }
        const int64_t w = wait_ms >= 0 ? wait_ms : backoff;
        if (wait_ms < 0) backoff = std::min<int64_t>(backoff * 2, BACKOFF_MAX_MS * backoff_scale_pct() / 100);
        std::cout << "Road data: download of " << L(d->id) << " broke off at " << mb(held) << " of " << mb(total) << " (" << L(breakwhy)
                  << ") - asking again in " << (w + 500) / 1000 << " s (" << breaks << " of " << ROADS_GET_RETRIES << ")" << std::endl;
        (void)held0;
        sleep_cancel(w, d);
    }
    if (f && ok) {
        if (std::fflush(f) != 0 || fdatasync(fileno(f)) != 0) { ok = false; why = "Writing the file failed"; }
    }
    if (f) std::fclose(f);
    if (ok) {   // rule S4's test of the first bytes
        std::ifstream in(part, std::ios::binary);
        std::string h(4 + 65535, '\0');
        in.read(h.data(), static_cast<std::streamsize>(h.size()));
        h.resize(static_cast<size_t>(std::max<std::streamsize>(0, in.gcount())));
        if (sniff_extract(h) != 1) { ok = false; why = "Not an OpenStreetMap extract (.osm.pbf)"; }
    }
    const bool cancelled = !ok && why.empty();
    if (!ok) std::remove(part.c_str());
    if (ok) std::cout << "Road data: downloaded " << L(d->id) << " (" << mb(held) << " in " << (steady_ms() - d->t0_ms + 500) / 1000 << " s)" << std::endl;
    else if (cancelled) std::cout << "Road data: download of " << L(d->id) << " cancelled at " << mb(held) << std::endl;
    else std::cerr << "Road data: download of " << L(d->id) << " failed at " << mb(held) << " of " << mb(total) << " - " << L(why) << std::endl;
    download_end(d, ok, cancelled ? std::string() : why);
    {
        std::lock_guard<std::mutex> lk(g_dmu);
        if (g_dl == d) g_dl.reset();
        g_dl_threads--;
    }
    g_dcv.notify_all();
}

void job_get(const std::string& req, const std::string& cid) {
    bool stale = false;
    std::string why;
    CatalogP c = catalog(&stale, &why);
    if (!c) { post_ack(req, false, why); return; }
    const Entry* e = find_entry(c, cid);
    if (!e) { post_ack(req, false, "No such region in the list."); return; }
    {
        std::lock_guard<std::mutex> lk(g_dmu);
        if (g_dl) { post_ack(req, false, "A download is already running"); return; }
    }
    https::Url base;
    std::string perr;
    https::parse_url(c->src, &base, &perr);
    const Head h = head_of(*e, base, &g_cancel);
    if (!h.ok) { post_ack(req, false, h.why); return; }
    auto d = std::make_shared<Download>();
    d->id = e->id;
    d->name = e->name;
    d->src = e->cid;
    d->url = e->url;
    d->total.store(h.bytes);
    d->t0_ms = steady_ms();
    {
        std::lock_guard<std::mutex> lk(g_dmu);
        if (g_dl) { post_ack(req, false, "A download is already running"); return; }
        if (!g_run.load()) return;
        if (!download_begin(req, d).empty()) return;   // (refused: its ack published)
        g_dl = d;
        g_dl_threads++;
    }
    std::thread(dl_main, d, base, h).detach();
}

void fetch_main() {
    block_sigpipe();
    for (;;) {
        std::function<void()> j;
        {
            std::unique_lock<std::mutex> lk(g_jmu);
            g_jcv.wait(lk, [] { return !g_jobs.empty() || !g_run.load(); });
            if (!g_run.load()) break;
            j = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        try {
            j();
        } catch (const std::exception& e) {
            std::cerr << "Road data: " << L(e.what()) << std::endl;
        } catch (...) {
            std::cerr << "Road data: an error in the downloader" << std::endl;
        }
    }
}

bool post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lk(g_jmu);
        if (!g_run.load() || g_jobs.size() >= MAX_JOBS) return false;
        g_jobs.push_back(std::move(fn));
    }
    g_jcv.notify_all();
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
    g_cancel.store(false);
    g_run.store(true);
    g_thread = std::thread(fetch_main);
}

void stop() {
    if (!g_run.load()) return;
    g_cancel.store(true);
    {
        std::lock_guard<std::mutex> lk(g_jmu);
        g_run.store(false);
        g_jobs.clear();
    }
    g_jcv.notify_all();
    if (g_thread.joinable()) g_thread.join();
    std::unique_lock<std::mutex> lk(g_dmu);
    if (g_dl) g_dl->cancel.store(true);
    g_dcv.wait_for(lk, std::chrono::seconds(3), [] { return g_dl_threads == 0; });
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
                has_at = n == 2 && std::isfinite(at[0]) && std::isfinite(at[1]) && std::fabs(at[0]) <= 90 && std::fabs(at[1]) <= 1e6;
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
    else ok = post([req, cid] { job_get(req, cid); });
    if (!ok) return refuse("The receiver is busy - try again");
    return "";
}

}  // namespace fetch
}  // namespace roads
