#pragma once

#include <algorithm>
#include <cstdint>

// The rules of load saving (load_guard.hpp), without a clock or a thread:
// tests/suites/unit runs them.
namespace loadrules {

enum Why { WHY_NONE = 0, WHY_CPU, WHY_MEMORY, WHY_BEHIND };

struct Input {
    int64_t t_ms = 0;
    double cpu = -1;              // share of all CPUs in use since the last step, < 0 = unknown
    bool behind = false;          // samples wait too long in heimdall or here
    double mem_total_mb = 0, mem_avail_mb = 0;   // total 0 = unknown
};

// Little free memory: a tenth of the computer's, 160 .. 300 MB (a small one: a
// quarter). Below it a Pi 4 swapped to its SD card and heimdall lost sets
// (docs/dev/load-saving.md)
inline double memory_low_mb(double total_mb) {
    return std::min(std::clamp(0.10 * total_mb, 160.0, 300.0), 0.25 * total_mb);
}
inline bool memory_low(const Input& in) { return in.mem_total_mb > 0 && in.mem_avail_mb < memory_low_mb(in.mem_total_mb); }
inline bool memory_very_low(const Input& in) { return in.mem_total_mb > 0 && in.mem_avail_mb < 0.6 * memory_low_mb(in.mem_total_mb); }

struct Guard {
    static constexpr double CPU_BUSY = 0.92, CPU_CALM = 0.85, CPU_LOADED = 0.70;
    static constexpr double CPU_TAU_MS = 1500;
    static constexpr int64_t CPU_BUSY_MS = 3000;     // this long before the CPU alone counts
    static constexpr int64_t RAISE_MS = 1000;        // between two raises while samples wait
    static constexpr int64_t HOLD_MIN_MS = 10000, HOLD_MAX_MS = 120000;
    static constexpr int64_t RELAPSE_MS = 30000;     // a raise this soon after a lowering: hold longer
    static constexpr int BEHIND_STEPS = 3;           // on an idle computer: not one late moment

    int level = 0;
    int why = WHY_NONE;
    double cpu = 0;               // smoothed

    void step(const Input& in) {
        if (!started_) {
            started_ = true;
            last_ms_ = trouble_ms_ = in.t_ms;
        }
        const double dt = static_cast<double>(std::max<int64_t>(0, in.t_ms - last_ms_));
        last_ms_ = in.t_ms;
        if (in.cpu >= 0) cpu += (in.cpu - cpu) * std::min(1.0, dt / CPU_TAU_MS);
        if (cpu < CPU_BUSY) busy_since_ = -1;
        else if (busy_since_ < 0) busy_since_ = in.t_ms;
        behind_steps_ = in.behind ? behind_steps_ + 1 : 0;

        // the CPU alone: the first level only - a busy computer whose samples
        // come in time has nothing to save
        int want = 0, reason = WHY_NONE;
        if (busy_since_ >= 0 && in.t_ms - busy_since_ >= CPU_BUSY_MS) { want = 1; reason = WHY_CPU; }
        if (memory_low(in)) { want = memory_very_low(in) ? 2 : 1; reason = WHY_MEMORY; }
        const bool behind = in.behind && (cpu >= CPU_LOADED || memory_low(in) || behind_steps_ >= BEHIND_STEPS);
        if (behind && (level == 0 || in.t_ms - raised_ms_ >= RAISE_MS)) {
            want = std::max(want, std::min(3, level + 1));
            reason = WHY_BEHIND;
        }
        if (want > level) {
            if (lowered_ms_ >= 0 && in.t_ms - lowered_ms_ < RELAPSE_MS) hold_ms_ = std::min(HOLD_MAX_MS, hold_ms_ * 2);
            level = want;
            why = reason;
            raised_ms_ = trouble_ms_ = in.t_ms;
            return;
        }
        if (level == 0) {
            if (in.t_ms - trouble_ms_ >= HOLD_MAX_MS) hold_ms_ = HOLD_MIN_MS;
            return;
        }
        // one level down after a calm hold
        if (in.behind || want >= level || (level == 1 && cpu >= CPU_CALM)) trouble_ms_ = in.t_ms;
        if (in.t_ms - trouble_ms_ >= hold_ms_) {
            level--;
            if (level == 0) why = WHY_NONE;
            lowered_ms_ = trouble_ms_ = in.t_ms;
        }
    }

private:
    bool started_ = false;
    int64_t last_ms_ = 0, busy_since_ = -1, raised_ms_ = 0, lowered_ms_ = -1, trouble_ms_ = 0;
    int64_t hold_ms_ = HOLD_MIN_MS;
    int behind_steps_ = 0;
};

}  // namespace loadrules
