// The road store: docs/dev/navigation.md section 5 (rules S1 - S18), design
// notes and tests in docs/dev/nav-road-store.md. See include/roads_store.hpp.
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#endif

#include "roads_store.hpp"
#include "roads_fetch.hpp"
#include "roads_preamble.hpp"
#include "config.hpp"
#include "globals.hpp"
#include "geo_address.hpp"
#include "nav_guide.hpp"
#include "networking/websocket_server.hpp"
#include "utils/disk_util.hpp"
#include "utils/fs_compat.hpp"
#include "utils/json_escape.hpp"
#include "utils/log_sanitize.hpp"
#include "utils/platform.hpp"
#include "utils/process.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <climits>
#include <cstdlib>
#include <mach-o/dyld.h>
#endif
#ifndef _WIN32
#include <unistd.h>
#endif

namespace roads {
namespace fs = std::filesystem;
using Json = geo::Json;

namespace {

constexpr const char* DIR = "roads";
// The one `pct` of `preparing` (rule S12): each stage's share of the whole compile, in
// the order of rule I3 (scan, nodes, build, write), as the importer's stages took on New
// Zealand's extract (nav-a1's measurement, 2026-12-20)
constexpr int STAGE_WEIGHTS[4] = {17, 53, 29, 1};
constexpr const char* STAGES[4] = {"scan", "nodes", "build", "write"};
constexpr int64_t BCAST_MIN_MS = 1000;        // progress broadcasts: at most one a second
constexpr int64_t STOP_WAIT_MS = 3000;        // a stopped importer is killed after this (rules S13, S14)
constexpr size_t OUT_LINE_MAX = 4096;             // an importer's stdout line longer than this is skipped
constexpr size_t READ_CHUNK = 64 * 1024;
constexpr uint64_t UP_HIGH = 16u << 20;       // an upload's queue: the socket paused above this ...
constexpr uint64_t UP_LOW = 4u << 20;         // ... and resumed below this
constexpr size_t HEAD_MAX = 4 + 65535;        // an extract's first bytes looked at (rule S4)
constexpr int64_t SILENCE_DEFAULT_S = 1800;   // an importer whose progress stands still this long is stopped
constexpr size_t MAX_JOBS = 256;              // commands queued for the store thread
constexpr int64_t START_DELAY_MS = 5000;      // no compile sooner after the start: a dead receiver's importer may still be ending (rule S9)
constexpr int64_t STOP_GRACE_MS = 1000;       // an importer stopped from outside: this long to see whether the receiver stops too (rule S8)
constexpr int EXEC_FAILED = 127;              // kproc's exit code of a child whose exec failed (Linux, macOS)
const char* const WHY_CANT_START = "Preparing can't start - restart the receiver";

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::string L(std::string_view s) { return sanitize_for_terminal(s.substr(0, 300)); }
std::string in_dir(const std::string& f) { return std::string(DIR) + "/" + f; }
std::string mb(uint64_t b) { return std::to_string((b + 500000) / 1000000) + " MB"; }

bool ends_ci(std::string_view s, std::string_view suf) {
    if (s.size() < suf.size()) return false;
    for (size_t i = 0; i < suf.size(); i++)
        if (std::tolower(static_cast<unsigned char>(s[s.size() - suf.size() + i])) != suf[i]) return false;
    return true;
}

// control characters, the direction controls and invalid UTF-8 removed, trimmed, at most max_chars characters
std::string clean_text(std::string_view s, size_t max_chars) {
    std::string out;
    size_t chars = 0;
    for (size_t i = 0; i < s.size() && chars < max_chars;) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            i++;
            if (c < 0x20 || c == 0x7F) { if (c == '\t') out += ' '; continue; }
            out += static_cast<char>(c);
            chars++;
            continue;
        }
        const size_t n = json_utf8_len(s, i);
        if (n == 0) { i++; continue; }
        if (c == 0xC2 && static_cast<unsigned char>(s[i + 1]) <= 0x9F) { i += n; continue; }   // C1
        if (n == 3 && c == 0xE2) {
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]), c2 = static_cast<unsigned char>(s[i + 2]);
            if ((c1 == 0x80 && ((c2 >= 0xAA && c2 <= 0xAE) || c2 == 0x8E || c2 == 0x8F)) || (c1 == 0x81 && c2 >= 0xA6 && c2 <= 0xA9)) {
                i += n;
                continue;
            }
        }
        out.append(s.substr(i, n));
        chars++;
        i += n;
    }
    size_t b = 0, e = out.size();
    while (b < e && out[b] == ' ') b++;
    while (e > b && out[e - 1] == ' ') e--;
    return out.substr(b, e - b);
}

bool valid_req(std::string_view s) {
    if (s.empty() || s.size() > 32) return false;
    for (char c : s) if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    return true;
}

// YYYY-MM-DD (UTC) of Unix seconds (days from the civil calendar: no gmtime, the same on every platform)
std::string utc_date(int64_t s) {
    int64_t z = (s >= 0 ? s : s - 86399) / 86400 + 719468;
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

// this program's own executable (the importer is this executable in another mode, rule I1). Linux:
// /proc/self/exe itself, not the path it names - a file rebuilt or replaced on disk under a running
// receiver ("... (deleted)") changes nothing, the running executable is started (rule S8)
std::string self_exe() {
#ifdef _WIN32
    std::wstring p(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, p.data(), static_cast<DWORD>(p.size()));
    if (n == 0 || n >= p.size()) return "";
    const int len = WideCharToMultiByte(CP_UTF8, 0, p.data(), static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return "";
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, p.data(), static_cast<int>(n), s.data(), len, nullptr, nullptr);
    return s;
#elif defined(__APPLE__)
    char raw[PATH_MAX], buf[PATH_MAX];
    uint32_t size = sizeof raw;
    if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, buf)) return "";
    return buf;
#else
    return "/proc/self/exe";
#endif
}

// --- the model ------------------------------------------------------------------------------
enum class Job { None, Uploading, Downloading, Queued, Preparing };

struct Region {
    std::string id;
    Job job = Job::None;
    uint64_t job_bytes = 0;   // the extract's length (uploading: announced; queued / preparing: on disk)
    uint64_t qseq = 0;        // the queue's order (rule S3)
    double pct = 0;           // preparing: the one figure, never falling
    int stage = -1;           // preparing: index into STAGES, -1 = none yet
    bool has_file = false;    // <id>.kroads passes rule F3 (ready, also while a newer one is made: rule S7)
    Preamble pre;
    uint64_t gen = 0;
    uint64_t fsize = 0;
    int64_t fmtime = 0;
    bool bad_file = false;    // a <id>.kroads put in by hand that fails rule F3 (rule S11): Delete removes it
    std::string file_why;     // ... and rule F3's sentence for it
    std::string why;          // the last compile's failure: a failed row's sentence; on a ready row its newer
                              // extract's failure (rule S12), until the next upload, a delete or a restart
    bool held = false;        // the importer could not be started: its extract is kept for the next start (rule S8)
    // rule S21: the catalogue's name and id of the road file (name, src: from <id>.name) and of the newer
    // extract on the way (job_name, job_src: <id>.name.next from its placing on); "" = an uploaded file
    std::string name, src, job_name, job_src;
};
// A row with no job and no road file is `failed`; its sentence:
std::string why_of(const Region& r) {
    if (!r.why.empty()) return r.why;
    return r.bad_file ? r.file_why : std::string("Preparing failed");
}

std::mutex g_mu;                      // the model: g_regions, g_up, g_qseq, g_gen
std::map<std::string, Region> g_regions;
uint64_t g_qseq = 0, g_gen = 0;
std::atomic<int64_t> g_free{-1};
std::atomic<bool> g_started{false}, g_stopping{false}, g_changed{false}, g_dirty{false}, g_get_queued{false};

std::mutex g_hook_mu;
std::function<void(const std::string&)> g_hook;

std::mutex g_cache_mu;
std::string g_cached;
uint64_t g_seq = 0;            // (store thread)
int64_t g_last_bcast = 0;      // (store thread)

std::mutex g_jmu;
std::condition_variable g_jcv;
std::deque<std::function<void()>> g_jobs;
std::thread g_thread;

std::mutex g_upth_mu;
std::condition_variable g_upth_cv;
int g_upth_running = 0;        // upload threads still running (stop() waits for them)

const char* state_name(const Region& r) {
    switch (r.job) {
        case Job::Uploading: return "uploading";
        case Job::Downloading: return "downloading";
        case Job::Queued: return "queued";
        case Job::Preparing: return "preparing";
        case Job::None: break;
    }
    return r.has_file ? "ready" : "failed";
}

