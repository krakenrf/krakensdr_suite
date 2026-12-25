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
#include "timeline_spectrum.hpp"
#include "utils/sqlite_space.hpp"
#include "utils/fs_compat.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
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

int64_t test_free(int64_t avail) {
    // (W17) a test switch: KRAKEN_REC_TEST_FREE_MB=<n> - the disk seen as having at most n MB free (read at each call)
    if (const char* t = std::getenv("KRAKEN_REC_TEST_FREE_MB"); t && *t) avail = std::min(avail, std::max<int64_t>(0, std::atoll(t)) << 20);
    // (W24) KRAKEN_REC_TEST_DISK_MB=<n> - a disk of n MB holding only the recordings in the working directory (the
    // bearing_* and timeline_spectrum* files and the archive folder): free = n MB less their bytes
    if (const char* t = std::getenv("KRAKEN_REC_TEST_DISK_MB"); t && *t) {
        int64_t used = 0;
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator(".", ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            const std::string n = it->path().filename().string();
            std::error_code e2;
            if ((n.rfind("bearing_", 0) == 0 || n.rfind("timeline_spectrum", 0) == 0) && it->is_regular_file(e2)) used += static_cast<int64_t>(it->file_size(e2));
        }
        for (auto it = std::filesystem::recursive_directory_iterator("bearing_archive", ec); !ec && it != std::filesystem::recursive_directory_iterator();
             it.increment(ec)) {
            std::error_code e2;
            if (it->is_regular_file(e2)) used += static_cast<int64_t>(it->file_size(e2));
        }
        avail = std::min(avail, std::max<int64_t>(0, (std::max<int64_t>(0, std::atoll(t)) << 20) - used));
    }
    return avail;
}

namespace {

constexpr const char* FILE_NAME = "bearing_recordings.json";
constexpr int64_t FREE_RESERVE = sqspace::RESERVE;   // as the export: a save leaves this much of the disk free

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

struct Rec {
    int64_t id = 0;
    std::string name;      // "" = named by its start (the page prints it)
    int64_t t0 = 0;        // ms, a whole second (0: the first recording - from the oldest data held)
    bool del = false;      // deleted: kept as a tombstone, so its neighbour's span stays what it was
    std::string saved;     // its saved file in doa_recordings ("" none)
    // (round 4, V6) the stores' writing positions when this mark was made - the end of the recording before it: the
    // bearing store's chunk number (and its renumbering count), the audio store's chunk id. -1: not known (a mark of an
    // older program, the first recording's implicit start, a store not open then)
    int64_t kb = -1, ke = -1, ka = -1;
    // (round 5, N1) its delete stopped part way (why, in a person's words; "" not): it stays listed - its span, what
    // is left of it, "partly deleted" - and can be saved, renamed and deleted again; it holds no other recording up.
    // Its delete is tried again at each start (the tick) and at each Delete
    bool part = false;
    std::string part_why;
    bool part_tried = false;   // (memory) tried at this start
    // (W7, 2026-12-18) to be deleted: Delete was pressed while it could not begin (it had not settled, another delete
    // ran or waited, it was being saved) - when (ms; 0 not). Persisted ("delw"): the tick begins it once it is due, with
    // no page open, also after a restart. An older program ignores the member (it keeps the recording, never deletes it)
    int64_t delw = 0;
    std::string del_why;   // (memory) its delete was refused or could not begin - why (until the next Delete / Keep it)
};
struct Pending {           // a delete begun (persisted first: resumed at the next start)
    int64_t id = 0, a = 0, b = 0;   // seconds [a, b)
    bool run = false;      // (memory) its job runs
    bool resume = false;   // (memory) to be begun again by the tick (read at a start, or not begun yet)
    int pct = 0;           // (memory) how far its job is
    bool v2 = false;       // written by a program that marks a delete's beginning in the store (round 5; "v":2)
};
constexpr const char* RESERVE_FILE = "bearing_recordings.reserve";   // (round 4, V2) room for a delete on a full disk
constexpr int64_t RESERVE_SIZE = 4LL << 20;
constexpr size_t MARKS_MAX = 100000;   // a marks file with more is not taken (set aside)
std::atomic<bool> stopping{false};     // (round 4, V8) brec::stop() has run: no new job
std::thread tk_thr;                    // the tick: the marks read once the store is open, a delete resumed
std::mutex tk_mu;
std::condition_variable tk_cv;
std::deque<std::pair<std::string, std::function<void(std::string)>>> tk_delq;   // (tk_mu; round 4, V10) the previews asked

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
    uint64_t xid = 0;               // (W17: a zip export's id in the status' export)
    int64_t rows = 0;               // (W17: a zip export's bearing rows, once known)
};
SaveState sv;
SaveState xv;                       // (W17, 2026-12-21) a zip export's (BRG_HIST_EXPORT ...:zip:) - the same job, its state
                                    // shown as the export's (bhist::export_zip_note), never as rec.save
std::atomic<bool> sv_cancel{false};
std::atomic<bool> sv_running{false};
std::atomic<bool> sv_exp{false};    // (W17) the job running (or the last one) is a zip export
std::thread sv_thr;
// a recording being saved now (not an export's span)
bool saving_rec(int64_t id) { return sv_running.load() && !sv_exp.load() && sv.id == id; }

