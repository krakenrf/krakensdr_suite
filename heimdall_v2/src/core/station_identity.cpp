#include "station_identity.hpp"

#include <atomic>
#include <map>
#include <mutex>

namespace station {

namespace {

std::mutex g_mutex;
Identity g_identity;
std::atomic<uint32_t> g_generation{0};

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

// The code point of the valid UTF-8 sequence at s[i] and its length; 0 =
// invalid (strict: no overlongs, surrogates or > U+10FFFF)
size_t utf8_next(std::string_view s, size_t i, uint32_t& cp) {
    const auto b = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
    const unsigned char c = b(i);
    if (c < 0x80) { cp = c; return 1; }
    size_t n;
    unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) { n = 2; cp = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) {
        n = 3; cp = c & 0x0F;
        if (c == 0xE0) lo = 0xA0;        // overlong
        else if (c == 0xED) hi = 0x9F;   // UTF-16 surrogates
    } else if (c >= 0xF0 && c <= 0xF4) {
        n = 4; cp = c & 0x07;
        if (c == 0xF0) lo = 0x90;        // overlong
        else if (c == 0xF4) hi = 0x8F;   // > U+10FFFF
    } else return 0;
    if (i + n > s.size()) return 0;
    if (b(i + 1) < lo || b(i + 1) > hi) return 0;
    for (size_t k = 2; k < n; k++)
        if (b(i + k) < 0x80 || b(i + k) > 0xBF) return 0;
    for (size_t k = 1; k < n; k++) cp = (cp << 6) | (b(i + k) & 0x3F);
    return n;
}

int hex4(std::string_view s, size_t p) {
    if (p + 4 > s.size()) return -1;
    int v = 0;
    for (size_t k = 0; k < 4; k++) {
        const char c = s[p + k];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        v = v * 16 + d;
    }
    return v;
}

void skip_ws(std::string_view s, size_t& p) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) p++;
}

// A JSON value at s[p] of any type, skipped (strings quote-aware, objects /
// arrays nested). false = malformed. Depth-limited so a hostile command
// can't overflow the stack.
bool skip_value(std::string_view s, size_t& p, int depth) {
    skip_ws(s, p);
    if (p >= s.size() || depth > 64) return false;
    const char c = s[p];
    if (c == '"') { std::string tmp; return json_string_decode(s, p, tmp); }
    if (c == '{' || c == '[') {
        const char close = c == '{' ? '}' : ']';
        p++;
        skip_ws(s, p);
        if (p < s.size() && s[p] == close) { p++; return true; }
        while (true) {
            if (c == '{') {
                skip_ws(s, p);
                std::string key;
                if (p >= s.size() || s[p] != '"' || !json_string_decode(s, p, key)) return false;
                skip_ws(s, p);
                if (p >= s.size() || s[p] != ':') return false;
                p++;
            }
            if (!skip_value(s, p, depth + 1)) return false;
            skip_ws(s, p);
            if (p >= s.size()) return false;
            if (s[p] == ',') { p++; continue; }
            if (s[p] == close) { p++; return true; }
            return false;
        }
    }
    // a number or a literal: up to the next delimiter, and not empty
    const size_t b = p;
    while (p < s.size() && s[p] != ',' && s[p] != '}' && s[p] != ']' &&
           s[p] != ' ' && s[p] != '\t' && s[p] != '\n' && s[p] != '\r')
        p++;
    const std::string_view tok = s.substr(b, p - b);
    if (tok.empty()) return false;
    if (tok == "true" || tok == "false" || tok == "null") return true;
    // JSON number grammar: -?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)?
    size_t i = 0;
    auto digits = [&] { const size_t a = i; while (i < tok.size() && tok[i] >= '0' && tok[i] <= '9') i++; return i > a; };
    if (i < tok.size() && tok[i] == '-') i++;
    if (i < tok.size() && tok[i] == '0') i++;
    else if (!digits()) return false;
    if (i < tok.size() && tok[i] == '.') { i++; if (!digits()) return false; }
    if (i < tok.size() && (tok[i] == 'e' || tok[i] == 'E')) {
        i++;
        if (i < tok.size() && (tok[i] == '+' || tok[i] == '-')) i++;
        if (!digits()) return false;
    }
    return i == tok.size();
}

}  // namespace

bool json_string_decode(std::string_view s, size_t& pos, std::string& out) {
    out.clear();
    if (pos >= s.size() || s[pos] != '"') return false;
    size_t p = pos + 1;
    while (p < s.size()) {
        const char c = s[p];
        if (c == '"') { pos = p + 1; return true; }
        if (c != '\\') { out += c; p++; continue; }
        if (p + 1 >= s.size()) return false;
        const char e = s[p + 1];
        p += 2;
        switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                const int u = hex4(s, p);
                if (u < 0) return false;
                p += 4;
                uint32_t cp = static_cast<uint32_t>(u);
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    // a high surrogate: one character with the low one after it
                    int lo = -1;
                    if (p + 1 < s.size() && s[p] == '\\' && s[p + 1] == 'u') lo = hex4(s, p + 2);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (static_cast<uint32_t>(lo) - 0xDC00);
                        p += 6;
                    } else {
                        cp = 0xFFFD;   // lone high surrogate (the next escape stays for the loop)
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD;       // lone low surrogate
                }
                append_utf8(out, cp);
                break;
            }
            default: return false;     // not a JSON escape
        }
    }
    return false;  // no closing quote
}

