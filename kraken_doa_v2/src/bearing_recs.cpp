// Recordings (bearing_recs.hpp; docs/dev/bearing-history.md "Recordings")
//
// (2026-12-18) The large-file interface for this file alone, before any header: a saved zip and the bearings' export
// it copies may pass 2 GiB, and a 32-bit Linux build (off_t of 32 bits) would fail there - fopen / fseeko / ftello
// become their 64-bit forms. Nothing of this file's interface to the others carries an off_t. Windows: _fseeki64
// (seek64); macOS and 64-bit Linux: off_t is 64 bits already. The static_assert below makes it certain
#if defined(__linux__) && !defined(_FILE_OFFSET_BITS)
#define _FILE_OFFSET_BITS 64
#endif
#include "bearing_recs.hpp"

#include "bearing_audio.hpp"
#include "bearing_history.hpp"
#include "doa_logger.hpp"
#include "geo_address.hpp"
#include "playback.hpp"
#include "utils/fs_compat.hpp"
#include "utils/json_escape.hpp"

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
static_assert(sizeof(off_t) >= 8, "bearing_recs.cpp needs a 64-bit off_t (a saved recording can pass 2 GiB)");
#endif

namespace brec {
namespace {

constexpr const char* FILE_NAME = "bearing_recordings.json";
constexpr int64_t FREE_RESERVE = 100LL << 20;   // as the export: a save leaves this much of the disk free

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

struct Rec {
    int64_t id = 0;
    std::string name;      // "" = named by its start (the page prints it)
    int64_t t0 = 0;        // ms, a whole second (0: the first recording - from the oldest data held)
    bool del = false;      // deleted: kept as a tombstone, so its neighbour's span stays what it was
    std::string saved;     // its saved file in doa_recordings ("" none)
};
struct Pending {           // a delete begun (persisted first: resumed at the next start)
    int64_t id = 0, a = 0, b = 0;   // seconds [a, b)
};

std::mutex mu;
bool loaded = false;
std::string store;
int64_t next_id = 1;
std::vector<Rec> recs;     // in time order; the last one is the present recording
Pending pend;
uint64_t ver = 0;
std::string del_state, del_err;   // the last delete: "" / running / done / error
int64_t del_id = 0;

// the save job's state (mu)
struct SaveState {
    int64_t id = 0;
    std::string state, file, err;   // state: "" never, running, done, error, cancelled
    double pct = 0;
    int64_t bytes = 0;
    int64_t t_ms = 0;               // when it began
};
SaveState sv;
std::atomic<bool> sv_cancel{false};
std::atomic<bool> sv_running{false};
std::thread sv_thr;

// what each recording holds, about (the list's "bb" / "ab": bytes of bearings and of audio) - figured on a thread of
// its own (size_main) with the stores' own read-only connections, never on the uWS loop: list_json asks for the
// recordings whose figures are missing or stale and sends what it has meanwhile. A figure is for a key - the span's
// held starts (the limits trim the oldest) and its end - and is stale when the key moved, when it was figured before
// sz_epoch (a delete of data since), or for the present recording when it is older than SIZE_EVERY_MS and twenty
// times the last job's time (a large store is not read over and over). A job's result moves the version: the pages
// with the list open ask again
struct Size {
    int64_t kb = 0, ka = 0, kend = 0;   // the key: held start of the bearings, of the audio (ms), its end (-1 present)
    int64_t bb = -1, ab = -1;           // bytes (-1: not known)
    int64_t t_ms = 0;                   // when figured
};
constexpr int64_t SIZE_EVERY_MS = 60000;
std::map<int64_t, Size> sz;             // by recording id (mu)
int64_t sz_epoch = 0, sz_took_ms = 0, sz_end_ms = 0;   // (mu; sz_end_ms: when the last job ended - a job takes at most 1/20 of the time)
std::atomic<bool> sz_running{false};
std::atomic<bool> sz_stop{false};
std::thread sz_thr;

std::string clean_name(const std::string& in) {
    std::string o;
    int chars = 0;
    for (size_t i = 0; i < in.size();) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + n > in.size()) {   // (not UTF-8: dropped)
            i++;
            continue;
        }
        bool ok = true;
        for (size_t k = 1; k < n; k++) ok = ok && (static_cast<unsigned char>(in[i + k]) & 0xC0) == 0x80;
        if (!ok) {
            i++;
            continue;
        }
        if (n == 1 && (c < 0x20 || c == 0x7f)) {
            i++;
            continue;
        }
        if (n == 2 && c == 0xC2 && static_cast<unsigned char>(in[i + 1]) < 0xA0) {   // (C1 controls)
            i += 2;
            continue;
        }
        if (chars >= NAME_MAX_CHARS) break;
        o.append(in, i, n);
        chars++;
        i += n;
    }
    // (spaces at the ends: none)
    const size_t a = o.find_first_not_of(' '), b = o.find_last_not_of(' ');
    return a == std::string::npos ? std::string() : o.substr(a, b - a + 1);
}

std::string utc_compact(int64_t ms) {
    std::time_t t = static_cast<std::time_t>(ms / 1000);
    std::tm tmv{};
    gmtime_r(&t, &tmv);
    char b[32];
    std::strftime(b, sizeof b, "%Y%m%d-%H%M%S", &tmv);
    return b;
}

// the marks file, durably: a temporary file synced, renamed over it, the folder synced. false: not written
bool persist_locked() {
    std::ostringstream o;
    o << "{\"v\":1,\"store\":\"" << json_escape(store) << "\",\"next\":" << next_id;
    if (pend.id) o << ",\"pending\":{\"op\":\"delete\",\"id\":" << pend.id << ",\"a\":" << pend.a << ",\"b\":" << pend.b << "}";
    o << ",\"recs\":[";
    for (size_t i = 0; i < recs.size(); i++) {
        const Rec& r = recs[i];
        o << (i ? "," : "") << "\n{\"id\":" << r.id << ",\"name\":\"" << json_escape(r.name) << "\",\"t0\":" << r.t0;
        if (r.del) o << ",\"del\":true";
        if (!r.saved.empty()) o << ",\"saved\":\"" << json_escape(r.saved) << "\"";
        o << "}";
    }
    o << "]}\n";
    const std::string s = o.str(), tmp = std::string(FILE_NAME) + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(s.data(), 1, s.size(), f) == s.size() && std::fflush(f) == 0 && ::fsync(::fileno(f)) == 0;
    ok = std::fclose(f) == 0 && ok;
    if (ok) ok = fs_replace(tmp, FILE_NAME) == 0;
    if (!ok) {
        std::remove(tmp.c_str());
        std::cerr << "Recordings: " << FILE_NAME << " could not be written" << std::endl;
        return false;
    }
    fs_fsync_dir(".");
    return true;
}