// what each recording holds, about (the list's "bb" / "ab" / "sb": bytes of bearings, of audio, of spectrum) - figured on a thread of
// its own (size_main) with the stores' own read-only connections, never on the uWS loop: list_json asks for the
// recordings whose figures are missing or stale and sends what it has meanwhile. A figure is for a key - the span's
// held starts (the limits trim the oldest) and its end - and is stale when the key moved, when it was figured before
// sz_epoch (a delete of data since), or for the present recording when it is older than SIZE_EVERY_MS and twenty
// times the last job's time (a large store is not read over and over). A job's result moves the version: the pages
// with the list open ask again
struct Size {
    int64_t kb = 0, ka = 0, kend = 0;   // the key: held start of the bearings, of the audio (ms), its end (-1 present)
    int64_t ks = 0;                     // ... held start of the spectrum (in 10 minutes - the memory's moves every 10 s - and the deletions of everything)
    int64_t bb = -1, ab = -1, sb = -1;  // bytes (-1: not known)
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

int64_t free_bytes(const std::string& dir) {
    std::error_code ec;
    const auto sp = std::filesystem::space(dir, ec);
    if (ec) return test_free(INT64_MAX);
    return test_free(static_cast<int64_t>(sp.available));
}

// the marks file, durably: a temporary file synced, renamed over it, the folder synced. false: not written
// (round 4: a change the file could not take - a full disk - is written again by the tick each second until it can)
bool persist_due = false;
bool persist_locked() {
    std::ostringstream o;
    o << "{\"v\":1,\"store\":\"" << json_escape(store) << "\",\"next\":" << next_id;
    if (pend.id) o << ",\"pending\":{\"op\":\"delete\",\"v\":2,\"id\":" << pend.id << ",\"a\":" << pend.a << ",\"b\":" << pend.b << "}";
    o << ",\"recs\":[";
    for (size_t i = 0; i < recs.size(); i++) {
        const Rec& r = recs[i];
        o << (i ? "," : "") << "\n{\"id\":" << r.id << ",\"name\":\"" << json_escape(r.name) << "\",\"t0\":" << r.t0;
        if (r.del) o << ",\"del\":true";
        if (r.kb >= 0) o << ",\"kb\":" << r.kb << ",\"ke\":" << r.ke;
        if (r.ka >= 0) o << ",\"ka\":" << r.ka;
        if (!r.saved.empty()) o << ",\"saved\":\"" << json_escape(r.saved) << "\"";
        if (r.part && !r.del) o << ",\"part\":\"" << json_escape(r.part_why) << "\"";
        if (r.delw > 0 && !r.del) o << ",\"delw\":" << r.delw;
        o << "}";
    }
    o << "]}\n";
    const std::string s = o.str(), tmp = std::string(FILE_NAME) + ".tmp";
    auto write = [&] {
        FILE* f = std::fopen(tmp.c_str(), "wb");
        if (!f) return false;
        bool ok = std::fwrite(s.data(), 1, s.size(), f) == s.size() && std::fflush(f) == 0 && ::fsync(::fileno(f)) == 0;
        ok = std::fclose(f) == 0 && ok;
        if (ok) ok = fs_replace(tmp, FILE_NAME) == 0;
        if (!ok) std::remove(tmp.c_str());
        return ok;
    };
    bool ok = write();
    if (!ok) {
        // (round 4, V2: a disk too full for the temporary file - the reserve kept for this gives its room, once)
        std::error_code ec;
        if (std::filesystem::remove(RESERVE_FILE, ec)) {
            std::cerr << "Recordings: the disk is full - the reserve " << RESERVE_FILE << " was given up for " << FILE_NAME << std::endl;
            ok = write();
        }
    }
    if (!ok) {
        if (!persist_due) std::cerr << "Recordings: " << FILE_NAME << " could not be written - tried again each second" << std::endl;
        persist_due = true;
        return false;
    }
    fs_fsync_dir(".");
    if (persist_due) std::cout << "Recordings: " << FILE_NAME << " written again" << std::endl;
    persist_due = false;
    return true;
}

// (round 4, V2) the reserve: a file of RESERVE_SIZE kept beside the marks while the disk has room (twice its size and
// the stores' reserve), given up when a marks file cannot be written - a delete on a full disk then still begins
void reserve_keep() {
    std::error_code ec;
    if (std::filesystem::exists(RESERVE_FILE, ec)) return;
    if (free_bytes(".") < RESERVE_SIZE * 2 + FREE_RESERVE) return;
    const std::string tmp = std::string(RESERVE_FILE) + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return;
    std::vector<char> z(1 << 16, 0);
    bool ok = true;
    for (int64_t n = 0; ok && n < RESERVE_SIZE; n += static_cast<int64_t>(z.size())) ok = std::fwrite(z.data(), 1, z.size(), f) == z.size();
    ok = std::fflush(f) == 0 && ::fsync(::fileno(f)) == 0 && ok;
    ok = std::fclose(f) == 0 && ok;
    if (!ok || fs_replace(tmp, RESERVE_FILE) != 0) std::remove(tmp.c_str());
}

void changed_locked() { ver++; }

void begin_delete_locked(bool resumed);
long find_locked(int64_t id);
std::pair<int64_t, int64_t> span_of(size_t i);

// a whole number in [lo, hi] (a JSON number the file holds; anything else: false)
bool as_int(const geo::Json* x, int64_t lo, int64_t hi, int64_t* out) {
    if (!x || x->type != geo::Json::NUM || !is_finite_value(x->n) || x->n != std::floor(x->n) || x->n < static_cast<double>(lo) || x->n > static_cast<double>(hi)) return false;
    *out = static_cast<int64_t>(x->n);
    return true;
}

// the marks of this store: read once its id is known (caller holds mu). A file of another store is set aside; a
// missing one starts with one recording - everything held so far.
// (round 4, V5) Read defensively - a mark is taken only if it makes sense, and a delete is never begun from a file that
// does not: its id a whole number 1 .. 2^53 not seen before; its start a whole second between 2000 and 2100 (0 - "from
// the oldest data held" - only for the first); later than the mark before it (one out of order, overlapping or equal
// is left out); its positions whole numbers >= 0 (else not known). A file of more than MARKS_MAX marks, or one that
// does not parse, is set aside (.bad) and the recordings start again with one present recording. A pending delete is
// honoured only if every mark of the file was taken and it names a listed recording that has ended, with exactly that
// recording's bounds (one that ended less than SETTLE_S ago - the clock set back - waits until it has settled);
// anything else is dropped with one log line. The tick (not a page) begins it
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
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && text.size() <= (64u << 20)) text.append(buf, n);
        std::fclose(f);
    }
    bool ok = false, fixed = false;   // (fixed: marks left out or a pending entry dropped - the file is written again)
    auto set_aside = [](const char* why) {
        std::cerr << "Recordings: " << FILE_NAME << " " << why << " - set aside as " << FILE_NAME << ".bad" << std::endl;
        fs_replace(FILE_NAME, (std::string(FILE_NAME) + ".bad").c_str());
    };
    if (!text.empty()) {
        geo::Json j;
        const geo::Json* a = nullptr;
        if (text.size() > (64u << 20) || !geo::json_parse(text, &j) || j.type != geo::Json::OBJ) {
            set_aside("could not be read");
        } else if (j.str("store") != store) {
            const std::string aside = std::string("bearing_recordings.") + (j.str("store").empty() ? "old" : doa_sanitize_filename(j.str("store"))) + ".json";
            fs_replace(FILE_NAME, aside.c_str());
            std::cout << "Recordings: " << FILE_NAME << " belongs to another store - set aside as " << aside << std::endl;
        } else if (a = j.get("recs"); !a || a->type != geo::Json::ARR || a->a.size() > MARKS_MAX) {
            set_aside(a && a->type == geo::Json::ARR ? "holds too many marks" : "holds no marks");
        } else {
            constexpr int64_t ID_MAX = int64_t{1} << 53, T_MIN = 946684800000LL, T_MAX = 4102444800000LL;   // (2000 .. 2100)
            int64_t nx = 1;
            as_int(j.get("next"), 1, ID_MAX, &nx);
            next_id = nx;
            size_t left_out = 0;
            std::set<int64_t> ids;
            for (const auto& e : a->a) {
                Rec r;
                int64_t v;
                const bool first = recs.empty();
                if (e.type != geo::Json::OBJ || !as_int(e.get("id"), 1, ID_MAX - 1, &r.id) || ids.count(r.id) || !as_int(e.get("t0"), first ? 0 : T_MIN, T_MAX, &r.t0) ||
                    (r.t0 != 0 && r.t0 < T_MIN) || r.t0 % 1000 != 0 || (!first && r.t0 <= recs.back().t0)) {
                    left_out++;
                    continue;
                }
                r.name = clean_name(e.str("name"));
                const geo::Json* d = e.get("del");
                r.del = d && d->type == geo::Json::BOOL && d->b;
                r.saved = doa_sanitize_filename(e.str("saved"));
                if (as_int(e.get("kb"), 0, INT64_MAX / 2, &v)) {
                    r.kb = v;
                    r.ke = as_int(e.get("ke"), 0, INT64_MAX / 2, &v) ? v : 0;
                }
                if (as_int(e.get("ka"), 0, INT64_MAX / 2, &v)) r.ka = v;
                if (const geo::Json* pt = e.get("part"); pt && pt->type == geo::Json::STR && !r.del) {
                    r.part = true;
                    r.part_why = pt->s.substr(0, 400);
                }
                if (!r.del && as_int(e.get("delw"), 1, T_MAX, &v)) r.delw = v;   // (W7)
                ids.insert(r.id);
                recs.push_back(r);
                next_id = std::max(next_id, r.id + 1);
            }
            if (left_out) std::cerr << "Recordings: " << left_out << " mark(s) of " << FILE_NAME << " did not make sense - left out" << std::endl;
            fixed = left_out > 0;
            if (const geo::Json* p = j.get("pending"); p && p->type == geo::Json::OBJ) {
                Pending q;
                const bool shape = p->str("op") == "delete" && as_int(p->get("id"), 1, ID_MAX, &q.id) && as_int(p->get("a"), 0, T_MAX / 1000, &q.a) &&
                                   as_int(p->get("b"), 0, T_MAX / 1000, &q.b);
                const long i = shape && !left_out ? find_locked(q.id) : -1;
                const bool ended = i >= 0 && static_cast<size_t>(i) + 1 < recs.size();
                const bool bounds = ended && span_of(static_cast<size_t>(i)).first == q.a * 1000 && span_of(static_cast<size_t>(i)).second == q.b * 1000;
                if (bounds) {
                    pend = q;
                    int64_t pv = 0;
                    pend.v2 = as_int(p->get("v"), 2, 2, &pv);
                    pend.resume = true;
                } else {
                    fixed = true;
                    std::cerr << "Recordings: the pending delete in " << FILE_NAME << " was dropped - "
                              << (!shape ? "it does not make sense" : left_out ? "the file's marks do not all make sense" : i < 0 ? "it names no listed recording"
                                                                                  : !ended ? "it names the present recording" : "its bounds are not its recording's")
                              << std::endl;
                }
            }
            ok = !recs.empty() && !recs.back().del;
            if (!ok) std::cerr << "Recordings: " << FILE_NAME << " holds no present recording - started again" << std::endl;
            // (W7) the recordings marked to be deleted: as the pending entry, a delete is never begun from a file whose
            // marks do not all make sense (a mark left out widens its neighbour's span) - every mark taken off then; the
            // present recording's (it cannot have one) and the one a pending entry names (that delete goes on) too
            size_t dropped = 0, waiting = 0;
            for (size_t k = 0; ok && k < recs.size(); k++) {
                Rec& r = recs[k];
                if (!r.delw) continue;
                if (left_out || k + 1 == recs.size() || r.id == pend.id) {
                    r.delw = 0;
                    dropped++;
                    fixed = true;
                } else {
                    waiting++;
                }
            }
            if (dropped && left_out)
                std::cerr << "Recordings: " << dropped << " recording(s) marked to be deleted in " << FILE_NAME << " are no longer marked - the file's marks do not all make sense" << std::endl;
            if (waiting) std::cout << "Recordings: " << waiting << " recording(s) wait to be deleted - each once it has settled" << std::endl;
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
    } else if (fixed) {
        // (what was read, kept as it was for a look - the marks file written again with what was taken)
        if (FILE* f = std::fopen((std::string(FILE_NAME) + ".bad").c_str(), "wb")) {
            std::fwrite(text.data(), 1, text.size(), f);
            std::fclose(f);
        }
        persist_locked();
    }
    if (pend.id) std::cout << "Recordings: a delete was cut off - it goes on" << std::endl;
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

// (round 4) a delete's job: the bearing history drives it (stores, audio, archives - in steps); the recording is
// marked deleted only when it says everything is gone. Refused (nothing removed): the recording stays as it was,
// the reason said. Stopped part way (a failure; round 5, N1): the pending entry goes - the recording keeps its place,
// marked partly deleted with the reason (persisted), and holds up nothing else; its Delete goes on with it, and so does
// the next start. The program stopping: the pending entry stays, it goes on at the next start
void begin_delete_locked(bool resumed) {
    const long i = find_locked(pend.id);
    if (i < 0 || static_cast<size_t>(i) + 1 >= recs.size()) {
        pend = Pending{};
        persist_locked();
        return;
    }
    bhist::SpanDel d;
    d.a = pend.a;
    d.b = pend.b;
    // (an older program's pending entry may have begun - no mark of it in the store; a partly deleted one has)
    d.resumed = (resumed && !pend.v2) || recs[static_cast<size_t>(i)].part;
    d.late_s = SETTLE_S;
    const Rec& m = recs[static_cast<size_t>(i) + 1];   // (its end mark)
    if (m.kb >= 0 && m.ke == bhist::write_epoch()) d.kpos = m.kb;
    d.apos = m.ka;
    pend.run = true;
    pend.resume = false;
    pend.pct = 0;
    recs[static_cast<size_t>(i)].part_tried = true;
    del_id = pend.id;
    del_state = "running";
    del_err.clear();
    changed_locked();
    const int64_t pid = pend.id;
    const bool ok = bhist::delete_span(
        d,
        [pid](bhist::SpanEnd e, const std::string& why) {
            {
                std::lock_guard<std::mutex> lk(mu);
                if (pend.id == pid) {
                    pend.run = false;
                    del_id = pid;
                    Rec* rp = nullptr;
                    for (auto& r : recs)
                        if (r.id == pid) rp = &r;
                    if (e == bhist::SpanEnd::done) {
                        if (rp) {
                            rp->del = true;
                            rp->part = false;
                            rp->part_why.clear();
                        }
                        pend = Pending{};
                        persist_locked();   // (not written - a full disk: the pending entry stays, the next start finds nothing left and ends it)
                        del_state = "done";
                        del_err.clear();
                    } else if (e == bhist::SpanEnd::refused) {
                        if (rp) {   // (nothing of it was ever removed: not partly deleted)
                            rp->part = false;
                            rp->part_why.clear();
                            rp->del_why = why;   // (W7: its row says why - the delete may have begun with no one there)
                        }
                        pend = Pending{};
                        persist_locked();
                        del_state = "error";
                        del_err = why;
                    } else if (e == bhist::SpanEnd::failed) {
                        if (rp) {
                            rp->part = true;
                            rp->part_why = why;
                        }
                        pend = Pending{};
                        persist_locked();
                        del_state = "error";
                        del_err = "partly deleted: " + why;
                    } else {
                        pend.resume = true;   // (stopping: the next start goes on)
                    }
                }
                sz_epoch = now_ms();   // (the archives' blocks at its edges went too: every figure again)
                changed_locked();
            }
            tk_cv.notify_all();
            bhist::poke_status();
        },
        [pid](int p) {
            {
                std::lock_guard<std::mutex> lk(mu);
                if (pend.id != pid || pend.pct == p) return;
                pend.pct = p;
            }
            bhist::poke_status();
        });
    if (!ok) {
        // (not now: a playback, or the history is off - the tick begins it again)
        pend.run = false;
        pend.resume = true;
    }
}

// (W7; mu held) an ended recording's delete can begin now as far as it goes: it has settled (what the stores write late
// of it is written) and it is not being saved. (Another delete running or waiting, a playback: the callers' own checks)
bool due_locked(size_t i) {
    return now_ms() >= span_of(i).second + SETTLE_S * 1000 && !saving_rec(recs[i].id);
}

// (mu held) a delete begun now - the pending entry written first (it takes the place of a "to be deleted" mark, in the
// same write), then begin_delete_locked. The one door of a Delete pressed when it can begin and of a marked recording
// the tick begins once it is due (W7). "" begun; else why not - nothing deleted, the mark off, the row says why
std::string begin_now_locked(size_t i) {
    Rec& r = recs[i];
    const auto [a, b] = span_of(i);
    pend = Pending{};
    pend.id = r.id;
    pend.a = a / 1000;
    pend.b = b / 1000;
    pend.v2 = true;
    r.delw = 0;
    r.del_why.clear();
    // (a partly deleted one goes on without it: the file already marks it - its "part", or the pending entry it had if
    // that could not be written either; a full disk is when going on with it matters most)
    if (!persist_locked() && !r.part) {
        pend = Pending{};
        r.del_why = std::string("the recordings' file (") + FILE_NAME + ") could not be written (disk full?) - nothing was deleted";
        changed_locked();
        return r.del_why;
    }
    begin_delete_locked(false);
    return "";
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
    // (W21) an entry of another zip as it is - its compressed bytes copied from in at at, its sizes and CRC known
    bool copy(const std::string& name, uint16_t method, uint32_t crc, uint64_t cs, uint64_t us, FILE* in, int64_t at) {
        E e;
        e.name = name;
        e.off = off;
        e.method = method;
        e.crc = crc;
        e.csize = cs;
        e.usize = us;
        e.z64 = force64 || us >= 0xFFFFFFFFull || cs >= 0xFFFFFFFFull;
        std::string h;
        le32(h, 0x04034b50);
        le16(h, e.z64 ? 45 : 20);
        le16(h, 0x0800);
        le16(h, method);
        le16(h, dtime);
        le16(h, ddate);
        le32(h, crc);
        le32(h, e.z64 ? 0xFFFFFFFFu : static_cast<uint32_t>(cs));
        le32(h, e.z64 ? 0xFFFFFFFFu : static_cast<uint32_t>(us));
        le16(h, static_cast<uint32_t>(name.size()));
        le16(h, e.z64 ? 20 : 0);
        h += name;
        if (e.z64) {
            le16(h, 0x0001);
            le16(h, 16);
            le64(h, us);
            le64(h, cs);
        }
        if (!put(h)) return false;
        es.push_back(e);
        if (seek64(in, at) != 0) return false;
        std::vector<char> b(1 << 20);
        for (uint64_t left = cs; left;) {
            const size_t k = static_cast<size_t>(std::min<uint64_t>(left, b.size()));
            if (std::fread(b.data(), 1, k, in) != k || !put(b.data(), k)) return false;
            left -= k;
        }
        return true;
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


std::string mb_text(int64_t b) {
    char t[32];
    std::snprintf(t, sizeof t, "%.0f MB", static_cast<double>(b) / 1e6 + 0.4999);
    return t;
}

void save_set(const std::function<void(SaveState&)>& f) {
    const bool e = sv_exp.load();
    SaveState x;
    {
        std::lock_guard<std::mutex> lk(mu);
        f(e ? xv : sv);
        if (e) x = xv;
        else changed_locked();
    }
    if (e) bhist::export_zip_note(x.xid, x.state, x.pct, x.rows, x.bytes, x.err);   // (W17: a zip export's state is the export's)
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
    // false: cancelled / timed out (cancel: the save job's flag, or (W21) the append's)
    bool take(T* out, int64_t timeout_ms, const std::atomic<bool>* cancel = &sv_cancel) {
        std::unique_lock<std::mutex> lk(m);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!got) {
            if (cv.wait_until(lk, std::min(until, std::chrono::steady_clock::now() + std::chrono::milliseconds(200))) == std::cv_status::timeout &&
                (cancel->load() || std::chrono::steady_clock::now() >= until))
                return false;
        }
        *out = std::move(v);
        got = false;
        return true;
    }
};

// (round 4, V7) a time stamp before this is a clock that was not set (a Pi without a clock chip, booted with none):
// the implicit first recording's shown start and its file's name come from the first data at or after it
constexpr int64_t REAL_FROM_MS = 1577836800000LL;   // 2020-01-01
int64_t real_start_ms() {
    int64_t v = 0;
    for (const int64_t t : {bhist::first_s_from(REAL_FROM_MS / 1000) * 1000, baud::first_ms_from(REAL_FROM_MS), tspec::first_ms_from(REAL_FROM_MS)})
        if (t && (!v || t < v)) v = t;
    return v;
}

// (round 4, V4) an audio file's name in the zip: unique by construction - its track and its first second - and true:
// the track's own frequency and the decimators it was on ("audio/track12_415.6348MHz_D0_20261216T050331Z.opus")
std::string part_name(int64_t track, double freq, const std::vector<int>& decs, int64_t first_ms) {
    char f[48];
    std::snprintf(f, sizeof f, "%.4fMHz", freq / 1e6);
    std::string d;
    for (size_t i = 0; i < decs.size(); i++) d += (i ? "+" : "_D") + std::to_string(decs[i]);
    std::string t = utc_compact(first_ms);   // (YYYYmmdd-HHMMSS)
    if (t.size() > 8) t[8] = 'T';
    return "audio/track" + std::to_string(track) + "_" + f + d + "_" + t + "Z.opus";
}

struct Part {   // one Ogg file of the zip
    int64_t track = 0;
    double freq = 0;
    std::vector<int> decs;   // (the decimators it was on in the span)
    std::string name;
    uint64_t total = 0;
    int64_t audio_ms = 0;
    std::vector<std::pair<int64_t, int64_t>> runs;
    baud::Fetch f;                        // (planned for its size and runs, then let go: opened again when written -
    std::shared_ptr<baud::OggStream> s;   //  one plan in memory at a time, ~40 bytes a stored second of audio)
};

// an audio file planned by the audio store's reader (baud::ogg_open), waited for here: cancel ends the wait
struct Opened {
    int code = 0;   // (0: busy / no answer - msg says)
    std::string msg, name;
    uint64_t total = 0;
    std::shared_ptr<baud::OggStream> s;
};
void ogg_open_wait(const baud::Fetch& f, Opened* r, const std::atomic<bool>* cancel) {
    auto h = std::make_shared<Hand<Opened>>();
    bool asked = false;
    for (int i = 0; i < 300 && !asked && !cancel->load(); i++) {   // (round 4, V8: a cancel, a stop end the wait)
        asked = baud::ogg_open(f, [h](int code, std::string msg, std::string fn, uint64_t total, std::shared_ptr<baud::OggStream> s) {
            h->give(Opened{code, std::move(msg), std::move(fn), total, std::move(s)});
        });
        if (!asked) std::this_thread::sleep_for(std::chrono::milliseconds(100));   // (503: busy)
    }
    if (!asked) {
        r->msg = "the audio store is busy - try again";
        return;
    }
    if (!h->take(r, 600000, cancel)) {
        r->code = 0;
        r->msg = "the audio store did not answer";
    }
}

// the Timeline's spectrum in the zip (docs/dev/timeline-spectrum.md, section 6): its files written one after the other
struct SpecFile {   // one .ksp file of the zip (the manifest's "spectrum")
    std::string name;
    int64_t t0 = 0, t1 = 0, rows = 0, chunks = 0, bytes = 0;
};
// a name no entry has: its first second's - a later one when that is taken (two files begun in one second)
std::string spec_name(int64_t t0_ms, const std::set<std::string>& names) {
    std::string n = tspec::file_name(t0_ms);
    for (int k = 1; k < 100000 && names.count(n); k++) n = tspec::file_name(t0_ms + k * 1000LL);
    return n;
}
SpecFile spec_file(const tspec::File& f, std::set<std::string>* names) {
    SpecFile s;
    s.name = spec_name(f.t0, *names);
    names->insert(s.name);
    s.t0 = f.t0;
    s.t1 = f.t1;
    s.rows = f.rows;
    s.chunks = f.chunks;
    s.bytes = static_cast<int64_t>(f.data.size());
    return s;
}

// a job: a recording saved (BRG_REC_SAVE) or (W17) a span exported (BRG_HIST_EXPORT ...:zip:) - its tracks only
struct SaveJob {
    int64_t id = 0;              // the recording (0: an export)
    std::string rec_name;        // its name
    int64_t a_ms = 0, b_ms = 0;  // [a, b) (a 0: the first recording - from the oldest held)
    bool present = false;        // b is the moment the job began (the audio's last seconds still being written)
    std::string file, partial;
    bool exp = false;            // (W17) an export: the span's rows of track / lane and those tracks' audio
    int64_t track = -1;          //   one track (-1: every track)
    int lane = -1;               //   one decimator's rows and the tracks it held (-1: not)
};

void save_main(SaveJob job) {
    const int64_t id = job.id, a_ms = job.a_ms, b_ms = job.b_ms;
    const bool present = job.present, exp = job.exp;
    const std::string rec_name = job.rec_name, file = job.file, partial = job.partial;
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
        if (!cancelled) std::cerr << (exp ? "Bearings export: " : "Recordings: saving ") << file << " failed: " << why << std::endl;
        sv_running = false;
    };
    // 1. the audio's files planned: each track, each OGG_PART_MS of the span that holds its audio (round 4, V7: found
    // through the audio store's index - never a walk of the calendar from a stray old row)
    const int64_t a0 = std::max<int64_t>(a_ms, [] {
        int64_t o = 0;
        for (const int64_t t : {bhist::oldest_s() * 1000, baud::oldest_s() * 1000, tspec::oldest_ms()})
            if (t && (!o || t < o)) o = t;
        return o;
    }());
    // (the implicit first recording: shown from its first real data - held_from in the manifest)
    const int64_t shown0 = a_ms > 0 || a0 >= REAL_FROM_MS ? a0 : std::max(a0, real_start_ms());
    auto open_ogg = [](const baud::Fetch& f, Opened* r) { ogg_open_wait(f, r, &sv_cancel); };
    uint64_t audio_total = 0;
    for (const auto& [tr, fq] : bhist::track_freqs()) {
        if (sv_cancel.load()) return fail("", true);
        if (exp && job.track >= 0 && tr != job.track) continue;   // (W17: an export of one VFO's frequency: its track only)
        const std::vector<int64_t> wins = baud::held_windows(tr, a0 - a0 % 1000, b_ms, OGG_PART_MS, nullptr);
        const std::vector<int> decs = wins.empty() ? std::vector<int>() : bhist::track_lanes(tr, a_ms / 1000, (b_ms + 999) / 1000);
        // (W17: one decimator's: the tracks it held in the span)
        if (exp && job.lane >= 0 && std::find(decs.begin(), decs.end(), job.lane) == decs.end()) continue;
        for (const int64_t w : wins) {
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
            p.decs = decs;
            p.total = r.total;
            p.f = f;
            p.runs = baud::ogg_runs(r.s, &p.audio_ms);
            p.name = part_name(tr, fq, decs, p.runs.empty() ? w : p.runs.front().first);
            baud::ogg_cancel(r.s);   // (its size and runs known: the plan let go)
            audio_total += r.total;
            parts.push_back(std::move(p));
        }
    }
    // (the Timeline's spectrum of the span, about: the whole band's, an export of one VFO too)
    int64_t spec_total = 0;
    {
        std::vector<int64_t> v;
        if (!tspec::span_bytes({{a0, b_ms}}, &v, &sv_cancel)) return fail(sv_cancel.load() ? "" : "the spectrum could not be read", sv_cancel.load());
        spec_total = v[0];
    }
    // 2. the free space for the audio first (the bearings' export checks its own)
    {
        const int64_t fr = free_bytes(dir), need = static_cast<int64_t>(audio_total) + spec_total + FREE_RESERVE;
        if (fr < need) return fail("not enough disk space: free " + mb_text(need - fr) + " more", false);
    }
    // 3. the bearings: the DoA log of the span (the export's own job; every row - no replay's cap)
    int64_t rows = 0;
    {
        bhist::Span sp;
        sp.t0_ms = a_ms;
        sp.t1_ms = b_ms;
        sp.track = exp ? job.track : -1;
        sp.lane = exp ? job.lane : -1;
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
            // (W17: an export of a span with nothing in it - no rows, no audio, no spectrum: refused, nothing written)
            if (exp && parts.empty() && spec_total <= 0) return fail("nothing recorded in this span", false);
            bhx = dir + "/bhr-" + (exp ? "x" : "") + std::to_string(id) + "-" + std::to_string(now_ms()) + ".sqlite.tmp";
            DoaFileWriter w;
            std::string e;
            if (!w.open(DoaFormat::SQLITE, bhx, &e) || !w.close(&e)) return fail("an empty bearings file could not be made: " + e, false);
        } else {
            return fail("the bearings could not be read: " + r.path, false);
        }
    }
    if (exp) save_set([&](SaveState& s) { s.rows = rows; });
    std::error_code ec;
    const int64_t bsz = static_cast<int64_t>(std::filesystem::file_size(bhx, ec));
    if (ec) return fail("the bearings' file is gone", false);
    {
        const int64_t fr = free_bytes(dir), need = static_cast<int64_t>(audio_total) + spec_total + bsz + FREE_RESERVE;
        if (fr < need) return fail("not enough disk space: free " + mb_text(need - fr) + " more", false);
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
    const uint64_t work = static_cast<uint64_t>(bsz) + audio_total + static_cast<uint64_t>(spec_total);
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
    std::set<std::string> names;   // (round 4, V4: never two entries of one name - an unzip would keep one)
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
            p.total = r.total;
            p.runs = baud::ogg_runs(r.s, &p.audio_ms);
            p.name = part_name(p.track, p.freq, p.decs, p.runs.empty() ? p.f.t0 : p.runs.front().first);
        }
        if (!names.insert(p.name).second) return fail("two audio files would have the same name (" + p.name + ") - not saved", false);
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
            for (int i = 0; i < 300 && !asked && !sv_cancel.load(); i++) {
                asked = baud::ogg_next(p.s, [h](std::string piece, bool ok) { h->give(R{std::move(piece), ok}); });
                if (!asked) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            R r;
            if (!asked || !h->take(&r, 600000)) return fail(sv_cancel.load() ? "" : "the audio store did not answer", sv_cancel.load());
            if (!r.ok) return fail("the audio changed while saving - save it again", false);
            if (r.piece.empty()) break;
            if (!z.data(r.piece.data(), r.piece.size())) return fail("writing " + file + " failed (disk full?)", false);
            got += r.piece.size();
            progress(r.piece.size());
        }
        if (got != p.total) return fail("the audio changed while saving - save it again", false);
        if (!z.end()) return fail("writing " + file + " failed (disk full?)", false);
        p.s.reset();
        kept.push_back(std::move(p));
    }
    parts.swap(kept);
    // the spectrum: a file at a time (made in memory, at most FILE_BYTES)
    std::vector<SpecFile> spec;
    for (int64_t pos = a0; pos < b_ms;) {
        tspec::File f;
        std::string e;
        const bool ok = tspec::next_file(&pos, b_ms, &f, &e, &sv_cancel);
        if (sv_cancel.load()) return fail("", true);
        if (!ok) return fail(e, false);
        if (!f.rows) break;
        const SpecFile sf = spec_file(f, &names);
        if (!z.begin(sf.name, 0, f.data.size()) || !z.data(f.data.data(), f.data.size()) || !z.end()) return fail("writing " + file + " failed (disk full?)", false);
        spec.push_back(sf);
        progress(f.data.size());
    }
    {
        std::ostringstream m;
        m << "{\"format\":\"kraken_doa recording\",\"version\":1,\"name\":\"" << json_escape(rec_name) << "\",\"id\":" << id;
        // (W17) an export of a span, not a recording: kind "export" (a recording's zip has none, or kind "recording"),
        // the VFO choice (track / vfo: -1 all) - id 0
        m << ",\"kind\":\"" << (exp ? "export" : "recording") << "\"";
        if (exp) m << ",\"track\":" << job.track << ",\"vfo\":" << job.lane;
        m << ",\"t0\":" << a_ms
          << ",\"t1\":" << b_ms << ",\"held_from\":" << shown0 << ",\"saved\":" << now_ms()
          << (present ? ",\"present\":true" : "")   // (t1 = the moment saved: the audio up to what was stored then, the last seconds still being written not in it)
          // (round 6, F3) saved from a partly deleted recording: what is in it is what was left, and why
          << (partial.empty() ? std::string() : ",\"partly_deleted\":true,\"partly_deleted_why\":\"" + json_escape(partial) + "\"")
          << ",\"bearings\":{\"file\":\"bearings.sqlite\",\"rows\":" << rows
          << ",\"schema\":\"the DoA log (DoaFileWriter SQLite: table entries)\"},\"decimators\":[";
        for (size_t i = 0; i < decs.size(); i++) m << (i ? "," : "") << "{\"vfo\":" << decs[i].first << ",\"freq_hz\":" << decs[i].second << "}";
        m << "],\"audio\":[";
        for (size_t i = 0; i < parts.size(); i++) {
            const Part& p = parts[i];
            m << (i ? "," : "") << "\n{\"file\":\"" << json_escape(p.name) << "\",\"track\":" << p.track << ",\"freq_hz\":" << static_cast<int64_t>(std::llround(p.freq))
              << ",\"decimators\":[";
            for (size_t k = 0; k < p.decs.size(); k++) m << (k ? "," : "") << p.decs[k];
            m << "]"
              << ",\"audio_ms\":" << p.audio_ms << ",\"bytes\":" << p.total << ",\"rate\":48000,\"runs\":[";
            for (size_t k = 0; k < p.runs.size(); k++) m << (k ? "," : "") << "[" << p.runs[k].first << "," << p.runs[k].second << "]";
            m << "]}";
        }
        m << "],\"spectrum\":[";
        for (size_t i = 0; i < spec.size(); i++)
            m << (i ? "," : "") << "\n{\"file\":\"" << json_escape(spec[i].name) << "\",\"t0\":" << spec[i].t0 << ",\"t1\":" << spec[i].t1 << ",\"rows\":" << spec[i].rows
              << ",\"chunks\":" << spec[i].chunks << ",\"bytes\":" << spec[i].bytes << "}";
        m << "],\"runs_note\":\"each run: [the UTC ms of its first packet, its granule position at 48 kHz] - a run starts after a pause\"}\n";
        const std::string s = m.str();
        if (!z.begin("manifest.json", 8, s.size()) || !z.data(s.data(), s.size()) || !z.end()) return fail("writing " + file + " failed (disk full?)", false);
    }
    if (!z.finish() || !z.close_sync()) return fail("writing " + file + " failed (disk full?)", false);
    if (sv_cancel.load()) return fail("", true);
    if (std::filesystem::exists(path, ec) || fs_replace(tmp, path) != 0) return fail("'" + file + "' could not be put in place", false);
    fs_fsync_dir(dir);
    if (exp) {
        save_set([&](SaveState& s) {
            s.state = "done";
            s.pct = 100;
            s.bytes = static_cast<int64_t>(z.off);
        });
    } else {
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
    std::cout << (exp ? "Bearings export: wrote " : "Recordings: saved ") << file << " (" << rows << " rows, " << parts.size() << " audio file(s), " << (spec.empty() ? std::string() : std::to_string(spec.size()) + " spectrum file(s), ") << mb_text(static_cast<int64_t>(z.off)) << ")" << std::endl;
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
    std::vector<int64_t> bb, ab, sb;
    const bool okb = bhist::span_bytes(s_sec, &bb);
    const bool oka = !sz_stop.load() && baud::span_bytes(s_ms, &ab, &sz_stop);
    const bool oks = !sz_stop.load() && tspec::span_bytes(s_ms, &sb, &sz_stop);
    const int64_t took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    {
        std::lock_guard<std::mutex> lk(mu);
        const int64_t now = now_ms();
        for (size_t i = 0; i < asks.size(); i++) {
            Size& z = sz[asks[i].id];
            const bool same = z.kb == asks[i].key.kb && z.ka == asks[i].key.ka && z.ks == asks[i].key.ks && z.kend == asks[i].key.kend;
            if (!same) z.bb = z.ab = z.sb = -1;   // (a figure of another key is not this one's)
            z.kb = asks[i].key.kb;
            z.ka = asks[i].key.ka;
            z.ks = asks[i].key.ks;
            z.kend = asks[i].key.kend;
            if (okb) z.bb = bb[i];
            if (oka) z.ab = ab[i];
            if (oks) z.sb = sb[i];
            z.t_ms = now;   // (a store that could not be read: tried again when stale - not at once)
        }
        sz_took_ms = took;
        sz_end_ms = now;
        changed_locked();
    }
    if (!okb || !oka || !oks) {
        static int64_t said = 0;
        const int64_t n = now_ms();
        if (!sz_stop.load() && n - said > 600000) {
            said = n;
            std::string what;
            for (const auto& [ok, name] : {std::pair<bool, const char*>{okb, "bearings"}, {oka, "audio"}, {oks, "spectrum"}})
                if (!ok) what += (what.empty() ? "" : ", ") + std::string(name);
            std::cerr << "Recordings: what the recordings hold could not be read (" << what << ") - tried again later" << std::endl;
        }
    }
    bhist::poke_status();
    sz_running = false;   // (last: list_json joins this thread once it reads false)
}

