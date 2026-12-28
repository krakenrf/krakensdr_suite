// Timeline spectrum: the main display's spectrum recorded for the Timeline (timeline_spectrum.hpp,
// docs/dev/timeline-spectrum.md - section 7 is this file's design).
//
// Locks, in this order and never the other way: k_mu (what the keepers hold: the open chunks, the closed ones not
// written yet, the memory) > q_mu (the tap's line being made and the queue) > s_mu (the status). The uWS loop thread
// takes only q_mu and s_mu, both held for a few microseconds by everybody. The database belongs to the writer thread;
// everything else reads it on read-only connections of its own.

#include "timeline_spectrum.hpp"

#include "bearing_history.hpp"
#include "bearing_recs.hpp"
#include "config.hpp"
#include "decimator_manager.hpp"
#include "digital/digital_decoder.hpp"
#include "globals.hpp"
#include "message_builders.hpp"
#include "playback.hpp"
#include "utils/sqlite_space.hpp"
#include "utils/disk_util.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#ifdef __linux__
#include <pthread.h>
#endif

namespace tspec {
namespace {

const char* const DB_FILE = "timeline_spectrum.sqlite";
const char* const DB_STEM = "timeline_spectrum";
constexpr int FORMAT = 1;
constexpr int64_t RESERVE_BYTES = sqspace::RESERVE;     // the disk keeps this much free (baud's, rot::RESERVE)
constexpr int64_t DISK_SLACK = 50LL << 20;         // (rot::DISK_SLACK)
constexpr double TRIM_TO = 0.95;                   // the limit trims down to this share of it
constexpr int TRIM_BATCH = 20, TRIM_BATCHES = 25;  // chunks a transaction, transactions a pass
constexpr int64_t DEL_STEP_MS = 100;               // a recording's delete: work a step at most
constexpr size_t LINES_MAX = 800;                  // lines waiting for the writer (~2 MB: 20 - 40 s) - then dropped
constexpr size_t PEND_MAX = 40;                    // closed chunks waiting for the store (~10 MB) - then dropped
constexpr size_t FETCH_Q_MAX = 8;                  // questions of the route waiting for the reader
constexpr size_t ANSWER_BYTES = 4u << 20;          // an answer is cut at about this
constexpr size_t FILE_BYTES = 16u << 20;           // a zip's .ksp file too (each is made in memory)
constexpr int64_t TICK_MS = 50;
constexpr int64_t STALE_MS = 2000;                 // no new FFT frame this long: the stream has stopped, nothing to record
constexpr int64_t COVER_GAP_MS = 1000;             // one keeper's chunks this close together leave no room for the other's
// the size of a line before any was measured (section 7: 0.7 kB of noise, 1.2 - 1.3 kB in the FM band)
constexpr double LINE_BYTES_GUESS = 1000;

int64_t wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void name_thread(const char* n) {
#ifdef __linux__
    pthread_setname_np(pthread_self(), n);
#else
    (void)n;
#endif
}
// (a test hook: KRAKEN_TSPEC_TEST_RAM_S, the memory's length in seconds)
int64_t ram_keep_ms() {
    static const int64_t v = [] {
        const char* e = std::getenv("KRAKEN_TSPEC_TEST_RAM_S");
        const long long s = e ? std::atoll(e) : 0;
        return s > 0 ? static_cast<int64_t>(s) * 1000 : RAM_KEEP_MS;
    }();
    return v;
}

std::atomic<bool> g_on{false}, g_ram{false};
std::atomic<double> g_mb{DEFAULT_MB};
std::atomic<int> g_rate{DEFAULT_RATE};
std::atomic<bool> g_by_time{false}, g_tight{false};
std::atomic<int64_t> g_keep_cut_ms{0}, g_keep_h{0};
std::atomic<bool> g_running{false}, g_restored{false};
std::atomic<bool> g_have_file{false};        // the store's file is open (its readers may look)
std::atomic<int64_t> g_final{0};
std::atomic<uint64_t> g_dropped{0};          // lines
std::atomic<int64_t> g_deletions{0};

// the playback sandbox, as the audio's (bearing_audio.cpp sandboxed()): from the moment a playback is seen until a
// settings replay outside one is done
std::atomic<uint64_t> g_restore_gen{0}, g_sandbox_until{0};
bool sandboxed() {
    const uint64_t g = g_restore_gen.load();
    if (playback::active()) {
        for (uint64_t u = g_sandbox_until.load(); u < g + 1 && !g_sandbox_until.compare_exchange_weak(u, g + 1);) {
        }
        return true;
    }
    return g < g_sandbox_until.load();
}

// ============================================================================
// status
// ============================================================================
std::mutex s_mu;
struct Status {
    int64_t bytes = 0, oldest_s = 0, newest_s = 0;
    bool rec = false;
    double line_bytes = 0;     // what a line takes in the store at the present rate (0: not measured yet)
    int64_t ram_bytes = 0, ram_from = 0;
    std::string err;
    uint64_t ver = 1, sent = 0;
} g_st;
void st_changed() {
    std::lock_guard<std::mutex> lk(s_mu);
    g_st.ver++;
}

// ============================================================================
// a chunk (KSC1) made, read again, cut
// ============================================================================
void le32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; i++) s += static_cast<char>((v >> (8 * i)) & 0xff);
}
void le64(std::string& s, int64_t v) {
    for (int i = 0; i < 8; i++) s += static_cast<char>((static_cast<uint64_t>(v) >> (8 * i)) & 0xff);
}
uint32_t get32(const char* p) {
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    return static_cast<uint32_t>(u[0]) | static_cast<uint32_t>(u[1]) << 8 | static_cast<uint32_t>(u[2]) << 16 | static_cast<uint32_t>(u[3]) << 24;
}
std::string num(double v) {   // (JSON: no exponent, no trailing zeros; the FFT's steps are binary fractions of a Hz)
    if (!is_finite_value(v)) return "0";
    char b[64];
    std::snprintf(b, sizeof b, "%.6f", v);
    std::string s(b);
    s.erase(s.find_last_not_of('0') + 1);
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s == "-0" ? "0" : s;
}

struct Rows {
    std::string tune;                                       // "center":..,...,"gain":.. (one tuning a chunk)
    int n = 0, rate = 1;
    int64_t t0 = 0;
    std::vector<uint32_t> ms, bits;
    std::vector<std::pair<int, std::string>> vfos;          // (from row, the list's JSON)
    std::vector<uint8_t> lv;
    int64_t t1() const { return ms.empty() ? t0 : t0 + ms.back() + 1; }
};
struct Blob {
    int64_t id = 0, t0 = 0, t1 = 0, rows = 0;
    int rate = 1;
    std::string data;                                       // the KSC1 bytes
};
using BlobPtr = std::shared_ptr<const Blob>;

// zlib, measured (section 7): noise packs best by Huffman codes alone, a busy band by matches with the line before it -
// both are made and the smaller kept (about 90 us a line here, together less than level 3 or up)
bool deflate_best(const std::string& raw, bool quick, std::string* out) {
    out->clear();
    for (const auto& [level, strategy] : {std::pair<int, int>{1, Z_HUFFMAN_ONLY}, std::pair<int, int>{2, Z_DEFAULT_STRATEGY}}) {
        z_stream z{};
        if (quick && !out->empty()) break;
        if (deflateInit2(&z, level, Z_DEFLATED, 15, 8, strategy) != Z_OK) return false;
        std::string o;
        o.resize(deflateBound(&z, static_cast<uLong>(raw.size())));
        z.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(raw.data()));
        z.avail_in = static_cast<uInt>(raw.size());
        z.next_out = reinterpret_cast<Bytef*>(&o[0]);
        z.avail_out = static_cast<uInt>(o.size());
        const int rc = deflate(&z, Z_FINISH);
        const size_t n = o.size() - z.avail_out;
        deflateEnd(&z);
        if (rc != Z_STREAM_END) return false;
        if (out->empty() || n < out->size()) out->assign(o, 0, n);
    }
    return true;
}

// quick: for one answer only (a chunk still being filled)
BlobPtr encode(const Rows& r, int64_t id, bool quick = false) {
    auto b = std::make_shared<Blob>();
    b->id = id;
    b->t0 = r.t0;
    b->t1 = r.t1();
    b->rows = static_cast<int64_t>(r.ms.size());
    b->rate = r.rate;
    std::string js = "{\"v\":1,\"t0\":" + std::to_string(b->t0) + ",\"t1\":" + std::to_string(b->t1) + ",\"rows\":" + std::to_string(b->rows) +
                     ",\"n\":" + std::to_string(r.n) + ",\"rate\":" + std::to_string(r.rate) + "," + r.tune + ",\"vfos\":[";
    for (size_t i = 0; i < r.vfos.size(); i++) js += (i ? ",[" : "[") + std::to_string(r.vfos[i].first) + "," + r.vfos[i].second + "]";
    js += "]}";
    std::string raw, z;
    raw.reserve(r.ms.size() * 8 + r.lv.size());
    for (uint32_t v : r.ms) le32(raw, v);
    for (uint32_t v : r.bits) le32(raw, v);
    raw.append(reinterpret_cast<const char*>(r.lv.data()), r.lv.size());
    if (!deflate_best(raw, quick, &z)) return nullptr;
    b->data.reserve(12 + js.size() + z.size());
    b->data = "KSC1";
    le32(b->data, static_cast<uint32_t>(js.size()));
    b->data += js;
    le32(b->data, static_cast<uint32_t>(raw.size()));
    b->data += z;
    return b;
}