void changed_locked() { ver++; }

void begin_delete_locked();

// the marks of this store: read once its id is known (caller holds mu). A file of another store is set aside; a
// missing one starts with one recording - everything held so far
bool ensure_locked() {
    if (loaded) return true;
    const std::string id = bhist::store_id();
    if (id.empty()) return false;
    store = id;
    loaded = true;
    ver = static_cast<uint64_t>(now_ms());   // (a restart: another version - every page asks again)
    std::string text;
    if (FILE* f = std::fopen(FILE_NAME, "rb")) {
        char buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        std::fclose(f);
    }
    bool ok = false;
    if (!text.empty()) {
        geo::Json j;
        if (geo::json_parse(text, &j) && j.type == geo::Json::OBJ) {
            if (j.str("store") != store) {
                const std::string aside = std::string("bearing_recordings.") + (j.str("store").empty() ? "old" : j.str("store")) + ".json";
                fs_replace(FILE_NAME, aside.c_str());
                std::cout << "Recordings: " << FILE_NAME << " belongs to another store - set aside as " << aside << std::endl;
            } else {
                const geo::Json* n = j.get("next");
                next_id = n && n->type == geo::Json::NUM ? static_cast<int64_t>(n->n) : 1;
                if (const geo::Json* a = j.get("recs"); a && a->type == geo::Json::ARR)
                    for (const auto& e : a->a) {
                        if (e.type != geo::Json::OBJ) continue;
                        Rec r;
                        const geo::Json* x = e.get("id");
                        const geo::Json* t = e.get("t0");
                        if (!x || x->type != geo::Json::NUM || !t || t->type != geo::Json::NUM) continue;
                        r.id = static_cast<int64_t>(x->n);
                        r.t0 = static_cast<int64_t>(t->n);
                        r.name = clean_name(e.str("name"));
                        const geo::Json* d = e.get("del");
                        r.del = d && d->type == geo::Json::BOOL && d->b;
                        r.saved = doa_sanitize_filename(e.str("saved"));
                        if (!recs.empty() && r.t0 <= recs.back().t0) continue;   // (out of order: not a mark)
                        recs.push_back(r);
                        next_id = std::max(next_id, r.id + 1);
                    }
                if (const geo::Json* p = j.get("pending"); p && p->type == geo::Json::OBJ) {
                    const geo::Json* x = p->get("id");
                    const geo::Json* a = p->get("a");
                    const geo::Json* b = p->get("b");
                    if (x && a && b && x->type == geo::Json::NUM && a->type == geo::Json::NUM && b->type == geo::Json::NUM) {
                        pend.id = static_cast<int64_t>(x->n);
                        pend.a = static_cast<int64_t>(a->n);
                        pend.b = static_cast<int64_t>(b->n);
                    }
                }
                ok = !recs.empty() && !recs.back().del;
                if (!ok) std::cerr << "Recordings: " << FILE_NAME << " holds no present recording - started again" << std::endl;
            }
        } else {
            std::cerr << "Recordings: " << FILE_NAME << " could not be read - set aside as " << FILE_NAME << ".bad" << std::endl;
            fs_replace(FILE_NAME, (std::string(FILE_NAME) + ".bad").c_str());
        }
    }
    if (!ok) {
        recs.clear();
        pend = Pending{};
        Rec r;
        r.id = next_id++;
        r.t0 = 0;
        recs.push_back(r);
        persist_locked();
    }
    if (pend.id) {
        std::cout << "Recordings: a delete was cut off - done again" << std::endl;
        begin_delete_locked();
    }
    return true;
}

// a recording's span [a, b) ms (b: INT64_MAX for the present one); index in recs
std::pair<int64_t, int64_t> span_of(size_t i) {
    const int64_t a = recs[i].t0;
    const int64_t b = i + 1 < recs.size() ? recs[i + 1].t0 : INT64_MAX;
    return {a, b};
}
long find_locked(int64_t id) {
    for (size_t i = 0; i < recs.size(); i++)
        if (recs[i].id == id && !recs[i].del) return static_cast<long>(i);
    return -1;
}

void begin_delete_locked() {
    const Pending p = pend;
    del_id = p.id;
    del_state = "running";
    del_err.clear();
    changed_locked();
    const bool ok = bhist::delete_span(p.a, p.b, [p](bool good, const std::string& why, int64_t) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (pend.id == p.id) {
                for (auto& r : recs)
                    if (r.id == p.id) r.del = true;
                pend = Pending{};
                persist_locked();
            }
            del_state = good ? "done" : "error";
            del_err = why;
            sz_epoch = now_ms();   // (the archives' blocks at its edges went too: every figure again)
            changed_locked();
        }
        bhist::poke_status();
    });
    if (!ok) {
        // (not now: a playback, or the history is off - the pending delete stays, done at the next start)
        del_state = "error";
        del_err = "the bearing history is not running - the recording will be deleted at the next start";
    }
}

int64_t parse_id(const std::string& s, size_t* used = nullptr) {
    size_t n = 0;
    while (n < s.size() && n < 18 && s[n] >= '0' && s[n] <= '9') n++;
    if (used) *used = n;
    return n ? std::stoll(s.substr(0, n)) : -1;
}

// ---- the zip writer: stored / deflated (level 1) entries, zip64 where a size or an offset needs it ----------------
int seek64(FILE* f, int64_t off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, static_cast<off_t>(off), SEEK_SET);
#endif
}
struct Zip {
    FILE* f = nullptr;
    uint64_t off = 0;
    bool force64 = false;   // (a test switch: KRAKEN_REC_ZIP64=1 - every zip64 field written at any size)
    uint16_t dtime = 0, ddate = 0;
    struct E {
        std::string name;
        uint64_t off = 0, csize = 0, usize = 0;
        uint32_t crc = 0;
        uint16_t method = 0;
        bool z64 = false;
    };
    std::vector<E> es;
    z_stream zs{};
    bool zon = false;
    std::vector<unsigned char> zbuf;

