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
constexpr int HP_SAME = 32, HP_NEW = 64;            // (head 2, a second's flag byte: its position = the previous one's / follows)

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
int pt_conf(const Pt& p) { return static_cast<int>(std::lround(255.0 * std::clamp(p.n > 0 ? p.csum / p.n : 0.0, 0.0, 1.0))); }
int wrap_dd(int d) {   // a difference of decidegrees into [-1800, 1800)
    d %= 3600;
    if (d >= 1800) d -= 3600;
    if (d < -1800) d += 3600;
    return d;
}
// a frame's expected mean from the piece's mean: turned by the heading of the ID's last second (the long spans' rows
// before 2026-12-05) - for a station that did not turn it is the frame's mean: its difference stored, ~1 byte
int pred_dd(int mbrg, const Hd& h, int frame) {
    const int base = mbrg >= 0 ? mbrg : 0;
    const int cd = frame_cd(base, h, frame);
    return cd >= 0 ? ((cd + 5) / 10) % 3600 : base;
}
constexpr uint32_t FL_AND = FL_POS | FL_NORTH | FL_HDG_OK, FL_LAST = FL_STATIC | FL_COMPASS;
// a second's headings, a later one's on top: its own, but F_POS / F_NORTH / F_HDG_OK only when both had them
void hd_and(Hd* into, const Hd& later) {
    if (!later.set) return;
    if (!into->set) {
        *into = later;
        return;
    }
    const uint32_t f = (into->flags & later.flags & FL_AND) | (later.flags & FL_LAST);
    *into = later;
    into->flags = f;
    if (!(f & FL_NORTH)) into->hdg = NONE_H;
}
}  // namespace

double mean_deg(double c, double s, double w) {
    if (!std::isfinite(c) || !std::isfinite(s) || !(w > 0) || !(c * c + s * s > 1e-8 * w * w)) return NAN;
    double d = std::atan2(s, c) * 180.0 / M_PI;
    return d < 0 ? d + 360.0 : d;
}

// ---- the lobe per ID -----------------------------------------------------------------------------------------------
// (the encoder's codec: 1, a bin less its neighbour - the corpus of 2026-12-20 measured 0 / 1 / 2 and chose it; the
// decoder reads all three. Tests set another)
int g_lobe_codec = 1;
int g_lobe_zlevel = 6;

namespace {
// a mean lobe (sum / w, 0..1 a bin) min..max -> 0..255 - a VFO second's rule (bearing_history.cpp's flush)
void quant(const float* acc, double w, std::vector<uint8_t>* q, float* mn_out = nullptr, float* mx_out = nullptr) {
    q->assign(LOBE_BINS, 0);
    if (mn_out) *mn_out = *mx_out = 0;
    if (!(w > 0)) return;
    float mx = -1e30f, mn = 1e30f;
    for (int i = 0; i < LOBE_BINS; i++) {
        mx = std::max(mx, acc[i]);
        mn = std::min(mn, acc[i]);
    }
    if (mn_out) {
        *mn_out = mn;
        *mx_out = mx;
    }
    if (!(mx > mn)) return;
    const float sc = 255.0f / (mx - mn);   // (a scale and + 0.5: the worker settles every lobe a flush - no lround a bin)
    uint8_t* o = q->data();
    for (int i = 0; i < LOBE_BINS; i++) o[i] = static_cast<uint8_t>(std::min(255.0f, (acc[i] - mn) * sc + 0.5f));
}
}  // namespace

void Lobe::add(const uint8_t* lobe, double n) {
    if (!(n > 0)) n = 1;
    if (acc.empty()) {
        acc.assign(LOBE_BINS, 0.0f);
        if (q.size() == static_cast<size_t>(LOBE_BINS) && w > 0 && sc) {   // (settled here: the sum it came from again)
            const float d = (mx - mn) / 255.0f;
            for (int i = 0; i < LOBE_BINS; i++) acc[static_cast<size_t>(i)] = mn + d * q[static_cast<size_t>(i)];
        } else if (q.size() == static_cast<size_t>(LOBE_BINS) && w > 0) {   // (a stored lobe: its mean x its weight)
            for (int i = 0; i < LOBE_BINS; i++) acc[static_cast<size_t>(i)] = static_cast<float>(q[static_cast<size_t>(i)] / 255.0 * w);
        } else {
            w = 0;
        }
        q.clear();
        q.shrink_to_fit();
        sc = false;
    }
    const float f = static_cast<float>(n / 255.0);
    for (int i = 0; i < LOBE_BINS; i++) acc[static_cast<size_t>(i)] += f * lobe[i];
    w += n;
}