bool post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lk(g_jmu);
        if (g_jobs.size() >= MAX_JOBS) return false;
        g_jobs.push_back(std::move(fn));
    }
    g_jcv.notify_all();
    return true;
}
void changed() {
    g_changed.store(true);
    g_jcv.notify_all();
}

void call_hook(const std::string& id) {
    std::function<void(const std::string&)> h;
    {
        std::lock_guard<std::mutex> lk(g_hook_mu);
        h = g_hook;
    }
    if (h) {
        try {
            h(id);
        } catch (...) {
            std::cerr << "Road data: the release hook failed for " << L(id) << std::endl;
        }
    }
}

void remove_quiet(const std::string& p) {
    std::error_code ec;
    fs::remove(p, ec);
}
void remove_tree_quiet(const std::string& p) {
    std::error_code ec;
    fs::remove_all(p, ec);
}
uint64_t size_of(const std::string& p) {
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    return ec ? 0 : static_cast<uint64_t>(n);
}
bool exists(const std::string& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

// rule S9's count: <id>.try holds the starts of the compile of the extract there
int read_try(const std::string& id) {
    std::ifstream f(in_dir(id + ".try"), std::ios::binary);
    if (!f) return 0;
    char b[8] = {};
    f.read(b, 4);
    const int n = b[0] >= '0' && b[0] <= '9' ? b[0] - '0' : 0;
    return n;
}
void write_try(const std::string& id, int n) {
    const std::string p = in_dir(id + ".try");
    if (n <= 0) { remove_quiet(p); return; }
    const std::string t = p + ".tmp";
    {
        std::ofstream f(t, std::ios::binary | std::ios::trunc);
        f << n << "\n";
        if (!f) { std::cerr << "Road data: can't write " << L(id) << ".try" << std::endl; return; }
    }
    if (fs_replace(t, p) != 0) {
        std::cerr << "Road data: can't write " << L(id) << ".try: " << std::strerror(errno) << std::endl;
        remove_quiet(t);
    }
}

// rule S21: a downloaded region's catalogue id and name, kept beside its files - <id>.name for the road
// file, <id>.name.next for the extract on the way (from its placing as <id>.osm.pbf until its compile
// ends). Two lines: the catalogue id, the name (both cleaned: no line break in either). The road file's
// format does not change; a region without the file (uploaded, or made by an older build) is named by
// its id
std::string names_path(const std::string& id, bool next) { return in_dir(id + (next ? ".name.next" : ".name")); }
void write_names(const std::string& path, const std::string& src, const std::string& name) {
    const std::string t = path + ".tmp";
    {
        std::ofstream f(t, std::ios::binary | std::ios::trunc);
        f << src << "\n" << name << "\n";
        if (!f) { std::cerr << "Road data: can't write " << L(path) << std::endl; return; }
    }
    if (fs_replace(t, path) != 0) {
        std::cerr << "Road data: can't write " << L(path) << ": " << std::strerror(errno) << std::endl;
        remove_quiet(t);
    }
}
bool read_names(const std::string& path, std::string* src, std::string* name) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string a, b;
    std::getline(f, a);
    std::getline(f, b);
    a = clean_text(a.substr(0, 400), 100);
    b = clean_text(b.substr(0, 400), 100);
    if (a.empty() || b.empty()) return false;
    *src = a;
    *name = b;
    return true;
}

// every file of an attempt to compile <id> (the extract not included)
void remove_attempt(const std::string& id) {
    remove_quiet(in_dir(id + ".kroads.part"));
    remove_quiet(in_dir(id + ".kroads.part.tmp"));
    remove_tree_quiet(in_dir("tmp-" + id));
}

}  // namespace

// --- uploads (declared in the header; the store thread cuts them) -----------------------------
struct Upload {
    std::string id, name;
    uint64_t length = 0;
    std::atomic<uint64_t> got{0};
    // the uWS loop thread only
    std::string head;
    bool head_ok = false, over = false;
    // under mu
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> q;
    uint64_t queued = 0;
    bool finish = false, abort = false;
    std::atomic<bool> client_gone{false};   // ended by the client's side (gone, or its idle limit: rule S32) - rule S33's `cut`
    std::atomic<int64_t> last_ms{0};        // the last byte's time (steady; rule S34)
    std::atomic<bool> replaced{false};      // a new try of the same id took its place (rule S34: no `cut`)
    UploadP prev;                           // the upload it replaced: its thread must end (its part file gone) before this one's opens it
    bool ended = false;                     // its thread has ended (under g_upth_mu)
    std::function<void()> on_drain;
    // the one answer
    std::atomic<bool> answered{false};
    Done done;
};

namespace {
UploadP g_up;   // the one upload in flight (under g_mu)
DownloadP g_dl;   // the one download in flight (under g_mu; rule S23)
struct Cut { std::string id; uint64_t got = 0, of = 0; };
Cut g_cut;        // rule S33: an upload that ended early, said once in the next broadcast (under g_mu)

// --- the state ------------------------------------------------------------------------------
struct Ack {
    std::string req, error;
    bool ok = true;
};

std::string num7(int32_t e7) {
    char b[32];
    std::snprintf(b, sizeof b, "%.7f", static_cast<double>(e7) / 1e7);
    return b;
}

// the row's name and catalogue id (rule S21): the road file's while it is ready, else the newer one's
const std::string& name_of(const Region& r) {
    if (r.has_file) return r.name.empty() ? r.id : r.name;
    return !r.job_name.empty() ? r.job_name : r.name.empty() ? r.id : r.name;
}
const std::string& src_of(const Region& r) { return r.has_file ? r.src : !r.job_src.empty() ? r.job_src : r.src; }

std::string build_body() {
    std::ostringstream o;
    std::vector<const Region*> rs;
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& [k, r] : g_regions) rs.push_back(&r);
    std::sort(rs.begin(), rs.end(), [](const Region* a, const Region* b) {
        const std::string &na = name_of(*a), &nb = name_of(*b);
        return na != nb ? na < nb : a->id < b->id;
    });
    o << "{\"seq\":" << g_seq << ",\"get\":1,\"regions\":[";
    bool first = true;
    for (const Region* r : rs) {
        const std::string st = state_name(*r);
        const bool ready = st == "ready";
        int pct = 0;
        uint64_t bytes = 0;
        if (st == "queued" || st == "preparing") {
            bytes = r->job_bytes;
            if (st == "preparing") pct = static_cast<int>(std::floor(std::clamp(r->pct, 0.0, 99.0)));
        } else if (st == "uploading") {
            bytes = r->job_bytes;   // (the bytes received of the length: the upload's live count)
            if (g_up && g_up->id == r->id && g_up->length) pct = static_cast<int>(std::min<uint64_t>(100, g_up->got.load() * 100 / g_up->length));
        } else if (st == "downloading") {
            const int64_t t = g_dl && g_dl->id == r->id ? g_dl->total.load() : 0;
            bytes = static_cast<uint64_t>(std::max<int64_t>(0, t));
            if (t > 0) pct = static_cast<int>(std::clamp<int64_t>(g_dl->got.load() * 100 / t, 0, 100));
        } else if (ready) {
            pct = 100;
            bytes = r->pre.file_bytes;
        }
        if (!first) o << ',';
        first = false;
        o << "{\"id\":\"" << json_escape(r->id) << "\",\"name\":\"" << json_escape(name_of(*r)) << "\",\"src\":\"" << json_escape(src_of(*r))
          << "\",\"state\":\"" << st
          << "\",\"why\":\"" << (st == "failed" ? json_escape(why_of(*r)) : ready ? json_escape(r->why) : std::string()) << "\",\"pct\":" << pct
          << ",\"stage\":\"" << (st == "preparing" && r->stage >= 0 && r->stage < 4 ? STAGES[r->stage] : "") << "\",\"bytes\":" << bytes
          << ",\"osm_date\":\"" << (ready && r->pre.osm_time_s > 0 ? utc_date(r->pre.osm_time_s) : std::string()) << "\",\"created_ms\":"
          << (ready ? r->pre.created_ms : 0) << ",\"bbox\":[";
        if (ready)
            o << num7(r->pre.min_lat_e7) << ',' << num7(r->pre.min_lon_e7) << ',' << num7(r->pre.max_lat_e7) << ','
              << num7(r->pre.max_lon_e7);
        o << "],\"km\":" << (ready ? (r->pre.metres + 500) / 1000 : 0) << ",\"left\":" << (ready && r->pre.left_hand ? "true" : "false")
          << "}";
    }
    o << "],\"free_bytes\":" << std::max<int64_t>(0, g_free.load()) << ",\"max_regions\":" << ROADS_MAX_REGIONS;
    return o.str();
}

}  // namespace

