// src/submit.cpp - Send IQ to KrakenRF (include/submit.hpp, docs/dev/send-iq.md)
#include "submit.hpp"

#include "config.hpp"
#include "geo_address.hpp"      // geo::Json, geo::json_parse
#include "globals.hpp"
#include "https_client.hpp"
#include "playback.hpp"
#include "recorder.hpp"
#include "sigmf.hpp"
#include "utils/json_escape.hpp"
#include "utils/version_info.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

namespace submit {
namespace {

using geo::Json;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

struct Form {
    std::string purpose, description, contact, terms;
    std::vector<std::string> tags;
};

struct State {
    std::string phase = "idle";   // idle | recording | uploading | done | failed | cancelled
    std::string step;             // recording | preparing | requesting | uploading | retrying | checking
    std::string kind;             // record | file
    std::string name;             // the recording
    std::vector<int> ants;        // the antennas recorded / sent
    int vfo = rec::SINGLE_FULL_BAND;   // record: the full band, or this VFO's band (-1 = the one listened to)
    int seconds = 0;
    int64_t start_ms = 0, total = 0;
    std::string id, status, reason, error, notice;
    uint64_t notice_seq = 0;
    Form form;
};

std::mutex g_mu;                    // g_st
State g_st;
std::atomic<uint64_t> g_ver{1};
std::atomic<int64_t> g_sent{0};     // body bytes of the PUT so far
std::atomic<double> g_bps{0};
std::atomic<bool> g_cancel{false};
std::mutex g_thread_mu;
std::thread g_thread;               // the upload; joined before the next one and at shutdown
// uWS loop only
uint64_t g_sent_ver = 0;
int64_t g_last_push_ms = 0, g_bps_t = 0, g_bps_sent = 0;

void bump() { g_ver.fetch_add(1); }
bool active_locked() { return g_st.phase == "recording" || g_st.phase == "uploading"; }

std::string submit_url() {
    std::string u = SUBMIT_URL;
    if (const char* e = getenv("KRAKEN_SUBMIT_URL"); e && *e) u = e;   // tests
    while (!u.empty() && u.back() == '/') u.pop_back();
    return u;
}

std::string user_agent() {
    const std::string v = appver::get().text;
    return "kraken_doa/" + (v.empty() ? std::string("2") : v) + " (KrakenSDR; Send IQ to KrakenRF)";
}

// control characters out (newlines kept when multiline), trimmed, cut at a
// UTF-8 character boundary
std::string clean_text(const std::string& in, size_t max, bool multiline) {
    std::string s;
    for (char ch : in) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '\t') s += ' ';
        else if (c == '\n' && multiline) s += '\n';
        else if (c >= 0x20 && c != 0x7f) s += ch;
    }
    const size_t b = s.find_first_not_of(" \n");
    if (b == std::string::npos) return "";
    s = s.substr(b, s.find_last_not_of(" \n") - b + 1);
    if (s.size() > max) {
        size_t n = max;
        while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
        s.resize(n);
    }
    return s;
}

bool looks_like_email(const std::string& s) {
    const size_t at = s.find('@');
    if (at == std::string::npos || at == 0 || at > 64 || s.find('@', at + 1) != std::string::npos) return false;
    const std::string dom = s.substr(at + 1);
    const size_t dot = dom.rfind('.');
    if (dom.empty() || dot == std::string::npos || dot == 0 || dom.size() - dot < 3) return false;
    for (char c : s)
        if (c == ' ' || c == '<' || c == '>' || c == '"' || c == ',') return false;
    return true;
}

bool json_int(const Json& j, const std::string& key, int* out) {
    const Json* v = j.get(key);
    if (!v || v->type != Json::NUM || !std::isfinite(v->n) || v->n != std::floor(v->n) || std::fabs(v->n) > 1e9) return false;
    *out = static_cast<int>(v->n);
    return true;
}

std::string parse_form(const Json& j, Form* f) {
    f->purpose = j.str("purpose");
    if (f->purpose != "decoder" && f->purpose != "sigid") return "choose what the recording is for";
    f->description = clean_text(j.str("description"), 4000, true);
    if (f->description.size() < 3) return "describe the signal";
    f->contact = clean_text(j.str("contact"), 254, false);
    if (!f->contact.empty() && !looks_like_email(f->contact)) return "the email address does not look right";
    const Json* c = j.get("consent");
    if (!c || c->type != Json::BOOL || !c->b) return "the terms must be accepted";
    f->terms = j.str("terms");
    if (f->terms != SUBMIT_TERMS_VERSION) return "the page is out of date - reload it";
    if (const Json* t = j.get("tags"); t && t->type == Json::ARR) {
        for (const auto& x : t->a) {
            if (x.type != Json::STR) continue;
            const std::string tag = clean_text(x.s, 40, false);
            if (!tag.empty() && f->tags.size() < 10) f->tags.push_back(tag);
        }
    }
    return "";
}