void Lobe::settle() {
    if (acc.empty()) return;
    quant(acc.data(), w, &q, &mn, &mx);
    sc = true;
    acc.clear();
    acc.shrink_to_fit();
}

void Piece::settle_lobes(int before_sec) {
    if (before_sec <= settled) return;
    for (auto& [tid, id] : ids)
        for (auto it = id.lobes.lower_bound(settled); it != id.lobes.end() && it->first < before_sec; ++it) it->second.settle();
    settled = std::min(before_sec, PIECE_S);
}
size_t Piece::lobe_bytes() const {
    size_t n = 0;
    for (const auto& [tid, id] : ids)
        for (const auto& [s, l] : id.lobes) n += l.bytes();
    return n;
}
bool Piece::has_lobes() const {
    for (const auto& [tid, id] : ids)
        if (!id.lobes.empty()) return true;
    return false;
}

void mean_lobe(DLobe* a, const DLobe& b) {
    if (b.v.size() != static_cast<size_t>(LOBE_BINS)) return;
    if (a->v.size() != static_cast<size_t>(LOBE_BINS)) {
        *a = b;
        return;
    }
    const double wa = std::max(1, a->w), wb = std::max(1, b.w);
    float acc[LOBE_BINS];
    for (int i = 0; i < LOBE_BINS; i++) acc[i] = static_cast<float>((a->v[static_cast<size_t>(i)] * wa + b.v[static_cast<size_t>(i)] * wb) / 255.0);
    quant(acc, wa + wb, &a->v);
    a->w = static_cast<int>(wa + wb);
}

bool Piece::add(int sec, const std::string& tid, const std::string& plugin, bool packet, double rec, double conf, int n, const Hd& h, const uint8_t* lobe) {
    if (sec < 0 || sec >= PIECE_S || !std::isfinite(rec)) return false;
    PId& id = ids[tid];
    if (lobe) {
        id.lobes[sec].add(lobe, std::max(1, n));
        settled = std::min(settled, sec);   // (a late result: its second's lobe a sum again)
    }
    if (!plugin.empty()) id.plugin = plugin;
    id.packet = id.packet || packet;
    auto [it, fresh] = id.pts.try_emplace(sec);
    Pt& p = it->second;
    const double r = rec * M_PI / 180.0, w = std::max(1, n);
    p.c += w * std::cos(r);
    p.s += w * std::sin(r);
    p.csum += w * (std::isfinite(conf) ? std::clamp(conf, 0.0, 1.0) : 0.0);
    p.nfr++;
    p.n += static_cast<int>(w);
    // the second's headings: its last frame's (F_POS / F_NORTH / F_HDG_OK: every frame's)
    fand[sec] &= h.flags;
    Hd& x = hd[sec];
    x = h;
    x.set = true;
    x.flags = (fand[sec] & (FL_POS | FL_NORTH | FL_HDG_OK)) | (h.flags & (FL_STATIC | FL_COMPASS));
    if (!(x.flags & FL_NORTH)) x.hdg = NONE_H;
    return fresh;
}

DPiece stored(const Piece& p, bool lobes) {
    DPiece d;
    d.track = p.track;
    d.t0 = p.t0;
    d.k = p.k;
    d.hd = p.hd;
    for (const auto& [tid, id] : p.ids) {
        DId x;
        x.tid = tid;
        x.plugin = id.plugin;
        x.packet = id.packet;
        for (const auto& [s, pt] : id.pts) {
            const double b = mean_deg(pt.c, pt.s, pt.n);
            if (!std::isfinite(b)) continue;   // (its results cancel: no bearing - not a point)
            x.pts.push_back(DPt{s, deci(b), pt_conf(pt), std::max(1, pt.n)});
            // (its lobe: only with its point)
            if (!lobes) continue;
            auto l = id.lobes.find(s);
            if (l == id.lobes.end() || !(l->second.w > 0)) continue;
            DLobe dl;
            dl.sec = s;
            dl.w = std::max(1, static_cast<int>(std::lround(l->second.w)));
            if (!l->second.acc.empty()) quant(l->second.acc.data(), l->second.w, &dl.v);
            else if (l->second.q.size() == static_cast<size_t>(LOBE_BINS)) dl.v = l->second.q;
            else continue;
            x.lobes.push_back(std::move(dl));
        }
        if (x.pts.empty()) continue;
        x.have_pts = true;
        d.ids.push_back(std::move(x));
    }
    summarize(&d);
    return d;
}