namespace {
void answer(const UploadP& u, Reply r) {
    if (u->answered.exchange(true)) return;
    if (u->done) u->done(std::move(r));
}
// over: the store or the route ends it (code 0: the client went away, nothing answered)
void cut(const UploadP& u, int code, const std::string& why, bool close = false) {
    {
        std::lock_guard<std::mutex> lk(u->mu);
        u->abort = true;
        u->on_drain = nullptr;
    }
    u->cv.notify_all();
    if (code) answer(u, Reply{code, why, close});
}

void upload_main(UploadP u) {
    const std::string part = in_dir(u->id + ".upload"), final_path = in_dir(u->id + ".osm.pbf");
    if (u->prev) {   // (rule S34: the replaced upload's thread removes the same part file first)
        std::unique_lock<std::mutex> lk(g_upth_mu);
        g_upth_cv.wait_for(lk, std::chrono::seconds(10), [&] { return u->prev->ended; });
        u->prev.reset();
    }
    FILE* f = std::fopen(part.c_str(), "wbx");
    std::string fail;
    int fail_code = 500;
    if (!f) fail = std::string("can't create the file: ") + std::strerror(errno);
    uint64_t written = 0;
    bool aborted = false;
    while (fail.empty()) {
        std::string chunk;
        std::function<void()> drain;
        bool fin = false;
        {
            std::unique_lock<std::mutex> lk(u->mu);
            u->cv.wait(lk, [&] { return !u->q.empty() || u->finish || u->abort; });
            if (u->abort) { aborted = true; break; }
            if (!u->q.empty()) {
                chunk = std::move(u->q.front());
                u->q.pop_front();
            } else {
                fin = u->finish;
            }
        }
        if (!chunk.empty()) {
            if (std::fwrite(chunk.data(), 1, chunk.size(), f) != chunk.size()) {
                fail = errno == ENOSPC ? "the drive is full" : "writing the file failed";
                fail_code = errno == ENOSPC ? 507 : 500;
            }
            written += chunk.size();
            std::lock_guard<std::mutex> lk(u->mu);
            u->queued -= std::min<uint64_t>(u->queued, chunk.size());
            if (u->on_drain && u->queued < UP_LOW) {
                drain = std::move(u->on_drain);
                u->on_drain = nullptr;
            }
        }
        if (drain) drain();
        if (fin) break;
    }
    if (f) {
        if (!aborted && fail.empty() && (std::fflush(f) != 0 || fdatasync(fileno(f)) != 0)) fail = "writing the file failed";
        std::fclose(f);
    }
    if (!aborted && fail.empty() && written != u->length)
        fail = "the upload ended after " + std::to_string(written) + " of " + std::to_string(u->length) + " bytes";
    bool placed = false;
    if (!aborted && fail.empty()) {
        // a cut while the file was being synced (ROADS_DEL, the receiver's stop): nothing is placed - on
        // Windows the delete could not remove the open .upload (the abort flag is set under this lock)
        std::lock_guard<std::mutex> lk(u->mu);
        if (u->abort) aborted = true;
        else if (fs_replace(part, final_path) != 0) fail = std::string("can't put the file in place: ") + std::strerror(errno);
        else placed = true;
    }
    if (placed) {
        remove_quiet(names_path(u->id, true));   // (an uploaded extract has no catalogue name: rule S21)
        fs_fsync_dir(DIR);
    }
    if (!placed) remove_quiet(part);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(u->id);
        // (a row ROADS_DEL took away, or one that is not this upload's any more: not touched)
        if (it != g_regions.end() && it->second.job == Job::Uploading && g_up == u) {
            Region& r = it->second;
            if (placed) {
                r.job = Job::Queued;
                r.job_bytes = written;
                r.qseq = ++g_qseq;
                r.job_name.clear();
                r.job_src.clear();
            } else {
                r.job = Job::None;   // rule S5 (rule S7: a ready region stays ready)
                if (!r.has_file && !r.bad_file) g_regions.erase(it);
            }
        }
        if (g_up == u) g_up.reset();
        if (aborted && u->client_gone.load() && !u->replaced.load()) g_cut = Cut{u->id, u->got.load(), u->length};   // rule S33
    }
    if (placed) {
        std::cout << "Road data: received " << L(u->id) << " (" << mb(written) << ")" << std::endl;
        answer(u, Reply{200, u->id});
    } else if (!aborted) {
        std::cerr << "Road data: upload of " << L(u->id) << " failed - " << L(fail) << std::endl;
        answer(u, Reply{fail_code, fail});
    } else {
        std::cout << "Road data: upload of " << L(u->id) << (u->replaced.load() ? " replaced by a new try" : " ended early") << std::endl;
    }
    changed();
    {
        std::lock_guard<std::mutex> lk(g_upth_mu);
        g_upth_running--;
        u->ended = true;
    }
    g_upth_cv.notify_all();
}
}  // namespace

