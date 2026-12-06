// The decoder plugins' secret options: the store file, the page's commands,
// the pages' view (decoder_secrets.hpp, docs/dev/decoder-secrets.md)
#include "decoder_secrets.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>

#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "../plugins/sdk/kraken_plugin.hpp"   // kp::wire::secret_label_ok / secret_value_ok, SECRETS_MAX
#include "digital/dig_plugin.hpp"
#include "digital/dig_report.hpp"             // dig::valid_option_key
#include "geo_address.hpp"                    // geo::json_parse
#include "networking/websocket_server.hpp"
#include "playback.hpp"
#include "utils/fs_compat.hpp"
#include "utils/json_escape.hpp"
#include "utils/tls_compat.hpp"

namespace decsecret {

using dig::secrets::Entry;
using dig::secrets::Store;

const char* const AI_REFUSAL =
    "Refused: that is a secret option (a private channel's key). Only the user enters it, in the decoder's panel on "
    "the page - the assistant may not set, read or repeat it.";

namespace {

constexpr const char* PREFIX = "DIGITAL_SECRET:";

std::mutex g_mu;                   // the user's store while a playback has the test keys
bool g_test = false;               // a debug playback's test keys are in use
Store g_saved;                     // the user's store meanwhile
// a store that exists but can't be used (unreadable, not a regular file of
// this user, a symlink, the folder not ours): every write is blocked and the
// pages are told - never silently replaced. Set at load()
std::string g_unusable;

std::string pct_decode(std::string_view s, bool* ok) {
    std::string o;
    *ok = true;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '%') {
            o += s[i];
            continue;
        }
        auto hex = [](char c) {
            return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        };
        if (i + 2 >= s.size()) { *ok = false; return o; }   // "%" or "%X" at the end
        const int h = hex(s[i + 1]), l = hex(s[i + 2]);
        if (h < 0 || l < 0) { *ok = false; return o; }
        o += static_cast<char>(h * 16 + l);
        i += 2;
    }
    return o;
}

// "<plugin>.<key>" of a command (after the prefix): up to the next ':'
std::string option_of(std::string_view rest) { return std::string(rest.substr(0, rest.find(':'))); }

// the whole store as the file holds it (values included - only ever written to the 0600 file)
std::string file_json(const Store& s) {
    std::string o = "{\"version\":1,\"options\":{";
    bool fo = true;
    for (const auto& [k, list] : s) {
        if (list.empty()) continue;
        o += std::string(fo ? "" : ",") + "\"" + json_escape(k) + "\":[";
        fo = false;
        for (size_t i = 0; i < list.size(); i++)
            o += std::string(i ? "," : "") + "{\"label\":\"" + json_escape(list[i].label) + "\",\"value\":\"" +
                 json_escape(list[i].value) + "\",\"keep\":" + (list[i].keep ? "true" : "false") + "}";
        o += "]";
    }
    return o + "}}\n";
}

// written owner-only, atomically (a temp file in the same folder, then
// fs_replace, then the folder's entry made durable - on the uWS loop thread:
// a rare user action, a few ms); false = not saved
bool save(const Store& s) {
    if (!g_unusable.empty()) return false;
    const std::string tmp = std::string(FILE_NAME) + ".tmp";
    std::string data = file_json(s), err;
    const bool ok = tlscert::write_private_file(tmp, data, &err) && fs_replace(tmp, FILE_NAME) == 0;
    std::fill(data.begin(), data.end(), '\0');
    if (!ok) {
        std::cerr << "Decoder secrets: cannot save " << FILE_NAME << (err.empty() ? "" : " (" + err + ")") << std::endl;
        std::remove(tmp.c_str());
    } else {
        fs_fsync_dir(DIR_NAME);
    }
    return ok;
}

