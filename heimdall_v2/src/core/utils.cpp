#include "utils.hpp"
#include "config.hpp"
#include <array>
#include <atomic>
#include <pthread.h>
#include <sched.h>
#include <cstring>
#include <iostream>
#ifdef _WIN32
#include <windows.h>
#include <avrt.h>
#endif
#ifdef __linux__
#include <cerrno>
#include <sys/mman.h>
#include <sys/resource.h>
#endif

void append_big_endian(std::vector<uint8_t>& vec, uint32_t value) {
    vec.push_back((value >> 24) & 0xFF);
    vec.push_back((value >> 16) & 0xFF);
    vec.push_back((value >> 8) & 0xFF);
    vec.push_back(value & 0xFF);
}

#ifdef _WIN32
namespace {
// The calling thread's MMCSS registration, undone when the thread ends: the
// USB readers are recreated on every element-count change, and MMCSS limits
// how many threads a process may have registered.
struct MmcssTask {
    HANDLE h = nullptr;
    ~MmcssTask() {
        if (h) AvRevertMmThreadCharacteristics(h);
    }
};
thread_local MmcssTask t_mmcss;
}  // namespace
#endif

bool set_thread_realtime(const char* name, int rt_priority, int cpu) {
    pthread_t self = pthread_self();
    bool ok = true;

    // Thread name for `top -H`/htop/perf (Linux caps it at 15 chars + NUL).
    // (winpthreads sets the Win32 thread description - debuggers, Process Explorer)
    if (name) pthread_setname_np(self, name);

#ifdef _WIN32
    // Windows has no SCHED_RR (winpthreads' pthread_setschedparam returns
    // ENOTSUP: the readers silently ran at normal priority). The Multimedia
    // Class Scheduler (MMCSS, task "Pro Audio") lifts the thread above every
    // normal-priority thread without admin rights and - SCHED_RR's role here -
    // keeps a runaway from starving the machine: it reserves a share of each
    // period for normal threads. USB readers get HIGH, the drain NORMAL within
    // the task. Without MMCSS (its service stopped) a plain thread priority.
    // Never REALTIME_PRIORITY_CLASS: admin only, and it can hang the PC.
    if (cpu >= 0) {
        // processor groups ignored: the first 64 CPUs only
        if (cpu >= static_cast<int>(sizeof(DWORD_PTR) * 8) ||
            SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << cpu) == 0)
            ok = false;
    }
    if (rt_priority > 0) {
        const bool reader = rt_priority >= RT_PRIO_USB_READER;
        if (!t_mmcss.h) {
            DWORD task_index = 0;
            t_mmcss.h = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
        }
        if (!t_mmcss.h || !AvSetMmThreadPriority(t_mmcss.h, reader ? AVRT_PRIORITY_HIGH : AVRT_PRIORITY_NORMAL)) {
            const DWORD err = GetLastError();
            const bool raised = SetThreadPriority(GetCurrentThread(), reader ? THREAD_PRIORITY_TIME_CRITICAL
                                                                             : THREAD_PRIORITY_HIGHEST) != 0;
            static bool warned = false;
            if (!warned) {
                std::cerr << "Thread '" << (name ? name : "?") << "': MMCSS unavailable (error " << err
                          << " - Multimedia Class Scheduler service stopped?); "
                          << (raised ? (reader ? "using THREAD_PRIORITY_TIME_CRITICAL" : "using THREAD_PRIORITY_HIGHEST")
                                     : "running at normal priority")
                          << std::endl;
                warned = true;
            }
            if (!raised) ok = false;
        }
    }
#else
    // Optional CPU pinning. Off by default (cpu < 0): real isolation needs
    // isolcpus on the kernel cmdline, which we can't assume on an arbitrary Pi.
#ifdef __APPLE__
    if (cpu >= 0) ok = false;  // macOS has no CPU pinning (affinity tags are hints only)
#else
    if (cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        if (pthread_setaffinity_np(self, sizeof(set), &set) != 0) ok = false;
    }