// --- the importer (the store thread) -----------------------------------------------------------
namespace {

struct Child {
    std::unique_ptr<kproc::Process> p;
    std::string id;
    int64_t t0 = 0, last_adv = 0;
    std::string line;
    bool skipping = false;           // a line past OUT_LINE_MAX: dropped up to its newline
    bool err_active = false;
    uint64_t err_bytes = 0;
    std::string err_last;            // the last stderr line (cut), for the log of a failure
    std::string err_line;
    std::string error_sentence;      // its `error` line (rule I4)
    bool out_eof = false, err_eof = false;
    int stage = -1, stage_pct = -1;
    int try_before = 0;
};
std::unique_ptr<Child> g_child;
int64_t g_silence_ms = SILENCE_DEFAULT_S * 1000;

void feed_line(Child& c, std::string_view l) {
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    if (l.starts_with("progress ")) {
        std::string_view rest = l.substr(9);
        const size_t sp = rest.find(' ');
        if (sp == std::string_view::npos) return;
        const std::string_view sname = rest.substr(0, sp), pv = rest.substr(sp + 1);
        int si = -1;
        for (int i = 0; i < 4; i++) if (sname == STAGES[i]) si = i;
        if (si < 0 || pv.empty() || pv.size() > 12) return;
        // a number 0 - 100: digits, at most one '.', nothing else
        double v = 0, frac = 0, scale = 1;
        bool dot = false, digit = false;
        for (char ch : pv) {
            if (ch == '.' && !dot) { dot = true; continue; }
            if (ch < '0' || ch > '9') return;
            digit = true;
            if (dot) { scale /= 10; frac += (ch - '0') * scale; }
            else v = v * 10 + (ch - '0');
        }
        if (!digit) return;
        v += frac;
        if (!(v >= 0 && v <= 100)) return;
        const int iv = static_cast<int>(v);
        // never back: an earlier stage, or a lower figure within the stage, is ignored
        if (si < c.stage || (si == c.stage && iv <= c.stage_pct)) return;
        c.stage = si;
        c.stage_pct = iv;
        c.last_adv = steady_ms();
        double whole = 0;
        int tot = 0;
        for (int i = 0; i < 4; i++) tot += STAGE_WEIGHTS[i];
        for (int i = 0; i < si; i++) whole += STAGE_WEIGHTS[i];
        whole = (whole + STAGE_WEIGHTS[si] * v / 100.0) * 100.0 / tot;
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(c.id);
        if (it == g_regions.end()) return;
        Region& r = it->second;
        r.stage = std::max(r.stage, si);
        r.pct = std::max(r.pct, std::min(whole, 99.0));
        g_dirty.store(true);
        return;
    }
    if (l.starts_with("error ")) {
        std::string s = clean_text(l.substr(6), 200);
        if (!s.empty()) c.error_sentence = std::move(s);
        return;
    }
    // `done <json>` and anything else: not used (the figures come from the file's preamble)
}

// until its stdout has something, or ms passed (wait_io returns at once on a pipe at its end)
void child_wait(Child& c, int ms) {
    if (c.out_eof) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    else c.p->wait_io(ms, true, false);
}

// what the child wrote so far; true = something came
bool drain_child(Child& c) {
    static thread_local std::vector<char> buf(READ_CHUNK);
    bool any = false;
    c.err_active = false;   // stderr had something this time: look again soon (wait_io watches stdout only)
    for (int round = 0; round < 64; round++) {
        bool got = false;
        const ptrdiff_t n = c.out_eof ? -1 : c.p->read_some(kproc::Stream::Out, buf.data(), buf.size());
        if (n < 0) c.out_eof = true;
        if (n > 0) {
            got = true;
            for (ptrdiff_t i = 0; i < n; i++) {
                const char ch = buf[static_cast<size_t>(i)];
                if (ch == '\n') {
                    if (!c.skipping) feed_line(c, c.line);
                    c.line.clear();
                    c.skipping = false;
                } else if (!c.skipping) {
                    if (c.line.size() >= OUT_LINE_MAX) { c.skipping = true; c.line.clear(); }
                    else c.line += ch;
                }
            }
        }
        const ptrdiff_t e = c.err_eof ? -1 : c.p->read_some(kproc::Stream::Err, buf.data(), buf.size());
        if (e < 0) c.err_eof = true;
        if (e > 0) {
            got = true;
            c.err_bytes += static_cast<uint64_t>(e);
            for (ptrdiff_t i = 0; i < e; i++) {
                const char ch = buf[static_cast<size_t>(i)];
                if (ch == '\n') {
                    if (!c.err_line.empty()) c.err_last = c.err_line;
                    c.err_line.clear();
                } else if (c.err_line.size() < 300) {
                    c.err_line += ch;
                }
            }
        }
        if (e > 0) c.err_active = true;
        if (!got) break;
        any = true;
    }
    return any;
}

// tell it to stop, wait at most STOP_WAIT_MS, then kill it (rules S13, S14)
kproc::ExitStatus stop_child(Child& c) {
    kproc::ExitStatus st;
    c.p->terminate();
    const int64_t end = steady_ms() + STOP_WAIT_MS;
    while (steady_ms() < end) {
        drain_child(c);
        if (c.p->try_wait(&st)) return st;
        child_wait(c, 20);
    }
    c.p->kill();
    st = c.p->wait();
    return st;
}

// a compile failed: a region without a road file is `failed`; one with a road file stays `ready` with
// it (rule S7) and says why its newer extract failed (rule S12)
void set_failed(Region& r, const std::string& why) {
    r.job = Job::None;
    r.why = why;
}

// the receiver is being stopped (its stop signal, a restart, roads::stop()): true as soon as it is,
// false when it was not within wait_ms (the store thread)
bool receiver_stopping(int64_t wait_ms) {
    const int64_t end = steady_ms() + wait_ms;
    for (;;) {
        if (g_stopping.load() || !running.load()) return true;
        if (steady_ms() >= end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// an importer that ended as told to stop: exit 5 (rule I4), or SIGTERM / SIGINT / SIGHUP (Windows: the
// console's Ctrl+C / close, 0xC000013A) - not by the store's own stop
bool ended_as_stopped(const kproc::ExitStatus& st) {
    if (st.killed_by_us) return false;
    if (st.exited()) return st.code == 5;
    if (!st.signaled()) return false;
    return st.signal == SIGTERM || st.signal == SIGINT
#ifdef SIGHUP
           || st.signal == SIGHUP
#endif
        ;
}

int64_t g_t_start = 0;   // the store thread's start (steady ms)

// the importer could not be started (rule S8): its extract is kept for the next start, the count as
// it was before, the row failed with the sentence (a ready region stays ready and says it)
void cant_start(const std::string& id, int tries, const std::string& detail) {
    std::cerr << "Road data: the importer can't be started for " << L(id) << ": " << L(detail) << " - the extract is kept" << std::endl;
    remove_attempt(id);
    write_try(id, tries);
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_regions.find(id);
    if (it != g_regions.end()) {
        set_failed(it->second, WHY_CANT_START);
        it->second.held = true;
        it->second.pct = 0;
        it->second.stage = -1;
    }
    changed();
}

void start_next() {
    if (g_child || g_stopping.load() || !running.load()) return;
    if (steady_ms() - g_t_start < START_DELAY_MS) return;   // rule S9: a dead receiver's importer may still be ending
    std::string id;
    uint64_t bytes = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        uint64_t best = UINT64_MAX;
        for (auto& [k, r] : g_regions)
            if (r.job == Job::Queued && r.qseq < best) { best = r.qseq; id = k; bytes = r.job_bytes; }
    }
    if (id.empty()) return;
    const std::string extract = in_dir(id + ".osm.pbf");
    const int tries = read_try(id);
    if (tries >= 2) {   // rule S9: not a third time
        remove_quiet(extract);
        remove_quiet(names_path(id, true));
        write_try(id, 0);
        remove_attempt(id);
        std::cerr << "Road data: " << L(id) << " - preparing stopped twice, the extract is removed" << std::endl;
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(id);
        if (it != g_regions.end()) set_failed(it->second, "Preparing stopped twice - add the file again");
        changed();
        return;
    }
    if (!exists(extract)) {   // gone by hand
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(id);
        if (it != g_regions.end()) {
            it->second.job = Job::None;
            if (!it->second.has_file && !it->second.bad_file) g_regions.erase(it);
        }
        changed();
        return;
    }
    remove_attempt(id);
    write_try(id, tries + 1);
    diskutil::mkdirs(in_dir("tmp-" + id));
    uint64_t total = 0, avail = 0;
    int mem = ROADS_IMPORT_MEM_MIN_MB;
    if (platform::mem_info(&total, &avail) && total > 0)
        // an eighth, not more: on a 1 GB Pi 4 that was receiving, a quarter (226 MB) lost samples, 128 MB none
        mem = static_cast<int>(std::clamp<uint64_t>(total / 8 / (1024 * 1024), ROADS_IMPORT_MEM_MIN_MB, ROADS_IMPORT_MEM_MAX_MB));
    std::string exe;
    if (const char* e = std::getenv("KRAKEN_ROADS_IMPORTER"); e && *e) exe = e;
    else exe = self_exe();
    kproc::SpawnOptions o;
    o.argv = {exe, "--roads-import", extract, in_dir(id + ".kroads.part"), "--name", id, "--mem-mb", std::to_string(mem),
              "--tmp", in_dir("tmp-" + id), "--threads", "1", "--stop-with-parent"};
    o.in = kproc::Stdio::Null;
    o.out = kproc::Stdio::Pipe;
    o.err = kproc::Stdio::Pipe;
    o.priority = kproc::Priority::Idle;
    o.kill_tree = true;                       // (Windows: Ctrl-Break reaches it - rule I4's stop)
    o.console = kproc::Console::Share;
    auto c = std::make_unique<Child>();
    c->p = std::make_unique<kproc::Process>();
    c->id = id;
    c->t0 = c->last_adv = steady_ms();
    c->try_before = tries;
    std::string err;
    if (exe.empty() || !c->p->spawn(o, &err)) {
        cant_start(id, tries, exe.empty() ? "no executable" : err);
        return;
    }
    std::cout << "Road data: preparing " << L(id) << " (" << mb(bytes) << ", " << mem << " MB of memory)" << std::endl;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(id);
        if (it != g_regions.end()) {
            it->second.job = Job::Preparing;
            it->second.pct = 0;
            it->second.stage = -1;
        }
    }
    g_child = std::move(c);
    changed();
}

// an importer ended as told to stop, not by the store (rule S8): the receiver is being stopped by the
// same signal (a shutdown, pkill, a closed console) -> rule S14 (the extract kept, the count taken
// back); otherwise a stop in the middle (rule S9): the extract and the count stay, the compile is
// queued again (its next start finds the count: a second such end is the last)
void child_stopped_outside(const kproc::ExitStatus& st) {
    Child& c = *g_child;
    const std::string id = c.id;
    const bool rx_stops = receiver_stopping(STOP_GRACE_MS);
    remove_attempt(id);
    if (rx_stops) write_try(id, c.try_before);
    if (rx_stops)
        std::cout << "Road data: preparing " << L(id) << " stopped with the receiver (" << st.describe()
                  << ") - it starts again at the next start" << std::endl;
    else
        std::cerr << "Road data: preparing " << L(id) << " was stopped from outside (" << st.describe() << ") - it starts again" << std::endl;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(id);
        if (it != g_regions.end()) {
            it->second.job = Job::Queued;   // (its place in the queue kept)
            it->second.pct = 0;
            it->second.stage = -1;
        }
    }
    g_child.reset();
    changed();
}

// the importer has ended (not by the store's own stop)
void child_ended(const kproc::ExitStatus& st, const std::string& forced_why = "") {
    Child& c = *g_child;
    const std::string id = c.id, part = in_dir(id + ".kroads.part"), dest = in_dir(id + ".kroads");
    const int64_t secs = (steady_ms() - c.t0 + 500) / 1000;
    if (forced_why.empty() && ended_as_stopped(st)) {
        child_stopped_outside(st);
        return;
    }
    // its exec failed (posix: kproc's child exits 127 before the program runs; the importer's own codes
    // are 0 - 5): it could not be started (rule S8)
    if (forced_why.empty() && st.exited() && st.code == EXEC_FAILED && c.stage < 0 && c.error_sentence.empty()) {
        const int tries = c.try_before;
        g_child.reset();
        cant_start(id, tries, "exit status 127");
        return;
    }
    Preamble pre;
    std::string fwhy;
    bool ok = forced_why.empty() && st.ok() && exists(part) && preamble_read(part, &pre, &fwhy);
    bool had_file = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(id);
        had_file = it != g_regions.end() && it->second.has_file;
    }
    if (ok) {
        if (had_file) call_hook(id);   // rule S15: before the file is replaced
        if (fs_replace(part, dest) != 0) {
            fwhy = std::string("can't put the file in place: ") + std::strerror(errno);
            ok = false;
            if (had_file) nav::restore_region(id);   // the old file stays: navigation may use it again
        }
        fs_fsync_dir(DIR);
    }
    remove_attempt(id);
    remove_quiet(in_dir(id + ".osm.pbf"));
    write_try(id, 0);
    // rule S21: the new road file's name goes with it; a failed one's goes
    if (ok) {
        if (exists(names_path(id, true))) fs_replace(names_path(id, true), names_path(id, false));
        else remove_quiet(names_path(id, false));
    }
    remove_quiet(names_path(id, true));
    std::string why;
    if (ok) {
        std::cout << "Road data: " << L(id) << " ready in " << secs << " s (" << mb(pre.file_bytes) << ")" << std::endl;
    } else {
        why = !forced_why.empty() ? forced_why : (!st.ok() && !c.error_sentence.empty()) ? c.error_sentence : "Preparing failed";
        std::cerr << "Road data: preparing " << L(id) << " failed after " << secs << " s (" << st.describe()
                  << (fwhy.empty() ? "" : ", road file: " + fwhy) << ") - " << L(why);
        if (!c.err_last.empty()) std::cerr << " - last error output: " << L(c.err_last.substr(0, 200));
        std::cerr << std::endl;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(id);
        if (it != g_regions.end()) {
            Region& r = it->second;
            r.stage = -1;
            r.pct = 0;
            if (ok) {
                r.job = Job::None;
                r.has_file = true;
                r.bad_file = false;
                r.why.clear();
                r.held = false;
                r.name = r.job_name;
                r.src = r.job_src;
                r.job_name.clear();
                r.job_src.clear();
                r.pre = pre;
                r.gen = ++g_gen;
                r.fsize = size_of(dest);
                r.fmtime = fs_mtime_ms(dest);
            } else {
                set_failed(r, why);
                if (!r.has_file) { r.name = r.job_name; r.src = r.job_src; }   // (a failed row keeps the name it had: rule P19)
                r.job_name.clear();
                r.job_src.clear();
            }
        }
    }
    g_child.reset();
    changed();
}

