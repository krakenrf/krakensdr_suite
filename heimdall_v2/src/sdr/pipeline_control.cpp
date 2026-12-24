#include "pipeline_control.hpp"
#include "sdr_device.hpp"
#include "sdr_init.hpp"
#include "sdr_pipeline.hpp"
#include "../core/types.hpp"
#include "../core/config.hpp"
#include "../core/utils.hpp"
#include "../core/settings.hpp"
#include "../dsp/manual_calibration.hpp"
#include "../dsp/compensation.hpp"
#include "../dsp/lag_shift.hpp"
#include "../dsp/correlation.hpp"
#include "../net/tcp_data_server.hpp"
#include "../net/rtl_tcp_server.hpp"
#include <rtl-sdr.h>
#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <deque>
#endif

std::atomic<bool> pipeline_running{false};
// The first start_pipeline_threads() is through: until then an element-count
// change (the control port answers earlier) would take the pipeline for a
// failed one and restart it while main is still starting it
static std::atomic<bool> pipeline_started{false};
std::atomic<bool> reconfig_in_progress{false};

// USB readers of the running pipeline: started / ended on their own (stream
// died and was not, or could not be, restarted). Once EVERY reader is down
// nothing can come back without new handles - e.g. the Wideband board's
// on-board hub dropped off the bus and re-enumerated - so heimdall exits with
// status 1 and its supervisor (run.sh / krakensdr.exe) restarts it. A partial
// loss keeps running on the remaining channels as before.
static std::atomic<int> usb_readers_started{0};
static std::atomic<int> usb_readers_down{0};

// Globals owned by main.cpp
extern std::unique_ptr<TcpDataServer> tcp_data_server;
extern std::unique_ptr<RtlTcpServer> rtl_tcp_server;
extern CorrelationResult correlation_result;

