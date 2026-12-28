#include "digital/dig_report.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "digital/dig_plugin.hpp"   // is_secret_option
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

namespace dig {

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

const char* mode_name(Mode m) {
    switch (m) {
        case Mode::AUTO: return "AUTO";
        case Mode::PLUGIN: return "PLUGIN";
        default: return "OFF";
    }
}

bool valid_plugin_id(const std::string& id) {
    if (id.empty() || id.size() > 32 || id == "sdk" || id == "lib") return false;
    for (char c : id)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    return true;
}

std::string mode_string(Mode m, const std::string& plugin_id) {
    if (m == Mode::PLUGIN) return "PLUGIN:" + plugin_id;
    return mode_name(m);
}

// plugins that were renamed: saved settings still name the old id
std::string renamed_plugin(const std::string& id) {
    if (id == "sfn") return "dtv";            // SFN Separation -> Digital TV (2026-10)
    if (id == "ctcss") return "analog_id";    // CTCSS / DCS -> Analog FM IDs (2026-10-22)
    if (id == "pocsag") return "pagers";      // POCSAG -> Pagers (POCSAG + FLEX, 2026-10-23)
    if (id == "gps") return "gnss";           // GPS L1 C/A -> GNSS, every constellation (2026-10)
    return id;
}

bool parse_mode_string(const std::string& s, Mode* m, std::string* plugin_id) {
    plugin_id->clear();
    if (s == "OFF") { *m = Mode::OFF; return true; }
    if (s == "AUTO") { *m = Mode::AUTO; return true; }
    std::string id;
    if (s.rfind("PLUGIN:", 0) == 0) {
        id = renamed_plugin(s.substr(7));
    } else {
        // the decoders that used to be built in (settings saved before they
        // became plugins, and the old wire names)
        static const std::pair<const char*, const char*> legacy[] = {
            {"P25", "p25"}, {"DMR", "dmr"}, {"TETRA", "tetra"}, {"DSTAR", "dstar"},
            {"D-STAR", "dstar"}, {"NXDN", "nxdn"}, {"MPT1327", "mpt1327"}};
        for (const auto& l : legacy)
            if (s == l.first) id = l.second;
        if (id.empty()) return false;
    }
    if (!valid_plugin_id(id)) return false;
    *m = Mode::PLUGIN;
    *plugin_id = id;
    return true;
}

bool valid_option_key(const std::string& k) {
    size_t dot = k.find('.');
    if (dot == std::string::npos || !valid_plugin_id(k.substr(0, dot))) return false;
    std::string o = k.substr(dot + 1);
    if (o.empty() || o.size() > 32) return false;
    for (char c : o)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

namespace {
std::string pct_encode(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '.' || c == '_' || c == '-') o += static_cast<char>(c);
        else { char b[4]; snprintf(b, sizeof b, "%%%02X", c); o += b; }
    }
    return o;
}
std::string pct_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            o += static_cast<char>(strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            o += s[i];
        }
    }
    return o;
}
}  // namespace

int parse_log_mode(const std::string& v_in) {
    std::string v;
    for (char c : v_in) v += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (v == "0" || v == "off") return LOG_OFF;
    if (v == "1" || v == "log" || v == "on") return LOG_ON;
    if (v == "2" || v == "all" || v == "log all" || v == "log_all" || v == "logall") return LOG_ALL;
    return -1;
}

int parse_pos_s(const std::string& v) {
    if (v.empty() || v.size() > 4) return -1;
    for (char c : v)
        if (c < '0' || c > '9') return -1;
    const int n = std::stoi(v);
    return n >= POS_S_MIN && n <= POS_S_MAX ? n : -1;
}

std::string options_to_string(const Options& o) {
    // v: Show all messages (an older kraken_doa's "Log all"); l: the logging mode; ps: Positions every
    std::string s = std::string("v=") + (o.verbose ? "1" : "0") + "&l=" + std::to_string(o.log) +
                    "&ps=" + std::to_string(o.pos_s);
    if (o.map) s += "&m=1";
    for (const auto& kv : o.plugin) s += "&" + kv.first + "=" + pct_encode(kv.second);
    return s;
}