void pump_child() {
    Child& c = *g_child;
    drain_child(c);
    kproc::ExitStatus st;
    if (c.p->try_wait(&st)) {
        // what is left in the pipes (its `error` line): until both are at their end, at most 1 s
        const int64_t end = steady_ms() + 1000;
        while (steady_ms() < end) {
            if (!drain_child(c)) {
                if (c.out_eof && c.err_eof) break;
                child_wait(c, 10);
            }
        }
        if (!c.line.empty() && !c.skipping) feed_line(c, c.line);
        child_ended(st);
        return;
    }
    if (steady_ms() - c.last_adv > g_silence_ms) {
        const kproc::ExitStatus s = stop_child(c);
        child_ended(s, "Preparing made no progress - add the file again");
        return;
    }
    child_wait(c, c.err_active ? 2 : 100);
}

// --- the folder (rule S11; leftovers of rule S9 at start) -----------------------------------
void scan_folder(bool at_start) {
    std::error_code ec;
    struct Ent { std::string name; bool dir; uint64_t size; int64_t mtime; };
    std::vector<Ent> ents;
    try {
        for (fs::directory_iterator it(DIR, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            const std::string n = it->path().filename().string();
            const bool dir = it->is_directory(e2);
            const bool reg = !dir && it->is_regular_file(e2);
            if (!dir && !reg) continue;
            ents.push_back({n, dir, reg ? size_of(in_dir(n)) : 0, reg ? fs_mtime_ms(in_dir(n)) : 0});
        }
    } catch (...) {
        std::cerr << "Road data: the folder " << DIR << " can't be read" << std::endl;
        return;
    }
    if (at_start) {
        std::vector<Ent> keep;
        for (auto& e : ents) {
            const bool left = e.dir ? e.name.starts_with("tmp-")
                                    : (ends_ci(e.name, ".upload") || ends_ci(e.name, ".kroads.part") || ends_ci(e.name, ".tmp"));
            if (!left) { keep.push_back(e); continue; }
            if (e.dir) remove_tree_quiet(in_dir(e.name));
            else remove_quiet(in_dir(e.name));
            std::cout << "Road data: removed the leftover " << L(e.name) << std::endl;
        }
        ents.swap(keep);
        // rule S21's name files without their region's file (a download stopped with the receiver)
        for (auto& e : ents) {
            std::string id;
            bool next = false;
            if (!e.dir && e.name.ends_with(".name.next")) { id = e.name.substr(0, e.name.size() - 10); next = true; }
            else if (!e.dir && e.name.ends_with(".name")) id = e.name.substr(0, e.name.size() - 5);
            if (id.empty() || !valid_id(id) || exists(in_dir(id + (next ? ".osm.pbf" : ".kroads")))) continue;
            remove_quiet(in_dir(e.name));
            std::cout << "Road data: removed the leftover " << L(e.name) << std::endl;
        }
    }
    // road files
    std::map<std::string, const Ent*> kroads;
    for (auto& e : ents)
        if (!e.dir && e.name.size() > 7 && e.name.ends_with(".kroads") && valid_id(e.name.substr(0, e.name.size() - 7)))
            kroads[e.name.substr(0, e.name.size() - 7)] = &e;
    std::vector<std::string> released;
    {
        std::vector<std::string> gone;
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& [id, r] : g_regions)
            if ((r.has_file || r.bad_file) && !kroads.count(id)) gone.push_back(id);
        for (auto& id : gone) {
            Region& r = g_regions[id];
            if (r.has_file) released.push_back(id);
            if (r.has_file && !r.held) r.why.clear();   // (a ready row's "old file kept": no old file now)
            r.has_file = r.bad_file = false;
            if (r.job == Job::None && r.why.empty()) g_regions.erase(id);
        }
    }
    for (auto& id : released) call_hook(id);   // (gone by hand: the router lets go)
    for (auto& [id, e] : kroads) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_regions.find(id);
            if (it != g_regions.end() && (it->second.has_file || it->second.bad_file) && it->second.fsize == e->size &&
                it->second.fmtime == e->mtime)
                continue;
        }
        Preamble pre;
        std::string why;
        const bool good = preamble_read(in_dir(e->name), &pre, &why);
        std::lock_guard<std::mutex> lk(g_mu);
        Region& r = g_regions[id];
        r.id = id;
        r.fsize = e->size;
        r.fmtime = e->mtime;
        if (good) {
            r.has_file = true;
            r.bad_file = false;
            r.pre = pre;
            r.gen = ++g_gen;
            r.file_why.clear();
            if (r.job == Job::None) r.why.clear();
            r.name.clear();
            r.src.clear();
            read_names(names_path(id, false), &r.src, &r.name);   // rule S21
        } else {
            r.has_file = false;
            r.bad_file = true;
            r.file_why = why;
        }
    }
    // extracts: <id>.osm.pbf queued as if uploaded (a file named otherwise is renamed to its S2 id), oldest first
    std::vector<const Ent*> ex;
    for (auto& e : ents)
        if (!e.dir && ends_ci(e.name, ".osm.pbf")) ex.push_back(&e);
    std::sort(ex.begin(), ex.end(), [](const Ent* a, const Ent* b) { return a->mtime != b->mtime ? a->mtime < b->mtime : a->name < b->name; });
    static bool warned_full = false;
    for (const Ent* e : ex) {
        // <id>.osm.pbf is the region <id> (also the store's own files: an id may end in "-latest");
        // another name gets rule S2's id and is renamed to it
        const std::string stem = e->name.size() > 8 ? e->name.substr(0, e->name.size() - 8) : std::string();
        const std::string id = valid_id(stem) && e->name.ends_with(".osm.pbf") ? stem : id_from_name(e->name);
        if (id.empty() || !fs_portable_name(id + ".osm.pbf")) continue;
        const std::string want = id + ".osm.pbf";
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_regions.find(id);
            // (its own extract, or a second file for it; an extract kept after a failed start waits for the next start)
            if (it != g_regions.end() && (it->second.job != Job::None || it->second.held)) continue;
            size_t rows = g_regions.size() - (it != g_regions.end() ? 1 : 0);
            if (rows >= static_cast<size_t>(ROADS_MAX_REGIONS)) {
                if (!warned_full) std::cerr << "Road data: " << ROADS_MAX_REGIONS << " regions - " << L(e->name) << " is left alone" << std::endl;
                warned_full = true;
                continue;
            }
        }
        if (e->name != want) {
            if (exists(in_dir(want))) continue;
            if (fs_replace(in_dir(e->name), in_dir(want)) != 0) continue;
            std::cout << "Road data: " << L(e->name) << " renamed " << L(want) << std::endl;
        }
        std::lock_guard<std::mutex> lk(g_mu);
        Region& r = g_regions[id];
        r.id = id;
        r.job = Job::Queued;
        r.job_bytes = e->size;
        r.qseq = ++g_qseq;
        r.why.clear();
        r.job_name.clear();
        r.job_src.clear();
        if (e->name == want) read_names(names_path(id, true), &r.job_src, &r.job_name);   // rule S21
        std::cout << "Road data: found the extract " << L(want) << " (" << mb(e->size) << ")" << std::endl;
    }
    // a count without its extract
    for (auto& e : ents) {
        if (e.dir || !e.name.ends_with(".try")) continue;
        const std::string id = e.name.substr(0, e.name.size() - 4);
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(id);
        if ((it == g_regions.end() || it->second.job == Job::None) && !exists(in_dir(id + ".osm.pbf"))) remove_quiet(in_dir(e.name));
    }
}

