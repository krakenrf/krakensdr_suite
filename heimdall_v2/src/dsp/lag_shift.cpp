// Lag shift - see lag_shift.hpp and docs/dev/manual-calibration.md.
#include "lag_shift.hpp"
#include "../core/config.hpp"
#include "../core/types.hpp"
#include "../core/utils.hpp"
#include "../sdr/sdr_device.hpp"
#include "../sdr/sdr_init.hpp"
#include "../sdr/sdr_pipeline.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

extern CorrelationResult correlation_result;

namespace {

using Clock = std::chrono::steady_clock;

struct Chan {
    bool on = false;            // its register is off zero now
    int counts = 0;             // the register value written (counts, signed)
    double planned = 0;         // the shift asked (samples)
    double achieved = 0;        // what the register's span moved (samples; while on: so far)
    Clock::time_point t_on{}, t_end{}, t_off{};
};

struct Shift {
    std::array<Chan, NUM_DEVICES> ch{};
    int n = 0;                  // channels it was started with
    double ppm = 0;             // the rate (register-quantised)
    double rate = 0;            // samples per second at that rate
    double seconds = 0;         // the longest span
    Clock::time_point started{}, ended{};
    std::string state = "idle"; // idle / running / done / cancelled
    std::string message;
};

std::mutex shift_mutex;         // sh, the worker; order: see lag_shift.hpp
std::condition_variable shift_cv;
std::atomic<bool> shift_active{false};
Shift sh;
// What the shifts moved each channel since its last sample sync (samples;
// the bound LAG_SHIFT_MAX_SAMPLES keeps the streams inside the correlation's
// reach). Guarded by shift_mutex
std::array<double, NUM_DEVICES> since_sync{};
bool worker_started = false;

double secs(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

Clock::time_point mid(Clock::time_point a, Clock::time_point b) { return a + (b - a) / 2; }

SDRDevice* device_of(int ch) {
    if (ch < 0 || ch >= static_cast<int>(devices.size()) || !devices[ch]) return nullptr;
    return devices[ch].get();
}

// The register write of one channel, timed: the moment it takes effect is
// taken as the middle of the call (a USB control transfer, ~1-2 ms)
Clock::time_point write_timed(SDRDevice* d, float corr) {
    const auto a = Clock::now();
    {
        std::lock_guard<std::recursive_mutex> io(device_io_mutex);
        write_sample_clock_corr(*d, corr);
    }
    return mid(a, Clock::now());
}

// The streams' largest distance from each other, with `add` still to come (shift_mutex held)
double spread_locked(int n, const std::array<double, NUM_DEVICES>* add = nullptr) {
    double lo = 0, hi = 0;
    for (int i = 0; i < n; i++) {
        const double v = since_sync[i] + (add ? (*add)[i] : 0.0);
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
    return hi - lo;
}
// Above a quarter packet apart an L1 flush must keep the pairing (sdr_pipeline.hpp)
constexpr double KEEP_PAIRING_SPREAD = NUM_SAMPLES / 4.0;
void end_pairing_if_close_locked() {
    if (spread_locked(sh.n) <= KEEP_PAIRING_SPREAD) l1_keep_pairing.store(false, std::memory_order_release);
}

// End channel i's span (shift_mutex held)
void stop_channel_locked(int i) {
    Chan& c = sh.ch[i];
    if (!c.on) return;
    SDRDevice* d = device_of(i);
    c.t_off = d ? write_timed(d, 0.0f) : Clock::now();
    c.on = false;
    c.achieved = (c.counts < 0 ? 1.0 : -1.0) * sh.rate * secs(c.t_off - c.t_on);
    since_sync[i] += c.achieved;
}

std::string samples_json(bool achieved) {
    std::string s = "[";
    char b[32];
    for (int i = 0; i < sh.n; i++) {
        const Chan& c = sh.ch[i];
        double v = c.planned;
        if (achieved)
            v = c.on ? (c.counts < 0 ? 1.0 : -1.0) * sh.rate * secs(Clock::now() - c.t_on) : c.achieved;
        std::snprintf(b, sizeof(b), "%s%.3f", i ? "," : "", v);
        s += b;
    }
    return s + "]";
}

void log_end_locked(const char* what) {
    std::cout << "Lag shift: " << what << (sh.message.empty() ? "" : " - " + sh.message)
              << "; moved " << samples_json(true) << " samples" << std::endl;
}

// The timer: ends each channel's span at its time, the shift when the last ends
void worker_loop() {
    // realtime (best-effort): at normal priority a span's end came up to
    // 1.3 ms late on a loaded machine (0.16 samples at 50 ppm)
    set_thread_realtime("lag-shift", RT_PRIO_LAG_SHIFT);
    std::unique_lock<std::mutex> lk(shift_mutex);
    while (global_running) {
        if (!shift_active.load(std::memory_order_acquire)) {
            shift_cv.wait_for(lk, std::chrono::milliseconds(500));
            continue;
        }
        int next = -1;
        for (int i = 0; i < sh.n; i++)
            if (sh.ch[i].on && (next < 0 || sh.ch[i].t_end < sh.ch[next].t_end)) next = i;
        if (next < 0) {
            sh.state = "done";
            sh.ended = Clock::now();
            end_pairing_if_close_locked();
            shift_active.store(false, std::memory_order_release);
            log_end_locked("done");
            continue;
        }
        const auto t_end = sh.ch[next].t_end;
        const auto now = Clock::now();
        if (now < t_end - std::chrono::milliseconds(2)) {
            shift_cv.wait_until(lk, t_end - std::chrono::milliseconds(2));   // (a cancel wakes it: re-evaluated)
            continue;
        }
        if (now < t_end) {
            // the last 2 ms in a plain sleep: a condition variable's wake-up
            // came up to 1.2 ms late on a loaded machine (0.15 samples at 50 ppm)
            lk.unlock();
            std::this_thread::sleep_until(t_end);
            lk.lock();
            continue;
        }
        stop_channel_locked(next);
    }
}

}  // namespace

bool lag_shift_active() { return shift_active.load(std::memory_order_acquire); }

std::string lag_shift_begin(const std::vector<double>& samples, double ppm, std::string& reply) {
    std::lock_guard<std::mutex> lk(shift_mutex);
    if (shift_active.load(std::memory_order_acquire)) return "a lag shift is running (cancel_lag_shift stops it)";
    const int n = std::min(active_num_elements.load(), static_cast<int>(devices.size()));
    if (n < 2) return "no channel to shift";
    if (static_cast<int>(samples.size()) > n)
        return "samples has " + std::to_string(samples.size()) + " values for " + std::to_string(n) + " channels";
    std::array<double, NUM_DEVICES> s{};
    for (size_t i = 0; i < samples.size(); i++) s[i] = samples[i];
    for (int i = 0; i < n; i++) {
        if (i == REF_CHANNEL || s[i] == 0.0) continue;
        if (std::abs(since_sync[i] + s[i]) > LAG_SHIFT_MAX_SAMPLES) {
            char b[160];
            std::snprintf(b, sizeof(b), "channel %d would be %.0f samples from its last sync (at most %.0f): "
                          "run the lag step first", i, since_sync[i] + s[i], LAG_SHIFT_MAX_SAMPLES);
            return b;
        }
        SDRDevice* d = device_of(i);
        if (!d || !d->dev) return "channel " + std::to_string(i) + " is not open";
        std::lock_guard<std::mutex> cl(d->compensation_mutex);
        if (d->compensation.servo_counts != 0 || d->compensation.state == LagCompensatorState::SERVOING)
            return "the lag servo is running on channel " + std::to_string(i);
    }

    // The rate: whole register counts (exact in the register), at least 1
    // (clamped as a double: a huge ppm must not wrap in the int conversion)
    const int counts = static_cast<int>(std::clamp(std::round(ppm * 1e-6 / LAG_SHIFT_REG_STEP), 1.0,
                                                   static_cast<double>(LAG_SHIFT_REG_MAX_COUNTS)));
    {
        double longest = 0;
        for (int i = 0; i < n; i++) if (i != REF_CHANNEL) longest = std::max(longest, std::abs(s[i]));
        const double secs_needed = longest / (counts * LAG_SHIFT_REG_STEP * SAMPLE_RATE);
        if (secs_needed > LAG_SHIFT_MAX_SECONDS) {
            char b[160];
            std::snprintf(b, sizeof(b), "at %.2f ppm the shift would take %.0f s (at most %.0f): raise ppm",
                          counts * LAG_SHIFT_REG_STEP * 1e6, secs_needed, LAG_SHIFT_MAX_SECONDS);
            return b;
        }
    }
    sh = Shift{};
    sh.n = n;
    sh.ppm = counts * LAG_SHIFT_REG_STEP * 1e6;
    sh.rate = counts * LAG_SHIFT_REG_STEP * SAMPLE_RATE;
    sh.started = Clock::now();
    sh.state = "running";

    // A shifted channel is no longer sample-synchronised: its lag machine
    // goes back to MEASURING (idle - manual mode's gate, plain --kerberos's
    // FFT off / no noise source - until a sync step), its trim stays (the
    // shift adds to what the stream has)
    for (int i = 0; i < n; i++) {
        if (i == REF_CHANNEL || s[i] == 0.0) continue;
        SDRDevice* d = device_of(i);
        {
            std::lock_guard<std::mutex> cl(d->compensation_mutex);
            auto& c = d->compensation;
            c.state = LagCompensatorState::MEASURING;
            c.zero_lag_count = 0;
            c.lag_compensation_locked = false;
            c.initial_calibration_complete = false;
        }
        std::lock_guard<std::mutex> dl(correlation_result.data_mutex);
        correlation_result.channel_states[i] = LagCompensatorState::MEASURING;
    }

    // Active from here: a cancel arriving during the writes below waits for
    // shift_mutex and then stops every register (it used to see "not active"
    // and return, leaving the shift to run)
    if (spread_locked(n, &s) > KEEP_PAIRING_SPREAD) l1_keep_pairing.store(true, std::memory_order_release);
    shift_active.store(true, std::memory_order_release);

    // Every register on, back to back, the longest span first (the worker
    // can end a span only after the last write: the shortest goes last). A
    // positive register count shortens a channel's lag (the servo's
    // convention), so a shift of +s runs at -counts. Each span is timed from
    // its own write.
    std::array<int, NUM_DEVICES> order{};
    for (int i = 0; i < n; i++) order[i] = i;
    std::stable_sort(order.begin(), order.begin() + n,
                     [&](int a, int b) { return std::abs(s[a]) > std::abs(s[b]); });
    for (int k = 0; k < n; k++) {
        const int i = order[k];
        Chan& c = sh.ch[i];
        c.planned = (i == REF_CHANNEL) ? 0.0 : s[i];
        if (i == REF_CHANNEL || s[i] == 0.0) continue;
        c.counts = s[i] > 0 ? -counts : counts;
        c.on = true;
        c.t_on = write_timed(device_of(i), static_cast<float>(c.counts * LAG_SHIFT_REG_STEP));
        const double dur = std::abs(s[i]) / sh.rate;
        c.t_end = c.t_on + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(dur));
        sh.seconds = std::max(sh.seconds, dur);
    }
    if (!worker_started) {
        worker_started = true;
        std::thread(worker_loop).detach();   // (heimdall never joins its workers: main _Exits)
    }
    shift_cv.notify_all();

    char b[160];
    std::snprintf(b, sizeof(b), ",\"seconds\":%.4f,\"ppm\":%.4f", sh.seconds, sh.ppm);
    reply = ",\"samples\":" + samples_json(false) + b;
    std::cout << "Lag shift: started, " << samples_json(false) << " samples at " << sh.ppm << " ppm ("
              << sh.seconds << " s)" << std::endl;
    return "";
}

void lag_shift_note_synced() {
    std::lock_guard<std::mutex> lk(shift_mutex);
    since_sync.fill(0.0);
    l1_keep_pairing.store(false, std::memory_order_release);
}

std::vector<double> lag_shift_since_sync(int channels) {
    std::lock_guard<std::mutex> lk(shift_mutex);
    return {since_sync.begin(), since_sync.begin() + std::clamp(channels, 0, NUM_DEVICES)};
}

bool lag_shift_cancel(const char* reason) {
    if (!shift_active.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(shift_mutex);
    if (!shift_active.load(std::memory_order_acquire)) return false;
    for (int i = 0; i < sh.n; i++) stop_channel_locked(i);
    sh.state = "cancelled";
    sh.message = reason ? reason : "";
    sh.ended = Clock::now();
    end_pairing_if_close_locked();
    shift_active.store(false, std::memory_order_release);
    shift_cv.notify_all();
    log_end_locked("cancelled");
    return true;
}

std::string lag_shift_status_fields() {
    std::string s;
    char b[200];
    {
        std::lock_guard<std::mutex> lk(shift_mutex);
        const bool act = shift_active.load(std::memory_order_acquire);
        double left = 0;
        if (act) {
            const auto now = Clock::now();
            for (int i = 0; i < sh.n; i++)
                if (sh.ch[i].on) left = std::max(left, secs(sh.ch[i].t_end - now));
        }
        std::string msg;
        for (char c : sh.message)
            if (c != '"' && c != '\\' && static_cast<unsigned char>(c) >= 0x20) msg += c;
        std::snprintf(b, sizeof(b), "{\"active\":%s,\"state\":\"%s\",\"s_left\":%.2f,\"ppm\":%.4f,\"seconds\":%.4f",
                      act ? "true" : "false", sh.state.c_str(), std::max(0.0, left), sh.ppm, sh.seconds);
        s = ",\"lag_shift\":" + std::string(b) + ",\"samples\":" + samples_json(false) +
            ",\"achieved\":" + samples_json(true) + ",\"message\":\"" + msg + "\"";
        std::snprintf(b, sizeof(b), ",\"s_ago\":%.1f}",
                      sh.state == "idle" ? 0.0 : secs(Clock::now() - (act ? sh.started : sh.ended)));
        s += b;
    }
    s += ",\"channel_sample_corr_ppm\":[";
    const int n = std::min(active_num_elements.load(), static_cast<int>(devices.size()));
    for (int i = 0; i < n; i++) {
        const SDRDevice* d = device_of(i);
        const double v = d ? d->sample_corr.load(std::memory_order_relaxed) * 1e6 : 0.0;
        std::snprintf(b, sizeof(b), "%s%.4f", i ? "," : "", v == 0.0 ? 0.0 : v);
        s += b;
    }
    return s + "]";
}