namespace {
std::thread drain_thread;
std::thread conversion_thread;
std::vector<std::thread> compensation_threads;

#if !HELD_STREAM_START
// Without the held start (Windows, macOS, a fork without the FIFO hold) the
// USB readers start together: each gets ready (thread running, realtime
// priority set) and waits here until start_pipeline_threads() opens the gate.
// Under CPU load on every core the readers otherwise got going milliseconds
// apart (docs/dev/calibration.md, *Stream start*). A stop opens it too; a
// waiting reader then sees running == false and doesn't stream.
struct ReaderStartGate {
    std::mutex m;
    std::condition_variable cv;
    int waiting = 0;
    bool open = true;
} start_gate;

void wait_start_gate(const SDRDevice* dev_ptr) {
    std::unique_lock<std::mutex> lk(start_gate.m);
    if (start_gate.open) return;
    start_gate.waiting++;
    start_gate.cv.notify_all();
    // shutdown (release_hardware) clears running without opening the gate
    while (!start_gate.open && dev_ptr->running.load() && global_running.load())
        start_gate.cv.wait_for(lk, std::chrono::milliseconds(20));
}

void open_start_gate() {
    {
        std::lock_guard<std::mutex> lk(start_gate.m);
        start_gate.open = true;
    }
    start_gate.cv.notify_all();
}
#endif

#ifdef _WIN32
// USB stream supervision (read_async_supervised)
constexpr int USB_RESTART_MAX = 20;                               // restarts within...
constexpr auto USB_RESTART_WINDOW = std::chrono::minutes(10);     // ...this window
constexpr int USB_REOPEN_ATTEMPTS = 60;                           // 1 s apart: a replug within a minute resumes

// Windows: the fork's USB callback cancels the whole stream on the FIRST
// transfer that fails (Linux: only after RTL_USB_BUF_COUNT failures in a row,
// or once the device is gone - Windows reports an unplug as a plain transfer
// error) and marks the device lost; an unplugged dongle needs a new handle
// anyway (before the fork's WinUSB fixes the old one couldn't stream again
// at all: rtlsdr_read_async returned -2 at once from then on). The
// reader thread just ended, and its channel stayed dead until a restart (the
// drain starved, every recalibration failed). Here the dongle is reopened
// (reopen_device_after_stream_loss) and its stream restarted; the samples
// lost meanwhile broke the alignment, so the coherence watchdog then flushes
// and recalibrates. A dongle that keeps failing stays down after
// USB_RESTART_MAX restarts within USB_RESTART_WINDOW, one that doesn't come
// back within USB_REOPEN_ATTEMPTS seconds too (an element-count change or a
// restart retries it).
void read_async_supervised(SDRDevice* dev_ptr, int device_index) {
    using clock = std::chrono::steady_clock;
    auto keep_going = [dev_ptr]() { return dev_ptr->running.load() && global_running.load(); };
    // sleeps in short steps: a pipeline stop waits for this thread
    auto pause = [&keep_going](int ms) {
        for (int t = 0; t < ms && keep_going(); t += 50) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    };
    std::deque<clock::time_point> restarts;
    while (keep_going()) {
        rtlsdr_dev_t* dev = dev_ptr->dev;
        const int r = dev ? rtlsdr_read_async(dev, rtlsdr_callback, dev_ptr, RTL_USB_BUF_COUNT, NUM_SAMPLES * 2) : -1;
        if (!keep_going()) break;

        const auto now = clock::now();
        while (!restarts.empty() && now - restarts.front() > USB_RESTART_WINDOW) restarts.pop_front();
        if (static_cast<int>(restarts.size()) >= USB_RESTART_MAX) {
            std::cerr << "Channel " << device_index << ": USB stream stopped (" << r << ") " << USB_RESTART_MAX
                      << " times within 10 minutes - giving up; the channel stays down until the element count "
                         "is changed or heimdall restarts" << std::endl;
            break;
        }
        restarts.push_back(now);
        std::cerr << "Channel " << device_index << " (Serial " << dev_ptr->serial_number << "): USB stream stopped ("
                  << r << ") - reopening the dongle" << std::endl;

        // A moment first: the cancelled transfers complete, an unplugged
        // dongle drops off the bus / a replugged one re-enumerates
        bool reopened = false;
        for (int attempt = 0; attempt < USB_REOPEN_ATTEMPTS && keep_going(); attempt++) {
            pause(attempt == 0 ? 250 : 1000);
            if (!keep_going()) break;
            if (reopen_device_after_stream_loss(dev_ptr)) {
                reopened = true;
                break;
            }
        }
        if (!keep_going()) break;
        if (!reopened) {
            std::cerr << "Channel " << device_index << " (Serial " << dev_ptr->serial_number
                      << "): dongle not back within " << USB_REOPEN_ATTEMPTS
                      << " s - giving up; the channel stays down until the element count is changed or "
                         "heimdall restarts" << std::endl;
            break;
        }
        std::cerr << "Channel " << device_index << ": dongle reopened - restarting its USB stream" << std::endl;
        signal_coherence_lost("USB stream restarted");
    }
}
#endif
}  // namespace