void refresh_free() {
    uint64_t fr = 0, tot = 0;
    if (diskutil::disk_space(DIR, &fr, &tot)) g_free.store(static_cast<int64_t>(std::min<uint64_t>(fr, INT64_MAX)));
}

void publish(const Ack* ack) {
    g_seq++;
    const std::string body = build_body();
    const std::string plain = "{\"roads\":" + body + "}}";
    std::string cut;   // rule S33: once, in this broadcast only (not in a connecting page's copy)
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_cut.id.empty())
            cut = ",\"cut\":{\"id\":\"" + json_escape(g_cut.id) + "\",\"got\":" + std::to_string(g_cut.got) + ",\"of\":" + std::to_string(g_cut.of) + "}";
        g_cut = Cut();
    }
    {
        std::lock_guard<std::mutex> lk(g_cache_mu);
        g_cached = plain;
    }
    if (ack)
        WebSocketServer::broadcast_json_message("{\"roads\":" + body + cut + ",\"ack\":{\"req\":\"" + json_escape(ack->req) + "\",\"ok\":" +
                                                (ack->ok ? "true" : "false") + ",\"error\":\"" + json_escape(ack->error) + "\"}}}");
    else
        WebSocketServer::broadcast_json_message(cut.empty() ? plain : "{\"roads\":" + body + cut + "}}");
    g_last_bcast = steady_ms();
    g_dirty.store(false);
}

// rule S6 for an extract of `length` bytes of region `id` (g_mu held): "" = it may come, else the
// sentence; *need = the free space the drive must have for it now (its length x the factor + the
// reserve, plus what the extracts on the way will still take)
std::string room_locked(const std::string& id, int64_t length, int64_t* need) {
    auto it = g_regions.find(id);
    const size_t rows = g_regions.size() - (it != g_regions.end() ? 1 : 0);
    double later = 0;
    for (auto& [k, r] : g_regions) {
        if (k == id) continue;
        if (r.job == Job::Queued || r.job == Job::Preparing) later += double(r.job_bytes) * (ROADS_SPACE_FACTOR - 1.0);
        else if (r.job == Job::Uploading && g_up && g_up->id == k)
            later += double(g_up->length) * ROADS_SPACE_FACTOR - double(g_up->got.load());
        else if (r.job == Job::Downloading && g_dl && g_dl->id == k)
            later += double(g_dl->total.load()) * ROADS_SPACE_FACTOR - double(g_dl->got.load());
    }
    const double n = double(std::max<int64_t>(0, length)) * ROADS_SPACE_FACTOR + double(ROADS_FREE_RESERVE);
    if (need) *need = static_cast<int64_t>(n + std::max(0.0, later));
    if (rows >= static_cast<size_t>(ROADS_MAX_REGIONS))
        return "The receiver keeps " + std::to_string(ROADS_MAX_REGIONS) + " regions - delete one first";
    const int64_t fr = g_free.load();
    if (fr >= 0) {
        const double avail = double(fr) - std::max(0.0, later);
        if (avail < n) return "Not enough free space: " + mb(uint64_t(std::max(0.0, avail))) + " free, " + mb(uint64_t(n)) + " needed";
    }
    return "";
}

void refuse_ack(const std::string& req, const std::string& why) {
    std::cout << "Road data: refused - " << L(why) << std::endl;
    if (req.empty()) return;   // no usable req: no page waits for this answer (and nothing changed)
    Ack a{req, why, false};
    publish(&a);
}

// ROADS_DEL (rule S13): the newest thing of the region. A road file in use with a newer extract on
// the way over it: only what is on the way goes, the road file stays untouched (no release hook).
// Otherwise the region in any state, every file of it
void cmd_del(const std::string& req, const std::string& id) {
    UploadP up;
    DownloadP dl;
    bool preparing = false, had_file = false, found = false, on_way = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(id);
        found = it != g_regions.end();
        if (found) {
        if (it->second.job == Job::Uploading && g_up && g_up->id == id) up = g_up;
        if (it->second.job == Job::Downloading && g_dl && g_dl->id == id) dl = g_dl;
        preparing = it->second.job == Job::Preparing;
        had_file = it->second.has_file;
        on_way = it->second.job != Job::None;
        }
    }
    if (!found) { refuse_ack(req, "No such region"); return; }
    if (up) {
        cut(up, 409, "Deleted while it was being received");
        std::unique_lock<std::mutex> lk(g_upth_mu);   // its thread removes its file: wait for it (2 s at most)
        g_upth_cv.wait_for(lk, std::chrono::seconds(2), [&] {
            std::lock_guard<std::mutex> l2(g_mu);
            return g_up != up;
        });
    }
    if (dl) {   // rule S25: the request cut, the part file removed - its thread ends within a slice (200 ms)
        dl->cancel.store(true);
        const int64_t end = steady_ms() + 2000;
        bool gone = false;
        while (!gone) {
            {
                std::lock_guard<std::mutex> lk(g_mu);
                gone = g_dl != dl;
            }
            if (gone || steady_ms() >= end) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!gone) {   // (its thread is held up - a drive that takes seconds to sync): rule S38, it touches
                       // nothing of this id from here; the row and the file go without it
            {
                std::lock_guard<std::mutex> fl(dl->fmu);
                dl->abandoned.store(true);
            }
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_dl == dl) g_dl.reset();
            }
            std::cerr << "Road data: the download of " << L(id) << " did not stop within 2 s - it ends by itself and touches nothing of it" << std::endl;
        }
    }
    if (preparing && g_child && g_child->id == id) {
        const kproc::ExitStatus st = stop_child(*g_child);
        std::cout << "Road data: preparing " << L(id) << " stopped (" << st.describe() << ")" << std::endl;
        g_child.reset();
    }
    if (had_file && on_way) {   // the newer extract cancelled: the region is ready again with its road file
        remove_attempt(id);
        for (const char* suf : {".osm.pbf", ".upload", ".try", ".try.tmp", ".name.next"}) remove_quiet(in_dir(id + suf));
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_regions.find(id);
            if (it != g_regions.end()) {
                it->second.job = Job::None;
                it->second.job_name.clear();
                it->second.job_src.clear();
                it->second.pct = 0;
                it->second.stage = -1;
                it->second.why.clear();
                it->second.held = false;
            }
        }
        std::cout << "Road data: the newer file of " << L(id) << " cancelled - its road file stays" << std::endl;
        Ack a{req, "", true};
        publish(&a);
        return;
    }
    if (had_file) call_hook(id);   // rule S15: before the file is deleted
    remove_attempt(id);
    for (const char* suf : {".kroads", ".osm.pbf", ".upload", ".try", ".try.tmp", ".name", ".name.next"}) remove_quiet(in_dir(id + suf));
    if (had_file && exists(in_dir(id + ".kroads"))) {
        // still there (Windows: a route search has it mapped, rule G18): the region stays and navigation may use it again
        nav::restore_region(id);
        Ack a{req, "Can't delete it now - try again", false};
        publish(&a);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_regions.erase(id);
    }
    std::cout << "Road data: deleted " << L(id) << std::endl;
    Ack a{req, "", true};
    publish(&a);
}

