#pragma once
// A plugin's parsers called with bytes as they come behind the checksum (a
// real frame with a good CRC can hold anything). Each fuzz/<id>.cpp has
//   void fuzz_one(In& in);
// built with clang's libFuzzer (-DFUZZ_LIBFUZZER) or, without it, with the
// seeded mutating driver at the end of this file. The host checks what the
// plugin says against what plugins/sdk/kraken_plugin.hpp promises kraken_doa.
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <queue>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "kraken_plugin.hpp"
#define private public
#define protected public

struct In {
    const uint8_t* p;
    size_t n;
    uint8_t u8() { return n ? (n--, *p++) : 0; }
    uint16_t u16() { const int a = u8(); return static_cast<uint16_t>(a << 8 | u8()); }
    uint32_t u32() { const uint32_t a = u16(); return a << 16 | u16(); }
    bool left() const { return n > 0; }
    // k bytes (0 beyond the input), in memory of exactly that size: a read past them is seen
    std::vector<uint8_t> bytes(size_t k) {
        std::vector<uint8_t> v(k);
        for (auto& b : v) b = u8();
        v.shrink_to_fit();
        return v;
    }
    std::vector<uint8_t> rest(size_t max) { return bytes(std::min(n, max)); }
    // k unpacked bits, 8 per input byte
    std::vector<uint8_t> bits(size_t k) {
        std::vector<uint8_t> v(k);
        uint8_t b = 0;
        for (size_t i = 0; i < k; i++) {
            if (i % 8 == 0) b = u8();
            v[i] = (b >> (7 - i % 8)) & 1;
        }
        return v;
    }
};

struct FuzzHost : kp::Host {
    double t = 100, rate = 48000, rf = 450e6;
    bool have_station = true;
    double max_alt = 1e5, max_kmh = 11000;
    // a broken promise: ends the run (FUZZ_SOFT=1: told once per kind instead)
    static void bad(const char* what, const std::string& s) {
        static const bool soft = getenv("FUZZ_SOFT") != nullptr;
        if (soft) {
            static std::map<std::string, int> seen;
            if (++seen[what] > 3) return;
        }
        std::string q;
        for (unsigned char c : s.substr(0, 300)) {
            char b[8];
            if (c >= 32 && c < 127) q += static_cast<char>(c);
            else snprintf(b, sizeof b, "\\x%02x", c), q += b;
        }
        fprintf(stderr, "BROKEN PROMISE %s: %s\n", what, q.c_str());
        if (!soft) abort();
    }
    static void text(const char* what, const std::string& s, size_t max = 1 << 20) {
        for (unsigned char c : s)
            if ((c < 32 && c != '\n') || c == 127) return bad((std::string(what) + ": control character").c_str(), s);
        if (kp::wire::clean_text(s, s.size()).size() + static_cast<size_t>(std::count(s.begin(), s.end(), '\n')) != s.size())
            bad((std::string(what) + ": not UTF-8").c_str(), s);
        if (s.size() > max) bad((std::string(what) + ": too long").c_str(), s);
    }
    static void num(const char* what, double v, double lo, double hi) {
        if (std::isnan(v)) return;   // unknown
        if (!(v >= lo && v <= hi)) bad(what, std::to_string(v));
    }
    void span(const char* what, double a, double b) {
        if (std::isnan(a) || std::isnan(b)) return;
        if (!std::isfinite(a) || !std::isfinite(b)) bad(what, std::to_string(a) + " .. " + std::to_string(b));
    }
    void fact(const std::string& k, const std::string& v) override { text("fact", k), text("fact", v, 20000); }
    void event(const std::string& s, double d) override {
        text("event", s, 100000);
        if (!std::isfinite(d)) bad("event dedup", s);
    }
    void valid() override {}
    void valid(double a, double b) override { span("valid", a, b); }
    void audio(const float* x, size_t n) override {
        for (size_t i = 0; i < n; i++)
            if (!std::isfinite(x[i])) return bad("audio", "not finite");
    }
    void voice_state(const std::string& s) override { text("voice_state", s); }
    void freq_error(float hz) override {
        if (!std::isfinite(hz)) bad("freq_error", std::to_string(hz));
    }
    bool verbose() const override { return true; }
    bool voice_wanted() const override { return true; }
    double time() const override { return t; }
    double sample_rate() const override { return rate; }
    double rf_hz() const override { return rf; }
    bool raw_wanted() const override { return true; }
    void raw(const std::string& s) override { text("raw", s); }
    void log(const std::string&) override {}
    void map_point(const kp::MapPoint& m) override {
        if (std::isnan(m.lat) || std::isnan(m.lon)) return;   // the host drops it
        num("map latitude", m.lat, -90, 90);
        num("map longitude", m.lon, -180, 180);
        num("map heading", m.heading, -180, 360);
        num("map altitude", m.altitude_m, -12000, max_alt);
        num("map speed", m.speed_kmh, 0, max_kmh);
        if (!(m.ttl_s > 0)) bad("map ttl", std::to_string(m.ttl_s));
        text("map id", m.id), text("map label", m.label), text("map info", m.info), text("map kind", m.kind);
    }
    void message(const std::string& a, const std::string& b) override { text("message", a), text("message", b); }
    void table_row(const std::string& k, const std::vector<std::string>& c) override {
        if (k.empty()) bad("table row", "no key");
        text("table key", k);
        for (const auto& s : c) text("table cell", s);
    }
    void table_detail(const std::string& k, const std::vector<std::pair<std::string, std::string>>& l) override {
        text("detail key", k);
        for (const auto& [a, b] : l) text("detail", a), text("detail", b);
    }
    void talker(const kp::Talker& x) override {
        text("talker id", x.id), text("talker label", x.label);
        span("talker", x.start_s, x.end_s);
        num("talker freq", x.freq_hz, -1e7, 1e7);
        num("talker latitude", x.lat, -90, 90);
        num("talker longitude", x.lon, -180, 180);
        num("talker altitude", x.alt_m, -12000, max_alt);
    }
    bool station(double* la, double* lo) const override {
        *la = 10, *lo = 20;
        return have_station;
    }
    void option_choices(const std::string& k, const std::vector<std::pair<std::string, std::string>>& c) override {
        text("choice key", k);
        for (const auto& [a, b] : c) text("choice", a), text("choice", b);
    }
    static void chan(const kp::TrunkChannel& c) {
        text("channel", c.name);
        num("channel frequency", c.freq_hz, -1, 1e11);
    }
    void trunk_system(const kp::TrunkSystem& s) override { text("system", s.key), text("system", s.name), text("system", s.site); }
    void trunk_channel(const kp::TrunkChannel& c) override { chan(c); }
    void control_channel(const kp::TrunkChannel& c) override { chan(c); }
    void grant_end(const kp::TrunkChannel& c) override { chan(c); }
    void grant(const kp::Grant& g) override { chan(g.channel), text("grant", g.target), text("grant", g.source); }
    void call(const kp::Call& c) override { text("call", c.target), text("call", c.source); }
};

