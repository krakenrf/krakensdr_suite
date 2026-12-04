// IDs in the bearing history: the pieces' encoding (bearing_ids.hpp).
#include "bearing_ids.hpp"

#include <zlib.h>

#include <algorithm>
#include <cstring>

namespace bhist {
namespace bids {

namespace {
constexpr int HB_GPS = 1, HB_CMP = 4, HB_FIX = 8;   // (bearing_archive.hpp's HB_*)
constexpr size_t RAW_MAX = 64u << 20;               // a blob's raw size at most (a damaged one is refused)

void put_v(std::string& o, uint64_t v) {
    while (v >= 0x80) {
        o += static_cast<char>((v & 0x7f) | 0x80);
        v >>= 7;
    }
    o += static_cast<char>(v);
}
uint64_t zz(int64_t v) { return (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63); }
int64_t unzz(uint64_t v) { return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1); }
void put_s(std::string& o, const std::string& s) {
    put_v(o, s.size());
    o += s;
}
struct Rd {
    const uint8_t* p;
    const uint8_t* e;
    bool ok = true;
    uint64_t v() {
        uint64_t r = 0;
        for (int sh = 0; sh < 64; sh += 7) {
            if (p >= e) {
                ok = false;
                return 0;
            }
            const uint8_t b = *p++;
            r |= static_cast<uint64_t>(b & 0x7f) << sh;
            if (!(b & 0x80)) return r;
        }
        ok = false;
        return 0;
    }
    uint8_t u8() {
        if (p >= e) {
            ok = false;
            return 0;
        }
        return *p++;
    }
    std::string s() {
        const uint64_t n = v();
        if (!ok || n > static_cast<uint64_t>(e - p)) {
            ok = false;
            return {};
        }
        std::string r(reinterpret_cast<const char*>(p), n);
        p += n;
        return r;
    }
};
// a blob: the raw size as a varint, then deflated - stored as it is (flag in the size's low bit) when deflate saves
// less than a quarter: noisy points (bearings, confidences) deflate by ~15 %, and inflating them was 3/4 of a day's
// traces (216 of 290 ms for 64 aircraft; stored 60 ms) - a few % more bytes for answers within decision 8's 150 ms
std::string pack(const std::string& raw) {
    std::string o;
    uLongf len = compressBound(static_cast<uLong>(raw.size()));
    std::string z(len, '\0');
    if (compress2(reinterpret_cast<Bytef*>(z.data()), &len, reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size()), 6) == Z_OK &&
        static_cast<uint64_t>(len) * 4 < static_cast<uint64_t>(raw.size()) * 3) {
        z.resize(len);
        put_v(o, raw.size() << 1);
        o += z;
    } else {
        put_v(o, (raw.size() << 1) | 1);
        o += raw;
    }
    return o;
}
bool unpack(const void* d, size_t n, std::string* raw) {
    Rd r{static_cast<const uint8_t*>(d), static_cast<const uint8_t*>(d) + n};
    const uint64_t h = r.v();
    if (!r.ok || (h >> 1) > RAW_MAX) return false;
    const size_t sz = static_cast<size_t>(h >> 1);
    const size_t rest = static_cast<size_t>(r.e - r.p);
    if (h & 1) {
        if (rest != sz) return false;
        raw->assign(reinterpret_cast<const char*>(r.p), sz);
        return true;
    }
    raw->resize(sz);
    uLongf out = static_cast<uLongf>(sz);
    return uncompress(reinterpret_cast<Bytef*>(raw->data()), &out, r.p, static_cast<uLong>(rest)) == Z_OK && out == sz;
}
int deci(double deg) {
    double d = std::fmod(deg, 360.0);
    if (d < 0) d += 360.0;
    int v = static_cast<int>(std::lround(d * 10.0));
    return v >= 3600 ? v - 3600 : v;
}
int pt_conf(const Pt& p) { return static_cast<int>(std::lround(255.0 * std::clamp(p.nfr > 0 ? p.csum / p.nfr : 0.0, 0.0, 1.0))); }
}  // namespace

