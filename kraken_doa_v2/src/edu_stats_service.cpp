// Educational mode's receiver statistics: see include/edu_stats_service.hpp
#include "edu_stats_service.hpp"

#include "globals.hpp"
#include "networking/websocket_server.hpp"
#include "signal_processing/edu_stats.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace edustats {
namespace {

constexpr int64_t WANT_MS = 10000;    // a request holds this long
constexpr int64_t EVERY_MS = 1000;    // one block per second at most
constexpr int MAX_SEND_SAMPLES = 65536;   // per channel (the block's first ones when longer)
constexpr int WINDOW = 64;            // alignment window (samples)
constexpr int XCORR_LAGS = 1024;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::atomic<int64_t> g_want_until{0};
std::atomic<int64_t> g_last_take{0};
std::atomic<bool> g_busy{false};       // a block is with the worker

std::mutex g_mu;
std::condition_variable g_cv;
std::vector<uint8_t> g_block;          // channels x (2 n) bytes
int g_channels = 0, g_n = 0;
bool g_noise = false, g_have = false, g_stop = false;
std::thread g_thread;
std::once_flag g_started;

void fmt_num(std::string& s, double v, const char* f = "%.4g") {
    if (!std::isfinite(v)) { s += "null"; return; }
    char b[32];
    snprintf(b, sizeof b, f, v);
    s += b;
}

template <typename V>
void fmt_arr(std::string& s, const V& v, const char* f = "%.4g") {
    s += '[';
    for (size_t i = 0; i < v.size(); i++) {
        if (i) s += ',';
        fmt_num(s, static_cast<double>(v[i]), f);
    }
    s += ']';
}

std::string to_json(const edu_stats::Result& r, bool noise, double ms) {
    std::string s;
    s.reserve(64 * 1024);
    s += "{\"edu_stats\":{\"n\":" + std::to_string(r.n) + ",\"channels\":" + std::to_string(r.channels) +
         ",\"noise\":" + (noise ? "true" : "false") + ",\"acf_lags\":" + std::to_string(r.acf_lags) +
         ",\"xcorr_lags\":" + std::to_string(r.xcorr_lags) + ",\"window\":" + std::to_string(r.window) +
         ",\"anchor\":" + std::to_string(r.anchor) + ",\"center\":" + std::to_string(r.n / 2) + ",\"significance\":";
    fmt_num(s, r.significance);
    s += ",\"ms\":";
    fmt_num(s, ms, "%.1f");
    s += ",\"ch\":[";
    for (size_t c = 0; c < r.ch.size(); c++) {
        const auto& x = r.ch[c];
        if (c) s += ',';
        s += "{\"hist_i\":";
        fmt_arr(s, x.hist_i, "%.0f");
        s += ",\"hist_q\":";
        fmt_arr(s, x.hist_q, "%.0f");
        s += ",\"i\":{\"mean\":"; fmt_num(s, x.i.mean); s += ",\"std\":"; fmt_num(s, x.i.std);
        s += ",\"skew\":"; fmt_num(s, x.i.skew); s += ",\"kurt\":"; fmt_num(s, x.i.kurt);
        s += "},\"q\":{\"mean\":"; fmt_num(s, x.q.mean); s += ",\"std\":"; fmt_num(s, x.q.std);
        s += ",\"skew\":"; fmt_num(s, x.q.skew); s += ",\"kurt\":"; fmt_num(s, x.q.kurt);
        s += "},\"clip\":"; fmt_num(s, x.clip_frac);
        s += ",\"acf\":"; fmt_arr(s, x.acf_mag);
        s += ",\"xcorr\":"; fmt_arr(s, x.xcorr_mag, "%.3g");
        s += ",\"lag\":"; fmt_num(s, x.peak_lag, "%.3f");
        s += ",\"peak\":"; fmt_num(s, x.peak_mag);
        s += ",\"phase\":"; fmt_num(s, x.peak_phase_deg, "%.1f");
        s += ",\"window\":"; fmt_arr(s, x.window, "%.1f");
        s += ",\"window_start\":" + std::to_string(x.window_start) + "}";
    }
    s += "]}}";
    return s;
}

void worker() {
    edu_stats::Workspace ws;
    edu_stats::Result res;
    std::vector<uint8_t> block;
    for (;;) {
        int channels = 0, n = 0;
        bool noise = false;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_stop || g_have; });
            if (g_stop) return;
            block.swap(g_block);
            channels = g_channels;
            n = g_n;
            noise = g_noise;
            g_have = false;
        }
        const uint8_t* ptr[edu_stats::MAX_CHANNELS];
        for (int c = 0; c < channels; c++) ptr[c] = block.data() + static_cast<size_t>(c) * 2 * n;
        edu_stats::Params p;
        p.xcorr_lags = XCORR_LAGS;
        p.window = WINDOW;
        p.anchor = n / 2 - WINDOW / 2;   // CH0's window centred on the block's middle
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = edu_stats::compute(ptr, channels, n, p, ws, res, nullptr);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ok && doa_educational.load(std::memory_order_relaxed))
            WebSocketServer::broadcast_json_message(to_json(res, noise, ms));
        g_busy.store(false, std::memory_order_release);
    }
}

}  // namespace

void on_packet(const uint8_t* data, uint32_t channels, uint32_t samples, bool noise, bool retuning) {
    const int64_t until = g_want_until.load(std::memory_order_relaxed);
    if (until == 0) return;
    const int64_t t = now_ms();
    if (t > until || retuning || !data || channels < 1 || samples < 2 ||
        channels > static_cast<uint32_t>(edu_stats::MAX_CHANNELS) ||
        !doa_educational.load(std::memory_order_relaxed))
        return;
    if (t - g_last_take.load(std::memory_order_relaxed) < EVERY_MS || g_busy.load(std::memory_order_acquire)) return;
    std::call_once(g_started, [] { g_thread = std::thread(worker); });
    const int n = static_cast<int>(std::min<uint32_t>(samples, MAX_SEND_SAMPLES));
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_stop) return;
        g_block.resize(static_cast<size_t>(channels) * 2 * n);
        for (uint32_t c = 0; c < channels; c++)   // channel c's first n IQ pairs
            std::memcpy(g_block.data() + static_cast<size_t>(c) * 2 * n, data + static_cast<size_t>(c) * 2 * samples,
                        static_cast<size_t>(2) * n);
        g_channels = static_cast<int>(channels);
        g_n = n;
        g_noise = noise;
        g_busy.store(true, std::memory_order_release);   // (before g_have, under the lock: the worker's
        g_have = true;                                   // false after its compute must come last)
    }
    g_last_take.store(t, std::memory_order_relaxed);
    g_cv.notify_one();
}

bool is_command(std::string_view m) { return m.starts_with("EDU_STATS:"); }

void handle_command(std::string_view m) {
    const std::string_view v = m.substr(10);
    if (v == "1") g_want_until.store(now_ms() + WANT_MS, std::memory_order_relaxed);
    else if (v == "0") {}   // (another page may still want them: a request runs out by itself)
    else throw std::invalid_argument("format: EDU_STATS:0|1");
}

void stop() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stop = true;
    }
    g_cv.notify_all();
    if (g_thread.joinable()) g_thread.join();
}

}  // namespace edustats