void summarize(DPiece* p) {
    static const std::vector<double> cs = [] {   // cos, sin per centidegree
        std::vector<double> v(72000);
        for (int i = 0; i < 36000; i++) {
            v[2 * i] = std::cos(i * M_PI / 18000.0);
            v[2 * i + 1] = std::sin(i * M_PI / 18000.0);
        }
        return v;
    }();
    for (auto& x : p->ids) {
        if (!x.have_pts) continue;
        x.npts = static_cast<int>(x.pts.size());
        x.fsum = true;
        x.fc.fill(0);
        x.fmn.fill(-1);
        x.fr.fill(0);
        if (x.pts.empty()) {
            x.f = x.l = x.lbrg = x.lconf = x.ln = 0;
            x.mbrg = -1;
            continue;
        }
        x.f = x.pts.front().sec;
        x.l = x.pts.back().sec;
        x.lbrg = x.pts.back().brg;
        x.lconf = x.pts.back().conf;
        x.ln = x.pts.back().n;
        for (int f = 0; f < 5; f++) {
            double c = 0, s = 0;
            int n = 0;
            for (const auto& q : x.pts) {
                const int cd = frame_cd(q.brg, p->hd[static_cast<size_t>(q.sec)], f);
                if (cd < 0) continue;
                c += cs[2 * static_cast<size_t>(cd)];
                s += cs[2 * static_cast<size_t>(cd) + 1];
                n++;
            }
            x.fc[f] = n;
            const double m = mean_deg(c, s, n);
            if (std::isfinite(m)) {
                x.fmn[f] = deci(m);
                x.fr[f] = std::clamp(static_cast<int>(std::lround(255.0 * std::sqrt(c * c + s * s) / n)), 1, 255);
            }
        }
        x.mbrg = x.fmn[0];
    }
}

void combine(DPiece* a, const DPiece& b) {
    for (const auto& bx : b.ids) {
        DId* ax = nullptr;
        for (auto& x : a->ids)
            if (x.tid == bx.tid) ax = &x;
        if (!ax) {
            a->ids.push_back(bx);
            continue;
        }
        if (ax->plugin.empty()) ax->plugin = bx.plugin;
        ax->packet = ax->packet || bx.packet;
        std::vector<DPt> m;
        m.reserve(ax->pts.size() + bx.pts.size());
        size_t i = 0, j = 0;
        while (i < ax->pts.size() || j < bx.pts.size()) {
            if (j >= bx.pts.size() || (i < ax->pts.size() && ax->pts[i].sec < bx.pts[j].sec)) {
                m.push_back(ax->pts[i++]);
            } else if (i >= ax->pts.size() || bx.pts[j].sec < ax->pts[i].sec) {
                m.push_back(bx.pts[j++]);
            } else {
                const DPt &p = ax->pts[i++], &q = bx.pts[j++];
                const double wp = std::max(1, p.n), wq = std::max(1, q.n);
                const double c = wp * std::cos(p.brg * M_PI / 1800.0) + wq * std::cos(q.brg * M_PI / 1800.0);
                const double s = wp * std::sin(p.brg * M_PI / 1800.0) + wq * std::sin(q.brg * M_PI / 1800.0);
                const double bd = mean_deg(c, s, wp + wq);
                if (!std::isfinite(bd)) continue;   // (they cancel: no bearing - not a point)
                m.push_back(DPt{p.sec, deci(bd), static_cast<int>(std::lround((wp * p.conf + wq * q.conf) / (wp + wq))), static_cast<int>(wp + wq)});
            }
        }
        ax->pts = std::move(m);
        ax->have_pts = true;
        // (the lobes of one second in both: by their weights; a lobe stays only with its point)
        if (!bx.lobes.empty() || !ax->lobes.empty()) {
            std::map<int, DLobe> lm;
            for (auto& l : ax->lobes) lm[l.sec] = std::move(l);
            for (const auto& l : bx.lobes) {
                auto it = lm.find(l.sec);
                if (it == lm.end()) lm[l.sec] = l;
                else mean_lobe(&it->second, l);
            }
            ax->lobes.clear();
            size_t pi = 0;
            for (auto& [s, l] : lm) {
                while (pi < ax->pts.size() && ax->pts[pi].sec < s) pi++;
                if (pi < ax->pts.size() && ax->pts[pi].sec == s) ax->lobes.push_back(std::move(l));
            }
        }
    }
    for (int s = 0; s < PIECE_S; s++) hd_and(&a->hd[static_cast<size_t>(s)], b.hd[static_cast<size_t>(s)]);
    a->ids.erase(std::remove_if(a->ids.begin(), a->ids.end(), [](const DId& x) { return x.pts.empty(); }), a->ids.end());
    std::sort(a->ids.begin(), a->ids.end(), [](const DId& x, const DId& y) { return x.tid < y.tid; });
    summarize(a);
}