    static void le16(std::string& s, uint32_t v) {
        s += static_cast<char>(v & 0xff);
        s += static_cast<char>((v >> 8) & 0xff);
    }
    static void le32(std::string& s, uint32_t v) {
        le16(s, v & 0xffff);
        le16(s, v >> 16);
    }
    static void le64(std::string& s, uint64_t v) {
        le32(s, static_cast<uint32_t>(v & 0xffffffffu));
        le32(s, static_cast<uint32_t>(v >> 32));
    }
    bool put(const void* d, size_t n) {
        if (n && std::fwrite(d, 1, n, f) != n) return false;
        off += n;
        return true;
    }
    bool put(const std::string& s) { return put(s.data(), s.size()); }
    bool open(const std::string& path, int64_t t_ms) {
        f = std::fopen(path.c_str(), "wb");
        if (!f) return false;
        std::time_t t = static_cast<std::time_t>(t_ms / 1000);
        std::tm tmv{};
        gmtime_r(&t, &tmv);
        dtime = static_cast<uint16_t>((tmv.tm_hour << 11) | (tmv.tm_min << 5) | (tmv.tm_sec / 2));
        ddate = static_cast<uint16_t>(((std::max(1980, tmv.tm_year + 1900) - 1980) << 9) | ((tmv.tm_mon + 1) << 5) | tmv.tm_mday);
        zbuf.resize(1 << 18);
        return true;
    }
    // an entry begins: its local header (sizes patched by end()); usize_hint: its size as far as known
    bool begin(const std::string& name, uint16_t method, uint64_t usize_hint) {
        E e;
        e.name = name;
        e.off = off;
        e.method = method;
        e.z64 = force64 || usize_hint >= 0xFFFFFFFFull - (64u << 20);
        std::string h;
        le32(h, 0x04034b50);
        le16(h, e.z64 ? 45 : 20);
        le16(h, 0x0800);   // (names UTF-8)
        le16(h, method);
        le16(h, dtime);
        le16(h, ddate);
        le32(h, 0);
        le32(h, e.z64 ? 0xFFFFFFFFu : 0);
        le32(h, e.z64 ? 0xFFFFFFFFu : 0);
        le16(h, static_cast<uint32_t>(name.size()));
        le16(h, e.z64 ? 20 : 0);
        h += name;
        if (e.z64) {
            le16(h, 0x0001);
            le16(h, 16);
            le64(h, 0);
            le64(h, 0);
        }
        es.push_back(e);
        if (method == 8) {
            zs = z_stream{};
            if (deflateInit2(&zs, 1, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
            zon = true;
        }
        return put(h);
    }
    // the entry's bytes (uncompressed); last: the deflate stream ends
    bool data(const void* d, size_t n, bool last = false) {
        E& e = es.back();
        e.crc = static_cast<uint32_t>(crc32(e.crc, static_cast<const Bytef*>(d), static_cast<uInt>(n)));
        e.usize += n;
        if (e.method == 0) {
            e.csize += n;
            return put(d, n);
        }
        zs.next_in = const_cast<Bytef*>(static_cast<const Bytef*>(d));
        zs.avail_in = static_cast<uInt>(n);
        for (;;) {
            zs.next_out = zbuf.data();
            zs.avail_out = static_cast<uInt>(zbuf.size());
            const int rc = deflate(&zs, last ? Z_FINISH : Z_NO_FLUSH);
            if (rc == Z_STREAM_ERROR) return false;
            const size_t got = zbuf.size() - zs.avail_out;
            e.csize += got;
            if (!put(zbuf.data(), got)) return false;
            if (last ? rc == Z_STREAM_END : zs.avail_in == 0 && zs.avail_out != 0) break;
        }
        return true;
    }
    bool end() {
        E& e = es.back();
        if (e.method == 8) {
            if (!data("", 0, true)) return false;
            deflateEnd(&zs);
            zon = false;
        }
        if (!e.z64 && (e.usize >= 0xFFFFFFFFull || e.csize >= 0xFFFFFFFFull)) return false;   // (the hint was wrong)
        std::string p;
        le32(p, e.crc);
        if (!e.z64) {
            le32(p, static_cast<uint32_t>(e.csize));
            le32(p, static_cast<uint32_t>(e.usize));
        }
        if (seek64(f, static_cast<int64_t>(e.off + 14)) != 0 || std::fwrite(p.data(), 1, p.size(), f) != p.size()) return false;
        if (e.z64) {
            std::string x;
            le64(x, e.usize);
            le64(x, e.csize);
            if (seek64(f, static_cast<int64_t>(e.off + 30 + e.name.size() + 4)) != 0 || std::fwrite(x.data(), 1, x.size(), f) != x.size()) return false;
        }
        return seek64(f, static_cast<int64_t>(off)) == 0;
    }
    bool finish() {
        const uint64_t cd = off;
        for (const auto& e : es) {
            const bool o64 = force64 || e.off >= 0xFFFFFFFFull;
            std::string x;
            if (e.z64) {
                le64(x, e.usize);
                le64(x, e.csize);
            }
            if (o64) le64(x, e.off);
            std::string h;
            le32(h, 0x02014b50);
            le16(h, 45);
            le16(h, e.z64 || o64 ? 45 : 20);
            le16(h, 0x0800);
            le16(h, e.method);
            le16(h, dtime);
            le16(h, ddate);
            le32(h, e.crc);
            le32(h, e.z64 ? 0xFFFFFFFFu : static_cast<uint32_t>(e.csize));
            le32(h, e.z64 ? 0xFFFFFFFFu : static_cast<uint32_t>(e.usize));
            le16(h, static_cast<uint32_t>(e.name.size()));
            le16(h, x.empty() ? 0 : static_cast<uint32_t>(x.size() + 4));
            le16(h, 0);
            le16(h, 0);
            le16(h, 0);
            le32(h, 0);
            le32(h, o64 ? 0xFFFFFFFFu : static_cast<uint32_t>(e.off));
            h += e.name;
            if (!x.empty()) {
                le16(h, 0x0001);
                le16(h, static_cast<uint32_t>(x.size()));
                h += x;
            }
            if (!put(h)) return false;
        }
        const uint64_t cds = off - cd, n = es.size();
        const bool z = force64 || n >= 0xFFFF || cd >= 0xFFFFFFFFull || cds >= 0xFFFFFFFFull;
        std::string t;
        if (z) {
            const uint64_t at = off;
            le32(t, 0x06064b50);
            le64(t, 44);
            le16(t, 45);
            le16(t, 45);
            le32(t, 0);
            le32(t, 0);
            le64(t, n);
            le64(t, n);
            le64(t, cds);
            le64(t, cd);
            le32(t, 0x07064b50);
            le32(t, 0);
            le64(t, at);
            le32(t, 1);
        }
        le32(t, 0x06054b50);
        le16(t, 0);
        le16(t, 0);
        le16(t, z ? 0xFFFF : static_cast<uint32_t>(n));
        le16(t, z ? 0xFFFF : static_cast<uint32_t>(n));
        le32(t, z ? 0xFFFFFFFFu : static_cast<uint32_t>(cds));
        le32(t, z ? 0xFFFFFFFFu : static_cast<uint32_t>(cd));
        le16(t, 0);
        return put(t);
    }
    bool close_sync() {
        if (!f) return false;
        bool ok = std::fflush(f) == 0 && ::fsync(::fileno(f)) == 0;
        ok = std::fclose(f) == 0 && ok;
        f = nullptr;
        return ok;
    }
    void abandon() {
        if (zon) deflateEnd(&zs);
        zon = false;
        if (f) std::fclose(f);
        f = nullptr;
    }
};

int64_t free_bytes(const std::string& dir) {
    std::error_code ec;
    const auto sp = std::filesystem::space(dir, ec);
    if (ec) return INT64_MAX;
    return static_cast<int64_t>(sp.available);
}

std::string mb_text(int64_t b) {
    char t[32];
    std::snprintf(t, sizeof t, "%.0f MB", static_cast<double>(b) / 1e6 + 0.4999);
    return t;
}

void save_set(const std::function<void(SaveState&)>& f) {
    {
        std::lock_guard<std::mutex> lk(mu);
        f(sv);
        changed_locked();
    }
    bhist::poke_status();
}

// a value handed over by another thread's callback
template <typename T>
struct Hand {
    std::mutex m;
    std::condition_variable cv;
    bool got = false;
    T v{};
    void give(T x) {
        std::lock_guard<std::mutex> lk(m);
        v = std::move(x);
        got = true;
        cv.notify_all();
    }
    // false: cancelled / timed out
    bool take(T* out, int64_t timeout_ms) {
        std::unique_lock<std::mutex> lk(m);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!got) {
            if (cv.wait_until(lk, std::min(until, std::chrono::steady_clock::now() + std::chrono::milliseconds(200))) == std::cv_status::timeout &&
                (sv_cancel.load() || std::chrono::steady_clock::now() >= until))
                return false;
        }
        *out = std::move(v);
        got = false;
        return true;
    }
};

struct Part {   // one Ogg file of the zip
    int64_t track = 0;
    double freq = 0;
    std::string name;
    uint64_t total = 0;
    int64_t audio_ms = 0;
    std::vector<std::pair<int64_t, int64_t>> runs;
    baud::Fetch f;                        // (planned for its size and runs, then let go: opened again when written -
    std::shared_ptr<baud::OggStream> s;   //  one plan in memory at a time, ~40 bytes a stored second of audio)
};

void save_main(int64_t id, std::string rec_name, int64_t a_ms, int64_t b_ms, bool present, std::string file) {
#ifdef __linux__
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);   // (this thread only: the receiver comes first)
#endif
    const std::string dir = doa_recordings_dir();
    const std::string path = dir + "/" + file, tmp = path + ".brec.tmp";
    std::vector<Part> parts;
    std::string bhx;   // the bearings' temporary file (the export's)
    Zip z;
    auto fail = [&](const std::string& why, bool cancelled) {
        for (auto& p : parts)
            if (p.s) baud::ogg_cancel(p.s);
        z.abandon();
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        if (!bhx.empty())
            for (const char* x : {"", "-wal", "-shm", "-journal"}) std::filesystem::remove(bhx + x, ec);
        save_set([&](SaveState& s) {
            s.state = cancelled ? "cancelled" : "error";
            s.err = cancelled ? "" : why;
        });
        if (!cancelled) std::cerr << "Recordings: saving " << file << " failed: " << why << std::endl;
        sv_running = false;
    };
    // 1. the audio's files planned: each track, each OGG_PART_MS of the span
    const int64_t a0 = std::max<int64_t>(a_ms, [] {
        const int64_t o1 = bhist::oldest_s(), o2 = baud::oldest_s();
        const int64_t o = o1 && o2 ? std::min(o1, o2) : std::max(o1, o2);
        return o * 1000;
    }());
    struct Opened {
        int code = 0;   // (0: busy / no answer - *why says)
        std::string msg, name;
        uint64_t total = 0;
        std::shared_ptr<baud::OggStream> s;
    };
    auto open_ogg = [](const baud::Fetch& f, Opened* r) {
        auto h = std::make_shared<Hand<Opened>>();
        bool asked = false;
        for (int i = 0; i < 300 && !asked; i++) {
            asked = baud::ogg_open(f, [h](int code, std::string msg, std::string fn, uint64_t total, std::shared_ptr<baud::OggStream> s) {
                h->give(Opened{code, std::move(msg), std::move(fn), total, std::move(s)});
            });
            if (!asked) std::this_thread::sleep_for(std::chrono::milliseconds(100));   // (503: busy)
        }
        if (!asked) {
            r->msg = "the audio store is busy - try again";
            return;
        }
        if (!h->take(r, 600000)) {
            r->code = 0;
            r->msg = "the audio store did not answer";
        }
    };
    uint64_t audio_total = 0;
    for (const auto& [tr, fq] : bhist::track_freqs()) {
        for (int64_t w = a0 - a0 % 1000; w < b_ms; w += OGG_PART_MS) {
            if (sv_cancel.load()) return fail("", true);
            baud::Fetch f;
            f.track = tr;
            f.t0 = w;
            f.t1 = std::min(b_ms, w + OGG_PART_MS);
            f.ogg = true;
            f.by_start = true;
            Opened r;
            open_ogg(f, &r);
            if (sv_cancel.load()) return fail("", true);
            if (r.code == 0) return fail(r.msg, false);
            if (r.code == 404) continue;
            if (r.code != 200 || !r.s) return fail("the audio could not be read: " + r.msg, false);
            Part p;
            p.track = tr;
            p.freq = fq;
            p.name = "audio/" + r.name;
            p.total = r.total;
            p.f = f;
            p.runs = baud::ogg_runs(r.s, &p.audio_ms);
            baud::ogg_cancel(r.s);   // (its size and runs known: the plan let go)
            audio_total += r.total;
            parts.push_back(std::move(p));
        }
    }
    // 2. the free space for the audio first (the bearings' export checks its own)
    {
        const int64_t fr = free_bytes(dir), need = static_cast<int64_t>(audio_total) + FREE_RESERVE;
        if (fr < need) return fail("not enough free disk space: " + mb_text(need - fr) + " missing (" + mb_text(static_cast<int64_t>(audio_total)) + " of audio and the reserve of " + mb_text(FREE_RESERVE) + ")", false);
    }
    // 3. the bearings: the DoA log of the span (the export's own job; every row - no replay's cap)
    int64_t rows = 0;
    {
        bhist::Span sp;
        sp.t0_ms = a_ms;
        sp.t1_ms = b_ms;
        sp.track = -1;
        sp.fmt = DoaFormat::SQLITE;
        sp.whole = true;
        auto gone = std::make_shared<std::atomic<bool>>(false);
        struct R {
            int code = 0;
            std::string path;
            int64_t rows = 0;
        };
        auto h = std::make_shared<Hand<R>>();
        std::string err;
        if (!bhist::export_stream(sp, bhist::StreamDoneNote([h](int code, const std::string& p, int64_t n, int64_t, int64_t, const std::string&) { h->give(R{code, p, n}); }), &err, gone))
            return fail("the bearings could not be read: " + err, false);
        R r;
        if (!h->take(&r, 24LL * 3600 * 1000)) {
            gone->store(true);
            return fail("", true);
        }
        if (r.code == 200) {
            bhx = r.path;
            rows = r.rows;
        } else if (r.code == 404 || r.code == 410) {
            // (no bearings in the span: an empty DoA log, so the file is the same shape)
            bhx = dir + "/bhr-" + std::to_string(id) + "-" + std::to_string(now_ms()) + ".sqlite.tmp";
            DoaFileWriter w;
            std::string e;
            if (!w.open(DoaFormat::SQLITE, bhx, &e) || !w.close(&e)) return fail("an empty bearings file could not be made: " + e, false);
        } else {
            return fail("the bearings could not be read: " + r.path, false);
        }
    }
    std::error_code ec;
    const int64_t bsz = static_cast<int64_t>(std::filesystem::file_size(bhx, ec));
    if (ec) return fail("the bearings' file is gone", false);
    {
        const int64_t fr = free_bytes(dir), need = static_cast<int64_t>(audio_total) + bsz + FREE_RESERVE;
        if (fr < need) return fail("not enough free disk space: " + mb_text(need - fr) + " missing", false);
    }
    // the decimators of the span, from the bearings (the DoA log's decimator / frequency)
    std::vector<std::pair<int, int64_t>> decs;
    {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(bhx.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT DISTINCT decimator_id, freq_hz FROM entries ORDER BY decimator_id, freq_hz LIMIT 1000", -1, &q, nullptr) == SQLITE_OK)
                while (sqlite3_step(q) == SQLITE_ROW) decs.push_back({sqlite3_column_int(q, 0), sqlite3_column_int64(q, 1)});
            if (q) sqlite3_finalize(q);
        }
        if (db) sqlite3_close(db);
    }
    // 4. the zip
    const char* f64 = std::getenv("KRAKEN_REC_ZIP64");
    z.force64 = f64 && *f64 == '1';
    if (!z.open(tmp, now_ms())) return fail("cannot write " + file, false);
    const uint64_t work = static_cast<uint64_t>(bsz) + audio_total;
    uint64_t done = 0;
    int64_t last_poke = 0;
    auto progress = [&](uint64_t add) {
        done += add;
        const int64_t t = now_ms();
        if (t - last_poke < 1000) return;
        last_poke = t;
        save_set([&](SaveState& s) {
            s.pct = work ? std::min(100.0, 100.0 * static_cast<double>(done) / static_cast<double>(work)) : 100.0;
            s.bytes = static_cast<int64_t>(z.off);
        });
    };
    {
        FILE* in = std::fopen(bhx.c_str(), "rb");
        if (!in) return fail("cannot read the bearings' file", false);
        bool ok = z.begin("bearings.sqlite", 8, static_cast<uint64_t>(bsz));
        std::vector<char> buf(1 << 20);
        size_t n;
        while (ok && (n = std::fread(buf.data(), 1, buf.size(), in)) > 0) {
            ok = z.data(buf.data(), n);
            progress(n);
            if (sv_cancel.load()) break;
        }
        std::fclose(in);
        if (sv_cancel.load()) return fail("", true);
        if (!ok || !z.end()) return fail("writing " + file + " failed (disk full?)", false);
        for (const char* x : {"", "-wal", "-shm", "-journal"}) std::filesystem::remove(bhx + x, ec);
        bhx.clear();
    }
    std::vector<Part> kept;   // (the files written: the manifest lists these)
    for (auto& p : parts) {
        {
            // (planned again: what is stored now - the present recording's last file has the seconds stored since;
            // a file the size limit took meanwhile is left out, one it shortened written as it is now)
            Opened r;
            open_ogg(p.f, &r);
            if (sv_cancel.load()) return fail("", true);
            if (r.code == 0) return fail(r.msg, false);
            if (r.code == 404) continue;
            if (r.code != 200 || !r.s) return fail("the audio could not be read: " + r.msg, false);
            p.s = r.s;
            p.name = "audio/" + r.name;
            p.total = r.total;
            p.runs = baud::ogg_runs(r.s, &p.audio_ms);
        }
        if (!z.begin(p.name, 0, p.total)) return fail("writing " + file + " failed (disk full?)", false);
        uint64_t got = 0;
        while (got < p.total) {
            if (sv_cancel.load()) return fail("", true);
            struct R {
                std::string piece;
                bool ok = false;
            };
            auto h = std::make_shared<Hand<R>>();
            bool asked = false;
            for (int i = 0; i < 300 && !asked; i++) {
                asked = baud::ogg_next(p.s, [h](std::string piece, bool ok) { h->give(R{std::move(piece), ok}); });
                if (!asked) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            R r;
            if (!asked || !h->take(&r, 600000)) return fail(sv_cancel.load() ? "" : "the audio store did not answer", sv_cancel.load());
            if (!r.ok) return fail("the audio changed while it was being saved (the size limit deleted some of it?) - save it again", false);
            if (r.piece.empty()) break;
            if (!z.data(r.piece.data(), r.piece.size())) return fail("writing " + file + " failed (disk full?)", false);
            got += r.piece.size();
            progress(r.piece.size());
        }
        if (got != p.total) return fail("the audio changed while it was being saved - save it again", false);
        if (!z.end()) return fail("writing " + file + " failed (disk full?)", false);
        p.s.reset();
        kept.push_back(std::move(p));
    }
    parts.swap(kept);
    {
        std::ostringstream m;
        m << "{\"format\":\"kraken_doa recording\",\"version\":1,\"name\":\"" << json_escape(rec_name) << "\",\"id\":" << id << ",\"t0\":" << a_ms
          << ",\"t1\":" << b_ms << ",\"held_from\":" << a0 << ",\"saved\":" << now_ms()
          << (present ? ",\"present\":true" : "")   // (t1 = the moment saved: the audio up to what was stored then, the last seconds still being written not in it)
          << ",\"bearings\":{\"file\":\"bearings.sqlite\",\"rows\":" << rows
          << ",\"schema\":\"the DoA log (DoaFileWriter SQLite: table entries)\"},\"decimators\":[";
        for (size_t i = 0; i < decs.size(); i++) m << (i ? "," : "") << "{\"vfo\":" << decs[i].first << ",\"freq_hz\":" << decs[i].second << "}";
        m << "],\"audio\":[";
        for (size_t i = 0; i < parts.size(); i++) {
            const Part& p = parts[i];
            m << (i ? "," : "") << "\n{\"file\":\"" << json_escape(p.name) << "\",\"track\":" << p.track << ",\"freq_hz\":" << static_cast<int64_t>(std::llround(p.freq))
              << ",\"audio_ms\":" << p.audio_ms << ",\"bytes\":" << p.total << ",\"rate\":48000,\"runs\":[";
            for (size_t k = 0; k < p.runs.size(); k++) m << (k ? "," : "") << "[" << p.runs[k].first << "," << p.runs[k].second << "]";
            m << "]}";
        }
        m << "],\"runs_note\":\"each run: [the UTC ms of its first packet, its granule position at 48 kHz] - a run starts after a pause\"}\n";
        const std::string s = m.str();
        if (!z.begin("manifest.json", 8, s.size()) || !z.data(s.data(), s.size()) || !z.end()) return fail("writing " + file + " failed (disk full?)", false);
    }
    if (!z.finish() || !z.close_sync()) return fail("writing " + file + " failed (disk full?)", false);
    if (sv_cancel.load()) return fail("", true);
    if (std::filesystem::exists(path, ec) || fs_replace(tmp, path) != 0) return fail("'" + file + "' could not be put in place", false);
    fs_fsync_dir(dir);
    {
        std::lock_guard<std::mutex> lk(mu);
        for (auto& r : recs)
            if (r.id == id) r.saved = file;
        persist_locked();
        sv.state = "done";
        sv.pct = 100;
        sv.bytes = static_cast<int64_t>(z.off);
        changed_locked();
    }
    bhist::poke_status();
    bhist::mark_files_changed();   // (the pages' files list sent again: the zip is in it)
    std::cout << "Recordings: saved " << file << " (" << rows << " rows, " << parts.size() << " audio file(s), " << mb_text(static_cast<int64_t>(z.off)) << ")" << std::endl;
    sv_running = false;
}

// one recording's figures to make: its id, key and span (ms; a present one ends now)
struct SizeAsk {
    int64_t id = 0;
    Size key;
    int64_t a = 0, b = 0;
};
void size_main(std::vector<SizeAsk> asks) {
#ifdef __linux__
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);   // (this thread only: the receiver comes first)
#endif
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::pair<int64_t, int64_t>> s_sec, s_ms;
    for (const auto& q : asks) {
        s_ms.push_back({q.a, q.b});
        s_sec.push_back({q.a / 1000, (q.b + 999) / 1000});
    }
    std::vector<int64_t> bb, ab;
    const bool okb = bhist::span_bytes(s_sec, &bb);
    const bool oka = !sz_stop.load() && baud::span_bytes(s_ms, &ab, &sz_stop);
    const int64_t took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    {
        std::lock_guard<std::mutex> lk(mu);
        const int64_t now = now_ms();
        for (size_t i = 0; i < asks.size(); i++) {
            Size& z = sz[asks[i].id];
            const bool same = z.kb == asks[i].key.kb && z.ka == asks[i].key.ka && z.kend == asks[i].key.kend;
            if (!same) z.bb = z.ab = -1;   // (a figure of another key is not this one's)
            z.kb = asks[i].key.kb;
            z.ka = asks[i].key.ka;
            z.kend = asks[i].key.kend;
            if (okb) z.bb = bb[i];
            if (oka) z.ab = ab[i];
            z.t_ms = now;   // (a store that could not be read: tried again when stale - not at once)
        }
        sz_took_ms = took;
        sz_end_ms = now;
        changed_locked();
    }
    if (!okb || !oka) {
        static int64_t said = 0;
        const int64_t n = now_ms();
        if (!sz_stop.load() && n - said > 600000) {
            said = n;
            std::cerr << "Recordings: what the recordings hold could not be read (" << (okb ? "" : "bearings") << (okb || oka ? "" : ", ")
                      << (oka ? "" : "audio") << ") - tried again later" << std::endl;
        }
    }
    bhist::poke_status();
    sz_running = false;   // (last: list_json joins this thread once it reads false)
}