// one of our own chunks read again (to be cut); false: not one of ours
bool decode(const std::string& d, Rows* r) {
    if (d.size() < 12 || d.compare(0, 4, "KSC1") != 0) return false;
    const size_t jl = get32(&d[4]);
    if (jl > d.size() - 12) return false;
    const std::string js = d.substr(8, jl);
    const size_t raw_n = get32(&d[8 + jl]);
    const size_t vf = js.find(",\"vfos\":["), tu = js.find("\"center\":");
    if (vf == std::string::npos || tu == std::string::npos || tu > vf) return false;
    auto field = [&](const char* k) -> int64_t {
        const size_t p = js.find(k);
        return p == std::string::npos || p > vf ? -1 : std::atoll(js.c_str() + p + std::strlen(k));
    };
    r->t0 = field("\"t0\":");
    r->n = static_cast<int>(field("\"n\":"));
    r->rate = static_cast<int>(field("\"rate\":"));
    const int64_t rows = field("\"rows\":");
    if (r->t0 <= 0 || r->n <= 0 || r->n > 65536 || r->rate <= 0 || rows <= 0 || rows > 100000) return false;
    r->tune = js.substr(tu, vf - tu);
    r->vfos.clear();
    for (size_t p = vf + 9; p < js.size() && js[p] == '[';) {   // [row,[...]] - brackets counted outside strings
        const size_t c = js.find(',', p);
        if (c == std::string::npos) return false;
        int depth = 0;
        bool str = false;
        size_t e = c + 1;
        for (; e < js.size(); e++) {
            const char ch = js[e];
            if (str) {
                if (ch == '\\') e++;
                else if (ch == '"') str = false;
            } else if (ch == '"') {
                str = true;
            } else if (ch == '[' || ch == '{') {
                depth++;
            } else if ((ch == ']' || ch == '}') && --depth == 0) {
                break;
            }
        }
        if (e >= js.size()) return false;
        r->vfos.push_back({std::atoi(js.c_str() + p + 1), js.substr(c + 1, e - c)});
        p = e + 2;                                              // past the entry's own bracket
        if (p < js.size() && js[p] == ',') p++;
    }
    const size_t R = static_cast<size_t>(rows), N = static_cast<size_t>(r->n);
    if (raw_n != R * (8 + N)) return false;
    std::string raw(raw_n, '\0');
    uLongf got = static_cast<uLongf>(raw_n);
    if (uncompress(reinterpret_cast<Bytef*>(&raw[0]), &got, reinterpret_cast<const Bytef*>(d.data() + 12 + jl), static_cast<uLong>(d.size() - 12 - jl)) != Z_OK ||
        got != raw_n)
        return false;
    r->ms.resize(R);
    r->bits.resize(R);
    for (size_t i = 0; i < R; i++) r->ms[i] = get32(&raw[i * 4]), r->bits[i] = get32(&raw[(R + i) * 4]);
    r->lv.assign(raw.begin() + static_cast<std::ptrdiff_t>(R * 8), raw.end());
    return true;
}

// the rows of [lo, hi) only (none: false)
bool cut_rows(const Rows& r, int64_t lo, int64_t hi, Rows* o) {
    size_t a = 0, b = r.ms.size();
    while (a < b && r.t0 + r.ms[a] < lo) a++;
    while (b > a && r.t0 + r.ms[b - 1] >= hi) b--;
    if (a == b) return false;
    o->tune = r.tune;
    o->n = r.n;
    o->rate = r.rate;
    o->t0 = r.t0 + r.ms[a];
    o->ms.clear();
    for (size_t i = a; i < b; i++) o->ms.push_back(r.ms[i] - r.ms[a]);
    o->bits.assign(r.bits.begin() + static_cast<std::ptrdiff_t>(a), r.bits.begin() + static_cast<std::ptrdiff_t>(b));
    o->vfos.clear();
    for (const auto& [row, js] : r.vfos) {
        if (row >= static_cast<int>(b)) break;
        const int at = std::max(0, row - static_cast<int>(a));
        if (at == 0) o->vfos.clear();
        o->vfos.push_back({at, js});
    }
    const size_t N = static_cast<size_t>(r.n);
    o->lv.assign(r.lv.begin() + static_cast<std::ptrdiff_t>(a * N), r.lv.begin() + static_cast<std::ptrdiff_t>(b * N));
    return true;
}
// a chunk cut to [lo, hi): itself when it is wholly inside, null when none of it is
BlobPtr cut_blob(const BlobPtr& b, int64_t lo, int64_t hi) {
    if (b->t0 >= lo && b->t1 <= hi) return b;
    Rows r, o;
    if (!decode(b->data, &r) || !cut_rows(r, lo, hi, &o)) return nullptr;
    return encode(o, b->id);
}

// ============================================================================
// the tap (uWS loop thread) and the queue to the writer
// ============================================================================
struct Tuning {
    double center = 0, lo = 0, hi = 0, f0 = 0, step = 0;
    float gain = 0;
    int marker = 0, n = 0;
    bool operator==(const Tuning&) const = default;
};
struct Vfo {
    int id = 0, bw = 0, dig = 0;
    int64_t hz = 0;
    DemodulatorMode mode{};
    bool sq = false;
    float sql = 0;
    std::string plugin;
    bool operator==(const Vfo&) const = default;
};
struct Line {
    int64_t ms = 0;
    int rate = 0;                                  // 0: not a line but a job
    bool ram = false;
    std::shared_ptr<const Tuning> tu;
    std::shared_ptr<const std::string> vf;         // the VFO list's JSON
    uint32_t bits = 0;
    std::vector<uint8_t> lv;
    std::function<void()> job;
};
std::mutex q_mu;
std::condition_variable q_cv;
std::deque<Line> q_lines;                          // lines and jobs in the order they were made
size_t q_n = 0;                                    // ... the lines among them
bool q_stop = false;
// the store's line being made (q_mu)
struct Acc {
    bool any = false;
    int64_t ms = 0;                                // its last tick
    std::shared_ptr<const Tuning> tu;
    std::shared_ptr<const std::string> vf;
    uint32_t bits = 0;
    std::vector<uint8_t> lv;
    int64_t due = 0;                               // (steady ms)
} acc;

void push_line(Line&& l) {   // q_mu held
    if (q_n >= LINES_MAX) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    q_n++;
    q_lines.push_back(std::move(l));
}
void acc_flush() {   // q_mu held
    if (!acc.any) return;
    Line l;
    l.ms = acc.ms;
    l.rate = g_rate.load();
    l.tu = acc.tu;
    l.vf = acc.vf;
    l.bits = acc.bits;
    l.lv.swap(acc.lv);
    acc.any = false;
    push_line(std::move(l));
}
void push_job(std::function<void()> f, bool drop_line = false) {
    {
        std::lock_guard<std::mutex> lk(q_mu);
        if (drop_line) acc.any = false;
        else acc_flush();
        Line l;
        l.job = std::move(f);
        q_lines.push_back(std::move(l));
    }
    q_cv.notify_one();
}

std::string vfos_json(const std::vector<Vfo>& v) {
    std::string s = "[";
    for (const Vfo& d : v) {
        s += std::string(s.size() > 1 ? "," : "") + "{\"id\":" + std::to_string(d.id) + ",\"hz\":" + std::to_string(d.hz) + ",\"bw\":" + std::to_string(d.bw) +
             ",\"mode\":\"" + json_escape(DecimatorManager::demodModeToString(d.mode)) + "\",\"sq\":" + (d.sq ? "true" : "false") + ",\"sql\":" + num(d.sql) +
             ",\"on\":true";
        // (the plugin's id - "dmr" -, Auto detect: "AUTO")
        if (d.dig) s += ",\"dig\":\"" + json_escape(static_cast<dig::Mode>(d.dig) == dig::Mode::PLUGIN ? d.plugin : dig::mode_string(static_cast<dig::Mode>(d.dig), "")) + "\"";
        s += "}";
    }
    return s + "]";
}

// what only the loop thread uses
struct Tap {
    std::shared_ptr<const Tuning> tu;
    std::vector<Vfo> vfos, now;
    std::shared_ptr<const std::string> vf;
    std::vector<uint8_t> lv;
    bool live = false;
    uint64_t frames = 0, frame_hz = 0;             // the last FFT frame seen ...
    int64_t frame_at = 0, astray_at = 0;           // ... and when; since when its frequency is not the display's
} T;

bool tap_gate(const SpectrumSnapshot* s) {
    if (!s || s->independent || multi_tuner_mode() || s->marker == 0xFE || !s->disp[0].valid || s->disp[0].db.size() < 2 || !(s->disp[0].step_hz > 0)) return false;
    if (!g_running.load(std::memory_order_relaxed) || !g_restored.load(std::memory_order_relaxed) || sandboxed()) return false;
    // the FFT's frames: none since a retune (the display holds the reset average), or none any more (heimdall gone):
    // nothing new to record. The first ticks after a retune still show the old tuning's average under the new centre
    if (!fft_data_valid.load(std::memory_order_acquire)) return false;
    const size_t ch = std::min<size_t>(s->marker & 0x7f, MAX_CHANNELS - 1);
    const uint64_t fr = fft_frames_here[ch].load(std::memory_order_acquire), fh = fft_frame_hz[ch].load(std::memory_order_relaxed);
    const int64_t now = steady_ms();
    if (fr != T.frames || fh != T.frame_hz || !T.frame_at) T.frames = fr, T.frame_hz = fh, T.frame_at = now;
    if (now - T.frame_at > STALE_MS) return false;
    const bool astray = fh && std::fabs(static_cast<double>(fh) - s->disp[0].center_hz) > 1000;
    if (!astray) T.astray_at = 0;
    else if (!T.astray_at) T.astray_at = now;
    return !astray || now - T.astray_at > STALE_MS;   // (never for long: the display goes on, so does the recording)
}