std::string enc_head(const DPiece& p) {
    std::string o;
    o += static_cast<char>(2);
    put_v(o, p.ids.size());
    for (const auto& x : p.ids) {
        put_s(o, x.tid);
        put_s(o, x.plugin);
        o += static_cast<char>(x.packet ? 1 : 0);
        put_v(o, static_cast<uint64_t>(x.npts));
        o += static_cast<char>(x.f);
        o += static_cast<char>(x.l);
        put_v(o, static_cast<uint64_t>(x.lbrg));
        o += static_cast<char>(x.lconf);
        put_v(o, static_cast<uint64_t>(std::max(1, x.ln)));
        put_v(o, static_cast<uint64_t>(x.mbrg >= 0 ? x.mbrg : 3600));
        // the frames' sums: a count only when not every point has that frame's heading; per frame with points
        // the mean as a difference from pred_dd (frame 0: mbrg) and the length (0: none)
        uint8_t pm = 0;
        for (int f = 0; f < 5; f++)
            if (x.fc[f] != x.npts) pm |= static_cast<uint8_t>(1u << f);
        o += static_cast<char>(pm);
        for (int f = 0; f < 5; f++) {
            if (pm >> f & 1) put_v(o, static_cast<uint64_t>(x.fc[f]));
            if (x.fc[f] <= 0) continue;
            if (f > 0) put_v(o, zz(x.fmn[f] >= 0 ? wrap_dd(x.fmn[f] - pred_dd(x.mbrg, p.hd[static_cast<size_t>(x.l)], f)) : 0));
            o += static_cast<char>(x.fmn[f] >= 0 ? x.fr[f] : 0);
        }
    }
    uint64_t mask = 0;
    for (int s = 0; s < PIECE_S; s++)
        if (p.hd[s].set) mask |= uint64_t{1} << s;
    put_v(o, mask);
    // (the position of a second with F_POS: the difference from the previous one's as zigzag varints - none at all,
    // flag 32, when it is the same: a static station costs the piece's first second only)
    int64_t plat = 0, plon = 0;
    bool prev = false;
    for (int s = 0; s < PIECE_S; s++) {
        const Hd& h = p.hd[s];
        if (!h.set) continue;
        const bool pos = (h.flags & FL_POS) && h.has_pos;
        const bool same = pos && prev && h.lat == plat && h.lon == plon;
        o += static_cast<char>((h.flags & 0x1f) | (same ? HP_SAME : 0) | (pos && !same ? HP_NEW : 0));
        o += static_cast<char>(h.hb & 0xff);
        if (h.flags & FL_NORTH) put_v(o, static_cast<uint64_t>(std::max(0, h.hdg)));
        if (h.hb & HB_GPS) put_v(o, static_cast<uint64_t>(std::max(0, h.hg)));
        if (h.hb & HB_CMP) put_v(o, static_cast<uint64_t>(std::max(0, h.hc)));
        if (h.hb & HB_FIX) put_v(o, static_cast<uint64_t>(std::max(0, h.hf)));
        if (pos && !same) {
            put_v(o, zz(h.lat - plat));
            put_v(o, zz(h.lon - plon));
        }
        if (pos) {
            plat = h.lat;
            plon = h.lon;
            prev = true;
        }
    }
    return pack(o);
}

