// Meshtastic over LoRa: the clear 16-byte PacketHeader, AES-CTR decrypt
// and the Data protobuf (portnum + payload: TEXT_MESSAGE, POSITION, NODEINFO,
// TELEMETRY, ROUTING).
//
// Keys: the PUBLISHED default channel key ("AQ==" / PSK 0x01 ->
// d4f1bb3a20290759f0bcffabcf4e6901, documented by the Meshtastic project -
// anything sent with it is readable by anyone) on every packet, and the
// channel keys the USER entered for private channels they are authorized on
// (the plugin's secret option `keys`: AES-128 / AES-256, a 1-byte PSK, or a
// channel URL) - each tried ONLY on packets whose header channel hash equals
// that channel's hash, and accepted only on a STRICT Data parse
// (data_strict_ok). A packet on any other channel is NOT decrypted: only its
// clear header is shown. Keys are never guessed, derived, recovered or
// brute-forced.
//
// Header / nonce / portnum layout, the PSK forms, the channel hash, the
// ChannelSet of a channel URL and the Data message's fields: facts from the
// Meshtastic documentation (meshtastic.org: encryption, channel config) and
// the protobuf definitions (channel.proto, apponly.proto, mesh.proto,
// config.proto), read as documentation of facts only. Clean-room
// implementation.
#pragma once
#include "aes.hpp"

#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace mesh {

// Meshtastic names / texts are UTF-8 (emoji are common in node names): valid
// UTF-8 is kept, control characters, DEL and invalid bytes become "\xNN"
// (kp::printable escapes every non-ASCII byte - a real node "🐐Public MQTT
// Gate" showed as "\xF0\x9F\x90\x90Public MQTT Gate")
inline std::string utf8_printable(const std::string& s) {
    std::string o;
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    auto esc = [&o](unsigned char c) {
        static const char* hx = "0123456789ABCDEF";
        o += "\\x";
        o += hx[c >> 4];
        o += hx[c & 15];
    };
    for (size_t i = 0; i < n;) {
        const unsigned char c = p[i];
        if (c >= 32 && c < 127) { o += static_cast<char>(c); i++; continue; }
        size_t len = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        bool ok = len && i + len <= n;
        for (size_t k = 1; ok && k < len; k++) ok = (p[i + k] & 0xC0) == 0x80;
        if (ok && len == 3) {
            const unsigned c1 = p[i + 1];
            ok = !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 >= 0xA0);   // overlong / surrogates
        }
        if (ok && len == 4) {
            const unsigned c1 = p[i + 1];
            ok = !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 >= 0x90);
        }
        if (ok && len == 2 && c == 0xC2 && p[i + 1] < 0xA0) ok = false;   // C1 controls
        if (ok) {
            o.append(s, i, len);
            i += len;
        } else {
            esc(c);
            i++;
        }
    }
    return o;
}

inline const uint8_t DEFAULT_KEY[16] = {0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59,
                                        0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01};

struct Header {
    uint32_t to = 0, from = 0, id = 0;
    uint8_t flags = 0, chan_hash = 0, next_hop = 0, relay_node = 0;
    int hop_limit() const { return flags & 0x7; }
    bool want_ack() const { return flags & 0x8; }
    bool via_mqtt() const { return flags & 0x10; }
    int hop_start() const { return (flags >> 5) & 0x7; }
};

inline bool parse_header(const uint8_t* p, size_t n, Header& h) {
    if (n < 16) return false;
    auto u32 = [&](int o) { return static_cast<uint32_t>(p[o] | (p[o + 1] << 8) | (p[o + 2] << 16) | (uint32_t(p[o + 3]) << 24)); };
    h.to = u32(0);
    h.from = u32(4);
    h.id = u32(8);
    h.flags = p[12];
    h.chan_hash = p[13];
    h.next_hop = p[14];
    h.relay_node = p[15];
    return true;
}

// AES-CTR decrypt the payload (everything after the 16-byte header) in place
// with the default key. nonce = id(8, LE) + from(4, LE) + 0000.
inline void decrypt_default(const Header& h, std::vector<uint8_t>& payload) {
    uint8_t nonce[16] = {};
    for (int i = 0; i < 4; i++) nonce[i] = static_cast<uint8_t>(h.id >> (8 * i));
    for (int i = 0; i < 4; i++) nonce[8 + i] = static_cast<uint8_t>(h.from >> (8 * i));
    uint8_t key[16];
    std::memcpy(key, DEFAULT_KEY, 16);
    if (!payload.empty()) lora_aes::ctr_xor(key, nonce, payload.data(), payload.size());
}