// (list_json, mu held) a recording's figures asked for when missing or stale; a job started when one is due
void size_want_locked(std::vector<SizeAsk>& due, int64_t id, int64_t a, int64_t b, int64_t ob_ms, int64_t oa_ms, bool present, int64_t now) {
    Size k;
    k.kb = std::max(a, ob_ms);
    k.ka = std::max(a, oa_ms);
    k.kend = present ? -1 : b;
    const auto it = sz.find(id);
    bool stale = it == sz.end() || it->second.kb != k.kb || it->second.ka != k.ka || it->second.kend != k.kend || it->second.t_ms < sz_epoch;
    // (the present one: again after a minute - after 10 s while it held nothing yet, as just after New recording)
    if (!stale && present)
        stale = now - it->second.t_ms >= std::max<int64_t>(it->second.bb > 0 || it->second.ab > 0 ? SIZE_EVERY_MS : SIZE_EVERY_MS / 6, 20 * sz_took_ms);
    if (!stale && it->second.t_ms + std::max<int64_t>(SIZE_EVERY_MS, 20 * sz_took_ms) <= now && (it->second.bb < 0 || it->second.ab < 0))
        stale = true;   // (a store that could not be read: again after a while)
    if (stale) due.push_back({id, k, a, present ? now : b});
}

}  // namespace