// (list_json, mu held) a recording's figures asked for when missing or stale; a job started when one is due
void size_want_locked(std::vector<SizeAsk>& due, int64_t id, int64_t a, int64_t b, int64_t ob_ms, int64_t oa_ms, int64_t os_ms, bool present, int64_t now) {
    Size k;
    k.kb = std::max(a, ob_ms);
    k.ka = std::max(a, oa_ms);
    k.ks = std::max(a, os_ms) / 600000 + tspec::deletions() * 1000000000LL;
    k.kend = present ? -1 : b;
    const auto it = sz.find(id);
    bool stale = it == sz.end() || it->second.kb != k.kb || it->second.ka != k.ka || it->second.ks != k.ks || it->second.kend != k.kend || it->second.t_ms < sz_epoch;
    // (the present one: again after a minute - after 10 s while it held nothing yet, as just after New recording)
    if (!stale && present)
        stale = now - it->second.t_ms >= std::max<int64_t>(it->second.bb > 0 || it->second.ab > 0 || it->second.sb > 0 ? SIZE_EVERY_MS : SIZE_EVERY_MS / 6, 20 * sz_took_ms);
    if (!stale && it->second.t_ms + std::max<int64_t>(SIZE_EVERY_MS, 20 * sz_took_ms) <= now && (it->second.bb < 0 || it->second.ab < 0 || it->second.sb < 0))
        stale = true;   // (a store that could not be read: again after a while)
    if (stale) due.push_back({id, k, a, present ? now : b});
}

}  // namespace