#endif

    // SCHED_RR (round-robin), NOT SCHED_FIFO. We run up to NUM_DEVICES (5) USB
    // reader threads at the SAME priority on a 4-core Pi. Under SCHED_FIFO equal
    // priorities do not time-slice: if librtlsdr/libusb ever hot-loops on a USB
    // error storm, 4 spinning readers would pin all cores and the 5th could NEVER
    // be scheduled (no preemption among equals) - a hard lockout, made worse
    // because RT throttling is often disabled. SCHED_RR time-slices equal
    // priorities so every reader keeps making progress. These threads normally
    // block on USB fds / queues, so the round-robin quantum is moot in the happy
    // path; it only matters as a safety net against a runaway.
    if (rt_priority > 0) {
        // NB: no RLIMIT_RTTIME. SCHED_RR already prevents the equal-priority
        // lockout, so a runaway reader only burns one core (the box stays
        // responsive) and that channel's desync is caught by the coherence
        // watchdog. An RLIMIT_RTTIME would SIGKILL the whole process on a runaway,
        // losing every channel - worse than the degraded-but-recovering state.
        const int pmin = sched_get_priority_min(SCHED_RR);
        const int pmax = sched_get_priority_max(SCHED_RR);
        struct sched_param param;
        std::memset(&param, 0, sizeof(param));
        param.sched_priority = std::min(std::max(rt_priority, pmin), pmax);
#ifdef __APPLE__
        // macOS has ONE priority scale (15..47 for SCHED_RR, as for normal
        // threads) and a normal thread runs at 31 - Linux's SCHED_RR 15 / 20
        // landed BELOW every ordinary thread there, in the tiers macOS treats
        // as utility / background work (20 = QOS_CLASS_UTILITY): the drain
        // fell behind under load (L1 overflow) and the USB readers, which
        // resubmit the transfers, could be held off long enough for the
        // RTL2832's FIFO to drop 188-byte packets - silent 94-sample slips.
        // Mapped above the default and the user-initiated tier (37):
        // RT_PRIO_USB_READER 20 -> 41, RT_PRIO_SAMPLE_DRAIN 15 -> 39 (order kept)
        param.sched_priority = std::min(pmax, 32 + (rt_priority * 9 + 10) / 20);
#endif
        const int rc = pthread_setschedparam(self, SCHED_RR, &param);
        if (rc != 0) {
            // Almost always EPERM: running without rtprio limits or CAP_SYS_NICE.
            // Not fatal - fall back to the default scheduler. Warn once.
            static bool warned = false;
            if (!warned) {
                std::cerr << "Thread '" << (name ? name : "?")
                          << "': SCHED_RR unavailable (" << std::strerror(rc)
                          << "); running at normal priority. For best USB keep-up under load, "
                             "grant CAP_SYS_NICE or set RLIMIT_RTPRIO "
                             "(/etc/security/limits.conf: '<user> - rtprio 30')." << std::endl;
                warned = true;
            }
            ok = false;
        }
    }
#endif
    return ok;
}

bool set_thread_boost(int rt_priority) {
#ifdef _WIN32
    return SetThreadPriority(GetCurrentThread(), rt_priority > 0 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_NORMAL) != 0;
#else
    struct sched_param param;
    std::memset(&param, 0, sizeof(param));
    if (rt_priority <= 0) {
#ifdef __APPLE__
        param.sched_priority = 31;   // (a normal thread's there: set_thread_realtime)
#endif
        return pthread_setschedparam(pthread_self(), SCHED_OTHER, &param) == 0;
    }
#ifdef __APPLE__
    param.sched_priority = 32 + (rt_priority * 9 + 10) / 20;
#else
    param.sched_priority = rt_priority;
#endif
    return pthread_setschedparam(pthread_self(), SCHED_RR, &param) == 0;
#endif
}

// mlockall for the realtime threads' sake: a page fault in a USB reader or the
// sample drain (a swapped-out or reclaimed page) can hold it off long enough for
// the RTL2832's FIFO to drop a packet. MCL_ONFAULT, not plain MCL_FUTURE: that
// would fault in and pin every new writable mapping whole - each thread's
// 8 MB stack - though most of it is never touched; with MCL_ONFAULT only
// touched pages are locked. The cost: glibc gives freed memory of a thread's
// malloc arena (and a finished thread's cached stack) back with
// madvise(MADV_DONTNEED), which fails on a locked mapping, so that memory
// stays resident - resident memory follows its high-water mark. If the kernel
// rejects MCL_ONFAULT (before 4.4) there is no fallback to plain MCL_FUTURE,
// for the stacks' sake.
// Only with an unlimited RLIMIT_MEMLOCK: the kernel counts each locked
// mapping's FULL size against the limit (VmLck in /proc/<pid>/status), touched
// or not, so a finite limit is soon reached and later mmaps fail - malloc,
// thread creation. The soft limit is raised to unlimited if the kernel allows
// it: always when the hard limit is unlimited, otherwise only with
// CAP_SYS_RESOURCE (root on the host, a privileged container). That kernel
// check stands in for a privilege test: euid 0 is not one (root in a default
// Docker container or a user namespace has no CAP_IPC_LOCK, so the limit still
// applies). A process with CAP_IPC_LOCK but not CAP_SYS_RESOURCE and a finite
// limit is skipped, although it could lock - grant it the limit instead.
namespace { std::atomic<bool> g_memory_locked{false}; }
bool memory_locked() { return g_memory_locked.load(std::memory_order_relaxed); }