Options options_from_string(const std::string& s, bool* no_log_key, bool* no_pos_key) {
    Options o;
    if (no_log_key) *no_log_key = false;
    if (no_pos_key) *no_pos_key = false;
    if (s.find('=') == std::string::npos) {
        // old form: verbose/dmr_slot/p25_nac/invert (before the logging mode: Log;
        // the removed Invert option ignored)
        o.log = LOG_ON;
        if (no_log_key) *no_log_key = true;
        if (no_pos_key) *no_pos_key = true;
        int a = 0, b = 0, c = -1;
        if (sscanf(s.c_str(), "%d/%d/%d", &a, &b, &c) == 3) {
            o.verbose = a != 0;
            if (b >= 1 && b <= 2) o.plugin["dmr.slot"] = std::to_string(b);
            if (c >= 0 && c <= 0xFFF) {
                char h[8];
                snprintf(h, sizeof h, "%03X", c);
                o.plugin["p25.nac"] = h;
            }
        }
        return o;
    }
    std::stringstream ss(s);
    std::string kv;
    int log = -1;   // the logging mode (-1 = stored before it existed)
    int pos = -1;   // Positions every (-1 = a bad value: the default)
    bool have_pos = false;   // stored since it is per VFO
    while (std::getline(ss, kv, '&')) {
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string k = kv.substr(0, eq), v = pct_decode(kv.substr(eq + 1));
        const size_t dot = k.find('.');
        if (dot != std::string::npos) k = renamed_plugin(k.substr(0, dot)) + k.substr(dot);
        if (k == "v") o.verbose = v == "1";
        else if (k == "l") log = parse_log_mode(v);
        else if (k == "ps") { pos = parse_pos_s(v); have_pos = true; }
        else if (k == "m") o.map = v == "1";
        // (never a secret option's: those are entries of the secret store, not values here)
        else if (valid_option_key(k) && v.size() <= 100 && !is_secret_option(k.substr(0, k.find('.')), k.substr(k.find('.') + 1)))
            o.plugin[k] = v;
    }
    // stored before the logging mode (2026-11-19): Log, the "Log all" tick
    // (verbose) kept - what the old version wrote (the caller makes it Log
    // All where the old log types had raw frames)
    if (log < 0 && no_log_key) *no_log_key = true;
    o.log = log >= 0 ? log : LOG_ON;
    // stored before "Positions every" was per VFO (2026-11-19): the caller gives it the old
    // global value (a bad stored value: the default)
    if (pos > 0) o.pos_s = pos;
    if (!have_pos && no_pos_key) *no_pos_key = true;
    return o;
}

void Report::set(const std::string& plugin, const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& v = facts_[plugin];
    int64_t t = now_ms();
    for (auto& f : v) {
        if (f.key == key) { f.value = value; f.updated_ms = t; return; }
    }
    if (v.size() < 64) v.push_back({key, value, t});
}

void Report::erase(const std::string& plugin, const std::string& key) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& v = facts_[plugin];
    v.erase(std::remove_if(v.begin(), v.end(), [&](const Fact& f) { return f.key == key; }), v.end());
}

void Report::clear(const std::string& plugin) {
    std::lock_guard<std::mutex> lk(mu_);
    facts_.erase(plugin);
}

void Report::clear_all() {
    std::lock_guard<std::mutex> lk(mu_);
    facts_.clear();
    recent_.clear();
    choices_.clear();
}

void Report::choices_set(const std::string& plugin, const std::string& key, std::vector<std::pair<std::string, std::string>> list) {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string k = plugin + "." + key;
    choices_.erase(k);
    // all of a decoder's lists together stay small (they go out with every status):
    // what doesn't fit is left off the end
    size_t used = 0;
    for (const auto& kv : choices_)
        for (const auto& c : kv.second) used += c.first.size() + c.second.size();
    size_t n = 0;
    for (; n < list.size(); n++) {
        const size_t b = list[n].first.size() + list[n].second.size();
        if (used + b > MAX_CHOICES_BYTES) break;
        used += b;
    }
    list.resize(n);
    if (!list.empty()) choices_[k] = std::move(list);
}

