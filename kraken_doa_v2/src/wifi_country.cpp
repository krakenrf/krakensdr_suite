// A Raspberry Pi's WiFi country from the web page - see wifi_country.hpp and
// docs/dev/wifi-country.md (design, privileges, tests).
#include "wifi_country.hpp"

#include "networking/websocket_server.hpp"
#include "utils/json_escape.hpp"
#include "utils/process.hpp"

#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#endif

namespace wificc {
namespace {

struct State {
    std::mutex mu;
    bool ready = false;              // a Raspberry Pi with raspi-config, and the check is done
    std::vector<std::string> cmd;    // sets it, the code appended; empty = this user may not
    std::string codes;               // the countries to choose from, two letters each, in a row
    std::string country;             // "" = none set
    std::string busy;                // the code being set
};
State& S() {
    static State s;
    return s;
}

std::string message_locked(const State& s, const std::string& error = "") {
    std::string m = "{\"wifi_country\":{\"country\":\"" + s.country + "\",\"codes\":\"" + s.codes + "\",\"allowed\":" +
                    (s.cmd.empty() ? "false" : "true") + ",\"busy\":\"" + s.busy + "\"";
    if (!error.empty()) m += ",\"error\":\"" + json_escape(error) + "\"";
    return m + "}}";
}

bool is_code(std::string_view c) {
    return c.size() == 2 && c[0] >= 'A' && c[0] <= 'Z' && c[1] >= 'A' && c[1] <= 'Z';
}

#if defined(__linux__)
constexpr const char* HELPER = "/usr/local/sbin/krakensdr-wifi-country";   // install-pi-service.sh
constexpr const char* RASPI_CONFIG = "/usr/bin/raspi-config";

std::string read_file(const char* path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::string first_existing(std::initializer_list<const char*> paths) {
    for (const char* p : paths)
        if (access(p, F_OK) == 0) return p;
    return "";
}

// raspi-config's own answer: the kernel command line's setting, else what the
// running system uses ("" = none set)
std::string find_country() {
    std::string out;
    if (!kproc::run_capture({RASPI_CONFIG, "nonint", "get_wifi_country"}, 15000, &out)) return "";
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    const std::string c = out.substr(out.rfind('\n') + 1);
    return is_code(c) ? c : "";
}

// ISO 3166 (what raspi-config accepts), of them those the kernel has rules for
std::string find_codes() {
    std::set<std::string> rules, codes;
    // regulatory.db: "RGDB", a version, then entries of a two-letter code + a 2-byte offset, up to a zero
    const std::string db = read_file("/lib/firmware/regulatory.db");
    if (db.compare(0, 4, "RGDB") == 0)
        for (size_t i = 8; i + 4 <= db.size() && db[i] != '\0'; i += 4) rules.insert(db.substr(i, 2));
    std::istringstream tab(read_file("/usr/share/zoneinfo/iso3166.tab"));
    for (std::string line; std::getline(tab, line);)
        if (line.size() > 2 && line[2] == '\t' && is_code(line.substr(0, 2)) &&
            (rules.empty() || rules.count(line.substr(0, 2))))
            codes.insert(line.substr(0, 2));
    std::string s;
    for (const auto& c : codes) s += c;
    return s;
}

// sudo without a password for: the helper (install-pi-service.sh's rule), else
// raspi-config itself (a user with sudo rights for everything)
std::vector<std::string> find_command() {
    const std::string sudo = first_existing({"/usr/bin/sudo", "/bin/sudo"});
    if (sudo.empty()) return {};
    std::vector<std::vector<std::string>> ways;
    if (access(HELPER, X_OK) == 0) ways.push_back({HELPER});
    ways.push_back({RASPI_CONFIG, "nonint", "do_wifi_country"});
    for (const auto& w : ways) {
        std::vector<std::string> ask{sudo, "-n", "-l"}, run{sudo, "-n"};
        ask.insert(ask.end(), w.begin(), w.end());
        ask.push_back("US");
        run.insert(run.end(), w.begin(), w.end());
        std::string out;
        if (kproc::run_capture(ask, 5000, &out)) return run;
    }
    return {};
}

void probe() {
    if (read_file("/sys/firmware/devicetree/base/model").compare(0, 12, "Raspberry Pi") != 0) return;
    if (access(RASPI_CONFIG, X_OK) != 0) return;   // not Raspberry Pi OS, or a container
    const std::string codes = find_codes(), country = find_country();
    const std::vector<std::string> cmd = find_command();
    if (codes.empty()) return;
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    s.codes = codes;
    s.country = country;
    s.cmd = cmd;
    s.ready = true;
    std::cout << "WiFi country: " << (country.empty() ? "not set" : country)
              << (cmd.empty() ? " (this user may not change it: ./install-pi-service.sh --wifi-only)" : "") << std::endl;
    WebSocketServer::broadcast_json_message(message_locked(s));   // pages open since the start
}

void set_country(std::string code, std::vector<std::string> argv) {
    argv.push_back(code);
    std::string out, err;
    if (!kproc::run_capture(argv, 30000, &out)) {
        while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
        err = out.empty() ? "the command failed" : out.substr(out.rfind('\n') + 1).substr(0, 200);
    }
    const std::string now = find_country();
    if (err.empty() && now != code) err = "the country is still " + (now.empty() ? std::string("not set") : now);
    if (err.empty()) std::cout << "WiFi country: set to " << code << std::endl;
    else std::cerr << "WiFi country: " << code << " not set: " << err << std::endl;
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    s.busy.clear();
    s.country = now;
    WebSocketServer::broadcast_json_message(message_locked(s, err));
}
#endif

}  // namespace

void init() {
#if defined(__linux__)
    std::thread(probe).detach();
#endif
}

std::string state_message() {
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.ready) return "";
    return message_locked(s);
}

bool is_command(std::string_view m) { return m.starts_with("WIFI_COUNTRY:"); }

std::string handle_command(std::string_view m, bool from_page) {
    if (!from_page) return "only the page's own setting may do this";
    const std::string code(m.substr(13));
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    std::string why;
    if (!s.ready) return "not a Raspberry Pi";   // (no page shows the setting)
    if (s.cmd.empty()) why = "not allowed without a password";
    else if (!s.busy.empty()) why = "another country is being set";
    else if (!is_code(code)) why = "not a country code";
    else {
        bool known = false;
        for (size_t i = 0; i + 2 <= s.codes.size(); i += 2) known = known || s.codes.compare(i, 2, code) == 0;
        if (!known) why = "not a country with WiFi rules";
    }
    if (!why.empty()) {
        WebSocketServer::broadcast_json_message(message_locked(s, why));
        return why;
    }
#if defined(__linux__)
    s.busy = code;
    WebSocketServer::broadcast_json_message(message_locked(s));
    std::thread(set_country, code, s.cmd).detach();
#endif
    return "";
}

}  // namespace wificc