void start_pipeline_threads() {
    // Shutting down (release_hardware is waiting for the reconfiguration that
    // got here): starting readers now would hand them handles about to close.
    if (!global_running.load()) return;
    pipeline_running.store(true, std::memory_order_release);
    const int num_elements = std::min(active_num_elements.load(),
                                      static_cast<int>(devices.size()));

    // Per-device USB reader threads. This thread runs librtlsdr's libusb event
    // loop (rtlsdr_read_async dispatches USB completion callbacks here). It is
    // the single most latency-critical thread: if it is preempted longer than
    // the USB ring holds (~218 ms with RTL_USB_BUF_COUNT), the RTL2832 FIFO
    // overflows and samples are silently lost. Give it realtime priority.
    usb_readers_started.store(0, std::memory_order_release);
    usb_readers_down.store(0, std::memory_order_release);
    // No reader runs here (none yet, or stop_pipeline_threads joined them):
    // an earlier run's arrival stamps must not count as this run's - the
    // drain's startup flush waits for every stream's own first packets
    for (auto& d : devices) {
        if (!d) continue;
        d->last_arrival_ns.store(0, std::memory_order_relaxed);
        d->prev_arrival_ns.store(0, std::memory_order_relaxed);
    }
#if !HELD_STREAM_START
    {
        std::lock_guard<std::mutex> lk(start_gate.m);
        start_gate.waiting = 0;
        start_gate.open = false;
    }
#endif
    for (int i = 0; i < num_elements; i++) {
        SDRDevice* dev_ptr = devices[i].get();
        if (!dev_ptr || !dev_ptr->dev) continue;
        dev_ptr->running = true;
        usb_readers_started.fetch_add(1, std::memory_order_acq_rel);
        dev_ptr->async_exited.store(false, std::memory_order_release);
        const int device_index = i;
        dev_ptr->async_thread = std::thread([dev_ptr, device_index]() {
            char tname[16];
            std::snprintf(tname, sizeof(tname), "rtl-rx-%d", device_index);
            set_thread_realtime(tname, RT_PRIO_USB_READER);
            std::cout << "Starting async read for channel " << device_index
                 << " (Serial: " << dev_ptr->serial_number
                 << ", Physical device: " << dev_ptr->device_id << ")" << std::endl;
#if !HELD_STREAM_START
            wait_start_gate(dev_ptr);
#endif
            // A stop that lands before this point must not start streaming.
#ifdef _WIN32
            // read_async_supervised checks that too, and restarts a stream
            // that dies (see above)
            read_async_supervised(dev_ptr, device_index);
#else
            if (dev_ptr->running) {
                rtlsdr_read_async(dev_ptr->dev, rtlsdr_callback, dev_ptr, RTL_USB_BUF_COUNT, NUM_SAMPLES * 2);
            }
#endif
            // Ended without a stop request: this channel is down for good.
            if (dev_ptr->running && pipeline_running.load(std::memory_order_acquire) && global_running.load()) {
                const int down = usb_readers_down.fetch_add(1, std::memory_order_acq_rel) + 1;
                const int started = usb_readers_started.load(std::memory_order_acquire);
                std::cerr << "Channel " << device_index << " (Serial " << dev_ptr->serial_number
                          << "): USB stream ended (" << down << " of " << started << " channels down)" << std::endl;
                if (down >= started) {
                    std::cerr << "All USB streams are down (receiver unplugged or its USB hub re-enumerated) - "
                                 "exiting with status 1 so the supervisor restarts heimdall" << std::endl;
                    fatal_exit = true;
                    global_running = false;
                }
            }
            dev_ptr->async_exited.store(true, std::memory_order_release);
        });
    }

#if HELD_STREAM_START
    // Every FIFO was left held by init_rtlsdr_device(): start all streams
    // together once each reader has queued its transfers (the library waits
    // for that, at most STREAM_START_WAIT_MS; a reader later than that starts
    // late, and the drain's startup flush still pairs it by arrival).
    {
        rtlsdr_dev_t* held[NUM_DEVICES] = {};
        int n = 0;
        for (int i = 0; i < num_elements && n < NUM_DEVICES; i++)
            if (devices[i] && devices[i]->dev) held[n++] = devices[i]->dev;
        if (n > 0) {
            int done_us[NUM_DEVICES];
            const int rc = rtlsdr_release_fifos(held, n, STREAM_START_WAIT_MS, done_us);
            if (rc != 0)
                std::cerr << "USB streams: " << (rc == 1 ? "a reader was not ready in time - its stream started late"
                                                         : "releasing a USB buffer failed")
                          << " (" << rc << ")" << std::endl;
            // when each release completed (us after the first was sent): their
            // spread is about how far apart the streams started
            int lo = INT32_MAX, hi = INT32_MIN;
            std::string per;
            for (int i = 0; i < n; i++) {
                per += (i ? " " : "") + std::to_string(done_us[i]);
                if (done_us[i] < 0) continue;
                lo = std::min(lo, done_us[i]);
                hi = std::max(hi, done_us[i]);
            }
            std::cout << "USB streams released together: completed at " << per << " us (spread "
                      << (hi >= lo ? hi - lo : -1) << " us)" << std::endl;
        }
    }
#else
    {
        int readers = 0;
        for (int i = 0; i < num_elements; i++)
            if (devices[i] && devices[i]->dev) readers++;
        std::unique_lock<std::mutex> lk(start_gate.m);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(STREAM_START_WAIT_MS);
        while (start_gate.waiting < readers && global_running.load() &&
               start_gate.cv.wait_until(lk, deadline) != std::cv_status::timeout) {}
        if (start_gate.waiting < readers)
            std::cerr << "USB readers: " << start_gate.waiting << " of " << readers << " ready after "
                      << STREAM_START_WAIT_MS << " ms - starting them anyway" << std::endl;
    }
    open_start_gate();
#endif

    drain_thread = std::thread([]() { sample_processor(devices); });
    conversion_thread = std::thread([]() {
        conversion_worker(devices, tcp_data_server.get(), rtl_tcp_server.get());
    });

    compensation_threads.clear();
    for (int ch = 0; ch < num_elements; ch++) {
        if (ch != REF_CHANNEL) {
            compensation_threads.emplace_back(
                [ch]() { channel_lag_compensation_processor(ch, correlation_result); });
        }
    }
    pipeline_started.store(true, std::memory_order_release);
}

