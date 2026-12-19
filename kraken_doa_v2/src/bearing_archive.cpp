// The bearing history's archives: rows as structs, the block codec, one
// archive file (bearing_archive.hpp; the format: docs/dev/bearing-history.md
// "Archive format").
#include "bearing_archive.hpp"
#include "bearing_ids.hpp"

#include "utils/fs_compat.hpp"

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#ifndef _WIN32
#include <sys/stat.h>
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <mutex>
#include <set>

namespace bhist {
namespace arch {

std::function<void(const char*)> crash_hook;

namespace {

// ============================================================================
// Bytes: a writer and a bounds-checked reader
// ============================================================================
struct W {
    std::string b;
    void u8(int v) { b += static_cast<char>(v & 0xFF); }
    void uv(uint64_t v) {
        while (v >= 0x80) {
            b += static_cast<char>((v & 0x7F) | 0x80);
            v >>= 7;
        }
        b += static_cast<char>(v);
    }
    void sv(int64_t v) { uv((static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63)); }
    void raw(const void* p, size_t n) { b.append(static_cast<const char*>(p), n); }
};
struct R {
    const uint8_t* p;
    const uint8_t* e;
    bool ok = true;
    int u8() {
        if (p >= e) { ok = false; return 0; }
        return *p++;
    }
    uint64_t uv() {
        uint64_t v = 0;
        for (int s = 0; s < 64; s += 7) {
            if (p >= e) { ok = false; return 0; }
            const uint8_t c = *p++;
            v |= static_cast<uint64_t>(c & 0x7F) << s;
            if (!(c & 0x80)) return v;
        }
        ok = false;
        return 0;
    }
    int64_t sv() {
        const uint64_t u = uv();
        return static_cast<int64_t>(u >> 1) ^ -static_cast<int64_t>(u & 1);
    }
    bool raw(void* d, size_t n) {
        if (static_cast<size_t>(e - p) < n) { ok = false; return false; }
        std::memcpy(d, p, n);
        p += n;
        return true;
    }
};

// ---- columns ---------------------------------------------------------------
// an integer column, NONE = NULL: a presence flag (0 none null, 1 bitmap, 2
// all null), then the present values as zigzag varints - raw or the
// difference from the previous present value (delta)
void put_ints(W& w, const std::vector<int64_t>& v, bool delta) {
    size_t nul = 0;
    for (int64_t x : v) nul += x == NONE;
    if (nul == v.size() && !v.empty()) { w.u8(2); return; }
    if (nul) {
        w.u8(1);
        std::string bits((v.size() + 7) / 8, '\0');
        for (size_t i = 0; i < v.size(); i++)
            if (v[i] != NONE) bits[i / 8] = static_cast<char>(bits[i / 8] | (1 << (i % 8)));
        w.raw(bits.data(), bits.size());
    } else {
        w.u8(0);
    }
    int64_t prev = 0;
    for (int64_t x : v) {
        if (x == NONE) continue;
        w.sv(delta ? x - prev : x);
        prev = x;
    }
}
bool get_ints(R& r, size_t n, bool delta, std::vector<int64_t>* out) {
    out->assign(n, NONE);
    const int f = r.u8();
    if (f == 2) return r.ok;
    if (f != 0 && f != 1) return false;
    std::string bits;
    if (f == 1) {
        bits.resize((n + 7) / 8);
        if (!r.raw(bits.data(), bits.size())) return false;
    }
    int64_t prev = 0;
    for (size_t i = 0; i < n; i++) {
        if (f == 1 && !(static_cast<uint8_t>(bits[i / 8]) & (1 << (i % 8)))) continue;
        const int64_t d = r.sv();
        const int64_t x = delta ? static_cast<int64_t>(static_cast<uint64_t>(prev) + static_cast<uint64_t>(d)) : d;
        (*out)[i] = x;
        prev = x;
        if (!r.ok) return false;
    }
    return r.ok;
}
// a column of doubles, bit-exact: a bitmap of the rows whose value differs
// (bitwise) from the row before - only those are stored -, as float32 when
// every stored value is one exactly, else float64; byte planes (all first
// bytes, then all second bytes ...) - the exponent and high mantissa bytes
// repeat and deflate finds them
void put_dbls(W& w, const std::vector<double>& v) {
    std::string bits((v.size() + 7) / 8, '\0');
    std::vector<double> ch;
    for (size_t i = 0; i < v.size(); i++)
        if (i == 0 || std::memcmp(&v[i], &v[i - 1], sizeof(double)) != 0) {
            bits[i / 8] = static_cast<char>(bits[i / 8] | (1 << (i % 8)));
            ch.push_back(v[i]);
        }
    w.raw(bits.data(), bits.size());
    bool f32 = true;
    for (double x : ch) {
        const float f = static_cast<float>(x);
        const double back = static_cast<double>(f);
        if (std::memcmp(&back, &x, sizeof(double)) != 0) { f32 = false; break; }
    }
    w.u8(f32 ? 4 : 8);
    const size_t wd = f32 ? 4 : 8;
    std::string pl(ch.size() * wd, '\0');
    for (size_t i = 0; i < ch.size(); i++) {
        uint8_t b[8];
        if (f32) {
            const float f = static_cast<float>(ch[i]);
            std::memcpy(b, &f, 4);
        } else {
            std::memcpy(b, &ch[i], 8);
        }
        for (size_t k = 0; k < wd; k++) pl[k * ch.size() + i] = static_cast<char>(b[k]);   // (little endian on every target)
    }
    w.raw(pl.data(), pl.size());
}
bool get_dbls(R& r, size_t n, std::vector<double>* out) {
    std::string bits((n + 7) / 8, '\0');
    if (!r.raw(bits.data(), bits.size())) return false;
    size_t m = 0;
    for (size_t i = 0; i < n; i++) m += (static_cast<uint8_t>(bits[i / 8]) >> (i % 8)) & 1;
    if (n && !(static_cast<uint8_t>(bits[0]) & 1)) return false;   // the first row is always stored
    const int wd = r.u8();
    if (wd != 4 && wd != 8) return false;
    std::string pl(m * wd, '\0');
    if (!r.raw(pl.data(), pl.size())) return false;
    std::vector<double> ch(m);
    for (size_t i = 0; i < m; i++) {
        uint8_t b[8];
        for (int k = 0; k < wd; k++) b[k] = static_cast<uint8_t>(pl[k * m + i]);
        if (wd == 4) {
            float f;
            std::memcpy(&f, b, 4);
            ch[i] = static_cast<double>(f);
        } else {
            std::memcpy(&ch[i], b, 8);
        }
    }
    out->resize(n);
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if ((static_cast<uint8_t>(bits[i / 8]) >> (i % 8)) & 1) (*out)[i] = ch[j++];
        else (*out)[i] = (*out)[i - 1];
    }
    return true;
}
// rows x 360 u8 (lobes, spectra, histograms): a predictor, then the residuals
// (mod 256). 0 none, 1 sub (the bin to the left: the curves are smooth), 2 up
// (the same bin of the row before: a steady signal), 3 sub of the row minus
// sub of the row before. The encoder keeps the one deflate packs smallest
// (each tried alone at level 6 - cheap; the block is deflated once more at 9)
enum Pred { P_NONE = 0, P_SUB = 1, P_UP = 2, P_SUBUP = 3 };
std::string residuals(const std::vector<const uint8_t*>& m, int pred) {
    const size_t n = m.size();
    std::string out(n * NB, '\0');
    for (size_t r = 0; r < n; r++) {
        const uint8_t* a = m[r];
        const uint8_t* u = r ? m[r - 1] : nullptr;
        for (int k = 0; k < NB; k++) {
            int p = 0;
            if (pred == P_SUB) p = k ? a[k - 1] : 0;
            else if (pred == P_UP) p = u ? u[k] : 0;
            else if (pred == P_SUBUP) p = (k ? a[k - 1] : 0) + (u ? u[k] - (k ? u[k - 1] : 0) : 0);
            out[r * NB + k] = static_cast<char>(static_cast<uint8_t>(a[k] - p));
        }
    }
    return out;
}
size_t deflated_size(const std::string& s, int level) {
    uLongf len = compressBound(static_cast<uLong>(s.size()));
    std::string out(len, '\0');
    if (compress2(reinterpret_cast<Bytef*>(out.data()), &len, reinterpret_cast<const Bytef*>(s.data()), static_cast<uLong>(s.size()), level) != Z_OK)
        return s.size();
    return len;
}
void put_matrix(W& w, const std::vector<const uint8_t*>& m) {
    // the predictor: tried on a sample of the rows (up to 128, spread over the
    // block) at deflate's fastest level - a full trial of every predictor cost
    // 4 deflates of the whole matrix (~170 us a row of noise on x86)
    int best = P_SUB;
    if (m.size() > 1) {
        std::vector<const uint8_t*> smp;
        const size_t step = std::max<size_t>(1, m.size() / 64);
        for (size_t i = 0; i + 1 < m.size() && smp.size() < 128; i += step) {
            smp.push_back(m[i]);
            smp.push_back(m[i + 1]);   // (pairs: the row before is what "up" predicts from)
        }
        size_t bsz = SIZE_MAX;
        for (int p : {P_SUB, P_NONE, P_UP, P_SUBUP}) {
            const size_t sz = deflated_size(residuals(smp, p), 1);
            if (sz < bsz) {
                bsz = sz;
                best = p;
            }
        }
    }
    const std::string res = residuals(m, best);
    w.u8(best);
    w.raw(res.data(), res.size());
}
bool skip_matrix(R& r, size_t n) {
    const int pred = r.u8();
    if (!r.ok || pred < 0 || pred > 3 || static_cast<size_t>(r.e - r.p) / NB < n) return false;
    r.p += n * NB;
    return true;
}
bool get_matrix(R& r, size_t n, std::vector<std::vector<uint8_t>*> out) {
    const int pred = r.u8();
    if (!r.ok || pred < 0 || pred > 3) return false;
    std::vector<uint8_t> row(NB);
    const std::vector<uint8_t>* up = nullptr;
    for (size_t i = 0; i < n; i++) {
        if (!r.raw(row.data(), NB)) return false;
        std::vector<uint8_t>& a = *out[i];
        a.resize(NB);
        for (int k = 0; k < NB; k++) {
            int p = 0;
            if (pred == P_SUB) p = k ? a[k - 1] : 0;
            else if (pred == P_UP) p = up ? (*up)[k] : 0;
            else if (pred == P_SUBUP) p = (k ? a[k - 1] : 0) + (up ? (*up)[k] - (k ? (*up)[k - 1] : 0) : 0);
            a[k] = static_cast<uint8_t>(row[k] + p);
        }
        up = &a;
    }
    return true;
}

// the block: a header (table, version, rows), the columns, deflated (ZLEVEL;
// BH_ZLEVEL overrides it for the measurements)
constexpr int ZLEVEL = 6;   // (9: ~7 % smaller, 13x the CPU on real spectra - measured: bearing-history.md, the study)
std::string seal(int tbl, size_t n, W& body) {
    W h;
    h.u8(tbl);
    h.u8(CODEC);
    h.uv(n);
    h.uv(body.b.size());
    uLongf len = compressBound(static_cast<uLong>(body.b.size()));
    std::string z(len, '\0');
    static const int lvl = [] { const char* e = std::getenv("BH_ZLEVEL"); return e ? std::atoi(e) : ZLEVEL; }();
    if (compress2(reinterpret_cast<Bytef*>(z.data()), &len, reinterpret_cast<const Bytef*>(body.b.data()), static_cast<uLong>(body.b.size()), lvl) != Z_OK)
        return {};
    z.resize(len);
    return h.b + z;
}
// -> the inflated columns + the row count; false: damaged / another table
bool unseal(const void* data, size_t len, int tbl, std::string* body, size_t* n) {
    R h{static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + len};
    if (h.u8() != tbl || h.u8() != CODEC) return false;
    const uint64_t rows = h.uv(), blen = h.uv();
    // everything sized from the block is checked before anything is allocated
    // (a damaged or made-up file): the rows a writer puts into a block at most,
    // what a row's columns take at most, what deflate can expand to (~1032:1)
    const uint64_t per_row = tbl == T_MINS ? 2000 : 700;
    if (!h.ok || rows > static_cast<uint64_t>(BLOCK_ROWS_MAX) || blen > rows * per_row + 64 || blen > static_cast<uint64_t>(h.e - h.p) * 1040 + 64) return false;
    body->assign(blen, '\0');
    uLongf out = static_cast<uLongf>(blen);
    if (uncompress(reinterpret_cast<Bytef*>(body->data()), &out, h.p, static_cast<uLong>(h.e - h.p)) != Z_OK || out != blen) return false;
    *n = static_cast<size_t>(rows);
    return true;
}

template <typename T, typename F> std::vector<int64_t> col(const std::vector<T>& rows, F f) {
    std::vector<int64_t> v;
    v.reserve(rows.size());
    for (const auto& r : rows) v.push_back(static_cast<int64_t>(f(r)));
    return v;
}
int to_int(int64_t v) { return v == NONE ? NONE : static_cast<int>(v); }

}  // namespace

// ============================================================================
// The block codec
// ============================================================================
std::string encode_secs(const std::vector<SecRow>& rows) {
    W w;
    const size_t n = rows.size();
    put_ints(w, col(rows, [](const SecRow& r) { return r.t; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.nf; }), false);
    put_ints(w, col(rows, [](const SecRow& r) { return r.snr; }), false);
    put_ints(w, col(rows, [](const SecRow& r) { return r.sq; }), false);
    put_ints(w, col(rows, [](const SecRow& r) { return r.conf; }), false);
    put_ints(w, col(rows, [](const SecRow& r) { return r.pk; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.flags; }), false);
    put_ints(w, col(rows, [](const SecRow& r) { return r.lat; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.lon; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.hdg; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.spd; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.sig; }), false);
    put_ints(w, col(rows, [](const SecRow& r) { return r.hg; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.hc; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.hf; }), true);
    put_ints(w, col(rows, [](const SecRow& r) { return r.hb; }), false);
    // the lobes of the rows with one (nf > 0 and 360 bytes)
    std::vector<const uint8_t*> m;
    for (const auto& r : rows)
        if (r.lobe.size() == static_cast<size_t>(NB)) m.push_back(r.lobe.data());
    std::string bits((n + 7) / 8, '\0');
    for (size_t i = 0; i < n; i++)
        if (rows[i].lobe.size() == static_cast<size_t>(NB)) bits[i / 8] = static_cast<char>(bits[i / 8] | (1 << (i % 8)));
    w.raw(bits.data(), bits.size());
    put_matrix(w, m);
    return seal(T_SECS, n, w);
}

namespace {
bool decode_secs_(const void* data, size_t len, int64_t track, std::vector<SecRow>* out, bool lobes = true) {
    std::string body;
    size_t n = 0;
    if (!unseal(data, len, T_SECS, &body, &n)) return false;
    R r{reinterpret_cast<const uint8_t*>(body.data()), reinterpret_cast<const uint8_t*>(body.data()) + body.size()};
    std::vector<int64_t> c[16];
    const bool delta[16] = {true, false, false, false, false, true, false, true, true, true, true, false, true, true, true, false};
    for (int i = 0; i < 16; i++)
        if (!get_ints(r, n, delta[i], &c[i])) return false;
    std::string bits((n + 7) / 8, '\0');
    if (!r.raw(bits.data(), bits.size())) return false;
    const size_t base = out->size();
    out->resize(base + n);
    std::vector<std::vector<uint8_t>*> m;
    for (size_t i = 0; i < n; i++) {
        SecRow& s = (*out)[base + i];
        s.t = c[0][i];
        s.track = track;
        s.nf = to_int(c[1][i]);
        s.snr = to_int(c[2][i]);
        s.sq = to_int(c[3][i]);
        s.conf = to_int(c[4][i]);
        s.pk = to_int(c[5][i]);
        s.flags = to_int(c[6][i]);
        s.lat = c[7][i];
        s.lon = c[8][i];
        s.hdg = to_int(c[9][i]);
        s.spd = to_int(c[10][i]);
        s.sig = to_int(c[11][i]);
        s.hg = to_int(c[12][i]);
        s.hc = to_int(c[13][i]);
        s.hf = to_int(c[14][i]);
        s.hb = to_int(c[15][i]);
        s.arch = true;
        if (s.t == NONE || s.nf == NONE) return false;
        if ((static_cast<uint8_t>(bits[i / 8]) >> (i % 8)) & 1) m.push_back(&s.lobe);
    }
    if (!lobes) {
        // (the lobes not decoded - checked as get_matrix checks them: the predictor, then exactly their bytes)
        const int pred = r.u8();
        return r.ok && pred >= 0 && pred <= 3 && static_cast<size_t>(r.e - r.p) == m.size() * static_cast<size_t>(NB);
    }
    return get_matrix(r, m.size(), m) && r.p == r.e;
}
}  // namespace
bool decode_secs(const void* data, size_t len, int64_t track, std::vector<SecRow>* out) {
    const size_t n0 = out->size();
    if (decode_secs_(data, len, track, out)) return true;
    out->resize(n0);   // (no row of a damaged block)
    return false;
}
bool decode_secs_head(const void* data, size_t len, int64_t track, std::vector<SecRow>* out) {
    const size_t n0 = out->size();
    if (decode_secs_(data, len, track, out, false)) return true;
    out->resize(n0);
    return false;
}

std::string encode_recs(const std::vector<RecRow>& rows) {
    W w;
    put_ints(w, col(rows, [](const RecRow& r) { return r.t; }), true);
    put_ints(w, col(rows, [](const RecRow& r) { return r.vfo; }), true);
    put_ints(w, col(rows, [](const RecRow& r) { return r.dt; }), false);
    put_ints(w, col(rows, [](const RecRow& r) { return r.freq; }), true);
    put_ints(w, col(rows, [](const RecRow& r) { return r.ant; }), true);
    put_ints(w, col(rows, [](const RecRow& r) { return r.sid; }), true);
    put_ints(w, col(rows, [](const RecRow& r) { return r.hs; }), true);
    std::vector<double> d;
    for (double RecRow::*f : {&RecRow::brg, &RecRow::conf, &RecRow::pw, &RecRow::lp, &RecRow::lat, &RecRow::lon, &RecRow::hdg, &RecRow::smax}) {
        d.clear();
        for (const auto& r : rows) d.push_back(r.*f);
        put_dbls(w, d);
    }
    std::vector<const uint8_t*> m;
    for (const auto& r : rows) m.push_back(r.spec.data());
    put_matrix(w, m);
    return seal(T_RECS, rows.size(), w);
}

namespace {
bool decode_recs_(const void* data, size_t len, int64_t track, std::vector<RecRow>* out) {
    std::string body;
    size_t n = 0;
    if (!unseal(data, len, T_RECS, &body, &n)) return false;
    R r{reinterpret_cast<const uint8_t*>(body.data()), reinterpret_cast<const uint8_t*>(body.data()) + body.size()};
    std::vector<int64_t> c[7];
    const bool delta[7] = {true, true, false, true, true, true, true};
    for (int i = 0; i < 7; i++)
        if (!get_ints(r, n, delta[i], &c[i])) return false;
    std::vector<double> d[8];
    for (int i = 0; i < 8; i++)
        if (!get_dbls(r, n, &d[i])) return false;
    const size_t base = out->size();
    out->resize(base + n);
    std::vector<std::vector<uint8_t>*> m;
    for (size_t i = 0; i < n; i++) {
        RecRow& x = (*out)[base + i];
        for (int k = 0; k < 7; k++)
            if (c[k][i] == NONE) return false;
        x.t = c[0][i];
        x.track = track;
        x.vfo = static_cast<int>(c[1][i]);
        x.dt = c[2][i];
        x.freq = c[3][i];
        x.ant = static_cast<int>(c[4][i]);
        x.sid = c[5][i];
        x.hs = static_cast<int>(c[6][i]);
        x.brg = d[0][i];
        x.conf = d[1][i];
        x.pw = d[2][i];
        x.lp = d[3][i];
        x.lat = d[4][i];
        x.lon = d[5][i];
        x.hdg = d[6][i];
        x.smax = d[7][i];
        x.arch = true;
        m.push_back(&x.spec);
    }
    return get_matrix(r, n, m) && r.p == r.e;
}
}  // namespace
bool decode_recs(const void* data, size_t len, int64_t track, std::vector<RecRow>* out) {
    const size_t n0 = out->size();
    if (decode_recs_(data, len, track, out)) return true;
    out->resize(n0);
    return false;
}

// codec 2 (the minutes): the columns and the five histograms each deflated on
// their own - a reader asks for one frame and inflates that one (the full
// zoom-out reads every minute of a track: ~5x less to inflate). The block: u8
// table, u8 codec 2, uv rows, uv parts (6), then per part uv raw length, uv
// deflated length, the deflated bytes; part 0 = the integer columns + the five
// presence bitmaps, parts 1-5 = the matrices (hist, hraw, hgps, hcmp, hfix)
std::string encode_mins(const std::vector<MinRow>& rows) {
    W w;
    const size_t n = rows.size();
    std::vector<W> mats(5);
    put_ints(w, col(rows, [](const MinRow& r) { return r.t; }), true);
    put_ints(w, col(rows, [](const MinRow& r) { return r.nsec; }), false);
    put_ints(w, col(rows, [](const MinRow& r) { return r.non; }), false);
    put_ints(w, col(rows, [](const MinRow& r) { return r.nfr; }), false);
    put_ints(w, col(rows, [](const MinRow& r) { return r.snr; }), false);
    put_ints(w, col(rows, [](const MinRow& r) { return r.ngps; }), false);
    put_ints(w, col(rows, [](const MinRow& r) { return r.ncmp; }), false);
    put_ints(w, col(rows, [](const MinRow& r) { return r.nfix; }), false);
    int fi = 0;
    for (std::vector<uint8_t> MinRow::*f : {&MinRow::hist, &MinRow::hraw, &MinRow::hgps, &MinRow::hcmp, &MinRow::hfix}) {
        std::string bits((n + 7) / 8, '\0');
        std::vector<const uint8_t*> m;
        for (size_t i = 0; i < n; i++)
            if ((rows[i].*f).size() == static_cast<size_t>(NB)) {
                bits[i / 8] = static_cast<char>(bits[i / 8] | (1 << (i % 8)));
                m.push_back((rows[i].*f).data());
            }
        w.raw(bits.data(), bits.size());
        put_matrix(mats[static_cast<size_t>(fi++)], m);
    }
    static const int lvl = [] { const char* e = std::getenv("BH_ZLEVEL"); return e ? std::atoi(e) : ZLEVEL; }();
    W out;
    out.u8(T_MINS);
    out.u8(CODEC_MINS);
    out.uv(n);
    out.uv(6);
    for (const W* p : {&w, &mats[0], &mats[1], &mats[2], &mats[3], &mats[4]}) {
        uLongf len = compressBound(static_cast<uLong>(p->b.size()));
        std::string z(len, '\0');
        if (compress2(reinterpret_cast<Bytef*>(z.data()), &len, reinterpret_cast<const Bytef*>(p->b.data()), static_cast<uLong>(p->b.size()), lvl) != Z_OK) return {};
        z.resize(len);
        out.uv(p->b.size());
        out.uv(z.size());
        out.raw(z.data(), z.size());
    }
    return out.b;
}

namespace {
// a part of a codec-2 block: its sizes checked before anything is allocated
bool part(R& h, uint64_t max_raw, bool want, std::string* body) {
    const uint64_t raw = h.uv(), zl = h.uv();
    if (!h.ok || raw > max_raw || zl > static_cast<uint64_t>(h.e - h.p) || raw > zl * 1040 + 64) return false;
    if (want) {
        body->assign(raw, '\0');
        uLongf o = static_cast<uLongf>(raw);
        if (uncompress(reinterpret_cast<Bytef*>(body->data()), &o, h.p, static_cast<uLong>(zl)) != Z_OK || o != raw) return false;
    }
    h.p += zl;
    return true;
}
bool decode_mins2(const void* data, size_t len, int64_t track, std::vector<MinRow>* out, unsigned frames) {
    R h{static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + len};
    if (h.u8() != T_MINS || h.u8() != CODEC_MINS) return false;
    const uint64_t n = h.uv(), parts = h.uv();
    if (!h.ok || n > static_cast<uint64_t>(BLOCK_ROWS_MAX) || parts != 6) return false;
    std::string body;
    if (!part(h, n * 100 + 5 * ((n + 7) / 8) + 64, true, &body)) return false;
    R r{reinterpret_cast<const uint8_t*>(body.data()), reinterpret_cast<const uint8_t*>(body.data()) + body.size()};
    std::vector<int64_t> c[8];
    for (int i = 0; i < 8; i++)
        if (!get_ints(r, n, i == 0, &c[i])) return false;
    const size_t base = out->size();
    out->resize(base + n);
    for (size_t i = 0; i < n; i++) {
        MinRow& x = (*out)[base + i];
        if (c[0][i] == NONE) return false;
        x.t = c[0][i];
        x.track = track;
        x.nsec = c[1][i] == NONE ? 0 : to_int(c[1][i]);
        x.non = c[2][i] == NONE ? 0 : to_int(c[2][i]);
        x.nfr = c[3][i] == NONE ? 0 : to_int(c[3][i]);
        x.snr = to_int(c[4][i]);
        x.ngps = to_int(c[5][i]);
        x.ncmp = to_int(c[6][i]);
        x.nfix = to_int(c[7][i]);
        x.arch = true;
    }
    std::vector<std::string> bits(5, std::string((n + 7) / 8, '\0'));
    for (auto& b : bits)
        if (!r.raw(b.data(), b.size())) return false;
    if (r.p != r.e) return false;
    unsigned bit = 1;
    int fi = 0;
    for (std::vector<uint8_t> MinRow::*f : {&MinRow::hist, &MinRow::hraw, &MinRow::hgps, &MinRow::hcmp, &MinRow::hfix}) {
        const std::string& bm = bits[static_cast<size_t>(fi++)];
        std::vector<std::vector<uint8_t>*> m;
        for (size_t i = 0; i < n; i++)
            if ((static_cast<uint8_t>(bm[i / 8]) >> (i % 8)) & 1) m.push_back(&((*out)[base + i].*f));
        const bool want = (frames & bit) != 0;
        std::string mb;
        if (!part(h, m.size() * NB + 1, want, &mb)) return false;
        if (want) {
            R rm{reinterpret_cast<const uint8_t*>(mb.data()), reinterpret_cast<const uint8_t*>(mb.data()) + mb.size()};
            if (!get_matrix(rm, m.size(), m) || rm.p != rm.e) return false;
        }
        bit <<= 1;
    }
    return h.p == h.e;
}
bool decode_mins_cols_(const void* data, size_t len, int64_t track, std::vector<MinRow>* out) {
    R h{static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + len};
    if (h.u8() != T_MINS || h.u8() != CODEC_MINS) return false;
    const uint64_t n = h.uv(), parts = h.uv();
    if (!h.ok || n > static_cast<uint64_t>(BLOCK_ROWS_MAX) || parts != 6) return false;
    std::string body;
    if (!part(h, n * 100 + 5 * ((n + 7) / 8) + 64, true, &body)) return false;
    R r{reinterpret_cast<const uint8_t*>(body.data()), reinterpret_cast<const uint8_t*>(body.data()) + body.size()};
    std::vector<int64_t> c[8];
    for (int i = 0; i < 8; i++)
        if (!get_ints(r, n, i == 0, &c[i])) return false;
    if (static_cast<uint64_t>(r.e - r.p) != 5 * ((n + 7) / 8)) return false;   // (the five presence bitmaps end the part)
    const size_t base = out->size();
    out->resize(base + n);
    for (size_t i = 0; i < n; i++) {
        MinRow& x = (*out)[base + i];
        if (c[0][i] == NONE) return false;
        x.t = c[0][i];
        x.track = track;
        x.nsec = c[1][i] == NONE ? 0 : to_int(c[1][i]);
        x.non = c[2][i] == NONE ? 0 : to_int(c[2][i]);
        x.nfr = c[3][i] == NONE ? 0 : to_int(c[3][i]);
        x.snr = to_int(c[4][i]);
        x.ngps = to_int(c[5][i]);
        x.ncmp = to_int(c[6][i]);
        x.nfix = to_int(c[7][i]);
        x.arch = true;
    }
    return true;
}
bool decode_mins_(const void* data, size_t len, int64_t track, std::vector<MinRow>* out, unsigned frames) {
    if (len >= 2 && static_cast<const uint8_t*>(data)[1] == CODEC_MINS) return decode_mins2(data, len, track, out, frames);
    std::string body;
    size_t n = 0;
    if (!unseal(data, len, T_MINS, &body, &n)) return false;
    R r{reinterpret_cast<const uint8_t*>(body.data()), reinterpret_cast<const uint8_t*>(body.data()) + body.size()};
    std::vector<int64_t> c[8];
    for (int i = 0; i < 8; i++)
        if (!get_ints(r, n, i == 0, &c[i])) return false;
    const size_t base = out->size();
    out->resize(base + n);
    for (size_t i = 0; i < n; i++) {
        MinRow& x = (*out)[base + i];
        if (c[0][i] == NONE) return false;
        x.t = c[0][i];
        x.track = track;
        x.nsec = c[1][i] == NONE ? 0 : to_int(c[1][i]);
        x.non = c[2][i] == NONE ? 0 : to_int(c[2][i]);
        x.nfr = c[3][i] == NONE ? 0 : to_int(c[3][i]);
        x.snr = to_int(c[4][i]);
        x.ngps = to_int(c[5][i]);
        x.ncmp = to_int(c[6][i]);
        x.nfix = to_int(c[7][i]);
        x.arch = true;
    }
    unsigned bit = 1;
    for (std::vector<uint8_t> MinRow::*f : {&MinRow::hist, &MinRow::hraw, &MinRow::hgps, &MinRow::hcmp, &MinRow::hfix}) {
        std::string bits((n + 7) / 8, '\0');
        if (!r.raw(bits.data(), bits.size())) return false;
        std::vector<std::vector<uint8_t>*> m;
        for (size_t i = 0; i < n; i++)
            if ((static_cast<uint8_t>(bits[i / 8]) >> (i % 8)) & 1) m.push_back(&((*out)[base + i].*f));
        // a frame not asked for: skipped (its 360 bytes a row are not rebuilt)
        if (!((frames & bit) ? get_matrix(r, m.size(), m) : skip_matrix(r, m.size()))) return false;
        bit <<= 1;
    }
    return r.p == r.e;
}
}  // namespace
bool decode_mins(const void* data, size_t len, int64_t track, std::vector<MinRow>* out, unsigned frames) {
    const size_t n0 = out->size();
    if (decode_mins_(data, len, track, out, frames)) return true;
    out->resize(n0);
    return false;
}
bool decode_mins_cols(const void* data, size_t len, int64_t track, std::vector<MinRow>* out) {
    const size_t n0 = out->size();
    if (decode_mins_cols_(data, len, track, out)) return true;
    out->resize(n0);
    return false;
}

// ============================================================================
// Files
// ============================================================================
std::string day_of(int64_t s) {
    std::time_t t = static_cast<std::time_t>(s);
    std::tm tmv{};
    if (!gmtime_r(&t, &tmv)) return "0000-00-00";
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%d", &tmv);
    return b;
}

std::string dir_path() {
    std::error_code ec;
    std::filesystem::path d = std::filesystem::current_path(ec) / DIR;
    std::filesystem::create_directories(d, ec);
    return d.string();
}

std::string valid_name(const std::string& name) {
    if (name.empty() || name.size() > 64) return "";
    for (unsigned char c : name)
        if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) return "";
    if (name[0] == '.' || name.find("..") != std::string::npos) return "";
    if (name.size() <= std::strlen(EXT) || name.compare(name.size() - std::strlen(EXT), std::strlen(EXT), EXT) != 0) return "";
    return name;
}