bool Piece::add(int sec, const std::string& tid, const std::string& plugin, bool packet, double rec, double conf, int n, const Hd& h) {
    if (sec < 0 || sec >= PIECE_S || !std::isfinite(rec)) return false;
    PId& id = ids[tid];
    if (!plugin.empty()) id.plugin = plugin;
    id.packet = id.packet || packet;
    auto [it, fresh] = id.pts.try_emplace(sec);
    Pt& p = it->second;
    const double r = rec * M_PI / 180.0;
    p.c += std::cos(r);
    p.s += std::sin(r);
    p.csum += std::isfinite(conf) ? std::clamp(conf, 0.0, 1.0) : 0.0;
    p.nfr++;
    p.n += std::max(1, n);
    // the second's headings: its last frame's (F_POS / F_NORTH / F_HDG_OK: every frame's)
    fand[sec] &= h.flags;
    Hd& x = hd[sec];
    x = h;
    x.set = true;
    x.flags = (fand[sec] & (FL_POS | FL_NORTH | FL_HDG_OK)) | (h.flags & (FL_STATIC | FL_COMPASS));
    if (!(x.flags & FL_NORTH)) x.hdg = NONE_H;
    return fresh;
}

std::string enc_head(const Piece& p) {
    std::string o;
    o += static_cast<char>(1);
    put_v(o, p.ids.size());
    for (const auto& [tid, id] : p.ids) {
        put_s(o, tid);
        put_s(o, id.plugin);
        o += static_cast<char>(id.packet ? 1 : 0);
        put_v(o, id.pts.size());
        const int f = id.pts.empty() ? 0 : id.pts.begin()->first, l = id.pts.empty() ? 0 : id.pts.rbegin()->first;
        o += static_cast<char>(f);
        o += static_cast<char>(l);
        if (!id.pts.empty()) {
            const Pt& lp = id.pts.rbegin()->second;
            put_v(o, static_cast<uint64_t>(deci(circ_deg(lp.c, lp.s))));
            o += static_cast<char>(pt_conf(lp));
            put_v(o, static_cast<uint64_t>(std::max(1, lp.n)));
            double c = 0, sn = 0;
            for (const auto& [s, q] : id.pts) {
                const double r = circ_deg(q.c, q.s) * M_PI / 180.0;
                c += std::cos(r);
                sn += std::sin(r);
            }
            const double m = circ_deg(c, sn);
            put_v(o, static_cast<uint64_t>(std::isfinite(m) ? deci(m) : deci(circ_deg(lp.c, lp.s))));
        } else {
            put_v(o, 0);
            o += static_cast<char>(0);
            put_v(o, 0);
            put_v(o, 0);
        }
    }
    uint64_t mask = 0;
    for (int s = 0; s < PIECE_S; s++)
        if (p.hd[s].set) mask |= uint64_t{1} << s;
    put_v(o, mask);
    for (int s = 0; s < PIECE_S; s++) {
        const Hd& h = p.hd[s];
        if (!h.set) continue;
        o += static_cast<char>(h.flags & 0xff);
        o += static_cast<char>(h.hb & 0xff);
        if (h.flags & FL_NORTH) put_v(o, static_cast<uint64_t>(std::max(0, h.hdg)));
        if (h.hb & HB_GPS) put_v(o, static_cast<uint64_t>(std::max(0, h.hg)));
        if (h.hb & HB_CMP) put_v(o, static_cast<uint64_t>(std::max(0, h.hc)));
        if (h.hb & HB_FIX) put_v(o, static_cast<uint64_t>(std::max(0, h.hf)));
    }
    return pack(o);
}

std::string enc_pts(const Piece& p) {
    std::string o;
    o += static_cast<char>(1);
    std::string sec;
    for (const auto& [tid, id] : p.ids) {
        sec.clear();
        uint64_t mask = 0;
        for (const auto& [s, pt] : id.pts) mask |= uint64_t{1} << s;
        put_v(sec, mask);
        // columnar: the bearings (the first, then the differences, shortest way round), the confidences, the counts
        int prev = 0;
        bool first = true;
        for (const auto& [s, pt] : id.pts) {
            const int b = deci(circ_deg(pt.c, pt.s));
            int d = first ? b : b - prev;
            if (!first) {
                if (d > 1800) d -= 3600;
                if (d < -1799) d += 3600;
            }
            put_v(sec, zz(d));
            prev = b;
            first = false;
        }
        for (const auto& [s, pt] : id.pts) sec += static_cast<char>(pt_conf(pt));
        for (const auto& [s, pt] : id.pts) put_v(sec, static_cast<uint64_t>(std::max(1, pt.n)));
        put_v(o, sec.size());
        o += sec;
    }
    return pack(o);
}