// AES-CTR decrypt with a channel key in place: key_len 16 (AES-128) or 32
// (AES-256) - the same nonce as the default key; 0 = a channel without
// encryption (PSK 0x00: the payload is the clear Data). false for any other
// length.
inline bool decrypt_with(const Header& h, const uint8_t* key, size_t key_len, std::vector<uint8_t>& payload) {
    if (key_len == 0) return true;
    if (key_len != 16 && key_len != 32) return false;
    uint8_t nonce[16] = {};
    for (int i = 0; i < 4; i++) nonce[i] = static_cast<uint8_t>(h.id >> (8 * i));
    for (int i = 0; i < 4; i++) nonce[8 + i] = static_cast<uint8_t>(h.from >> (8 * i));
    if (payload.empty()) return true;
    return lora_aes::ctr_xor(key, key_len, nonce, payload.data(), payload.size());
}

// Minimal protobuf reader for the Data message and the simple inner types.
struct PbReader {
    const uint8_t* p;
    size_t n, i = 0;
    PbReader(const uint8_t* d, size_t len) : p(d), n(len) {}
    bool eof() const { return i >= n; }
    bool varint(uint64_t& v) {
        v = 0;
        int sh = 0;
        while (i < n) {
            const uint8_t b = p[i++];
            v |= static_cast<uint64_t>(b & 0x7F) << sh;
            if (!(b & 0x80)) return true;
            sh += 7;
            if (sh > 63) return false;
        }
        return false;
    }
    bool field(int& fnum, int& wire) {
        uint64_t t;
        if (!varint(t)) return false;
        fnum = static_cast<int>(t >> 3);
        wire = static_cast<int>(t & 7);
        return true;
    }
    // every length is checked as len > n - i (i <= n always) BEFORE a pointer
    // is formed: i + len wrapped for a len near 2^64 (a pointer overflow, then
    // vector::assign threw - from the air, through the default key)
    bool bytes(std::vector<uint8_t>& out) {
        uint64_t len;
        if (!varint(len) || len > n - i) return false;
        out.assign(p + i, p + i + len);
        i += static_cast<size_t>(len);
        return true;
    }
    bool skip_bytes() {
        uint64_t len;
        if (!varint(len) || len > n - i) return false;
        i += static_cast<size_t>(len);
        return true;
    }
    bool fixed32(uint32_t& v) {
        v = 0;
        if (n - i < 4) return false;
        v = static_cast<uint32_t>(p[i] | (p[i + 1] << 8) | (p[i + 2] << 16) | (uint32_t(p[i + 3]) << 24));
        i += 4;
        return true;
    }
    bool skip(int wire) {
        if (wire == 0) { uint64_t v; return varint(v); }
        if (wire == 2) return skip_bytes();
        if (wire == 5) { if (n - i < 4) return false; i += 4; return true; }
        if (wire == 1) { if (n - i < 8) return false; i += 8; return true; }
        return false;
    }
};

enum Port { TEXT = 1, POSITION = 3, NODEINFO = 4, ROUTING = 5, TELEMETRY = 67, ADMIN = 6, WAYPOINT = 8, TRACEROUTE = 70 };

struct Decoded {
    bool ok = false;        // the protobuf parsed as a Data message
    int portnum = -1;
    std::string text;       // TEXT_MESSAGE
    bool has_pos = false;
    double lat = 0, lon = 0;
    int alt_m = 0;
    std::string longname, shortname;
    int hwmodel = -1;
    double batt = -1, volt = -1, temp = -1e9, humidity = -1;   // telemetry
    std::string summary;    // a short human description
};

inline const char* port_name(int p) {
    switch (p) {
        case TEXT: return "Text";
        case POSITION: return "Position";
        case NODEINFO: return "NodeInfo";
        case ROUTING: return "Routing";
        case TELEMETRY: return "Telemetry";
        case ADMIN: return "Admin";
        case WAYPOINT: return "Waypoint";
        case TRACEROUTE: return "Traceroute";
        default: return "App";
    }
}