// --- JSON out (the rewritten metadata) ---
void dump(const Json& j, std::string& o) {
    switch (j.type) {
    case Json::NUL: o += "null"; break;
    case Json::BOOL: o += j.b ? "true" : "false"; break;
    case Json::NUM: {
        char b[40];
        if (!std::isfinite(j.n)) snprintf(b, sizeof b, "null");
        else if (j.n == std::floor(j.n) && std::fabs(j.n) < 9e15) snprintf(b, sizeof b, "%.0f", j.n);   // sample counts exactly
        else snprintf(b, sizeof b, "%.17g", j.n);
        o += b;
        break;
    }
    case Json::STR: o += "\"" + json_escape(j.s) + "\""; break;
    case Json::ARR:
        o += "[";
        for (size_t i = 0; i < j.a.size(); i++) {
            if (i) o += ",";
            dump(j.a[i], o);
        }
        o += "]";
        break;
    case Json::OBJ:
        o += "{";
        for (size_t i = 0; i < j.o.size(); i++) {
            if (i) o += ",";
            o += "\"" + json_escape(j.o[i].first) + "\":";
            dump(j.o[i].second, o);
        }
        o += "}";
        break;
    }
}

bool erase_key(Json* obj, const std::string& key) {
    if (!obj || obj->type != Json::OBJ) return false;
    const auto n = obj->o.size();
    obj->o.erase(std::remove_if(obj->o.begin(), obj->o.end(), [&](const auto& kv) { return kv.first == key; }), obj->o.end());
    return obj->o.size() != n;
}

Json* get_mut(Json* obj, const std::string& key) {
    if (!obj || obj->type != Json::OBJ) return nullptr;
    for (auto& kv : obj->o)
        if (kv.first == key) return &kv.second;
    return nullptr;
}

// What is sent carries nothing about where the receiver is or who runs it:
// the position, heading, track and station ID go; so do the pointers to
// files that are not sent (the collection, a non-conforming dataset) and the
// header / trailing bytes, which are not sent either (the data is the samples
// alone) - then the dataset's SHA-512 no longer matches and goes too.
void strip_metadata(Json* meta) {
    Json* g = get_mut(meta, "global");
    bool data_changed = false;
    for (const char* k : {"core:geolocation", "core:author", "core:collection", "krakensdr:station", "krakensdr:track"}) erase_key(g, k);
    data_changed |= erase_key(g, "core:dataset");
    data_changed |= erase_key(g, "core:trailing_bytes");
    if (Json* caps = get_mut(meta, "captures"); caps && caps->type == Json::ARR) {
        for (auto& c : caps->a) {
            erase_key(&c, "spatial:aperture_azimuth");
            data_changed |= erase_key(&c, "core:header_bytes");
        }
    }
    if (data_changed) erase_key(g, "core:sha512");
}

// --- the form, in what is sent ---
// The archive says by itself what the signal is (the service keeps the form
// in a file of its own next to the archive, and the two get separated):
// - krakensdr:submission = the purpose, the whole description, the tags, the
//   contact address (when one was given), the terms and this receiver's
//   version;
// - core:description ends in " - For KrakenRF: <the description, one line,
//   300 characters>", for readers that know the core keys only. A recording
//   made by Record and upload has that note already (the recorder's notes);
//   it is replaced, so a recording sent again says what the form said last.
// Only what is sent gets these: the recording on the disk stays as it is (no
// address in the user's own files).
const char* const NOTE_MARK = "For KrakenRF: ";

std::string form_note(const Form& f) {
    std::string d = f.description;
    for (char& c : d)
        if (c == '\n') c = ' ';
    return NOTE_MARK + clean_text(d, 300, false);
}

std::string with_note(std::string desc, const Form& f) {
    const std::string mark = std::string(" - ") + NOTE_MARK;
    if (desc.rfind(NOTE_MARK, 0) == 0) desc.clear();
    else if (const size_t at = desc.find(mark); at != std::string::npos) desc.resize(at);
    return desc.empty() ? form_note(f) : desc + " - " + form_note(f);
}

Json jstr(const std::string& s) {
    Json j;
    j.type = Json::STR;
    j.s = s;
    return j;
}