// the store folder: created owner-only before any plugin can start (the AI
// sandbox masks the folder, so it must exist); "" = usable, else why not
std::string prepare_dir() {
    struct stat st {};
    if (lstat(DIR_NAME, &st) != 0) {
        if (errno != ENOENT) return std::string("the folder ") + DIR_NAME + " can't be checked";
        if (mkdir(DIR_NAME, 0700) != 0 || lstat(DIR_NAME, &st) != 0)
            return std::string("the folder ") + DIR_NAME + " can't be created";
    }
#ifndef _WIN32
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid())
        return std::string(DIR_NAME) + " is not a folder of this user";
    if ((st.st_mode & 077) != 0 && chmod(DIR_NAME, 0700) != 0)
        return std::string("the folder ") + DIR_NAME + " can't be made owner-only";
#else
    if (!(st.st_mode & S_IFDIR)) return std::string(DIR_NAME) + " is not a folder";
#endif
    return "";
}

// the store file's bytes: 1 = read, 0 = there is none, -1 = it exists but
// can't be used (*why). Never follows a symlink; made owner-only BEFORE it
// is read (a copy someone made readable is fixed)
int read_store(std::string* text, std::string* why) {
#ifndef _WIN32
    const int fd = ::open(FILE_NAME, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return 0;
        *why = errno == ELOOP ? "it is a symbolic link" : errno == EACCES ? "it is not readable" : "it can't be opened";
        return -1;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        ::close(fd);
        *why = "it is not a regular file of this user";
        return -1;
    }
    if ((st.st_mode & 0777) != 0600 && fchmod(fd, 0600) != 0) {
        ::close(fd);
        *why = "it can't be made owner-only";
        return -1;
    }
    char buf[4096];
    bool bad = false;
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) bad = true;
        if (n <= 0) break;
        text->append(buf, static_cast<size_t>(n));
        if (text->size() > (1u << 20)) break;   // (far beyond 16 x 1 KB per option: the parse refuses it)
    }
    std::fill(buf, buf + sizeof buf, '\0');
    ::close(fd);
    if (bad) {
        *why = "it can't be read";
        return -1;
    }
    return 1;
#else
    struct stat st {};
    if (stat(FILE_NAME, &st) != 0) {
        if (errno == ENOENT) return 0;
        *why = "it can't be checked";
        return -1;
    }
    if (!(st.st_mode & S_IFREG)) {
        *why = "it is not a regular file";
        return -1;
    }
    std::FILE* f = std::fopen(FILE_NAME, "rb");
    if (!f) {
        *why = "it is not readable";
        return -1;
    }
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text->append(buf, n);
    const bool bad = std::ferror(f) != 0;
    std::fclose(f);
    std::fill(buf, buf + sizeof buf, '\0');
    if (bad) {
        *why = "it can't be read";
        return -1;
    }
    return 1;
#endif
}

void tell_pages() { WebSocketServer::broadcast_json_message(state_message()); }

std::string refuse(std::string_view m, const std::string& why) {
    std::cout << "Rejected control message: '" << log_form(m) << "' (" << why << ")" << std::endl;
    WebSocketServer::broadcast_json_message("{\"decoder_secrets_notice\":\"" + json_escape(why) + "\"}");
    return why;
}

}  // namespace

