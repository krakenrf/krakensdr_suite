// Educational mode's receiver statistics: see include/edu_stats_service.hpp
#include "edu_stats_service.hpp"
#include "load_guard.hpp"

#include "globals.hpp"
#include "networking/websocket_server.hpp"
#include "signal_processing/edu_stats.hpp"

#include <algorithm>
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
constexpr int64_t FAST_MS = 38;       // the lag graphs: ~25 times a second (every 6th 8091 block; the
                                      // page glides between them), less often when one takes long:
constexpr double MAX_DUTY = 0.25;     // the worker's share of a core
constexpr int64_t HIST_MS = 95;       // the histograms: 10 times a second
constexpr int64_t FULL_MS = 1000;     // the full statistics (the table) once a second
constexpr int FULL_SAMPLES = 65536;   // per channel (the block's first ones when longer)
constexpr int FAST_SAMPLES = 8192;    // per channel for the fast correlation (FFT 16384: n + the lags);
                                      // the histograms always count the whole block
constexpr int XCORR_LAGS = 1024;      // around lag 0, or around a far channel's last known lag
constexpr int COARSE_LAGS = 12000;    // on the noise source, once a second: a scramble goes to +-10000
constexpr int XC_HALF = 32;           // the lag graphs get |c| at the peak +- this many lags
constexpr int TRACE_POINTS = 160;     // and, coarser, |c| from lag 0 to the peak with a margin (Window)
constexpr int64_t FORGET_MS = 3000;   // no block for this long: the lags may have been synced meanwhile

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::atomic<int64_t> g_want_until{0};
std::atomic<int64_t> g_last_take{0};
std::atomic<int64_t> g_last_full{0};
std::atomic<int64_t> g_last_hist{0};
std::atomic<int64_t> g_gap_ms{FAST_MS};   // between two blocks (FAST_MS, or by MAX_DUTY)
std::atomic<bool> g_busy{false};       // a block is with the worker

std::mutex g_mu;
std::condition_variable g_cv;
std::vector<uint8_t> g_block;          // channels x (2 n) bytes
int g_channels = 0, g_n = 0;
bool g_noise = false, g_have = false, g_stop = false, g_full = false, g_hist = false;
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
         ",\"noise\":" + (noise ? "true" : "false") + ",\"xcorr_lags\":" + std::to_string(r.xcorr_lags) +
         ",\"significance\":";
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
        s += ",\"lag\":"; fmt_num(s, x.peak_lag, "%.3f");
        s += ",\"peak\":"; fmt_num(s, x.peak_mag);
        s += ",\"phase\":"; fmt_num(s, x.peak_phase_deg, "%.1f");
        s += "}";
    }
    s += "]}}";
    return s;
}

// What one lag graph covers: lag 0 and the last clear peak with a margin, as heimdall's page does
// (at once wider, slowly narrower; the page's own eased window lies inside). No peak yet: +-1000
struct Window {
    double lo = -1000.0, hi = 1000.0;
    int known = 0;       // the last clear lag on the noise source
    bool ns = false;     // there was one: the antennas (narrow signals correlate at many lags) don't move it
    // (not "far": windows.h defines far and near as empty macros)
    bool is_far() const { return lo < -XCORR_LAGS || hi > XCORR_LAGS; }
    void feed(double p) {
        const double m = std::max(24.0, 0.35 * std::fabs(p)), a = std::min(p, 0.0) - m, b = std::max(p, 0.0) + m;
        lo = a < lo ? a : lo + (a - lo) * 0.08;
        hi = b > hi ? b : hi + (b - hi) * 0.08;
    }
};