namespace {
// (round 4, V3) the tick, every second until stop: the marks read as soon as the store is open, a pending delete begun
// (at a start - no page needed - and after a playback or a store not open yet); the reserve kept (V2)
void tick_main() {
    for (int n = 0;; n++) {
        std::deque<std::pair<std::string, std::function<void(std::string)>>> qs;
        {
            std::unique_lock<std::mutex> tl(tk_mu);
            tk_cv.wait_for(tl, std::chrono::seconds(1), [] { return stopping.load() || !tk_delq.empty(); });
            qs.swap(tk_delq);
        }
        if (stopping.load()) return;
        // (a delete's preview reads every archive file across the span: answered here, never on the uWS loop)
        for (auto& [arg, reply] : qs) reply(delq_json(arg));
        if (!qs.empty()) {
            n--;
            continue;
        }
        bool poke = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (persist_due && ensure_locked()) persist_locked();
            if (ensure_locked() && pend.id && !pend.run && pend.resume && !playback::active()) {
                const long i = find_locked(pend.id);
                if (i >= 0 && now_ms() >= span_of(static_cast<size_t>(i)).second + SETTLE_S * 1000) {
                    begin_delete_locked(true);
                    poke = true;
                }
            }
            // (W7) a recording marked to be deleted: begun once it is due - settled, not being saved - when no other
            // delete runs or waits; one at a time, the oldest first; through cmd_delete's own door (begin_now_locked)
            if (loaded && !pend.id && !playback::active() && !stopping.load())
                for (size_t i = 0; i + 1 < recs.size(); i++) {
                    if (recs[i].del || !recs[i].delw || !due_locked(i)) continue;
                    begin_now_locked(i);
                    poke = true;
                    break;
                }
            // (round 5, N1) a partly deleted recording: its delete tried again once a start, one at a time, when no
            // other delete runs or waits
            if (loaded && !pend.id && !playback::active() && !stopping.load())
                for (size_t i = 0; i + 1 < recs.size(); i++) {
                    Rec& r = recs[i];
                    if (r.del || !r.part || r.part_tried || r.delw || saving_rec(r.id)) continue;
                    const auto [a, b] = span_of(i);
                    if (now_ms() < b + SETTLE_S * 1000) continue;
                    pend = Pending{};
                    pend.id = r.id;
                    pend.a = a / 1000;
                    pend.b = b / 1000;
                    pend.v2 = true;
                    persist_locked();   // (not written - a full disk: its "part" mark, or the pending entry it had, is there)
                    begin_delete_locked(true);
                    poke = true;
                    break;
                }
        }
        if (poke) bhist::poke_status();
        if (n % 30 == 0) reserve_keep();
    }
}
void ap_recover();    // (W21, below) a file a crash left being written on: closed
void ap_shutdown();   // (W21) the file being written on: its last rows, then closed
}  // namespace

void start() {
    ap_recover();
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
        const bool brec_tmp = ends(n, ".brec.tmp") || ends(n, ".app.tmp");   // (W21: a zip's commit cut off)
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
    {
        std::lock_guard<std::mutex> lk(mu);
        ensure_locked();
    }
    stopping = false;
    tk_thr = std::thread(tick_main);
}

void stop() {
    stopping = true;
    sv_cancel = true;
    sz_stop = true;
    ap_shutdown();   // (before the stores stop: a zip's last commit reads the audio store)
    tk_cv.notify_all();
    if (tk_thr.joinable()) tk_thr.join();
    if (sv_thr.joinable()) sv_thr.join();
    if (sz_thr.joinable()) sz_thr.join();
}

bool saving() { return sv_running.load(); }

namespace {
// (round 4, V7; mu held) the first recording's shown start: the oldest held - or, when that is a stamp from before the
// clock was set, the first data after REAL_FROM_MS (read again at most once a minute, only then)
int64_t real_ms = 0, real_at = -1;
int64_t shown_held_locked(int64_t held) {
    if (held >= REAL_FROM_MS) return held;
    const int64_t now = now_ms();
    if (real_at < 0 || now - real_at > 60000) {
        real_ms = real_start_ms();
        real_at = now;
    }
    return real_ms ? std::max(held, real_ms) : held;
}
// (list_json's rule, mu held) a recording is listed while it is the present one or something of it is held
bool listed(size_t k, int64_t ob, int64_t oa, int64_t os) {
    if (recs[k].del) return false;
    if (k + 1 == recs.size()) return true;
    const int64_t b = span_of(k).second;
    return (ob > 0 && ob * 1000 < b) || (oa > 0 && oa * 1000 < b) || (os > 0 && os * 1000 < b);
}
// (W7, mu held) the recordings marked to be deleted
int waiting_locked() {
    int n = 0;
    for (const auto& r : recs) n += r.delw && !r.del && r.id != pend.id;
    return n;
}
}  // namespace

std::string status_member() {
    const int64_t ob = bhist::oldest_s(), oa = baud::oldest_s(), os = tspec::oldest_s();
    std::lock_guard<std::mutex> lk(mu);
    if (!ensure_locked() || recs.empty()) return "";
    const Rec& c = recs.back();
    int n = 0;   // (the recordings the list holds - "Recordings (n)")
    for (size_t k = 0; k < recs.size(); k++) n += listed(k, ob, oa, os);
    std::ostringstream o;
    // (start: the list's - the first recording begins with the oldest data held)
    const int64_t held = std::min({ob > 0 ? ob * 1000 : INT64_MAX, oa > 0 ? oa * 1000 : INT64_MAX, os > 0 ? os * 1000 : INT64_MAX});
    const int64_t start = c.t0 > 0 ? c.t0 : held != INT64_MAX ? shown_held_locked(held) : 0;
    o << ",\"rec\":{\"v\":1,\"ver\":" << ver << ",\"n\":" << n << ",\"cur\":{\"id\":" << c.id << ",\"name\":\"" << json_escape(c.name) << "\",\"t0\":" << c.t0
      << ",\"start\":" << start << "}";
    o << ",\"dw\":" << waiting_locked();   // (W7: how many wait to be deleted - its presence: a Delete is taken at any time)
    o << ",\"xzip\":1";   // (W17: BRG_HIST_EXPORT takes format zip - a span as one file in this layout; an older one refuses it)
    if (!sv.state.empty())
        o << ",\"save\":{\"id\":" << sv.id << ",\"state\":\"" << sv.state << "\",\"file\":\"" << json_escape(sv.file) << "\",\"pct\":" << static_cast<int>(sv.pct)
          << ",\"bytes\":" << sv.bytes << ",\"err\":\"" << json_escape(sv.err) << "\"}";
    if (!del_state.empty())
        o << ",\"del\":{\"id\":" << del_id << ",\"state\":\"" << del_state << "\",\"err\":\"" << json_escape(del_err) << "\""
          << (pend.id == del_id && pend.run ? ",\"pct\":" + std::to_string(pend.pct) : std::string()) << "}";
    o << "}";
    return o.str();
}

