#pragma once

#include <vector>
#include <cstdint>
#include <algorithm>
#include <string>
#include <string_view>

// Endian utilities
void append_big_endian(std::vector<uint8_t>& vec, uint32_t value);

// Thread scheduling (best-effort). Names the calling thread, optionally pins it
// to a CPU (cpu >= 0), and raises it to SCHED_RR at the given realtime priority
// (round-robin, NOT FIFO: several equal-priority USB readers must time-slice on
// a 4-core Pi rather than be able to lock one another out). Returns true only on
// full success; if the process lacks privilege (no CAP_SYS_NICE / RLIMIT_RTPRIO)
// it logs once and continues at normal priority rather than failing - the
// time-critical USB reader and sample drain threads use this so they resist
// preemption under high CPU load, but the app must still run unprivileged. Pass
// rt_priority <= 0 to set only name/affinity (used for the conversion worker).
// Windows: MMCSS ("Pro Audio") instead of SCHED_RR - HIGH for priorities >=
// RT_PRIO_USB_READER, NORMAL below; reverted when the thread ends.
bool set_thread_realtime(const char* name, int rt_priority, int cpu = -1);

// The calling thread to realtime priority rt_priority (> 0), or back to normal
// (0), silently: for a thread that is raised for a moment. False = not granted.
bool set_thread_boost(int rt_priority);

// Memory locking (best-effort, Linux only), the companion of
// set_thread_realtime: mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT), so a
// page the process has touched is never swapped out or reclaimed and a
// realtime thread can't stall on faulting it back in. Call once, early on the
// main thread. Attempted only when the RLIMIT_MEMLOCK soft limit is (or can be
// raised to) unlimited: under MCL_FUTURE every later mapping counts against a
// finite limit, and once it is reached malloc / mmap / thread creation fail.
// Returns true if memory is locked; otherwise logs one line to stderr and the
// process runs exactly as without it. No-op (false, silent) on Windows / macOS.
bool lock_process_memory();
// Whether lock_process_memory() locked the memory (the dashboard's "memlock").
bool memory_locked();

// Math utilities
template<typename T>
constexpr T clamp(T value, T min_val, T max_val) {
    return std::min(std::max(value, min_val), max_val);
}

// Time utilities
#include <chrono>
using steady_clock = std::chrono::steady_clock;
using milliseconds = std::chrono::milliseconds;

// IQ conversion lookup table
const float* iq_lut();

// UTF-8. Browsers close a WebSocket that receives a TEXT frame with invalid
// UTF-8, so every client-supplied string that is echoed back out must be
// valid. utf8_valid: strict (no overlongs, surrogates or > U+10FFFF).
// utf8_sanitize: replaces each invalid byte with U+FFFD.
bool utf8_valid(std::string_view s);
std::string utf8_sanitize(std::string_view s);