// {"edu_xc"}: the lag graphs - each channel's cross-correlation with CH0: |c| near its peak lag by lag
// (l0, c; `center`: the lag that correlation was taken around), and over the graph's window the largest
// |c| of every ws lags from w0 on, in thousandths (w)
std::string xc_json(const edu_stats::Result& r, const int* center, const std::vector<std::vector<float>>& wide,
                    const Window* win, bool noise, double ms) {
    std::string s;
    s.reserve(16384);
    s += "{\"edu_xc\":{\"n\":" + std::to_string(r.n) + ",\"channels\":" + std::to_string(r.channels) +
         ",\"noise\":" + (noise ? "true" : "false") + ",\"significance\":";
    fmt_num(s, r.significance);
    s += ",\"ms\":";
    fmt_num(s, ms, "%.2f");
    s += ",\"ch\":[";
    for (size_t c = 0; c < r.ch.size(); c++) {
        const auto& x = r.ch[c];
        if (c) s += ',';
        const int Lm = (static_cast<int>(x.xcorr_mag.size()) - 1) / 2;
        if (c == 0 || Lm < XC_HALF) { s += "{\"lag\":0}"; continue; }
        size_t k = 0;   // the integer peak (index l + Lm)
        for (size_t j = 1; j < x.xcorr_mag.size(); j++) if (x.xcorr_mag[j] > x.xcorr_mag[k]) k = j;
        const int l0 = std::clamp(static_cast<int>(k) - Lm - XC_HALF, -Lm, Lm - 2 * XC_HALF);
        s += "{\"lag\":"; fmt_num(s, x.peak_lag, "%.3f");
        s += ",\"peak\":"; fmt_num(s, x.peak_mag);
        s += ",\"phase\":"; fmt_num(s, x.peak_phase_deg, "%.1f");
        s += ",\"l0\":" + std::to_string(l0 + center[c]) + ",\"c\":[";
        for (int l = l0; l <= l0 + 2 * XC_HALF; l++) {
            if (l != l0) s += ',';
            fmt_num(s, x.xcorr_mag[static_cast<size_t>(l + Lm)], "%.3g");
        }
        // (a far channel: x is its pair correlation around center; the whole range is in `wide`)
        const std::vector<float>& t = wide[c].empty() ? x.xcorr_mag : wide[c];
        const int Lt = (static_cast<int>(t.size()) - 1) / 2;
        int step = 1;   // a power of two, and multiples of it: the bins stay put while the window moves
        while ((win[c].hi - win[c].lo) / step > TRACE_POINTS) step *= 2;
        const int a = std::max(static_cast<int>(std::floor(win[c].lo / step)) * step, -(Lt / step) * step);
        const int b = std::min(static_cast<int>(std::ceil(win[c].hi)), Lt);
        s += "],\"w0\":" + std::to_string(a) + ",\"ws\":" + std::to_string(step) + ",\"w\":[";
        for (int l = a; l <= b; l += step) {
            float m = 0.0f;
            for (int q = l; q < l + step && q <= Lt; q++) m = std::max(m, t[static_cast<size_t>(q + Lt)]);
            if (l != a) s += ',';
            s += std::isfinite(m) ? std::to_string(std::lround(1000.0f * m)) : std::string("0");
        }
        s += "]}";
    }
    s += "]}}";
    return s;
}

// {"edu_hist"}: the histograms alone, only the bins from the first to the last used one
std::string hist_json(const std::vector<edu_stats::ChannelStats>& chs, int channels, int n, bool noise) {
    std::string s;
    s.reserve(8192);
    s += "{\"edu_hist\":{\"n\":" + std::to_string(n) + ",\"channels\":" + std::to_string(channels) +
         ",\"noise\":" + (noise ? "true" : "false") + ",\"ch\":[";
    for (int c = 0; c < channels; c++) {
        const auto& x = chs[static_cast<size_t>(c)];
        int lo = 0, hi = 255;
        while (lo < 255 && !x.hist_i[lo] && !x.hist_q[lo]) lo++;
        while (hi > lo && !x.hist_i[hi] && !x.hist_q[hi]) hi--;
        if (c) s += ',';
        s += "{\"lo\":" + std::to_string(lo) + ",\"mean\":"; fmt_num(s, x.i.mean, "%.6g");
        s += ",\"std\":"; fmt_num(s, x.i.std);
        for (const auto* h : {&x.hist_i, &x.hist_q}) {
            s += h == &x.hist_i ? ",\"i\":[" : ",\"q\":[";
            for (int b = lo; b <= hi; b++) {
                if (b != lo) s += ',';
                s += std::to_string((*h)[static_cast<size_t>(b)]);
            }
            s += ']';
        }
        s += '}';
    }
    s += "]}}";
    return s;
}