Json submission_json(const Form& f) {
    Json tags;
    tags.type = Json::ARR;
    for (const auto& t : f.tags) tags.a.push_back(jstr(t));
    Json j;
    j.type = Json::OBJ;
    j.o.push_back({"purpose", jstr(f.purpose)});
    j.o.push_back({"description", jstr(f.description)});
    j.o.push_back({"tags", tags});
    if (!f.contact.empty()) j.o.push_back({"contact", jstr(f.contact)});
    j.o.push_back({"terms", jstr(f.terms)});
    j.o.push_back({"app_version", jstr(clean_text(appver::get().text, 64, false))});
    return j;
}

void set_key(Json* obj, const std::string& key, Json v) {
    if (Json* old = get_mut(obj, key)) *old = std::move(v);
    else obj->o.push_back({key, std::move(v)});
}

// a metadata file's global object (a recording made elsewhere may not name
// the krakensdr extension yet)
void add_submission(Json* g, const Form& f) {
    if (!g || g->type != Json::OBJ) return;
    const Json* d = g->get("core:description");
    set_key(g, "core:description", jstr(with_note(d && d->type == Json::STR ? d->s : "", f)));
    set_key(g, "krakensdr:submission", submission_json(f));
    Json* ext = get_mut(g, "core:extensions");
    if (!ext) {
        Json arr;
        arr.type = Json::ARR;
        g->o.push_back({"core:extensions", arr});
        ext = &g->o.back().second;
    }
    if (ext->type != Json::ARR) return;
    for (const auto& e : ext->a)
        if (e.type == Json::OBJ && e.str("name") == "krakensdr") return;
    Json e, opt;
    opt.type = Json::BOOL;
    opt.b = true;
    e.type = Json::OBJ;
    e.o.push_back({"name", jstr("krakensdr")});
    e.o.push_back({"version", jstr(sigmf::KRAKEN_VERSION)});
    e.o.push_back({"optional", opt});
    ext->a.push_back(e);
}

// --- what is sent ---
// one antenna:  <base>/, <base>/<base>.sigmf-meta, <base>/<base>.sigmf-data
// several:      <rec>/, <rec>/<rec>.sigmf-collection (written here: the
//               antennas sent, no station), then each antenna's meta + data
struct Prepared {
    std::vector<rec::Part> parts;
    int64_t total = 0;
    std::string base, recording_json;
    std::vector<int> ants;   // the antennas sent, in stream order
    std::string format;      // the recording's: "full" | "band" | "" (not a KrakenSDR recording)
};