void start() {
    // a save cut off (a crash, power loss): its temporary files never listed, removed now - also the SQLite sidecars
    // of the bearings' temporary file (bhx-*.tmp-wal / -shm / -journal) whose file the export's sweep has removed
    std::error_code ec;
    const std::string dir = doa_recordings_dir();
    std::vector<std::filesystem::path> gone;
    auto ends = [](const std::string& n, const char* x) {
        const size_t k = std::strlen(x);
        return n.size() > k && n.compare(n.size() - k, k, x) == 0;
    };
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = it->path().filename().string();
        const bool brec_tmp = ends(n, ".brec.tmp");
        const bool bhr_tmp = n.rfind("bhr-", 0) == 0 && n.find(".tmp") != std::string::npos;
        bool bhx_side = false;
        if (n.rfind("bhx-", 0) == 0)
            for (const char* x : {".tmp-wal", ".tmp-shm", ".tmp-journal"})
                if (ends(n, x)) {
                    std::error_code e2;
                    bhx_side = !std::filesystem::exists(dir + "/" + n.substr(0, n.size() - std::strlen(x) + 4), e2);
                }
        if (brec_tmp || bhr_tmp || bhx_side) gone.push_back(it->path());
    }
    for (const auto& g : gone) {
        std::error_code e2;
        std::filesystem::remove(g, e2);
    }
    std::lock_guard<std::mutex> lk(mu);
    ensure_locked();
}