void Report::choices_clear(const std::string& plugin) {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string pre = plugin + ".";
    for (auto it = choices_.lower_bound(pre); it != choices_.end() && it->first.compare(0, pre.size(), pre) == 0;)
        it = choices_.erase(it);
}

std::string Report::choices_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::string o = "{";
    bool first = true;
    for (const auto& [k, list] : choices_) {
        o += std::string(first ? "" : ",") + "\"" + json_escape(k) + "\":[";
        first = false;
        for (size_t i = 0; i < list.size(); i++)
            o += std::string(i ? "," : "") + "[\"" + json_escape(list[i].first) + "\",\"" + json_escape(list[i].second) + "\"]";
        o += "]";
    }
    return o + "}";
}

void Report::opt_state_set(const std::string& plugin, const std::string& key, const std::string& state, const std::string& badge,
                           const std::string& note) {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string k = plugin + "." + key;
    if (state.empty() && badge.empty() && note.empty()) opt_state_.erase(k);
    else opt_state_[k] = {state, badge, note};
}

void Report::opt_state_clear(const std::string& plugin) {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string pre = plugin + ".";
    for (auto it = opt_state_.lower_bound(pre); it != opt_state_.end() && it->first.compare(0, pre.size(), pre) == 0;)
        it = opt_state_.erase(it);
}

void Report::opt_state_clear_all() {
    std::lock_guard<std::mutex> lk(mu_);
    opt_state_.clear();
}

std::string Report::opt_state_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::string o = "{";
    bool first = true;
    for (const auto& [k, s] : opt_state_) {
        o += std::string(first ? "" : ",") + "\"" + json_escape(k) + "\":{";
        first = false;
        bool f = true;
        for (const auto& [name, val] : {std::pair<const char*, const std::string*>{"state", &s.state}, {"badge", &s.badge}, {"note", &s.note}}) {
            if (val->empty()) continue;
            o += std::string(f ? "" : ",") + "\"" + name + "\":\"" + json_escape(*val) + "\"";
            f = false;
        }
        o += "}";
    }
    return o + "}";
}

void Report::set_label(const std::string& plugin, const std::string& name) {
    std::lock_guard<std::mutex> lk(mu_);
    labels_[plugin] = name;
}

bool Report::event(const std::string& plugin, const std::string& text, double dedup_s, bool priv) {
    std::lock_guard<std::mutex> lk(mu_);
    int64_t t = now_ms();
    std::string key = plugin + "|" + text;
    auto it = recent_.find(key);
    if (it != recent_.end() && t - it->second < static_cast<int64_t>(dedup_s * 1000)) return false;
    recent_[key] = t;
    if (recent_.size() > 2000) {
        // drop entries older than a minute
        for (auto r = recent_.begin(); r != recent_.end();)
            r = (t - r->second > 60000) ? recent_.erase(r) : std::next(r);
    }
    events_.push_back({++seq_, t, plugin, text, priv});
    while (events_.size() > MAX_EVENTS) events_.pop_front();
    return true;
}

std::string Report::info_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream o;
    o << "{";
    int64_t t = now_ms();
    bool fp = true;
    for (const auto& p : facts_) {
        if (p.second.empty()) continue;
        o << (fp ? "" : ",") << "\"" << json_escape(p.first) << "\":[";
        fp = false;
        bool first = true;
        for (const auto& f : p.second) {
            o << (first ? "" : ",") << "[\"" << json_escape(f.key) << "\",\"" << json_escape(f.value) << "\","
              << (t - f.updated_ms) / 1000 << "]";
            first = false;
        }
        o << "]";
    }
    o << "}";
    return o.str();
}