void stop_pipeline_threads() {
    pipeline_running.store(false, std::memory_order_release);

    // Cancel the async reads first: stops USB streaming and returns each
    // reader thread out of rtlsdr_read_async so the joins below terminate.
    // rtlsdr_cancel_async only acts on a RUNNING stream, so a cancel that
    // lands while a reader is still starting up (thread created, not yet in
    // rtlsdr_read_async) is lost and the join would hang forever. Keep
    // re-sending it until every reader thread reports it has exited.
    for (auto& device : devices) {
        if (device) device->running = false;
    }
#if !HELD_STREAM_START
    open_start_gate();
#endif
    const auto cancel_start = std::chrono::steady_clock::now();
    bool warned = false;
    for (;;) {
        bool all_exited = true;
        for (auto& device : devices) {
            if (!device || !device->async_thread.joinable() ||
                device->async_exited.load(std::memory_order_acquire)) continue;
            all_exited = false;
            // device_io_mutex: shutdown (release_hardware) may close handles
            std::lock_guard<std::recursive_mutex> io(device_io_mutex);
            if (device->dev) rtlsdr_cancel_async(device->dev);
        }
        if (all_exited) break;
        if (!warned && std::chrono::steady_clock::now() - cancel_start > std::chrono::seconds(2)) {
            std::cerr << "Pipeline stop: a USB reader has not exited after 2 s - still cancelling" << std::endl;
            warned = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (auto& device : devices) {
        if (device && device->async_thread.joinable()) device->async_thread.join();
    }

    // Drain/conversion block at most 100 ms in their queue waits and re-check
    // pipeline_running; compensation ticks every 20-50 ms.
    if (drain_thread.joinable()) drain_thread.join();
    if (conversion_thread.joinable()) conversion_thread.join();
    for (auto& t : compensation_threads) {
        if (t.joinable()) t.join();
    }
    compensation_threads.clear();

    // Nothing touches the queues now; drop everything in flight so no stale
    // set (possibly with a different channel count) survives into the restart.
    clear_l1_buffer();
    clear_l2_buffer();
}

void remember_num_elements(int n) {
    if (generic_rtlsdr()) return;  // the saved count is the KrakenSDR's
    // Save an explicit element-count choice even when it is already the live
    // count: started with -n 4 against a saved 5, picking 4 used to leave 5
    // saved (both the web path and the control port's "already active").
    if (settings::persisted_num_elements.load(std::memory_order_acquire) != n) {
        settings::persisted_num_elements.store(n, std::memory_order_release);
        settings::save();
    }
}

// Generic RTL-SDR mode: the dongles were opened once, by USB index - a
// reopen by serial can't tell same-serial dongles apart, and the count is
// what is attached (restart heimdall with -n to use fewer)
static const char* const GENERIC_NUM_ELEMENTS_ERR =
    "the element count is fixed with generic RTL-SDRs (every attached dongle, or -n at startup)";

bool reconfigure_num_elements_precheck(int new_n, std::string& err) {
    if (generic_rtlsdr()) {
        err = GENERIC_NUM_ELEMENTS_ERR;
        return false;
    }
    if (!pipeline_started.load(std::memory_order_acquire)) {
        err = "heimdall is still starting - retry in a moment";
        return false;
    }
    const int max_n = static_cast<int>(expected_serials.size());
    if (new_n < 2 || new_n > max_n) {
        err = "num_elements must be between 2 and " + std::to_string(max_n);
        return false;
    }
    const bool pipeline_down = !pipeline_running.load(std::memory_order_acquire);
    if (new_n == active_num_elements.load() && !pipeline_down) return true;  // no-op (saved)
    if (recovery_in_progress.load(std::memory_order_acquire)) {
        err = "recalibration in progress - retry once it completes";
        return false;
    }
    if (discrete_scanner.enabled.load() ||
        operating_mode.load() != OperatingMode::COHERENT) {
        err = "switch to coherent mode (stop the scanner / wideband / independent / sweep mode) first";
        return false;
    }
    if (reconfig_in_progress.load(std::memory_order_acquire)) {
        err = "a reconfiguration is already in progress";
        return false;
    }
    return true;
}

bool reconfigure_num_elements(int new_n, std::string& err) {
    if (generic_rtlsdr()) {
        err = GENERIC_NUM_ELEMENTS_ERR;
        return false;
    }
    if (!pipeline_started.load(std::memory_order_acquire)) {
        err = "heimdall is still starting - retry in a moment";
        return false;
    }
    const int max_n = static_cast<int>(expected_serials.size());
    if (new_n < 2 || new_n > max_n) {
        err = "num_elements must be between 2 and " + std::to_string(max_n);
        return false;
    }
    const int old_n = active_num_elements.load();
    // Pipeline down = an earlier reconfiguration failed AND its rollback
    // failed: every handle is closed. Any count, including the current one,
    // is then a retry that must reopen the devices, not a no-op.
    const bool pipeline_down = !pipeline_running.load(std::memory_order_acquire);
    if (new_n == old_n && !pipeline_down) {
        remember_num_elements(new_n);  // nothing to reopen, but an explicit choice
        return true;
    }

    if (recovery_in_progress.load(std::memory_order_acquire)) {
        err = "recalibration in progress - retry once it completes";
        return false;
    }
    if (discrete_scanner.enabled.load() ||
        operating_mode.load() != OperatingMode::COHERENT) {
        err = "switch to coherent mode (stop the scanner / wideband / independent / sweep mode) first";
        return false;
    }

    bool expected = false;
    if (!reconfig_in_progress.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        err = "a reconfiguration is already in progress";
        return false;
    }
    // A running lag shift stops before the handles are closed (registers 0)
    lag_shift_cancel("element-count change");
    lag_shift_note_synced();   // (reopened: new raw lags)

    if (pipeline_down) {
        std::cerr << "Reconfiguring: devices are closed after a failed reconfiguration - reopening "
                  << new_n << " elements, full recalibration follows" << std::endl;
    } else {
        std::cerr << "Reconfiguring from " << old_n << " to " << new_n
                  << " elements: stopping pipeline, reopening devices, full recalibration follows" << std::endl;
    }

    bool ok;
    {
        // Hold settings_mutex across the close/reopen so a concurrent retune
        // or gain change can't touch handles we are freeing. Command handlers
        // additionally refuse work while reconfig_in_progress is set.
        std::lock_guard<std::mutex> lock(settings_mutex);

        // Re-checked under the lock every mode change takes: a
        // set_operating_mode (or start_scanner) sent right after
        // set_num_elements could run between the 8092 precheck and the
        // flag above being set, and would otherwise have its tuners reopened
        // on the coherent tuning under it (a sweep, a wideband spread)
        if (discrete_scanner.enabled.load() || operating_mode.load() != OperatingMode::COHERENT) {
            err = "switch to coherent mode (stop the scanner / wideband / independent / sweep mode) first";
            reconfig_in_progress.store(false, std::memory_order_release);
            return false;
        }

        stop_pipeline_threads();

        // Every other handle user takes device_io_mutex, so nothing can touch
        // a handle while it is closed or being reopened. Taken only AFTER the
        // pipeline threads are joined (one may be waiting on it).
        {
            std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
            close_active_devices(devices);

            active_num_elements.store(new_n);
            ok = open_active_devices(devices);
            if (!ok && new_n == old_n) {
                // A retry of the current count: nothing different to roll back to.
                err = "failed to open devices for " + std::to_string(new_n) +
                      " elements - check USB connections and retry";
                reconfig_in_progress.store(false, std::memory_order_release);
                return false;
            }
            if (!ok) {
                // Roll back to the previous count (open_active_devices cleaned up
                // its partial handles). If even that fails, stay stopped rather
                // than run half-open.
                std::cerr << "Reconfiguration: failed to open " << new_n
                          << " devices, rolling back to " << old_n << std::endl;
                active_num_elements.store(old_n);
                if (!open_active_devices(devices)) {
                    err = "failed to open devices for " + std::to_string(new_n) +
                          " elements AND rollback to " + std::to_string(old_n) +
                          " failed - check USB connections, then select an element count "
                          "again to retry (or restart)";
                    reconfig_in_progress.store(false, std::memory_order_release);
                    return false;
                }
                err = "failed to open " + std::to_string(new_n) +
                      " devices (rolled back to " + std::to_string(old_n) + ")";
            }
        }

        // Rebuild the per-channel result state for the (possibly rolled-back)
        // element count BEFORE data flows again. Stale map entries for
        // now-inactive channels would otherwise leak into the correlation
        // message - its status array is sized num_elements*4, so a stale
        // higher channel writes past the end (heap corruption, observed as
        // "double free or corruption" on the first 5->4 reconfiguration) -
        // and would gate the phase machine on a channel that no longer
        // produces data. initialize_correlation_result() itself takes no
        // lock (startup has no threads); here the web timer's 2 Hz
        // build_correlation_message reads these fields under data_mutex, so
        // hold it across the clear+reinit.
        {
            std::lock_guard<std::mutex> rlock(correlation_result.data_mutex);
            correlation_result.lags.clear();
            correlation_result.peak_ratios.clear();
            correlation_result.phases.clear();
            correlation_result.amplitudes.clear();
            correlation_result.channel_states.clear();
            correlation_result.channel_zero_counts.clear();
            correlation_result.data_ready = false;
            initialize_correlation_result(correlation_result);
        }

        start_pipeline_threads();
    }

    // The RTL-TCP source channel may now be out of range.
    if (rtl_tcp_channel.load() >= active_num_elements.load()) {
        if (rtl_tcp_server) rtl_tcp_server->set_source_channel(0);
        else rtl_tcp_channel.store(0);
    }

    // Everything reopened: run the full startup-equivalent recalibration
    // through the coherence-recovery path (noise source on, lag+phase from
    // scratch). Clear any coherence event latched during the teardown first
    // so the watchdog runs a single recovery.
    // Manual calibration (--kerberos: an automatic noise-cal is never allowed,
    // antennas are connected; calibration mode manual): park in the
    // uncalibrated idle state instead; the user recalibrates.
    coherence_lost.store(false, std::memory_order_release);
    if (manual_cal_only()) {
        manual_enter_uncalibrated("element count changed", true);  // reopened: the noise source is off
    } else {
        force_recalibration.store(true, std::memory_order_release);
    }

    if (ok) {
        // An explicit user choice: remember it across restarts.
        settings::persisted_num_elements.store(new_n, std::memory_order_release);
        settings::save();
    }

    reconfig_in_progress.store(false, std::memory_order_release);
    return ok;
}
