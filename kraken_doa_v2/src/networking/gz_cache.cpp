#include "networking/gz_cache.hpp"

#include <zlib.h>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>

namespace gzcache {
namespace {

struct Entry {
    std::string version, making;                 // `making`: the version a thread is on
    std::shared_ptr<const std::string> gz;
};
struct State {
    std::mutex m;
    std::map<std::string, Entry> files;
};
// never destroyed: a thread may still be at work when the process ends
State& state() {
    static State* s = new State;
    return *s;
}

bool deflate_all(const std::string& in, std::string* out) {
    z_stream z{};
    if (deflateInit2(&z, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;   // (+16: gzip)
    out->resize(deflateBound(&z, static_cast<uLong>(in.size())));
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = reinterpret_cast<Bytef*>(&(*out)[0]);
    z.avail_out = static_cast<uInt>(out->size());
    const bool ok = deflate(&z, Z_FINISH) == Z_STREAM_END;
    out->resize(z.total_out);
    out->shrink_to_fit();
    deflateEnd(&z);
    return ok;
}

} // namespace

bool accepted(std::string_view h) {
    for (size_t i = 0; i < h.size();) {
        size_t e = h.find(',', i);
        if (e == std::string_view::npos) e = h.size();
        std::string t;   // one coding, without spaces, lower case: "gzip;q=0.5"
        for (char c : h.substr(i, e - i))
            if (c != ' ' && c != '\t') t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        i = e + 1;
        if (t == "gzip") return true;
        if (t.compare(0, 7, "gzip;q=") == 0) return t.find_first_of("123456789", 7) != std::string::npos;
    }
    return false;
}

std::string version_of(const std::string& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return "";
    const auto t = std::filesystem::last_write_time(path, ec);
    if (ec) return "";
    char b[64];
    std::snprintf(b, sizeof b, "%llx-%llx", static_cast<unsigned long long>(size),
                  static_cast<unsigned long long>(t.time_since_epoch().count()));
    return b;
}

std::shared_ptr<const std::string> find(const std::string& key, const std::string& version) {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.m);
    const auto it = s.files.find(key);
    return it != s.files.end() && !version.empty() && it->second.version == version ? it->second.gz : nullptr;
}

void make(const std::string& key, const std::string& version, std::string body) {
    if (version.empty() || body.empty()) return;
    State& s = state();
    {
        std::lock_guard<std::mutex> lk(s.m);
        Entry& e = s.files[key];
        if (e.making == version || (e.version == version && e.gz)) return;
        e.making = version;
    }
    try {
        std::thread([key, version, body = std::move(body)]() {
            auto out = std::make_shared<std::string>();
            const bool ok = deflate_all(body, out.get());
            State& st = state();
            std::lock_guard<std::mutex> lk(st.m);
            Entry& e = st.files[key];
            if (e.making != version) return;   // (a newer version is being made)
            e.making.clear();
            if (ok && out->size() < body.size()) { e.version = version; e.gz = std::move(out); }
        }).detach();
    } catch (const std::system_error&) {       // (no thread: the file goes out as it is)
        std::lock_guard<std::mutex> lk(s.m);
        s.files[key].making.clear();
    }
}

} // namespace gzcache