// A peak that is no chance one (n = the samples correlated)
bool clear_peak(const edu_stats::ChannelStats& x, int n) {
    return std::isfinite(x.peak_mag) && std::isfinite(x.peak_lag) &&
           x.peak_mag > std::max(0.05, 8.0 / std::sqrt(static_cast<double>(n)));
}

// The correlations of one block. center[c]: channel c's last known lag (whole
// samples), kept between blocks. Near lag 0 one compute() does every channel;
// a channel scrambled far is correlated over the samples it shares with CH0
// at its lag (x_c[t + center] against x_0[t]), so its peak is as sharp and
// cheap as a near one's. `whole`: every channel over +-COARSE_LAGS first - the
// graphs of a far channel, and on the noise source where the lags are (between
// two of them the peaks are followed); its |c| then goes to wide[c].
bool correlate(const uint8_t* const* ptr, int channels, int n, bool full, bool whole, bool noise, int* center,
               edu_stats::Workspace& ws, edu_stats::Workspace& ws2, edu_stats::Result& res,
               std::vector<std::vector<float>>& wide, bool& lost) {
    edu_stats::Params p;
    p.acf_lags = 0;   // (no autocorrelation, no alignment window: the page shows neither)
    p.window = 0;
    lost = false;
    for (auto& w : wide) w.clear();
    const int w = full || whole ? n : std::min(n, FAST_SAMPLES);
    p.xcorr_lags = whole ? std::min(COARSE_LAGS, std::max(XCORR_LAGS, n - 1024)) : XCORR_LAGS;
    if (!edu_stats::compute(ptr, channels, w, p, ws, res, nullptr)) return false;
    p.xcorr_lags = XCORR_LAGS;
    for (int c = 1; c < channels; c++) {
        auto& x = res.ch[static_cast<size_t>(c)];
        // (the antennas' peak can mislead: only the noise source moves a centre)
        if (noise && clear_peak(x, w)) center[c] = static_cast<int>(std::lround(x.peak_lag));
        if (std::abs(center[c]) <= XCORR_LAGS - 2 * XC_HALF) { center[c] = 0; continue; }
        const int far_lag = center[c], shared = n - std::abs(far_lag), m = full ? shared : std::min(shared, FAST_SAMPLES);
        static thread_local edu_stats::Result pair;
        const uint8_t* two[2] = {ptr[0] + 2 * static_cast<size_t>(std::max(0, -far_lag)),
                                 ptr[c] + 2 * static_cast<size_t>(std::max(0, far_lag))};
        if (m < 1024 || !edu_stats::compute(two, 2, m, p, ws2, pair, nullptr) || (noise && !clear_peak(pair.ch[1], m))) {
            center[c] = 0;
            lost = true;   // (moved on: the next block searches the whole range)
            continue;
        }
        const auto& y = pair.ch[1];
        x.peak_lag = y.peak_lag + static_cast<float>(far_lag);
        x.peak_lag_parabolic = y.peak_lag_parabolic + static_cast<float>(far_lag);
        x.peak_mag = y.peak_mag;
        x.peak_phase_deg = y.peak_phase_deg;
        if (whole) wide[static_cast<size_t>(c)] = x.xcorr_mag;
        x.xcorr_mag = y.xcorr_mag;
        res.significance = std::max(res.significance, pair.significance);
    }
    return true;
}