namespace {
// writers and copies of one file exclude each other (wc_mu): by name
std::mutex wc_mu;
std::condition_variable wc_cv;
std::atomic<uint64_t> wc_gen{0};   // copies_cancel(): every copy begun before stops
std::map<std::string, int> wc_writing, wc_copying;
std::set<std::string> wc_cancel;
bool write_begin(const std::string& name, bool wait) {
    std::unique_lock<std::mutex> lk(wc_mu);
    if (wc_copying[name] > 0) {
        if (!wait) return false;
        wc_cancel.insert(name);   // (a copy stops within one step and is answered "try again")
        wc_cv.wait(lk, [&] { return wc_copying[name] == 0; });
        wc_cancel.erase(name);
    }
    wc_writing[name]++;
    return true;
}
void write_end(const std::string& name) {
    std::lock_guard<std::mutex> lk(wc_mu);
    if (--wc_writing[name] <= 0) wc_writing.erase(name);
    wc_cv.notify_all();
}
}  // namespace

File::~File() { close(); }

void File::close() {
    if (db_) {
        if (in_tx_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close_v2(db_);
    }
    db_ = nullptr;
    id_lb_ = -1;
    in_tx_ = false;
    if (!wname_.empty()) {
        write_end(wname_);
        wname_.clear();
    }
}

bool copying(const std::string& name) {
    std::lock_guard<std::mutex> lk(wc_mu);
    const auto it = wc_copying.find(name);   // (a writer's check leaves an entry of 0)
    return it != wc_copying.end() && it->second > 0;
}
void copies_cancel() {
    {
        std::lock_guard<std::mutex> lk(wc_mu);
        wc_gen++;
    }
    wc_cv.notify_all();
}
bool copy_archive(const std::string& path, const std::string& dst, std::string* err, bool* cancelled) {
    *cancelled = false;
    const std::string nm = std::filesystem::path(path).filename().string();
    const uint64_t gen = wc_gen.load();
    {
        std::unique_lock<std::mutex> lk(wc_mu);
        // (a writer's step: an append, a repair - or the receiver stopping, the disk rule taking the copies back)
        wc_cv.wait(lk, [&] { return wc_writing.count(nm) == 0 || wc_gen.load() != gen; });
        if (wc_gen.load() != gen) {
            *cancelled = true;
            return false;
        }
        wc_copying[nm]++;
    }
    auto end = [&] {
        std::lock_guard<std::mutex> lk(wc_mu);
        if (--wc_copying[nm] <= 0) wc_copying.erase(nm);
        wc_cv.notify_all();
    };
    sqlite3* src = nullptr;
    sqlite3* out = nullptr;
    bool ok = sqlite3_open_v2(path.c_str(), &src, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
              sqlite3_open_v2(dst.c_str(), &out, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_busy_timeout(src, 2000);
        sqlite3_backup* b = sqlite3_backup_init(out, "main", src, "main");
        if (!b) {
            ok = false;
            if (err) *err = sqlite3_errmsg(out);
        } else {
            int rc = SQLITE_OK;
            while (rc == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
                {
                    std::lock_guard<std::mutex> lk(wc_mu);
                    if (wc_cancel.count(nm) || wc_gen.load() != gen) {   // (a writer; the receiver stopping, the disk rule)
                        *cancelled = true;
                        break;
                    }
                }
                rc = sqlite3_backup_step(b, 256);   // (1 MB a step: a writer waits at most one)
                if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            sqlite3_backup_finish(b);
            if (*cancelled) ok = false;
            else if (rc != SQLITE_DONE) {
                ok = false;
                if (err) *err = sqlite3_errstr(rc);
            }
        }
    } else if (err) {
        *err = src ? sqlite3_errmsg(src) : "cannot open";
    }
    if (out) sqlite3_close(out);
    if (src) sqlite3_close(src);
    end();
    if (!ok) {
        std::error_code ec;
        std::filesystem::remove(dst, ec);
        std::filesystem::remove(dst + "-journal", ec);
    }
    return ok;
}

namespace {
bool exec(sqlite3* db, const char* sql, std::string* err) {
    char* e = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &e) == SQLITE_OK) return true;
    if (err) *err = e ? e : sqlite3_errmsg(db);
    sqlite3_free(e);
    return false;
}
}  // namespace

bool File::open(const std::string& path, bool ro, std::string* err, bool wait_copies) {
    close();
    path_ = path;
    rc_ = 0;
    if (!ro) {
        const std::string nm = std::filesystem::path(path).filename().string();
        if (!write_begin(nm, wait_copies)) {
            if (err) *err = "busy: a download is copying it";
            rc_ = SQLITE_BUSY;
            return false;
        }
        wname_ = nm;
    }
    if (sqlite3_open_v2(path.c_str(), &db_, ro ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        rc_ = db_ ? sqlite3_extended_errcode(db_) : SQLITE_CANTOPEN;
        if (err) *err = db_ ? sqlite3_errmsg(db_) : "cannot open";
        close();
        return false;
    }
    sqlite3_busy_timeout(db_, 5000);
    // a writer keeps its transaction in memory (cache_spill off): a spill takes the
    // file's exclusive lock until the commit, and the readers - the graph's
    // questions, exports - would wait out the whole append instead of its commit.
    // An append is one rotation step: at most ~UNIT_MAX of the store, a third
    // of it compressed
    if (!ro && !exec(db_, "PRAGMA synchronous=FULL; PRAGMA cache_spill=OFF;", err)) {
        rc_ = sqlite3_extended_errcode(db_);
        close();
        return false;
    }
    // the format and version (a read that fails says so: "cannot read: ..." - not "not a bearing
    // archive", which would be taken for a file of another kind for good)
    std::string fmt, ver;
    {
        sqlite3_stmt* q = nullptr;
        int rc = SQLITE_ERROR;
        if (sqlite3_prepare_v2(db_, "SELECT key, value FROM meta WHERE key IN ('format', 'version')", -1, &q, nullptr) == SQLITE_OK)
            while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
                const std::string k = reinterpret_cast<const char*>(sqlite3_column_text(q, 0));
                const char* v = reinterpret_cast<const char*>(sqlite3_column_text(q, 1));
                (k == "format" ? fmt : ver) = v ? v : "";
            }
        if (rc != SQLITE_DONE) {
            const int xc = sqlite3_extended_errcode(db_);
            rc_ = xc;
            if (err) *err = std::string("cannot read: ") + sqlite3_errmsg(db_);
            if (q) sqlite3_finalize(q);
            close();
            // a hot journal (a write that failed and could not roll back - an I/O error): a read-only
            // connection can't roll it back, every reader would fail until a writer came. The rollback
            // is SQLite's own, under its locks: opened for writing once, it is done, then read-only again
            if (ro && xc == SQLITE_READONLY_ROLLBACK) {
                File w;
                if (w.open(path, false, nullptr)) {
                    w.close();
                    return open(path, true, err);
                }
            }
            return false;
        }
        if (q) sqlite3_finalize(q);
    }
    if (fmt != "kraken_doa bearing archive") {
        if (err) *err = "not a bearing archive";
        rc_ = RC_FORMAT;
        close();
        return false;
    }
    if (std::atoi(ver.c_str()) != 1) {
        if (err) *err = "archive version " + ver + " (this program reads 1)";
        rc_ = std::atoi(ver.c_str()) > 1 ? RC_NEWER : RC_FORMAT;
        close();
        return false;
    }
    return true;
}

bool File::create(const std::string& path, const std::string& store, int64_t seq, const std::string& day, std::string* err,
                  const std::vector<std::pair<std::string, std::string>>& extra) {
    close();
    const std::string tmp = path + ".tmp";
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    std::filesystem::remove(tmp + "-journal", ec);
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(tmp.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        if (err) *err = db ? sqlite3_errmsg(db) : "cannot create";
        if (db) sqlite3_close(db);
        return false;
    }
    char tbuf[40];
    {
        std::time_t t = std::time(nullptr);
        std::tm tmv{};
        gmtime_r(&t, &tmv);
        std::strftime(tbuf, sizeof tbuf, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    }
    const std::string schema =
        "PRAGMA page_size=4096; PRAGMA auto_vacuum=INCREMENTAL; PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL;"
        "BEGIN;"
        "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);"
        "CREATE TABLE tracks(id INTEGER PRIMARY KEY, freq_hz INTEGER, tid TEXT);"
        "CREATE TABLE strs(id INTEGER PRIMARY KEY, s TEXT);"
        "CREATE TABLE segs(seg INTEGER PRIMARY KEY, k0 INTEGER, k1 INTEGER, leg INTEGER, t0 INTEGER, t1 INTEGER,"
        " recs INTEGER, secs INTEGER, mins INTEGER, raw INTEGER, made INTEGER);"
        "CREATE TABLE blocks(id INTEGER PRIMARY KEY, seg INTEGER NOT NULL, tbl INTEGER NOT NULL, track INTEGER NOT NULL,"
        " t0 INTEGER NOT NULL, t1 INTEGER NOT NULL, n INTEGER NOT NULL, codec INTEGER NOT NULL, data BLOB NOT NULL);"
        "CREATE INDEX blocks_q ON blocks(tbl, track, t0);"
        // IDs in the history (2026-12-05): their pieces (File::add_id_block)
        "CREATE TABLE idblk(id INTEGER PRIMARY KEY, seg INTEGER NOT NULL, track INTEGER NOT NULL, t0 INTEGER NOT NULL, t1 INTEGER NOT NULL,"
        " n INTEGER NOT NULL, data BLOB NOT NULL, lb BLOB);"   // (lb: the lobe per ID, 2026-12-20 - beside data, an older program reads data alone)
        "CREATE INDEX idblk_q ON idblk(track, t0);"
        "INSERT INTO meta VALUES('format', 'kraken_doa bearing archive');"
        "INSERT INTO meta VALUES('version', '1');"
        "INSERT INTO meta VALUES('about', 'The DoA recording of a KrakenSDR receiver (kraken_doa bearing history), moved out of"
        " bearing_history.sqlite when it was full: blocks of rows of one table (1 per-second history, 2 legacy DoA rows, 3 per-minute"
        " histograms) and one track (a frequency), columnar and zlib-deflated; idblk: the IDs (talkers) heard on a track, a minute a"
        " piece. Format: kraken_doa_v2/docs/dev/bearing-history.md"
        " (Archive format); tools/bh_archive.py writes it as a legacy CSV / SQLite DoA log.');";
    sqlite3_stmt* st = nullptr;
    bool ok = exec(db, schema.c_str(), err);
    if (ok && sqlite3_prepare_v2(db, "INSERT INTO meta VALUES(?, ?)", -1, &st, nullptr) == SQLITE_OK) {
        std::vector<std::pair<std::string, std::string>> kv = {{"store", store}, {"seq", std::to_string(seq)}, {"day", day}, {"created", tbuf}};
        kv.insert(kv.end(), extra.begin(), extra.end());
        for (const auto& [k, v] : kv) {
            sqlite3_bind_text(st, 1, k.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, v.c_str(), -1, SQLITE_TRANSIENT);
            ok = ok && sqlite3_step(st) == SQLITE_DONE;
            sqlite3_reset(st);
        }
        sqlite3_finalize(st);
    } else {
        ok = false;
    }
    ok = ok && exec(db, "COMMIT;", err);
    if (sqlite3_close(db) != SQLITE_OK) ok = false;
    if (!ok) {
        if (err && err->empty()) *err = "cannot write the new archive";
        std::filesystem::remove(tmp, ec);
        return false;
    }
    crash_point("create:renamed-before");
    // (never onto an existing archive: a name the caller took for free may not be - a check that failed)
    {
        std::error_code ec2;
        const bool there = std::filesystem::exists(path, ec2);
        if (there || ec2) {
            if (err) *err = there ? "an archive of that name exists" : "cannot check the archive folder: " + ec2.message();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (fs_replace(tmp, path) != 0) {
        if (err) *err = "cannot rename the new archive";
        std::filesystem::remove(tmp, ec);
        return false;
    }
    fs_fsync_dir(std::filesystem::path(path).parent_path().string());
    return open(path, false, err);
}

std::string File::meta(const std::string& key) {
    std::string v;
    sqlite3_stmt* st = nullptr;
    if (db_ && sqlite3_prepare_v2(db_, "SELECT value FROM meta WHERE key=?", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) v = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
    }
    if (st) sqlite3_finalize(st);
    return v;
}

bool File::begin_segment(const Segment& s, int64_t* seg_id, std::string* err) {
    if (!db_ || !exec(db_, "BEGIN IMMEDIATE", err)) return false;
    in_tx_ = true;
    sqlite3_stmt* st = nullptr;
    bool ok = sqlite3_prepare_v2(db_, "INSERT INTO segs(k0, k1, leg, t0, t1, recs, secs, mins, raw, made) VALUES(?,?,?,0,0,0,0,0,0,?)", -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, s.k0);
        sqlite3_bind_int64(st, 2, s.k1);
        sqlite3_bind_int64(st, 3, s.leg);
        sqlite3_bind_int64(st, 4, static_cast<int64_t>(std::time(nullptr)));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    if (st) sqlite3_finalize(st);
    if (!ok) {
        if (err) *err = sqlite3_errmsg(db_);
        rollback();
        return false;
    }
    *seg_id = sqlite3_last_insert_rowid(db_);
    return true;
}

bool File::add_block(int64_t seg, int tbl, int64_t track, int64_t t0, int64_t t1, int64_t n, const std::string& data, std::string* err) {
    sqlite3_stmt* st = nullptr;
    bool ok = !data.empty() && sqlite3_prepare_v2(db_, "INSERT INTO blocks(seg, tbl, track, t0, t1, n, codec, data) VALUES(?,?,?,?,?,?,?,?)", -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, seg);
        sqlite3_bind_int(st, 2, tbl);
        sqlite3_bind_int64(st, 3, track);
        sqlite3_bind_int64(st, 4, t0);
        sqlite3_bind_int64(st, 5, t1);
        sqlite3_bind_int64(st, 6, n);
        sqlite3_bind_int(st, 7, static_cast<uint8_t>(data[1]));   // (the block's own: 1, or 2 for the minutes)
        sqlite3_bind_blob(st, 8, data.data(), static_cast<int>(data.size()), SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    if (st) sqlite3_finalize(st);
    if (!ok && err) *err = data.empty() ? "a block could not be compressed" : sqlite3_errmsg(db_);
    return ok;
}

bool File::add_track(int64_t id, int64_t freq_hz, const std::string& tid, std::string* err) {
    sqlite3_stmt* st = nullptr;
    bool ok = sqlite3_prepare_v2(db_, "INSERT OR REPLACE INTO tracks(id, freq_hz, tid) VALUES(?,?,?)", -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, id);
        sqlite3_bind_int64(st, 2, freq_hz);
        sqlite3_bind_text(st, 3, tid.c_str(), -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    if (st) sqlite3_finalize(st);
    if (!ok && err) *err = sqlite3_errmsg(db_);
    return ok;
}

bool File::add_str(int64_t id, const std::string& s, std::string* err) {
    sqlite3_stmt* st = nullptr;
    bool ok = sqlite3_prepare_v2(db_, "INSERT OR REPLACE INTO strs(id, s) VALUES(?,?)", -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, id);
        sqlite3_bind_text(st, 2, s.c_str(), -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    if (st) sqlite3_finalize(st);
    if (!ok && err) *err = sqlite3_errmsg(db_);
    return ok;
}

bool File::commit_segment(int64_t seg, const Segment& s, std::string* err) {
    sqlite3_stmt* st = nullptr;
    bool ok = sqlite3_prepare_v2(db_, "UPDATE segs SET t0=?, t1=?, recs=?, secs=?, mins=?, raw=? WHERE seg=?", -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, s.t0 == INT64_MAX ? 0 : s.t0);
        sqlite3_bind_int64(st, 2, s.t1 == INT64_MIN ? 0 : s.t1);
        sqlite3_bind_int64(st, 3, s.recs);
        sqlite3_bind_int64(st, 4, s.secs);
        sqlite3_bind_int64(st, 5, s.mins);
        sqlite3_bind_int64(st, 6, s.raw);
        sqlite3_bind_int64(st, 7, seg);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    if (st) sqlite3_finalize(st);
    if (!ok) {
        if (err) *err = sqlite3_errmsg(db_);
        rollback();
        return false;
    }
    crash_point("archive:commit-before");
    if (!exec(db_, "COMMIT", err)) {
        rollback();
        return false;
    }
    in_tx_ = false;
    crash_point("archive:commit-after");
    return true;
}

void File::rollback() {
    if (db_ && in_tx_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    in_tx_ = false;
    id_lb_ = -1;   // (an lb column added in it is gone again)
}

bool File::blocks(int tbl, int64_t track, int64_t lo, int64_t hi, std::vector<Block>* out) {
    sqlite3_stmt* st = nullptr;
    if (!db_ || sqlite3_prepare_v2(db_,
                                   "SELECT b.id, b.seg, b.track, b.t0, b.t1, b.n, b.codec, IFNULL(s.k1, 0), IFNULL(s.leg, 0) FROM blocks b LEFT JOIN segs s ON s.seg = b.seg"
                                   " WHERE b.tbl=?1 AND (?2 < 0 OR b.track=?2) AND b.t0 <= ?4 AND b.t1 >= ?3 ORDER BY b.t0, b.track, b.id",
                                   -1, &st, nullptr) != SQLITE_OK) {
        rc_ = db_ ? sqlite3_extended_errcode(db_) : SQLITE_CANTOPEN;
        return false;
    }
    sqlite3_bind_int(st, 1, tbl);
    sqlite3_bind_int64(st, 2, track);
    sqlite3_bind_int64(st, 3, lo);
    sqlite3_bind_int64(st, 4, hi);
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        Block b;
        b.id = sqlite3_column_int64(st, 0);
        b.seg = sqlite3_column_int64(st, 1);
        if (skip_.count(b.seg)) continue;   // (round 8, K4: another file's copy of the segment is read, or none)
        b.track = sqlite3_column_int64(st, 2);
        b.t0 = sqlite3_column_int64(st, 3);
        b.t1 = sqlite3_column_int64(st, 4);
        b.n = sqlite3_column_int64(st, 5);
        b.codec = sqlite3_column_int(st, 6);
        b.k1 = sqlite3_column_int64(st, 7);
        b.leg = sqlite3_column_int64(st, 8);
        out->push_back(b);
    }
    if (rc != SQLITE_DONE) rc_ = sqlite3_extended_errcode(db_);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
}

bool File::block_data(int64_t id, std::string* data) {
    sqlite3_stmt* st = nullptr;
    if (!db_ || sqlite3_prepare_v2(db_, "SELECT data FROM blocks WHERE id=?", -1, &st, nullptr) != SQLITE_OK) {
        rc_ = db_ ? sqlite3_extended_errcode(db_) : SQLITE_CANTOPEN;
        return false;
    }
    sqlite3_bind_int64(st, 1, id);
    bool ok = false;
    const int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const void* p = sqlite3_column_blob(st, 0);
        const int n = sqlite3_column_bytes(st, 0);
        data->assign(static_cast<const char*>(p), p ? static_cast<size_t>(n) : 0);
        ok = true;
    } else {
        rc_ = rc == SQLITE_DONE ? 0 : sqlite3_extended_errcode(db_);   // (0: the block is not there - the file changed)
    }
    sqlite3_finalize(st);
    return ok;
}

bool File::block_cols(int64_t id, std::string* data) {
    sqlite3_blob* b = nullptr;
    if (!db_ || sqlite3_blob_open(db_, "main", "blocks", "data", id, 0, &b) != SQLITE_OK) {
        rc_ = db_ ? sqlite3_extended_errcode(db_) : SQLITE_CANTOPEN;
        if (b) sqlite3_blob_close(b);
        return false;
    }
    const int total = sqlite3_blob_bytes(b);
    // the header (u8 table, u8 codec, uv rows, uv parts, uv raw, uv deflated): at most 2 + 4 x 10 bytes
    int n = std::min(total, 42);
    data->assign(static_cast<size_t>(std::max(n, 0)), '\0');
    bool ok = n > 0 && sqlite3_blob_read(b, data->data(), n, 0) == SQLITE_OK;
    if (ok) {
        R h{reinterpret_cast<const uint8_t*>(data->data()), reinterpret_cast<const uint8_t*>(data->data()) + data->size()};
        ok = h.u8() == T_MINS && h.u8() == CODEC_MINS;
        h.uv();
        h.uv();
        h.uv();
        const uint64_t zl = h.uv();
        const uint64_t off = static_cast<uint64_t>(h.p - reinterpret_cast<const uint8_t*>(data->data()));
        ok = ok && h.ok && total >= 0 && off <= static_cast<uint64_t>(total) && zl <= static_cast<uint64_t>(total) - off;
        const uint64_t end = ok ? off + zl : 0;
        if (ok && end > static_cast<uint64_t>(n)) {
            data->resize(static_cast<size_t>(end));
            ok = sqlite3_blob_read(b, data->data() + n, static_cast<int>(end) - n, n) == SQLITE_OK;
        } else if (ok) {
            data->resize(static_cast<size_t>(end));
        }
        if (!ok) rc_ = RC_DECODE;
    } else {
        rc_ = sqlite3_extended_errcode(db_);
    }
    sqlite3_blob_close(b);
    return ok;
}

bool File::has_ids() {
    if (!db_) return false;
    sqlite3_stmt* st = nullptr;
    bool have = false;
    if (sqlite3_prepare_v2(db_, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='idblk'", -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        have = true;
    if (st) sqlite3_finalize(st);
    return have;
}

bool File::add_id_block(int64_t seg, int64_t track, int64_t t0, int64_t t1, int64_t n, const std::string& data, std::string* err, const std::string& lb) {
    // (a file an older program made, or one made before: the table now - in the segment's transaction)
    if (!has_ids() && !exec(db_, "CREATE TABLE IF NOT EXISTS idblk(id INTEGER PRIMARY KEY, seg INTEGER NOT NULL, track INTEGER NOT NULL, t0 INTEGER NOT NULL,"
                                 " t1 INTEGER NOT NULL, n INTEGER NOT NULL, data BLOB NOT NULL, lb BLOB); CREATE INDEX IF NOT EXISTS idblk_q ON idblk(track, t0);",
                             err))
        return false;
    // (the lobe per ID: a file made before has no lb column - added, in the segment's transaction, when lobes come)
    if (!lb.empty() && !has_id_lobes() && !exec(db_, "ALTER TABLE idblk ADD COLUMN lb BLOB", err)) return false;
    if (!lb.empty()) id_lb_ = 1;
    sqlite3_stmt* st = nullptr;
    bool ok = !data.empty() &&
              sqlite3_prepare_v2(db_, lb.empty() ? "INSERT INTO idblk(seg, track, t0, t1, n, data) VALUES(?,?,?,?,?,?)" : "INSERT INTO idblk(seg, track, t0, t1, n, data, lb) VALUES(?,?,?,?,?,?,?)",
                                 -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, seg);
        sqlite3_bind_int64(st, 2, track);
        sqlite3_bind_int64(st, 3, t0);
        sqlite3_bind_int64(st, 4, t1);
        sqlite3_bind_int64(st, 5, n);
        sqlite3_bind_blob(st, 6, data.data(), static_cast<int>(data.size()), SQLITE_STATIC);
        // (fix round 1, F1: the lobes - MBs at many talkers - written into the row's pages, the table's last column: the
        // row made with zeros is not built in memory, so SQLite holds them once, in its pages)
        if (!lb.empty()) sqlite3_bind_zeroblob(st, 7, static_cast<int>(lb.size()));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    if (st) sqlite3_finalize(st);
    if (ok && !lb.empty()) {
        sqlite3_blob* b = nullptr;
        ok = sqlite3_blob_open(db_, "main", "idblk", "lb", sqlite3_last_insert_rowid(db_), 1, &b) == SQLITE_OK &&
             sqlite3_blob_write(b, lb.data(), static_cast<int>(lb.size()), 0) == SQLITE_OK;
        if (b && sqlite3_blob_close(b) != SQLITE_OK) ok = false;
    }
    if (!ok && err) *err = sqlite3_errmsg(db_);
    return ok;
}

bool File::id_blocks(int64_t track, int64_t lo, int64_t hi, std::vector<Block>* out) {
    if (!db_) {
        rc_ = SQLITE_CANTOPEN;
        return false;
    }
    if (!has_ids()) return true;   // (none)
    sqlite3_stmt* st = nullptr;
    // (a committed segment of the file and its track in the file: an older program's drop of either leaves the rows)
    if (sqlite3_prepare_v2(db_,
                           "SELECT b.id, b.seg, b.track, b.t0, b.t1, b.n, s.k1, s.leg, LENGTH(b.data) FROM idblk b JOIN segs s ON s.seg = b.seg"
                           " WHERE (?1 < 0 OR b.track=?1) AND b.t0 <= ?3 AND b.t1 >= ?2 AND b.track IN (SELECT id FROM tracks) ORDER BY b.t0, b.track, b.id",
                           -1, &st, nullptr) != SQLITE_OK) {
        rc_ = sqlite3_extended_errcode(db_);
        return false;
    }
    sqlite3_bind_int64(st, 1, track);
    sqlite3_bind_int64(st, 2, lo);
    sqlite3_bind_int64(st, 3, hi);
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        Block b;
        b.id = sqlite3_column_int64(st, 0);
        b.seg = sqlite3_column_int64(st, 1);
        if (skip_.count(b.seg)) continue;
        b.track = sqlite3_column_int64(st, 2);
        b.t0 = sqlite3_column_int64(st, 3);
        b.t1 = sqlite3_column_int64(st, 4);
        b.n = sqlite3_column_int64(st, 5);
        b.codec = 1;
        b.k1 = sqlite3_column_int64(st, 6);
        b.leg = sqlite3_column_int64(st, 7);
        b.bytes = sqlite3_column_int64(st, 8);
        out->push_back(b);
    }
    if (rc != SQLITE_DONE) rc_ = sqlite3_extended_errcode(db_);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
}

bool File::id_block_data(int64_t id, std::string* data) {
    sqlite3_stmt* st = nullptr;
    if (!db_ || sqlite3_prepare_v2(db_, "SELECT data FROM idblk WHERE id=?", -1, &st, nullptr) != SQLITE_OK) {
        rc_ = db_ ? sqlite3_extended_errcode(db_) : SQLITE_CANTOPEN;
        return false;
    }
    sqlite3_bind_int64(st, 1, id);
    bool ok = false;
    const int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const void* p = sqlite3_column_blob(st, 0);
        const int n = sqlite3_column_bytes(st, 0);
        data->assign(static_cast<const char*>(p), p ? static_cast<size_t>(n) : 0);
        ok = true;
    } else {
        rc_ = rc == SQLITE_DONE ? 0 : sqlite3_extended_errcode(db_);
    }
    sqlite3_finalize(st);
    return ok;
}

bool File::has_id_lobes() {
    if (id_lb_ >= 0) return id_lb_ == 1;
    if (!db_) return false;
    sqlite3_stmt* st = nullptr;
    int have = 0;
    if (sqlite3_prepare_v2(db_, "SELECT 1 FROM pragma_table_info('idblk') WHERE name='lb'", -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) have = 1;
    if (st) sqlite3_finalize(st);
    id_lb_ = have;
    return have == 1;
}

bool File::id_block_lobe(int64_t id, size_t index, std::string* out) {
    out->clear();
    if (!db_) {
        rc_ = SQLITE_CANTOPEN;
        return false;
    }
    if (!has_id_lobes()) return true;   // (a file without lobes)
    // (the column read in two steps with SQLite's incremental blob I/O: its head, then the one piece's lobes - a
    // block's other pieces are not read)
    sqlite3_stmt* q = nullptr;
    bool null = true;
    if (sqlite3_prepare_v2(db_, "SELECT lb IS NULL FROM idblk WHERE id=?", -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, id);
        if (sqlite3_step(q) == SQLITE_ROW) null = sqlite3_column_int(q, 0) != 0;
    }
    if (q) sqlite3_finalize(q);
    if (null) return true;
    sqlite3_blob* b = nullptr;
    if (sqlite3_blob_open(db_, "main", "idblk", "lb", id, 0, &b) != SQLITE_OK) {
        rc_ = sqlite3_extended_errcode(db_);
        if (b) sqlite3_blob_close(b);
        return false;
    }
    const int total = sqlite3_blob_bytes(b);
    std::string head(static_cast<size_t>(std::min<int>(total, static_cast<int>(bids::LOBES_HEAD_MAX))), '\0');
    std::vector<std::pair<size_t, size_t>> ix;
    bool ok = !head.empty() && sqlite3_blob_read(b, head.data(), static_cast<int>(head.size()), 0) == SQLITE_OK && total > 0 && bids::lobes_index(head.data(), head.size(), static_cast<size_t>(total), &ix) &&
              index < ix.size() && ix[index].first <= static_cast<size_t>(total) && ix[index].second <= static_cast<size_t>(total) - ix[index].first;
    if (ok && ix[index].second > 0) {
        out->resize(ix[index].second);
        ok = sqlite3_blob_read(b, out->data(), static_cast<int>(out->size()), static_cast<int>(ix[index].first)) == SQLITE_OK;
    }
    if (!ok) {
        out->clear();
        rc_ = RC_DECODE;
    }
    sqlite3_blob_close(b);
    return ok;
}

bool File::id_keys(int64_t seg, std::set<std::tuple<int64_t, int64_t, int64_t>>* keys) {
    keys->clear();
    if (!db_) return false;
    if (!has_ids()) return true;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT track, data FROM idblk WHERE seg=?", -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, seg);
    int rc;
    std::vector<bids::ArchPiece> v;
    bool ok = true;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const int64_t tr = sqlite3_column_int64(st, 0);
        if (!bids::dec_block(sqlite3_column_blob(st, 1), static_cast<size_t>(sqlite3_column_bytes(st, 1)), &v)) {
            ok = false;
            continue;
        }
        for (const auto& a : v) keys->insert({tr, a.t0, a.k});
    }
    sqlite3_finalize(st);
    return ok && rc == SQLITE_DONE;
}

std::map<int64_t, std::string> File::strs() {
    std::map<int64_t, std::string> m;
    sqlite3_stmt* st = nullptr;
    if (db_ && sqlite3_prepare_v2(db_, "SELECT id, s FROM strs", -1, &st, nullptr) == SQLITE_OK)
        while (sqlite3_step(st) == SQLITE_ROW)
            m[sqlite3_column_int64(st, 0)] = sqlite3_column_text(st, 1) ? reinterpret_cast<const char*>(sqlite3_column_text(st, 1)) : "";
    if (st) sqlite3_finalize(st);
    return m;
}

std::map<int64_t, std::pair<int64_t, std::string>> File::tracks() {
    std::map<int64_t, std::pair<int64_t, std::string>> m;
    sqlite3_stmt* st = nullptr;
    if (db_ && sqlite3_prepare_v2(db_, "SELECT id, freq_hz, tid FROM tracks", -1, &st, nullptr) == SQLITE_OK)
        while (sqlite3_step(st) == SQLITE_ROW)
            m[sqlite3_column_int64(st, 0)] = {sqlite3_column_int64(st, 1),
                                              sqlite3_column_text(st, 2) ? reinterpret_cast<const char*>(sqlite3_column_text(st, 2)) : ""};
    if (st) sqlite3_finalize(st);
    return m;
}

int64_t File::segments() {
    int64_t v = -1;   // (an error - a busy file, an I/O error - is not "none": a file is never deleted for it)
    sqlite3_stmt* st = nullptr;
    if (db_ && sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM segs", -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        v = sqlite3_column_int64(st, 0);
    if (st) sqlite3_finalize(st);
    return v;
}

bool File::info(FileInfo* fi) {
    if (!db_) return false;
    // (every value read, or the whole info fails: a read error - an I/O error, a lock - must not list the file
    // with seq 0 or no store; such an entry would be cached and its file read as another)
    {
        sqlite3_stmt* q = nullptr;
        int rc = SQLITE_ERROR;
        std::string seq;
        fi->day.clear();
        fi->store.clear();
        if (sqlite3_prepare_v2(db_, "SELECT key, value FROM meta WHERE key IN ('day', 'seq', 'store')", -1, &q, nullptr) == SQLITE_OK) {
            while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
                const std::string k = reinterpret_cast<const char*>(sqlite3_column_text(q, 0));
                const char* v = reinterpret_cast<const char*>(sqlite3_column_text(q, 1));
                (k == "day" ? fi->day : k == "seq" ? seq : fi->store) = v ? v : "";
            }
        }
        if (rc != SQLITE_DONE) rc_ = sqlite3_extended_errcode(db_);
        else if (seq.empty() || fi->store.empty()) rc_ = RC_FORMAT;
        if (q) sqlite3_finalize(q);
        if (rc != SQLITE_DONE || seq.empty() || fi->store.empty()) return false;
        fi->seq = std::atoll(seq.c_str());
    }
    sqlite3_stmt* st = nullptr;
    bool ok = sqlite3_prepare_v2(db_,
                                 "SELECT MIN(CASE WHEN recs + secs + mins > 0 THEN t0 END), MAX(CASE WHEN recs + secs + mins > 0 THEN t1 END), SUM(recs), SUM(secs), SUM(mins), SUM(raw),"
                                 " MAX(CASE WHEN leg = 0 THEN k1 ELSE 0 END)"   // (the span of the segments with rows: times before 1970 are negative)
                                 " FROM segs",
                                 -1, &st, nullptr) == SQLITE_OK &&
              sqlite3_step(st) == SQLITE_ROW;
    if (ok) {
        fi->t0 = sqlite3_column_int64(st, 0);
        fi->t1 = sqlite3_column_int64(st, 1);
        fi->recs = sqlite3_column_int64(st, 2);
        fi->secs = sqlite3_column_int64(st, 3);
        fi->mins = sqlite3_column_int64(st, 4);
        fi->raw = sqlite3_column_int64(st, 5);
        fi->k1 = sqlite3_column_int64(st, 6);
    } else {
        rc_ = sqlite3_extended_errcode(db_);   // (why: a missing table is damage, a lock or an I/O error passes)
    }
    if (st) sqlite3_finalize(st);
    st = nullptr;
    // (its ID pieces: how many blocks, the oldest and the newest minute - a file holding only those still holds
    // points; an ID question opens only a file whose blocks' minutes meet its span. From the blocks themselves: a
    // file of any version that has them)
    fi->idblks = 0;
    fi->id_t0 = 0;
    fi->id_t1 = 0;
    if (ok && has_ids() && sqlite3_prepare_v2(db_, "SELECT COUNT(*), IFNULL(MIN(t0), 0), IFNULL(MAX(t1), 0) FROM idblk", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            fi->idblks = sqlite3_column_int64(st, 0);
            fi->id_t0 = sqlite3_column_int64(st, 1);
            fi->id_t1 = sqlite3_column_int64(st, 2);
        } else {
            ok = false;
            rc_ = sqlite3_extended_errcode(db_);
        }
    }
    if (st) sqlite3_finalize(st);
    st = nullptr;
    // (round 8: its segments - the record's check, the readers' plan)
    fi->segs.clear();
    if (ok) {
        int rc = SQLITE_ERROR;
        if (sqlite3_prepare_v2(db_, "SELECT seg, k0, k1, leg, t0, t1, recs, secs, mins FROM segs ORDER BY seg", -1, &st, nullptr) == SQLITE_OK)
            while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
                SegInfo g;
                g.seg = sqlite3_column_int64(st, 0);
                g.k0 = sqlite3_column_int64(st, 1);
                g.k1 = sqlite3_column_int64(st, 2);
                g.leg = sqlite3_column_int64(st, 3);
                g.t0 = sqlite3_column_int64(st, 4);
                g.t1 = sqlite3_column_int64(st, 5);
                g.recs = sqlite3_column_int64(st, 6);
                g.secs = sqlite3_column_int64(st, 7);
                g.mins = sqlite3_column_int64(st, 8);
                fi->segs.push_back(g);
            }
        if (rc != SQLITE_DONE) {
            ok = false;
            rc_ = sqlite3_extended_errcode(db_);
        }
        if (st) sqlite3_finalize(st);
        st = nullptr;
    }
    fi->tracks.clear();
    const auto trk = tracks();
    if (ok && sqlite3_prepare_v2(db_, "SELECT track, tbl, SUM(n) FROM blocks WHERE tbl IN (1, 2, 3) GROUP BY track, tbl", -1, &st, nullptr) != SQLITE_OK) {
        ok = false;
        rc_ = sqlite3_extended_errcode(db_);
    } else if (ok) {
        std::map<int64_t, TrackInfo> m;
        int rc;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const int64_t id = sqlite3_column_int64(st, 0);
            TrackInfo& t = m[id];
            t.id = id;
            const int tb = sqlite3_column_int(st, 1);
            (tb == T_RECS ? t.recs : tb == T_MINS ? t.mins : t.secs) = sqlite3_column_int64(st, 2);
        }
        if (rc != SQLITE_DONE) {
            ok = false;
            rc_ = sqlite3_extended_errcode(db_);
        }
        for (auto& [id, t] : m) {
            auto it = trk.find(id);
            if (it != trk.end()) {
                t.freq_hz = it->second.first;
                t.tid = it->second.second;
            }
            fi->tracks.push_back(t);
        }
    }
    if (st) sqlite3_finalize(st);
    return ok;
}

int File::drop_uncommitted(int64_t k_done, int64_t leg_step, const std::string& keep) {
    if (!db_) return -1;
    const std::string w = "(leg = 0 AND k1 > " + std::to_string(k_done) + (keep.empty() ? std::string() : " AND NOT (" + keep + ")") + ") OR (leg > 0 AND leg > " +
                          std::to_string(leg_step) + ")";
    sqlite3_stmt* st = nullptr;
    int64_t n = -1;   // (a count that can't be read is not "none": the caller sees an error)
    if (sqlite3_prepare_v2(db_, ("SELECT COUNT(*) FROM segs WHERE " + w).c_str(), -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    }
    if (st) sqlite3_finalize(st);
    if (n < 0) return -1;
    if (!n) return 0;
    std::string err;
    const std::string ids = has_ids() ? "DELETE FROM idblk WHERE seg IN (SELECT seg FROM segs WHERE " + w + "); " : std::string();
    const bool ok = exec(db_, ("BEGIN IMMEDIATE; DELETE FROM blocks WHERE seg IN (SELECT seg FROM segs WHERE " + w + "); " + ids + "DELETE FROM segs WHERE " + w + "; COMMIT;").c_str(), &err);
    if (!ok) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return -1;
    }
    sqlite3_exec(db_, "PRAGMA incremental_vacuum;", nullptr, nullptr, nullptr);
    return static_cast<int>(n);
}

bool File::drop_tracks(const std::vector<int64_t>& trs, std::string* err) {
    if (!db_ || trs.empty()) return false;
    std::string in;
    for (int64_t t : trs) in += (in.empty() ? "" : ",") + std::to_string(t);
    int64_t n = 0;
    sqlite3_stmt* st = nullptr;
    const bool ids = has_ids();
    if (sqlite3_prepare_v2(db_, ("SELECT (SELECT COUNT(*) FROM blocks WHERE track IN (" + in + "))" + (ids ? " + (SELECT COUNT(*) FROM idblk WHERE track IN (" + in + "))" : std::string())).c_str(),
                           -1, &st, nullptr) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        n = sqlite3_column_int64(st, 0);
    if (st) sqlite3_finalize(st);
    if (!n) return false;
    // the segments' counts follow (what is left of each); the tracks' IDs go with them
    const std::string sql = "BEGIN IMMEDIATE; DELETE FROM blocks WHERE track IN (" + in + "); DELETE FROM tracks WHERE id IN (" + in + ");" +
                            (ids ? "DELETE FROM idblk WHERE track IN (" + in + ");" : std::string()) +
                            " UPDATE segs SET recs = (SELECT IFNULL(SUM(n), 0) FROM blocks b WHERE b.seg = segs.seg AND b.tbl = 2),"
                            " secs = (SELECT IFNULL(SUM(n), 0) FROM blocks b WHERE b.seg = segs.seg AND b.tbl = 1),"
                            " mins = (SELECT IFNULL(SUM(n), 0) FROM blocks b WHERE b.seg = segs.seg AND b.tbl = 3)," +
                            (ids ? std::string(" t0 = IFNULL(MIN((SELECT MIN(CASE tbl WHEN 2 THEN t0 / 1000 ELSE t0 END) FROM blocks b WHERE b.seg = segs.seg),"
                                               " (SELECT MIN(t0) FROM idblk i WHERE i.seg = segs.seg)), IFNULL((SELECT MIN(CASE tbl WHEN 2 THEN t0 / 1000 ELSE t0 END)"
                                               " FROM blocks b WHERE b.seg = segs.seg), IFNULL((SELECT MIN(t0) FROM idblk i WHERE i.seg = segs.seg), 0))),"
                                               " t1 = IFNULL(MAX((SELECT MAX(CASE tbl WHEN 2 THEN t1 / 1000 ELSE t1 END) FROM blocks b WHERE b.seg = segs.seg),"
                                               " (SELECT MAX(t1) FROM idblk i WHERE i.seg = segs.seg)), IFNULL((SELECT MAX(CASE tbl WHEN 2 THEN t1 / 1000 ELSE t1 END)"
                                               " FROM blocks b WHERE b.seg = segs.seg), IFNULL((SELECT MAX(t1) FROM idblk i WHERE i.seg = segs.seg), 0)));")
                                 : std::string(" t0 = IFNULL((SELECT MIN(CASE tbl WHEN 2 THEN t0 / 1000 ELSE t0 END) FROM blocks b WHERE b.seg = segs.seg), 0),"
                                               " t1 = IFNULL((SELECT MAX(CASE tbl WHEN 2 THEN t1 / 1000 ELSE t1 END) FROM blocks b WHERE b.seg = segs.seg), 0);")) +
                            " COMMIT;";
    if (!exec(db_, sql.c_str(), err)) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return false;
    }
    sqlite3_exec(db_, "PRAGMA incremental_vacuum;", nullptr, nullptr, nullptr);
    return true;
}

// a block of table tbl inside [lo, hi) seconds: secs / ID pieces by their seconds (a piece's minute: t1 + 59), recs by ms,
// minutes by their minute (t1 + 59)
static std::string span_inside(int64_t lo, int64_t hi) {
    const std::string l = std::to_string(lo), h = std::to_string(hi), lm = std::to_string(lo * 1000), hm = std::to_string(hi * 1000);
    return "((tbl = 1 AND t0 >= " + l + " AND t1 < " + h + ") OR (tbl = 2 AND t0 >= " + lm + " AND t1 < " + hm + ") OR (tbl = 3 AND t0 >= " + l +
           " AND t1 + 59 < " + h + "))";
}
bool File::drop_span(int64_t lo, int64_t hi, int64_t* nout, std::string* err) {
    if (nout) *nout = 0;
    if (!db_ || hi <= lo) return false;
    const bool ids = has_ids();
    const std::string in = span_inside(lo, hi);
    const std::string idin = "(t0 >= " + std::to_string(lo) + " AND t1 + 59 < " + std::to_string(hi) + ")";
    int64_t n = 0;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, ("SELECT (SELECT COUNT(*) FROM blocks WHERE " + in + ")" + (ids ? " + (SELECT COUNT(*) FROM idblk WHERE " + idin + ")" : std::string())).c_str(), -1,
                           &st, nullptr) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        n = sqlite3_column_int64(st, 0);
    if (st) sqlite3_finalize(st);
    if (!n) return false;
    // (the segments' counts and spans follow, as drop_tracks')
    const std::string sql = "BEGIN IMMEDIATE; DELETE FROM blocks WHERE " + in + ";" + (ids ? "DELETE FROM idblk WHERE " + idin + ";" : std::string()) +
                            " UPDATE segs SET recs = (SELECT IFNULL(SUM(n), 0) FROM blocks b WHERE b.seg = segs.seg AND b.tbl = 2),"
                            " secs = (SELECT IFNULL(SUM(n), 0) FROM blocks b WHERE b.seg = segs.seg AND b.tbl = 1),"
                            " mins = (SELECT IFNULL(SUM(n), 0) FROM blocks b WHERE b.seg = segs.seg AND b.tbl = 3)," +
                            (ids ? std::string(" t0 = IFNULL(MIN((SELECT MIN(CASE tbl WHEN 2 THEN t0 / 1000 ELSE t0 END) FROM blocks b WHERE b.seg = segs.seg),"
                                               " (SELECT MIN(t0) FROM idblk i WHERE i.seg = segs.seg)), IFNULL((SELECT MIN(CASE tbl WHEN 2 THEN t0 / 1000 ELSE t0 END)"
                                               " FROM blocks b WHERE b.seg = segs.seg), IFNULL((SELECT MIN(t0) FROM idblk i WHERE i.seg = segs.seg), 0))),"
                                               " t1 = IFNULL(MAX((SELECT MAX(CASE tbl WHEN 2 THEN t1 / 1000 ELSE t1 END) FROM blocks b WHERE b.seg = segs.seg),"
                                               " (SELECT MAX(t1) FROM idblk i WHERE i.seg = segs.seg)), IFNULL((SELECT MAX(CASE tbl WHEN 2 THEN t1 / 1000 ELSE t1 END)"
                                               " FROM blocks b WHERE b.seg = segs.seg), IFNULL((SELECT MAX(t1) FROM idblk i WHERE i.seg = segs.seg), 0)));")
                                 : std::string(" t0 = IFNULL((SELECT MIN(CASE tbl WHEN 2 THEN t0 / 1000 ELSE t0 END) FROM blocks b WHERE b.seg = segs.seg), 0),"
                                               " t1 = IFNULL((SELECT MAX(CASE tbl WHEN 2 THEN t1 / 1000 ELSE t1 END) FROM blocks b WHERE b.seg = segs.seg), 0);")) +
                            " COMMIT;";
    if (!exec(db_, sql.c_str(), err)) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return false;
    }
    sqlite3_exec(db_, "PRAGMA incremental_vacuum;", nullptr, nullptr, nullptr);
    if (nout) *nout = n;
    return true;
}
int64_t File::drop_check(int64_t lo, int64_t hi, std::string* err) {
    if (!db_ || hi <= lo) return 0;
    const bool ids = has_ids();
    int64_t n = -1;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, ("SELECT (SELECT COUNT(*) FROM blocks WHERE " + span_inside(lo, hi) + ")" +
                                 (ids ? " + (SELECT COUNT(*) FROM idblk WHERE t0 >= " + std::to_string(lo) + " AND t1 + 59 < " + std::to_string(hi) + ")" : std::string()))
                                    .c_str(),
                           -1, &st, nullptr) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        n = sqlite3_column_int64(st, 0);
    if (st) sqlite3_finalize(st);
    if (n < 0) {
        if (err) *err = std::string("cannot read: ") + sqlite3_errmsg(db_);
        return -1;
    }
    if (!n) return 0;
    // (a file the process may not write opens read-only without a word: asked. Then one row written over with itself
    // and rolled back - the file's lock and its journal beside it, as drop_span will need them)
    if (sqlite3_db_readonly(db_, "main") == 1) {
        if (err) *err = "read-only";
        return -1;
    }
    std::string e;
    const bool ok = exec(db_, "BEGIN IMMEDIATE; UPDATE segs SET seg = seg WHERE seg = (SELECT MIN(seg) FROM segs);", &e);
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    if (!ok) {
        if (err) *err = e.empty() ? "cannot be written" : e;
        return -1;
    }
    return n;
}
bool File::span_edges(int64_t lo, int64_t hi, int64_t* keep_rows, int64_t* keep_mins) {
    *keep_rows = 0;
    *keep_mins = 0;
    if (!db_ || hi <= lo) return false;
    // the blocks across an edge, as second spans [a, b) clipped to [lo, hi); their union per kind
    std::vector<std::pair<int64_t, int64_t>> rows, mins;
    sqlite3_stmt* st = nullptr;
    const std::string l = std::to_string(lo), h = std::to_string(hi);
    const std::string sql = "SELECT tbl, CASE tbl WHEN 2 THEN t0 / 1000 ELSE t0 END, CASE tbl WHEN 2 THEN t1 / 1000 + 1 WHEN 3 THEN t1 + 60 ELSE t1 + 1 END"
                            " FROM blocks WHERE NOT " + span_inside(lo, hi) + " AND (CASE tbl WHEN 2 THEN t1 / 1000 + 1 WHEN 3 THEN t1 + 60 ELSE t1 + 1 END) > " + l +
                            " AND (CASE tbl WHEN 2 THEN t0 / 1000 ELSE t0 END) < " + h;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        if (st) sqlite3_finalize(st);
        return false;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        const int tbl = sqlite3_column_int(st, 0);
        const int64_t a = std::max<int64_t>(lo, sqlite3_column_int64(st, 1)), b = std::min<int64_t>(hi, sqlite3_column_int64(st, 2));
        if (b > a) (tbl == 3 ? mins : rows).push_back({a, b});
    }
    sqlite3_finalize(st);
    auto uni = [](std::vector<std::pair<int64_t, int64_t>>& v) {
        std::sort(v.begin(), v.end());
        int64_t s = 0, ca = INT64_MIN, cb = INT64_MIN;
        for (auto [a, b] : v) {
            if (a > cb) {
                if (cb > ca) s += cb - ca;
                ca = a;
                cb = b;
            } else {
                cb = std::max(cb, b);
            }
        }
        if (cb > ca) s += cb - ca;
        return s;
    };
    *keep_rows = uni(rows);
    *keep_mins = uni(mins);
    return true;
}

