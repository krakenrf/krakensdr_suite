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

#include <sys/stat.h>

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

// written owner-only, atomically (a temp file, then fs_replace); false = not saved
bool save(const Store& s) {
    const std::string tmp = std::string(FILE_NAME) + ".tmp";
    std::string data = file_json(s), err;
    const bool ok = tlscert::write_private_file(tmp, data, &err) && fs_replace(tmp, FILE_NAME) == 0;
    std::fill(data.begin(), data.end(), '\0');
    if (!ok) {
        std::cerr << "Decoder secrets: cannot save " << FILE_NAME << (err.empty() ? "" : " (" + err + ")") << std::endl;
        std::remove(tmp.c_str());
    }
    return ok;
}

void tell_pages() { WebSocketServer::broadcast_json_message(state_message()); }

std::string refuse(std::string_view m, const std::string& why) {
    std::cout << "Rejected control message: '" << log_form(m) << "' (" << why << ")" << std::endl;
    WebSocketServer::broadcast_json_message("{\"decoder_secrets_notice\":\"" + json_escape(why) + "\"}");
    return why;
}

}  // namespace

void load() {
    std::ifstream f(FILE_NAME, std::ios::binary);
    if (!f) return;
    std::stringstream ss;
    ss << f.rdbuf();
    std::string text = ss.str();
    geo::Json j;
    const bool parsed = geo::json_parse(text, &j);
    std::fill(text.begin(), text.end(), '\0');
    if (!parsed || j.type != geo::Json::OBJ) {
        std::cerr << "Decoder secrets: " << FILE_NAME << " is not readable JSON - ignored (left as it is)" << std::endl;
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
                    bad++;
                }
            }
            if (list.empty()) s.erase(k);
        }
    // (the file stays owner-only: a copy someone made readable is fixed)
#ifndef _WIN32
    if (chmod(FILE_NAME, 0600) != 0) std::cerr << "Decoder secrets: cannot make " << FILE_NAME << " owner-only" << std::endl;
#endif
    dig::secrets::replace(std::move(s));
    std::cout << "Decoder secrets: " << n << " entr" << (n == 1 ? "y" : "ies") << " loaded" << (bad ? " (" + std::to_string(bad) + " unusable, ignored)" : "")
              << std::endl;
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

std::string log_form(std::string_view m) {
    if (is_command(m)) {
        // DIGITAL_SECRET:<plugin>.<key>:<op> - never the label or the value
        const std::string_view rest = m.substr(std::string_view(PREFIX).size());
        const size_t c1 = rest.find(':');
        const size_t c2 = c1 == std::string_view::npos ? c1 : rest.find(':', c1 + 1);
        std::string o = std::string(PREFIX) + std::string(rest.substr(0, std::min<size_t>(c2, 64)));
        for (char& c : o)
            if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E) c = '?';
        return o;
    }
    if (m.starts_with("DIGITAL_OPT:") && touches_secret(m)) {
        const size_t c1 = m.find(':', 12);
        const size_t c2 = c1 == std::string_view::npos ? c1 : m.find(':', c1 + 1);
        return std::string(m.substr(0, std::min<size_t>(c2, 80))) + ":<withheld>";
    }
    return std::string(m.substr(0, 100));
}

std::string log_form_args(const std::string& key) { return "{\"key\":\"" + json_escape(key.substr(0, 64)) + "\",\"value\":<withheld>}"; }

std::string state_message() {
    const Store s = dig::secrets::copy();
    std::string o = "{\"decoder_secrets\":{";
    bool fo = true;
    for (const auto& [k, list] : s) {
        if (list.empty()) continue;
        o += std::string(fo ? "" : ",") + "\"" + json_escape(k) + "\":[";
        fo = false;
        for (size_t i = 0; i < list.size(); i++)
            o += std::string(i ? "," : "") + "{\"label\":\"" + json_escape(list[i].label) + "\",\"keep\":" +
                 (list[i].keep ? "true" : "false") + "}";
        o += "]";
    }
    o += "}";
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_test) o += ",\"decoder_secrets_test\":true";
    }
    return o + "}";
}

std::string handle_command(std::string_view m, bool from_page) {
    try {
        if (!from_page) return refuse(m, "private-channel keys are entered on the page only");
        if (playback::active()) return refuse(m, "not while a playback runs");
        const std::string_view rest = m.substr(std::string_view(PREFIX).size());
        const std::string opt = option_of(rest);
        const size_t dot = opt.find('.');
        if (!dig::valid_option_key(opt) || !dig::is_secret_option(opt.substr(0, dot), opt.substr(dot + 1)))
            return refuse(m, "not a secret option of an installed decoder");
        std::string_view args = rest.substr(std::min(rest.size(), opt.size() + 1));
        const size_t c1 = args.find(':');
        const std::string op(args.substr(0, c1));
        args = c1 == std::string_view::npos ? std::string_view() : args.substr(c1 + 1);
        const size_t c2 = args.find(':');
        bool ok1 = true, ok2 = true;
        const std::string label = pct_decode(args.substr(0, c2), &ok1);
        std::string arg2 = c2 == std::string_view::npos ? std::string() : pct_decode(args.substr(c2 + 1), &ok2);
        if (!ok1 || !ok2) return refuse(m, "malformed");
        if (!kp::wire::secret_label_ok(label)) return refuse(m, "the name must be 1-64 characters of text");
        Store s = dig::secrets::copy();
        auto& list = s[opt];
        auto it = std::find_if(list.begin(), list.end(), [&](const Entry& e) { return e.label == label; });
        std::string what;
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
                "{\"decoder_secrets_notice\":\"in use, but not saved: decoder_secrets.json can't be written\"}");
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