void stop() {
    sv_cancel = true;
    sz_stop = true;
    if (sv_thr.joinable()) sv_thr.join();
    if (sz_thr.joinable()) sz_thr.join();
}

bool saving() { return sv_running.load(); }

namespace {
// (list_json's rule, mu held) a recording is listed while it is the present one or something of it is held
bool listed(size_t k, int64_t ob, int64_t oa) {
    if (recs[k].del) return false;
    if (k + 1 == recs.size()) return true;
    const int64_t b = span_of(k).second;
    return (ob > 0 && ob * 1000 < b) || (oa > 0 && oa * 1000 < b);
}
}  // namespace

std::string status_member() {
    const int64_t ob = bhist::oldest_s(), oa = baud::oldest_s();
    std::lock_guard<std::mutex> lk(mu);
    if (!ensure_locked() || recs.empty()) return "";
    const Rec& c = recs.back();
    int n = 0;   // (the recordings the list holds - "Recordings (n)")
    for (size_t k = 0; k < recs.size(); k++) n += listed(k, ob, oa);
    std::ostringstream o;
    // (start: the list's - the first recording begins with the oldest data held)
    const int64_t held = std::min(ob > 0 ? ob * 1000 : INT64_MAX, oa > 0 ? oa * 1000 : INT64_MAX);
    const int64_t start = c.t0 > 0 ? c.t0 : held != INT64_MAX ? held : 0;
    o << ",\"rec\":{\"v\":1,\"ver\":" << ver << ",\"n\":" << n << ",\"cur\":{\"id\":" << c.id << ",\"name\":\"" << json_escape(c.name) << "\",\"t0\":" << c.t0
      << ",\"start\":" << start << "}";
    if (!sv.state.empty())
        o << ",\"save\":{\"id\":" << sv.id << ",\"state\":\"" << sv.state << "\",\"file\":\"" << json_escape(sv.file) << "\",\"pct\":" << static_cast<int>(sv.pct)
          << ",\"bytes\":" << sv.bytes << ",\"err\":\"" << json_escape(sv.err) << "\"}";
    if (!del_state.empty()) o << ",\"del\":{\"id\":" << del_id << ",\"state\":\"" << del_state << "\",\"err\":\"" << json_escape(del_err) << "\"}";
    o << "}";
    return o.str();
}