void tap_line(const SpectrumSnapshot& s, bool store, bool ram) {
    const SpectrumDisplay& d = s.disp[0];
    // the points: build_spectrum_view's for the whole band and TSPEC_POINTS wanted
    const size_t L = d.db.size(), want = TSPEC_POINTS;
    const size_t pool = std::max({size_t(1), (L + want - 1) / want, (L + want / 2) / want}), n = (L + pool - 1) / pool;
    Tuning tu;
    tu.center = d.center_hz;
    tu.lo = d.f0_hz;
    tu.hi = d.f0_hz + static_cast<double>(L - 1) * d.step_hz;
    tu.f0 = d.f0_hz + (static_cast<double>(pool) - 1.0) / 2.0 * d.step_hz;
    tu.step = d.step_hz * static_cast<double>(pool);
    tu.gain = std::round(d.gain_db * 100.0f) / 100.0f;
    tu.marker = s.marker;
    tu.n = static_cast<int>(n);
    if (!T.tu || !(*T.tu == tu)) T.tu = std::make_shared<const Tuning>(tu);
    T.lv.resize(n);
    constexpr float SCALE = 255.0f / 120.0f;
    const float* src = d.db.data();
    for (size_t j = 0; j < n; j++) {
        const size_t a = j * pool, b = std::min(a + pool, L);
        float m = src[a];
        for (size_t k = a + 1; k < b; k++) m = std::max(m, src[k]);
        const float q = m * SCALE + 0.5f;
        T.lv[j] = static_cast<uint8_t>(q > 0 ? std::min(q, 255.0f) : 0.0f);   // (also a NaN: 0)
    }
    // the VFOs on, and which hear something (a squelch that is off is open)
    T.now.clear();
    uint32_t bits = 0;
    for (const auto& i : decimator_manager.getAllDecimators()) {
        if (!i || !i->enabled || i->being_deleted.load(std::memory_order_relaxed) || T.now.size() >= static_cast<size_t>(MAX_VFOS)) continue;
        Vfo v;
        v.id = i->id;
        v.hz = std::llround(d.center_hz + static_cast<double>(i->frequency_offset_hz.load(std::memory_order_relaxed)));
        v.bw = i->bandwidth_hz.load(std::memory_order_relaxed);
        v.mode = i->demod_mode.load(std::memory_order_relaxed);
        v.sq = i->squelch_enabled.load(std::memory_order_relaxed);
        v.sql = i->squelch_level.load(std::memory_order_relaxed);
        v.dig = i->digital_mode.load(std::memory_order_relaxed);
        if (static_cast<dig::Mode>(v.dig) == dig::Mode::PLUGIN)
            if (const auto dd = i->getDigital()) v.plugin = dd->plugin_id();
        if (!v.sq || i->squelch_open.load(std::memory_order_relaxed)) bits |= 1u << T.now.size();
        T.now.push_back(std::move(v));
    }
    const std::vector<Vfo>* before = nullptr;
    if (!T.vf || T.now != T.vfos) {
        before = &T.now;
        T.vfos.swap(T.now);   // (now: the list before)
        T.vf = std::make_shared<const std::string>(vfos_json(T.vfos));
    }
    std::lock_guard<std::mutex> lk(q_mu);
    const int64_t now = wall_ms(), st = steady_ms();   // (under the lock: `final` - publish())
    if (ram) {
        Line l;
        l.ms = now;
        l.rate = static_cast<int>(1000 / TICK_MS);
        l.ram = true;
        l.tu = T.tu;
        l.vf = T.vf;
        l.bits = bits;
        l.lv = T.lv;
        push_line(std::move(l));
    }
    if (!store) return;
    const int64_t period = 1000 / g_rate.load(std::memory_order_relaxed);
    // a line never mixes two tunings (nor goes on over a pause or a step of the clock): what it has is a line of its own
    if (acc.any && (!(*acc.tu == *T.tu) || now < acc.ms || now - acc.ms > 3 * TICK_MS + period)) {
        acc_flush();
        acc.due = st + period;
    }
    if (!acc.any) {
        acc.any = true;
        acc.lv = T.lv;
        acc.bits = bits;
        if (acc.due < st - period || acc.due > st + period) acc.due = st + period;
    } else {
        for (size_t j = 0; j < n; j++) acc.lv[j] = std::max(acc.lv[j], T.lv[j]);
        // (the list changed within the line: a squelch open before stays open where its VFO is now)
        if (before) {
            uint32_t b = 0;
            for (size_t o = 0; o < before->size(); o++)
                for (size_t k = 0; (acc.bits >> o & 1u) && k < T.vfos.size(); k++)
                    if (T.vfos[k].id == (*before)[o].id) b |= 1u << k;
            acc.bits = b;
        }
        acc.bits |= bits;
    }
    acc.ms = now;
    acc.tu = T.tu;
    acc.vf = T.vf;
    if (period <= TICK_MS || st + TICK_MS / 2 >= acc.due) {
        acc_flush();
        acc.due += period;
        if (acc.due < st) acc.due = st + period;
    }
}

// ============================================================================
// what the keepers hold (k_mu)
// ============================================================================
struct Open {                                      // a chunk being filled
    int64_t id = 0;
    std::shared_ptr<const Tuning> tu;
    std::shared_ptr<const std::string> vf;         // the list in force at its last row
    Rows r;
    int64_t last = 0;                              // the last line's ms (kept after the chunk is closed)
    int64_t at = 0;                                // ... and when it came (steady)
    bool empty() const { return r.ms.empty(); }
};
std::mutex k_mu;
Open k_store, k_ram;
std::deque<BlobPtr> k_pend;                        // closed, not in the database yet
std::deque<BlobPtr> k_mem;                         // the memory's, oldest first
int64_t k_mem_bytes = 0;