inline void parse_position(const uint8_t* d, size_t n, Decoded& out) {
    PbReader r(d, n);
    int f, w;
    while (!r.eof() && r.field(f, w)) {
        uint32_t u = 0;
        uint64_t v = 0;
        if (f == 1 && w == 5) { if (!r.fixed32(u)) break; out.lat = static_cast<int32_t>(u) / 1e7; out.has_pos = true; }
        else if (f == 2 && w == 5) { if (!r.fixed32(u)) break; out.lon = static_cast<int32_t>(u) / 1e7; out.has_pos = true; }
        else if (f == 3 && w == 0) { if (!r.varint(v)) break; out.alt_m = static_cast<int32_t>(static_cast<uint32_t>(v)); }
        else if (!r.skip(w)) break;
    }
}

inline void parse_nodeinfo(const uint8_t* d, size_t n, Decoded& out) {
    PbReader r(d, n);
    int f, w;
    while (!r.eof() && r.field(f, w)) {
        std::vector<uint8_t> b;
        uint64_t v = 0;
        if (f == 2 && w == 2) { if (!r.bytes(b)) break; out.longname.assign(b.begin(), b.end()); }
        else if (f == 3 && w == 2) { if (!r.bytes(b)) break; out.shortname.assign(b.begin(), b.end()); }
        else if (f == 6 && w == 0) { if (!r.varint(v)) break; out.hwmodel = static_cast<int>(static_cast<uint32_t>(v)); }
        else if (!r.skip(w)) break;
    }
}

// Decode a (decrypted) Data protobuf: field 1 = portnum (varint), 2 = payload.
inline Decoded parse_data(const std::vector<uint8_t>& dec) {
    Decoded out;
    PbReader r(dec.data(), dec.size());
    int f, w;
    std::vector<uint8_t> inner;
    bool got_port = false;
    while (!r.eof() && r.field(f, w)) {
        if (f == 1 && w == 0) { uint64_t v; if (!r.varint(v)) return out; out.portnum = static_cast<int>(v); got_port = true; }
        else if (f == 2 && w == 2) { if (!r.bytes(inner)) return out; }
        else if (!r.skip(w)) return out;
    }
    if (!got_port || out.portnum < 0 || out.portnum > 511) return out;
    out.ok = true;
    if (out.portnum == TEXT) {
        for (uint8_t c : inner) out.text += (c >= 32 && c < 127) ? static_cast<char>(c) : '.';
    } else if (out.portnum == POSITION) {
        parse_position(inner.data(), inner.size(), out);
    } else if (out.portnum == NODEINFO) {
        parse_nodeinfo(inner.data(), inner.size(), out);
    }
    return out;
}

// ---------------------------------------------------------------- strict Data parse
// For a USER key: a wrong key (or a packet of another channel with the same
// 1-byte hash) decrypts to random bytes - accepted only when they are a
// canonical Data message as Meshtastic's encoders write one:
//  - every byte consumed; fields in increasing number order, none twice;
//  - only Data's fields with their wire types: 1 portnum (varint), 2 payload
//    (bytes), 3 want_response (bool: 0 / 1), 4 dest, 5 source, 6 request_id,
//    7 reply_id, 8 emoji (fixed32), 9 bitfield (varint, uint32),
//    10 xeddsa_signature (bytes, 64);
//  - minimal varints (no 0x00 last group), every length inside the message;
//  - a portnum 1-511 (0 = UNKNOWN_APP, which the firmware takes for a bad key)
//    and at least one more field (a packet always carries a payload, a
//    request_id or a bitfield; "08 xx" alone is 1 in 516 of random 2-byte
//    plaintexts);
//  - TEXT_MESSAGE: the text is valid UTF-8.
// Its false-accept rate on random bytes: plugins/lora/README.md (Private channels).
inline bool pb_varint_strict(const uint8_t* p, size_t n, size_t& i, uint64_t& v, int max_bytes = 10) {
    v = 0;
    for (int k = 0; k < max_bytes && i < n; k++) {
        const uint8_t b = p[i++];
        v |= static_cast<uint64_t>(b & 0x7F) << (7 * k);
        if (!(b & 0x80)) return k == 0 || b != 0;
    }
    return false;
}