std::string clean_base(const std::string& in) {
    std::string b = in.substr(in.rfind('/') == std::string::npos ? 0 : in.rfind('/') + 1);
    for (char& c : b)
        if (!(isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')) c = '_';
    if (b.size() > 90) b.resize(90);
    while (!b.empty() && b[0] == '.') b.erase(0, 1);
    return b.empty() ? "recording" : b;
}

std::string fmt(double v, int prec) {
    char b[64];
    snprintf(b, sizeof b, "%.*f", prec, v);
    return b;
}

std::string int_list(const std::vector<int>& a, const char* sep) {
    std::string o;
    for (size_t i = 0; i < a.size(); i++) o += (i ? sep : "") + std::to_string(a[i]);
    return o;
}

bool prepare(const std::string& name, const std::vector<int>& want, const Form& form, Prepared* p, std::string* err) {
    const std::string path = rec::item_path(name);
    if (path.empty()) return *err = "no recording named " + name, false;
    if (rec::recording_name() == name) return *err = "it is still being recorded", false;
    sigmf::Recording r;
    if (!sigmf::open_recording(path, &r, err)) return false;
    if (r.streams.empty()) return *err = "the recording holds no samples", false;
    // the streams to send: a one-antenna recording its own; else the antennas asked for
    std::vector<int> have;
    for (size_t i = 0; i < r.streams.size(); i++) have.push_back(r.streams[i].index >= 0 ? r.streams[i].index : static_cast<int>(i));
    std::vector<size_t> pick;
    if (r.streams.size() == 1) {
        pick.push_back(0);
    } else {
        for (int a : want) {
            const auto it = std::find(have.begin(), have.end(), a);
            if (it == have.end())
                return *err = "the recording holds antennas " + int_list(have, ", ") + " - antenna " + std::to_string(a) + " is not in it",
                       false;
            pick.push_back(static_cast<size_t>(it - have.begin()));
        }
        std::sort(pick.begin(), pick.end());
        pick.erase(std::unique(pick.begin(), pick.end()), pick.end());
        if (pick.empty()) return *err = "no antenna chosen", false;
    }
    struct Item {
        const sigmf::Stream* s;
        std::string base, meta;
    };
    std::vector<Item> items;
    Json first_meta;
    for (size_t i : pick) {
        const sigmf::Stream& st = r.streams[i];
        if (st.nch != 1) return *err = "this recording holds several channels in one file - it can't be split", false;
        std::string text;
        if (!sigmf::read_stream_meta(r, st, &text, err)) return false;
        Json meta;
        if (!geo::json_parse(text, &meta) || meta.type != Json::OBJ) return *err = "its metadata is not valid JSON", false;
        strip_metadata(&meta);
        add_submission(get_mut(&meta, "global"), form);
        std::string mt;
        dump(meta, mt);
        if (items.empty()) first_meta = meta;
        items.push_back({&st, clean_base(st.name), mt});
        p->ants.push_back(have[i]);
    }
    for (size_t i = 0; i < items.size(); i++)
        for (size_t j = 0; j < i; j++)
            if (items[i].base == items[j].base) return *err = "two antennas of the recording have the same file name", false;

    const bool multi = items.size() > 1;
    const int64_t mtime = now_ms() / 1000;
    auto mem = [&](std::string m) {
        rec::Part x;
        x.len = m.size();
        x.mem = std::move(m);
        p->parts.push_back(std::move(x));
    };
    auto pad = [&](uint64_t n) {
        if (const uint64_t k = sigmf::tar_pad(n)) mem(std::string(static_cast<size_t>(k), '\0'));
    };
    p->base = multi ? clean_base(r.name) : items[0].base;
    const std::string dir = p->base + "/";
    mem(sigmf::tar_dir_header(dir, mtime));
    if (multi) {
        // a collection of the antennas sent: written here, so nothing of the
        // original's station, track, array settings or VFOs goes along
        std::string sub;
        dump(submission_json(form), sub);
        std::ostringstream c;
        c << "{\"collection\":{\"core:version\":\"" << sigmf::CORE_VERSION << "\",\"core:description\":\""
          << json_escape(with_note(r.description, form)) << "\",\"core:extensions\":[{\"name\":\"spatial\",\"version\":\"" << sigmf::SPATIAL_VERSION
          << "\",\"optional\":true},{\"name\":\"krakensdr\",\"version\":\"" << sigmf::KRAKEN_VERSION
          << "\",\"optional\":true}],\"core:streams\":[";
        for (size_t i = 0; i < items.size(); i++)
            c << (i ? "," : "") << "{\"name\":\"" << json_escape(items[i].base) << "\",\"hash\":\"" << sigmf::sha512_hex(items[i].meta)
              << "\"}";
        c << "],\"spatial:element_geometry\":[";
        const bool geo_ok = r.geometry.size() == r.streams.size();
        for (size_t i = 0; i < pick.size(); i++) {
            c << (i ? "," : "");
            if (geo_ok) {
                const auto& g = r.geometry[pick[i]];
                c << "{\"point\":[" << fmt(g[0], 5) << "," << fmt(g[1], 5) << "," << fmt(g[2], 5) << "]}";
            } else {
                c << "{\"unknown\":true}";
            }
        }
        c << "],\"krakensdr:antennas\":[" << int_list(p->ants, ",") << "]";
        if (!r.format.empty()) c << ",\"krakensdr:format\":\"" << json_escape(r.format) << "\"";
        if (r.format == "band" && r.tuner_hz > 0)
            c << ",\"krakensdr:band\":{\"offset_hz\":" << fmt(r.band_offset_hz, 1) << ",\"tuner_hz\":" << fmt(r.tuner_hz, 0)
              << (r.band_bw_hz > 0 ? ",\"bandwidth_hz\":" + fmt(r.band_bw_hz, 0) : std::string()) << "}";
        c << ",\"krakensdr:channels\":" << items.size() << ",\"krakensdr:submission\":" << sub << "}}";
        const std::string coll = c.str();
        mem(sigmf::tar_file_header(dir + p->base + ".sigmf-collection", coll.size(), mtime));
        mem(coll);
        pad(coll.size());
    }
    for (const Item& it : items) {
        mem(sigmf::tar_file_header(dir + it.base + ".sigmf-meta", it.meta.size(), mtime));
        mem(it.meta);
        pad(it.meta.size());
        mem(sigmf::tar_file_header(dir + it.base + ".sigmf-data", it.s->data_bytes, mtime));
        rec::Part d;
        d.path = it.s->data_path;
        d.off = it.s->data_offset;
        d.len = it.s->data_bytes;
        p->parts.push_back(d);
        pad(it.s->data_bytes);
    }
    mem(std::string(sigmf::TAR_END_BYTES, '\0'));
    p->total = 0;
    for (const auto& x : p->parts) p->total += static_cast<int64_t>(x.len);

    const sigmf::Stream* s = items[0].s;
    const Json* g = first_meta.get("global");
    const std::string dt = g ? g->str("core:datatype") : "";
    // the array's antennas (a recording may hold some of them)
    const Json* ne = g ? g->get("spatial:num_elements") : nullptr;
    const int elements = ne && ne->type == Json::NUM && ne->n >= 1 && ne->n <= 64 ? static_cast<int>(ne->n) : r.channels;
    const double secs = s->rate > 0 ? static_cast<double>(s->data_bytes) / std::max(1, s->dt.bytes()) / s->rate : 0;
    std::ostringstream o;
    o << "{\"datatype\":\"" << json_escape(dt) << "\",\"rate\":" << fmt(s->rate, 3) << ",\"channels\":" << items.size()
      << ",\"antenna\":" << p->ants[0] << ",\"antennas\":[" << int_list(p->ants, ",") << "],\"array_elements\":" << elements
      << ",\"seconds\":" << fmt(secs, 3) << ",\"source\":\"kraken_doa\"";
    if (!s->captures.empty() && s->captures[0].freq_hz > 0) o << ",\"freq_hz\":" << fmt(s->captures[0].freq_hz, 0);
    if (!r.format.empty()) o << ",\"format\":\"" << json_escape(r.format) << "\"";
    o << "}";
    p->recording_json = o.str();
    p->format = r.format;
    return true;
}

// streams the parts: headers from memory, the samples straight from the file
struct PartReader {
    const std::vector<rec::Part>& parts;
    size_t i = 0;
    uint64_t off = 0;
    int fd = -1;
    std::string fd_path;
    explicit PartReader(const std::vector<rec::Part>& p) : parts(p) {}
    ~PartReader() {
        if (fd >= 0) ::close(fd);
    }
    int64_t read(char* buf, size_t max, std::string* err) {
        size_t got = 0;
        while (got < max && i < parts.size()) {
            const rec::Part& p = parts[i];
            if (off >= p.len) {
                i++;
                off = 0;
                continue;
            }
            const size_t n = static_cast<size_t>(std::min<uint64_t>(p.len - off, max - got));
            if (p.path.empty()) {
                memcpy(buf + got, p.mem.data() + off, n);
            } else {
                if (fd_path != p.path) {
                    if (fd >= 0) ::close(fd);
                    fd = ::open(p.path.c_str(), O_RDONLY | O_CLOEXEC);
                    if (fd < 0) return *err = "can't open " + p.path, -1;
                    fd_path = p.path;
                }
                if (!sigmf::read_at(fd, buf + got, n, p.off + off)) return *err = "can't read " + p.path + " (did it change?)", -1;
#ifdef POSIX_FADV_DONTNEED
                posix_fadvise(fd, static_cast<off_t>(p.off + off), static_cast<off_t>(n), POSIX_FADV_DONTNEED);
#endif
            }
            off += n;
            got += n;
        }
        return static_cast<int64_t>(got);
    }
};

// the service's reason, else the HTTP status
std::string answer_error(const https::Response& rs) {
    Json a;
    if (geo::json_parse(rs.body, &a) && a.type == Json::OBJ && !a.str("message").empty()) return a.str("message");
    return "the submission service answered HTTP " + std::to_string(rs.status);
}

void set_locked(const std::string& phase, const std::string& step) {
    g_st.phase = phase;
    g_st.step = step;
    bump();
}

void upload_main(std::string name, std::vector<int> ants, Form form) {
    std::string err;
    auto fail = [&](const std::string& e) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cancel.load()) {
            set_locked("cancelled", "");
            std::cout << "Send IQ: " << name << " - cancelled" << std::endl;
        } else {
            g_st.error = e;
            set_locked("failed", "");
            std::cerr << "Send IQ: " << name << " not sent - " << e << std::endl;
        }
    };
    Prepared p;
    if (!prepare(name, ants, form, &p, &err)) return fail(err);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_st.total = p.total;
        g_st.ants = p.ants;
        set_locked("uploading", "requesting");
    }
    const std::string base_url = submit_url();
    const std::string ua = user_agent();

    // 1. an upload URL for exactly this size
    std::ostringstream b;
    b << "{\"purpose\":\"" << json_escape(form.purpose) << "\",\"size\":" << p.total << ",\"filename\":\"" << json_escape(p.base)
      << ".sigmf\",\"description\":\"" << json_escape(form.description) << "\",\"contact\":\"" << json_escape(form.contact)
      << "\",\"consent\":true,\"terms\":\"" << json_escape(form.terms) << "\",\"app_version\":\""
      << json_escape(clean_text(appver::get().text, 64, false)) << "\",\"tags\":[";
    for (size_t i = 0; i < form.tags.size(); i++) b << (i ? "," : "") << "\"" << json_escape(form.tags[i]) << "\"";
    b << "],\"recording\":" << p.recording_json << "}";
    https::Request rq;
    rq.method = "POST";
    rq.url = base_url + "/v1/submit";
    rq.headers = {{"Content-Type", "application/json"}, {"Accept", "application/json"}, {"X-Submit-Key", SUBMIT_KEY}, {"User-Agent", ua}};
    rq.body = b.str();
    rq.cancel = &g_cancel;
    rq.timeout_s = 30;
    https::Response rs;
    if (!https::request(rq, &rs, &err)) return fail(err);
    if (rs.status != 200) return fail(answer_error(rs));
    Json a;
    if (!geo::json_parse(rs.body, &a) || a.type != Json::OBJ) return fail("a bad answer from the submission service");
    const std::string id = a.str("id"), done_url = a.str("done_url");
    const Json* up = a.get("upload");
    const std::string put_url = up ? up->str("url") : "";
    if (id.empty() || done_url.rfind("/v1/", 0) != 0 || put_url.rfind("https://", 0) != 0)
        return fail("a bad answer from the submission service");
    const int64_t url_from = now_ms();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_st.id = id;
        set_locked("uploading", "uploading");
    }
    std::cout << "Send IQ: " << name << " antennas " << int_list(p.ants, ",") << " -> " << id << " (" << p.total / 1000000.0 << " MB)" << std::endl;

    // 2. the archive, straight to the storage (a broken connection: twice more
    //    on the same URL while it is valid - an hour)
    for (int attempt = 1;; attempt++) {
        PartReader rd(p.parts);
        https::Request put;
        put.method = "PUT";
        put.url = put_url;
        put.headers = {{"Content-Type", "application/x-tar"}, {"User-Agent", ua}};
        put.reader = [&rd](char* buf, size_t max, std::string* e) { return rd.read(buf, max, e); };
        put.body_length = p.total;
        put.cancel = &g_cancel;
        put.progress = [](int64_t sent, int64_t) { g_sent.store(sent); };
        put.timeout_s = 60;
        g_sent.store(0);
        https::Response pr;
        const bool ok = https::request(put, &pr, &err);
        if (g_cancel.load()) return fail("cancelled");
        if (ok && pr.status >= 200 && pr.status < 300) break;
        if (ok) return fail("the storage refused the upload (HTTP " + std::to_string(pr.status) + ")");
        if (attempt >= 3 || now_ms() - url_from > 50LL * 60 * 1000) return fail("the upload failed: " + err);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_st.error = err;
            set_locked("uploading", "retrying");
        }
        std::cerr << "Send IQ: upload attempt " << attempt << " failed (" << err << ") - trying again" << std::endl;
        for (int i = 0; i < 50 * attempt && !g_cancel.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (g_cancel.load()) return fail("cancelled");
        std::lock_guard<std::mutex> lk(g_mu);
        g_st.error.clear();
        set_locked("uploading", "uploading");
    }

    // 3. "it is there": the service checks the archive
    {
        std::lock_guard<std::mutex> lk(g_mu);
        set_locked("uploading", "checking");
    }
    https::Request dq;
    dq.method = "POST";
    dq.url = base_url + done_url;
    dq.headers = {{"Accept", "application/json"}, {"X-Submit-Key", SUBMIT_KEY}, {"User-Agent", ua}};
    dq.timeout_s = 60;
    https::Response ds;
    if (!https::request(dq, &ds, &err)) return fail("sent, but the check failed: " + err);
    if (ds.status != 200) return fail(answer_error(ds));
    Json da;
    geo::json_parse(ds.body, &da);
    // the recordings list says it was uploaded (not when it arrived incomplete)
    if (const std::string stt = da.str("status"); stt == "received" || stt == "suspect")
        rec::note_upload(name, now_ms(), id, stt, p.ants, p.format);
    std::lock_guard<std::mutex> lk(g_mu);
    g_st.status = da.str("status");
    g_st.reason = da.str("reason");
    g_st.error.clear();
    set_locked(g_st.status == "rejected" ? "failed" : "done", "");
    if (g_st.status == "rejected") g_st.error = "the file did not arrive complete (" + g_st.reason + ") - try again";
    std::cout << "Send IQ: " << name << " -> " << id << ": " << g_st.status << (g_st.reason.empty() ? "" : " (" + g_st.reason + ")")
              << std::endl;
}