std::string Report::events_json(uint64_t after, size_t max, bool withhold) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream o;
    o << "[";
    size_t start = events_.size();
    size_t count = 0;
    while (start > 0 && events_[start - 1].seq > after && count < max) { start--; count++; }
    bool first = true;
    for (size_t i = start; i < events_.size(); i++) {
        const auto& e = events_[i];
        if (withhold && e.priv) continue;
        if (!first) o << ",";
        first = false;
        auto l = labels_.find(e.source);
        const std::string& label = l != labels_.end() ? l->second : e.source;
        o << "{\"s\":" << e.seq << ",\"t\":" << e.time_ms << ",\"src\":\"" << json_escape(e.source) << "\",\"p\":\""
          << json_escape(label) << "\",\"m\":\"" << json_escape(e.text) << "\"}";
    }
    o << "]";
    return o.str();
}

uint64_t Report::last_seq() const {
    std::lock_guard<std::mutex> lk(mu_);
    return seq_;
}

void Report::map_set(MapPoint p) {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t t = now_ms();
    p.updated_ms = t;
    p.seq = ++map_seq_;
    std::string key = p.plugin + "|" + p.id;
    auto it = map_.find(key);
    if (it == map_.end() && map_.size() >= MAX_MAP_POINTS) {
        map_expire(t);
        if (map_.size() >= MAX_MAP_POINTS) {
            // full: replace the point updated longest ago
            auto old = std::min_element(map_.begin(), map_.end(), [](const auto& a, const auto& b) {
                return a.second.updated_ms < b.second.updated_ms;
            });
            map_.erase(old);
        }
    }
    map_[key] = std::move(p);
}

void Report::map_remove(const std::string& plugin, const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    map_.erase(plugin + "|" + id);
}

void Report::map_clear() {
    std::lock_guard<std::mutex> lk(mu_);
    map_.clear();
}

size_t Report::map_size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return map_.size();
}

void Report::map_expire(int64_t t) {
    for (auto it = map_.begin(); it != map_.end();)
        it = t - it->second.updated_ms > static_cast<int64_t>(it->second.ttl_s * 1000) ? map_.erase(it) : std::next(it);
}

void Report::table_columns(const std::string& plugin, std::vector<std::string> cols) {
    std::lock_guard<std::mutex> lk(mu_);
    tables_[plugin].cols = std::move(cols);
}

void Report::table_row(const std::string& plugin, const std::string& key, std::vector<std::string> cells, bool priv) {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t t = now_ms();
    auto& tb = tables_[plugin];
    auto& rows = tb.rows;
    auto it = rows.find(key);
    if (it == rows.end() && rows.size() >= MAX_TABLE_ROWS) {
        // full: drop the rows nobody updated for a while, else the oldest
        for (auto r = rows.begin(); r != rows.end();)
            r = t - r->second.updated_ms > tb.keep_ms ? rows.erase(r) : std::next(r);
        if (rows.size() >= MAX_TABLE_ROWS)
            rows.erase(std::min_element(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
                return a.second.updated_ms < b.second.updated_ms;
            }));
    }
    auto& row = rows[key];   // an update keeps the row's details
    row.cells = std::move(cells);
    row.updated_ms = t;
    row.priv = priv;
}

void Report::table_remove(const std::string& plugin, const std::string& key) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = tables_.find(plugin);
    if (it != tables_.end()) it->second.rows.erase(key);
}

void Report::table_keep(const std::string& plugin, int64_t ms) {
    std::lock_guard<std::mutex> lk(mu_);
    tables_[plugin].keep_ms = std::clamp<int64_t>(ms, 60000, 7 * 86400000LL);
}

void Report::table_detail(const std::string& plugin, const std::string& key, std::vector<std::pair<std::string, std::string>> lines,
                          bool priv) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = tables_.find(plugin);
    if (it == tables_.end()) return;
    auto r = it->second.rows.find(key);
    if (r != it->second.rows.end()) {   // no row (yet): dropped
        r->second.detail = std::move(lines);
        r->second.detail_priv = priv;
    }
}

void Report::table_clear() {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& kv : tables_) kv.second.rows.clear();
}

void Report::plot_set(const std::string& plugin, const std::string& key, std::string json, size_t max_named) {
    std::lock_guard<std::mutex> lk(mu_);
    if (key != plugin && !plots_.count(key)) {
        const std::string pre = plugin + "/";
        size_t n = 0;
        for (auto it = plots_.lower_bound(pre); it != plots_.end() && it->first.compare(0, pre.size(), pre) == 0; ++it) n++;
        if (n >= max_named) return;
    }
    plots_[key] = {std::move(json), now_ms()};
}