inline bool utf8_valid(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n;) {
        const uint8_t c = p[i];
        if (c < 0x80) { i++; continue; }
        const size_t len = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        if (!len || i + len > n) return false;
        for (size_t k = 1; k < len; k++)
            if ((p[i + k] & 0xC0) != 0x80) return false;
        const uint8_t c1 = p[i + 1];
        if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0) || (c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90))
            return false;
        i += len;
    }
    return true;
}

inline bool data_strict_ok(const std::vector<uint8_t>& d) {
    static const int WIRE[11] = {-1, 0, 2, 0, 5, 5, 5, 5, 5, 0, 2};
    const uint8_t* p = d.data();
    const size_t n = d.size();
    size_t i = 0;
    int last = 0;
    uint64_t port = 0;
    const uint8_t* text = nullptr;
    size_t text_n = 0;
    while (i < n) {
        uint64_t tag;
        if (!pb_varint_strict(p, n, i, tag, 1)) return false;   // fields 1-10: a one-byte tag
        const int f = static_cast<int>(tag >> 3), w = static_cast<int>(tag & 7);
        if (f <= last || f > 10 || w != WIRE[f]) return false;
        last = f;
        if (w == 0) {
            uint64_t v;
            if (!pb_varint_strict(p, n, i, v)) return false;
            if (f == 1 && (v < 1 || v > 511)) return false;
            if (f == 1) port = v;
            if (f == 3 && v > 1) return false;
            if (f == 9 && v > 0xFFFFFFFFull) return false;
        } else if (w == 5) {
            if (n - i < 4) return false;
            i += 4;
        } else {
            uint64_t len;
            if (!pb_varint_strict(p, n, i, len, 2) || len > n - i) return false;   // <= 255-byte packets
            if (f == 10 && len != 64) return false;
            if (f == 2) { text = p + i; text_n = static_cast<size_t>(len); }
            i += static_cast<size_t>(len);
        }
    }
    if (port == 0 || last == 1) return false;
    if (port == TEXT && text && !utf8_valid(text, text_n)) return false;
    return true;
}

// parse_data, only when data_strict_ok holds (else ok = false)
inline Decoded parse_data_strict(const std::vector<uint8_t>& dec) {
    if (!data_strict_ok(dec)) return Decoded{};
    return parse_data(dec);
}

// ---------------------------------------------------------------- channel keys
// The PSK forms (channel.proto's psk; the firmware's key expansion):
//  1 byte 0x00: no encryption;  0x01: the default key;  n = 2..255: the
//  default key with (n - 1) added to its last byte (mod 256);  16 bytes:
//  AES-128;  32 bytes: AES-256. Other lengths are refused (Meshtastic's apps
//  make only these). key = the expanded key: 0, 16 or 32 bytes.
inline bool expand_psk(const std::vector<uint8_t>& psk, std::vector<uint8_t>& key) {
    key.clear();
    if (psk.empty() || (psk.size() == 1 && psk[0] == 0)) return true;
    if (psk.size() == 1) {
        key.assign(DEFAULT_KEY, DEFAULT_KEY + 16);
        key[15] = static_cast<uint8_t>(key[15] + psk[0] - 1);
        return true;
    }
    if (psk.size() == 16 || psk.size() == 32) {
        key = psk;
        return true;
    }
    return false;
}

// The 1-byte channel hash of every packet header: XOR of the channel name's
// bytes XOR the XOR of the EXPANDED key's bytes (LongFast + the default key =
// 0x08). An empty name hashes as the modem preset's display name.
inline uint8_t channel_hash(const std::string& name, const std::vector<uint8_t>& key) {
    uint8_t h = 0;
    for (unsigned char c : name) h ^= c;
    for (uint8_t b : key) h ^= b;
    return h;
}

inline const char* cipher_name(const std::vector<uint8_t>& psk, const std::vector<uint8_t>& key) {
    if (key.empty()) return "no encryption";
    if (psk.size() == 1) return psk[0] == 1 ? "the default key" : "a default-derived key (AES-128)";
    return key.size() == 32 ? "AES-256" : "AES-128";
}

// Key bytes are wiped wherever a copy of them is a line of code away: the
// buffers below are reserved at their final size first, so that push_back
// never reallocates (a reallocation would free a copy unwiped).
inline void wipe(std::vector<uint8_t>& v) {
    volatile uint8_t* p = v.data();
    for (size_t i = 0; i < v.size(); i++) p[i] = 0;
    v.clear();
}
inline void wipe(std::string& s) {
    volatile char* p = s.data();
    for (size_t i = 0; i < s.size(); i++) p[i] = 0;
    s.clear();
}