bool dec_head(const void* d, size_t n, DPiece* out) {
    std::string raw;
    if (!unpack(d, n, &raw)) return false;
    Rd r{reinterpret_cast<const uint8_t*>(raw.data()), reinterpret_cast<const uint8_t*>(raw.data()) + raw.size()};
    if (r.u8() != 1) return false;
    const uint64_t nid = r.v();
    if (!r.ok || nid > 1000000) return false;
    out->ids.clear();
    out->ids.resize(static_cast<size_t>(nid));
    for (auto& x : out->ids) {
        x.tid = r.s();
        x.plugin = r.s();
        x.packet = r.u8() != 0;
        x.npts = static_cast<int>(r.v());
        x.f = r.u8();
        x.l = r.u8();
        x.lbrg = static_cast<int>(r.v());
        x.lconf = r.u8();
        x.ln = static_cast<int>(r.v());
        x.mbrg = static_cast<int>(r.v());
        if (!r.ok || x.npts < 0 || x.npts > PIECE_S || x.f >= PIECE_S || x.l >= PIECE_S || x.lbrg >= 3600 || x.mbrg >= 3600) return false;
    }
    const uint64_t mask = r.v();
    for (int s = 0; s < PIECE_S; s++) {
        Hd& h = out->hd[s];
        h = Hd{};
        if (!(mask >> s & 1)) continue;
        h.set = true;
        h.flags = r.u8();
        h.hb = r.u8();
        if (h.flags & FL_NORTH) h.hdg = static_cast<int>(r.v());
        if (h.hb & HB_GPS) h.hg = static_cast<int>(r.v());
        if (h.hb & HB_CMP) h.hc = static_cast<int>(r.v());
        if (h.hb & HB_FIX) h.hf = static_cast<int>(r.v());
    }
    return r.ok && !(mask >> PIECE_S);
}

bool dec_pts(const void* d, size_t n, DPiece* out, const std::set<std::string>* want) {
    std::string raw;
    if (!unpack(d, n, &raw)) return false;
    Rd r{reinterpret_cast<const uint8_t*>(raw.data()), reinterpret_cast<const uint8_t*>(raw.data()) + raw.size()};
    if (r.u8() != 1) return false;
    for (auto& x : out->ids) {
        const uint64_t len = r.v();
        if (!r.ok || len > static_cast<uint64_t>(r.e - r.p)) return false;
        const uint8_t* end = r.p + len;
        if (want && !want->count(x.tid)) {
            r.p = end;
            continue;
        }
        Rd q{r.p, end};
        const uint64_t mask = q.v();
        x.pts.clear();
        int prev = 0;
        for (int s = 0; s < PIECE_S; s++) {
            if (!(mask >> s & 1)) continue;
            DPt p;
            p.sec = s;
            const int64_t dv = unzz(q.v());
            int b = x.pts.empty() ? static_cast<int>(dv) : prev + static_cast<int>(dv);
            b = ((b % 3600) + 3600) % 3600;
            p.brg = b;
            prev = b;
            x.pts.push_back(p);
        }
        for (auto& p : x.pts) p.conf = q.u8();
        for (auto& p : x.pts) p.n = static_cast<int>(q.v());
        if (!q.ok || (mask >> PIECE_S) || q.p != end) return false;
        x.have_pts = true;
        r.p = end;
    }
    return r.ok;
}

void merge_into(const DPiece& d, Piece* p) {
    for (const auto& x : d.ids) {
        PId& id = p->ids[x.tid];
        if (id.plugin.empty()) id.plugin = x.plugin;
        id.packet = id.packet || x.packet;
        for (const auto& q : x.pts) {
            Pt& t = id.pts[q.sec];
            // (a stored point weighs as the results it is from: its unit vector x its results)
            const double r = q.brg * M_PI / 1800.0, w = std::max(1, q.n);
            t.c += w * std::cos(r);
            t.s += w * std::sin(r);
            t.csum += w * q.conf / 255.0;
            t.nfr += static_cast<int>(w);
            t.n += q.n;
        }
    }
    for (int s = 0; s < PIECE_S; s++)
        if (d.hd[s].set && !p->hd[s].set) p->hd[s] = d.hd[s];
}