void launch(std::string name, std::vector<int> ants, Form form) {
    std::lock_guard<std::mutex> lk(g_thread_mu);
    if (g_thread.joinable()) g_thread.join();   // the previous one has ended (its phase is no longer active)
    g_cancel.store(false);
    g_sent.store(0);
    g_thread = std::thread(upload_main, std::move(name), std::move(ants), std::move(form));
}

std::string cancel() {
    std::string name;
    bool was_recording = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!active_locked()) return "";
        g_cancel.store(true);
        name = g_st.name;
        if (g_st.phase == "recording") {
            was_recording = true;
            set_locked("cancelled", "");
        }
    }
    if (was_recording) rec::stop_iq(name);   // the part recorded stays in the list
    std::cout << "Send IQ: cancel " << name << std::endl;
    return "";
}

}  // namespace

bool is_command(std::string_view m) { return m.substr(0, 7) == "SUBMIT_"; }

std::string handle_command(std::string_view m, bool from_page) {
    auto refuse = [&](const std::string& why) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_st.notice = why;
        g_st.notice_seq++;
        bump();
        std::cout << "Send IQ: refused - " << why << std::endl;
        return why;
    };
    if (!from_page) return refuse("only the page's own Upload IQ button can upload IQ to KrakenRF");
    if (m == "SUBMIT_CANCEL") return cancel();
    if (m == "SUBMIT_CLEAR") {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!active_locked()) {
            State st;
            st.notice_seq = g_st.notice_seq;
            g_st = st;
            bump();
        }
        return "";
    }
    const bool record = m.rfind("SUBMIT_RECORD:", 0) == 0, file = m.rfind("SUBMIT_FILE:", 0) == 0;
    if (!record && !file) return refuse("unknown command");
    if (playback::active()) return refuse("Playback: stop the playback to send IQ to KrakenRF");
    bool busy = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        busy = active_locked();
    }
    if (busy) return refuse("a submission is already running");   // (refuse takes g_mu itself)
    Json j;
    if (!geo::json_parse(std::string(m.substr(record ? 14 : 12)), &j) || j.type != Json::OBJ) return refuse("bad request");
    Form f;
    if (std::string e = parse_form(j, &f); !e.empty()) return refuse(e);
    // the antennas: "ants":[0,4] (a page before multi-antenna sends "ant":2)
    std::vector<int> ants;
    if (const Json* a = j.get("ants"); a && a->type == Json::ARR) {
        for (const auto& x : a->a) {
            if (x.type != Json::NUM || x.n != std::floor(x.n) || x.n < 0 || x.n >= MAX_CHANNELS) return refuse("bad antenna number");
            ants.push_back(static_cast<int>(x.n));
        }
    } else if (int ant = -1; json_int(j, "ant", &ant)) {
        if (ant < 0 || ant >= MAX_CHANNELS) return refuse("bad antenna number");
        ants.push_back(ant);
    }
    std::sort(ants.begin(), ants.end());
    ants.erase(std::unique(ants.begin(), ants.end()), ants.end());
    if (ants.empty()) return refuse("no antenna chosen");
    if (record) {
        int seconds = 0;
        if (!json_int(j, "seconds", &seconds) || seconds < SUBMIT_MIN_S || seconds > SUBMIT_MAX_S)
            return refuse("the length must be " + std::to_string(SUBMIT_MIN_S) + " to " + std::to_string(SUBMIT_MAX_S) + " s");
        // the full band (as before: "band" absent), or one VFO's band ("band":"vfo","vfo":id | -1)
        int vfo = rec::SINGLE_FULL_BAND;
        if (const std::string band = j.str("band"); band == "vfo") {
            vfo = -1;
            if (j.get("vfo") && (!json_int(j, "vfo", &vfo) || vfo < -1 || vfo > 999)) return refuse("bad VFO");
        } else if (!band.empty() && band != "full") {
            return refuse("band: full or vfo");
        }
        std::string name;
        const std::string e = rec::start_iq_antennas(ants, seconds, vfo, form_note(f), &name);
        if (!e.empty()) return refuse("can't record: " + e);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            State st;
            st.phase = "recording";
            st.step = "recording";
            st.kind = "record";
            st.name = name;
            st.ants = ants;
            st.vfo = vfo;
            st.seconds = seconds;
            st.start_ms = now_ms();
            st.form = f;
            st.notice_seq = g_st.notice_seq;
            g_st = st;
            g_cancel.store(false);
            bump();
        }
        std::cout << "Send IQ: recording " << seconds << " s of antennas " << int_list(ants, ",")
                  << (vfo == rec::SINGLE_FULL_BAND ? ", full band" : ", VFO band" + (vfo >= 0 ? " D" + std::to_string(vfo) : std::string())) << " ("
                  << name << ")" << std::endl;
        return "";
    }
    const std::string name = j.str("name");
    if (name.empty() || rec::item_path(name).empty()) return refuse("no recording named " + name);
    if (rec::recording_name() == name) return refuse("it is still being recorded");
    {
        std::lock_guard<std::mutex> lk(g_mu);
        State st;
        st.phase = "uploading";
        st.step = "preparing";
        st.kind = "file";
        st.name = name;
        st.ants = ants;
        st.start_ms = now_ms();
        st.form = f;
        st.notice_seq = g_st.notice_seq;
        g_st = st;
        bump();
    }
    launch(name, ants, f);
    return "";
}