void Report::plot_clear() {
    std::lock_guard<std::mutex> lk(mu_);
    plots_.clear();
}

std::string Report::plots_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t t = now_ms();
    std::string o = "{";
    bool first = true;
    for (const auto& kv : plots_) {
        if (!first) o += ",";
        first = false;
        // the stored object without its closing brace + the age
        o += "\"" + json_escape(kv.first) + "\":" + kv.second.json.substr(0, kv.second.json.size() - 1) +
             ",\"age\":" + std::to_string((t - kv.second.updated_ms) / 1000) + "}";
    }
    return o + "}";
}

std::string Report::tables_json(bool withhold) const {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t t = now_ms();
    std::string o = "{";
    bool ft = true;
    for (const auto& kv : tables_) {
        if (kv.second.cols.empty() && kv.second.rows.empty()) continue;
        o += std::string(ft ? "" : ",") + "\"" + json_escape(kv.first) + "\":{\"cols\":[";
        ft = false;
        for (size_t i = 0; i < kv.second.cols.size(); i++)
            o += std::string(i ? "," : "") + "\"" + json_escape(kv.second.cols[i]) + "\"";
        o += "],\"rows\":[";
        bool fr = true;
        std::string det;
        for (const auto& r : kv.second.rows) {
            const int64_t age = t - r.second.updated_ms;
            if (age > kv.second.keep_ms) continue;
            if (withhold && (r.second.priv || r.second.detail_priv)) continue;
            o += std::string(fr ? "" : ",") + "[\"" + json_escape(r.first) + "\"," + std::to_string(age / 1000);
            fr = false;
            for (const auto& c : r.second.cells) o += ",\"" + json_escape(c) + "\"";
            o += "]";
            if (r.second.detail.empty()) continue;
            det += std::string(det.empty() ? "" : ",") + "\"" + json_escape(r.first) + "\":[";
            for (size_t i = 0; i < r.second.detail.size(); i++)
                det += std::string(i ? "," : "") + "[\"" + json_escape(r.second.detail[i].first) + "\",\"" + json_escape(r.second.detail[i].second) + "\"]";
            det += "]";
        }
        o += "]";
        if (!det.empty()) o += ",\"det\":{" + det + "}";
        o += "}";
    }
    return o + "}";
}

uint64_t Report::map_json(int vfo, uint64_t after, std::string& pts, std::string& keys, bool withhold) {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t t = now_ms();
    map_expire(t);
    const std::string v = std::to_string(vfo);
    auto num = [](double x, const char* f) {
        if (!is_finite_value(x)) return std::string("null");   // -Ofast: no std::isfinite
        char b[32];
        snprintf(b, sizeof b, f, x);
        return std::string(b);
    };
    for (const auto& kv : map_) {
        const MapPoint& p = kv.second;
        if (withhold && p.priv) continue;
        if (!keys.empty()) keys += ",";
        keys += "\"" + v + "|" + json_escape(kv.first) + "\"";
        if (p.seq <= after) continue;
        if (!pts.empty()) pts += ",";
        pts += "{\"v\":" + v + ",\"p\":\"" + json_escape(p.plugin) + "\",\"i\":\"" + json_escape(p.id) +
               "\",\"la\":" + num(p.lat, "%.6f") + ",\"lo\":" + num(p.lon, "%.6f") + ",\"l\":\"" +
               json_escape(p.label) + "\",\"k\":\"" + json_escape(p.kind) + "\",\"h\":" + num(p.heading, "%.1f") +
               ",\"a\":" + num(p.alt_m, "%.0f") + ",\"s\":" + num(p.speed_kmh, "%.1f") + ",\"x\":\"" +
               json_escape(p.info) + "\",\"age\":" + std::to_string((t - p.updated_ms) / 1000) + ",\"ttl\":" +
               num(p.ttl_s, "%.0f") + "}";
    }
    return map_seq_;
}

}  // namespace dig