// ---- the listing (cached by name, size and time) ------------------------------
namespace {
// the listing's state (lf_mu): the readable files by path (the cache), by name the files a reader met damage
// in (until they change), a passing error's first pass, the files' last known state
std::mutex lf_mu;
std::map<std::string, FileInfo> lf_cache;
struct Damage {
    int64_t bytes = 0, mtime = 0, ident = 0;
    std::string why;
};
std::map<std::string, Damage> lf_damaged;
std::map<std::string, Damage> lf_suspect;   // name -> a block of it did not decode once (damage when again, unchanged)
std::map<std::string, int64_t> lf_fail_since;   // name -> the pass a passing error was first met in
std::map<std::string, FileInfo> lf_known;        // name -> the file when last readable
std::set<std::string> lf_known0;                  // (round 9) the names the store's arch_known held at the start
bool lf_known_dirty = false;
Record lf_rec;                                    // (round 8: the record - ID)
bool lf_rec_dirty = false;
struct Bad {
    int64_t bytes = 0, mtime = 0, ident = 0;
    std::map<int64_t, int> ids;   // block -> how often it did not decode (listed from the second time: once may be a read
                                  // that went wrong - as round 5's two strikes)
};
std::map<std::string, Bad> lf_bad;                // name -> blocks that did not decode (D1: partly damaged)
std::atomic<int64_t> lf_passes{0};
bool file_ident(const std::string& path, int64_t* bytes, int64_t* mtime, int64_t* ident, int64_t* ino = nullptr) {
    std::error_code ec;
    *bytes = static_cast<int64_t>(std::filesystem::file_size(path, ec));
    if (ec) return false;
    const auto mt = std::filesystem::last_write_time(path, ec);
    if (ec) return false;
    *mtime = static_cast<int64_t>(mt.time_since_epoch().count());
    *ident = 0;
    if (ino) *ino = 0;
#ifndef _WIN32
    struct stat sb;
    if (::stat(path.c_str(), &sb) != 0) return false;
    if (ino) *ino = static_cast<int64_t>(sb.st_ino);
    *ident = static_cast<int64_t>(sb.st_ino) * 1000003 ^ (static_cast<int64_t>(sb.st_ctime) * 1000000000 + static_cast<int64_t>(
#ifdef __APPLE__
                                                                                    sb.st_ctimespec.tv_nsec
#else
                                                                                    sb.st_ctim.tv_nsec
#endif
                                                                                    ));
#endif
    return true;
}
}  // namespace