std::string state_message() {
    std::lock_guard<std::mutex> lk(g_mu);
    const State& s = g_st;
    std::ostringstream o;
    o << "{\"submit\":{\"phase\":\"" << s.phase << "\",\"step\":\"" << s.step << "\",\"kind\":\"" << s.kind << "\",\"name\":\""
      << json_escape(s.name) << "\",\"ant\":" << (s.ants.empty() ? 0 : s.ants[0]) << ",\"ants\":[" << int_list(s.ants, ",")
      << "],\"band\":\"" << (s.vfo == rec::SINGLE_FULL_BAND ? "full" : "vfo") << "\",\"vfo\":"
      << (s.vfo == rec::SINGLE_FULL_BAND ? -1 : s.vfo) << ",\"seconds\":" << s.seconds;
    if (s.phase == "recording") o << ",\"elapsed_s\":" << fmt(static_cast<double>(now_ms() - s.start_ms) / 1000.0, 1);
    o << ",\"sent\":" << (s.phase == "uploading" || s.phase == "done" ? g_sent.load() : 0) << ",\"total\":" << s.total
      << ",\"bps\":" << fmt(g_bps.load(), 0) << ",\"purpose\":\"" << s.form.purpose << "\",\"id\":\"" << json_escape(s.id)
      << "\",\"status\":\"" << json_escape(s.status) << "\",\"reason\":\"" << json_escape(s.reason) << "\",\"error\":\""
      << json_escape(s.error) << "\",\"notice\":\"" << json_escape(s.notice) << "\",\"notice_seq\":" << s.notice_seq
      << ",\"terms\":\"" << SUBMIT_TERMS_VERSION << "\",\"min_s\":" << SUBMIT_MIN_S << ",\"max_s\":" << SUBMIT_MAX_S << "}}";
    return o.str();
}

