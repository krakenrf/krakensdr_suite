#include "load_guard.hpp"

#include "load_rules.hpp"
#include "playback.hpp"
#include "utils/platform.hpp"
#include "utils/sample_pool.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace loadguard {
namespace {

constexpr int TICK_MS = 250;
constexpr int64_t TRIM_EVERY_MS = 60000;
constexpr size_t BACKLOG_PACKETS = 30;   // ~200 ms of the receive queue

std::atomic<bool> g_on{false};
std::atomic<int> g_level{0};
std::atomic<int> g_why{0};
std::atomic<int64_t> g_behind_ms{INT64_MIN / 2};

std::thread g_thread;
std::mutex g_mu;
std::condition_variable g_cv;
bool g_stop = false;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The share of all CPUs in use since the last call; Linux: without what runs at
// a raised nice level (decoders, a road import) - that gives way by itself.
// Negative: unknown
double cpu_busy() {
    static uint64_t last_total = 0, last_free = 0;
    uint64_t total = 0, free = 0;
#if defined(_WIN32) || defined(__APPLE__)
    if (!platform::cpu_times(&free, &total)) return -1;
#else
    std::ifstream f("/proc/stat");
    std::string cpu;
    uint64_t user = 0, nice = 0, system = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    if (!(f >> cpu >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal)) return -1;
    total = user + nice + system + idle + iowait + irq + softirq + steal;
    free = nice + idle + iowait;
#endif
    const bool first = last_total == 0;
    const double dt = static_cast<double>(total) - static_cast<double>(last_total);
    const double df = static_cast<double>(free) - static_cast<double>(last_free);
    last_total = total;
    last_free = free;
    if (first || dt <= 0) return -1;
    const double b = 1.0 - df / dt;
    return b < 0 ? 0 : b > 1 ? 1 : b;
}

bool memory(double* total_mb, double* avail_mb) {
#if defined(_WIN32) || defined(__APPLE__)
    uint64_t total = 0, avail = 0;
    if (!platform::mem_info(&total, &avail)) return false;
    *total_mb = static_cast<double>(total) / 1048576.0;
    *avail_mb = static_cast<double>(avail) / 1048576.0;
    return true;
#else
    std::ifstream f("/proc/meminfo");
    std::string key, unit;
    double kb = 0, total = 0, avail = -1;
    while ((total == 0 || avail < 0) && f >> key >> kb) {
        std::getline(f, unit);
        if (key == "MemTotal:") total = kb;
        else if (key == "MemAvailable:") avail = kb;
    }
    if (total <= 0 || avail < 0) return false;
    *total_mb = total / 1024.0;
    *avail_mb = avail / 1024.0;
    return true;
#endif
}

// What this program holds but doesn't use, back to the system
void give_memory_back() {
    sample_pool::clear();
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

const char* why_text(int w) {
    return w == loadrules::WHY_BEHIND ? "behind" : w == loadrules::WHY_MEMORY ? "memory" : w == loadrules::WHY_CPU ? "cpu" : "";
}

void worker() {
    // (test) KRAKEN_DOA_LOAD_LEVEL=0..3: that level while it is on
    int fixed = -1;
    if (const char* e = std::getenv("KRAKEN_DOA_LOAD_LEVEL"); e && e[0] >= '0' && e[0] <= '3' && !e[1]) fixed = e[0] - '0';
    loadrules::Guard guard;
    int64_t trimmed_ms = INT64_MIN / 2, told_ms = INT64_MIN / 2;
    int before = 0;
    std::unique_lock<std::mutex> lk(g_mu);
    while (!g_cv.wait_for(lk, std::chrono::milliseconds(TICK_MS), [] { return g_stop; })) {
        lk.unlock();
        const int64_t t = now_ms();
        loadrules::Input in;
        in.t_ms = t;
        in.cpu = cpu_busy();
        in.behind = t - g_behind_ms.load(std::memory_order_relaxed) < 2 * TICK_MS;
        double total = 0, avail = 0;
        if (memory(&total, &avail)) {
            in.mem_total_mb = total;
            in.mem_avail_mb = avail;
        }
        // (a debug playback runs as fast as the computer can: no measure of anything)
        const bool off = !g_on.load(std::memory_order_relaxed) || playback::active();
        if (off) guard = loadrules::Guard();
        else guard.step(in);
        const int l = off ? 0 : fixed >= 0 ? fixed : guard.level;
        g_why.store(l ? guard.why : 0, std::memory_order_relaxed);
        g_level.store(l, std::memory_order_relaxed);
        if (!off && loadrules::memory_low(in) && t - trimmed_ms >= TRIM_EVERY_MS) {
            trimmed_ms = t;
            give_memory_back();
        }
        if (l != before) {
            // a computer that can't keep up is a fault worth keeping: at most once a minute
            if (l > before && t - told_ms >= 60000) {
                told_ms = t;
                std::cerr << "Load saving: " << (guard.why == loadrules::WHY_BEHIND ? "heimdall's samples wait too long"
                                                 : guard.why == loadrules::WHY_MEMORY ? "little free memory" : "the CPU is busy")
                          << " (CPU " << static_cast<int>(guard.cpu * 100 + 0.5) << " %, "
                          << static_cast<int>(avail) << " MB free) - spectrum, Signal ID, heat maps and live text slowed down (level "
                          << l << " of 3)" << std::endl;
            } else {
                std::cout << "Load saving: level " << l << " of 3" << std::endl;
            }
            before = l;
        }
        lk.lock();
    }
}

}  // namespace

void start() {
    if (g_thread.joinable()) return;
    g_stop = false;
    g_thread = std::thread(worker);
}

void stop() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stop = true;
    }
    g_cv.notify_all();
    if (g_thread.joinable()) g_thread.join();
    g_level.store(0, std::memory_order_relaxed);
}

void set_enabled(bool on) { g_on.store(on, std::memory_order_relaxed); }
bool enabled() { return g_on.load(std::memory_order_relaxed); }
int level() { return g_level.load(std::memory_order_relaxed); }
void note_heimdall_behind() { g_behind_ms.store(now_ms(), std::memory_order_relaxed); }
void note_backlog(size_t packets) {
    if (packets >= BACKLOG_PACKETS) note_heimdall_behind();
}

std::string state_json() {
    return std::string("{\"on\":") + (enabled() ? "true" : "false") + ",\"level\":" + std::to_string(level()) +
           ",\"why\":\"" + why_text(g_why.load(std::memory_order_relaxed)) + "\"}";
}

}  // namespace loadguard