std::string list_json(const std::string& ack_cmd, const std::string& ack_err, bool ack) {
    const int64_t ob = bhist::oldest_s(), oa = baud::oldest_s(), os = tspec::oldest_s(), now = now_ms();
    std::unique_lock<std::mutex> lk(mu);
    std::ostringstream o;
    o << "{\"brg_rec\":{\"v\":1";
    if (ack) o << ",\"ack\":{\"cmd\":\"" << json_escape(ack_cmd) << "\",\"err\":\"" << json_escape(ack_err) << "\"}";
    if (!ensure_locked()) {
        o << ",\"ready\":false}}";
        return o.str();
    }
    o << ",\"ver\":" << ver << ",\"now\":" << now << ",\"settle_s\":" << SETTLE_S << ",\"dw\":" << waiting_locked() << ",\"cur\":" << recs.back().id << ",\"oldest_b\":" << ob * 1000 << ",\"oldest_a\":" << oa * 1000 << ",\"recs\":[";
    int shown = 0, more = 0;
    const std::string dir = doa_recordings_dir();
    std::vector<SizeAsk> due;
    for (size_t k = recs.size(); k-- > 0;) {
        const Rec& r = recs[k];
        // what is held: the bearings from ob, the audio from oa, the spectrum from os - a recording that ended before all: gone (not listed)
        if (!listed(k, ob, oa, os)) continue;
        const auto [a, b] = span_of(k);
        const bool present = k + 1 == recs.size();
        const bool hb = ob > 0 && ob * 1000 < b, ha = oa > 0 && oa * 1000 < b, hs = os > 0 && os * 1000 < b;
        if (shown >= LIST_MAX) {
            more++;
            continue;
        }
        const int64_t held = std::min({hb ? ob * 1000 : INT64_MAX, ha ? oa * 1000 : INT64_MAX, hs ? os * 1000 : INT64_MAX});
        const int64_t start = a > 0 ? a : (held != INT64_MAX ? shown_held_locked(held) : a);
        o << (shown ? "," : "") << "{\"id\":" << r.id << ",\"name\":\"" << json_escape(r.name) << "\",\"t0\":" << a << ",\"start\":" << start;
        if (present) o << ",\"t1\":null,\"present\":true";
        else o << ",\"t1\":" << b << ",\"del_at\":" << b + SETTLE_S * 1000;
        if (a > 0 && hb && ob * 1000 > a) o << ",\"bk\":" << ob * 1000;   // (bearings kept from)
        if (a > 0 && ha && oa * 1000 > a) o << ",\"ak\":" << oa * 1000;   // (audio kept from)
        if (!r.saved.empty()) {
            std::error_code ec;
            // (round 5, N7: its size - the row's Download says it; -1 not known)
            if (std::filesystem::exists(dir + "/" + r.saved, ec)) {
                const auto sz = std::filesystem::file_size(dir + "/" + r.saved, ec);
                o << ",\"saved\":\"" << json_escape(r.saved) << "\",\"saved_bytes\":" << (ec ? static_cast<int64_t>(-1) : static_cast<int64_t>(sz));
            }
        }
        // (round 4) being deleted - or waiting to go on: "deleting" (and how far); stopped part way: "del_stopped" (why)
        if (pend.id == r.id) o << ",\"deleting\":true,\"del_pct\":" << pend.pct;
        // (round 5, N1) partly deleted - its delete stopped part way, why: "del_stopped" (also "part": true)
        else if (r.part) o << ",\"part\":true,\"del_stopped\":\"" << json_escape(r.part_why.empty() ? std::string("its delete stopped part way") : r.part_why) << "\"";
        // (W7) marked to be deleted: since when it was asked ("del_wait", ms), from when it can begin (its "del_at"),
        // behind which recording's delete ("del_after": one being deleted or waiting to go on), what it waits for
        // besides ("del_hold": its save, a playback). A delete that was refused or could not begin: why ("del_why")
        if (r.delw && pend.id != r.id) {
            o << ",\"del_wait\":" << r.delw;
            if (pend.id) o << ",\"del_after\":" << pend.id;
            if (saving_rec(r.id)) o << ",\"del_hold\":\"save\"";
            else if (playback::active()) o << ",\"del_hold\":\"playback\"";
        }
        if (!r.del_why.empty() && pend.id != r.id) o << ",\"del_why\":\"" << json_escape(r.del_why) << "\"";
        if (saving_rec(r.id)) o << ",\"saving\":true";
        // what it holds, about (bytes; absent: not known yet)
        if (pend.id != r.id) {
            size_want_locked(due, r.id, a, b, ob * 1000, oa * 1000, os * 1000, present, now);
            const auto it = sz.find(r.id);
            if (it != sz.end()) {
                if (it->second.bb >= 0) o << ",\"bb\":" << (hb || present ? it->second.bb : 0);
                if (it->second.ab >= 0) o << ",\"ab\":" << (ha || present ? it->second.ab : 0);
                if (it->second.sb >= 0) o << ",\"sb\":" << (hs || present ? it->second.sb : 0);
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

void delq_async(const std::string& arg, std::function<void(std::string)> reply) {
    {
        std::lock_guard<std::mutex> tl(tk_mu);
        if (tk_delq.size() >= 16) tk_delq.pop_front();   // (a page asking over and over: the oldest question dropped)
        tk_delq.push_back({arg, std::move(reply)});
    }
    tk_cv.notify_all();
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
        // (round 4, V6) where the stores are writing now: a delete of the recording this mark ends refuses a span that
        // holds data written after it (the clock set back over it)
        r.kb = bhist::write_pos();
        r.ke = r.kb >= 0 ? bhist::write_epoch() : -1;
        r.ka = baud::write_pos();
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
    if (stopping.load()) return "the program is stopping";
    const int64_t id = parse_id(arg);
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ensure_locked()) return "the bearing history is not open yet";
        const long i = find_locked(id);
        if (i < 0) return "no such recording";
        if (static_cast<size_t>(i) + 1 == recs.size()) return "the current recording cannot be deleted - start a new recording first";
        const size_t k = static_cast<size_t>(i);
        Rec& r = recs[k];
        r.del_why.clear();
        if (pend.id == id) {
            // (waiting to go on: Delete goes on with it now - once it has settled; before that (the clock set back
            // over it) the tick begins it when it has)
            if (pend.run) return "it is being deleted";
            if (now_ms() >= span_of(k).second + SETTLE_S * 1000) begin_delete_locked(true);
            changed_locked();
        } else {
            // (W7) it cannot begin now - it has not settled, it is being saved, another delete runs or waits (a partly
            // deleted one - this or another - holds nothing up), one marked before it is due first: marked to be
            // deleted, written before the answer; the tick begins it once it is due (begin_now_locked, as below)
            bool ahead = false;
            for (size_t q = 0; q < k && !ahead; q++) ahead = recs[q].delw && !recs[q].del && due_locked(q);
            if (pend.id || ahead || !due_locked(k)) {
                if (!r.delw) {
                    r.delw = now_ms();
                    if (!persist_locked()) {
                        r.delw = 0;
                        return std::string("the recordings' file (") + FILE_NAME + ") could not be written (disk full?) - nothing was deleted";
                    }
                }
                changed_locked();
            } else if (std::string why = begin_now_locked(k); !why.empty()) {
                return why;
            }
        }
    }
    bhist::poke_status();
    return "";
}

std::string cmd_delete_cancel(const std::string& arg) {
    const int64_t id = parse_id(arg);
    std::string warn;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ensure_locked()) return "the bearing history is not open yet";
        const long i = find_locked(id);
        if (i < 0) return "no such recording";
        Rec& r = recs[static_cast<size_t>(i)];
        if (pend.id == id) return "It is already being deleted.";
        r.del_why.clear();
        if (r.delw) {
            r.delw = 0;
            // (not written - a full disk: off in memory all the same - this run never deletes it - and the file written
            // again each second; a stop before that finds the mark again)
            if (!persist_locked()) warn = "Kept, but the recordings file could not be written - is the disk full?";
        }
        changed_locked();
    }
    bhist::poke_status();
    return warn;
}

std::string cmd_save(const std::string& arg) {
    if (stopping.load()) return "the program is stopping";   // (round 4, V8: no thread after stop())
    const int64_t id = parse_id(arg);
    std::string name, file, partial;
    int64_t a = 0, b = 0;
    bool present = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ensure_locked()) return "the bearing history is not open yet";
        if (sv_running.load()) return sv_exp.load() ? "an export is running - wait for it or cancel it" : "a recording is being saved - wait for it or cancel it";
        if (bhist::export_running()) return "an export is running - wait for it or cancel it";
        const long i = find_locked(id);
        if (i < 0) return "no such recording";
        if (pend.id == id) return "it is being deleted";   // (partly deleted, not being deleted: saved - what is left of it)
        const auto sp = span_of(static_cast<size_t>(i));
        a = sp.first;
        b = std::min(sp.second, now_ms() / 1000 * 1000);   // (the present one: up to the moment the job starts)
        present = static_cast<size_t>(i) + 1 == recs.size();
        if (b <= a) return "nothing recorded in it yet";
        name = recs[static_cast<size_t>(i)].name;
        if (recs[static_cast<size_t>(i)].part) partial = recs[static_cast<size_t>(i)].part_why.empty() ? "its delete stopped part way" : recs[static_cast<size_t>(i)].part_why;
        const std::string dir = doa_recordings_dir();
        if (free_bytes(dir) < FREE_RESERVE) return "not enough disk space: free " + mb_text(FREE_RESERVE - free_bytes(dir)) + " more";
        // its file: recording_<id>_<its start UTC>.zip (the export's name rules; never a name from the page)
        int64_t st = a > 0 ? a : std::max<int64_t>(bhist::oldest_s() * 1000, 0);
        if (a == 0 && st < REAL_FROM_MS) st = std::max(st, real_start_ms());   // (round 4, V7: past rows stamped before the clock was set)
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
        sv_exp = false;
        sv_running = true;
        changed_locked();
    }
    if (sv_thr.joinable()) sv_thr.join();   // (the last one has ended: sv_running was false)
    SaveJob j;
    j.id = id;
    j.rec_name = name;
    j.a_ms = a;
    j.b_ms = b;
    j.present = present;
    j.file = file;
    j.partial = partial;
    sv_thr = std::thread(save_main, std::move(j));
    bhist::poke_status();
    return "";
}

void cmd_save_cancel() {
    if (sv_running.load() && !sv_exp.load()) sv_cancel = true;
}

std::string cmd_export(int64_t t0_ms, int64_t t1_ms, int64_t track, int lane, const std::string& file_in, uint64_t xid) {
    if (stopping.load()) return "the program is stopping";
    SaveJob j;
    j.exp = true;
    j.track = lane >= 0 ? -1 : track;
    j.lane = lane;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (sv_running.load()) return sv_exp.load() ? "an export is running - wait for it or cancel it" : "a recording is being saved - wait for it or cancel it";
        if (bhist::export_running()) return "an export is running - wait for it or cancel it";
        const int64_t now = now_ms() / 1000 * 1000;   // (as a save of the present recording: up to the second it began)
        j.a_ms = std::max<int64_t>(t0_ms, 1);
        j.b_ms = std::min(t1_ms, now);
        j.present = t1_ms >= now;
        if (j.b_ms <= j.a_ms) return "nothing recorded in this span";
        const std::string dir = doa_recordings_dir();
        if (free_bytes(dir) < FREE_RESERVE) return "not enough disk space: free " + mb_text(FREE_RESERVE - free_bytes(dir)) + " more";
        std::error_code ec;
        if (!file_in.empty()) {
            if (std::filesystem::exists(dir + "/" + file_in, ec)) return "'" + file_in + "' exists - pick another name";
            j.file = file_in;
        } else {
            // (no name given - a script: named by the span's start, as a saved recording is; _2.. when taken)
            const std::string base = "bearings_" + utc_compact(j.a_ms);
            for (int k = 1; k < 1000 && j.file.empty(); k++) {
                const std::string f = doa_sanitize_filename(base + (k > 1 ? "_" + std::to_string(k) : std::string()) + ".zip");
                if (f.empty()) return "invalid file name";
                if (!std::filesystem::exists(dir + "/" + f, ec)) j.file = f;
            }
            if (j.file.empty()) return "no free file name";
        }
        j.rec_name = j.file.substr(0, j.file.size() - 4);   // (the manifest's name: the file's, without .zip)
        xv = SaveState{};
        xv.state = "running";
        xv.file = j.file;
        xv.t_ms = now_ms();
        xv.xid = xid;
        sv_cancel = false;
        sv_exp = true;
        sv_running = true;
        bhist::Span sp;
        sp.t0_ms = j.a_ms;
        sp.t1_ms = j.b_ms;
        sp.track = j.track;
        sp.lane = j.lane;
        bhist::export_zip_begin(xid, sp, j.file);   // (the status' export: running - before the job's first note)
    }
    if (sv_thr.joinable()) sv_thr.join();   // (the last one has ended: sv_running was false)
    sv_thr = std::thread(save_main, std::move(j));
    bhist::poke_status();
    return "";
}

void cmd_export_cancel() {
    if (sv_running.load() && sv_exp.load()) sv_cancel = true;
}

bool exporting() { return sv_running.load() && sv_exp.load(); }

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