void load() {
    g_unusable.clear();
    if (std::string why = prepare_dir(); !why.empty()) {
        g_unusable = why;
        std::cerr << "Decoder secrets: " << why << " - no private-channel key loaded, none can be changed" << std::endl;
        return;
    }
    std::string text, why;
    const int got = read_store(&text, &why);
    if (got == 0) return;
    if (got < 0) {
        g_unusable = std::string(FILE_NAME) + ": " + why;
        std::cerr << "Decoder secrets: " << FILE_NAME << " can't be used (" << why
                  << ") - not loaded and left as it is; no key can be changed until it is fixed" << std::endl;
        return;
    }
    geo::Json j;
    const bool parsed = geo::json_parse(text, &j);
    std::fill(text.begin(), text.end(), '\0');
    if (!parsed || j.type != geo::Json::OBJ) {
        // moved aside (owner-only already: read_store), then a fresh store
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::tm tmv{};
        gmtime_r(&now, &tmv);
        std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tmv);
        const std::string aside = std::string(FILE_NAME) + ".corrupt-" + stamp;
        if (std::rename(FILE_NAME, aside.c_str()) != 0) {
            g_unusable = std::string(FILE_NAME) + " is not readable JSON and can't be moved aside";
            std::cerr << "Decoder secrets: " << g_unusable << " - no key can be changed until it is fixed" << std::endl;
            return;
        }
        std::cerr << "Decoder secrets: " << FILE_NAME << " was not readable JSON - moved aside to " << aside
                  << " (owner-only); starting with no entries" << std::endl;
        return;
    }
    Store s;
    size_t n = 0, bad = 0;
    if (const geo::Json* opts = j.get("options"); opts && opts->type == geo::Json::OBJ)
        for (const auto& [k, arr] : opts->o) {
            if (!dig::valid_option_key(k) || arr.type != geo::Json::ARR) {
                bad++;
                continue;
            }
            auto& list = s[k];
            for (const auto& e : arr.a) {
                Entry x;
                x.label = e.str("label");
                x.value = e.str("value");
                const geo::Json* kp_ = e.get("keep");
                x.keep = kp_ && kp_->type == geo::Json::BOOL && kp_->b;
                bool ok = kp::wire::secret_label_ok(x.label) && kp::wire::secret_value_ok(x.value) &&
                          list.size() < kp::wire::SECRETS_MAX;
                for (const auto& y : list) ok = ok && y.label != x.label;
                if (ok) {
                    list.push_back(std::move(x));
                    n++;
                } else {
                    std::fill(x.value.begin(), x.value.end(), '\0');
                    bad++;
                }
            }
            if (list.empty()) s.erase(k);
        }
    dig::secrets::replace(std::move(s));
    std::cout << "Decoder secrets: " << n << " entr" << (n == 1 ? "y" : "ies") << " loaded"
              << (bad ? " (" + std::to_string(bad) + " unusable, ignored)" : "") << std::endl;
}

bool is_command(std::string_view m) { return m.starts_with(PREFIX); }

bool touches_secret(std::string_view m) {
    if (is_command(m)) return true;
    if (!m.starts_with("DIGITAL_OPT:")) return false;
    // DIGITAL_OPT:<vfo>:<plugin>.<key>:<value>
    const size_t c1 = m.find(':', 12);
    if (c1 == std::string_view::npos) return false;
    const size_t c2 = m.find(':', c1 + 1);
    const std::string k(m.substr(c1 + 1, c2 == std::string_view::npos ? std::string_view::npos : c2 - c1 - 1));
    const size_t dot = k.find('.');
    return dot != std::string::npos && dig::is_secret_option(k.substr(0, dot), k.substr(dot + 1));
}

namespace {
// "<plugin>.<key>" as validated: the charset of an option key AND an
// installed plugin's secret option or a stored one; else "<malformed>"
std::string shown_option(std::string_view opt) {
    const std::string o(opt);
    if (!dig::valid_option_key(o)) return "<malformed>";
    const size_t dot = o.find('.');
    if (dig::is_secret_option(o.substr(0, dot), o.substr(dot + 1)) || dig::secrets::has(o)) return o;
    return "<malformed>";
}
bool vfo_digits(std::string_view v) {
    return !v.empty() && v.size() <= 3 && std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; });
}
}  // namespace