std::string sanitize_callsign(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        uint32_t cp = 0;
        const size_t n = utf8_next(in, i, cp);
        if (n == 0) { out += "\xEF\xBF\xBD"; i++; continue; }   // invalid byte -> U+FFFD
        // control characters: C0, DEL and C1 (U+009B is a terminal's CSI)
        if (!(cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F))) out.append(in.substr(i, n));
        i += n;
    }
    if (out.size() > CALLSIGN_MAX_BYTES) {
        size_t cut = CALLSIGN_MAX_BYTES;
        // back to the first byte of the character that would be split
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) cut--;
        out.resize(cut);
    }
    return out;
}

std::string valid_color(std::string_view id) {
    for (const char* k : SWATCH_IDS)
        if (id == k) return std::string(id);
    return "none";
}

std::string json_escape(std::string_view s) {
    static const char* const hex = "0123456789abcdef";
    std::string o;
    o.reserve(s.size() + 8);
    for (size_t i = 0; i < s.size(); i++) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '"' || c == '\\') { o += '\\'; o += static_cast<char>(c); }
        else if (c < 0x20 || c == 0x7F) { o += "\\u00"; o += hex[c >> 4]; o += hex[c & 15]; }
        else if (c == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
                 (static_cast<unsigned char>(s[i + 2]) == 0xA8 || static_cast<unsigned char>(s[i + 2]) == 0xA9)) {
            // U+2028 / U+2029: valid JSON, but not in older JavaScript string literals
            o += static_cast<unsigned char>(s[i + 2]) == 0xA8 ? "\\u2028" : "\\u2029";
            i += 2;
        } else o += static_cast<char>(c);
    }
    return o;
}

Identity get() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_identity;
}

bool set(std::string_view callsign, std::string_view color) {
    Identity n{sanitize_callsign(callsign), valid_color(color)};
    std::lock_guard<std::mutex> lk(g_mutex);
    if (n.callsign == g_identity.callsign && n.color == g_identity.color) return false;
    g_identity = std::move(n);
    g_generation.fetch_add(1, std::memory_order_release);
    return true;
}

uint32_t generation() { return g_generation.load(std::memory_order_acquire); }

std::string json() {
    const Identity id = get();
    return "{\"callsign\":\"" + json_escape(id.callsign) + "\",\"color\":\"" + json_escape(id.color) + "\"}";
}

CommandParse parse_command(std::string_view s, std::string& callsign, std::string& color, std::string& error) {
    callsign.clear();
    color = "none";
    error.clear();
    // The top-level members: key -> (is a string, decoded string / raw type)
    struct Member { bool is_string = false; bool is_null = false; std::string value; };
    std::map<std::string, Member> members;
    size_t p = 0;
    skip_ws(s, p);
    bool ok = p < s.size() && s[p] == '{';
    if (ok) {
        p++;
        skip_ws(s, p);
        if (p < s.size() && s[p] == '}') p++;
        else {
            while (ok) {
                skip_ws(s, p);
                std::string key;
                if (p >= s.size() || s[p] != '"' || !json_string_decode(s, p, key)) { ok = false; break; }
                skip_ws(s, p);
                if (p >= s.size() || s[p] != ':') { ok = false; break; }
                p++;
                skip_ws(s, p);
                Member m;
                const size_t vstart = p;
                if (p < s.size() && s[p] == '"') {
                    m.is_string = json_string_decode(s, p, m.value);
                    ok = m.is_string;
                } else {
                    ok = skip_value(s, p, 1);
                    m.is_null = ok && s.substr(vstart, p - vstart) == "null";
                }
                if (!ok) break;
                members[key] = std::move(m);
                skip_ws(s, p);
                if (p < s.size() && s[p] == ',') { p++; continue; }
                if (p < s.size() && s[p] == '}') { p++; break; }
                ok = false;
            }
        }
        skip_ws(s, p);
        if (ok && p != s.size()) ok = false;   // trailing text
    }
    const auto cmd = members.find("command");
    if (ok && (cmd == members.end() || !cmd->second.is_string || cmd->second.value != "set_station_identity"))
        return CommandParse::NOT_THIS;
    if (!ok) {
        // The caller found "set_station_identity" in it: a malformed one is
        // answered with an error, never handed to the substring matchers
        // (whose command words could be in its callsign)
        error = "set_station_identity: malformed JSON";
        return CommandParse::BAD;
    }
    if (const auto c = members.find("callsign"); c != members.end()) {
        if (c->second.is_string) callsign = sanitize_callsign(c->second.value);
        else if (!c->second.is_null) {
            error = "set_station_identity: callsign must be a string";
            return CommandParse::BAD;
        }
    }
    if (const auto c = members.find("color"); c != members.end() && c->second.is_string)
        color = valid_color(c->second.value);
    return CommandParse::OK;
}

}  // namespace station