// =====================================================================================================================
// (W21, 2026-12-21) Loaded data written on - "Continue writing" (docs/dev/bearing-history.md "Loaded data: read only or
// continue writing"). A file of doa_recordings/ gets the new bearing rows - and, for a zip, the audio - from the moment
// it is loaded, while the store records as usual. One file at a time.
//   .sqlite / .db: bhist's append session on the file itself (an SQLite transaction a flush; durable every 30 s)
//   .csv: the same as lines (fsync every 30 s) - only a file in this receiver's line layout
//   .zip (a saved recording, an export as one file): its bearings.sqlite copied out to a working copy beside it (hidden
//         from the files' list), written on by the session; each commit (every 60 s - longer for a large file: at most a
//         tenth of the time - and at the end) writes a new zip next to it: the old entries copied as they are, the
//         working copy's bearings, the audio of the span since the load, the manifest; synced, then put in place
//         (fs_replace) - the file is always the old one or the new one, never part of either
// =====================================================================================================================
namespace {

constexpr const char* AP_MARK = "bearing_append.json";   // (cwd) the file being written on: a crash - cleaned at the start
constexpr int64_t AP_COMMIT_MS = 60000;                  // a zip's commit at most this often
constexpr int64_t AP_RATE = 100;                         // ... writing at most this many bytes a ms on average: a commit
                                                         // writes the whole file again (SD cards) - a 60 MB zip every ~20 min
constexpr int64_t AP_DUTY = 10;                          // ... and taking at most 1/AP_DUTY of the time
constexpr int64_t AP_SYNC_MS = 30000;                    // (bhist's session: SYNC_MS)

struct ApState {
    uint64_t id = 0;
    std::string name, kind;   // kind: sqlite | csv | zip
    std::string state;        // "" never, opening, writing, stopping, done, error
    std::string err;          // why it stopped, or the last commit's failure (writing goes on)
    int64_t since = 0, t1 = 0;
    uint64_t sid = 0;         // bhist's session
    uint64_t ver = 0;         // moves when the file changed on disk (a page reads it again)
    uint64_t rows = 0, syncs = 0;
    int64_t bytes = 0;
    int64_t commit_ms = 0, took_ms = 0, every_ms = 0;
    int commits = 0;
};
std::mutex ap_mu;
ApState ap;
std::atomic<int64_t> ap_pin{0};   // (W24 round 2) a zip being written on: its load (ms) - audio_pin_ms()
std::atomic<bool> ap_stop_req{false}, ap_cancel{false};
std::thread ap_thr;
uint64_t ap_seq = 0;

bool ap_active_locked() { return ap.state == "opening" || ap.state == "writing" || ap.state == "stopping"; }
void ap_pin_locked() { ap_pin = ap_active_locked() && ap.kind == "zip" ? ap.since : 0; }

// ---- a zip read: its directory (zip64 too), an entry's bytes. Every size and offset checked against the file -------
struct ZipIn {
    struct Ent {
        std::string name;
        uint16_t flags = 0, method = 0;
        uint32_t crc = 0;
        uint64_t cs = 0, us = 0, off = 0;
    };
    std::vector<Ent> es;
    uint64_t len = 0, cd_off = 0;
    FILE* f = nullptr;
    ZipIn() = default;
    ZipIn(const ZipIn&) = delete;
    ZipIn& operator=(const ZipIn&) = delete;
    ~ZipIn() {
        if (f) std::fclose(f);
    }
    static uint32_t u16(const unsigned char* p) { return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8; }
    static uint32_t u32(const unsigned char* p) { return u16(p) | u16(p + 2) << 16; }
    static uint64_t u64(const unsigned char* p) { return static_cast<uint64_t>(u32(p)) | static_cast<uint64_t>(u32(p + 4)) << 32; }
    bool rd(uint64_t at, void* d, size_t n) {
        return at <= len && n <= len - at && seek64(f, static_cast<int64_t>(at)) == 0 && std::fread(d, 1, n, f) == n;
    }
    const Ent* find(const std::string& n) const {
        for (const auto& e : es)
            if (e.name == n) return &e;
        return nullptr;
    }
    bool open(const std::string& path, std::string* why) {
        auto bad = [&](const char* w) {
            *why = w;
            return false;
        };
        std::error_code ec;
        len = static_cast<uint64_t>(std::filesystem::file_size(path, ec));
        if (ec) return bad("it cannot be read");
        f = std::fopen(path.c_str(), "rb");
        if (!f) return bad("it cannot be read");
        if (len < 22) return bad("not a zip file");
        const size_t tn = static_cast<size_t>(std::min<uint64_t>(len, 65557));
        std::vector<unsigned char> t(tn);
        if (!rd(len - tn, t.data(), tn)) return bad("it cannot be read");
        long e = -1;
        for (long i = static_cast<long>(tn) - 22; i >= 0; i--)
            if (u32(&t[static_cast<size_t>(i)]) == 0x06054b50) {
                e = i;
                break;
            }
        if (e < 0) return bad("not a zip file, or cut short");
        const unsigned char* q = &t[static_cast<size_t>(e)];
        if (u16(q + 4) || u16(q + 6) || u16(q + 8) != u16(q + 10)) return bad("a multi-part zip");
        uint64_t n = u16(q + 10), cds = u32(q + 12), cdo = u32(q + 16), cd_end = len - tn + static_cast<uint64_t>(e);
        if (n == 0xffff || cds == 0xffffffffu || cdo == 0xffffffffu) {
            if (e < 20 || u32(q - 20) != 0x07064b50) return bad("a damaged zip64 file");
            const uint64_t za = u64(q - 20 + 8);
            unsigned char z[56];
            if (za + 56 > cd_end || !rd(za, z, 56) || u32(z) != 0x06064b50) return bad("a damaged zip64 file");
            n = u64(z + 32);
            cds = u64(z + 40);
            cdo = u64(z + 48);
            cd_end = za;
        }
        if (cdo > cd_end || cds > cd_end - cdo || cds > (64u << 20) || n * 46 > cds) return bad("a damaged zip directory");
        cd_off = cdo;
        std::vector<unsigned char> cd(static_cast<size_t>(cds));
        if (!rd(cdo, cd.data(), cd.size())) return bad("a damaged zip directory");
        size_t p = 0;
        for (uint64_t k = 0; k < n; k++) {
            if (p + 46 > cd.size() || u32(&cd[p]) != 0x02014b50) return bad("a damaged zip directory");
            const unsigned char* c = &cd[p];
            Ent en;
            en.flags = static_cast<uint16_t>(u16(c + 8));
            en.method = static_cast<uint16_t>(u16(c + 10));
            en.crc = u32(c + 16);
            en.cs = u32(c + 20);
            en.us = u32(c + 24);
            const size_t nl = u16(c + 28), xl = u16(c + 30), cl = u16(c + 32);
            en.off = u32(c + 42);
            if (p + 46 + nl + xl + cl > cd.size()) return bad("a damaged zip directory");
            en.name.assign(reinterpret_cast<const char*>(c + 46), nl);
            for (size_t x = p + 46 + nl, xe = x + xl; x + 4 <= xe;) {
                const uint32_t id = u16(&cd[x]), sz = u16(&cd[x + 2]);
                if (x + 4 + sz > xe) return bad("a damaged zip directory");
                if (id == 1) {
                    size_t y = x + 4;
                    auto take = [&](uint64_t* v) {
                        if (*v != 0xffffffffu) return true;
                        if (y + 8 > x + 4 + sz) return false;
                        *v = u64(&cd[y]);
                        y += 8;
                        return true;
                    };
                    if (!take(&en.us) || !take(&en.cs) || !take(&en.off)) return bad("a damaged zip64 entry");
                }
                x += 4 + sz;
            }
            if (en.off > cdo || en.cs > cdo - en.off) return bad("a damaged zip directory");
            es.push_back(std::move(en));
            p += 46 + nl + xl + cl;
        }
        return true;
    }
    // where an entry's bytes begin (after its local header); -1: damaged
    int64_t data_at(const Ent& e) {
        unsigned char h[30];
        if (!rd(e.off, h, 30) || u32(h) != 0x04034b50) return -1;
        const uint64_t a = e.off + 30 + u16(h + 26) + u16(h + 28);
        if (a > cd_off || e.cs > cd_off - a) return -1;
        return static_cast<int64_t>(a);
    }
    // an entry's bytes, inflated, into a string (cap: refused when larger) or a file; its CRC checked
    bool read_to(const Ent& e, uint64_t cap, std::string* out, FILE* to, std::string* why) {
        auto bad = [&](const std::string& w) {
            *why = e.name + ": " + w;
            return false;
        };
        if (e.flags & 1) return bad("encrypted");
        if (e.method != 0 && e.method != 8) return bad("compression method " + std::to_string(e.method) + " not supported");
        if (e.us > cap) return bad("too big");
        const int64_t a = data_at(e);
        if (a < 0 || seek64(f, a) != 0) return bad("damaged");
        uLong crc = crc32(0L, Z_NULL, 0);
        uint64_t got = 0;
        auto emit = [&](const unsigned char* d, size_t n) {
            if (got + n > e.us) return false;
            crc = crc32(crc, d, static_cast<uInt>(n));
            got += n;
            if (out) out->append(reinterpret_cast<const char*>(d), n);
            return !to || std::fwrite(d, 1, n, to) == n;
        };
        std::vector<unsigned char> in(1 << 18), ob(1 << 18);
        uint64_t left = e.cs;
        if (e.method == 0) {
            while (left) {
                const size_t k = static_cast<size_t>(std::min<uint64_t>(left, in.size()));
                if (std::fread(in.data(), 1, k, f) != k || !emit(in.data(), k)) return bad("damaged, or the disk is full");
                left -= k;
            }
        } else {
            z_stream zs{};
            if (inflateInit2(&zs, -15) != Z_OK) return bad("cannot be inflated");
            int rc = Z_OK;
            while (rc != Z_STREAM_END) {
                if (zs.avail_in == 0) {
                    const size_t k = static_cast<size_t>(std::min<uint64_t>(left, in.size()));
                    if (k == 0 || std::fread(in.data(), 1, k, f) != k) {
                        inflateEnd(&zs);
                        return bad("damaged");
                    }
                    left -= k;
                    zs.next_in = in.data();
                    zs.avail_in = static_cast<uInt>(k);
                }
                zs.next_out = ob.data();
                zs.avail_out = static_cast<uInt>(ob.size());
                rc = inflate(&zs, Z_NO_FLUSH);
                if (rc != Z_OK && rc != Z_STREAM_END) {
                    inflateEnd(&zs);
                    return bad("damaged");
                }
                if (!emit(ob.data(), ob.size() - zs.avail_out)) {
                    inflateEnd(&zs);
                    return bad("damaged, or the disk is full");
                }
            }
            inflateEnd(&zs);
        }
        if (got != e.us || static_cast<uint32_t>(crc) != e.crc) return bad("damaged (checksum)");
        return true;
    }
};

// ---- the manifest: read with geo's JSON reader, written back with this (members kept in their order) ---------------
void jdump(const geo::Json& j, std::string& o) {
    switch (j.type) {
    case geo::Json::NUL: o += "null"; break;
    case geo::Json::BOOL: o += j.b ? "true" : "false"; break;
    case geo::Json::NUM: {
        char b[40];
        if (!is_finite_value(j.n)) std::snprintf(b, sizeof b, "null");
        else if (j.n == std::floor(j.n) && std::fabs(j.n) < 9e15) std::snprintf(b, sizeof b, "%lld", static_cast<long long>(j.n));
        else std::snprintf(b, sizeof b, "%.17g", j.n);
        o += b;
        break;
    }
    case geo::Json::STR: o += "\"" + json_escape(j.s) + "\""; break;
    case geo::Json::ARR:
        o += "[";
        for (size_t i = 0; i < j.a.size(); i++) {
            if (i) o += ",";
            jdump(j.a[i], o);
        }
        o += "]";
        break;
    case geo::Json::OBJ:
        o += "{";
        for (size_t i = 0; i < j.o.size(); i++) {
            if (i) o += ",";
            o += "\"" + json_escape(j.o[i].first) + "\":";
            jdump(j.o[i].second, o);
        }
        o += "}";
        break;
    }
}
geo::Json jnum(double v) {
    geo::Json j;
    j.type = geo::Json::NUM;
    j.n = v;
    return j;
}
geo::Json jstr(const std::string& s) {
    geo::Json j;
    j.type = geo::Json::STR;
    j.s = s;
    return j;
}
geo::Json jarr() {
    geo::Json j;
    j.type = geo::Json::ARR;
    return j;
}
geo::Json jobj() {
    geo::Json j;
    j.type = geo::Json::OBJ;
    return j;
}
geo::Json* jget(geo::Json& o, const std::string& k) {
    for (auto& [kk, v] : o.o)
        if (kk == k) return &v;
    return nullptr;
}
void jset(geo::Json& o, const std::string& k, geo::Json v) {
    if (geo::Json* x = jget(o, k)) *x = std::move(v);
    else o.o.emplace_back(k, std::move(v));
}

// ---- can it be written on? "" yes, else why not (a person's words, short) -----------------------------------------
// a DoA log (DoaFileWriter's SQLite layout: table entries with its columns; meta's format_version 1 or none)
std::string dlog_why(const std::string& path) {
    char hdr[16] = {};
    if (FILE* p = std::fopen(path.c_str(), "rb")) {
        const size_t got = std::fread(hdr, 1, sizeof hdr, p);
        std::fclose(p);
        if (got != sizeof hdr || std::memcmp(hdr, "SQLite format 3", 16) != 0) return "not an SQLite DoA log";
    } else {
        return "it cannot be read";
    }
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return "it cannot be opened";
    }
    std::set<std::string> cols;
    sqlite3_stmt* q = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info(entries)", -1, &q, nullptr) == SQLITE_OK)
        while (sqlite3_step(q) == SQLITE_ROW)
            if (const unsigned char* t = sqlite3_column_text(q, 1)) cols.insert(reinterpret_cast<const char*>(t));
    if (q) sqlite3_finalize(q);
    std::string why;
    static const char* need[] = {"ts_ms", "decimator_id", "bearing_deg", "confidence", "power_db", "freq_hz", "antenna", "station_id", "lat", "lon",
                                 "gps_heading", "compass_heading", "heading_sensor", "spectrum", "spectrum_len", "spec_min_db", "spec_max_db"};
    if (cols.empty()) why = "not a DoA log of this receiver";
    else
        for (const char* c : need)
            if (!cols.count(c)) why = "an older DoA log layout";
    if (why.empty()) {
        q = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT value FROM meta WHERE key='format_version'", -1, &q, nullptr) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW) {
            const unsigned char* t = sqlite3_column_text(q, 0);
            if (!t || std::strcmp(reinterpret_cast<const char*>(t), "1") != 0) why = "a DoA log of another version";
        }
        if (q) sqlite3_finalize(q);
    }
    sqlite3_close(db);
    return why;
}
// a CSV in this receiver's line layout (format_doa_csv_line): its last line - 17 fields and the spectrum, field 14
// "R" or P<flags>, 15-17 "R"; the file ends with its line's end (empty: fine)
std::string csv_why(const std::string& path) {
    std::error_code ec;
    const uint64_t len = static_cast<uint64_t>(std::filesystem::file_size(path, ec));
    if (ec) return "it cannot be read";
    if (len == 0) return "";
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return "it cannot be read";
    char hdr[16] = {};
    const size_t hg = std::fread(hdr, 1, sizeof hdr, f);
    if (hg == sizeof hdr && std::memcmp(hdr, "SQLite format 3", 16) == 0) {
        std::fclose(f);
        return "an SQLite file, not a CSV";
    }
    const size_t tn = static_cast<size_t>(std::min<uint64_t>(len, 1 << 16));
    std::string t(tn, '\0');
    const bool ok = seek64(f, static_cast<int64_t>(len - tn)) == 0 && std::fread(&t[0], 1, tn, f) == tn;
    std::fclose(f);
    if (!ok) return "it cannot be read";
    if (t.back() != '\n') return "its last line is cut short";
    t.pop_back();
    const size_t b = t.rfind('\n');
    const std::string line = b == std::string::npos ? (tn == len ? t : std::string()) : t.substr(b + 1);
    if (line.empty()) return "an older CSV layout";
    std::vector<std::string> fs;
    for (size_t a = 0;;) {
        const size_t c = line.find(',', a);
        std::string x = line.substr(a, c == std::string::npos ? std::string::npos : c - a);
        while (!x.empty() && (x.front() == ' ')) x.erase(0, 1);
        while (!x.empty() && (x.back() == ' ' || x.back() == '\r')) x.pop_back();
        fs.push_back(x);
        if (c == std::string::npos) break;
        a = c + 1;
    }
    auto digits = [](const std::string& x, size_t from) { return x.size() > from && x.find_first_not_of("0123456789", from) == std::string::npos; };
    if (fs.size() < 17 || !digits(fs[0], 0) || !(fs[13] == "R" || (fs[13].size() > 1 && fs[13][0] == 'P' && digits(fs[13], 1))) || fs[14] != "R" ||
        fs[15] != "R" || fs[16] != "R")
        return "an older CSV layout";
    return "";
}
// a saved recording's / an export's zip of this version: manifest.json "kraken_doa recording" version 1, a
// bearings.sqlite stored or deflated (its layout checked once copied out); *man: the manifest
std::string zip_why(ZipIn& z, geo::Json* man) {
    const ZipIn::Ent* m = z.find("manifest.json");
    const ZipIn::Ent* b = z.find("bearings.sqlite");
    if (!m || !b) return "not a recording saved by this receiver";
    std::string txt, why;
    if (!z.read_to(*m, 1 << 20, &txt, nullptr, &why)) return why;
    if (!geo::json_parse(txt, man) || man->type != geo::Json::OBJ || man->str("format") != "kraken_doa recording") return "not a recording saved by this receiver";
    const geo::Json* v = man->get("version");
    if (!v || v->type != geo::Json::NUM || v->n != 1) return "made by another receiver version";
    if (b->flags & 1 || (b->method != 0 && b->method != 8)) return "its bearings cannot be read";
    return "";
}