bool permanent_rc(int rc) {
    if (rc >= RC_FORMAT) return true;
    switch (rc & 0xff) {
        case SQLITE_NOTADB:
        case SQLITE_CORRUPT:
        case SQLITE_ERROR:      // (no such table: an empty file, another program's database)
        case SQLITE_FORMAT:
        case SQLITE_EMPTY:
        case SQLITE_SCHEMA:
        case SQLITE_MISMATCH:
            return true;
        default:
            return false;
    }
}
bool note_read_failure(const std::string& name, int rc, const std::string& why) {
    if (!permanent_rc(rc)) return false;
    if (rc == RC_DECODE) return false;   // (round 8, D1: one bad block costs one block - note_bad_block)
    const std::string n = std::filesystem::path(name).filename().string();
    Damage d;
    if (!file_ident(dir_path() + "/" + n, &d.bytes, &d.mtime, &d.ident)) return false;
    d.why = why;
    std::lock_guard<std::mutex> lk(lf_mu);
    if (rc == RC_DECODE) {
        // (a block that does not decode is damage when it does not decode TWICE, the file unchanged between: once
        // may be a read that went wrong - the test met it with a hot-journal check failing - and passes)
        auto sp = lf_suspect.find(n);
        if (sp == lf_suspect.end() || sp->second.bytes != d.bytes || sp->second.mtime != d.mtime || sp->second.ident != d.ident) {
            lf_suspect[n] = d;
            return false;
        }
        lf_suspect.erase(sp);
    }
    lf_damaged[n] = d;
    lf_cache.erase(dir_path() + "/" + n);
    return true;
}
bool note_bad_block(const std::string& name, int64_t block_id) {
    const std::string n = std::filesystem::path(name).filename().string();
    Bad d;
    if (!file_ident(dir_path() + "/" + n, &d.bytes, &d.mtime, &d.ident)) return false;
    std::lock_guard<std::mutex> lk(lf_mu);
    auto& b = lf_bad[n];
    if (b.bytes != d.bytes || b.mtime != d.mtime || b.ident != d.ident) {
        b = d;   // (the file changed since: counted again)
    }
    if (++b.ids[block_id] != 2) return false;
    lf_known_dirty = true;   // (round 9, D2: kept across starts - arch_known)
    return true;
}
void pass_started() {
    lf_passes++;
    std::lock_guard<std::mutex> lk(lf_mu);
    if (!lf_fail_since.empty()) lf_known_dirty = true;   // (the count of a passing error goes on across starts)
}
void listing_reset() {
    std::lock_guard<std::mutex> lk(lf_mu);
    lf_cache.clear();
    lf_damaged.clear();
    lf_suspect.clear();
    lf_fail_since.clear();
    lf_known.clear();
    lf_known0.clear();
    lf_known_dirty = false;
    lf_rec = Record();
    lf_rec_dirty = false;
    lf_bad.clear();
}