void store_main() {
    g_t_start = steady_ms();
    refresh_free();
    scan_folder(true);
    publish(nullptr);
    int64_t last_free = steady_ms();
    for (;;) {
        std::deque<std::function<void()>> jobs;
        {
            std::lock_guard<std::mutex> lk(g_jmu);
            jobs.swap(g_jobs);
        }
        for (auto& j : jobs) {
            try {
                j();
            } catch (const std::exception& e) {
                std::cerr << "Road data: " << L(e.what()) << std::endl;
            } catch (...) {
                std::cerr << "Road data: an error in the store" << std::endl;
            }
        }
        if (g_stopping.load()) break;
        try {
            if (!g_child) start_next();
            if (g_child) pump_child();
        } catch (const std::exception& e) {
            std::cerr << "Road data: " << L(e.what()) << std::endl;
        }
        const int64_t now = steady_ms();
        if (now - last_free >= 1000) {
            refresh_free();
            last_free = now;
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_up || g_dl) g_dirty.store(true);   // (an upload's or a download's count)
        }
        if (g_changed.exchange(false)) publish(nullptr);
        else if (g_dirty.load() && now - g_last_bcast >= BCAST_MIN_MS) publish(nullptr);
        if (!g_child) {
            std::unique_lock<std::mutex> lk(g_jmu);
            g_jcv.wait_for(lk, std::chrono::milliseconds(250), [] { return !g_jobs.empty() || g_stopping.load() || g_changed.load(); });
        }
    }
    // the receiver stops (rule S14): the importer told to stop, killed after 3 s; its count taken back, the extract kept
    if (g_child) {
        const kproc::ExitStatus st = stop_child(*g_child);
        const std::string id = g_child->id;
        remove_attempt(id);
        write_try(id, g_child->try_before);
        std::cout << "Road data: preparing " << L(id) << " stopped for the receiver's stop (" << st.describe()
                  << ") - it starts again at the next start" << std::endl;
        g_child.reset();
    }
}

}  // namespace

// --- public ------------------------------------------------------------------------------
std::string id_from_name(std::string_view name) {
    std::string_view stem;
    if (ends_ci(name, ".osm.pbf")) stem = name.substr(0, name.size() - 8);
    else if (ends_ci(name, ".pbf")) stem = name.substr(0, name.size() - 4);
    else return "";
    if (ends_ci(stem, "-latest")) stem.remove_suffix(7);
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

bool valid_id(std::string_view id) {
    if (id.empty() || id.size() > 48 || id[0] == '.' || id[0] == '-') return false;
    for (char c : id)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return false;
    return true;
}

int sniff_extract(std::string_view h) {
    if (h.size() < 4) return 0;
    const uint32_t n = (uint32_t(uint8_t(h[0])) << 24) | (uint32_t(uint8_t(h[1])) << 16) | (uint32_t(uint8_t(h[2])) << 8) | uint8_t(h[3]);
    if (n == 0 || n >= 65536) return -1;
    if (h.size() < 4 + size_t(n)) return 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(h.data()) + 4;
    const uint8_t* end = p + n;
    auto varint = [&](uint64_t* v) {
        *v = 0;
        for (int sh = 0; sh < 64; sh += 7) {
            if (p >= end) return false;
            const uint8_t b = *p++;
            *v |= uint64_t(b & 0x7F) << sh;
            if (!(b & 0x80)) return true;
        }
        return false;
    };
    bool type_ok = false;
    while (p < end) {
        uint64_t key = 0, v = 0;
        if (!varint(&key)) return -1;
        const unsigned wt = unsigned(key & 7), field = unsigned(key >> 3);
        if (wt == 0) {
            if (!varint(&v)) return -1;
        } else if (wt == 2) {
            if (!varint(&v) || v > uint64_t(end - p)) return -1;
            if (field == 1) type_ok = std::string_view(reinterpret_cast<const char*>(p), size_t(v)) == "OSMHeader";
            p += v;
        } else if (wt == 5) {
            if (end - p < 4) return -1;
            p += 4;
        } else if (wt == 1) {
            if (end - p < 8) return -1;
            p += 8;
        } else {
            return -1;
        }
    }
    return type_ok ? 1 : -1;
}

void start() {
    if (g_started.load()) return;
    if (!diskutil::mkdirs(DIR)) std::cerr << "Road data: the folder " << DIR << " can't be made" << std::endl;
    if (const char* s = std::getenv("KRAKEN_ROADS_SILENCE_S"); s && *s) {
        const long long v = std::atoll(s);
        if (v > 0) g_silence_ms = static_cast<int64_t>(v) * 1000;
    }
    g_stopping.store(false);
    g_started.store(true);
    g_thread = std::thread(store_main);
    fetch::start();
}

void stop() {
    if (!g_started.load()) return;
    UploadP up;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        up = g_up;
    }
    if (up) cut(up, 503, "The receiver is stopping");
    fetch::stop();   // (a download cut: its part file removed; rule S25 - nothing resumes it)
    g_stopping.store(true);
    g_jcv.notify_all();
    if (g_thread.joinable()) g_thread.join();
    {
        std::unique_lock<std::mutex> lk(g_upth_mu);
        g_upth_cv.wait_for(lk, std::chrono::seconds(2), [] { return g_upth_running == 0; });
    }
    g_started.store(false);
    std::cout << "Road data: closed" << std::endl;
}

bool is_command(std::string_view m) { return m.starts_with("ROADS_DEL:") || m == "GET_ROADS" || fetch::is_command(m); }

std::string handle_command(std::string_view m, bool from_page) {
    if (!g_started.load()) return "road data is not running";
    // ROADS_CAT / ROADS_ASK / ROADS_GET (rule S22): the page's own socket, its answer to that page alone
    if (fetch::is_command(m)) return fetch::handle_command(m, from_page, from_page ? WebSocketServer::current_page() : 0);
    if (m == "GET_ROADS") {
        if (!g_get_queued.exchange(true) && !post([] { g_get_queued.store(false); scan_folder(false); publish(nullptr); }))
            g_get_queued.store(false);
        return "";
    }
    Json j;
    const bool parsed = geo::json_parse(std::string(m.substr(m.find(':') + 1)), &j) && j.type == Json::OBJ;
    std::string req;
    if (parsed && valid_req(j.str("req"))) req = j.str("req");
    auto refuse = [&](const std::string& why) {
        post([req, why] { refuse_ack(req, why); });
        return why;
    };
    if (!from_page) return refuse("Only the page's Road data panel can delete road data");
    if (!parsed || req.empty()) return refuse("Bad request");
    const Json* jid = j.get("id");
    if (!jid || jid->type != Json::STR || !valid_id(jid->s)) return refuse("No such region");
    const std::string id = jid->s;
    if (!post([req, id] { cmd_del(req, id); })) return refuse("The receiver is busy - try again");
    return "";
}

std::string state_message() {
    std::lock_guard<std::mutex> lk(g_cache_mu);
    return g_cached;
}

std::vector<ReadyRegion> ready() {
    std::vector<ReadyRegion> out;
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& [id, r] : g_regions)
        if (r.has_file) out.push_back({id, in_dir(id + ".kroads"), r.gen});
    return out;
}

void set_release_hook(std::function<void(const std::string& id)> fn) {
    std::lock_guard<std::mutex> lk(g_hook_mu);
    g_hook = std::move(fn);
}

