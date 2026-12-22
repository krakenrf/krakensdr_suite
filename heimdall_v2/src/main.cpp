#include "core/types.hpp"
#include "core/config.hpp"
#include "core/logging.hpp"
#include "core/log_sanitize.hpp"
#include "core/settings.hpp"
#include "core/forward_comp.hpp"
#include "core/utils.hpp"
#include "sdr/sdr_init.hpp"
#include "sdr/sdr_pipeline.hpp"
#include "sdr/sdr_device.hpp"
#include "sdr/pipeline_control.hpp"
#include "sdr/downconverter.hpp"
#include "sdr/kerberos_gpio.hpp"
#include "sdr/sweep.hpp"
#include "dsp/correlation.hpp"
#include "dsp/compensation.hpp"
#include "net/tcp_data_server.hpp"
#include "net/tcp_control_server.hpp"
#include "net/rtl_tcp_server.hpp"
#include "web/web_server.hpp"
#include "web/html_loader.hpp"
#include "core/status_dashboard.hpp"
#include "core/platform.hpp"
#include "core/run_capture.hpp"
#include "core/version_info.hpp"
#include <algorithm>
#include <iostream>
#include <iomanip>
#include <csignal>
#include <thread>
#include <memory>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <unistd.h>

// Global state variables (definitions for extern declarations in types.hpp)
std::atomic<uint64_t> current_frequency{CENTER_FREQ};
std::atomic<int> current_gain{AUTO_GAIN_MODE ? -1 : GAIN};
std::atomic<bool> bias_tee_enabled{true};
std::atomic<uint32_t> antenna_bias_tee_mask{0};
std::atomic<int> rtl_tcp_channel{0};
std::atomic<bool> global_running{true};
std::atomic<bool> fatal_exit{false};
std::atomic<int> restart_exit_status{0};
std::atomic<OperatingMode> operating_mode{OperatingMode::COHERENT};
std::atomic<int> active_num_elements{NUM_DEVICES};  // Resolved in main(): -n flag > persisted setting > devices detected on USB

// Channel N = the device with USB serial expected_serials[N]. Overridden by
// --serials during argument parsing (before any thread starts); immutable after.
// The default list covers the full NUM_DEVICES ceiling so the element count can
// be raised up to 8 without --serials; a stock KrakenSDR only has 1000-1004
// attached, and the startup default counts what is actually present.
std::vector<std::string> expected_serials = {"1000", "1001", "1002", "1003",
                                             "1004", "1005", "1006", "1007"};
// KerberosSDR support (--kerberos): the older 4-channel hardware has no
// noise-source RF switch - the noise is coupled in through a directional
// coupler, so the antennas must be MANUALLY disconnected for a calibration to
// be valid. In this mode nothing ever turns the noise source on automatically:
// the system starts UNCALIBRATED, calibration runs only from the explicit
// recalibrate command (user confirms antennas are disconnected), a retune or
// gain change marks the calibration STALE instead of recalibrating, and a
// coherence loss flushes and drops back to UNCALIBRATED.
std::atomic<bool> kerberos_mode{false};
// --kerberos_sw: KerberosSDR modified with CKOVAL antenna switches on Pi
// GPIOs; implies kerberos_mode but restores automatic calibration (Phase 4).
std::atomic<bool> kerberos_sw_mode{false};
// Calibration completed at some frequency, but settings changed since (only
// meaningful in kerberos mode; cleared when a calibration converges).
std::atomic<bool> kerberos_cal_stale{false};
// --ext_noise: add-on array whose noise source is powered from the CH0 bias
// tee (see core/config.hpp)
std::atomic<bool> external_noise_mode{false};
// Generic RTL-SDR mode (see core/config.hpp): no KrakenSDR attached - run the
// attached RTL-SDRs as independent receivers. Decided once in main().
std::atomic<bool> generic_rtlsdr_mode{false};

std::atomic<bool> coherence_lost{false};
std::atomic<bool> recovery_in_progress{false};
std::atomic<uint32_t> coherence_event_count{0};
std::atomic<bool> force_recalibration{false};
std::atomic<bool> periodic_recal_enabled{PERIODIC_RECAL_DEFAULT_ENABLED != 0};
std::atomic<int> periodic_recal_minutes{PERIODIC_RECAL_DEFAULT_MINUTES};
std::atomic<uint32_t> periodic_recal_lag_fail_count{0};
std::atomic<uint32_t> periodic_recal_phase_fail_count{0};
std::atomic<bool> calibration_check_requested{false};
std::atomic<int> last_cal_check_result{0};
std::atomic<bool> cal_check_running{false};
std::atomic<float> last_cal_check_lag{0.0f};
std::atomic<float> last_cal_check_phase{0.0f};
WidebandConfig wideband_config;
DiscreteScannerConfig discrete_scanner;
SweepState sweep_state;

// Global variables
std::vector<std::unique_ptr<SDRDevice>> devices;
std::optional<PhaseCompensationData> phase_compensation = std::make_optional<PhaseCompensationData>();
std::mutex settings_mutex;
CorrelationResult correlation_result;
FFTProcessingControl fft_control;
PerBinCalibration per_bin_cal;

// TCP server instances
std::unique_ptr<TcpDataServer> tcp_data_server;
std::unique_ptr<TcpControlServer> tcp_control_server;
std::unique_ptr<RtlTcpServer> rtl_tcp_server;

// Signal handler: only async-signal-safe work - record the signal and clear
// the (lock-free) running flag. main() polls the flag, logs, and runs the
// orderly shutdown. (Closing the uWS timer / waking the loop here was unsafe:
// it frees memory and touches epoll state the web thread may be using, and
// main never needed the loop to exit - it _Exits after releasing the dongles.)
// On Windows it is called from a console control handler / the stop-event
// thread / a hidden window's session end (logoff, shutdown) instead
// (platform::install_stop_handler), with SIGINT, SIGBREAK or SIGTERM.
static volatile std::sig_atomic_t shutdown_signal = 0;
void signal_handler(int sig) {
    shutdown_signal = sig;
    global_running = false;
}