std::string list_json(const std::string& ack_cmd, const std::string& ack_err, bool ack) {
    const int64_t ob = bhist::oldest_s(), oa = baud::oldest_s(), now = now_ms();
    std::unique_lock<std::mutex> lk(mu);
    std::ostringstream o;
    o << "{\"brg_rec\":{\"v\":1";
    if (ack) o << ",\"ack\":{\"cmd\":\"" << json_escape(ack_cmd) << "\",\"err\":\"" << json_escape(ack_err) << "\"}";
    if (!ensure_locked()) {
        o << ",\"ready\":false}}";
        return o.str();
    }
    o << ",\"ver\":" << ver << ",\"now\":" << now << ",\"cur\":" << recs.back().id << ",\"oldest_b\":" << ob * 1000 << ",\"oldest_a\":" << oa * 1000 << ",\"recs\":[";
    int shown = 0, more = 0;
    const std::string dir = doa_recordings_dir();
    std::vector<SizeAsk> due;
    for (size_t k = recs.size(); k-- > 0;) {
        const Rec& r = recs[k];
        // what is held: the bearings from ob, the audio from oa - a recording that ended before both: gone (not listed)
        if (!listed(k, ob, oa)) continue;
        const auto [a, b] = span_of(k);
        const bool present = k + 1 == recs.size();
        const bool hb = ob > 0 && ob * 1000 < b, ha = oa > 0 && oa * 1000 < b;
        if (shown >= LIST_MAX) {
            more++;
            continue;
        }
        const int64_t held = std::min(hb ? ob * 1000 : INT64_MAX, ha ? oa * 1000 : INT64_MAX);
        const int64_t start = a > 0 ? a : (held != INT64_MAX ? held : a);
        o << (shown ? "," : "") << "{\"id\":" << r.id << ",\"name\":\"" << json_escape(r.name) << "\",\"t0\":" << a << ",\"start\":" << start;
        if (present) o << ",\"t1\":null,\"present\":true";
        else o << ",\"t1\":" << b << ",\"del_at\":" << b + SETTLE_S * 1000;
        if (a > 0 && hb && ob * 1000 > a) o << ",\"bk\":" << ob * 1000;   // (bearings kept from)
        if (a > 0 && ha && oa * 1000 > a) o << ",\"ak\":" << oa * 1000;   // (audio kept from)
        if (!r.saved.empty()) {
            std::error_code ec;
            if (std::filesystem::exists(dir + "/" + r.saved, ec)) o << ",\"saved\":\"" << json_escape(r.saved) << "\"";
        }
        if (pend.id == r.id) o << ",\"deleting\":true";
        if (sv_running.load() && sv.id == r.id) o << ",\"saving\":true";
        // what it holds, about (bytes; absent: not known yet)
        if (pend.id != r.id) {
            size_want_locked(due, r.id, a, b, ob * 1000, oa * 1000, present, now);
            const auto it = sz.find(r.id);
            if (it != sz.end()) {
                if (it->second.bb >= 0) o << ",\"bb\":" << (hb || present ? it->second.bb : 0);
                if (it->second.ab >= 0) o << ",\"ab\":" << (ha || present ? it->second.ab : 0);
            }
        }
        o << "}";
        shown++;
    }
    o << "],\"more\":" << more << "}}";
    // the figures due: a job when none runs and the last one ended twenty times its time ago
    // (sz_thr: this thread's - the uWS loop's - and stop()'s, after the loop)
    const bool go = !due.empty() && !sz_running.load() && !sz_stop.load() && now - sz_end_ms >= 20 * sz_took_ms;
    if (go) sz_running = true;
    lk.unlock();
    if (go) {
        if (sz_thr.joinable()) sz_thr.join();   // (it has ended: sz_running was false)
        sz_thr = std::thread(size_main, std::move(due));
    }
    return o.str();
}

std::string delq_json(const std::string& arg) {
    const int64_t id = parse_id(arg);
    int64_t a = 0, b = 0;
    std::string saved;
    {
        std::lock_guard<std::mutex> lk(mu);
        const long i = ensure_locked() ? find_locked(id) : -1;
        if (i < 0 || static_cast<size_t>(i) + 1 == recs.size()) return "{\"brg_rec_delq\":{\"id\":" + std::to_string(id) + ",\"ok\":false}}";
        const auto sp = span_of(static_cast<size_t>(i));
        a = sp.first / 1000;
        b = sp.second / 1000;
        saved = recs[static_cast<size_t>(i)].saved;
    }
    int64_t kr = 0, km = 0, as = 0;
    const bool ok = bhist::span_edges(a, b, &kr, &km, &as);
    std::ostringstream o;
    o << "{\"brg_rec_delq\":{\"id\":" << id << ",\"ok\":" << (ok ? "true" : "false") << ",\"keep_rows_s\":" << kr << ",\"keep_mins_s\":" << km << ",\"arch_s\":" << as;
    std::error_code ec;
    if (!saved.empty() && std::filesystem::exists(doa_recordings_dir() + "/" + saved, ec)) o << ",\"saved\":\"" << json_escape(saved) << "\"";
    o << "}}";
    return o.str();
}