std::string enc_pts(const DPiece& p) {
    std::string o;
    o += static_cast<char>(1);
    std::string sec;
    for (const auto& x : p.ids) {
        sec.clear();
        uint64_t mask = 0;
        for (const auto& pt : x.pts) mask |= uint64_t{1} << pt.sec;
        put_v(sec, mask);
        // columnar: the bearings (the first, then the differences, shortest way round), the confidences, the counts
        int prev = 0;
        bool first = true;
        for (const auto& pt : x.pts) {
            const int b = pt.brg;
            int d = first ? b : b - prev;
            if (!first) {
                if (d > 1800) d -= 3600;
                if (d < -1799) d += 3600;
            }
            put_v(sec, zz(d));
            prev = b;
            first = false;
        }
        for (const auto& pt : x.pts) sec += static_cast<char>(pt.conf);
        for (const auto& pt : x.pts) put_v(sec, static_cast<uint64_t>(std::max(1, pt.n)));
        put_v(o, sec.size());
        o += sec;
    }
    return pack(o);
}

namespace {
// a lobe section's bytes: the lobes' 360 bins each, in the codec's form (all mod 256): 0 as they are, 1 each bin's
// difference from the bin before (the lobe is smooth in bearing), 2 each bin's difference from the same bin of the
// ID's previous lobe in the section (the first: as 1)
void lobes_to(const std::vector<const std::vector<uint8_t>*>& ls, int codec, std::string* o) {
    const size_t at = o->size();
    o->resize(at + ls.size() * static_cast<size_t>(LOBE_BINS));
    uint8_t* p = reinterpret_cast<uint8_t*>(o->data()) + at;
    const std::vector<uint8_t>* prev = nullptr;
    for (const auto* l : ls) {
        const uint8_t* v = l->data();
        for (int i = 0; i < LOBE_BINS; i++) {
            uint8_t e = v[i];
            if (codec == 1 || (codec == 2 && !prev)) e = static_cast<uint8_t>(v[i] - (i ? v[i - 1] : 0));
            else if (codec == 2) e = static_cast<uint8_t>(v[i] - (*prev)[static_cast<size_t>(i)]);
            *p++ = e;
        }
        prev = l;
    }
}
bool lobes_from(const uint8_t* p, size_t nl, int codec, std::vector<std::vector<uint8_t>>* out) {
    if (codec < 0 || codec > 2) return false;
    out->assign(nl, std::vector<uint8_t>(LOBE_BINS));
    for (size_t j = 0; j < nl; j++) {
        uint8_t* v = (*out)[j].data();
        for (int i = 0; i < LOBE_BINS; i++) {
            const uint8_t e = *p++;
            if (codec == 0) v[i] = e;
            else if (codec == 1 || j == 0) v[i] = static_cast<uint8_t>(e + (i ? v[i - 1] : 0));
            else v[i] = static_cast<uint8_t>(e + (*out)[j - 1][static_cast<size_t>(i)]);
        }
    }
    return true;
}
// a section deflated whenever that is smaller (a lobe section is written once, when its minute is over, and read for
// one moment: level 6 - 9 is 7 % smaller on the corpus but 5x slower)
std::string pack_lb(const std::string& raw) {
    std::string o;
    uLongf len = compressBound(static_cast<uLong>(raw.size()));
    std::string z(len, '\0');
    if (compress2(reinterpret_cast<Bytef*>(z.data()), &len, reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size()), g_lobe_zlevel) == Z_OK &&
        static_cast<uint64_t>(len) < static_cast<uint64_t>(raw.size())) {
        z.resize(len);
        put_v(o, raw.size() << 1);
        o += z;
    } else {
        put_v(o, (raw.size() << 1) | 1);
        o += raw;
    }
    return o;
}
// one ID's section: the mask of its seconds with a lobe, each lobe's weight, the codec, the bins
std::string lobe_section(const std::vector<const DLobe*>& ls) {
    std::string raw;
    uint64_t mask = 0;
    for (const auto* l : ls) mask |= uint64_t{1} << l->sec;
    put_v(raw, mask);
    for (const auto* l : ls) put_v(raw, static_cast<uint64_t>(std::max(1, l->w)));
    std::vector<const std::vector<uint8_t>*> vs;
    for (const auto* l : ls) vs.push_back(&l->v);
    const int c = g_lobe_codec >= 0 && g_lobe_codec <= 2 ? g_lobe_codec : 1;
    raw += static_cast<char>(c);
    lobes_to(vs, c, &raw);
    return pack_lb(raw);
}
bool dec_section(const std::string& sec, std::vector<DLobe>* out) {
    std::string raw;
    if (!unpack(sec.data(), sec.size(), &raw)) return false;
    Rd r{reinterpret_cast<const uint8_t*>(raw.data()), reinterpret_cast<const uint8_t*>(raw.data()) + raw.size()};
    const uint64_t mask = r.v();
    if (!r.ok || (mask >> PIECE_S)) return false;
    std::vector<int> secs;
    for (int s = 0; s < PIECE_S; s++)
        if (mask >> s & 1) secs.push_back(s);
    out->clear();
    out->resize(secs.size());
    for (size_t j = 0; j < secs.size(); j++) {
        (*out)[j].sec = secs[j];
        const uint64_t w = r.v();
        (*out)[j].w = static_cast<int>(std::min<uint64_t>(std::max<uint64_t>(w, 1), 1u << 30));
    }
    const int codec = r.u8();
    if (!r.ok || static_cast<size_t>(r.e - r.p) != secs.size() * static_cast<size_t>(LOBE_BINS)) return false;
    std::vector<std::vector<uint8_t>> vs;
    if (!lobes_from(r.p, secs.size(), codec, &vs)) return false;
    for (size_t j = 0; j < secs.size(); j++) (*out)[j].v = std::move(vs[j]);
    return true;
}
}  // namespace