std::string ap_kind(const std::string& n) {
    auto ends = [&](const char* x) {
        const size_t k = std::strlen(x);
        if (n.size() <= k) return false;
        for (size_t i = 0; i < k; i++)
            if (std::tolower(static_cast<unsigned char>(n[n.size() - k + i])) != x[i]) return false;
        return true;
    };
    if (ends(".zip")) return "zip";
    if (ends(".sqlite") || ends(".sqlite3") || ends(".db") || ends(".db3")) return "sqlite";
    if (ends(".csv")) return "csv";
    return "";
}
std::string ap_work(const std::string& name) { return doa_recordings_dir() + "/" + name + ".app-bearings.tmp"; }
void ap_rm(const std::string& p) {
    std::error_code ec;
    for (const char* x : {"", "-wal", "-shm", "-journal"}) std::filesystem::remove(p + x, ec);
}
void ap_mark(const std::string& name, const std::string& kind) {
    const std::string tmp = std::string(AP_MARK) + ".tmp";
    if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
        const std::string s = "{\"name\":\"" + json_escape(name) + "\",\"kind\":\"" + kind + "\"}\n";
        bool ok = std::fwrite(s.data(), 1, s.size(), f) == s.size() && std::fflush(f) == 0 && ::fsync(::fileno(f)) == 0;
        ok = std::fclose(f) == 0 && ok;
        if (ok && fs_replace(tmp, AP_MARK) == 0) return;
    }
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
}
void ap_unmark() {
    std::error_code ec;
    std::filesystem::remove(AP_MARK, ec);
}

void ap_set(const std::function<void(ApState&)>& f) {
    {
        std::lock_guard<std::mutex> lk(ap_mu);
        f(ap);
        ap_pin_locked();
    }
    bhist::poke_status();
}

// the last spectrum file this session wrote into the zip: written again, longer, by the next commit while its first
// line is still held and it is not full - else it stays, and what was recorded since goes into a further one (the
// memory alone holds 30 minutes: a file written from it must not shrink with it)
struct ApSpec {
    std::string name;
    int64_t t0 = 0, t1 = 0;
};