std::string cmd_new(const std::string& name) {
    if (playback::active()) return "not while a playback runs";
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ensure_locked()) return "the bearing history is not open yet";
        Rec r;
        r.id = next_id++;
        r.name = clean_name(name);
        const int64_t now = now_ms();
        r.t0 = std::max((now / 1000 + 1) * 1000, recs.back().t0 + 1000);   // (the next whole second)
        recs.push_back(r);
        if (!persist_locked()) {
            recs.pop_back();
            return std::string("the recordings' file (") + FILE_NAME + ") could not be written";
        }
        changed_locked();
    }
    bhist::poke_status();
    return "";
}

std::string cmd_name(const std::string& arg) {
    size_t used = 0;
    const int64_t id = parse_id(arg, &used);
    if (id < 0 || used >= arg.size() || arg[used] != ':') return "BRG_REC_NAME:<id>:<name>";
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ensure_locked()) return "the bearing history is not open yet";
        const long i = find_locked(id);
        if (i < 0) return "no such recording";
        const std::string old = recs[static_cast<size_t>(i)].name;
        recs[static_cast<size_t>(i)].name = clean_name(arg.substr(used + 1));
        if (!persist_locked()) {
            recs[static_cast<size_t>(i)].name = old;
            return std::string("the recordings' file (") + FILE_NAME + ") could not be written";
        }
        changed_locked();
    }
    bhist::poke_status();
    return "";
}

std::string cmd_delete(const std::string& arg) {
    if (playback::active()) return "not while a playback runs";
    const int64_t id = parse_id(arg);
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ensure_locked()) return "the bearing history is not open yet";
        const long i = find_locked(id);
        if (i < 0) return "no such recording";
        if (static_cast<size_t>(i) + 1 == recs.size()) return "the present recording cannot be deleted - start a new recording first";
        if (pend.id) return "another recording is being deleted - wait for it";
        if (sv_running.load() && sv.id == id) return "it is being saved - wait for it or cancel it";
        const auto [a, b] = span_of(static_cast<size_t>(i));
        if (now_ms() < b + SETTLE_S * 1000)
            return "it ended less than " + std::to_string(SETTLE_S) + " s ago (what it recorded last is still being written) - it can be deleted " +
                   std::to_string((b + SETTLE_S * 1000 - now_ms()) / 1000 + 1) + " s from now";
        pend.id = id;
        pend.a = a / 1000;
        pend.b = b / 1000;
        if (!persist_locked()) {
            pend = Pending{};
            return std::string("the recordings' file (") + FILE_NAME + ") could not be written";
        }
        begin_delete_locked();
    }
    bhist::poke_status();
    return "";
}

std::string cmd_save(const std::string& arg) {
    const int64_t id = parse_id(arg);
    std::string name, file;
    int64_t a = 0, b = 0;
    bool present = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ensure_locked()) return "the bearing history is not open yet";
        if (sv_running.load()) return "a recording is being saved - wait for it or cancel it";
        if (bhist::export_running()) return "an export is running - wait for it or cancel it";
        const long i = find_locked(id);
        if (i < 0) return "no such recording";
        if (pend.id == id) return "it is being deleted";
        const auto sp = span_of(static_cast<size_t>(i));
        a = sp.first;
        b = std::min(sp.second, now_ms() / 1000 * 1000);   // (the present one: up to the moment the job starts)
        present = static_cast<size_t>(i) + 1 == recs.size();
        if (b <= a) return "nothing recorded in it yet";
        name = recs[static_cast<size_t>(i)].name;
        const std::string dir = doa_recordings_dir();
        if (free_bytes(dir) < FREE_RESERVE) return "not enough free disk space: " + mb_text(FREE_RESERVE - free_bytes(dir)) + " missing for the reserve alone";
        // its file: recording_<id>_<its start UTC>.zip (the export's name rules; never a name from the page)
        const int64_t st = a > 0 ? a : std::max<int64_t>(bhist::oldest_s() * 1000, 0);
        const std::string base = "recording_" + std::to_string(id) + "_" + utc_compact(st);
        std::error_code ec;
        for (int k = 1; k < 1000; k++) {
            const std::string f = doa_sanitize_filename(base + (k > 1 ? "_" + std::to_string(k) : std::string()) + ".zip");
            if (f.empty()) return "invalid file name";
            if (!std::filesystem::exists(dir + "/" + f, ec)) {
                file = f;
                break;
            }
        }
        if (file.empty()) return "no free file name";
        sv = SaveState{};
        sv.id = id;
        sv.state = "running";
        sv.file = file;
        sv.t_ms = now_ms();
        sv_cancel = false;
        sv_running = true;
        changed_locked();
    }
    if (sv_thr.joinable()) sv_thr.join();   // (the last one has ended: sv_running was false)
    sv_thr = std::thread(save_main, id, name, a, b, present, file);
    bhist::poke_status();
    return "";
}

void cmd_save_cancel() {
    if (sv_running.load()) sv_cancel = true;
}

void all_deleted() {
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ensure_locked()) return;
        // (every recording's data is gone: one present recording from now; saved files stay in the files' list)
        recs.clear();
        pend = Pending{};
        Rec r;
        r.id = next_id++;
        r.t0 = (now_ms() / 1000 + 1) * 1000;
        recs.push_back(r);
        persist_locked();
        sz.clear();
        changed_locked();
    }
    bhist::poke_status();
}

void data_changed() {
    {
        std::lock_guard<std::mutex> lk(mu);
        // (the delete runs on the stores' own threads: figures made in the next half minute may still count it)
        sz_epoch = now_ms() + 30000;
        changed_locked();
    }
    bhist::poke_status();
}

void files_changed() {
    bool any = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!loaded) return;
        const std::string dir = doa_recordings_dir();
        for (auto& r : recs) {
            std::error_code ec;
            if (!r.saved.empty() && !std::filesystem::exists(dir + "/" + r.saved, ec) && !ec) {
                r.saved.clear();   // (its saved file was deleted: the list stops naming it)
                any = true;
            }
        }
        if (any) {
            persist_locked();
            changed_locked();
        }
    }
    if (any) bhist::poke_status();
}

}  // namespace brec