std::string enc_lobes(const DPiece& p) {
    std::string o;
    size_t n = 0;
    std::string body;
    for (const auto& x : p.ids) {
        std::vector<const DLobe*> ls;
        size_t pi = 0;
        for (const auto& l : x.lobes) {
            if (l.v.size() != static_cast<size_t>(LOBE_BINS) || l.sec < 0 || l.sec >= PIECE_S) continue;
            if (x.have_pts) {   // (a lobe only with its point)
                while (pi < x.pts.size() && x.pts[pi].sec < l.sec) pi++;
                if (pi >= x.pts.size() || x.pts[pi].sec != l.sec) continue;
            }
            if (!ls.empty() && ls.back()->sec >= l.sec) continue;
            ls.push_back(&l);
        }
        if (ls.empty()) continue;
        put_s(body, x.tid);
        put_s(body, lobe_section(ls));
        n++;
    }
    if (!n) return std::string();
    o += static_cast<char>(1);
    put_v(o, n);
    o += body;
    return o;
}

bool dec_lobes(const void* d, size_t n, DPiece* out, const std::set<std::string>* want) {
    if (!d || !n) return true;   // (no lobes)
    Rd r{static_cast<const uint8_t*>(d), static_cast<const uint8_t*>(d) + n};
    if (r.u8() != 1) return false;
    const uint64_t c = r.v();
    if (!r.ok || c > 1000000) return false;
    std::map<std::string, DId*> by;
    for (auto& x : out->ids) by[x.tid] = &x;
    for (uint64_t i = 0; i < c; i++) {
        const std::string tid = r.s();
        const std::string sec = r.s();
        if (!r.ok) return false;
        auto it = by.find(tid);
        if (it == by.end() || (want && !want->count(tid))) continue;
        if (!dec_section(sec, &it->second->lobes)) return false;
    }
    return r.ok && r.p == r.e;
}