UploadP upload_begin(std::string_view name, bool has_length, uint64_t length, Done done, Reply* refusal) {
    auto refuse = [&](int code, std::string why) {
        *refusal = Reply{code, std::move(why)};
        std::cout << "Road data: upload refused (" << code << ") - " << L(refusal->body) << std::endl;
        return UploadP();
    };
    // the name (rule S4: <name>.pbf, the stem as an MBTiles upload's: [A-Za-z0-9 ._()-], a letter or digit first, at most 100)
    if (name.size() < 5 || !ends_ci(name, ".pbf")) return refuse(400, "The file name must end in .pbf");
    const std::string_view stem = name.substr(0, name.size() - 4);
    if (stem.size() > 100) return refuse(400, "The file name is too long");
    if (!std::isalnum(static_cast<unsigned char>(stem[0]))) return refuse(400, "The file name must start with a letter or a digit");
    for (char c : stem)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '.' || c == '_' || c == '-' || c == '(' || c == ')'))
            return refuse(400, "The file name may hold letters, digits, space . _ ( ) - only");
    const std::string id = id_from_name(name);
    if (id.empty() || !fs_portable_name(std::string(name)) || !fs_portable_name(id + ".osm.pbf")) return refuse(400, "Not a valid file name");
    if (!has_length) return refuse(411, "The upload needs a length");
    if (!g_started.load() || g_stopping.load()) return refuse(503, "Road data is not running");
    auto u = std::make_shared<Upload>();
    UploadP old;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        // rule S34: a new try of the id that is uploading takes the place of an upload that got no byte
        // for ROADS_UPLOAD_STALE_S (none waiting for the drive, not all of it there); before that 409, and
        // another id's upload 503 as before
        if (g_up && g_up->id == id) {
            bool stale = false;
            {
                std::lock_guard<std::mutex> ul(g_up->mu);
                stale = !g_up->abort && !g_up->finish && g_up->queued == 0 && g_up->got.load() < g_up->length &&
                        steady_ms() - g_up->last_ms.load() >= int64_t(ROADS_UPLOAD_STALE_S) * 1000;
            }
            if (!stale) return refuse(409, "Road data \"" + id + "\" is being added already");
            old = g_up;
            g_up.reset();   // (the checks below as for a new upload: the old one's bytes not counted)
        }
        auto put_back = [&] { if (old) g_up = old; };
        if (g_up) return refuse(503, "Another file is being received - try again when it is done");
        auto it = g_regions.find(id);
        if (!old && it != g_regions.end() && it->second.job != Job::None) return refuse(409, "Road data \"" + id + "\" is being added already");
        // rule S6: this file x the factor + the reserve, against the free space less what the extracts
        // on the way (queued, preparing, a download) will still take; the region count first
        const std::string nofit = room_locked(id, static_cast<int64_t>(std::min<uint64_t>(length, INT64_MAX)), nullptr);
        if (!nofit.empty()) { put_back(); return refuse(nofit.starts_with("The receiver keeps") ? 503 : 507, nofit); }
        if (length < 4) { put_back(); return refuse(415, "Not an OpenStreetMap extract (.osm.pbf)"); }   // (after the checks of the store's state)
        if (old) {
            old->replaced.store(true);
            u->prev = old;
        }
        u->last_ms.store(steady_ms());
        u->id = id;
        u->name = std::string(name);
        u->length = length;
        u->done = std::move(done);
        Region& r = g_regions[id];
        r.id = id;
        r.job = Job::Uploading;
        r.job_bytes = length;
        r.why.clear();   // (a failed row: the new upload takes its place; a ready row's "old file kept" goes)
        r.held = false;
        r.job_name.clear();
        r.job_src.clear();
        g_up = u;
    }
    {
        std::lock_guard<std::mutex> lk(g_upth_mu);
        g_upth_running++;
    }
    // the replaced one: its thread stops (its part file removed, no row touched: g_up is this one), its
    // request answered and its connection closed (rule S5: nothing kept of it)
    if (old) cut(old, 409, "Replaced by a new try", true);
    std::thread(upload_main, u).detach();
    std::cout << "Road data: receiving " << L(id) << " (" << mb(length) << ")" << (old ? " - a new try in place of the stalled one" : "") << std::endl;
    changed();
    return u;
}

bool upload_data(const UploadP& u, std::string_view chunk, bool* pause) {
    *pause = false;
    if (u->over) return false;
    {
        std::lock_guard<std::mutex> lk(u->mu);
        if (u->abort) { u->over = true; return false; }
    }
    const uint64_t got = u->got.load() + chunk.size();
    u->got.store(got);
    if (!chunk.empty()) u->last_ms.store(steady_ms());
    if (got > u->length) {
        u->over = true;
        cut(u, 400, "More data than announced");
        return false;
    }
    if (!u->head_ok && !chunk.empty()) {
        const size_t take = std::min(chunk.size(), HEAD_MAX - u->head.size());
        u->head.append(chunk.substr(0, take));
        const int s = sniff_extract(u->head);
        if (s < 0) {
            u->over = true;
            cut(u, 415, "Not an OpenStreetMap extract (.osm.pbf)");
            return false;
        }
        if (s > 0) {
            u->head_ok = true;
            std::string().swap(u->head);
        }
    }
    if (!chunk.empty()) {
        std::lock_guard<std::mutex> lk(u->mu);
        u->q.emplace_back(chunk);
        u->queued += chunk.size();
        *pause = u->queued >= UP_HIGH;
    }
    u->cv.notify_all();
    return true;
}

void upload_on_drain(const UploadP& u, std::function<void()> f) {
    bool now = false;
    {
        std::lock_guard<std::mutex> lk(u->mu);
        if (u->abort) return;
        if (u->queued < UP_LOW) now = true;
        else u->on_drain = std::move(f);
    }
    if (now && f) f();
}

void upload_finish(const UploadP& u) {
    if (u->over) return;
    u->over = true;
    if (!u->head_ok) {   // the whole body, and still not an extract's start
        cut(u, 415, "Not an OpenStreetMap extract (.osm.pbf)");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(u->mu);
        u->finish = true;
    }
    u->cv.notify_all();
}

void upload_abort(const UploadP& u) {
    u->over = true;
    u->client_gone.store(true);
    cut(u, 0, "");
}

// --- the downloader's side (roads_fetch.cpp; rules S21 - S28) ------------------------------------
std::string room_for(const std::string& id, int64_t length, int64_t* need) {
    std::lock_guard<std::mutex> lk(g_mu);
    return room_locked(id, length, need);
}

std::string download_path(const std::string& id) { return in_dir(id + ".upload"); }

std::string clean_text_of(std::string_view s, size_t max_chars) { return clean_text(s, max_chars); }

void post_ack(const std::string& req, bool ok, const std::string& error) {
    if (!post([req, ok, error] {
            if (!ok) { refuse_ack(req, error); return; }
            Ack a{req, "", true};
            publish(&a);
        }))
        std::cerr << "Road data: the store is busy - an answer was dropped" << std::endl;
}

std::string download_begin(const std::string& req, const DownloadP& d) {
    std::string why;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(d->id);
        if (!g_started.load() || g_stopping.load()) why = "Road data is not running";
        else if (g_dl) why = "A download is already running";
        else if (it != g_regions.end() && it->second.job != Job::None)
            why = "Road data \"" + (it->second.has_file && !it->second.name.empty() ? it->second.name : d->name) + "\" is being added already";
        else why = room_locked(d->id, d->total.load(), nullptr);
        if (why.empty()) {
            Region& r = g_regions[d->id];
            r.id = d->id;
            r.job = Job::Downloading;
            r.job_bytes = static_cast<uint64_t>(std::max<int64_t>(0, d->total.load()));
            r.job_name = d->name;
            r.job_src = d->src;
            r.why.clear();   // (a failed row: the new download takes its place; a ready row's "old file kept" goes)
            r.held = false;
            g_dl = d;
        }
    }
    if (!why.empty()) {
        std::cout << "Road data: download of " << L(d->id) << " refused - " << L(why) << std::endl;
        post_ack(req, false, why);
        return why;
    }
    post_ack(req, true, "");   // (the log line "downloading <id> (N MB)" comes with the size: download_total)
    changed();
    return "";
}

void download_total(const DownloadP& d, int64_t total) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_regions.find(d->id);
    if (g_dl == d && it != g_regions.end() && it->second.job == Job::Downloading) {
        if (it->second.job_bytes == 0 && total > 0) std::cout << "Road data: downloading " << L(d->id) << " (" << mb(static_cast<uint64_t>(total)) << ")" << std::endl;
        it->second.job_bytes = static_cast<uint64_t>(std::max<int64_t>(0, total));
    }
    g_dirty.store(true);
}

void download_end(const DownloadP& d, bool ok, const std::string& why_in) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_dl != d) return;   // (ROADS_DEL gave up waiting for it: the row and the file went without it)
    }
    std::string why = why_in;
    const std::string part = download_path(d->id), final_path = in_dir(d->id + ".osm.pbf");
    bool placed = false;
    {   // rule S38: the files only while the download is still the store's (a Cancel that gave up on it
        // marks it abandoned under this lock)
        std::lock_guard<std::mutex> fl(d->fmu);
        if (!d->abandoned.load()) {
            if (ok && !d->cancel.load()) {
                // from here an upload's path (rule S23): the extract with its name (rule S21), then queued
                write_names(names_path(d->id, true), d->src, d->name);
                if (fs_replace(part, final_path) != 0) {
                    why = std::string("Can't put the file in place: ") + std::strerror(errno);
                    remove_quiet(names_path(d->id, true));
                } else {
                    placed = true;
                    fs_fsync_dir(DIR);
                }
            }
            if (!placed) remove_quiet(part);
        }
    }
    const bool cancelled = !placed && why.empty();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_regions.find(d->id);
        if (g_dl == d && !d->abandoned.load() && it != g_regions.end() && it->second.job == Job::Downloading) {
            Region& r = it->second;
            if (placed) {
                r.job = Job::Queued;
                r.job_bytes = static_cast<uint64_t>(std::max<int64_t>(0, d->got.load()));
                r.qseq = ++g_qseq;
            } else if (cancelled) {
                r.job = Job::None;   // (rule S25: a region that was ready stays ready)
                r.job_name.clear();
                r.job_src.clear();
                if (!r.has_file && !r.bad_file) g_regions.erase(it);
            } else {
                // rule S24: failed with the sentence; a ready region stays ready and says it (rule S26)
                set_failed(r, why);
                if (!r.has_file) { r.name = r.job_name; r.src = r.job_src; }
                r.job_name.clear();
                r.job_src.clear();
            }
        }
        if (g_dl == d) g_dl.reset();
    }
    changed();
}

}  // namespace roads