// ---- a zip's commit: the new zip beside it, then put in place. *added: the audio entries it holds of this session
// (the next commit writes them again, longer); false + *why: nothing changed (the file is the old one)
int64_t file_len(const std::string& p) {
    std::error_code ec;
    const auto n = std::filesystem::file_size(p, ec);
    return ec ? 0 : static_cast<int64_t>(n);
}
// how long until the next commit: what one writes - the zip, the bearings' snapshot - at AP_RATE
int64_t ap_every(const std::string& name) {
    return std::max(AP_COMMIT_MS, (file_len(doa_recordings_dir() + "/" + name) + file_len(ap_work(name))) / AP_RATE);
}
bool zip_commit(const std::string& name, int64_t since, int64_t until, std::set<std::string>* added, ApSpec* aspec, int64_t deadline, int64_t* rows_out,
                std::string* why) {
    const std::string dir = doa_recordings_dir(), path = dir + "/" + name, tmp = path + ".app.tmp", snap = path + ".app-snap.tmp",
                      work = ap_work(name);
    std::vector<Part> parts;
    Zip z;
    auto fail = [&](const std::string& w) {
        for (auto& p : parts)
            if (p.s) baud::ogg_cancel(p.s);
        z.abandon();
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        ap_rm(snap);
        *why = w;
        return false;
    };
    auto late = [&] { return ap_cancel.load() || (deadline && now_ms() > deadline); };
    // 1. the bearings so far: a consistent copy of the working copy (its session writes on meanwhile)
    ap_rm(snap);
    if (const int64_t fr = free_bytes(dir), need = 2 * file_len(work) + file_len(path) + FREE_RESERVE; fr < need)   // (before anything is written)
        return fail("not enough disk space: free " + mb_text(need - fr) + " more");
    int64_t rows = 0;
    {
        sqlite3* db = nullptr;
        bool ok = sqlite3_open_v2(work.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
        sqlite3_busy_timeout(db, 5000);
        if (ok) {
            char* e = nullptr;
            const std::string q = "VACUUM INTO '" + [&] { std::string x; for (char c : snap) { x += c; if (c == '\'') x += c; } return x; }() + "'";
            ok = sqlite3_exec(db, q.c_str(), nullptr, nullptr, &e) == SQLITE_OK;
            if (e) sqlite3_free(e);
        }
        if (db) sqlite3_close(db);
        if (!ok) return fail("the bearings could not be copied");
        db = nullptr;
        sqlite3_stmt* q = nullptr;
        if (sqlite3_open_v2(snap.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(db, "SELECT count(*) FROM entries", -1, &q, nullptr) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW)
            rows = sqlite3_column_int64(q, 0);
        if (q) sqlite3_finalize(q);
        if (db) sqlite3_close(db);
    }
    // 2. the zip as it is now, its manifest
    ZipIn in;
    geo::Json man;
    {
        std::string w;
        if (!in.open(path, &w)) return fail(name + ": " + w);
        w = zip_why(in, &man);
        if (!w.empty()) return fail(name + ": " + w);
    }
    // 3. the audio since the load: each track, each OGG_PART_MS from the load (planned: its size and runs)
    uint64_t audio_total = 0;
    for (const auto& [tr, fq] : bhist::track_freqs()) {
        if (late()) return fail("stopped");
        const std::vector<int64_t> wins = baud::held_windows(tr, since - since % 1000, until, OGG_PART_MS, nullptr);
        const std::vector<int> decs = wins.empty() ? std::vector<int>() : bhist::track_lanes(tr, since / 1000, (until + 999) / 1000);
        for (const int64_t w : wins) {
            baud::Fetch f;
            f.track = tr;
            f.t0 = std::max(w, since);
            f.t1 = std::min(until, w + OGG_PART_MS);
            f.ogg = true;
            f.by_start = true;
            Opened r;
            ogg_open_wait(f, &r, &ap_cancel);
            if (r.code == 0) return fail(r.msg);
            if (r.code == 404) continue;
            if (r.code != 200 || !r.s) return fail("the audio could not be read: " + r.msg);
            Part p;
            p.track = tr;
            p.freq = fq;
            p.decs = decs;
            p.total = r.total;
            p.f = f;
            p.runs = baud::ogg_runs(r.s, &p.audio_ms);
            p.name = part_name(tr, fq, decs, p.runs.empty() ? f.t0 : p.runs.front().first);
            baud::ogg_cancel(r.s);
            audio_total += r.total;
            parts.push_back(std::move(p));
        }
    }
    // (the spectrum: from this session's last file on, or from its end - its first new file made now, to know which)
    std::string again;   // (the entry written again)
    int64_t spos = since, spec_total = 0;
    tspec::File sfirst;
    {
        std::string e;
        if (!aspec->name.empty()) {
            if (aspec->t1 - aspec->t0 < tspec::FILE_MS * 9 / 10) {
                spos = aspec->t0;
                if (!tspec::next_file(&spos, until, &sfirst, &e, &ap_cancel)) return fail(e);
                if (sfirst.rows && sfirst.t0 <= aspec->t0 && sfirst.t1 >= aspec->t1) again = aspec->name;
            }
            if (again.empty()) spos = aspec->t1, sfirst = tspec::File{};
        }
        if (again.empty() && !tspec::next_file(&spos, until, &sfirst, &e, &ap_cancel)) return fail(e);
        std::vector<int64_t> v;
        if (!tspec::span_bytes({{spos, std::max(until, spos + 1)}}, &v, &ap_cancel)) return fail("the spectrum could not be read");
        spec_total = static_cast<int64_t>(sfirst.data.size()) + v[0];
    }
    std::error_code ec;
    const int64_t ssz = static_cast<int64_t>(std::filesystem::file_size(snap, ec));
    if (ec) return fail("the bearings' copy is gone");
    {
        const int64_t fr = free_bytes(dir), need = static_cast<int64_t>(in.len + audio_total) + spec_total + ssz + FREE_RESERVE;
        if (fr < need) return fail("not enough disk space: free " + mb_text(need - fr) + " more");
    }
    // 4. the new zip: the old entries but the bearings, the manifest and this session's audio as they are
    std::set<std::string> names;
    for (const auto& p : parts) names.insert(p.name);
    std::set<std::string> held = names;   // (every entry's name: the spectrum files' names are new ones)
    if (!z.open(tmp, now_ms())) return fail("cannot write next to " + name);
    for (const auto& e : in.es) {
        if (late()) return fail("stopped");
        if (e.name == "bearings.sqlite" || e.name == "manifest.json" || added->count(e.name) || names.count(e.name) || (!again.empty() && e.name == again)) continue;
        const int64_t a = in.data_at(e);
        if (a < 0) return fail(name + ": " + e.name + " is damaged");
        if (!z.copy(e.name, e.method, e.crc, e.cs, e.us, in.f, a)) return fail("writing failed (disk full?)");
        held.insert(e.name);
    }
    {
        FILE* sf = std::fopen(snap.c_str(), "rb");
        if (!sf) return fail("cannot read the bearings' copy");
        bool ok = z.begin("bearings.sqlite", 8, static_cast<uint64_t>(ssz));
        std::vector<char> buf(1 << 20);
        size_t n;
        while (ok && (n = std::fread(buf.data(), 1, buf.size(), sf)) > 0) ok = z.data(buf.data(), n);
        std::fclose(sf);
        if (!ok || !z.end()) return fail("writing failed (disk full?)");
        ap_rm(snap);
    }
    std::vector<Part> kept;
    for (auto& p : parts) {
        if (late()) return fail("stopped");
        Opened r;
        ogg_open_wait(p.f, &r, &ap_cancel);
        if (r.code == 0) return fail(r.msg);
        if (r.code == 404) continue;
        if (r.code != 200 || !r.s) return fail("the audio could not be read: " + r.msg);
        p.s = r.s;
        p.total = r.total;
        p.runs = baud::ogg_runs(r.s, &p.audio_ms);
        if (!z.begin(p.name, 0, p.total)) return fail("writing failed (disk full?)");
        uint64_t got = 0;
        while (got < p.total) {
            if (late()) return fail("stopped");
            struct R {
                std::string piece;
                bool ok = false;
            };
            auto h = std::make_shared<Hand<R>>();
            bool asked = false;
            for (int i = 0; i < 300 && !asked && !ap_cancel.load(); i++) {
                asked = baud::ogg_next(p.s, [h](std::string piece, bool ok) { h->give(R{std::move(piece), ok}); });
                if (!asked) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            R rr;
            if (!asked || !h->take(&rr, 600000, &ap_cancel)) return fail("the audio store did not answer");
            if (!rr.ok) return fail("the audio changed meanwhile");
            if (rr.piece.empty()) break;
            if (!z.data(rr.piece.data(), rr.piece.size())) return fail("writing failed (disk full?)");
            got += rr.piece.size();
        }
        if (got != p.total || !z.end()) return fail("the audio changed meanwhile");
        p.s.reset();
        kept.push_back(std::move(p));
    }
    parts.swap(kept);
    std::vector<SpecFile> spec;
    for (tspec::File f = std::move(sfirst); f.rows;) {
        if (late()) return fail("stopped");
        const SpecFile sf = spec_file(f, &held);
        if (!z.begin(sf.name, 0, f.data.size()) || !z.data(f.data.data(), f.data.size()) || !z.end()) return fail("writing failed (disk full?)");
        spec.push_back(sf);
        std::string e;
        f = tspec::File{};
        if (spos < until && !tspec::next_file(&spos, until, &f, &e, &ap_cancel)) return fail(e);
    }
    // 5. the manifest: as it was, its audio list without this session's earlier entries and with the new ones, the
    // bearings' rows, and "appended": [{t0, t1, rows}] (this session's member written again)
    {
        geo::Json au = jarr();
        if (geo::Json* old = jget(man, "audio"); old && old->type == geo::Json::ARR)
            for (auto& x : old->a)
                if (!(x.type == geo::Json::OBJ && added->count(x.str("file")))) au.a.push_back(x);
        for (const auto& p : parts) {
            geo::Json o = jobj();
            jset(o, "file", jstr(p.name));
            jset(o, "track", jnum(static_cast<double>(p.track)));
            jset(o, "freq_hz", jnum(static_cast<double>(std::llround(p.freq))));
            geo::Json d = jarr();
            for (int x : p.decs) d.a.push_back(jnum(x));
            jset(o, "decimators", d);
            jset(o, "audio_ms", jnum(static_cast<double>(p.audio_ms)));
            jset(o, "bytes", jnum(static_cast<double>(p.total)));
            jset(o, "rate", jnum(48000));
            geo::Json rs = jarr();
            for (const auto& [a, g] : p.runs) {
                geo::Json r2 = jarr();
                r2.a.push_back(jnum(static_cast<double>(a)));
                r2.a.push_back(jnum(static_cast<double>(g)));
                rs.a.push_back(r2);
            }
            jset(o, "runs", rs);
            au.a.push_back(o);
        }
        jset(man, "audio", au);
        // (a zip of an older receiver has no "spectrum": it gets one)
        geo::Json sp = jarr();
        if (geo::Json* old = jget(man, "spectrum"); old && old->type == geo::Json::ARR)
            for (auto& x : old->a)
                if (!(x.type == geo::Json::OBJ && !again.empty() && x.str("file") == again)) sp.a.push_back(x);
        for (const auto& f : spec) {
            geo::Json o = jobj();
            jset(o, "file", jstr(f.name));
            for (const auto& [k, v] : {std::pair<const char*, int64_t>{"t0", f.t0}, {"t1", f.t1}, {"rows", f.rows}, {"chunks", f.chunks}, {"bytes", f.bytes}})
                jset(o, k, jnum(static_cast<double>(v)));
            sp.a.push_back(o);
        }
        jset(man, "spectrum", sp);
        if (geo::Json* b = jget(man, "bearings"); b && b->type == geo::Json::OBJ) jset(*b, "rows", jnum(static_cast<double>(rows)));
        geo::Json ap2 = jarr();
        if (geo::Json* old = jget(man, "appended"); old && old->type == geo::Json::ARR)
            for (auto& x : old->a)
                if (!(x.type == geo::Json::OBJ && x.get("t0") && x.get("t0")->type == geo::Json::NUM && x.get("t0")->n == static_cast<double>(since))) ap2.a.push_back(x);
        geo::Json me = jobj();
        jset(me, "t0", jnum(static_cast<double>(since)));
        jset(me, "t1", jnum(static_cast<double>(until)));
        jset(me, "saved", jnum(static_cast<double>(now_ms())));
        ap2.a.push_back(me);
        jset(man, "appended", ap2);
        std::string s;
        jdump(man, s);
        s += "\n";
        if (!z.begin("manifest.json", 8, s.size()) || !z.data(s.data(), s.size()) || !z.end()) return fail("writing failed (disk full?)");
    }
    if (!z.finish() || !z.close_sync()) return fail("writing failed (disk full?)");
    if (late()) return fail("stopped");
    if (fs_replace(tmp, path) != 0) return fail("the new file could not be put in place");
    fs_fsync_dir(dir);
    added->clear();
    for (const auto& p : parts) added->insert(p.name);
    if (!spec.empty()) *aspec = {spec.back().name, spec.back().t0, spec.back().t1};
    *rows_out = rows;
    return true;
}

// the thread of one file written on: the session followed (its rows, its syncs), a zip's commits, the end
void ap_main(uint64_t id, std::string name, std::string kind, int64_t since, uint64_t sid) {
#ifdef __linux__
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
#endif
    std::set<std::string> added;
    ApSpec aspec;
    int64_t every = kind == "zip" ? ap_every(name) : AP_COMMIT_MS, next = now_ms() + every;
    uint64_t last_syncs = 0;
    auto commit = [&](int64_t deadline) {
        const int64_t t0 = now_ms();
        int64_t rows = 0;
        std::string why;
        const bool ok = zip_commit(name, since, t0 / 1000 * 1000, &added, &aspec, deadline, &rows, &why);
        const int64_t took = now_ms() - t0;
        every = std::max(ap_every(name), took * AP_DUTY);
        next = now_ms() + every;
        std::error_code ec;
        const int64_t sz = static_cast<int64_t>(std::filesystem::file_size(doa_recordings_dir() + "/" + name, ec));
        ap_set([&](ApState& s) {
            if (s.id != id) return;
            s.took_ms = took;
            s.every_ms = every;
            if (ok) {
                s.commits++;
                s.commit_ms = t0;
                s.ver++;
                s.err.clear();
                if (!ec) s.bytes = sz;
            } else {
                s.err = why;
            }
        });
        if (ok) bhist::mark_files_changed();
        else std::cerr << "Continue writing: " << name << ": " << why << std::endl;
        return ok;
    };
    for (;;) {
        const bhist::AppendInfo i = bhist::append_info(sid);
        bool poke = false;
        {
            std::lock_guard<std::mutex> lk(ap_mu);
            if (ap.id == id) {
                if (ap.rows != i.entries) ap.rows = i.entries, poke = true;
                if (kind != "zip" && i.syncs != last_syncs) {
                    last_syncs = i.syncs;
                    ap.syncs = i.syncs;
                    ap.ver++;
                    ap.bytes = static_cast<int64_t>(i.bytes);
                    ap.commit_ms = now_ms();
                    poke = true;
                }
                if (ap.state == "writing" && !i.err.empty() && ap.err != i.err) ap.err = i.err, poke = true;
            }
        }
        if (poke) {
            bhist::poke_status();
            if (kind != "zip") bhist::mark_files_changed();
        }
        if (i.known && i.done) break;   // (stopped, or the program stops: bhist's stop closes it)
        if (!i.known) break;
        if (ap_stop_req.load()) {
            bhist::append_stop(sid);
            ap_set([&](ApState& s) { if (s.id == id && s.state == "writing") s.state = "stopping"; });
            for (int k = 0; k < 600 && !bhist::append_info(sid).done; k++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            break;
        }
        if (kind == "zip" && now_ms() >= next) commit(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    const bhist::AppendInfo i = bhist::append_info(sid);
    bool ok = true;
    if (kind == "zip") {
        // (the last rows: the session closed its file - a last commit, at a stop of the program bounded in time)
        ok = commit(stopping.load() ? now_ms() + 20000 : 0);
        ap_rm(ap_work(name));
    }
    ap_unmark();
    std::error_code ec;
    const int64_t sz = static_cast<int64_t>(std::filesystem::file_size(doa_recordings_dir() + "/" + name, ec));
    ap_set([&](ApState& s) {
        if (s.id != id) return;
        s.t1 = now_ms();
        s.rows = i.entries;
        if (!ec) s.bytes = sz;
        if (kind != "zip") s.ver++;
        if (!i.err.empty()) s.err = i.err;
        s.state = ok && i.err.empty() ? "done" : "error";
    });
    bhist::mark_files_changed();
    std::cout << "Continue writing: " << name << " closed (" << i.entries << " rows added)" << std::endl;
}

// (at the start) a file a crash left being written on: an SQLite file's -wal folded in, a zip's working files removed
// (the zip holds what its last commit put in it; the store holds the rest)
void ap_recover() {
    std::string txt;
    if (FILE* f = std::fopen(AP_MARK, "rb")) {
        char b[4096];
        const size_t n = std::fread(b, 1, sizeof b, f);
        std::fclose(f);
        txt.assign(b, n);
    } else {
        return;
    }
    geo::Json j;
    const std::string name = geo::json_parse(txt, &j) ? doa_sanitize_filename(j.str("name")) : std::string();
    if (!name.empty()) {
        const std::string kind = ap_kind(name), dir = doa_recordings_dir();
        if (kind == "sqlite") {
            std::error_code ec;
            if (std::filesystem::exists(dir + "/" + name + "-wal", ec)) {
                DoaFileWriter w;
                std::string e;
                if (w.open(DoaFormat::SQLITE, dir + "/" + name, &e)) w.close(&e);
            }
        } else if (kind == "zip") {
            ap_rm(ap_work(name));
            ap_rm(dir + "/" + name + ".app-snap.tmp");
            std::error_code ec;
            std::filesystem::remove(dir + "/" + name + ".app.tmp", ec);
        }
        std::cout << "Continue writing: " << name << " was being written when the program stopped - closed" << std::endl;
    }
    ap_unmark();
}

void ap_shutdown() {
    ap_stop_req = true;
    if (ap_thr.joinable()) ap_thr.join();
}

}  // namespace

int64_t audio_pin_ms() { return ap_pin.load(); }

std::string append_member() {
    std::lock_guard<std::mutex> lk(ap_mu);
    std::ostringstream o;
    // (v: the capability - BRG_REC_APPEND / _STOP; an older receiver has no member: its page offers read only)
    o << ",\"append\":{\"v\":1";
    if (ap.id) {
        o << ",\"id\":" << ap.id << ",\"state\":\"" << ap.state << "\",\"name\":\"" << json_escape(ap.name) << "\",\"kind\":\"" << ap.kind
          << "\",\"since\":" << ap.since << ",\"t1\":" << ap.t1 << ",\"rows\":" << ap.rows << ",\"bytes\":" << ap.bytes << ",\"ver\":" << ap.ver
          << ",\"commit_ms\":" << ap.commit_ms << ",\"commits\":" << ap.commits << ",\"every_s\":"
          << (ap.kind == "zip" ? (ap.every_ms ? ap.every_ms : AP_COMMIT_MS) : AP_SYNC_MS) / 1000 << ",\"err\":\"" << json_escape(ap.err) << "\"";
    }
    o << "}";
    return o.str();
}

std::string cmd_append(const std::string& file, bool coherent, bool recording) {
    if (stopping.load()) return "the program is stopping";
    if (playback::active()) return "not while a playback runs";
    if (!coherent) return "only in coherent mode";
    if (!recording) return "bearings are not being recorded";
    const std::string name = doa_sanitize_filename(file);
    if (name.empty() || name != file) return "invalid file name";   // (a bare name of the folder: no path)
    const std::string kind = ap_kind(name);
    if (kind.empty()) return "this kind of file cannot be written";
    {
        std::lock_guard<std::mutex> lk(ap_mu);
        if (ap_active_locked()) return ap.name == name ? "it is being written already" : ap.name + " is being written: close it first";
    }
    if (bhist::name_busy(name)) return "another job writes it";
    if (sv_running.load() && sv_exp.load()) {
        std::lock_guard<std::mutex> lk(mu);
        if (xv.file == name) return "it is being exported";
    }
    const std::string dir = doa_recordings_dir(), path = dir + "/" + name;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return "it is no longer on the receiver";
    std::string why;
    int64_t need = FREE_RESERVE;
    if (kind == "sqlite") why = dlog_why(path);
    else if (kind == "csv") why = csv_why(path);
    else {
        ZipIn z;
        geo::Json man;
        if (!z.open(path, &why)) why = "not a zip file";
        else why = zip_why(z, &man);
        // (the bearings unpacked beside it, and at each commit a copy of them and the new zip)
        if (const ZipIn::Ent* b = z.find("bearings.sqlite")) need += static_cast<int64_t>(std::min<uint64_t>(b->us, 4ull << 30)) * 2 + file_len(path);
    }
    if (!why.empty()) return why;
    if (const int64_t fr = free_bytes(dir); fr < need) return "not enough disk space: free " + mb_text(need - fr) + " more";
    // the session from now on: a zip's opens its working copy once it is made (held until then: its rows wait)
    const std::string target = kind == "zip" ? ap_work(name) : path;
    if (kind == "zip") ap_rm(target);
    std::string err;
    const uint64_t sid = bhist::append_start(kind == "csv" ? DoaFormat::CSV : DoaFormat::SQLITE, target, kind == "zip" ? name + ".app-bearings.tmp" : name, &err,
                                             kind == "zip");
    if (!sid) return err;
    if (ap_thr.joinable()) ap_thr.join();   // (the last one has ended)
    ap_stop_req = false;
    ap_cancel = false;
    const int64_t since = now_ms();
    uint64_t id;
    {
        std::lock_guard<std::mutex> lk(ap_mu);
        ap = ApState{};
        ap.id = id = ++ap_seq;
        ap.name = name;
        ap.kind = kind;
        ap.state = kind == "zip" ? "opening" : "writing";
        ap.since = since;
        ap.sid = sid;
        ap.every_ms = kind == "zip" ? ap_every(name) : AP_SYNC_MS;
        ap_pin_locked();
        std::error_code e2;
        ap.bytes = static_cast<int64_t>(std::filesystem::file_size(path, e2));
    }
    ap_mark(name, kind);
    ap_thr = std::thread([id, name, kind, since, sid, path, target] {
        if (kind == "zip") {
            // the bearings copied out of the zip: the session's file
            std::string w;
            ZipIn z;
            bool ok = z.open(path, &w);
            const ZipIn::Ent* b = ok ? z.find("bearings.sqlite") : nullptr;
            FILE* out = b ? std::fopen(target.c_str(), "wb") : nullptr;
            if (out) {
                ok = z.read_to(*b, 4ull << 30, nullptr, out, &w);
                ok = std::fflush(out) == 0 && ::fsync(::fileno(out)) == 0 && ok;
                ok = std::fclose(out) == 0 && ok;
                if (ok) w = dlog_why(target);
                ok = ok && w.empty();
            } else {
                ok = false;
                if (w.empty()) w = "its bearings cannot be copied";
            }
            if (!ok) {
                bhist::append_stop(sid);
                for (int k = 0; k < 100 && !bhist::append_info(sid).done; k++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                ap_rm(target);
                ap_unmark();
                ap_set([&](ApState& s) {
                    if (s.id != id) return;
                    s.state = "error";
                    s.err = w;
                    s.t1 = now_ms();
                });
                return;
            }
            bhist::append_release(sid);
            ap_set([&](ApState& s) { if (s.id == id && s.state == "opening") s.state = "writing"; });
        }
        ap_main(id, name, kind, since, sid);
    });
    bhist::poke_status();
    std::cout << "Continue writing: " << name << " - new bearings" << (kind == "zip" ? " and audio" : "") << " are added to it" << std::endl;
    return "";
}

void cmd_append_stop() {
    std::lock_guard<std::mutex> lk(ap_mu);
    if (ap_active_locked()) ap_stop_req = true;
}

bool append_busy(const std::string& file) {
    const std::string name = doa_sanitize_filename(file);
    std::lock_guard<std::mutex> lk(ap_mu);
    return !name.empty() && ap_active_locked() && fs_same_name(ap.name, name);
}

}  // namespace brec