void fuzz_one(In& in);

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* d, size_t n) {
    In in{d, n};
    fuzz_one(in);
    return 0;
}

#ifndef FUZZ_LIBFUZZER
// EXE FILE...               each file once (a named case)
// EXE --run N SEED [FILE..] N inputs: random bytes and mutations of the files
int main(int argc, char** argv) {
    std::vector<std::vector<uint8_t>> seeds;
    long runs = 0;
    uint64_t seed = 1;
    int i = 1;
    if (argc >= 4 && !strcmp(argv[1], "--run")) runs = atol(argv[2]), seed = strtoull(argv[3], nullptr, 10), i = 4;
    for (; i < argc; i++) {
        std::ifstream f(argv[i], std::ios::binary);
        seeds.emplace_back((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (!f && seeds.back().empty()) return fprintf(stderr, "no input %s\n", argv[i]), 2;
        LLVMFuzzerTestOneInput(seeds.back().data(), seeds.back().size());
    }
    std::mt19937_64 r(seed);
    std::vector<uint8_t> v;
    for (long k = 0; k < runs; k++) {
        if (seeds.empty() || r() % 4 == 0) {
            v.assign(r() % (r() % 8 ? 64 : 700), 0);
            for (auto& b : v) b = static_cast<uint8_t>(r());
        } else {
            v = seeds[r() % seeds.size()];
        }
        for (int m = static_cast<int>(r() % 6); m > 0 && !v.empty(); m--) {
            const size_t a = r() % v.size();
            switch (r() % 6) {
                case 0: v[a] ^= static_cast<uint8_t>(1u << r() % 8); break;
                case 1: v[a] = static_cast<uint8_t>(r()); break;
                case 2: v[a] = r() & 1 ? 0xFF : 0; break;
                case 3: v.resize(a); break;
                case 4: v.insert(v.begin() + static_cast<long>(a), v.begin(), v.begin() + static_cast<long>(r() % (v.size() + 1))); break;
                default: v.erase(v.begin() + static_cast<long>(a), v.begin() + static_cast<long>(std::min(v.size(), a + 1 + r() % 8)));
            }
            if (v.size() > 4096) v.resize(4096);
        }
        if (const char* f = getenv("FUZZ_LAST")) std::ofstream(f, std::ios::binary).write(reinterpret_cast<const char*>(v.data()), static_cast<long>(v.size()));
        LLVMFuzzerTestOneInput(v.data(), v.size());
    }
    return 0;
}
#endif