double frame_brg(double rec, const Hd& h, int frame) {
    if (!std::isfinite(rec)) return NAN;
    if (frame == 0) return rec;
    const double hu = (h.flags & FL_NORTH) && h.hdg != NONE_H ? h.hdg / 100.0 : 0.0;
    double hs = 0;
    if (frame >= 2 && frame <= 4) {
        const int v = frame == 2 ? ((h.hb & HB_GPS) ? h.hg : NONE_H) : frame == 3 ? ((h.hb & HB_CMP) ? h.hc : NONE_H) : ((h.hb & HB_FIX) ? h.hf : NONE_H);
        if (v == NONE_H) return NAN;
        hs = v / 100.0;
    } else if (frame != 1) {
        return NAN;
    }
    double b = std::fmod(rec - hu + hs, 360.0);
    if (b < 0) b += 360.0;
    return b;
}

int frame_cd(int rec_dd, const Hd& h, int frame) {
    const int rc = rec_dd * 10;
    if (frame == 0) return ((rc % 36000) + 36000) % 36000;
    const int hu = (h.flags & FL_NORTH) && h.hdg != NONE_H ? h.hdg : 0;
    int hs = 0;
    if (frame >= 2 && frame <= 4) {
        hs = frame == 2 ? ((h.hb & HB_GPS) ? h.hg : NONE_H) : frame == 3 ? ((h.hb & HB_CMP) ? h.hc : NONE_H) : ((h.hb & HB_FIX) ? h.hf : NONE_H);
        if (hs == NONE_H) return -1;
    } else if (frame != 1) {
        return -1;
    }
    return (((rc - hu + hs) % 36000) + 36000) % 36000;
}

std::string hex_of(const std::string& s) {
    static const char* const X = "0123456789abcdef";
    std::string o;
    o.reserve(s.size() * 2);
    for (unsigned char c : s) {
        o += X[c >> 4];
        o += X[c & 15];
    }
    return o;
}
bool unhex(const std::string& h, std::string* out) {
    if (h.size() % 2) return false;
    out->clear();
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (size_t i = 0; i < h.size(); i += 2) {
        const int a = v(h[i]), b = v(h[i + 1]);
        if (a < 0 || b < 0) return false;
        *out += static_cast<char>(a * 16 + b);
    }
    return true;
}
std::string handle(int64_t track, const std::string& tid) { return "I" + std::to_string(track) + "." + hex_of(tid); }
bool parse_handle(const std::string& h, int64_t* track, std::string* tid) {
    if (h.size() < 3 || h[0] != 'I' || h.size() > 600) return false;
    const size_t dot = h.find('.');
    if (dot == std::string::npos || dot < 2 || dot > 19) return false;
    int64_t t = 0;
    for (size_t i = 1; i < dot; i++) {
        if (h[i] < '0' || h[i] > '9') return false;
        t = t * 10 + (h[i] - '0');
    }
    if (t <= 0 || !unhex(h.substr(dot + 1), tid)) return false;
    *track = t;
    return true;
}

std::string enc_block(const std::vector<ArchPiece>& v) {
    std::string o;
    o += static_cast<char>(1);
    put_v(o, v.size());
    for (const auto& a : v) {
        put_v(o, zz(a.t0));
        put_v(o, zz(a.k));
        put_s(o, a.head);
        put_s(o, a.pts);
    }
    return o;
}
bool dec_block(const void* d, size_t n, std::vector<ArchPiece>* out) {
    Rd r{static_cast<const uint8_t*>(d), static_cast<const uint8_t*>(d) + n};
    out->clear();
    if (r.u8() != 1) return false;
    const uint64_t c = r.v();
    if (!r.ok || c > 1000000) return false;
    for (uint64_t i = 0; i < c && r.ok; i++) {
        ArchPiece a;
        a.t0 = unzz(r.v());
        a.k = unzz(r.v());
        a.head = r.s();
        a.pts = r.s();
        out->push_back(std::move(a));
    }
    return r.ok && r.p == r.e;
}

}  // namespace bids
}  // namespace bhist