// base64, standard or URL alphabet, '=' padding optional (then to a multiple
// of 4); canonical only (the unused low bits zero); whitespace refused
inline bool b64_decode(std::string_view s, std::vector<uint8_t>& out) {
    wipe(out);
    size_t n = s.size();
    while (n > 0 && s[n - 1] == '=') n--;
    const size_t pad = s.size() - n;
    if (pad > 2 || n % 4 == 1 || (pad && s.size() % 4)) return false;
    out.reserve(n * 6 / 8);
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        const char c = s[i];
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63;
        else { wipe(out); return false; }
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>(acc >> bits));
        }
        acc &= (1u << bits) - 1;
    }
    if (acc != 0) { wipe(out); return false; }
    return true;
}

inline bool hex_decode(std::string_view s, std::vector<uint8_t>& out) {
    wipe(out);
    if (s.empty() || s.size() % 2) return false;
    out.reserve(s.size() / 2);
    auto hv = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    for (size_t i = 0; i < s.size(); i += 2) {
        const int a = hv(s[i]), b = hv(s[i + 1]);
        if (a < 0 || b < 0) { wipe(out); return false; }
        out.push_back(static_cast<uint8_t>(a * 16 + b));
    }
    return true;
}

// One channel a user entry yields
struct UserChannel {
    std::string name;            // the name the hash uses ("" from a URL: the modem preset's display name)
    std::vector<uint8_t> psk;    // as entered (1 / 16 / 32 bytes)
    std::vector<uint8_t> key;    // expanded: 0 / 16 / 32 bytes
    uint8_t hash = 0;
    bool primary = true;         // a URL's first channel / a single key: its name picks the frequency slot
    int preset = -1;             // a URL's LoRa config: ModemPreset (-1 = the plugin's preset option, -2 = custom modem)
    int region = 0;              // a URL's LoRa config: RegionCode (0 = unset)
    int slot = 0;                // a URL's LoRa config: channel_num (1-based; 0 = from the name's hash)
    bool pub = false;            // a URL channel with the PUBLIC default key: not tried as yours, never private
    uint64_t failed = 0;         // packets of its hash that no key decoded: its key failed the content check
    void clear_keys() { wipe(psk); wipe(key); }
};

// A key value (not a URL): "0x<hex>", "base64:<b64>", 32 / 64 hex characters,
// or base64 (std / URL alphabet, padding optional) of a 1, 16 or 32-byte
// PSK. err says what is wrong without the value.
inline bool parse_psk_value(const std::string& v, std::vector<uint8_t>& psk, std::string& err) {
    auto is_hex = [](const std::string& s) {
        for (char c : s)
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
        return !s.empty();
    };
    bool ok;
    const std::string_view sv(v);   // views, not substr copies of the key
    if (v.size() > 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) ok = hex_decode(sv.substr(2), psk);
    else if (v.rfind("base64:", 0) == 0) ok = b64_decode(sv.substr(7), psk);
    else if ((v.size() == 32 || v.size() == 64) && is_hex(v)) ok = hex_decode(sv, psk);
    else ok = b64_decode(sv, psk);
    if (!ok) {
        err = "not a key in base64 or hex (0x...), nor a Meshtastic channel URL";
        wipe(psk);
        return false;
    }
    if (psk.size() != 1 && psk.size() != 16 && psk.size() != 32) {
        err = "the key is " + std::to_string(psk.size()) + " bytes - a channel key is 1, 16 or 32 bytes";
        wipe(psk);
        return false;
    }
    return true;
}