std::vector<std::string> tick_messages() {
    std::vector<std::string> out;
    bool start = false, running = false;
    std::string name;
    std::vector<int> ants;
    Form form;
    const int64_t now = now_ms();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_st.phase == "recording" && rec::recording_name() != g_st.name) {
            // the recording has ended (and is written out): complete -> send it
            const rec::LastInfo li = rec::last_info();
            const bool ours = li.kind == "iq" && li.t_ms >= g_st.start_ms;
            if (ours && li.name == g_st.name && li.error.empty() && li.reason == "time limit") {
                g_st.step = "preparing";
                g_st.phase = "uploading";
                start = true;
                name = g_st.name;
                ants = g_st.ants;
                form = g_st.form;
            } else {
                g_st.error = "the recording stopped early (" + (ours ? (li.error.empty() ? li.reason : li.error) : "it ended") +
                             ") - nothing was sent";
                g_st.phase = "failed";
                g_st.step = "";
                std::cerr << "Send IQ: " << g_st.error << std::endl;
            }
            bump();
        }
        running = active_locked();
    }
    if (start) launch(name, ants, form);
    // upload speed, smoothed over a few seconds
    const int64_t sent = g_sent.load();
    if (running && g_bps_t && now > g_bps_t && sent >= g_bps_sent) {
        const double inst = static_cast<double>(sent - g_bps_sent) * 1000.0 / static_cast<double>(now - g_bps_t);
        g_bps.store(g_bps.load() > 0 ? 0.6 * g_bps.load() + 0.4 * inst : inst);
    } else if (!running) {
        g_bps.store(0);
    }
    g_bps_t = now;
    g_bps_sent = sent;
    const uint64_t v = g_ver.load();
    if (v != g_sent_ver || (running && now - g_last_push_ms >= 900)) {
        out.push_back(state_message());
        g_sent_ver = v;
        g_last_push_ms = now;
    }
    return out;
}

void shutdown() {
    g_cancel.store(true);
    std::lock_guard<std::mutex> lk(g_thread_mu);
    if (g_thread.joinable()) g_thread.join();
}

}  // namespace submit