bool lobes_of(const void* d, size_t n, const std::string& tid, std::vector<DLobe>* out, bool* bad) {
    if (bad) *bad = false;
    out->clear();
    if (!d || !n) return false;
    Rd r{static_cast<const uint8_t*>(d), static_cast<const uint8_t*>(d) + n};
    const int ver = r.u8();
    const uint64_t c = r.v();
    if (!r.ok || ver != 1 || c > 1000000) {
        if (bad) *bad = true;
        return false;
    }
    for (uint64_t i = 0; i < c; i++) {
        const uint64_t tl = r.v();
        if (!r.ok || tl > static_cast<uint64_t>(r.e - r.p)) {
            r.ok = false;
            break;
        }
        const bool match = tl == tid.size() && std::memcmp(r.p, tid.data(), tid.size()) == 0;
        r.p += tl;
        const uint64_t sl = r.v();
        if (!r.ok || sl > static_cast<uint64_t>(r.e - r.p)) {
            r.ok = false;
            break;
        }
        if (!match) {
            r.p += sl;
            continue;
        }
        const std::string s(reinterpret_cast<const char*>(r.p), static_cast<size_t>(sl));
        if (!dec_section(s, out)) {
            out->clear();
            if (bad) *bad = true;
            return false;
        }
        return !out->empty();
    }
    if (bad) *bad = !r.ok;
    return false;
}

bool lobe_of(const void* d, size_t n, const std::string& tid, int sec, DLobe* out, bool* bad) {
    std::vector<DLobe> ls;
    if (!lobes_of(d, n, tid, &ls, bad)) return false;
    for (auto& l : ls)
        if (l.sec == sec) {
            *out = std::move(l);
            return true;
        }
    return false;
}

bool dec_head(const void* d, size_t n, DPiece* out) {
    std::string raw;
    if (!unpack(d, n, &raw)) return false;
    Rd r{reinterpret_cast<const uint8_t*>(raw.data()), reinterpret_cast<const uint8_t*>(raw.data()) + raw.size()};
    const int ver = r.u8();
    if (ver != 1 && ver != 2) return false;
    const uint64_t nid = r.v();
    if (!r.ok || nid > 1000000) return false;
    out->ids.clear();
    out->ids.resize(static_cast<size_t>(nid));
    std::vector<std::array<int, 5>> dif(ver == 2 ? static_cast<size_t>(nid) : 0);
    size_t i = 0;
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
        if (!r.ok || x.npts < 0 || x.npts > PIECE_S || x.f >= PIECE_S || x.l >= PIECE_S || x.lbrg >= 3600 || x.mbrg > 3600 || (ver == 1 && x.mbrg == 3600))
            return false;
        if (x.mbrg == 3600) x.mbrg = -1;
        if (ver == 2) {
            // (the frames' sums: the means resolved below, with the seconds' headings)
            const int pm = r.u8();
            x.fsum = true;
            for (int f = 0; f < 5; f++) {
                x.fc[f] = (pm >> f & 1) ? static_cast<int>(r.v()) : x.npts;
                x.fmn[f] = -1;
                x.fr[f] = 0;
                dif[i][f] = 0;
                if (!r.ok || x.fc[f] < 0 || x.fc[f] > x.npts) return false;
                if (x.fc[f] <= 0) continue;
                if (f > 0) dif[i][f] = static_cast<int>(unzz(r.v()));
                x.fr[f] = r.u8();
                if (!r.ok || dif[i][f] < -1800 || dif[i][f] >= 1800) return false;
            }
        }
        i++;
    }
    const uint64_t mask = r.v();
    int64_t plat = 0, plon = 0;
    for (int s = 0; s < PIECE_S; s++) {
        Hd& h = out->hd[s];
        h = Hd{};
        if (!(mask >> s & 1)) continue;
        h.set = true;
        const int fb = r.u8();
        h.flags = static_cast<uint32_t>(ver == 2 ? fb & 0x1f : fb);
        h.hb = r.u8();
        if (h.flags & FL_NORTH) h.hdg = static_cast<int>(r.v());
        if (h.hb & HB_GPS) h.hg = static_cast<int>(r.v());
        if (h.hb & HB_CMP) h.hc = static_cast<int>(r.v());
        if (h.hb & HB_FIX) h.hf = static_cast<int>(r.v());
        if (ver == 2 && (fb & (HP_SAME | HP_NEW))) {
            if (fb & HP_NEW) {
                plat += unzz(r.v());
                plon += unzz(r.v());
            }
            h.has_pos = true;
            h.lat = plat;
            h.lon = plon;
        }
    }
    if (!r.ok || (mask >> PIECE_S)) return false;
    for (size_t j = 0; j < dif.size(); j++) {
        DId& x = out->ids[j];
        for (int f = 0; f < 5; f++) {
            if (x.fc[f] <= 0 || x.fr[f] == 0) continue;
            x.fmn[f] = f == 0 ? x.mbrg : (((pred_dd(x.mbrg, out->hd[static_cast<size_t>(x.l)], f) + dif[j][f]) % 3600) + 3600) % 3600;
            if (x.fmn[f] < 0) x.fr[f] = 0;
        }
    }
    return true;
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
            // (a stored point weighs as the frames / packets it is from: its unit vector x its n - as its results did)
            const double r = q.brg * M_PI / 1800.0, w = std::max(1, q.n);
            t.c += w * std::cos(r);
            t.s += w * std::sin(r);
            t.csum += w * q.conf / 255.0;
            t.nfr++;
            t.n += static_cast<int>(w);
        }
        // (its lobes: as results of their weight - a lobe the open piece has of that second too joins it by weight)
        for (const auto& l : x.lobes)
            if (l.v.size() == static_cast<size_t>(LOBE_BINS)) {
                Lobe& L = id.lobes[l.sec];
                if (L.acc.empty() && L.q.empty()) {
                    L.q = l.v;
                    L.w = std::max(1, l.w);
                } else {
                    L.add(l.v.data(), std::max(1, l.w));
                }
            }
    }
    p->settled = 0;   // (lobes joined as sums: settle_lobes walks them all again)
    // the stored seconds' headings: the open piece's (later) on top, F_POS / F_NORTH / F_HDG_OK only when both had
    // them (the stored row's flags join the open piece's AND - its later results AND with them too)
    for (int s = 0; s < PIECE_S; s++) {
        const Hd& h = d.hd[static_cast<size_t>(s)];
        if (!h.set) continue;
        p->fand[static_cast<size_t>(s)] &= h.flags;
        Hd& x = p->hd[static_cast<size_t>(s)];
        if (!x.set) {
            x = h;
            continue;
        }
        x.flags = (p->fand[static_cast<size_t>(s)] & FL_AND) | (x.flags & FL_LAST);
        if (!(x.flags & FL_NORTH)) x.hdg = NONE_H;
    }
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
bool unhex_lc(const std::string& h, std::string* out) {
    for (char c : h)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return unhex(h, out);
}
bool plugin_ok(const std::string& p) {
    if (p.size() > 32) return false;
    for (char c : p)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}