// A minimal protobuf walk: every field (number, wire type, value / bytes);
// false on a malformed message (truncated, bad wire type, overlong varint)
struct PbField {
    int f, w;
    uint64_t v;
    const uint8_t* b;
    size_t n;
};
inline bool pb_walk(const uint8_t* p, size_t n, std::vector<PbField>& out) {
    out.clear();
    size_t i = 0;
    while (i < n) {
        uint64_t tag;
        if (!pb_varint_strict(p, n, i, tag, 5)) return false;
        PbField fl{static_cast<int>(tag >> 3), static_cast<int>(tag & 7), 0, nullptr, 0};
        if (fl.f < 1) return false;
        if (fl.w == 0) {
            if (!pb_varint_strict(p, n, i, fl.v)) return false;
        } else if (fl.w == 1 || fl.w == 5) {
            const size_t k = fl.w == 1 ? 8 : 4;
            if (n - i < k) return false;
            fl.b = p + i;
            fl.n = k;
            i += k;
        } else if (fl.w == 2) {
            uint64_t len;
            if (!pb_varint_strict(p, n, i, len, 5) || len > n - i) return false;
            fl.b = p + i;
            fl.n = static_cast<size_t>(len);
            i += fl.n;
        } else {
            return false;
        }
        out.push_back(fl);
    }
    return true;
}

inline std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline bool is_channel_url(const std::string& v) { return lower(v).find("meshtastic.org/e/") != std::string::npos; }

// The published default key itself (PSK 0x01; any name): its traffic is
// public and decoded by the default path already - never a private channel
inline bool is_default_key(const std::vector<uint8_t>& key) {
    return key.size() == 16 && std::memcmp(key.data(), DEFAULT_KEY, 16) == 0;
}

inline const char* preset_key_of(int modem_preset);
inline const char* region_key_of(int code);