// ---- the record (round 8, ID) ----
std::string rec_to_text(const Record& r) {
    std::string o = "store\t" + r.store + "\nnewest\t" + std::to_string(r.newest) + "\nrfails\t" + std::to_string(r.rfails) + "\n";
    for (const auto& [seq, f] : r.files) {
        o += "f\t" + std::to_string(seq) + "\t" + f.name + "\t" + std::to_string(f.ino) + "\t";
        bool first = true;
        for (const auto& g : f.segs) {
            o += (first ? "" : ",") + std::to_string(g.seg) + ":" + std::to_string(g.k0) + ":" + std::to_string(g.k1) + ":" + std::to_string(g.leg) + ":" +
                 std::to_string(g.t0) + ":" + std::to_string(g.t1);
            first = false;
        }
        o += "\t" + f.day + "\n";
    }
    return o;
}
void rec_load(const std::string& store, const std::string& text) {
    Record r;
    size_t p = 0;
    while (p < text.size()) {
        const size_t e = text.find('\n', p);
        const std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p = e == std::string::npos ? text.size() : e + 1;
        std::vector<std::string> f;
        size_t q = 0;
        while (true) {
            const size_t t = line.find('\t', q);
            f.push_back(line.substr(q, t == std::string::npos ? std::string::npos : t - q));
            if (t == std::string::npos) break;
            q = t + 1;
        }
        if (f.size() == 2 && f[0] == "store") r.store = f[1];
        else if (f.size() == 2 && f[0] == "newest") r.newest = std::atoll(f[1].c_str());
        else if (f.size() == 2 && f[0] == "rfails") r.rfails = std::atoi(f[1].c_str());
        else if ((f.size() == 5 || f.size() == 6) && f[0] == "f" && !valid_name(f[2]).empty()) {
            RecFile rf;
            rf.name = f[2];
            rf.ino = std::atoll(f[3].c_str());
            if (f.size() == 6) rf.day = f[5];
            size_t a = 0;
            while (a < f[4].size()) {
                const size_t c = f[4].find(',', a);
                const std::string one = f[4].substr(a, c == std::string::npos ? std::string::npos : c - a);
                a = c == std::string::npos ? f[4].size() : c + 1;
                RecSeg g;
                long long v[6] = {0, 0, 0, 0, 0, 0};
                if (std::sscanf(one.c_str(), "%lld:%lld:%lld:%lld:%lld:%lld", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
                    g.seg = v[0], g.k0 = v[1], g.k1 = v[2], g.leg = v[3], g.t0 = v[4], g.t1 = v[5];
                    rf.segs.push_back(g);
                }
            }
            r.files[std::atoll(f[1].c_str())] = std::move(rf);
        }
    }
    std::lock_guard<std::mutex> lk(lf_mu);
    lf_rec = Record();
    lf_rec_dirty = false;
    if (!store.empty() && r.store == store) {
        lf_rec = std::move(r);
        lf_rec.loaded = true;
    }
}
int64_t file_ino(const std::string& path, bool* ok) {
    int64_t b = 0, m = 0, i = 0, ino = 0;
    const bool r = file_ident(path, &b, &m, &i, &ino);
    if (ok) *ok = r;
    return r ? ino : 0;
}
Record rec_copy() {
    std::lock_guard<std::mutex> lk(lf_mu);
    return lf_rec;
}
void rec_put(const Record& r, bool dirty) {
    std::lock_guard<std::mutex> lk(lf_mu);
    lf_rec = r;
    lf_rec.loaded = true;
    if (dirty) lf_rec_dirty = true;
}
std::string rec_text(bool* dirty) {
    std::lock_guard<std::mutex> lk(lf_mu);
    if (dirty) {
        *dirty = lf_rec_dirty && lf_rec.loaded;
        lf_rec_dirty = false;
    }
    return rec_to_text(lf_rec);
}
Record rec_with(const Record& base, int64_t seq, const std::string& name, int64_t ino, const RecSeg& sg, bool newest, const std::string& day) {
    Record r = base;
    auto& f = r.files[seq];
    if (f.name != name) f = RecFile();
    f.name = name;
    f.ino = ino;
    if (!day.empty()) f.day = day;
    bool has = false;
    for (const auto& g : f.segs) has |= g.seg == sg.seg;
    if (!has) f.segs.push_back(sg);
    if (newest) r.newest = seq;
    return r;
}
void rec_add(int64_t seq, const std::string& name, int64_t ino, const RecSeg& sg, bool newest, const std::string& day) {
    std::lock_guard<std::mutex> lk(lf_mu);
    lf_rec = rec_with(lf_rec, seq, name, ino, sg, newest, day);
    lf_rec.loaded = true;
}
// (round 9) the journal of what the program forgot - "<store>\t<seq>\t<name>" a line; past 1 MB the file moves to
// .record_forgotten.old (both read)
namespace {
std::string journal_path(const std::string& dir) { return dir + "/.record_forgotten"; }
bool journal_add(const std::vector<std::tuple<std::string, int64_t, std::string>>& v) {
    if (v.empty()) return true;
    const std::string p = journal_path(dir_path());
    std::error_code ec;
    if (std::filesystem::exists(p, ec) && std::filesystem::file_size(p, ec) > (1u << 20)) fs_replace(p, p + ".old");
    FILE* f = std::fopen(p.c_str(), "ab");
    if (!f) return false;
    bool ok = true;
    for (const auto& [st, sq, n] : v) ok = ok && std::fprintf(f, "%s\t%lld\t%s\n", st.c_str(), static_cast<long long>(sq), n.c_str()) > 0;
    ok = std::fflush(f) == 0 && ok;
    return std::fclose(f) == 0 && ok;
}
std::set<std::tuple<std::string, int64_t, std::string>> journal_read(const std::string& dir) {
    std::set<std::tuple<std::string, int64_t, std::string>> out;
    for (const std::string& p : {journal_path(dir) + ".old", journal_path(dir)}) {
        FILE* f = std::fopen(p.c_str(), "rb");
        if (!f) continue;
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            std::string l(line);
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            const size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
            if (b == std::string::npos) continue;
            out.insert({l.substr(0, a), std::atoll(l.substr(a + 1, b - a - 1).c_str()), l.substr(b + 1)});
        }
        std::fclose(f);
    }
    return out;
}
}  // namespace
bool rec_journal(const std::string& name) {
    std::vector<std::tuple<std::string, int64_t, std::string>> v;
    {
        std::lock_guard<std::mutex> lk(lf_mu);
        for (const auto& [seq, f] : lf_rec.files)
            if (f.name == name) v.push_back({lf_rec.store, seq, f.name});
    }
    return journal_add(v);
}
bool rec_forget(const std::string& name) {
    std::vector<std::tuple<std::string, int64_t, std::string>> gone;
    {
        std::lock_guard<std::mutex> lk(lf_mu);
        for (auto it = lf_rec.files.begin(); it != lf_rec.files.end();) {
            if (it->second.name == name) {
                if (lf_rec.newest == it->first) lf_rec.newest = 0;
                gone.push_back({lf_rec.store, it->first, it->second.name});
                it = lf_rec.files.erase(it);
            } else {
                ++it;
            }
        }
        if (!gone.empty()) lf_rec_dirty = true;
    }
    journal_add(gone);
    return !gone.empty();
}
void known_load(const std::string& text) {
    std::lock_guard<std::mutex> lk(lf_mu);
    size_t p = 0;
    while (p < text.size()) {
        const size_t e = text.find('\n', p);
        const std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p = e == std::string::npos ? text.size() : e + 1;
        std::vector<std::string> f;
        size_t q = 0;
        while (true) {
            const size_t t = line.find('\t', q);
            f.push_back(line.substr(q, t == std::string::npos ? std::string::npos : t - q));
            if (t == std::string::npos) break;
            q = t + 1;
        }
        // (the passes counted so far and the pass each passing error was first met in: a passing error that lasts
        // DAMAGED_PASSES passes is damage also when the receiver runs shorter than that between starts)
        if (f.size() == 2 && f[0] == "#passes") {
            const int64_t n = std::atoll(f[1].c_str());
            int64_t cur = lf_passes.load();
            while (n > cur && !lf_passes.compare_exchange_weak(cur, n)) {
            }
            continue;
        }
        // (round 9, D2: a file's blocks that did not decode, with the file's identity then - "?<name>", bytes, mtime,
        // ident, "<block>:<times>,...")
        if (f.size() == 5 && f[0].size() > 1 && f[0][0] == '?' && !valid_name(f[0].substr(1)).empty()) {
            Bad b;
            b.bytes = std::atoll(f[1].c_str());
            b.mtime = std::atoll(f[2].c_str());
            b.ident = std::atoll(f[3].c_str());
            size_t q2 = 0;
            while (q2 < f[4].size()) {
                const size_t c = f[4].find(',', q2);
                const std::string it = f[4].substr(q2, c == std::string::npos ? std::string::npos : c - q2);
                q2 = c == std::string::npos ? f[4].size() : c + 1;
                const size_t col = it.find(':');
                if (col == std::string::npos) continue;
                b.ids[std::atoll(it.substr(0, col).c_str())] = std::atoi(it.substr(col + 1).c_str());
            }
            if (!b.ids.empty()) lf_bad.emplace(f[0].substr(1), b);   // (what this run met already stays)
            continue;
        }
        if (f.size() == 2 && f[0].size() > 1 && f[0][0] == '!' && !valid_name(f[0].substr(1)).empty()) {
            lf_fail_since.emplace(f[0].substr(1), std::atoll(f[1].c_str()));
            continue;
        }
        if ((f.size() != 6 && f.size() != 7) || valid_name(f[0]).empty()) continue;
        FileInfo fi;
        fi.name = f[0];
        fi.seq = std::atoll(f[1].c_str());
        fi.store = f[2];
        fi.day = f[3];
        fi.t0 = std::atoll(f[4].c_str());
        fi.t1 = std::atoll(f[5].c_str());
        if (f.size() == 7) fi.k1 = std::atoll(f[6].c_str());
        lf_known0.insert(fi.name);
        lf_known.emplace(fi.name, fi);   // (what this run saw already stays)
    }
}
void known_mark_dirty() {
    std::lock_guard<std::mutex> lk(lf_mu);
    lf_known_dirty = true;
}
std::string known_text(bool* dirty) {
    std::lock_guard<std::mutex> lk(lf_mu);
    if (dirty) {
        *dirty = lf_known_dirty;
        lf_known_dirty = false;
    }
    std::string o = "#passes\t" + std::to_string(lf_passes.load()) + "\n";
    for (const auto& [n, s] : lf_fail_since) o += "!" + n + "\t" + std::to_string(s) + "\n";
    for (const auto& [n, b] : lf_bad) {
        std::string ids;
        for (const auto& [id, k] : b.ids) ids += (ids.empty() ? "" : ",") + std::to_string(id) + ":" + std::to_string(k);
        if (!ids.empty()) o += "?" + n + "\t" + std::to_string(b.bytes) + "\t" + std::to_string(b.mtime) + "\t" + std::to_string(b.ident) + "\t" + ids + "\n";
    }
    for (const auto& [n, f] : lf_known) {
        // (round 9: while the store has no record, only the names it knew - the migration's "known" - are kept)
        if (!lf_rec.loaded && !lf_known0.count(n)) continue;
        o += n + "\t" + std::to_string(f.seq) + "\t" + f.store + "\t" + f.day + "\t" + std::to_string(f.t0) + "\t" + std::to_string(f.t1) + "\t" + std::to_string(f.k1) + "\n";
    }
    return o;
}