// TCP Status broadcaster
void tcp_status_broadcaster() {
    std::cout << "Starting TCP status broadcaster" << std::endl;

    while (global_running) {
        if (tcp_control_server) {
            tcp_control_server->broadcast_status();
        }
        settings::save_tuning_if_due();  // the last user tuning, once it has settled

        std::this_thread::sleep_for(std::chrono::milliseconds(500)); // 2 Hz status updates
    }
}

// Sleep up to `ms`, in short slices: false as soon as the scan is stopped,
// reconfigured or restarted (run_generation moved) or heimdall is exiting.
static bool scanner_wait(uint32_t ms, uint32_t generation) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (!global_running || !discrete_scanner.enabled.load() ||
            discrete_scanner.run_generation.load() != generation) return false;
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(
            std::chrono::milliseconds(20), end - std::chrono::steady_clock::now()));
    }
    return true;
}

// Discrete scanner thread - handles server-side frequency switching
void discrete_scanner_thread() {
    std::cout << "Discrete scanner thread started (inactive until enabled)" << std::endl;

    while (global_running) {
        // Check if scanner is enabled
        if (!discrete_scanner.enabled.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        // Get scanner configuration
        size_t num_groups = discrete_scanner.get_num_groups();
        if (num_groups == 0) {
            // No frequency groups configured, disable scanner
            discrete_scanner.enabled = false;
            std::cout << "Scanner disabled: no frequency groups configured" << std::endl;
            continue;
        }

        const uint32_t generation = discrete_scanner.run_generation.load();
        uint32_t dwell_time = discrete_scanner.dwell_time_ms.load();
        uint32_t settling_time = discrete_scanner.settling_time_ms.load();
        uint32_t current_index = discrete_scanner.current_group_index.load();

        // Get next frequency (index wrapped into the current list)
        uint64_t next_frequency = discrete_scanner.get_frequency(current_index, &current_index);
        if (next_frequency == 0) continue;  // list cleared meantime: re-checked above

        // STEP 1: Set retuning flag BEFORE changing frequency
        // This tells client to discard incoming data during settling
        discrete_scanner.retuning_in_progress.store(true, std::memory_order_release);

        // STEP 2: Flush all sample buffers BEFORE changing frequency
        // This removes any stale data that was captured at the old frequency
        // Critical: Without this, packets already in L1/L2 buffers get sent with
        // retuning_in_progress=true but contain old frequency data
        clear_l1_buffer();
        clear_l2_buffer();

        // Change frequency on all devices
        std::cout << "Scanner: Tuning to group " << current_index << ": "
                  << (next_frequency / 1e6) << " MHz (settling " << settling_time << "ms)" << std::endl;

        bool hop_cancelled = false;
        // Read before settings_mutex (state_mutex is never taken under it here)
        const bool cal_converged = get_phase_compensation_state() == PhaseCompensatorState::CONVERGED;
        {
            std::lock_guard<std::mutex> lock(settings_mutex);
            bool hop_ok = true;
            // Stopped / restarted during the flushes above (e.g. a signal lock
            // that already set its own frequency): don't retune over it
            if (!discrete_scanner.enabled.load() || discrete_scanner.run_generation.load() != generation) {
                hop_cancelled = true;
                hop_ok = false;
            } else if (wideband_config.enabled.load()) {
                // Wideband scan: update the tuner spread around this center
                setup_wideband_frequencies(next_frequency, devices);
            } else if (downconverter.enabled.load()) {
                // Wideband variant: tuners stay at the IF, hop the LO instead
                // (auto-switches mixer side / antenna ring if the hop needs it)
                hop_ok = wideband_retune_rf(next_frequency, devices);
                if (!hop_ok) std::cerr << "Scanner: LO hop to " << next_frequency / 1e6
                                       << " MHz failed - still on " << current_frequency.load() / 1e6 << " MHz" << std::endl;
            } else {
                // Coherent mode: set all tuners to same frequency. A tuner that
                // didn't take it (it used to be ignored) gets one retry; one
                // still off frequency is logged - the array is split until the
                // next hop.
                std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
                for (const auto& device : devices) {
                    if (!device || !device->dev) continue;
                    if (rtlsdr_set_center_freq(device->dev, static_cast<uint32_t>(next_frequency)) < 0 &&
                        rtlsdr_set_center_freq(device->dev, static_cast<uint32_t>(next_frequency)) < 0) {
                        std::cerr << "Scanner: channel " << device->index << " failed to tune to "
                                  << next_frequency / 1e6 << " MHz" << std::endl;
                    }
                }
            }
            if (hop_ok) {
                // The calibration belongs to the frequency it was made at: a
                // scan stopped elsewhere must not keep it as if valid.
                // Automatic mode recalibrates when the scan stops (the lag
                // driver watches scanner_cal_deferred); --kerberos marks it
                // STALE for the UIs, as a retune does.
                if (next_frequency != current_frequency.load()) {
                    if (!kerberos_manual_cal_only()) {
                        scanner_cal_deferred.store(true, std::memory_order_release);
                    } else if (cal_converged) {
                        kerberos_cal_stale.store(true, std::memory_order_release);
                    }
                }
                current_frequency = next_frequency;
                // The S2P forward correction is frequency dependent: follow the
                // hop (it stayed at the pre-scan frequency's value)
                if (forward_comp.enabled.load(std::memory_order_relaxed)) {
                    fwdcomp::recompute(static_cast<double>(next_frequency));
                }
            }
        }

        if (hop_cancelled) {
            if (!discrete_scanner.enabled.load())
                discrete_scanner.retuning_in_progress.store(false, std::memory_order_release);
            continue;
        }

        // Increment frequency change counter (this signals the client that frequency changed)
        discrete_scanner.frequency_change_counter.fetch_add(1, std::memory_order_release);

        // STEP 3: Wait for tuners to settle (RTL-SDR produces noise during retuning).
        const bool settled = scanner_wait(settling_time, generation);

        // STEP 4: Flush buffers AGAIN after settling to remove noisy settling data
        // The tuners produce garbage during the settling period
        clear_l1_buffer();
        clear_l2_buffer();

        // STEP 5: Clear retuning flag - tuners are now stable with clean data
        // Client will reset FFT and start accepting clean data. A settle cut
        // short by a reconfigure/restart leaves it set (the tuners are still
        // settling and the next hop follows at once) and skips the dwell;
        // only a stop clears it here.
        if (!settled) {
            if (!discrete_scanner.enabled.load())
                discrete_scanner.retuning_in_progress.store(false, std::memory_order_release);
            continue;
        }
        discrete_scanner.retuning_in_progress.store(false, std::memory_order_release);

        // Dwell on this frequency (subtract settling time from total dwell)
        uint32_t remaining_dwell = (dwell_time > settling_time) ? (dwell_time - settling_time) : 0;
        if (!scanner_wait(remaining_dwell, generation)) {
            continue;  // stopped / reconfigured / restarted: the new state sets the index
        }

        // Move to next frequency group (wrap around; get_frequency re-wraps
        // if the list was replaced during the dwell). Only for this run:
        // configure/start bump the generation BEFORE resetting the index, so
        // either this check sees the new run or its reset lands after us.
        uint32_t next_index = (current_index + 1) % std::max<size_t>(discrete_scanner.get_num_groups(), 1);
        {
            // Check + store under config_mutex, which configure/start hold
            // while bumping the generation and resetting the index
            std::lock_guard<std::mutex> cl(discrete_scanner.config_mutex);
            if (discrete_scanner.run_generation.load() == generation)
                discrete_scanner.current_group_index = next_index;
        }
    }

    std::cout << "Discrete scanner thread exiting" << std::endl;
}

// Hardware release for shutdown and late startup failures: cancel the async
// reads first (stops USB streaming and returns each reader thread out of
// rtlsdr_read_async), let any in-flight libusb completion callback drain, then
// close the dongles so they are clean for the next run. The workers only touch
// device QUEUES, never the librtlsdr handle, so closing here can't race them.
static void release_hardware() {
    // Wideband board MCU first: it takes a few ms, saves the last LO as the
    // power-on default (one Flash write per clean exit, none per retune) and
    // stops the telemetry poller.
    if (downconverter.enabled.load()) downconverter_close();
    // An element-count reconfiguration holds settings_mutex from closing the
    // handles until its new USB readers are running: wait for it, or this
    // closed handles a just-started reader was entering rtlsdr_read_async with
    // (use after free at exit). Bounded - a stuck holder must not hang the
    // exit - and never released: the process is about to _Exit, and a
    // reconfiguration starting after this must not reopen anything.
    // Windows ends the process about 5 s after its console window was closed
    // (or at logoff / shutdown): wait less there, so the noise source is still
    // switched off and the dongles closed within that time.
    const bool urgent = platform::stop_is_urgent();
    const auto lock_deadline = std::chrono::steady_clock::now() +
                               (urgent ? std::chrono::milliseconds(1500) : std::chrono::milliseconds(5000));
    while (!settings_mutex.try_lock()) {
        if (std::chrono::steady_clock::now() > lock_deadline) {
            std::cerr << "Shutdown: settings lock still held after " << (urgent ? "1.5" : "5")
                      << " s - releasing the devices anyway" << std::endl;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // Cancel, then wait (bounded) until every USB reader has left
    // rtlsdr_read_async, re-sending the cancel like stop_pipeline_threads: a
    // cancel is a no-op on a stream that hasn't started yet, so a reader just
    // starting up would otherwise enter read_async on a handle closed below.
    // Under device_io_mutex: after the 5 s timeout above a reconfiguration
    // may still be opening/closing handles.
    auto cancel_running = [](bool first) {
        std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
        bool all_exited = true;
        for (auto& device : devices) {
            if (!device) continue;
            if (first) device->running = false;
            if (!device->async_thread.joinable() || device->async_exited.load(std::memory_order_acquire)) continue;
            all_exited = false;
            if (device->dev) rtlsdr_cancel_async(device->dev);
        }
        return all_exited;
    };
    bool exited = cancel_running(true);
    const auto exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!exited && std::chrono::steady_clock::now() < exit_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        exited = cancel_running(false);
    }
    if (!exited) std::cerr << "Shutdown: a USB reader did not exit within 2 s" << std::endl;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // in-flight completions
    {
        // A web/control command or a noise-source switch still in flight must
        // not use a handle mid-close.
        std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
        // Switch the noise source off first: the fork's rtlsdr_close keeps the
        // bias-tee state, so stopping mid-calibration left the KrakenSDR noise
        // source powered for whatever software used the dongles next.
        // Unconditionally: opening the devices powers it without setting
        // bias_tee_enabled (e.g. a stop during an element-count change).
        set_bias_tee_all_devices(false, devices);
        for (auto& device : devices) {
            if (device && device->dev) {
                rtlsdr_close(device->dev);
                device->dev = nullptr;
            }
        }
    }

    // --kerberos_sw: leave the antenna switches pointing at the antennas (not
    // the noise source) and release the GPIO lines for the next run.
    kerberos_gpio_cleanup();
}

int main(int argc, char* argv[]) {
    // Windows console: UTF-8 output (degree signs, the dashboard's glyphs)
    // and QuickEdit off - a mouse click in a classic console window otherwise
    // pauses every thread that logs, the USB callbacks included. Restored on
    // every exit path (platform::fast_exit restores it itself). No-op on Linux.
    platform::console_init();
    std::atexit(platform::console_restore);
    // Windows: started from a shortcut or another folder, the cwd isn't
    // heimdall's folder - index.html, the settings file and the S2P folder
    // are all cwd-relative (run.sh cds there on Linux). No-op on Linux.
    platform::chdir_to_exe_dir_if_missing("index.html");
    // The version indicator (core/version_info.hpp, docs/dev/version.md) asks
    // git with core/run_capture
    appver::set_runner(run_capture);

    // Parse command line arguments
    int num_elements_cli = 0;  // 0 = not given on the command line
    bool serials_given = false;

    for (int i = 1; i < argc; i++) {
        const bool has_value = i + 1 < argc;
        if ((strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "--num-elements") == 0) && has_value) {
            char* end = nullptr;
            const long n = strtol(argv[++i], &end, 10);
            // -n 1 only in generic RTL-SDR mode (checked once that is decided)
            if (end == argv[i] || *end != '\0' || n < 1 || n > NUM_DEVICES) {
                std::cerr << "Error: -n must be between 2 and " << NUM_DEVICES << std::endl;
                return 1;
            }
            num_elements_cli = static_cast<int>(n);
        } else if (strcmp(argv[i], "--serials") == 0 && has_value) {
            serials_given = true;
            // Comma-separated USB serials, channel order. Replaces the default
            // KrakenSDR list so any set of dongles can form the array.
            expected_serials.clear();
            std::string list = argv[++i];
            size_t start = 0;
            while (start <= list.size()) {
                size_t comma = list.find(',', start);
                if (comma == std::string::npos) comma = list.size();
                std::string serial = list.substr(start, comma - start);
                if (!serial.empty()) expected_serials.push_back(serial);
                start = comma + 1;
            }
            if (expected_serials.size() < 2 || expected_serials.size() > NUM_DEVICES) {
                std::cerr << "Error: --serials needs 2-" << NUM_DEVICES
                          << " comma-separated serials (got " << expected_serials.size() << ")" << std::endl;
                return 1;
            }
        } else if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--wideband") == 0) {
            downconverter.enabled = true;
            wb_set_profile(WbVariant::KRAKEN_WB);
        } else if (strcmp(argv[i], "--wideband_2G4") == 0 || strcmp(argv[i], "--wideband-2G4") == 0 ||
                   strcmp(argv[i], "--wideband_2g4") == 0 || strcmp(argv[i], "--wideband-2g4") == 0) {
            downconverter.enabled = true;
            wb_set_profile(WbVariant::ARRAY_2G4);
            set_manual_if_vga_index(WB2G4_IF_VGA_MANUAL_IDX);   // low RF gain: keep the stream dithered
        } else if (strcmp(argv[i], "--kerberos") == 0) {
            kerberos_mode = true;
        } else if (strcmp(argv[i], "--kerberos_sw") == 0 || strcmp(argv[i], "--kerberos-sw") == 0) {
            kerberos_mode = true;
            kerberos_sw_mode = true;
        } else if (strcmp(argv[i], "--ext_noise") == 0 || strcmp(argv[i], "--ext-noise") == 0) {
            external_noise_mode = true;
        } else if (strcmp(argv[i], "--version") == 0) {
            // the suite's version (git of the work tree, ./VERSION or the
            // compiled-in one) - the text the web UI shows
            appver::resolve_now();
            std::cout << appver::describe() << std::flush;
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "Options:\n"
                      << "  -n, --num-elements <N>  Number of antenna elements to use (2 up to the\n"
                      << "                          serial-list length; default: all listed serials,\n"
                      << "                          or the value last set in the web UI)\n"
                      << "  --serials <s0,s1,...>   USB serials in channel order (default 1000,...,1007;\n"
                      << "                          up to " << NUM_DEVICES << " entries)\n"
                      << "  -w, --wideband          KrakenSDR Wideband variant: tuners parked at the "
                      << WB_VARIANT_IF_HZ / 1e6 << " MHz IF,\n"
                      << "                          retunes reprogram the built-in downconverter LO (moRFeus)\n"
                      << "  --wideband_2G4          Array-2400 (2.4 GHz downconverter array on a KrakenSDR):\n"
                      << "                          tuners at the " << WB2G4_IF_HZ / 1e6 << " MHz IF, LO = RF - IF,\n"
                      << "                          RF " << (WB2G4_IF_HZ + WB2G4_LO_MIN_HZ) / 1e6 << "-"
                      << (WB2G4_IF_HZ + WB2G4_LO_MAX_HZ) / 1e6 << " MHz; its noise source and RF switches\n"
                      << "                          on the CH0 GPIOs, the internal noise source stays off;\n"
                      << "                          R820T IF VGA step " << WB2G4_IF_VGA_MANUAL_IDX << " (low RF gain)\n"
                      << "  --kerberos              KerberosSDR: no noise-source RF switch (noise coupled\n"
                      << "                          via directional coupler). Manual calibration only -\n"
                      << "                          disconnect the antennas, then press Recalibrate in the\n"
                      << "                          web UI. No automatic recalibration ever runs\n"
                      << "  --kerberos_sw           KerberosSDR with CKOVAL antenna switches on Pi GPIOs:\n"
                      << "                          like --kerberos but calibration is automatic again\n"
#ifdef _WIN32
                      // a PC has no Pi header: kerberos_gpio_init fails, main falls back
                      << "                          (Raspberry Pi only - on Windows it runs as --kerberos)\n"
#endif
                      << "  --ext_noise             KrakenSDR + add-on antenna array with its own noise\n"
                      << "                          source, powered from the CH0 bias tee: calibration\n"
                      << "                          switches that bias tee; the internal noise source\n"
                      << "                          stays off\n"
                      << "  --version               Print the version (e.g. r294 \xC2\xB7 63a4917) and exit\n"
                      << "  -h, --help              Show this help message\n"
                      << "\n"
                      << "Without a KrakenSDR / KerberosSDR (fewer than 2 of the serials above attached)\n"
                      << "and without --serials / a hardware flag, heimdall runs whatever RTL-SDRs are\n"
                      << "attached (any serials, 1 to " << NUM_DEVICES << ") as independent receivers: no coherent\n"
                      << "mode, no calibration, no noise source or bias tee switching. -n caps how many\n"
                      << "open (1 allowed there).\n";
            return 0;
        } else {
            // Refuse anything else: a misspelt flag used to be ignored, so e.g.
            // a typo of --kerberos_sw started auto-calibration as a KrakenSDR
            // with the KerberosSDR's antennas connected.
            std::cerr << "Error: unknown or incomplete option '" << argv[i]
                      << "' (see " << argv[0] << " --help)" << std::endl;
            return 1;
        }
    }

    // --ext_noise is its own hardware: the Wideband board uses GPIO1-6 of the
    // channel-0 chip for its RF switches (GPIO1 is the CH0 bias tee here), and
    // a KerberosSDR has a different noise path altogether
    if (external_noise_mode.load() && (downconverter.enabled.load() || kerberos_mode.load())) {
        std::cerr << "Error: --ext_noise cannot be combined with --wideband or --kerberos(_sw)" << std::endl;
        return 1;
    }

    // --kerberos_sw needs the CKOVAL switch GPIOs before any calibration can
    // be allowed to run automatically. If they are unavailable (not a
    // Raspberry Pi, gpiochip inaccessible, pins claimed), fall back to plain
    // --kerberos: automatic calibration without antenna switching would
    // calibrate against live antenna signals.
    if (kerberos_sw_mode.load() && !kerberos_gpio_init()) {
        std::cerr << "--kerberos_sw: antenna switch GPIOs unavailable - falling back to"
                     " MANUAL calibration mode (--kerberos)" << std::endl;
        kerberos_sw_mode = false;
    }

    const int max_elements = static_cast<int>(expected_serials.size());
    if (num_elements_cli > max_elements) {
        std::cerr << "Error: -n " << num_elements_cli << " exceeds the " << max_elements
                  << "-entry serial list" << std::endl;
        return 1;
    }

    // Windows: the PC must not go to sleep while the receiver runs (it stops
    // the USB streams; ends with the process), and heimdall runs above normal
    // priority - libusb's USB completion threads can't be raised one by one,
    // and kraken_doa's DSP on the same PC must not delay them. No-ops on Linux.
    platform::keep_system_awake();
    platform::raise_process_priority();

    // Errors-only file logging: when stdout is NOT a terminal (output captured
    // to a logfile / journal), discard cout entirely so a deployment that runs
    // for years accumulates only stderr (errors) in its log - no routine
    // status, calibration or connection chatter. Interactive runs (TTY) are
    // unaffected, and HEIMDALL_VERBOSE_LOG=1 restores full output to files
    // for debugging. (Windows: isatty() is true for NUL, and a mintty / Git
    // Bash terminal is a pipe - platform::stdout_kind() tells them apart, and
    // such a terminal keeps the output: Pty.)
    if (platform::stdout_kind() == platform::StdoutKind::Redirected && !std::getenv("HEIMDALL_VERBOSE_LOG")) {
        static struct : std::streambuf {
            int overflow(int c) override { return traits_type::not_eof(c); }
            std::streamsize xsputn(const char*, std::streamsize n) override { return n; }
        } null_buf;
        std::cout.rdbuf(&null_buf);
    }
    // Everything logged from here on is terminal-safe: log lines carry
    // client-chosen strings (see core/log_sanitize.hpp).
    static SanitizingBuf san_out(std::cout.rdbuf(), 0), san_err(std::cerr.rdbuf(), 1);
    std::cout.rdbuf(&san_out);
    std::cerr.rdbuf(&san_err);

    // The version: resolved and logged ("Version: ...") by a background
    // thread that keeps it current for the web UI and the 8092 status (git
    // can take a second on a Pi's SD card - never on the startup path)
    appver::start();

    // Generic RTL-SDR mode (core/config.hpp): no KrakenSDR / KerberosSDR on
    // USB, so run whatever RTL-SDRs are attached as independent receivers
    // instead of failing. Only when nothing names the hardware: --serials or a
    // variant flag keeps the old failure, and so does a KrakenSDR with a dead
    // or busy channel (2+ factory serials attached, or 1 plus a dongle whose
    // serial can't be read - on Windows a dongle without the WinUSB driver).
    // Startup only, no hotplug.
    if (!serials_given && !kerberos_mode.load() && !downconverter.enabled.load() && !external_noise_mode.load()) {
        const RtlUsbInventory usb = survey_rtlsdr_usb();
        const bool kraken_like = usb.expected >= 2 || (usb.expected >= 1 && usb.unreadable >= 1);
        if (usb.total >= 1 && !kraken_like && count_expected_devices_present() < 2) {
            generic_rtlsdr_mode = true;
            bias_tee_enabled = false;   // no noise source: nothing is ever switched on
            std::cout << "Generic RTL-SDR mode: no KrakenSDR / KerberosSDR found (" << usb.expected
                      << " of the expected serials attached, " << usb.total
                      << " RTL-SDR(s) on USB) - running them as independent receivers; coherent mode, "
                         "calibration and the noise source are unavailable" << std::endl;
        }
    }
    if (num_elements_cli == 1 && !generic_rtlsdr()) {
        std::cerr << "Error: -n must be between 2 and " << NUM_DEVICES << std::endl;
        return 1;
    }

    // Lock the process's memory (core/utils, Linux only, best-effort like the
    // threads' SCHED_RR): before the dongles open and the USB reader / drain
    // threads start, so no page they touch can be swapped out under them.
    // MCL_FUTURE covers everything allocated after this call.
    lock_process_memory();

    // Load persisted runtime settings (e.g. per-bin EQ toggle, web-UI element
    // count) before any calibration starts, so a remembered "on" builds the
    // equalizer on the very first calibration.
    settings::load();

    // The last user tuning (settings::note_tuning), so a restart - e.g. the
    // supervisor after a crash - comes back where the array was, not at the
    // compiled-in CENTER_FREQ while the DoA client keeps running
    if (const uint64_t f = settings::persisted_frequency.load(); f > 0) {
        if (rf_frequency_valid(f)) {
            current_frequency = f;
            std::cout << "Settings: center frequency " << f / 1e6 << " MHz" << std::endl;
            // settings::load() built the forward correction at CENTER_FREQ
            if (forward_comp.enabled.load(std::memory_order_relaxed)) fwdcomp::recompute(static_cast<double>(f));
        } else {
            std::cerr << "Settings: saved center frequency " << f / 1e6
                      << " MHz is outside the tunable range - using the default" << std::endl;
        }
    }
    // Downconverter boards with a narrow band (--wideband_2G4): the compiled-in
    // CENTER_FREQ (or a frequency saved by another variant) can't be reached -
    // start in the board's band, or downconverter_init fails on it
    if (downconverter.enabled.load() && !rf_frequency_valid(current_frequency.load())) {
        uint64_t lo_hz, hi_hz;
        rf_frequency_range(lo_hz, hi_hz);
        const uint64_t f = wb_profile().id == WbVariant::ARRAY_2G4 ? WB2G4_DEFAULT_RF_HZ : (lo_hz + hi_hz) / 2;
        std::cerr << "Startup frequency " << current_frequency.load() / 1e6 << " MHz is outside the "
                  << wb_profile().label << " range (" << lo_hz / 1e6 << "-" << hi_hz / 1e6 << " MHz) - using "
                  << f / 1e6 << " MHz" << std::endl;
        current_frequency = f;
        if (forward_comp.enabled.load(std::memory_order_relaxed)) fwdcomp::recompute(static_cast<double>(f));
    }
    if (const int g = settings::persisted_gain.load(); g == -1 || (g >= 0 && g <= 500)) {
        current_gain = g;
    }

    // Resolve the startup element count: explicit -n wins, then the web-UI
    // choice persisted in the settings file, then however many of the expected
    // serials are actually attached (the default serial list covers the full
    // 8-channel ceiling, but a stock KrakenSDR has 5 dongles and a KerberosSDR
    // 4). Persisted values outside the current serial list (e.g. after a
    // shorter --serials) fall back rather than error.
    // KerberosSDR is 4-channel hardware: --kerberos pins the default to 4
    // (ignoring the persisted value and USB auto-detection, which could see 5
    // when simulating on a KrakenSDR); only an explicit -n overrides it.
    // Generic RTL-SDR mode: up to -n (else every attached dongle, to the
    // NUM_DEVICES ceiling); the open below sets the real count. The saved
    // element count belongs to the KrakenSDR and stays untouched.
    int num_elements = generic_rtlsdr() ? (num_elements_cli > 0 ? num_elements_cli : NUM_DEVICES)
                                        : num_elements_cli;
    if (num_elements == 0 && kerberos_mode.load()) {
        num_elements = std::min(4, max_elements);
        std::cout << "KerberosSDR mode: defaulting to " << num_elements
                  << " elements (override with -n)" << std::endl;
    }
    if (num_elements == 0) {
        const int persisted = settings::persisted_num_elements.load(std::memory_order_acquire);
        // The saved choice is used only if its dongles are attached: one
        // that died or was unplugged made every start fail ("not found on
        // USB") - the supervisor / systemd restart-looped and the web UI that
        // could change the setting never came up. Fall back to what's attached
        // for this run; the saved choice stays for when the dongle returns.
        const int present = (persisted >= 2 && persisted <= max_elements) ? count_expected_devices_present() : 0;
        if (persisted >= 2 && persisted <= max_elements && present >= persisted) {
            num_elements = persisted;
        } else if (persisted >= 2 && persisted <= max_elements && present >= 2) {
            num_elements = present;
            std::cerr << "Saved element count " << persisted << " but only " << present
                      << " expected dongles attached - starting with " << present
                      << " (the saved choice is kept)" << std::endl;
        } else {
            const int present = count_expected_devices_present();
            num_elements = std::clamp(present, 2, max_elements);
            std::cout << "Auto-detected " << present << " of the " << max_elements
                      << " expected devices on USB, starting with "
                      << num_elements << " elements" << std::endl;
        }
    }
    active_num_elements.store(num_elements);

    std::cout << "Heimdall Standalone - C++20 with uWebSockets + RAII FFT + TCP Multi-Channel Streaming + RTL-TCP (ENHANCED)\n"
         << "=========================================================================================================\n"
         << "Enhanced with TCP servers for FFT viewer integration and RTL-TCP compatible output\n"
         << "Modified for serial number-based RTL-SDR initialization\n"
         << "ENHANCED: RTL-TCP server with selectable source channel via web interface\n"
         << "MODULAR: Split into core, sdr, dsp, net, and web modules\n"
         << (generic_rtlsdr()
                 ? "Receivers: up to " + std::to_string(num_elements) + " generic RTL-SDRs (counted once opened)"
                 : "Active Elements: " + std::to_string(num_elements) + " (of " + std::to_string(max_elements) +
                       " configured)")
         << ", Reference: " << REF_CHANNEL
         << ", Samples: " << NUM_SAMPLES << "\n"
         << "Frequency: " << std::fixed << std::setprecision(1) << current_frequency.load()/1e6
         << " MHz, Sample Rate: " << SAMPLE_RATE/1e6 << " MSPS\n"
         << (downconverter.enabled.load()
                 ? std::string("Mode: ") + wb_profile().label + " downconverter variant (tuners at " +
                       std::to_string(static_cast<unsigned>(wb_profile().if_hz / 1000000)) +
                       " MHz IF, downconverter LO retuning)\n"
                 : std::string())
         << (kerberos_mode.load()
                 ? std::string("Mode: KerberosSDR (") +
                       (kerberos_sw_mode.load()
                            ? "CKOVAL antenna switches - automatic calibration)\n"
                            : "MANUAL calibration only - disconnect antennas, then Recalibrate)\n")
                 : std::string())
         << (external_noise_mode.load()
                 ? "Mode: EXTERNAL noise source (add-on array, powered from the CH0 bias tee)\n"
                 : "")
         << (generic_rtlsdr()
                 ? "Mode: GENERIC RTL-SDR (no KrakenSDR found) - independent receivers, opened by USB index;\n"
                   "      no coherent mode, no calibration, noise source / bias tees never switched\n"
                 : "")
         << "Web Server: http://localhost:" << WEB_PORT << " (uWebSockets)\n"
         << "RTL-TCP Port: " << RTL_TCP_PORT << " (Selectable channel via web UI)\n"
         << "TCP Data Port: " << TCP_DATA_PORT << " (Multi-channel IQ streaming)\n"
         << "TCP Control Port: " << TCP_CONTROL_PORT << " (JSON commands)\n"
         << "=========================================================================================================\n" << std::endl;
    
    // SIGINT, SIGTERM and SIGHUP (core/platform.cpp). SIGHUP too: tmux
    // kill-session (run.sh stop, the systemd unit's stop) and a closed
    // terminal deliver it - without a handler it killed heimdall outright,
    // skipping the dongle release and the KerberosSDR GPIO restore.
    // Windows has none of them: Ctrl+C / Ctrl+Break, the console window
    // closing and the launcher's stop event reach a console control handler
    // (signal(SIGINT) would be reset after the first Ctrl+C, and the second
    // killed heimdall in the middle of releasing the dongles).
    platform::install_stop_handler(signal_handler);

    // Live status dashboard. Take over the terminal BEFORE the (slow) device
    // init below so its progress shows on the loading screen; a background
    // thread renders it. The RAII guard restores the terminal on EVERY exit
    // path, including the early error returns below. No-op on a non-TTY, where
    // the plain scrolling logs are used instead.
    StatusDashboard::begin();
    struct DashboardGuard {
        std::thread th;
        bool stopped = false;
        void stop() {
            if (stopped) return;
            stopped = true;
            global_running = false;
            if (th.joinable()) th.join();
            StatusDashboard::end();  // restore terminal (idempotent)
        }
        ~DashboardGuard() { stop(); }
    } dash;
    if (StatusDashboard::active()) {
        dash.th = std::thread([]() {
            while (global_running) {
                StatusDashboard::render();
                for (int i = 0; i < 4 && global_running; i++)
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }

    // Startup failure once devices / server threads exist: release the
    // hardware and _Exit(1) like the normal shutdown. A plain return ran the
    // global destructors, and RtlTcpServer's joins a thread blocked in
    // accept() - so a busy 8091/8092 hung heimdall instead of exiting 1 (the
    // supervisor never restarted it), with the dongles left open.
    // (platform::fast_exit = _Exit; on Windows TerminateProcess - see the
    // end of main.)
    auto fail_startup = [&dash]() {
        dash.stop();
        release_hardware();
        std::cout.flush();
        std::cerr.flush();
        platform::fast_exit(1);
    };

    std::string html_content;
    if (!load_html_file(html_content)) {
        std::cerr << "Failed to load index.html" << std::endl;
        return 1;
    }
    
    // Wideband variant: pick the antenna ring for the STARTUP frequency before
    // the devices open - device init throws the RF path switches for
    // downconverter.array_select, which otherwise stayed at its default (outer)
    // until a later retune crossed a ring boundary: a startup RF >= 1 GHz
    // calibrated and ran on the wrong ring. (Retunes keep it in step via
    // wideband_retune_rf.)
    if (downconverter.enabled.load()) {
        downconverter.array_select.store(wb_ring_for_rf(current_frequency.load()));
    }

    if (!init_all_rtlsdr_devices(devices)) {
        std::cerr << "Device initialization failed" << std::endl;
        fail_startup();
    }
    // Generic RTL-SDR mode: the page's channel labels ({{SERIALS}}) are the
    // dongles just opened, not the KrakenSDR list it was loaded with (the web
    // server isn't running yet)
    if (generic_rtlsdr() && !load_html_file(html_content)) {
        std::cerr << "Failed to load index.html" << std::endl;
        fail_startup();
    }

    // KrakenSDR Wideband variant: the tuners were just parked at the IF; bring
    // up the downconverter LO for the startup RF before any data consumers
    // connect. Without its LO the wideband unit produces nothing useful, so a
    // missing moRFeus is fatal in this mode.
    if (downconverter.enabled.load()) {
        if (!downconverter_init(current_frequency.load())) {
#ifdef _WIN32
            // no hidraw: the moRFeus is a HID device on Windows' own driver
            std::cerr << "Downconverter initialization failed - is the moRFeus connected"
                         " (on Windows' HID driver - not replaced with WinUSB in Zadig)?" << std::endl;
#else
            std::cerr << "Downconverter initialization failed - is the moRFeus connected"
                         " (and /dev/hidraw* accessible)?" << std::endl;
#endif
            fail_startup();
        }
    }
    
    // Initialize correlation result with domain-specific setup
    initialize_correlation_result(correlation_result);

    // Generic RTL-SDR mode: independent mode from the start - before any
    // thread that could calibrate (or switch a GPIO) exists. Not saved as the
    // user's mode: a KrakenSDR plugged back in starts as it did before.
    if (generic_rtlsdr()) enter_generic_independent_mode(devices);

    // Start RTL-TCP server with default channel 0
    // Built locally and published only once started: the dashboard thread
    // already reads the global
    // (listen_error_detail: the reason on Windows, where "busy" isn't the
    // only one - "" on Linux)
    if (auto rtl = std::make_unique<RtlTcpServer>(0); rtl->start()) {
        rtl_tcp_server = std::move(rtl);
    } else {
        // An optional tap: a stock rtl_tcp on a spare dongle (the default
        // port 1234) must not keep the array from starting - that made the
        // supervisor restart-loop. Run without it.
        const int err = errno;
        std::cerr << "RTL-TCP: port " << RTL_TCP_PORT << " is busy" << listen_error_detail(err)
                  << " - running without the RTL-TCP tap" << std::endl;
    }
    
    // Start TCP servers
    tcp_data_server = std::make_unique<TcpDataServer>();
    tcp_control_server = std::make_unique<TcpControlServer>();
    
    if (!tcp_data_server->start()) {
        const int err = errno;
        std::cerr << "Failed to start TCP data server on port " << TCP_DATA_PORT << listen_error_detail(err) << std::endl;
        fail_startup();
    }
    
    if (!tcp_control_server->start()) {
        const int err = errno;
        std::cerr << "Failed to start TCP control server on port " << TCP_CONTROL_PORT << listen_error_detail(err)
                  << std::endl;
        fail_startup();
    }
    
    // Set up RTL-TCP server reference in control server
    tcp_control_server->set_rtl_tcp_server(rtl_tcp_server.get());
    
    std::cout << "\nStarting all processing threads..." << std::endl;

    web_thread = std::thread([&](){ web_server_main(correlation_result, fft_control); });
    std::thread correlation_processor_thread([](){ correlation_processor(correlation_result, fft_control); });
    std::thread tcp_status_thread(tcp_status_broadcaster);
    std::thread scanner_thread(discrete_scanner_thread);
    std::thread sweep_hop_thread(sweep_thread);   // hops only in sweep mode (sdr/sweep.cpp)
    std::thread coherence_watchdog_thread(coherence_watchdog);
    std::thread periodic_recal_thread([](){ periodic_calibration_monitor(correlation_result); });

    // --kerberos: start in the uncalibrated idle state instead of letting the
    // startup calibration run (with the antennas connected it would calibrate
    // against live signals). Data streams with identity compensation; the
    // user disconnects the antennas and presses Recalibrate in the web UI.
    if (kerberos_manual_cal_only()) {
        kerberos_enter_uncalibrated("startup");
    }

    // The saved wideband / independent / sweep mode (and independent mode's
    // per-tuner tuning; sweep mode's plan was loaded with the settings): a restart - e.g. the supervisor after a crash - comes back in
    // it instead of starting a calibration the user switched away from
    // (generic RTL-SDR mode entered its own mode above)
    if (!generic_rtlsdr()) restore_operating_mode(devices);

    // Device-touching threads (USB readers, drain, conversion, per-channel lag
    // compensation) are managed by pipeline_control so the runtime element-count
    // reconfiguration can stop and restart them without a process restart.
    start_pipeline_threads();

    std::cout << "System running - press Ctrl+C to stop" << std::endl;
    std::cout << "RTL-TCP clients can connect to localhost:" << RTL_TCP_PORT << " (Channel selectable via web interface)" << std::endl;
    std::cout << "Compatible with SDR#, SDR++, GQRX, CubicSDR, etc." << std::endl;
    std::cout << "FFT Viewer can connect to localhost:" << TCP_DATA_PORT << " (data) and localhost:" << TCP_CONTROL_PORT << " (control)" << std::endl;
    std::cout << "Use the web interface to select which RTL-SDR channel to stream via RTL-TCP" << std::endl;

    // Everything is up (devices open, servers running, calibration starting):
    // switch the dashboard from the loading screen to the full status view.
    StatusDashboard::mark_ready();

    // A 500 ms poll; on Windows a stop request ends the wait at once - after
    // the console window was closed (or at logoff / shutdown) the OS gives the
    // shutdown ~5 s in all
    while (global_running) {
        platform::wait_stop_request(500);
    }

    // Restore the terminal (stop + join the dashboard thread) before the
    // shutdown logs so they print normally on the restored screen.
    dash.stop();

    if (shutdown_signal) std::cout << "\nReceived signal " << shutdown_signal << ", shutting down..." << std::endl;
    else if (restart_exit_status.load()) std::cout << "\nRestart requested, shutting down..." << std::endl;
    else std::cout << "\nShutting down..." << std::endl;
    global_running = false;  // signal every worker loop to stop

    // Bulletproof shutdown: DO NOT join the worker threads. The uWebSockets
    // event loop never returns from run(), and other workers (and the TCP
    // server stop() calls) can block on their queues/condition variables, so
    // ANY join here risks hanging shutdown (which it did). Instead we release
    // just the RTL-SDR hardware and _Exit; the OS reclaims the threads, the
    // listening sockets (TCP ports) and all remaining handles on exit.
    release_hardware();

    // _Exit skips static/global destructors that the still-live worker threads
    // could otherwise race against during teardown. platform::fast_exit is
    // _Exit on Linux; on Windows TerminateProcess, since _Exit (ExitProcess)
    // runs every DLL's detach code there after killing the other threads -
    // a thread killed holding a lock that code needs would hang the exit.
    // a restart request (the control port's "restart") exits with the status
    // the supervisor restarts on; a signal that came as well still restarts -
    // the supervisor knows whether it was asked to stop
    const int status = fatal_exit.load() ? 1 : restart_exit_status.load();
    std::cout << "Heimdall shutdown complete." << (status > 1 ? " Exit status " + std::to_string(status) + " (restart)." : "")
              << std::endl;
    std::cout.flush();
    platform::fast_exit(status);
}