std::string xhandle(const std::string& plugin, const std::string& tid) { return "X" + plugin + "." + hex_of(tid); }
bool parse_xhandle(const std::string& h, std::string* plugin, std::string* tid) {
    if (h.size() < 2 || h[0] != 'X' || h.size() > 600) return false;
    const size_t dot = h.find('.');
    if (dot == std::string::npos) return false;
    const std::string p = h.substr(1, dot - 1);
    if (dot + 1 >= h.size() || !plugin_ok(p) || !unhex_lc(h.substr(dot + 1), tid)) return false;   // (an ID text: never empty)
    *plugin = p;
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

std::string enc_block_lobes(const std::vector<ArchPiece>& v) {
    bool any = false;
    for (const auto& a : v) any = any || !a.lb.empty();
    if (!any) return std::string();
    std::string o;
    o += static_cast<char>(1);
    put_v(o, v.size());
    for (const auto& a : v) put_v(o, a.lb.size());
    for (const auto& a : v) o += a.lb;
    return o;
}
bool lobes_index(const void* d, size_t n, size_t total, std::vector<std::pair<size_t, size_t>>* out) {
    out->clear();
    Rd r{static_cast<const uint8_t*>(d), static_cast<const uint8_t*>(d) + std::min(n, total)};
    if (r.u8() != 1) return false;
    const uint64_t c = r.v();
    if (!r.ok || c > 100000) return false;
    std::vector<uint64_t> len;
    for (uint64_t i = 0; i < c && r.ok; i++) len.push_back(r.v());
    if (!r.ok) return false;
    // (a damaged file: a length past what is left - never added up first, so no sum wraps)
    uint64_t at = static_cast<uint64_t>(r.p - static_cast<const uint8_t*>(d));
    for (uint64_t l : len) {
        if (at > total || l > total - at) {
            out->clear();
            return false;
        }
        out->push_back({static_cast<size_t>(at), static_cast<size_t>(l)});
        at += l;
    }
    return true;
}

}  // namespace bids
}  // namespace bhist