std::string log_form(std::string_view m) {
    if (is_command(m)) {
        // DIGITAL_SECRET:<plugin>.<key>:<op> - only what was validated, never
        // a raw piece of the command (a value can sit in any position)
        const std::string rest(m.substr(std::string_view(PREFIX).size()));
        const size_t c1 = rest.find(':');
        std::string o = std::string(PREFIX) + shown_option(rest.substr(0, c1));
        if (c1 != std::string::npos) {
            const size_t c2 = rest.find(':', c1 + 1);
            const std::string op = rest.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
            o += ":" + (op == "set" || op == "del" || op == "keep" ? op : std::string("<malformed>"));
        }
        return o;
    }
    if (m.starts_with("DIGITAL_OPT:") && touches_secret(m)) {
        // DIGITAL_OPT:<vfo>:<plugin>.<key>:<value> (touches_secret validated the key)
        const size_t c1 = m.find(':', 12);
        if (c1 == std::string_view::npos) return "DIGITAL_OPT:<malformed>";
        const size_t c2 = m.find(':', c1 + 1);
        const std::string_view vfo = m.substr(12, c1 - 12);
        return "DIGITAL_OPT:" + std::string(vfo_digits(vfo) ? vfo : std::string_view("<malformed>")) + ":" +
               std::string(m.substr(c1 + 1, c2 == std::string_view::npos ? std::string_view::npos : c2 - c1 - 1)) +
               ":<withheld>";
    }
    if (m.starts_with("DIGITAL_OPT:")) {
        // DIGITAL_OPT:<vfo>:<key>:<value>: the value only for a declared, non-secret
        // option of an installed plugin - a near miss of a secret one ("KEYS",
        // "x.Keys", "keys") may hold a key the user typed or gave the assistant
        const size_t c1 = m.find(':', 12);
        if (c1 == std::string_view::npos) return "DIGITAL_OPT:<malformed>";
        const size_t c2 = m.find(':', c1 + 1);
        const std::string_view vfo = m.substr(12, c1 - 12);
        const std::string key(m.substr(c1 + 1, c2 == std::string_view::npos ? std::string_view::npos : c2 - c1 - 1));
        const size_t dot = key.find('.');
        const bool plugin_key = dig::valid_option_key(key);
        if (plugin_key && dig::is_plain_option(key.substr(0, dot), key.substr(dot + 1))) return std::string(m.substr(0, 100));
        const bool host_key = !key.empty() && key.size() <= 32 && std::all_of(key.begin(), key.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        });
        return "DIGITAL_OPT:" + std::string(vfo_digits(vfo) ? vfo : std::string_view("<malformed>")) + ":" +
               (plugin_key || host_key ? key : std::string("<malformed>")) + ":<withheld>";
    }
    return std::string(m.substr(0, 100));
}

std::string ai_log_form(std::string_view m) {
    if (is_command(m) || m.starts_with("DIGITAL_OPT:")) return log_form(m);
    return std::string(m.substr(0, 200));
}

std::string log_form_args(const std::string& key) {
    const bool ok = dig::valid_option_key(key) || (key.size() <= 32 && std::all_of(key.begin(), key.end(), [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                    }));
    return "{\"key\":\"" + (ok ? key : std::string("<malformed>")) + "\",\"value\":<withheld>}";
}

std::string state_message() {
    const auto s = dig::secrets::labels();   // (no value copied)
    std::string o = "{\"decoder_secrets\":{";
    bool fo = true;
    for (const auto& [k, list] : s) {
        if (list.empty()) continue;
        o += std::string(fo ? "" : ",") + "\"" + json_escape(k) + "\":[";
        fo = false;
        for (size_t i = 0; i < list.size(); i++)
            o += std::string(i ? "," : "") + "{\"label\":\"" + json_escape(list[i].first) + "\",\"keep\":" +
                 (list[i].second ? "true" : "false") + "}";
        o += "]";
    }
    o += "}";
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_test) o += ",\"decoder_secrets_test\":true";
    }
    if (!g_unusable.empty()) o += ",\"decoder_secrets_unusable\":\"" + json_escape(g_unusable) + "\"";
    return o + "}";
}