std::vector<FileInfo> list_files(bool* complete) {
    std::lock_guard<std::mutex> lk(lf_mu);
    if (complete) *complete = true;
    std::vector<FileInfo> out;
    std::error_code ec;
    const std::string dir = dir_path();
    std::map<std::string, FileInfo> seen;
    std::set<std::string> names_now;
    // a file not readable now (fi.ok false): damaged for good, or a passing error - one that lasts
    // DAMAGED_PASSES passes counts as damage; its last known state kept (a reader of a span it overlaps
    // says the rows may be missing)
    auto failed = [&](FileInfo& fi, int rc, const std::string& err) {
        fi.ok = false;
        fi.err = err.empty() ? "not readable" : err;
        fi.damaged = permanent_rc(rc);
        if (!fi.damaged) {
            const auto ins = lf_fail_since.emplace(fi.name, lf_passes.load());
            if (ins.second) lf_known_dirty = true;
            const int64_t since = ins.first->second;
            if (lf_passes.load() - since >= DAMAGED_PASSES) {
                fi.damaged = true;
                fi.lasting = true;
                fi.err += " (for " + std::to_string(DAMAGED_PASSES) + " passes)";
            }
        }
        fi.later = !fi.damaged;
        fi.newer = rc == RC_NEWER;
        auto kn = lf_known.find(fi.name);
        if (kn != lf_known.end()) {
            fi.known = true;
            fi.store = kn->second.store;
            fi.day = kn->second.day;
            fi.seq = kn->second.seq;
            fi.t0 = kn->second.t0;
            fi.t1 = kn->second.t1;
            fi.k1 = kn->second.k1;
        }
        out.push_back(fi);   // (a failure is not cached: it may pass - and a damaged file may be replaced)
    };
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (valid_name(name).empty()) continue;
        names_now.insert(name);
        FileInfo fi;
        fi.name = name;
        std::error_code fec;
        const bool reg = it->is_regular_file(fec);
        if (fec) {   // (its type can't be read now: a passing error - not "no file")
            failed(fi, SQLITE_IOERR, "cannot read its type: " + fec.message());
            continue;
        }
        if (!reg) continue;
        int64_t bytes = 0, mtime = 0, ident = 0, ino = 0;
        const std::string key = it->path().string();
        if (!file_ident(key, &bytes, &mtime, &ident, &ino)) {
            failed(fi, SQLITE_IOERR, "cannot read its size or time");
            continue;
        }
        auto c = lf_cache.find(key);
        if (c != lf_cache.end() && c->second.bytes == bytes && c->second.mtime == mtime && c->second.ident == ident) {
            seen[key] = c->second;
            out.push_back(c->second);
            continue;
        }
        fi.bytes = bytes;
        fi.mtime = mtime;
        fi.ident = ident;
        fi.ino = ino;
        auto dm = lf_damaged.find(name);
        if (dm != lf_damaged.end() && (dm->second.bytes != bytes || dm->second.mtime != mtime || dm->second.ident != ident)) {
            lf_damaged.erase(dm);   // (changed since: read again)
            dm = lf_damaged.end();
        }
        if (dm != lf_damaged.end()) {   // (a reader met damage in it, and it has not changed since)
            failed(fi, RC_DECODE, dm->second.why);
            continue;
        }
        File f;
        std::string err;
        // (read-only first; a hot journal - a writer crashed - needs a writer to roll it back)
        bool opened = f.open(key, true, &err);
        if (!opened) opened = f.open(key, false, &err);
        if (!opened || !f.info(&fi)) {
            const int rc = f.last_rc();
            failed(fi, rc, err.empty() && opened ? std::string("cannot read its contents: ") + (rc > 0 && rc < RC_FORMAT ? sqlite3_errstr(rc) : "not an archive") : err);
            continue;
        }
        if (lf_fail_since.erase(name)) lf_known_dirty = true;
        fi.known = lf_known0.count(name) > 0;   // (round 9: known before this run - arch_known's names, for the migration)
        auto& kn = lf_known[name];
        if (kn.seq != fi.seq || kn.store != fi.store || kn.day != fi.day || kn.t0 != fi.t0 || kn.t1 != fi.t1 || kn.k1 != fi.k1 || kn.name.empty()) {
            kn = fi;
            lf_known_dirty = true;
        }
        seen[key] = fi;
        out.push_back(fi);
    }
    if (ec) {
        // the folder could not be listed to its end: the files not reached are not "none" - the caller says
        // so (a reader: try again; the retention: not now). The cache keeps what it had
        if (complete) *complete = false;
        for (const auto& [k, v] : seen) lf_cache[k] = v;
    } else {
        lf_cache.swap(seen);
        // files gone from the folder: forgotten
        for (auto it2 = lf_known.begin(); it2 != lf_known.end();) {
            if (!names_now.count(it2->first)) {
                it2 = lf_known.erase(it2);
                lf_known_dirty = true;
            } else {
                ++it2;
            }
        }
        for (auto it2 = lf_fail_since.begin(); it2 != lf_fail_since.end();) it2 = names_now.count(it2->first) ? std::next(it2) : lf_fail_since.erase(it2);
        for (auto it2 = lf_damaged.begin(); it2 != lf_damaged.end();) it2 = names_now.count(it2->first) ? std::next(it2) : lf_damaged.erase(it2);
        for (auto it2 = lf_bad.begin(); it2 != lf_bad.end();) it2 = names_now.count(it2->first) ? std::next(it2) : lf_bad.erase(it2);
    }
    // (D1: the blocks of a readable file that did not decode, while the file is unchanged)
    for (auto& f : out) {
        if (!f.ok) continue;
        const auto b = lf_bad.find(f.name);
        if (b == lf_bad.end()) continue;
        if (b->second.bytes == f.bytes && b->second.mtime == f.mtime && b->second.ident == f.ident) {
            for (const auto& [id, n] : b->second.ids) f.bad_blocks += n >= 2;
        }
        else lf_bad.erase(b);
    }
    std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.seq != b.seq ? a.seq < b.seq : a.name < b.name; });
    // round 8 (ID): the record decides - which file is the recording's (the name it gave and the file's identity), what a
    // recorded file lost (K5), what another file of this store is: a copy (every segment in a readable recorded file) or
    // kept by hand (segments the recorded files lack: read, outside the limits). Never the form of a name, name order or
    // what happens to be readable now
    if (lf_rec.loaded && !lf_rec.store.empty()) {
        const std::string sid = lf_rec.store;
        auto same = [](const RecSeg& r, const SegInfo& g) { return r.seg == g.seg && r.k0 == g.k0 && r.k1 == g.k1 && r.leg == g.leg; };
        auto key = [](int64_t leg, int64_t k0, int64_t k1) { return std::make_tuple(leg, leg > 0 ? int64_t{0} : k0, leg > 0 ? int64_t{0} : k1); };
        std::map<std::string, size_t> by_name;
        for (size_t i = 0; i < out.size(); i++) by_name[out[i].name] = i;
        std::vector<FileInfo> missing_parts;
        std::set<std::tuple<std::string, int64_t, std::string>> journal;
        bool journal_read_ = false;
        for (auto it = lf_rec.files.begin(); it != lf_rec.files.end();) {
            const int64_t seq = it->first;
            RecFile& rf = it->second;
            const auto bn = by_name.find(rf.name);
            if (bn == by_name.end()) {
                // (round 9: not in the folder - moved away, a drive not mounted yet, a backup tool re-creating files: a
                // listing proves nothing about the recording. Still recorded: MISSING - listed in its day, 0 bytes; it
                // is the recorded part again when it comes back; the limits forget it when they reach it)
                if (!ec && !journal_read_) {
                    journal = journal_read(dir);
                    journal_read_ = true;
                }
                bool removed = false;   // (round 9: the program removed the file of this part - under any name: a part
                                        // renamed by the user and then recorded and removed by another copy of the store)
                for (auto j = journal.lower_bound({sid, seq, std::string()}); !ec && j != journal.end() && std::get<0>(*j) == sid && std::get<1>(*j) == seq; ++j)
                    removed = true;
                if (removed) {
                    // (the program removed it - a store put back from before that knew it: forgotten again)
                    if (lf_rec.newest == seq) lf_rec.newest = 0;
                    it = lf_rec.files.erase(it);
                    lf_rec_dirty = true;
                    continue;
                }
                if (!ec) {
                    FileInfo m;
                    m.name = rf.name;
                    m.seq = seq;
                    m.store = sid;
                    m.day = rf.day;
                    m.ok = false;
                    m.missing = true;
                    m.recorded = true;
                    m.known = true;
                    m.err = "missing from the folder";
                    bool any = false;
                    for (const auto& g : rf.segs) {
                        if (g.leg == 0) m.k1 = std::max(m.k1, g.k1);
                        m.t0 = any ? std::min(m.t0, g.t0) : g.t0;
                        m.t1 = any ? std::max(m.t1, g.t1) : g.t1;
                        any = true;
                    }
                    if (m.day.empty() && any) m.day = day_of(m.t0);
                    missing_parts.push_back(m);
                    if (lf_rec.newest == seq) {
                        lf_rec.newest = 0;
                        lf_rec_dirty = true;
                    }
                }
                ++it;
                continue;
            }
            FileInfo& f = out[bn->second];
            if (!f.ok) {
                if (f.known && f.store == sid && f.seq == seq) f.recorded = true;   // (not readable now: still the recorded file)
                ++it;
                continue;
            }
            if (f.store != sid || f.seq != seq) {
                // (another file under its name - the name used again after the part was deleted, a file put there: the
                // recorded part is not in the folder - forgotten)
                if (lf_rec.newest == seq) lf_rec.newest = 0;
                it = lf_rec.files.erase(it);
                lf_rec_dirty = true;
                continue;
            }
            f.recorded = true;
            if (rf.ino != f.ino) {
                // (another file in its place - copied over, put back: from now on this identity; a new part next - K5)
                if (lf_rec.newest == seq) lf_rec.newest = 0;
                rf.ino = f.ino;
                lf_rec_dirty = true;
            }
            for (const auto& r : rf.segs) {
                bool has = false;
                for (const auto& g : f.segs) has = has || same(r, g);
                if (!has) {
                    SegInfo l;
                    l.seg = r.seg, l.k0 = r.k0, l.k1 = r.k1, l.leg = r.leg, l.t0 = r.t0, l.t1 = r.t1;
                    f.lost.push_back(l);
                }
            }
            if (!f.lost.empty()) {
                f.replaced = true;
                if (lf_rec.newest == seq) {
                    lf_rec.newest = 0;
                    lf_rec_dirty = true;
                }
            }
            ++it;
        }
        // the segments the readable recorded files hold as the record names them: chunks -> (file, its counts)
        std::map<std::tuple<int64_t, int64_t, int64_t>, std::pair<std::string, SegInfo>> rk;
        for (const auto& f : out) {
            if (!f.ok || !f.recorded) continue;
            const auto rf = lf_rec.files.find(f.seq);
            if (rf == lf_rec.files.end()) continue;
            for (const auto& g : f.segs)
                for (const auto& r : rf->second.segs)
                    if (same(r, g)) rk.emplace(key(g.leg, g.k0, g.k1), std::make_pair(f.name, g));
        }
        for (auto& f : out) {
            if (!f.ok || f.recorded || f.store != sid || f.segs.empty()) continue;
            bool all = true, diff = false;
            std::string of;
            for (const auto& g : f.segs) {
                const auto r = rk.find(key(g.leg, g.k0, g.k1));
                if (r == rk.end()) {
                    all = false;
                    break;
                }
                if (of.empty()) of = r->second.first;
                const SegInfo& q = r->second.second;
                if (q.recs != g.recs || q.secs != g.secs || q.mins != g.mins || q.t0 != g.t0 || q.t1 != g.t1) diff = true;
            }
            if (all) {
                f.copy_of = of;
                f.copy_diff = diff;
                f.store.clear();   // (as another store's file: no reader, no limit, no recovery)
                if (lf_known.erase(f.name)) lf_known_dirty = true;
            } else {
                f.hand = true;
            }
        }
        if (!missing_parts.empty()) {
            out.insert(out.end(), missing_parts.begin(), missing_parts.end());
            std::stable_sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.seq != b.seq ? a.seq < b.seq : a.name < b.name; });
        }
    }
    return out;
}

bool program_name(const std::string& n, const std::string& day) {
    const std::string ext = EXT;
    if (day.empty() || n.compare(0, day.size(), day) != 0) return false;
    const std::string rest = n.substr(day.size());
    if (rest == ext) return true;
    if (rest.size() < 2 + ext.size() || rest[0] != '_' || rest.compare(rest.size() - ext.size(), ext.size(), ext) != 0) return false;
    const std::string num = rest.substr(1, rest.size() - 1 - ext.size());
    return !num.empty() && num.find_first_not_of("0123456789") == std::string::npos;
}

}  // namespace arch
}  // namespace bhist