void worker() {
    std::vector<edu_stats::ChannelStats> hist(edu_stats::MAX_CHANNELS);
    std::vector<std::vector<float>> wide(edu_stats::MAX_CHANNELS);
    edu_stats::Workspace ws, ws2, wsf;   // (near, a far pair, the whole range: each keeps its FFT plan)
    edu_stats::Result res;
    int center[edu_stats::MAX_CHANNELS] = {}, last_channels = 0;
    Window win[edu_stats::MAX_CHANNELS];
    int64_t last_at = 0;
    bool lost = false;
    std::vector<uint8_t> block;
    for (;;) {
        int channels = 0, n = 0;
        bool noise = false, full = false, want_hist = false;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_stop || g_have; });
            if (g_stop) return;
            block.swap(g_block);
            channels = g_channels;
            n = g_n;
            noise = g_noise;
            full = g_full;
            want_hist = g_hist;
            g_have = false;
        }
        const auto t0 = std::chrono::steady_clock::now();
        const uint8_t* ptr[edu_stats::MAX_CHANNELS];
        for (int c = 0; c < channels; c++) {
            ptr[c] = block.data() + static_cast<size_t>(c) * 2 * n;
            if (want_hist) edu_stats::histogram(ptr[c], n, hist[static_cast<size_t>(c)]);
        }
        const bool shown = doa_educational.load(std::memory_order_relaxed);
        if (want_hist && shown) WebSocketServer::broadcast_json_message(hist_json(hist, channels, n, noise));
        const int64_t now = now_ms();
        if (channels != last_channels || now - last_at > FORGET_MS) {
            std::fill(center, center + edu_stats::MAX_CHANNELS, 0);
            std::fill(win, win + edu_stats::MAX_CHANNELS, Window());
        }
        last_channels = channels;
        last_at = now;
        if (!noise)   // (a block across the switching-off may have lost them)
            for (int c = 1; c < channels; c++) if (win[c].ns) center[c] = win[c].known;
        bool whole = (full && noise) || (lost && noise);
        for (int c = 1; c < channels; c++) whole = whole || win[c].is_far() || center[c] != 0;
        const bool ok = correlate(ptr, channels, n, full, whole, noise, center, whole ? wsf : ws, ws2, res, wide, lost);
        if (ok && shown) {
            for (int c = 1; c < channels; c++) {
                const auto& x = res.ch[static_cast<size_t>(c)];
                if (!clear_peak(x, std::min(n, FAST_SAMPLES)) || (!noise && win[c].ns)) continue;
                win[c].feed(x.peak_lag);
                if (noise) { win[c].ns = true; win[c].known = static_cast<int>(std::lround(x.peak_lag)); }
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            WebSocketServer::broadcast_json_message(xc_json(res, center, wide, win, noise, ms));
            // follow a moving channel: the next block is correlated around this peak
            for (int c = 1; c < channels; c++)
                if (noise && center[c] != 0) center[c] = static_cast<int>(std::lround(res.ch[static_cast<size_t>(c)].peak_lag));
            if (full) WebSocketServer::broadcast_json_message(to_json(res, noise, ms));
        }
        const double spent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        g_gap_ms.store(std::max(FAST_MS, static_cast<int64_t>(spent / MAX_DUTY)), std::memory_order_relaxed);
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
    if (t - g_last_take.load(std::memory_order_relaxed) < g_gap_ms.load(std::memory_order_relaxed) * loadguard::pick(1, 2, 4, 10) || g_busy.load(std::memory_order_acquire)) return;
    std::call_once(g_started, [] { g_thread = std::thread(worker); });
    const bool full = t - g_last_full.load(std::memory_order_relaxed) >= FULL_MS;
    const bool hist = t - g_last_hist.load(std::memory_order_relaxed) >= HIST_MS;
    const int n = static_cast<int>(std::min<uint32_t>(samples, FULL_SAMPLES));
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
        g_full = full;
        g_hist = hist;
        g_busy.store(true, std::memory_order_release);   // (before g_have, under the lock: the worker's
        g_have = true;                                   // false after its compute must come last)
    }
    g_last_take.store(t, std::memory_order_relaxed);
    if (full) g_last_full.store(t, std::memory_order_relaxed);
    if (hist) g_last_hist.store(t, std::memory_order_relaxed);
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