std::string handle_command(std::string_view m, bool from_page) {
    try {
        if (!from_page) return refuse(m, "private-channel keys are entered on the page only");
        if (playback::active()) return refuse(m, "not while a playback runs");
        if (!g_unusable.empty()) return refuse(m, "the key store can't be used (" + g_unusable + ") - nothing changed");
        const std::string_view rest = m.substr(std::string_view(PREFIX).size());
        const std::string opt = option_of(rest);
        const size_t dot = opt.find('.');
        // set / keep:1 only for an installed plugin's secret option; del / keep:0
        // for anything stored (a plugin removed, an option renamed)
        const bool installed = dig::valid_option_key(opt) && dig::is_secret_option(opt.substr(0, dot), opt.substr(dot + 1));
        const bool stored = dig::valid_option_key(opt) && dig::secrets::has(opt);
        if (!installed && !stored) return refuse(m, "not a secret option of an installed decoder");
        std::string_view args = rest.substr(std::min(rest.size(), opt.size() + 1));
        const size_t c1 = args.find(':');
        const std::string op(args.substr(0, c1));
        args = c1 == std::string_view::npos ? std::string_view() : args.substr(c1 + 1);
        const size_t c2 = args.find(':');
        bool ok1 = true, ok2 = true;
        const std::string label = pct_decode(args.substr(0, c2), &ok1);
        std::string arg2 = c2 == std::string_view::npos ? std::string() : pct_decode(args.substr(c2 + 1), &ok2);
        if (!ok1 || !ok2) return refuse(m, "malformed");
        if (!kp::wire::secret_label_ok(label)) return refuse(m, "the name must be 1-64 bytes of text");
        Store s = dig::secrets::copy();
        auto& list = s[opt];
        auto it = std::find_if(list.begin(), list.end(), [&](const Entry& e) { return e.label == label; });
        std::string what;
        if (!installed && (op == "set" || (op == "keep" && arg2 == "1"))) {
            std::fill(arg2.begin(), arg2.end(), '\0');
            return refuse(m, "its decoder is not installed: the entry can only be removed");
        }
        if (op == "set") {
            const bool good = kp::wire::secret_value_ok(arg2);
            if (!good) {
                std::fill(arg2.begin(), arg2.end(), '\0');
                return refuse(m, "the key must be 1-1024 printable ASCII characters");
            }
            if (it != list.end()) {
                std::fill(it->value.begin(), it->value.end(), '\0');
                it->value = arg2;
                what = "replaced";
            } else {
                if (list.size() >= kp::wire::SECRETS_MAX) return refuse(m, "at most 16 entries");
                list.push_back({label, arg2, false});
                what = "added";
            }
            std::fill(arg2.begin(), arg2.end(), '\0');
        } else if (op == "del") {
            if (it == list.end()) return refuse(m, "no such entry");
            std::fill(it->value.begin(), it->value.end(), '\0');
            list.erase(it);
            what = "removed";
        } else if (op == "keep") {
            if (it == list.end()) return refuse(m, "no such entry");
            if (arg2 != "0" && arg2 != "1") return refuse(m, "keep is 0 or 1");
            it->keep = arg2 == "1";
            what = it->keep ? "Keep on" : "Keep off";
        } else {
            return refuse(m, "unknown operation");
        }
        if (list.empty()) s.erase(opt);
        const bool saved = save(s);
        dig::secrets::replace(std::move(s));
        std::cout << "Decoder secrets: " << opt << ": an entry " << what << (saved ? "" : " (NOT saved)") << std::endl;
        tell_pages();
        if (!saved) {
            WebSocketServer::broadcast_json_message(
                "{\"decoder_secrets_notice\":\"in use, but not saved: the key store can't be written\"}");
        }
        return "";
    } catch (const std::exception&) {
        return refuse(m, "malformed");
    }
}

void playback_begin(Store test) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_test) g_saved = dig::secrets::copy();
        g_test = true;
    }
    dig::secrets::replace(std::move(test));
    tell_pages();
}

void playback_end() {
    Store back;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_test) return;
        g_test = false;
        back.swap(g_saved);
    }
    dig::secrets::replace(std::move(back));
    tell_pages();
}

}  // namespace decsecret