bool lock_process_memory() {
#ifdef __linux__
    const auto report = [](const std::string& why, const char* fix) {
        std::cerr << "Memory locking unavailable (" << why
                  << "); running normally, but page faults can still stall the realtime USB threads. " << fix
                  << std::endl;
    };
    static constexpr const char* limit_fix =
        "To enable, allow unlimited locked memory (/etc/security/limits.conf: '<user> - memlock unlimited'; "
        "systemd service: LimitMEMLOCK=infinity).";
#ifdef MCL_ONFAULT
    struct rlimit old_rl{};
    if (getrlimit(RLIMIT_MEMLOCK, &old_rl) != 0) {
        report(std::string("getrlimit: ") + std::strerror(errno), limit_fix);
        return false;
    }
    if (old_rl.rlim_cur != RLIM_INFINITY) {
        const struct rlimit unlimited{RLIM_INFINITY, RLIM_INFINITY};
        if (setrlimit(RLIMIT_MEMLOCK, &unlimited) != 0) {
            // (the hard limit is finite here: below an unlimited one the soft
            // limit can always be raised)
            report("locked-memory limit " + std::to_string(old_rl.rlim_max / 1024) + " KB, not unlimited",
                   limit_fix);
            return false;
        }
    }
    if (mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT) != 0) {
        const int err = errno;
        setrlimit(RLIMIT_MEMLOCK, &old_rl);  // put the limit back as it was
        report(std::string("mlockall: ") + std::strerror(err),
               err == EINVAL ? "MCL_ONFAULT needs Linux 4.4 or later." : limit_fix);
        return false;
    }
    g_memory_locked.store(true, std::memory_order_relaxed);
    std::cout << "Memory locked (mlockall, on fault): pages in use stay in RAM" << std::endl;
    return true;
#else
    report("built with C library headers that have no MCL_ONFAULT", "Rebuild with glibc 2.23 or later.");
    return false;
#endif
#else
    return false;  // Windows / macOS: not implemented
#endif
}

const float* iq_lut() {
    static constexpr std::array<float, 256> lut = [] {
        std::array<float, 256> v{};
        for (size_t i = 0; i < v.size(); ++i)
            v[i] = (static_cast<float>(i) - 127.5f) * SCALE;
        return v;
    }();
    return lut.data();
}

// Length of the valid UTF-8 sequence starting at s[i], or 0 if it is invalid.
static size_t utf8_seq_len(std::string_view s, size_t i) {
    const auto b = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
    const unsigned char c = b(i);
    if (c < 0x80) return 1;
    size_t n; unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) n = 2;
    else if (c >= 0xE0 && c <= 0xEF) {
        n = 3;
        if (c == 0xE0) lo = 0xA0;        // overlong
        else if (c == 0xED) hi = 0x9F;   // UTF-16 surrogates
    } else if (c >= 0xF0 && c <= 0xF4) {
        n = 4;
        if (c == 0xF0) lo = 0x90;        // overlong
        else if (c == 0xF4) hi = 0x8F;   // > U+10FFFF
    } else return 0;
    if (i + n > s.size()) return 0;
    if (b(i + 1) < lo || b(i + 1) > hi) return 0;
    for (size_t k = 2; k < n; k++)
        if (b(i + k) < 0x80 || b(i + k) > 0xBF) return 0;
    return n;
}

bool utf8_valid(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const size_t n = utf8_seq_len(s, i);
        if (n == 0) return false;
        i += n;
    }
    return true;
}

std::string utf8_sanitize(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t n = utf8_seq_len(s, i);
        if (n == 0) { out += "\xEF\xBF\xBD"; i++; }
        else { out.append(s.substr(i, n)); i += n; }
    }
    return out;
}