// A Meshtastic channel URL: https://meshtastic.org/e/#<base64url ChannelSet>
// (also /e/?add=true#..., #...?add=true, http, www., no scheme). ChannelSet
// (apponly.proto): 1 = repeated ChannelSettings (2 = psk, 3 = name, 8 =
// use_aead), 2 = LoRaConfig (config.proto: 1 use_preset, 2 modem_preset,
// 7 region, 11 channel_num). The first channel is the PRIMARY (its name picks
// the frequency slot); a secondary without a key uses the primary's (as the
// firmware). Every channel must be usable or the whole entry is refused (err)
// - never half-used, never a value reinterpreted: a number out of its range,
// an AES-CCM channel (use_aead: not supported), a default-named channel on a
// modem preset without a name here are reasons. A channel with the PUBLIC
// default key is kept (pub: its slot carries the secondaries) but never used
// as a key; a URL of public channels only is refused.
inline bool parse_channel_url(const std::string& url, std::vector<UserChannel>& out, std::string& err) {
    out.clear();
    const size_t at = url.find('#');
    if (at == std::string::npos) { err = "a channel URL without its #... part"; return false; }
    std::string pre = lower(url.substr(0, at));
    for (const char* sch : {"https://", "http://"})
        if (pre.rfind(sch, 0) == 0) { pre = pre.substr(strlen(sch)); break; }
    if (pre.rfind("www.", 0) == 0) pre = pre.substr(4);
    if (pre.rfind("meshtastic.org/e/", 0) != 0 || (pre.size() > 17 && pre[17] != '?')) {
        err = "not a meshtastic.org/e/ channel URL";
        return false;
    }
    // the fragment as a view (no copy of the key); "?add=true" after it is not part of it
    std::string_view frag = std::string_view(url).substr(at + 1);
    const size_t q = frag.find('?');
    if (q != std::string_view::npos) frag = frag.substr(0, q);
    std::vector<uint8_t> set;
    std::vector<PbField> top;
    if (!b64_decode(frag, set) || set.empty() || !pb_walk(set.data(), set.size(), top)) {
        err = "the channel URL's data is not a channel set";
        wipe(set);
        return false;
    }
    uint64_t preset = 0, region = 0, slot = 0;
    bool use_preset = false, have_lora = false, bad = false;
    struct Ch {
        std::string name;
        std::vector<uint8_t> psk;
        bool aead = false;
    };
    std::vector<Ch> chans;
    for (const PbField& t : top) {
        std::vector<PbField> sub;
        if ((t.f == 1 || t.f == 2) && (t.w != 2 || !pb_walk(t.b, t.n, sub))) { bad = true; break; }
        if (t.f == 1) {
            Ch ch;
            for (const PbField& c : sub) {
                if (c.f == 2 && c.w == 2) { wipe(ch.psk); ch.psk.reserve(c.n); ch.psk.assign(c.b, c.b + c.n); }
                else if (c.f == 3 && c.w == 2) ch.name.assign(reinterpret_cast<const char*>(c.b), c.n);
                else if (c.f == 8 && c.w == 0) ch.aead = c.v != 0;
            }
            chans.push_back(std::move(ch));
        } else if (t.f == 2) {
            have_lora = true;
            for (const PbField& c : sub) {
                if (c.w != 0) continue;
                if (c.f == 1) use_preset = c.v != 0;
                else if (c.f == 2) preset = c.v;
                else if (c.f == 7) region = c.v;
                else if (c.f == 11) slot = c.v;
            }
        }
    }
    wipe(set);
    auto fail = [&](const std::string& e) {
        err = e;
        for (auto& c : chans) wipe(c.psk);
        for (auto& c : out) c.clear_keys();
        out.clear();
        return false;
    };
    if (bad) return fail("the channel URL's data is not a channel set");
    if (chans.empty()) return fail("the channel URL holds no channel");
    if (chans.size() > 8) return fail("the channel URL holds more than 8 channels");
    // the LoRa config's enum / uint32 values: out of range = refused, never cut to an int
    if (preset > 0x7FFFFFFFull) return fail("the channel URL's modem preset is out of range");
    if (region > 0x7FFFFFFFull) return fail("the channel URL's region is out of range");
    if (slot > 0x7FFFFFFFull) return fail("the channel URL's frequency slot is out of range");
    if (region != 0 && !*region_key_of(static_cast<int>(region)))
        return fail("the channel URL's region (code " + std::to_string(region) +
                    ") is not one this plugin knows: enter the channel by name and key");
    const int pr = !have_lora ? -1 : !use_preset ? -2 : static_cast<int>(preset);   // LONG_FAST = 0 is omitted on the wire
    bool any_private = false;
    for (size_t k = 0; k < chans.size(); k++) {
        const std::string ck = chans.size() > 1 ? "channel " + std::to_string(k + 1) + " of the URL: " : std::string();
        if (chans[k].aead) return fail(ck + "authenticated encryption (AES-CCM) is not supported yet");
        if (chans[k].name.empty() && pr >= 0 && !*preset_key_of(pr))
            return fail(ck + "unknown modem preset " + std::to_string(pr) + ": enter the channel by name");
        UserChannel u;
        u.name = chans[k].name;
        u.psk = chans[k].psk.empty() && k > 0 ? chans[0].psk : chans[k].psk;
        if (u.psk.empty()) u.psk = {0};   // an empty PSK on the primary: no encryption
        if (!expand_psk(u.psk, u.key)) {
            u.clear_keys();
            return fail(ck + "a key of " + std::to_string(chans[k].psk.size()) + " bytes (a channel key is 1, 16 or 32)");
        }
        u.pub = is_default_key(u.key);
        any_private = any_private || !u.pub;
        u.primary = k == 0;
        u.preset = pr;
        u.region = static_cast<int>(region);
        u.slot = k == 0 ? static_cast<int>(slot) : 0;
        out.push_back(std::move(u));
    }
    if (!any_private) return fail("this is the public default key: that traffic is decoded already");
    for (auto& c : chans) wipe(c.psk);
    return true;
}

// ModemPreset (config.proto) -> the display name the firmware hashes for an
// empty channel name, and the plugin's preset key ("" = not a preset this
// plugin knows)
inline const char* preset_key_of(int modem_preset) {
    switch (modem_preset) {
        case 0: return "longfast";
        case 1: return "longslow";
        case 3: return "mediumslow";
        case 4: return "mediumfast";
        case 5: return "shortslow";
        case 6: return "shortfast";
        case 7: return "longmod";
        case 8: return "shortturbo";
        case 9: return "longturbo";
        default: return "";
    }
}
// RegionCode (config.proto) -> the plugin's region key ("" = none / unknown)
inline const char* region_key_of(int code) {
    static const char* K[] = {"", "us", "eu_433", "eu_868", "cn", "jp", "anz", "kr", "tw", "ru", "in", "nz_865", "th", "",
                              "ua_433", "ua_868", "my_433", "my_919", "sg_923", "ph_433", "ph_868", "ph_915", "anz_433",
                              "kz_433", "kz_863", "np_865", "br_902"};
    return code >= 0 && code < static_cast<int>(sizeof K / sizeof K[0]) ? K[code] : "";
}

}  // namespace mesh