// ============================================================================
// the store
// ============================================================================
int64_t scalar(sqlite3* d, const char* sql) {
    int64_t v = 0;
    sqlite3_stmt* st = nullptr;
    if (d && sqlite3_prepare_v2(d, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    if (st) sqlite3_finalize(st);
    return v;
}
std::string text(sqlite3* d, const char* sql) {
    std::string v;
    sqlite3_stmt* st = nullptr;
    if (d && sqlite3_prepare_v2(d, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        if (const unsigned char* c = sqlite3_column_text(st, 0)) v = reinterpret_cast<const char*>(c);
    if (st) sqlite3_finalize(st);
    return v;
}
std::string col_blob(sqlite3_stmt* s, int i) {
    const void* d = sqlite3_column_blob(s, i);
    const int n = sqlite3_column_bytes(s, i);
    return d && n > 0 ? std::string(static_cast<const char*>(d), static_cast<size_t>(n)) : std::string();
}
// a read-only connection for a reader's thread (null: no store, or it cannot be read - *ok false)
struct Ro {
    sqlite3* db = nullptr;
    bool ok = true;
    Ro() {
        if (!g_have_file.load()) return;
        ok = sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK;
        if (ok) sqlite3_busy_timeout(db, 2000);
        else drop();
    }
    void drop() {
        if (db) sqlite3_close(db);
        db = nullptr;
    }
    ~Ro() { drop(); }
    Ro(const Ro&) = delete;
    Ro& operator=(const Ro&) = delete;
};

struct Store {
    sqlite3* db = nullptr;
    sqlite3_stmt *ins = nullptr, *del = nullptr;
    std::string why;

    bool exec(const char* sql) { return db && sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }
    int64_t used_bytes() {
        return std::max<int64_t>(0, (scalar(db, "PRAGMA page_count") - scalar(db, "PRAGMA freelist_count")) * scalar(db, "PRAGMA page_size"));
    }
    static bool valid_id(const std::string& s) {
        return s.size() >= 8 && s.size() <= 64 && s.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
    }
    // another bearing store's lines: set aside (never deleted, never trimmed)
    static bool set_aside(const std::string& other) {
        const std::string id = valid_id(other) ? other : std::string("unknown");
        std::error_code ec;
        std::string to;
        for (int i = 0; i < 1000; i++) {
            to = std::string(DB_STEM) + "." + id + (i ? "." + std::to_string(i) : std::string()) + ".sqlite";
            if (!std::filesystem::exists(to, ec) && !std::filesystem::exists(to + "-wal", ec)) break;
            to.clear();
        }
        if (to.empty()) return false;
        std::filesystem::rename(DB_FILE, to, ec);
        if (ec) return false;
        for (const char* x : {"-wal", "-shm"}) {
            std::error_code e2;
            if (std::filesystem::exists(std::string(DB_FILE) + x, e2)) std::filesystem::rename(std::string(DB_FILE) + x, to + x, e2);
        }
        std::cout << "Timeline spectrum: " << DB_FILE << " belongs to bearing store " << other << " - kept as " << to << ", a new one starts" << std::endl;
        return true;
    }
    bool open(const std::string& store) {
        std::error_code ec;
        if (std::filesystem::exists(DB_FILE, ec)) {
            sqlite3* d = nullptr;
            std::string theirs;
            int fmt = 0;
            if (sqlite3_open_v2(DB_FILE, &d, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK) {
                sqlite3_busy_timeout(d, 2000);
                theirs = text(d, "SELECT value FROM meta WHERE key='store'");
                fmt = std::atoi(text(d, "SELECT value FROM meta WHERE key='format'").c_str());
            }
            if (d) sqlite3_close(d);
            if (fmt > FORMAT) {
                why = std::string(DB_FILE) + " is from a newer kraken_doa: move it away to record the spectrum";
                return false;
            }
            if (!theirs.empty() && theirs != store && !set_aside(theirs)) {
                why = std::string(DB_FILE) + " belongs to another bearing store and cannot be set aside";
                return false;
            }
        }
        // WAL + synchronous NORMAL as the bearing and audio stores: no fsync per commit (SD cards), only at the WAL's
        // checkpoints (4 MB). A crash loses nothing committed, a power cut the last commits, never the file
        const char* schema =
            "PRAGMA page_size=4096;"
            "PRAGMA auto_vacuum=INCREMENTAL;"
            "PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=NORMAL;"
            "PRAGMA secure_delete=FAST;"   // (deleted pages not written over with zeros: SD cards)
            "PRAGMA journal_size_limit=4194304;"
            "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);"
            "CREATE TABLE IF NOT EXISTS chunks(id INTEGER PRIMARY KEY, t INTEGER NOT NULL, t_end INTEGER NOT NULL, n INTEGER NOT NULL,"
            " rate INTEGER NOT NULL, data BLOB NOT NULL);"
            "CREATE INDEX IF NOT EXISTS chunks_t ON chunks(t, t_end);";
        bool ok = sqlite3_open(DB_FILE, &db) == SQLITE_OK;
        if (db) sqlite3_busy_timeout(db, 2000);
        ok = ok && exec(schema);
        if (ok) {
            sqlite3_stmt* st = nullptr;
            ok = sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO meta(key, value) VALUES('store', ?), ('format', ?)", -1, &st, nullptr) == SQLITE_OK;
            if (ok) {
                sqlite3_bind_text(st, 1, store.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 2, std::to_string(FORMAT).c_str(), -1, SQLITE_TRANSIENT);
                ok = sqlite3_step(st) == SQLITE_DONE;
            }
            if (st) sqlite3_finalize(st);
        }
        ok = ok && sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO chunks(id, t, t_end, n, rate, data) VALUES(?,?,?,?,?,?)", -1, &ins, nullptr) == SQLITE_OK &&
             sqlite3_prepare_v2(db, "DELETE FROM chunks WHERE id=?", -1, &del, nullptr) == SQLITE_OK;
        if (!ok) {
            why = std::string("cannot open ") + DB_FILE + ": " + (db ? sqlite3_errmsg(db) : "?");
            close();
            return false;
        }
        why.clear();
        return true;
    }
    void close() {
        for (auto** s : {&ins, &del}) {
            if (*s) sqlite3_finalize(*s);
            *s = nullptr;
        }
        if (db) {
            sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
            sqlite3_close(db);
        }
        db = nullptr;
    }
    bool insert(const Blob& b) {
        sqlite3_reset(ins);
        sqlite3_bind_int64(ins, 1, b.id);
        sqlite3_bind_int64(ins, 2, b.t0);
        sqlite3_bind_int64(ins, 3, b.t1);
        sqlite3_bind_int64(ins, 4, b.rows);
        sqlite3_bind_int64(ins, 5, b.rate);
        sqlite3_bind_blob64(ins, 6, b.data.data(), b.data.size(), SQLITE_STATIC);
        const bool ok = sqlite3_step(ins) == SQLITE_DONE;
        sqlite3_reset(ins);
        sqlite3_clear_bindings(ins);
        return ok;
    }
    bool remove(int64_t id) {
        sqlite3_reset(del);
        sqlite3_bind_int64(del, 1, id);
        const bool ok = sqlite3_step(del) == SQLITE_DONE;
        sqlite3_reset(del);
        return ok;
    }
};

// ============================================================================
// the writer
// ============================================================================
struct Writer {
    Store st;
    int64_t next_id = 1;
    bool sb = false, tried = false, disk_low = false, limit_dirty = false;
    int64_t last_try = 0, last_free = 0;
    std::string werr, logged;
    // what a line takes at the present rate: the closed chunks of the last ten minutes
    struct Sz {
        int64_t at, bytes, rows;
    };
    std::deque<Sz> sizes;
    int sizes_rate = 0;

    int64_t free_bytes() {
        uint64_t fr = 0, tot = 0;
        if (!diskutil::disk_space(".", &fr, &tot)) return INT64_MAX;
        return brec::test_free(static_cast<int64_t>(std::min<uint64_t>(fr, static_cast<uint64_t>(INT64_MAX))));
    }
    void set_err() {
        const std::string e = !st.db && !st.why.empty() ? st.why : disk_low ? std::string("the disk is full: the spectrum is not recorded - free some room") : werr;
        if (e != logged) {
            if (!e.empty()) std::cerr << "Timeline spectrum: " << e << std::endl;
            else std::cout << "Timeline spectrum: " << DB_FILE << " is usable again" << std::endl;
            logged = e;
        }
        std::lock_guard<std::mutex> lk(s_mu);
        if (e != g_st.err) {
            g_st.err = e;
            g_st.ver++;
        }
    }
    // the store opens once the bearing store's id is known, and only when there is something to write or a file of it
    // already (nothing is created for a receiver that never records the spectrum)
    void ensure_open(bool have) {
        if (st.db || sb) return;
        const int64_t ts = steady_ms();
        if (tried && ts - last_try < 10000) return;
        std::error_code ec;
        if (!have && !std::filesystem::exists(DB_FILE, ec)) return;
        const std::string id = bhist::store_id();
        if (id.empty()) return;
        last_try = ts;
        tried = true;
        if (st.open(id)) {
            next_id = std::max(next_id, scalar(st.db, "SELECT IFNULL(MAX(id), 0) + 1 FROM chunks"));
            g_have_file = true;
            limit_dirty = true;
            stats();
        }
        set_err();
    }

    // --- lines -> chunks ----------------------------------------------------------------------------------------
    void close(Open& o, bool ram) {   // k_mu held
        if (o.empty()) return;
        BlobPtr b = encode(o.r, o.id);
        o.r = Rows{};
        o.tu.reset();
        o.vf.reset();
        if (!b) {
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (ram) {
            k_mem_bytes += static_cast<int64_t>(b->data.capacity());
            k_mem.push_back(std::move(b));
            return;
        }
        k_pend.push_back(b);
        note_size(*b);
    }
    void note_size(const Blob& b) {
        if (b.rate != g_rate.load()) return;
        if (sizes_rate != b.rate) sizes.clear();
        sizes_rate = b.rate;
        // (SQLite's own: the row, its index entry, half a page of the last overflow page)
        sizes.push_back({steady_ms(), static_cast<int64_t>(b.data.size()) + 2200, b.rows});
        while (sizes.size() > 1 && steady_ms() - sizes.front().at > 600000) sizes.pop_front();
        int64_t by = 0, n = 0;
        for (const Sz& s : sizes) by += s.bytes, n += s.rows;
        if (n < 20) return;   // (a chunk's own bytes over a few lines only: far too much a line)
        std::lock_guard<std::mutex> lk(s_mu);
        g_st.line_bytes = static_cast<double>(by) / static_cast<double>(std::max<int64_t>(1, n));
    }
    void add(Open& o, Line&& l) {   // k_mu held
        if (l.ms == o.last) l.ms++;   // (never two rows of one ms: a chunk's end is past its last row)
        const int64_t gap = 3000 / l.rate;
        if (!o.empty() && (l.ms < o.last || l.ms - o.last > gap || l.rate != o.r.rate || !(l.tu == o.tu || *l.tu == *o.tu) ||
                           l.ms - o.r.t0 >= (l.ram ? RAM_CHUNK_MS : CHUNK_MS) || (!l.ram && o.r.ms.size() >= static_cast<size_t>(CHUNK_ROWS))))
            close(o, l.ram);
        if (o.empty()) {
            o.id = next_id++;
            o.tu = l.tu;
            o.r.t0 = l.ms;
            o.r.rate = l.rate;
            o.r.n = l.tu->n;
            o.r.tune = "\"center\":" + num(l.tu->center) + ",\"lo\":" + num(l.tu->lo) + ",\"hi\":" + num(l.tu->hi) + ",\"f0\":" + num(l.tu->f0) + ",\"step\":" +
                       num(l.tu->step) + ",\"marker\":" + std::to_string(l.tu->marker) + ",\"gain\":" + num(std::round(static_cast<double>(l.tu->gain) * 100.0) / 100.0);
            o.r.lv.reserve(l.lv.size() * static_cast<size_t>(std::min<int64_t>(CHUNK_ROWS, (l.ram ? RAM_CHUNK_MS : CHUNK_MS) * l.rate / 1000)));
        }
        if (!o.vf || (l.vf != o.vf && *l.vf != *o.vf)) o.r.vfos.push_back({static_cast<int>(o.r.ms.size()), *l.vf});
        o.vf = l.vf;
        o.r.ms.push_back(static_cast<uint32_t>(l.ms - o.r.t0));
        o.r.bits.push_back(l.bits);
        o.r.lv.insert(o.r.lv.end(), l.lv.begin(), l.lv.end());
        o.last = l.ms;
        o.at = steady_ms();
    }
    // a chunk no line has come to for longer than a gap ends (the next one is a new chunk anyway)
    void close_idle() {   // k_mu held
        const int64_t ts = steady_ms();
        for (Open* o : {&k_store, &k_ram})
            if (!o->empty() && ts - o->at > 3000 / o->r.rate + 1000) close(*o, o == &k_ram);
    }
    void trim_mem() {   // k_mu held
        if (sb) return;
        const int64_t from = wall_ms() - ram_keep_ms();
        while (!k_mem.empty() && k_mem.front()->t1 <= from) {
            k_mem_bytes -= static_cast<int64_t>(k_mem.front()->data.capacity());
            k_mem.pop_front();
        }
    }
    void clear_mem() {   // k_mu held
        k_mem.clear();
        k_mem_bytes = 0;
        k_ram = Open{};
    }

    // --- the database -------------------------------------------------------------------------------------------
    void check_reserve(bool now) {
        if (!st.db) return;
        const int64_t ts = steady_ms();
        if (!now && ts - last_free < (disk_low ? 1000 : 5000)) return;
        last_free = ts;
        const int64_t fr = free_bytes();
        if (g_by_time.load() && fr < RESERVE_BYTES + DISK_SLACK) limit_dirty = true;
        if ((fr < RESERVE_BYTES) != disk_low) {
            disk_low = !disk_low;
            werr.clear();
            set_err();
        }
    }
    void drop_pend(size_t n) {   // k_mu held
        for (; n && !k_pend.empty(); n--) {
            g_dropped.fetch_add(static_cast<uint64_t>(k_pend.front()->rows), std::memory_order_relaxed);
            k_pend.pop_front();
        }
    }
    void commit() {
        std::vector<BlobPtr> v;
        {
            std::lock_guard<std::mutex> lk(k_mu);
            v.assign(k_pend.begin(), k_pend.end());
            // (the sandbox, or no store yet: what came before it waits - so many at most)
            if (v.empty() || sb || (!st.db && st.why.empty())) return drop_pend(v.size() > PEND_MAX ? v.size() - PEND_MAX : 0);
            if (!st.db || disk_low) return drop_pend(v.size());
        }
        bool ok = st.exec("BEGIN IMMEDIATE");
        for (const auto& b : v) ok = ok && st.insert(*b);
        ok = ok && st.exec("COMMIT");
        if (!ok) {
            werr = std::string("writing ") + DB_FILE + " failed: " + sqlite3_errmsg(st.db);
            st.exec("ROLLBACK");
            check_reserve(true);
        } else {
            werr.clear();
        }
        {
            std::lock_guard<std::mutex> lk(k_mu);
            if (!ok) drop_pend(v.size());
            else k_pend.erase(k_pend.begin(), k_pend.begin() + static_cast<std::ptrdiff_t>(std::min(v.size(), k_pend.size())));
        }
        set_err();
        limit_dirty = true;
        stats();
    }
    void give_back(int64_t limit) {   // free pages past a tenth of the limit
        const int64_t ps = scalar(st.db, "PRAGMA page_size"), fl = scalar(st.db, "PRAGMA freelist_count");
        if (ps <= 0 || fl * ps <= limit / 10) return;
        back_to = limit / 20 / ps;
        back_step();
    }
    int64_t back_to = -1;   // free pages to keep, the rest being given back (-1: nothing to do)
    void back_step() {      // (a part of it each turn of the writer)
        if (back_to >= 0 && (!st.db || !sqspace::give_back(st.db, back_to, 300))) back_to = -1;
    }
    void spare_back() {   // (By time, a tight disk) every free page, a step at a time
        for (int i = 0; i < 400; i++) {
            const int64_t fl = scalar(st.db, "PRAGMA freelist_count");
            if (fl <= 0) break;
            st.exec("PRAGMA incremental_vacuum(256)");
            sqlite3_wal_checkpoint_v2(st.db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
            if (scalar(st.db, "PRAGMA freelist_count") >= fl) break;
        }
    }
    // (By time) the end of what is past the newest keep_h hours of spectrum (ms; 0: nothing is). Read again every 10
    // minutes, or when the hours changed
    int64_t own_at = 0, own_h = 0, own_ms = 0;
    int64_t own_cut() {
        const int64_t h = g_keep_h.load(), ts = steady_ms();
        if (h <= 0) return 0;
        if (own_h == h && ts - own_at < 600000) return own_ms;
        own_at = ts, own_h = h, own_ms = 0;
        const int64_t keep = h * 3600000;
        if (scalar(st.db, "SELECT t_end FROM chunks ORDER BY t DESC LIMIT 1") - scalar(st.db, "SELECT t FROM chunks ORDER BY t LIMIT 1") <= keep) return 0;
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(st.db, "SELECT t, t_end FROM chunks ORDER BY t DESC", -1, &q, nullptr) == SQLITE_OK)
            for (int64_t sum = 0; !own_ms && sqlite3_step(q) == SQLITE_ROW;) {
                if (sum >= keep) own_ms = sqlite3_column_int64(q, 1);
                sum += std::max<int64_t>(0, sqlite3_column_int64(q, 1) - sqlite3_column_int64(q, 0));
            }
        if (q) sqlite3_finalize(q);
        return own_ms;
    }
    // the limit: the oldest chunks go until the used bytes are under TRIM_TO of it - or, By time, those that end before
    // the cut (baud's bound(), with its floors: the newest PROTECT_MS, what a zip being written on still takes)
    void bound() {
        if (!st.db || !limit_dirty || sb) return;
        limit_dirty = false;
        const bool timed = g_by_time.load(), tight = timed && g_tight.load();
        if (tight) spare_back();
        const int64_t limit = timed ? INT64_MAX : static_cast<int64_t>(g_mb.load() * 1e6);
        const int64_t cut = timed ? std::max(g_keep_cut_ms.load(), own_cut()) : 0;
        int64_t used = st.used_bytes();
        const int64_t target = used > limit ? static_cast<int64_t>(TRIM_TO * static_cast<double>(limit)) : INT64_MAX;
        if (used <= limit && !(cut > 0 && scalar(st.db, "SELECT IFNULL(MIN(t), 0) FROM chunks") < cut)) return;
        const int64_t newest = scalar(st.db, "SELECT t_end FROM chunks ORDER BY t DESC LIMIT 1"), pin = brec::audio_pin_ms();
        const int64_t keep_from = pin > 0 ? std::min(newest - PROTECT_MS, pin) : newest - PROTECT_MS;
        bool any = false;
        for (int pass = 0; pass < TRIM_BATCHES; pass++) {
            std::vector<int64_t> ids;
            int64_t est = 0;
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(st.db, "SELECT id, t_end, length(data) FROM chunks ORDER BY t LIMIT ?", -1, &q, nullptr) == SQLITE_OK) {
                sqlite3_bind_int(q, 1, TRIM_BATCH);
                while (sqlite3_step(q) == SQLITE_ROW) {
                    const int64_t te = sqlite3_column_int64(q, 1);
                    if (te > keep_from || !(used - est > target || (cut > 0 && te <= cut))) break;
                    ids.push_back(sqlite3_column_int64(q, 0));
                    est += sqlite3_column_int64(q, 2);
                }
            }
            if (q) sqlite3_finalize(q);
            if (ids.empty()) break;
            bool ok = st.exec("BEGIN IMMEDIATE");
            for (int64_t id : ids) ok = ok && st.remove(id);
            ok = ok && st.exec("COMMIT");
            if (!ok) {
                st.exec("ROLLBACK");
                break;
            }
            any = true;
            used = st.used_bytes();
            if (pass + 1 == TRIM_BATCHES) limit_dirty = true;   // (the next pass goes on)
        }
        if (!any) return;
        if (tight) spare_back();
        else give_back(timed ? std::max<int64_t>(used, 1) : limit);
        stats();
    }
    void stats() {
        int64_t by = 0, a = 0, b = 0;
        if (st.db) {
            by = st.used_bytes();
            a = scalar(st.db, "SELECT t FROM chunks ORDER BY t LIMIT 1");
            b = scalar(st.db, "SELECT t_end FROM chunks ORDER BY t DESC LIMIT 1");
            if (!a) by = 0;   // (an empty store's own pages are not the recording's)
        }
        std::lock_guard<std::mutex> lk(s_mu);
        g_st.bytes = by;
        g_st.oldest_s = a / 1000;
        g_st.newest_s = b / 1000;
    }

    // --- deletions ----------------------------------------------------------------------------------------------
    void delete_everything() {
        {
            std::lock_guard<std::mutex> lk(k_mu);
            k_pend.clear();
            k_store = Open{};
            clear_mem();
        }
        ensure_open(false);
        std::error_code fec;
        if (st.db || std::filesystem::exists(DB_FILE, fec)) {
            // the file itself goes: at once whatever its size (rows deleted: every page of it read and written) - also one
            // that can't be opened (damaged, no room). Held by a reader (Windows): the rows
            g_have_file = false;
            st.close();
            std::error_code ec;
            std::filesystem::remove(DB_FILE, ec);
            for (const char* x : {"-wal", "-shm"}) {
                std::error_code e2;
                if (!ec) std::filesystem::remove(std::string(DB_FILE) + x, e2);
            }
            tried = false;
            st.why.clear();
            set_err();
            if (ec) {
                ensure_open(false);
                if (st.exec("DELETE FROM chunks")) give_back(1);
            }
        }
        stats();
        std::cout << "Timeline spectrum: every recording deleted" << std::endl;
        st_changed();
    }
    // a recording's delete, a step: 1 more to do, 0 done, 2 not now (no store yet), -1 failed (*err)
    int delete_step(int64_t a, int64_t b, std::string* err, baud::SpanJob* j) {
        {
            std::lock_guard<std::mutex> lk(k_mu);
            if (!k_store.empty() && k_store.r.t0 < b && k_store.last >= a) close(k_store, false);
            if (!k_ram.empty() && k_ram.r.t0 < b && k_ram.last >= a) close(k_ram, true);
            std::deque<BlobPtr> kept;
            k_mem_bytes = 0;
            for (const BlobPtr& m : k_mem) {
                const bool in = m->t0 < b && m->t1 > a;
                for (const BlobPtr& p : {in ? cut_blob(m, INT64_MIN, a) : m, in ? cut_blob(m, b, INT64_MAX) : BlobPtr()})
                    if (p) k_mem_bytes += static_cast<int64_t>(p->data.capacity()), kept.push_back(p);
                j->removed = j->removed || in;
            }
            k_mem.swap(kept);
        }
        ensure_open(false);
        commit();
        if (!st.db) {
            std::error_code ec;
            return st.why.empty() && std::filesystem::exists(DB_FILE, ec) ? 2 : 0;   // (no file: nothing stored)
        }
        const int64_t t0 = steady_ms();
        int rc = 1;
        while (rc == 1 && steady_ms() - t0 < DEL_STEP_MS) {
            std::vector<BlobPtr> v;
            sqlite3_stmt* q = nullptr;
            bool ok = sqlite3_prepare_v2(st.db, "SELECT id, t, t_end, n, rate, CASE WHEN t >= ?1 AND t_end <= ?2 THEN NULL ELSE data END FROM chunks"
                                                " WHERE t > ?1 - 61000 AND t < ?2 AND t_end > ?1 ORDER BY t LIMIT 8", -1, &q, nullptr) == SQLITE_OK;
            if (ok) {
                sqlite3_bind_int64(q, 1, a);
                sqlite3_bind_int64(q, 2, b);
                int r;
                while ((r = sqlite3_step(q)) == SQLITE_ROW) {
                    auto x = std::make_shared<Blob>();
                    x->id = sqlite3_column_int64(q, 0);
                    x->t0 = sqlite3_column_int64(q, 1);
                    x->t1 = sqlite3_column_int64(q, 2);
                    x->rows = sqlite3_column_int64(q, 3);
                    x->rate = sqlite3_column_int(q, 4);
                    x->data = col_blob(q, 5);
                    v.push_back(x);
                }
                ok = r == SQLITE_DONE;
            }
            if (q) sqlite3_finalize(q);
            if (ok && v.empty()) rc = 0;
            ok = ok && (v.empty() || st.exec("BEGIN IMMEDIATE"));
            for (const auto& x : v) {
                ok = ok && st.remove(x->id);
                if (x->data.empty()) continue;   // (wholly inside)
                for (const BlobPtr& p : {cut_blob(x, INT64_MIN, a), cut_blob(x, b, INT64_MAX)}) {
                    if (!p || !ok) continue;
                    Blob y = *p;
                    y.id = next_id++;
                    ok = st.insert(y);
                }
            }
            ok = ok && (v.empty() || st.exec("COMMIT"));
            if (!ok) {
                *err = std::string("the spectrum store could not be changed (") + sqlite3_errmsg(st.db) + ")";
                st.exec("ROLLBACK");
                rc = -1;
            } else if (!v.empty()) {
                j->removed = true;
            }
        }
        if (disk_low) spare_back();
        else if (rc == 0) give_back(g_by_time.load() ? std::max<int64_t>(1, st.used_bytes()) : static_cast<int64_t>(g_mb.load() * 1e6));
        j->longest_ms = std::max(j->longest_ms, steady_ms() - t0);
        stats();
        if (rc <= 0) st_changed();
        return rc;
    }

    void publish(int64_t taken_ms, int64_t acc_ms) {
        // `final`: a line comes with the time of its last tick, so nothing later is before the moment the queue was
        // taken, but the store's line being made (acc_ms). Back only with the wall clock
        const int64_t f = std::min(taken_ms, acc_ms), p = g_final.load();
        if (f > p || f < p - 5000) g_final = f;
        bool rec;
        int64_t oldest = 0, newest = 0, rb, rf;
        {
            std::lock_guard<std::mutex> lk(k_mu);
            rec = !k_store.empty() && !disk_low && g_on.load() && steady_ms() - k_store.at <= 3000 / k_store.r.rate + 500;
            if (!k_pend.empty()) oldest = k_pend.front()->t0;
            else if (!k_store.empty()) oldest = k_store.r.t0;
            if (!k_store.empty()) newest = k_store.last;
            rb = k_mem_bytes + static_cast<int64_t>(k_ram.r.lv.capacity());
            rf = !k_mem.empty() ? k_mem.front()->t0 : k_ram.empty() ? 0 : k_ram.r.t0;
        }
        std::lock_guard<std::mutex> lk(s_mu);
        if (rec != g_st.rec || !rf != !g_st.ram_from) g_st.ver++;
        g_st.rec = rec;
        if (!g_st.oldest_s) g_st.oldest_s = oldest / 1000;
        if (newest) g_st.newest_s = newest / 1000;
        g_st.ram_bytes = rb;
        g_st.ram_from = rf;
    }

    void run() {
        name_thread("tspec-store");
        for (bool stop = false; !stop;) {
            std::deque<Line> q;
            int64_t taken, am;
            {
                std::unique_lock<std::mutex> lk(q_mu);
                q_cv.wait_for(lk, std::chrono::milliseconds(200), [] { return q_stop || q_lines.size() > q_n; });
                q.swap(q_lines);
                q_n = 0;
                stop = q_stop;
                am = acc.any ? acc.ms : INT64_MAX;
                taken = wall_ms();
            }
            sb = sandboxed() && !stop;
            for (Line& l : q) {
                if (l.job) {
                    l.job();
                    continue;
                }
                std::lock_guard<std::mutex> lk(k_mu);
                add(l.ram ? k_ram : k_store, std::move(l));
            }
            bool have;
            {
                std::lock_guard<std::mutex> lk(k_mu);
                close_idle();
                if (stop) close(k_store, false);
                trim_mem();
                have = !k_pend.empty();
            }
            ensure_open(have);
            check_reserve(false);
            commit();
            bound();
            back_step();
            publish(taken, am);
        }
        st.close();
        g_have_file = false;
    }
};
Writer* g_writer = nullptr;   // (never deleted: a late status call may still read the status)
std::thread w_thr, r_thr;

// ============================================================================
// the lines of a span: both keepers' chunks put together
// ============================================================================
struct Piece {
    int64_t t0 = 0, t1 = 0;      // the part taken: the rows of [t0, t1)
    bool whole = true;           // ... which is the chunk as it is
    int64_t id = 0, bytes = 0;   // blob null: in the database
    int rate = 1;
    BlobPtr blob;
};
struct Span {
    int64_t t0, t1;
};
// the chunks of [a, b) in time order: first's all of them, second's only where first has none (first may be null)
std::vector<Piece> join(const std::vector<Piece>& first, const std::vector<Piece>& second) {
    std::vector<Span> cover;   // (disjoint, ascending)
    std::vector<Span> v;
    for (const Piece& p : first) v.push_back({p.t0 - 1000 / p.rate + TICK_MS / 2, p.t1});   // (a line stands for the ticks since the one before)
    std::sort(v.begin(), v.end(), [](const Span& x, const Span& y) { return x.t0 < y.t0; });
    for (const Span& s : v) {
        if (!cover.empty() && s.t0 - cover.back().t1 <= COVER_GAP_MS) cover.back().t1 = std::max(cover.back().t1, s.t1);
        else cover.push_back(s);
    }
    std::vector<Piece> out = first;
    for (const Piece& p : second) {
        int64_t at = p.t0;
        auto part = [&](int64_t a, int64_t b) {
            if (b <= a) return;
            Piece x = p;
            x.whole = p.whole && a == p.t0 && b == p.t1;
            x.t0 = a;
            x.t1 = b;
            out.push_back(std::move(x));
        };
        for (const Span& c : cover) {
            if (c.t1 <= at) continue;
            if (c.t0 >= p.t1) break;
            part(at, c.t0);
            at = std::max(at, c.t1);
        }
        part(at, p.t1);
    }
    std::stable_sort(out.begin(), out.end(), [](const Piece& x, const Piece& y) { return x.t0 < y.t0; });
    return out;
}
Piece mem_piece(const BlobPtr& b) {
    Piece p;
    p.t0 = b->t0;
    p.t1 = b->t1;
    p.id = b->id;
    p.bytes = static_cast<int64_t>(b->data.size());
    p.rate = b->rate;
    p.blob = b;
    return p;
}
// what each keeper has of [a, b): the store's (its chunks not written yet and the one being filled too), the memory's.
// The keepers' own first, the database after: a chunk written in between is known by its id. false: not readable
bool gather(sqlite3* db, int64_t a, int64_t b, bool want_store, bool want_ram, std::vector<Piece>* store, std::vector<Piece>* ram) {
    Rows os, om;
    int64_t osid = 0, omid = 0;
    std::vector<int64_t> have;
    {
        std::lock_guard<std::mutex> lk(k_mu);
        auto hit = [&](int64_t t0, int64_t t1) { return t0 < b && t1 > a; };
        if (want_store) {
            for (const BlobPtr& p : k_pend) {
                have.push_back(p->id);
                if (hit(p->t0, p->t1)) store->push_back(mem_piece(p));
            }
            if (!k_store.empty()) {
                have.push_back(k_store.id);
                if (hit(k_store.r.t0, k_store.r.t1())) os = k_store.r, osid = k_store.id;
            }
        }
        if (want_ram) {
            for (const BlobPtr& p : k_mem)
                if (hit(p->t0, p->t1)) ram->push_back(mem_piece(p));
            if (!k_ram.empty() && hit(k_ram.r.t0, k_ram.r.t1())) om = k_ram.r, omid = k_ram.id;
        }
    }
    if (osid)
        if (const BlobPtr p = encode(os, osid, true)) store->push_back(mem_piece(p));
    if (omid)
        if (const BlobPtr p = encode(om, omid, true)) ram->push_back(mem_piece(p));
    if (!want_store || !db) return true;
    sqlite3_stmt* q = nullptr;
    int rc = SQLITE_ERROR;
    if (sqlite3_prepare_v2(db, "SELECT id, t, t_end, length(data), rate FROM chunks WHERE t > ?1 - 61000 AND t < ?2 AND t_end > ?1 ORDER BY t", -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, a);
        sqlite3_bind_int64(q, 2, b);
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            Piece p;
            p.id = sqlite3_column_int64(q, 0);
            p.t0 = sqlite3_column_int64(q, 1);
            p.t1 = sqlite3_column_int64(q, 2);
            p.bytes = sqlite3_column_int64(q, 3);
            p.rate = std::max(1, sqlite3_column_int(q, 4));
            if (std::find(have.begin(), have.end(), p.id) == have.end()) store->push_back(p);
        }
    }
    if (q) sqlite3_finalize(q);
    return rc == SQLITE_DONE;
}
// a piece's bytes (null: nothing in it, or its chunk is gone meanwhile - the limit, a deletion); false: not readable
bool load(sqlite3* db, const Piece& p, BlobPtr* out) {
    BlobPtr b = p.blob;
    if (!b && db) {
        sqlite3_stmt* q = nullptr;
        int rc = SQLITE_ERROR;
        if (sqlite3_prepare_v2(db, "SELECT t, t_end, n, rate, data FROM chunks WHERE id=?", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, p.id);
            if ((rc = sqlite3_step(q)) == SQLITE_ROW) {
                auto x = std::make_shared<Blob>();
                x->id = p.id;
                x->t0 = sqlite3_column_int64(q, 0);
                x->t1 = sqlite3_column_int64(q, 1);
                x->rows = sqlite3_column_int64(q, 2);
                x->rate = sqlite3_column_int(q, 3);
                x->data = col_blob(q, 4);
                b = x;
            }
        }
        if (q) sqlite3_finalize(q);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
    }
    *out = !b || p.whole ? b : cut_blob(b, p.t0, p.t1);
    return true;
}
std::string ksp_head(uint32_t n, int64_t next, int64_t final) {
    std::string s = "KSP1";
    le32(s, n);
    le64(s, next);
    le64(s, final);
    return s;
}

// ============================================================================
// the reader (GET /bearing_spectrum)
// ============================================================================
struct Ask {
    Fetch f;
    std::function<void(int, std::string)> done;
};
std::mutex r_mu;
std::condition_variable r_cv;
std::deque<Ask> r_q;
bool r_stop = false;

void answer(const Ask& k) {
    const int64_t fin = g_final.load();   // (before the keepers are looked at)
    Ro ro;
    std::vector<Piece> store, ram;
    if (!ro.ok || !gather(ro.db, k.f.t0, k.f.t1, k.f.src != Src::RAM, k.f.src != Src::DISK, &store, &ram))
        return k.done(500, "the spectrum store could not be read");
    std::vector<Piece> v = join(ram, store);
    v.erase(std::remove_if(v.begin(), v.end(), [&](const Piece& p) { return p.t0 >= k.f.t1 || p.t1 <= k.f.t0; }), v.end());
    std::string body;
    uint32_t n = 0;
    int64_t next = 0;
    for (const Piece& p : v) {
        // (chunks one over the other - the clock was set back: the next question must begin after this one did)
        if (n && body.size() + static_cast<size_t>(p.bytes) > ANSWER_BYTES && p.t0 > k.f.t0) {
            next = p.t0;
            break;
        }
        BlobPtr b;
        if (!load(ro.db, p, &b)) return k.done(500, "the spectrum store could not be read");
        if (!b) continue;
        le32(body, static_cast<uint32_t>(b->data.size()));
        body += b->data;
        n++;
    }
    k.done(200, ksp_head(n, next, fin) + body);
}
void read_main() {
    name_thread("tspec-read");
    for (;;) {
        Ask k;
        {
            std::unique_lock<std::mutex> lk(r_mu);
            r_cv.wait(lk, [] { return r_stop || !r_q.empty(); });
            if (r_stop) return;
            k = std::move(r_q.front());
            r_q.pop_front();
        }
        answer(k);
    }
}

void delete_job(int64_t a, int64_t b, std::shared_ptr<baud::SpanJob> j) {
    push_job([a, b, j] {
        if (!g_running.load() || !g_writer) {
            if (j->done) j->done(2, "stopping");
            return;
        }
        if (sandboxed()) {
            if (j->done) j->done(2, "a playback runs");
            return;
        }
        std::string err;
        const int r = g_writer->delete_step(a, b, &err, j.get());
        if (r == 1) delete_job(a, b, j);   // (behind the writer's own work)
        else if (j->done) j->done(r == 0 ? 0 : r == 2 ? 2 : 1, r == 2 ? std::string("the spectrum store is not open yet") : err);
    });
}

}  // namespace

// ============================================================================
// the interface
// ============================================================================
bool rate_ok(int n) { return n == 1 || n == 2 || n == 5 || n == 10 || n == 20; }

void start() {
    if (g_running.exchange(true)) return;
    q_stop = r_stop = false;
    g_writer = new Writer;
    w_thr = std::thread([] { g_writer->run(); });
    r_thr = std::thread(read_main);
}
void stop() {
    if (!g_running.exchange(false)) return;
    {
        std::lock_guard<std::mutex> lk(q_mu);
        acc_flush();
        q_stop = true;
    }
    q_cv.notify_all();
    if (w_thr.joinable()) w_thr.join();
    {
        std::lock_guard<std::mutex> lk(r_mu);
        r_stop = true;
    }
    r_cv.notify_all();
    if (r_thr.joinable()) r_thr.join();
}

void tap(const SpectrumSnapshot* snap) {
    const bool store = g_on.load(std::memory_order_relaxed), ram = g_ram.load(std::memory_order_relaxed);
    if (!store && !ram) return;
    if (!tap_gate(snap)) {
        if (T.live) {   // (what the line being made has is a line)
            std::lock_guard<std::mutex> lk(q_mu);
            acc_flush();
        }
        T.live = false;
        return;
    }
    T.live = true;
    tap_line(*snap, store, ram);
}

void set_enabled(bool on) {
    (void)sandboxed();
    if (g_on.exchange(on) == on) return;
    st_changed();
    if (!on) push_job([] {   // (its last lines written now, not at the end of a gap)
        std::lock_guard<std::mutex> lk(k_mu);
        if (g_writer) g_writer->close(k_store, false);
    });
}
bool enabled() { return g_on.load(); }
bool set_max_mb(double mb) {
    if (!is_finite_value(mb) || mb < MIN_MB || mb > MAX_MB) return false;
    (void)sandboxed();
    if (g_mb.exchange(mb) != mb) {
        st_changed();
        push_job([] { if (g_writer) g_writer->limit_dirty = true; });
    }
    return true;
}
bool set_rate(int n) {
    if (!rate_ok(n)) return false;
    (void)sandboxed();
    {
        std::lock_guard<std::mutex> lk(q_mu);
        if (g_rate.load() == n) return true;
        acc_flush();   // (the line so far is one of the old rate)
        g_rate = n;
    }
    st_changed();
    return true;
}
void set_ram(bool on) {
    (void)sandboxed();
    if (g_ram.exchange(on) == on) return;
    st_changed();
    if (!on) push_job([] {
        std::lock_guard<std::mutex> lk(k_mu);
        if (g_writer) g_writer->clear_mem();
    });
}
bool delete_all() {
    if (sandboxed()) return false;
    push_job([] {
        if (g_writer) g_writer->delete_everything();
        g_deletions++;
    }, true);
    return true;
}
void set_time_rule(bool by_time, int64_t cut_ms, bool tight, int64_t keep_h) {
    const bool c = g_tight.exchange(by_time && tight) != (by_time && tight);
    const bool a = g_by_time.exchange(by_time) != by_time;
    cut_ms = by_time ? std::max<int64_t>(0, cut_ms) : 0;
    keep_h = by_time ? std::max<int64_t>(0, keep_h) : 0;
    const bool b = g_keep_cut_ms.exchange(cut_ms) != cut_ms, d = g_keep_h.exchange(keep_h) != keep_h;
    if (a || b || c || d || (by_time && tight)) push_job([] { if (g_writer) g_writer->limit_dirty = true; });
}
void settings_restored() {
    if (!playback::active()) g_restore_gen.fetch_add(1);
    g_restored = true;
}

std::string status_json() {
    const double mb = g_mb.load();
    const int rate = g_rate.load();
    std::lock_guard<std::mutex> lk(s_mu);
    g_st.sent = g_st.ver;
    const double line = g_st.line_bytes > 0 ? g_st.line_bytes : LINE_BYTES_GUESS;
    std::ostringstream o;
    o << "{\"on\":" << (g_on.load() ? "true" : "false") << ",\"mb\":" << std::llround(mb) << ",\"rate\":" << rate << ",\"ram\":" << (g_ram.load() ? "true" : "false")
      << ",\"bytes\":" << g_st.bytes << ",\"oldest\":" << g_st.oldest_s << ",\"newest\":" << g_st.newest_s << ",\"rec\":" << (g_st.rec ? "true" : "false")
      << ",\"h_bytes\":" << std::llround(line * rate * 3600) << ",\"final\":" << g_final.load() << ",\"ram_bytes\":" << g_st.ram_bytes << ",\"ram_from\":"
      << g_st.ram_from << ",\"dropped\":" << g_dropped.load();
    if (!g_st.err.empty()) o << ",\"err\":\"" << json_escape(g_st.err) << "\"";
    o << "}";
    return o.str();
}
bool status_changed() {
    std::lock_guard<std::mutex> lk(s_mu);
    return g_st.ver != g_st.sent;
}

bool parse_fetch(const std::string& t0, const std::string& t1, const std::string& src, Fetch* f, std::string* err) {
    auto num64 = [](const std::string& s, int64_t* v) {
        const auto r = std::from_chars(s.data(), s.data() + s.size(), *v);
        return !s.empty() && r.ec == std::errc() && r.ptr == s.data() + s.size() && *v >= 0 && *v < 100000000000000LL;
    };
    if (!num64(t0, &f->t0) || !num64(t1, &f->t1) || f->t1 <= f->t0) *err = "t0 and t1: epoch ms, t0 before t1";
    else if (f->t1 - f->t0 > FETCH_MAX_MS) *err = "at most 6 hours at a time";
    else if (src.empty() || src == "auto") f->src = Src::AUTO;
    else if (src == "disk") f->src = Src::DISK;
    else if (src == "ram") f->src = Src::RAM;
    else *err = "src: auto, disk or ram";
    return err->empty();
}
bool fetch(const Fetch& f, std::function<void(int, std::string)> done) {
    if (!g_running.load()) return false;
    {
        std::lock_guard<std::mutex> lk(r_mu);
        if (r_stop || r_q.size() >= FETCH_Q_MAX) return false;
        r_q.push_back({f, std::move(done)});
    }
    r_cv.notify_one();
    return true;
}

std::string file_name(int64_t t0_ms) {
    std::time_t t = static_cast<std::time_t>(t0_ms / 1000);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char b[64];
    std::snprintf(b, sizeof b, "spectrum/spectrum_%04d%02d%02dT%02d%02d%02dZ.ksp", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return b;
}
bool next_file(int64_t* pos, int64_t b_ms, File* f, std::string* err, const std::atomic<bool>* cancel) {
    *f = File{};
    std::string body;
    uint32_t n = 0;
    while (!n && *pos < b_ms) {
        // the next hour that holds anything (a jump over the empty ones)
        const int64_t at = first_ms_from(*pos);
        if (!at || at >= b_ms) {
            *pos = b_ms;
            break;
        }
        const int64_t a = std::max(at, *pos), b = std::min(b_ms, a + FILE_MS);
        Ro ro;
        std::vector<Piece> store, ram;
        if (!ro.ok || !gather(ro.db, a, b, true, true, &store, &ram)) {
            *err = "the spectrum store could not be read";
            return false;
        }
        *pos = b;
        for (Piece p : join(store, ram)) {
            if (cancel && cancel->load()) {
                *err = "stopped";
                return false;
            }
            if (p.t0 >= b || p.t1 <= a) continue;
            // (a chunk across an end of this file is cut to it: the next file has the rest)
            if (p.t0 < a) p.t0 = a, p.whole = false;
            if (p.t1 > b) p.t1 = b, p.whole = false;
            if (n && body.size() + static_cast<size_t>(p.bytes) > FILE_BYTES) {
                *pos = p.t0;
                break;
            }
            BlobPtr x;
            if (!load(ro.db, p, &x)) {
                *err = "the spectrum store could not be read";
                return false;
            }
            if (!x) continue;
            le32(body, static_cast<uint32_t>(x->data.size()));
            body += x->data;
            if (!n) f->t0 = x->t0;
            f->t1 = std::max(f->t1, x->t1);
            f->rows += x->rows;
            n++;
        }
    }
    f->chunks = n;
    if (n) f->data = ksp_head(n, 0, 0) + body;
    return true;
}

bool span_bytes(const std::vector<std::pair<int64_t, int64_t>>& spans, std::vector<int64_t>* bytes, const std::atomic<bool>* stop) {
    bytes->assign(spans.size(), 0);
    Ro ro;
    if (!ro.ok) return false;
    for (size_t i = 0; i < spans.size(); i++) {
        if (stop && stop->load()) return false;
        std::vector<Piece> store, ram;
        if (!gather(ro.db, spans[i].first, spans[i].second, true, true, &store, &ram)) return false;
        for (const Piece& p : join(store, ram)) {
            const int64_t a = std::max(p.t0, spans[i].first), b = std::min(p.t1, spans[i].second);
            const int64_t len = std::max<int64_t>(1, p.blob ? p.blob->t1 - p.blob->t0 : p.t1 - p.t0);
            if (b > a) (*bytes)[i] += static_cast<int64_t>(static_cast<double>(p.bytes) * std::min(1.0, static_cast<double>(b - a) / static_cast<double>(len)));
        }
    }
    return true;
}
int64_t first_ms_from(int64_t floor_ms) {
    int64_t v = 0;
    auto take = [&](int64_t t0, int64_t t1) {
        if (t1 > floor_ms && (!v || std::max(t0, floor_ms) < v)) v = std::max<int64_t>(1, std::max(t0, floor_ms));
    };
    {
        std::lock_guard<std::mutex> lk(k_mu);
        for (const BlobPtr& p : k_pend) take(p->t0, p->t1);
        for (const BlobPtr& p : k_mem) take(p->t0, p->t1);
        for (const Open* o : {&k_store, &k_ram})
            if (!o->empty()) take(o->r.t0, o->r.t1());
    }
    Ro ro;
    if (!ro.db) return v;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(ro.db, "SELECT t, t_end FROM chunks WHERE t > ?1 - 61000 AND t_end > ?1 ORDER BY t LIMIT 1", -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, floor_ms);
        if (sqlite3_step(q) == SQLITE_ROW) take(sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1));
    }
    if (q) sqlite3_finalize(q);
    return v;
}
int64_t oldest_s() {
    std::lock_guard<std::mutex> lk(s_mu);
    const int64_t r = g_st.ram_from / 1000;
    return g_st.oldest_s && r ? std::min(g_st.oldest_s, r) : std::max(g_st.oldest_s, r);
}
int64_t deletions() { return g_deletions.load(); }
int64_t oldest_ms() { return first_ms_from(0); }
int64_t final_ms() { return g_final.load(); }

bool delete_span(int64_t a_ms, int64_t b_ms, std::shared_ptr<baud::SpanJob> job) {
    if (!g_running.load()) return false;
    delete_job(a_ms, b_ms, std::move(job));
    return true;
}
bool store_writable(std::string* why) {
    if (!g_have_file.load()) return true;
    sqlite3* db = nullptr;
    const bool ok = sqlite3_open_v2(DB_FILE, &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK && sqlite3_db_readonly(db, "main") == 0;
    if (!ok && why) *why = std::string("the spectrum store (") + DB_FILE + ") cannot be written - make it and its folder writable, then Delete";
    if (db) sqlite3_close(db);
    return ok;
}
int64_t stored_bytes() {
    std::lock_guard<std::mutex> lk(s_mu);
    return g_st.bytes;
}
bool disk_items(std::vector<std::pair<int64_t, int64_t>>* per_min, int64_t* spare) {
    per_min->clear();
    *spare = 0;
    Ro ro;
    if (!ro.db) return false;
    const int64_t ps = scalar(ro.db, "PRAGMA page_size"), pc = scalar(ro.db, "PRAGMA page_count"), fl = scalar(ro.db, "PRAGMA freelist_count");
    *spare = fl * ps;
    // (as baud::disk_items: pages given back but not yet cut from the file, a WAL past its limit)
    std::error_code ec;
    const auto sz = std::filesystem::file_size(DB_FILE, ec);
    if (!ec) *spare += std::max<int64_t>(0, static_cast<int64_t>(sz) - pc * ps);
    const auto wz = std::filesystem::file_size(std::string(DB_FILE) + "-wal", ec);
    if (!ec) *spare += std::max<int64_t>(0, static_cast<int64_t>(wz) - 4194304);
    const int64_t pin = brec::audio_pin_ms();
    sqlite3_stmt* q = nullptr;
    int rc = SQLITE_ERROR;
    // (a chunk goes when the cut is past its end: counted in the minute it ends in)
    if (sqlite3_prepare_v2(ro.db, "SELECT (t_end - 1) / 60000, SUM(length(data) + 2200) FROM chunks WHERE t_end <= (SELECT t_end FROM chunks ORDER BY t DESC LIMIT 1) - ?1"
                                  " AND t_end <= ?2 GROUP BY 1 ORDER BY 1", -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, PROTECT_MS);
        sqlite3_bind_int64(q, 2, pin > 0 ? pin : INT64_MAX);
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) per_min->push_back({sqlite3_column_int64(q, 0) * 60, sqlite3_column_int64(q, 1)});
    }
    if (q) sqlite3_finalize(q);
    return rc == SQLITE_DONE;
}

}  // namespace tspec
