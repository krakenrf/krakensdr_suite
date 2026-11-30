#include "sdr_init.hpp"
#include "downconverter.hpp"
#include "kerberos_gpio.hpp"
#include "sdr_pipeline.hpp"   // signal_coherence_lost
#include "for_each_tuner.hpp"
#include "sweep.hpp"
#include "pipeline_control.hpp"   // reconfig_in_progress
#include "../core/config.hpp"
#include "../dsp/compensation.hpp"
#include "../core/settings.hpp"
#include "../core/logging.hpp"
#include "../core/forward_comp.hpp"
#include <rtl-sdr.h>
#include <iostream>
#include <algorithm>
#include <thread>
#include <system_error>
#include <vector>
#include <array>
#include <iomanip>
#include <optional>

// Serializes every librtlsdr handle operation outside the USB reader threads
// (tuning, gain, bias tee / noise source, GPIO switch banks) against each
// other and against the element-count reconfiguration's close/reopen. Without
// it a noise-source switch from the watchdog or periodic check could run on a
// handle the reconfiguration just closed (use-after-free), and two threads
// doing read-modify-write on the channel-0 GPIO register could lose each
// other's bits. Recursive: these helpers call one another (device open
// re-applies the antenna bias tees, a retune can throw the RF switches).
// Lock order: device_io_mutex is INNERMOST - settings_mutex and the phase
// machine's state_mutex may be held when taking it (noise-source switches run
// under state_mutex), but never take either while holding it.
std::recursive_mutex device_io_mutex;

// --ext_noise: power the add-on array's noise source (CH0 bias tee); below
static bool set_external_noise_power(bool on, const std::vector<std::unique_ptr<SDRDevice>>& devices);

// Forward declarations for functions defined elsewhere
extern void clear_l2_buffer();
extern std::atomic<size_t> l2_raw_cap;  // C5: runtime L2-raw depth cap (defined in sdr_pipeline.cpp)

// for_each_tuner (one by one on Windows, parallel threads elsewhere):
// for_each_tuner.hpp - shared with the sweep (sweep.cpp)

// Drag retunes (the fork's rtlsdr_set_center_freq_fast): a coherent or
// wideband scan retune while a drag is open - within FAST_TUNE_SETTLE_MS of
// the previous retune, or its tuners not finished yet (at most
// FAST_TUNE_DRAG_WINDOW_MS) - keeps
// the R820T's PLL autotune clock at 128 kHz. The full path switches it to
// 128 kHz before N / SDM and back to 8 kHz after the lock: 2 of the control
// transfers a drag step costs per tuner (5 on Windows, 6 on Linux - its
// dummy read before a tuner access; the tune bench with 5 tuners: Windows,
// one after another, 113 -> 73 ms; Raspberry Pi 5, in parallel, 15 -> 10 ms).
// The finish costs 2 per tuner (3 on Linux).
// The lock is still read on every step, so a failed step rolls back as
// before. finish_fast_retunes() puts the tuners back in the resting state of
// a full tune (lock read, then 8 kHz) FAST_TUNE_SETTLE_MS after the last
// retune (coherence watchdog), and before the noise source comes on for a
// calibration in any case (set_bias_tee_all_devices). The first retune of a
// drag, a step after the finish (slower stepping: the finish and the next
// step's 128 kHz write would cost more than the full path saves), and every
// other tuning path stay on the full path. Built against a fork without the
// call (an older Linux install, the Dockerfile's pin): full path only.
#ifdef RTLSDR_TUNE_KEEP_AUTOTUNE
// Not RTLSDR_TUNE_SPAN_AUTOTUNE (the 128 kHz write in the N / SDM one): on
// the Windows bench it saved only a drag's first step (73 -> 62 ms, 5
// tuners, measured with an earlier library); later steps cost the same
static constexpr int FAST_TUNE_FLAGS = RTLSDR_TUNE_KEEP_AUTOTUNE;
static constexpr int64_t FAST_TUNE_DRAG_WINDOW_MS = 1000;
static constexpr int64_t FAST_TUNE_SETTLE_MS = 400;
// a tuner may be in the drag state; the last coherent / wideband scan
// retune - both written under device_io_mutex
static std::atomic<bool> fast_tune_pending{false};
static std::atomic<int64_t> last_drag_retune_ns{0};

static int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// begin_retune_cooldown's early returns: only a coherent retune that runs the
// normal cooldown -> recalibration (not --kerberos manual mode, a discrete
// scan or a recovery) - and no downconverter (the tuners stay at the IF)
static bool fast_retune_allowed() {
    return operating_mode.load() == OperatingMode::COHERENT && !kerberos_manual_cal_only() &&
           !discrete_scanner.enabled.load() && !recovery_in_progress.load(std::memory_order_acquire) &&
           !downconverter.enabled.load();
}

// The wideband scan's drag steps (setup_wideband_frequencies): no calibration
// runs there, so only the discrete scanner's hops (seconds apart, each
// flushed and settled) and a recovery keep the full path
static bool fast_wideband_allowed() {
    return operating_mode.load() == OperatingMode::WIDEBAND_SCAN && !discrete_scanner.enabled.load() &&
           !recovery_in_progress.load(std::memory_order_acquire) && !downconverter.enabled.load();
}

// A drag step: decided under device_io_mutex, which the caller holds. Every
// retune counts as the drag's latest (the watchdog's finish waits for 400 ms
// without one); a fast one leaves its tuners pending
static bool drag_step(bool allowed) {
    const int64_t now = steady_now_ns();
    const int64_t since = now - last_drag_retune_ns.load();
    const bool fast = allowed && since < FAST_TUNE_DRAG_WINDOW_MS * 1000000 &&
                      (since < FAST_TUNE_SETTLE_MS * 1000000 || fast_tune_pending.load(std::memory_order_acquire));
    last_drag_retune_ns.store(now);
    if (fast) fast_tune_pending.store(true, std::memory_order_release);
    return fast;
}
#endif

// One tuner's retune: a drag step's fast path or the full one
static int retune_tuner(rtlsdr_dev_t* dev, uint32_t f, bool fast) {
#ifdef RTLSDR_TUNE_KEEP_AUTOTUNE
    if (fast) return rtlsdr_set_center_freq_fast(dev, f, FAST_TUNE_FLAGS);
#else
    (void)fast;
#endif
    return rtlsdr_set_center_freq(dev, f);
}

void finish_fast_retunes(const std::vector<std::unique_ptr<SDRDevice>>& devices, const char* why, bool only_if_quiet) {
#ifdef RTLSDR_TUNE_KEEP_AUTOTUNE
    if (!fast_tune_pending.load(std::memory_order_acquire)) return;
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    // re-checked under the lock: a retune or another finish may have run
    if (!fast_tune_pending.load(std::memory_order_acquire)) return;
    if (only_if_quiet && steady_now_ns() - last_drag_retune_ns.load() < FAST_TUNE_SETTLE_MS * 1000000)
        return;
    fast_tune_pending.store(false, std::memory_order_release);

    // 0 = done (no transfer for a tuner a full tune finished already); else
    // not locked / I/O error: that tuner again on the full path (lock check,
    // VCO current bump), retried once - at its own frequency (a mode switch
    // may have come in between), the array's / its place in the wideband
    // scan if a failed tune left it none
    std::vector<int> rc(devices.size(), 0);
    std::vector<char> fixed(devices.size(), 1);
    const OperatingMode mode = operating_mode.load();
    const uint32_t array_f = (mode == OperatingMode::COHERENT && !downconverter.enabled.load())
                                 ? static_cast<uint32_t>(current_frequency.load()) : 0;
    const bool scan = mode == OperatingMode::WIDEBAND_SCAN;
    for_each_tuner(devices.size(), [&devices, &rc, &fixed, array_f, scan](size_t i) {
        if (!devices[i] || !devices[i]->dev) return;
        rtlsdr_dev_t* dev = devices[i]->dev;
        rc[i] = rtlsdr_finish_tune(dev);
        if (rc[i] == 0) return;
        const uint32_t f = rtlsdr_get_center_freq(dev) ? rtlsdr_get_center_freq(dev)
                           : scan ? wideband_config.get_tuner_frequency(devices[i]->index) : array_f;
        fixed[i] = f != 0 && (rtlsdr_set_center_freq(dev, f) >= 0 || rtlsdr_set_center_freq(dev, f) >= 0);
    });
    bool lost = false;
    for (size_t i = 0; i < devices.size(); i++) {
        if (rc[i] == 0) continue;
        std::cerr << "SDR: channel " << devices[i]->index << (rc[i] == 1 ? " PLL not locked" : " I/O error")
                  << " at the end of a drag (" << why << ", " << rc[i] << ") - "
                  << (fixed[i] ? "retuned on the full path" : "full retune FAILED") << std::endl;
        if (!fixed[i]) lost = true;
    }
    if (lost) signal_coherence_lost("PLL not locked after a drag");
#else
    (void)devices; (void)why; (void)only_if_quiet;
#endif
}

std::string get_device_serial(int device_index, int* rc) {
    char manufacturer[256], product[256], serial[256];
    const int r = rtlsdr_get_device_usb_strings(device_index, manufacturer, product, serial);
    if (rc) *rc = r;
    if (r == 0) {
        return std::string(serial);
    }
    return "";
}

// Why a dongle can't be opened / read, for the messages below ("" = nothing
// to add). Windows: libusb reaches the dongles through WinUSB, which is
// exclusive - a dongle another program holds can't even be asked for its
// serial - and a dongle still on Windows' own DVB-T driver is listed but
// can't be opened at all (the usual first-run failure). Linux: "", its
// messages stay as they were.
static std::string usb_open_hint(int libusb_rc) {
#ifdef _WIN32
    switch (libusb_rc) {
        case -12:  // LIBUSB_ERROR_NOT_SUPPORTED
            return "no WinUSB driver - install it with Zadig (https://zadig.akeo.ie: Options > List All "
                   "Devices, then 'Bulk-In, Interface (Interface 0)' of each RTL2832U, USB ID 0BDA 2838)";
        case -3:   // LIBUSB_ERROR_ACCESS
            return "busy - opened by another program (SDR#, rtl_tcp, another heimdall)";
        case -4:   // LIBUSB_ERROR_NO_DEVICE
            return "unplugged";
        default:
            break;
    }
#else
    (void)libusb_rc;
#endif
    return "";
}

int count_expected_devices_present() {
    // How many of the expected serials are attached CONSECUTIVELY from the
    // first: N elements open serials 0..N-1, so with 1000-1003 and 1005
    // attached (1004 dead) only 4 can run - a plain count said 5 and the open
    // then failed on 1004.
    const int device_count = rtlsdr_get_device_count();
    std::vector<std::string> attached;
    for (int i = 0; i < device_count; i++) {
        const std::string serial = get_device_serial(i);
        if (!serial.empty()) attached.push_back(serial);
    }
    int leading = 0;
    for (const auto& want : expected_serials) {
        if (std::find(attached.begin(), attached.end(), want) == attached.end()) break;
        leading++;
    }
    return leading;
}

RtlUsbInventory survey_rtlsdr_usb() {
    RtlUsbInventory inv;
    inv.total = static_cast<int>(rtlsdr_get_device_count());
    for (int i = 0; i < inv.total; i++) {
        int rc = 0;
        const std::string serial = get_device_serial(i, &rc);
        if (rc != 0) inv.unreadable++;
        else if (std::find(expected_serials.begin(), expected_serials.end(), serial) != expected_serials.end())
            inv.expected++;
    }
    return inv;
}

// Generic RTL-SDR mode: a USB serial as shown in the web page / logs - any
// bytes from the dongle's EEPROM, and html_loader puts it into a JS string
// unescaped. Empty (unreadable or blank) shows as "-".
static std::string display_serial(const std::string& s) {
    std::string out;
    for (const char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        c == '-' || c == '_' || c == '.' || c == ':' || c == ' ';
        out += ok ? c : '?';
    }
    return out.empty() ? "-" : out.substr(0, 32);
}

static const char* tuner_name(rtlsdr_tuner t) {
    switch (t) {
        case RTLSDR_TUNER_E4000: return "E4000";
        case RTLSDR_TUNER_FC0012: return "FC0012";
        case RTLSDR_TUNER_FC0013: return "FC0013";
        case RTLSDR_TUNER_FC2580: return "FC2580";
        case RTLSDR_TUNER_R820T: return "R820T";
        case RTLSDR_TUNER_R828D: return "R828D";
        default: return "unknown";
    }
}

// Generic RTL-SDR mode's open (see init_all_rtlsdr_devices): by USB index,
// one after another, so a dongle that fails is simply skipped and the
// channels stay contiguous. devices is empty on entry.
static bool init_generic_rtlsdr_devices(std::vector<std::unique_ptr<SDRDevice>>& devices) {
    const int max_open = std::clamp(active_num_elements.load(), 1, NUM_DEVICES);
    const int count = static_cast<int>(rtlsdr_get_device_count());
    std::cout << "Generic RTL-SDR mode: " << count << " RTL-SDR(s) on USB, opening up to " << max_open
              << " by USB index" << std::endl;
    devices.reserve(static_cast<size_t>(max_open));
    std::vector<std::string> shown;
    for (int idx = 0; idx < count && static_cast<int>(devices.size()) < max_open; idx++) {
        int serial_rc = 0;
        const std::string serial = get_device_serial(idx, &serial_rc);
        const char* name = rtlsdr_get_device_name(idx);
        auto sdr = std::make_unique<SDRDevice>(idx, static_cast<int>(devices.size()), serial);
        if (!init_rtlsdr_device(sdr.get())) {
            if (sdr->dev) {
                rtlsdr_close(sdr->dev);
                sdr->dev = nullptr;
            }
            const std::string hint = usb_open_hint(serial_rc);
            std::cerr << "Generic RTL-SDR: USB device " << idx << " (" << (name ? name : "?") << ", serial "
                      << display_serial(serial) << ") could not be opened - skipped"
                      << (hint.empty() ? "" : " (" + hint + ")") << std::endl;
            continue;
        }
        std::cout << "Channel " << devices.size() << " -> USB device " << idx << " (" << (name ? name : "?")
                  << ", serial " << display_serial(serial) << ", tuner "
                  << tuner_name(rtlsdr_get_tuner_type(sdr->dev)) << ")" << std::endl;
        shown.push_back(display_serial(serial));
        devices.push_back(std::move(sdr));
    }
    if (devices.empty()) {
        std::cerr << "ERROR: generic RTL-SDR mode - none of the " << count
                  << " RTL-SDR(s) on USB could be opened. Cannot proceed." << std::endl;
#ifdef _WIN32
        std::cerr << "On Windows every dongle needs the WinUSB driver (Zadig, https://zadig.akeo.ie - "
                     "'Bulk-In, Interface (Interface 0)' of each RTL2832U, USB ID 0BDA 2838; a KrakenSDR's "
                     "dongles too) and must not be open in another program." << std::endl;
#endif
        return false;
    }
    // The channel list from now on: one entry per OPENED dongle (the vector
    // never changes shape after this; max element count == N here)
    expected_serials = shown;
    active_num_elements.store(static_cast<int>(devices.size()));
    std::cout << "Generic RTL-SDR mode: " << devices.size() << " independent receiver(s) open" << std::endl;
    return true;
}

std::vector<DeviceMapping> enumerate_devices_by_serial() {
    std::cout << "Enumerating RTL-SDR devices by serial number..." << std::endl;
    
    std::vector<DeviceMapping> mappings;
    for (size_t i = 0; i < expected_serials.size(); i++) {
        mappings.emplace_back(expected_serials[i], static_cast<int>(i));
    }
    
    int device_count = rtlsdr_get_device_count();
    std::cout << "Found " << device_count << " RTL-SDR devices" << std::endl;
    
    if (device_count == 0) {
#ifdef _WIN32
        // Windows lists a dongle whatever its driver: none at all = not
        // connected (the KrakenSDR needs its own power supply)
        std::cerr << "No RTL-SDR devices found! Check the USB cable and the KrakenSDR's power supply." << std::endl;
#else
        std::cerr << "No RTL-SDR devices found!" << std::endl;
#endif
        return mappings;
    }
    
    // Enumerate all devices and match by serial
    for (int dev_idx = 0; dev_idx < device_count; dev_idx++) {
        int serial_rc = 0;
        std::string device_serial = get_device_serial(dev_idx, &serial_rc);
        std::string device_name = rtlsdr_get_device_name(dev_idx);
        
        std::cout << "Device " << dev_idx << ": " << device_name;
        if (!device_serial.empty()) {
            std::cout << " (Serial: " << device_serial << ")";
        } else {
            const std::string hint = usb_open_hint(serial_rc);
            std::cout << " (No serial" << (hint.empty() ? "" : " - " + hint) << ")";
        }
        
        // Find matching expected serial
        auto mapping_it = std::find_if(mappings.begin(), mappings.end(),
            [&device_serial](const DeviceMapping& mapping) {
                return mapping.serial == device_serial;
            });
        
        if (mapping_it != mappings.end()) {
            mapping_it->physical_device_id = dev_idx;
            mapping_it->found = true;
            std::cout << " -> Channel " << mapping_it->channel_index;
        } else if (!device_serial.empty()) {
            std::cout << " -> NOT MAPPED (unexpected serial)";
        }
        std::cout << std::endl;
    }
    
    // Mapping summary (informational). The default serial list covers the
    // 8-channel ceiling, so serials beyond the array's size are normally
    // absent (a stock KrakenSDR has 5): that is not an error, and the old
    // stderr "ERROR: Not all expected devices found!" filled the errors-only
    // log on every start. Whether the channels actually being opened are
    // present is decided - and reported - by the caller.
    std::cout << "\nDevice mapping summary:" << std::endl;
    const int active = active_num_elements.load();
    for (const auto& mapping : mappings) {
        std::cout << "Channel " << mapping.channel_index << " (Serial " << mapping.serial << "): ";
        if (mapping.found) {
            std::cout << "✓ Found as device " << mapping.physical_device_id << std::endl;
        } else {
            std::cout << (mapping.channel_index < active ? "✗ NOT FOUND (needed)" : "- not attached (not needed)")
                      << std::endl;
        }
    }

    return mappings;
}

// Fix the R820T IF VGA (see R820T_IF_VGA_* in config.h). if_mode 10000 + index
// writes that VGA step and switches the RTL2832's AGC loop off
// (rtlsdr_vga_control in the fork); later gain calls keep it. Call after every
// gain-mode / gain change - an auto-gain switch would otherwise keep the manual
// index. Non-R820T tuners return -1 (no IF VGA to fix).
static int set_fixed_if_vga(rtlsdr_dev_t* dev, bool auto_gain) {
    // Generic RTL-SDR mode: a tuner without that VGA (E4000, FC001x, FC2580)
    // has nothing to fix - not a failed gain change. (A KrakenSDR's tuners are
    // all R820T: unchanged.)
    if (generic_rtlsdr()) {
        const rtlsdr_tuner t = rtlsdr_get_tuner_type(dev);
        if (t != RTLSDR_TUNER_R820T && t != RTLSDR_TUNER_R828D) return 0;
    }
    return rtlsdr_set_tuner_if_mode(dev, 10000 + (auto_gain ? R820T_IF_VGA_AUTO_IDX
                                                            : R820T_IF_VGA_MANUAL_IDX));
}

bool set_if_vga_all(int index, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    if (index < 0 || index > 15) return false;
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    bool ok = true;
    for (const auto& d : devices) {
        if (d && d->dev && rtlsdr_set_tuner_if_mode(d->dev, 10000 + index) < 0) ok = false;
    }
    std::cout << "IF VGA set to index " << index << " (" << (-12.0 + 3.5 * index)
              << " dB) on all open tuners" << (ok ? "" : " - some FAILED") << std::endl;
    return ok;
}

bool init_rtlsdr_device(SDRDevice* sdr) {
    std::cout << "Initializing Channel " << sdr->index << " using RTL-SDR device " << sdr->device_id 
         << " (Serial: " << sdr->serial_number << ")" << std::endl;
    
    if (const int open_rc = rtlsdr_open(&sdr->dev, sdr->device_id); open_rc < 0) {
        const std::string hint = usb_open_hint(open_rc);
        std::cerr << "Failed to open RTL-SDR device " << sdr->device_id << " for channel " << sdr->index
                  << (hint.empty() ? "" : " (" + hint + ")") << std::endl;
        return false;
    }
    
    // Verify serial number matches what we expect
#ifdef _WIN32
    // Windows: through the open handle. WinUSB is exclusive, so reading it by
    // index (a second open of the same dongle) failed and every channel
    // warned "Serial mismatch ... got " on every open.
    std::string actual_serial;
    {
        char manufacturer[256], product[256], serial[256];
        if (rtlsdr_get_usb_strings(sdr->dev, manufacturer, product, serial) == 0) actual_serial = serial;
    }
#else
    std::string actual_serial = get_device_serial(sdr->device_id);
#endif
    // (generic RTL-SDR mode opens by USB index: no serial to verify)
    if (!generic_rtlsdr() && actual_serial != sdr->serial_number) {
        std::cerr << "WARNING: Serial mismatch for device " << sdr->device_id 
             << " - expected " << sdr->serial_number << ", got " << actual_serial << std::endl;
    }
    
    // Return codes: a dongle left on the wrong sample rate or frequency breaks
    // coherence with no error anywhere else, so those (and the buffer reset
    // the async stream starts from) fail the init - the caller then closes
    // every handle it opened. The rest only warn: a gain, dithering or
    // bias-tee miss is visible, and calibration absorbs a gain mismatch.
    bool ok = true;
    auto check = [&](int rc, const char* what, bool fatal) {
        if (rc >= 0) return;
        std::cerr << "Channel " << sdr->index << " (Serial " << sdr->serial_number << "): "
                  << what << " failed (" << rc << ")" << (fatal ? "" : " - continuing") << std::endl;
        if (fatal) ok = false;
    };

    check(rtlsdr_set_dithering(sdr->dev, 0), "disabling dithering", false);
    check(rtlsdr_set_sample_rate(sdr->dev, SAMPLE_RATE), "setting the sample rate", true);
    // Wideband variant: every tuner is parked at the IF for good - the RF is
    // reached by programming the downconverter LO (current_frequency stays the
    // user-facing RF). Normal variant: tuners follow the RF directly.
    // Uses the RUNTIME frequency/gain (not the compile-time defaults): at
    // startup they are equal, and a runtime element-count reconfiguration
    // reopens devices at whatever the user had tuned.
    check(rtlsdr_set_center_freq(sdr->dev, downconverter.enabled.load()
                                               ? static_cast<uint32_t>(WB_VARIANT_IF_HZ)
                                               : static_cast<uint32_t>(current_frequency.load())),
          "setting the center frequency", true);
    const int gain_now = current_gain.load();
    check(rtlsdr_set_tuner_gain_mode(sdr->dev, gain_now < 0 ? 0 : 1), "setting the gain mode", false);
    if (gain_now >= 0) {
        check(rtlsdr_set_tuner_gain(sdr->dev, gain_now), "setting the gain", false);
    }
    check(set_fixed_if_vga(sdr->dev, gain_now < 0), "fixing the IF VGA gain", false);
    // -2 = already at this value (a freshly opened handle starts at 0)
    if (const int rc = rtlsdr_set_freq_correction(sdr->dev, 0); rc != -2)
        check(rc, "clearing the frequency correction", false);

#if ENABLE_BIAS_TEE
    // --kerberos: the noise source couples straight into the antenna path, so
    // it must stay off until an explicit manual calibration.
    // --ext_noise: the internal noise source stays off (forced: the fork keeps
    // the GPIO state across close/open); the add-on array's source is powered
    // from the CH0 bias tee once channel 0 is open (open_active_devices).
    // Generic RTL-SDR mode: no GPIO is ever written - GPIO0 is the ANTENNA
    // bias tee on an RTL-SDR Blog dongle (4.5 V on the antenna port).
    if (generic_rtlsdr()) {
        // nothing
    } else if (external_noise_mode.load(std::memory_order_relaxed))
        check(rtlsdr_set_bias_tee(sdr->dev, 0), "disabling the internal noise source", false);
    else if (!kerberos_manual_cal_only())
        check(rtlsdr_set_bias_tee(sdr->dev, 1), "enabling the noise source", false);
#endif

#ifdef RTLSDR_HAS_PREALLOC_ASYNC
    // Ask the fork for usbfs zero-copy transfer buffers (Linux; its default
    // since 3ad1746, only for a handle that makes this call) and map them
    // now. Mapped in rtlsdr_read_async instead, it delays each reader's first
    // transfer and the channels start skewed by thousands of samples, against
    // a lag range of +-NUM_SAMPLES. Returns 1 without zero-copy: the buffers
    // then stay per stream, as before. The RTL callback must keep copying
    // each buffer out in one go: on a Pi the mapped memory is slow to read
    // byte by byte (docs/dev/librtlsdr-fork.md, *Zero-copy USB buffers*).
    // (0 = zero-copy buffers mapped and kept, 1 = none: user-space buffers)
    const int prealloc_rc = rtlsdr_prealloc_async(sdr->dev, RTL_USB_BUF_COUNT, NUM_SAMPLES * 2);
    sdr->zero_copy.store(prealloc_rc == 0, std::memory_order_relaxed);
    if (prealloc_rc < 0)
        std::cerr << "Channel " << sdr->index << ": could not map the USB transfer buffers ahead of the stream"
                  << std::endl;
#else
    sdr->zero_copy.store(false, std::memory_order_relaxed);
#endif

#if HELD_STREAM_START
    // Empty the FIFO and keep it so until start_pipeline_threads() releases
    // every dongle's at once (see sdr_init.hpp). Not rtlsdr_reset_buffer():
    // its reset value STALLs transfers queued meanwhile.
    check(rtlsdr_set_fifo_hold(sdr->dev, 1), "holding the USB buffer", true);
#elif USB_RESET_ON_INIT
    check(rtlsdr_reset_buffer(sdr->dev), "resetting the USB buffer", true);
#endif

    if (!ok) {
        std::cerr << "Failed to initialize Channel " << sdr->index << " (Serial: "
                  << sdr->serial_number << ")" << std::endl;
        return false;
    }

    sdr->init_success = true;
    std::cout << "Successfully initialized Channel " << sdr->index << " (Serial: " << sdr->serial_number << ")" << std::endl;
    return true;
}

bool init_all_rtlsdr_devices(std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // One SDRDevice object per expected serial, created ONCE and kept for the
    // life of the process: the vector is iterated lock-free all over the
    // codebase (status dashboard, TCP status builders, correlation), so it is
    // never resized after this. Channels beyond the active element count keep
    // dev == nullptr; the runtime reconfiguration only closes/reopens handles
    // inside these objects.
    if (generic_rtlsdr()) return devices.empty() && init_generic_rtlsdr_devices(devices);
    if (devices.empty()) {
        devices.reserve(expected_serials.size());
        for (size_t i = 0; i < expected_serials.size(); i++) {
            devices.emplace_back(std::make_unique<SDRDevice>(
                -1, static_cast<int>(i), expected_serials[i]));
        }
    }
    return open_active_devices(devices);
}

bool open_active_devices(std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // Generic RTL-SDR mode opens once, by USB index (init_generic_rtlsdr_devices);
    // a reopen by serial would mix up dongles with the same serial. Its only
    // other caller, the element-count change, is refused there.
    if (generic_rtlsdr()) {
        std::cerr << "Device reopen is not available in generic RTL-SDR mode" << std::endl;
        return false;
    }
    // Defensive clamp: callers validate against the serial list, but an OOB
    // read of expected_serials here would be memory corruption, not an error.
    const int num_to_open = std::min({active_num_elements.load(),
                                      static_cast<int>(expected_serials.size()),
                                      static_cast<int>(devices.size())});

    std::cout << "Initializing " << num_to_open << " RTL-SDR devices using serial number mapping..." << std::endl;
    std::cout << "Expected serials for channels 0-" << (num_to_open - 1) << ": ";
    for (int i = 0; i < num_to_open; i++) {
        if (i > 0) std::cout << ", ";
        std::cout << expected_serials[i];
    }
    std::cout << std::endl << std::endl;

    // Get device mappings based on serial numbers (USB indices shift between
    // opens, so this runs on every open, not just at startup)
    auto mappings = enumerate_devices_by_serial();

    // Check if we have all required devices (only check the ones we need)
    std::string missing;
    for (int i = 0; i < num_to_open; i++) {
        if (!mappings[i].found)
            missing += (missing.empty() ? "" : ", ") + std::string("channel ") + std::to_string(i) +
                       " (serial " + mappings[i].serial + ")";
    }

    if (!missing.empty()) {
        std::cerr << "ERROR: " << num_to_open << " elements need serials " << expected_serials[0]
                  << ".." << expected_serials[num_to_open - 1] << ", but " << missing
                  << " not found on USB. Cannot proceed." << std::endl;
#ifdef _WIN32
        // Windows: a dongle without the WinUSB driver, or held by another
        // program, is listed without its serial (the "Device N" lines above)
        std::cerr << "On Windows every dongle of the array needs the WinUSB driver (Zadig, "
                     "https://zadig.akeo.ie - 'Bulk-In, Interface (Interface 0)' of each RTL2832U, "
                     "USB ID 0BDA 2838) and must not be open in another program." << std::endl;
#endif
        return false;
    }

    for (int i = 0; i < num_to_open; i++) {
        devices[i]->device_id = mappings[i].physical_device_id;
        std::cout << "Channel " << i << " -> Physical device " << mappings[i].physical_device_id
             << " (Serial: " << mappings[i].serial << ")" << std::endl;
    }

    // Initialize devices in parallel (Windows: one by one, see for_each_tuner)
    // char, not bool: vector<bool> packs results into shared words, so the
    // init threads' concurrent writes would race and could lose a result.
    std::vector<char> init_results(num_to_open, 0);

    for_each_tuner(static_cast<size_t>(num_to_open), [&init_results, &devices](size_t i) {
        init_results[i] = init_rtlsdr_device(devices[i].get());
    });

    bool all_success = std::all_of(init_results.begin(), init_results.end(), [](bool result) { return result; });

#if ENABLE_BIAS_TEE
    // Startup calibration runs with the noise source on (GPIO0 was set per
    // device in init_rtlsdr_device); on the Wideband variant the RF path
    // switches must also route it to the tuners, and on --kerberos_sw the
    // CKOVAL switches must disconnect the antennas. In manual --kerberos
    // mode the noise stayed off (see init_rtlsdr_device) so neither applies.
    if (all_success && !kerberos_manual_cal_only()) {
        wideband_set_noise_path(true, devices);
        kerberos_gpio_set_noise_path(true);
        if (external_noise_mode.load(std::memory_order_relaxed)) {
            std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
            set_external_noise_power(true, devices);
        }
        // The flag must match the hardware: after a REopen (element-count
        // change) it could still say off while the noise was physically on,
        // and anything deciding from it (shutdown, a flush-only recovery)
        // left the noise source powered
        bias_tee_enabled = true;
    }
#endif

    // Restore the persisted per-port antenna bias tee state (settings::load()
    // ran before device init and filled antenna_bias_tee_mask; the GPIOs can
    // only be driven once the channel-0 device is open).
    if (all_success && antenna_bias_tee_mask.load(std::memory_order_acquire) != 0)
        apply_antenna_bias_tees(antenna_bias_tee_mask.load(std::memory_order_acquire), devices);

    std::cout << "\nDevice initialization summary:" << std::endl;
    for (int i = 0; i < num_to_open; i++) {
        std::cout << (init_results[i] ? "✓" : "✗") << " Channel " << i
             << " (Serial: " << devices[i]->serial_number
             << ", Physical RTL-SDR #" << devices[i]->device_id << ")" << std::endl;
    }

    // A partial open must not leave stray handles behind (the caller may retry
    // with a different count or roll back).
    if (!all_success) close_active_devices(devices);

    return all_success;
}

void close_active_devices(std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // Callers must have joined the USB reader threads first (the handle is
    // freed here; a concurrent rtlsdr_read_async on it would be use-after-free).
#ifdef RTLSDR_TUNE_KEEP_AUTOTUNE
    // every handle gone: no drag state left to finish (a reopened handle
    // starts in the resting state)
    fast_tune_pending.store(false, std::memory_order_release);
#endif
    for (auto& device : devices) {
        if (device && device->dev) {
            rtlsdr_close(device->dev);
            device->dev = nullptr;
            device->init_success = false;
            std::cout << "Closed Channel " << device->index
                 << " (Serial: " << device->serial_number << ")" << std::endl;
        }
    }
}

void wideband_set_noise_path(bool noise_on, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    if (!downconverter.enabled.load()) return;
    // Every GPIO write here is a USB read-modify-write on the channel-0 handle.
    // Most callers already hold the (recursive) device lock; control-port
    // set_array did not, so it could interleave with a noise toggle into a
    // mixed switch pattern, or use the handle while a reconfiguration closed it.
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);

    // Unlike the standard KrakenSDR, whose directional-coupler network keeps
    // the noise source permanently coupled into every channel (GPIO0 merely
    // powers it), the Wideband board sits RF switches between the antenna
    // rings / noise source and the mixers, driven by GPIO1-6 of the channel-0
    // RTL2832U (v1's ctr_channel_serial_no = 1000). Powering the noise source
    // without also switching the RF path leaves the tuners looking at the
    // antennas - the channels then share no common signal and lag/phase
    // calibration can never converge. Patterns ported verbatim from the v1
    // heimdall_daq_fw wideband branch (rtl_daq.c, Copyright (C) 2018-2022
    // Tamas Peto, Carl Laufer, GPL-3.0-or-later): GPIO1/2 pick noise vs the
    // selected ring, GPIO3-6 are per-ring switch-tree constants.
    rtlsdr_dev_t* ctrl = nullptr;
    for (const auto& device : devices) {
        if (device && device->index == 0 && device->dev) {
            ctrl = device->dev;
            break;
        }
    }
    if (!ctrl) {
        std::cerr << "Wideband RF path: channel 0 device unavailable - cannot drive switch GPIOs" << std::endl;
        return;
    }

    static constexpr int NOISE_PATTERN[3][6] = {   // [array][gpio1..gpio6]
        {1, 0, 0, 0, 1, 0},   // outer ring
        {1, 0, 1, 1, 1, 1},   // center ring
        {1, 0, 0, 1, 0, 0},   // inner ring
    };
    static constexpr int ANTENNA_PATTERN[3][6] = {
        {0, 0, 0, 0, 1, 0},   // outer ring
        {1, 1, 1, 1, 1, 1},   // center ring
        {0, 1, 0, 1, 0, 0},   // inner ring
    };
    static constexpr const char* ARRAY_NAMES[3] = {"outer", "center", "inner"};

    const int array = std::clamp(downconverter.array_select.load(), 0, 2);
    const int* pattern = noise_on ? NOISE_PATTERN[array] : ANTENNA_PATTERN[array];

    bool ok = true;
    for (int gpio = 1; gpio <= 6; gpio++) {
        if (rtlsdr_set_bias_tee_gpio(ctrl, gpio, pattern[gpio - 1]) != 0) ok = false;
    }
    std::cout << "Wideband RF path: switched to " << (noise_on ? "noise source" : "antennas")
              << " (" << ARRAY_NAMES[array] << " ring)" << (ok ? "" : " - some GPIO writes FAILED")
              << std::endl;
}

// --ext_noise: the add-on array's noise source hangs off the CH0 antenna bias
// tee - GPIO1 of the channel-0 chip (the same GPIO apply_antenna_bias_tees
// drives for channel 0). Caller holds device_io_mutex (recursive).
static bool set_external_noise_power(bool on, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    for (const auto& device : devices) {
        if (device && device->index == 0 && device->dev) {
            const bool ok = rtlsdr_set_bias_tee_gpio(device->dev, 1, on ? 1 : 0) == 0;
            std::cout << "External noise source (CH0 bias tee): " << (ok ? (on ? "ON" : "OFF") : "FAILED") << std::endl;
            if (!ok) std::cerr << "External noise source: CH0 bias tee GPIO write failed" << std::endl;
            return ok;
        }
    }
    std::cerr << "External noise source: channel 0 device unavailable" << std::endl;
    return false;
}

// Checked standard-board GPIO0 OFF is deliberately distinct from the
// all-modes legacy noise switcher: external noise, Wideband RF switches and
// Kerberos GPIOs require different hardware confirmation contracts.
// Callers must not publish a successful calibration from a failed receipt.
NoiseOffReceipt set_standard_internal_noise_off_checked(
        const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    const int count = active_num_elements.load(std::memory_order_acquire);
    NoiseOffReceipt unsupported;
    unsupported.outcome = NoiseOffOutcome::UNSUPPORTED_PATH;
    unsupported.active_count = count;
#if ENABLE_BIAS_TEE
    if (generic_rtlsdr() ||
        operating_mode.load(std::memory_order_acquire) != OperatingMode::COHERENT ||
        kerberos_mode.load(std::memory_order_acquire) ||
        downconverter.enabled.load(std::memory_order_acquire) ||
        external_noise_mode.load(std::memory_order_acquire))
        return unsupported;

    const std::size_t max_expected =
        std::min(expected_serials.size(), static_cast<std::size_t>(NUM_DEVICES));
    auto result = checked_standard_noise_off(
        count, max_expected, devices.size(),
        [](std::size_t n, auto&& each) {
            for_each_tuner(n, each);  // parallel on Linux, serial on WinUSB
        },
        [&](std::size_t i) -> std::optional<int> {
            const auto& device = devices[i];
            if (!device || !device->dev ||
                !device->init_success.load(std::memory_order_acquire) ||
                device->index != static_cast<int>(i) ||
                device->serial_number != expected_serials[i])
                return std::nullopt;
            return rtlsdr_set_bias_tee(device->dev, 0);
        });

    // Extra active handles are not covered by the requested coherent count:
    // even if all selected GPIO writes succeed, the array is not confirmed OFF.
    // Read topology while device_io_mutex is held; never skip the active writes.
    if (count >= 2 && static_cast<std::size_t>(count) <= devices.size()) {
        std::size_t unexpected = 0;
        for (std::size_t i = static_cast<std::size_t>(count); i < devices.size(); ++i)
            if (devices[i] && devices[i]->dev) ++unexpected;
        record_unexpected_open_receivers(result, unexpected);
    }

    if (result.all_acknowledged()) {
        bias_tee_enabled.store(false, std::memory_order_release);
        std::cout << "Noise GPIO0 OFF: acknowledged on all " << count
                  << " active standard receivers" << std::endl;
    } else {
        std::cerr << "Noise GPIO0 OFF: not confirmed ("
                  << noise_off_outcome_name(result.outcome) << ")"
                  << ", unexpected open outside set="
                  << result.unexpected_open_receivers << std::endl;
        for (const auto& channel : result.channels) {
            if (!channel.present || channel.driver_rc != 0) {
                std::cerr << "  slot " << channel.slot << ": "
                          << (channel.present ? "driver rc " +
                                  std::to_string(channel.driver_rc)
                                              : "handle/identity unavailable")
                          << std::endl;
            }
        }
        // Keep bias_tee_enabled as-is: a request is not evidence of OFF.
    }
    return result;
#else
    (void)devices;
    return unsupported;  // GPIO0 is disabled at compile time; no write receipt.
#endif
}

void set_bias_tee_all_devices(bool enable, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // Generic RTL-SDR mode: there is no noise source, and GPIO0 is the antenna
    // bias tee on an RTL-SDR Blog dongle - never written, either way. The flag
    // stays off, so no calibration stage can ever advance.
    if (generic_rtlsdr()) {
        bias_tee_enabled = false;
        return;
    }
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    // Every calibration switches the noise source on through here (cooldown
    // expiry, recovery, periodic check, scanner resume, BIAS_TEE_ENABLE):
    // tuners a drag left in its fast state are put back in the resting one
    // first - normally the coherence watchdog did that already. Outside
    // ENABLE_BIAS_TEE too: the calibration runs without GPIO control as well.
    if (enable) finish_fast_retunes(devices, "noise source on", false);
#if ENABLE_BIAS_TEE
    // --ext_noise: the KrakenSDR's own noise source (GPIO0) stays OFF - the
    // add-on array's noise source, on the CH0 bias tee, is switched instead
    const bool ext = external_noise_mode.load(std::memory_order_relaxed);
    const bool internal_on = enable && !ext;
    std::cout << "Bias Tee: " << (internal_on ? "Enabling" : "Disabling") << " on all devices..." << std::endl;
    // The noise-source GPIO (a GPIO register read + write per dongle, ~1.8 ms
    // each on a Pi 5) through for_each_tuner: in parallel on Linux, where
    // begin_retune_cooldown re-asserts noise-off on every retune: 5 dongles
    // one after another 18.3 ms of a 28.7 ms drag step, in parallel 3.8 ms
    // of 14.4 (Pi 5, 2026-10-19); one by one on Windows. Each call touches only its own handle; this thread holds
    // device_io_mutex for all of them (the workers take no lock), so no other
    // rtlsdr call reaches these handles meanwhile. Results per slot, logged
    // here afterwards (no output from the workers): 1 = ok, 0 = failed,
    // -1 = no device in that slot.
    std::vector<int> bias_ok(devices.size(), -1);
    for_each_tuner(devices.size(), [&devices, &bias_ok, internal_on](size_t i) {
        const auto& device = devices[i];
        if (device && device->dev)
            bias_ok[i] = (rtlsdr_set_bias_tee(device->dev, internal_on ? 1 : 0) == 0) ? 1 : 0;
    });
    for (size_t i = 0; i < devices.size(); i++) {
        if (bias_ok[i] < 0) continue;
        const auto& device = devices[i];
        std::cout << "Bias Tee: Ch" << device->index << " (Serial " << device->serial_number << ") "
             << (bias_ok[i] ? (internal_on ? "ON" : "OFF") : "FAILED") << std::endl;
    }
    if (ext) set_external_noise_power(enable, devices);
    // Wideband variant: GPIO0 only powers the noise source; the RF switches
    // must also be thrown or the tuners keep looking at the antennas.
    wideband_set_noise_path(enable, devices);
    // --kerberos_sw: the CKOVAL antenna switches (Pi GPIOs) must disconnect
    // the antennas while the noise source is on - the KerberosSDR couples the
    // noise in via a directional coupler, not an RF switch. No-op unless the
    // switch GPIOs were claimed at startup.
    kerberos_gpio_set_noise_path(enable);
    bias_tee_enabled = enable;
    // Anchor the phase-cal settle gate to the moment the noise source comes ON. Only on
    // ENABLE: a retune turns it on just before measuring, so the gate then waits out the
    // in-flight pre-noise USB samples and the tuner AGC ramp. Startup turns the bias tee on per-device in
    // init_rtlsdr_device() (not via this function), so noise_on_ns stays 0 there and the
    // startup calibration is never gated (the noise has been on through lag cal already).
    if (enable && phase_compensation) {
        phase_compensation->noise_on_ns.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count(),
            std::memory_order_relaxed);
    }
#else
    // No GPIO control in this build, but the calibration stages gate on this
    // flag (noise "on" = measuring): track the requested state, or every
    // recalibration after startup stalled until the 120 s abort
    std::cout << "Bias Tee: Control disabled in config" << std::endl;
    bias_tee_enabled = enable;
#endif
}

// The channels' bits of a mask (bit N = channel N, NUM_DEVICES of them)
static constexpr uint32_t ALL_CHANNEL_BITS = NUM_DEVICES >= 32 ? ~0u : ((1u << (NUM_DEVICES % 32)) - 1);
// GPIO1-7 of the channel-0 chip: an 8th channel has no bias tee GPIO
static constexpr uint32_t BIAS_TEE_GPIO_BITS = 0x7Fu;

std::string apply_antenna_bias_tees(uint32_t mask, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // Generic RTL-SDR mode: GPIO1-7 of a generic dongle drive nothing known
    // (the per-port bias tees are KrakenSDR hardware) - never written. The
    // saved mask is the KrakenSDR's and stays as it is.
    if (generic_rtlsdr()) {
        if (mask) std::cerr << "Bias tees: not available with generic RTL-SDRs (KrakenSDR hardware)" << std::endl;
        return std::string("Antenna bias tees ") + GENERIC_NO_GPIO_REASON;
    }
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    // One GPIO per OPEN channel (GPIO ch+1 on the channel-0 chip) - the RTL2832
    // only has GPIO0-7, so never sweep the compile-time ceiling here.
    // devices holds one slot per EXPECTED serial (8 by default); only the
    // first active_num_elements are open.
    const int nch = std::min(active_num_elements.load(), static_cast<int>(devices.size()));
    // Only the OPEN channels take the new value; the others keep their stored
    // bit. Trimming the mask to the open channels lost the removed channels'
    // setting for good on a count shrink (or on any web-UI change made while
    // fewer channels were open - the UI only shows the open ones).
    const uint32_t open_bits = (nch >= 32) ? ~0u : ((1u << nch) - 1);
    mask = (mask & open_bits) | (antenna_bias_tee_mask.load(std::memory_order_acquire) & ~open_bits);
    // An 8th channel has no GPIO (there is no GPIO8): its bit used to be
    // stored, and reported as on, while nothing was switched
    mask &= BIAS_TEE_GPIO_BITS;

    // --ext_noise: the CH0 bias tee powers the add-on array's noise source and
    // is switched by calibration only - not a per-port antenna bias tee
    const bool ext = external_noise_mode.load(std::memory_order_relaxed);
    if (ext && (mask & 1u)) {
        std::cerr << "Bias tees: CH0 is reserved for the external noise source (--ext_noise) - ignored" << std::endl;
        mask &= ~1u;
    }

    if (downconverter.enabled.load()) {
        // On the Wideband board GPIO1-6 of the channel-0 chip drive the RF
        // path switches (see wideband_set_noise_path); there are no per-port
        // antenna bias tees to control.
        if (mask) std::cerr << "Bias tees: not available on the Wideband variant "
                               "(GPIO1-6 drive the RF path switches)" << std::endl;
        antenna_bias_tee_mask.store(0, std::memory_order_release);
        return "Antenna bias tees not available on the Wideband variant (GPIO1-6 drive the RF path switches)";
    }

    rtlsdr_dev_t* ctrl = nullptr;
    for (const auto& device : devices) {
        if (device && device->index == 0 && device->dev) {
            ctrl = device->dev;
            break;
        }
    }
    if (!ctrl) {
        std::cerr << "Bias tees: channel 0 device unavailable - cannot drive GPIOs" << std::endl;
        return "Antenna bias tees: channel 0 device unavailable - cannot drive the GPIOs";
    }

    bool ok = true;
    for (int ch = ext ? 1 : 0; ch < nch && ch + 1 <= 7; ch++) {
        if (rtlsdr_set_bias_tee_gpio(ctrl, ch + 1, (mask >> ch) & 1) != 0) ok = false;
    }
    antenna_bias_tee_mask.store(mask, std::memory_order_release);

    std::cout << "Bias tees:";
    for (int ch = 0; ch < nch; ch++) {
        if (ext && ch == 0) { std::cout << " Ch0=noise"; continue; }
        std::cout << " Ch" << ch << "=" << (((mask >> ch) & 1) ? "ON" : "off");
    }
    std::cout << std::endl;
    if (!ok) {
        std::cerr << "Bias tees: some GPIO writes FAILED" << std::endl;
        return "Antenna bias tees: some GPIO writes failed";
    }
    return "";
}

std::string request_antenna_bias_tees(uint32_t mask, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // Generic RTL-SDRs: nothing written, nothing saved (the saved mask is the KrakenSDR's)
    if (generic_rtlsdr()) return std::string("Antenna bias tees ") + GENERIC_NO_GPIO_REASON;
    std::string err = apply_antenna_bias_tees(mask & ALL_CHANNEL_BITS, devices);
    settings::save();  // remember across restarts (the Wideband variant's cleared mask too, as before)
    return err;
}

bool antenna_bias_tees_available() {
    return !generic_rtlsdr() && !downconverter.enabled.load();
}

uint32_t antenna_bias_tee_reserved_mask() {
    return ((external_noise_mode.load(std::memory_order_relaxed) ? 1u : 0u) | ~BIAS_TEE_GPIO_BITS) & ALL_CHANNEL_BITS;
}

uint32_t antenna_bias_tees_in_effect() {
    return antenna_bias_tees_available() ? antenna_bias_tee_mask.load(std::memory_order_acquire) : 0u;
}

bool wideband_retune_rf(uint64_t rf_hz, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    // Mixer side follows the frequency: keep the current side (it may be a
    // user preference, e.g. low for image dodging) as long as it can reach
    // the RF and the retune stays on one side of WB_SIDE_CROSSOVER_HZ,
    // otherwise auto-select (current_frequency is still the RF being left).
    // The side is committed only once the LO write succeeds, so a failed
    // retune leaves side, LO and spectral-inversion correction consistent.
    const MixerSide side = downconverter_side_for_retune(downconverter.side.load(), current_frequency.load(), rf_hz);
    if (side != downconverter.side.load()) {
        if (!downconverter_set_side(side, rf_hz)) return false;
        std::cout << "Wideband: mixer side auto-selected " << mixer_side_name(side)
                  << " for RF " << rf_hz / 1e6 << " MHz" << std::endl;
    } else if (!downconverter_apply_rf(rf_hz)) {
        return false;
    }

    // Antenna ring follows the frequency (outer < 1 GHz, center < 2.5 GHz,
    // inner above): throw the RF switches when crossing a boundary. The
    // caller's normal retune cooldown -> phase-recal covers the path change.
    const int ring = wb_ring_for_rf(rf_hz);
    if (ring != downconverter.array_select.load()) {
        downconverter.array_select.store(ring);
        wideband_set_noise_path(bias_tee_enabled.load(), devices);
        static const char* RING_NAMES[3] = {"outer", "center", "inner"};
        std::cout << "Wideband: antenna ring auto-selected " << RING_NAMES[ring]
                  << " (" << ring << ") for RF " << rf_hz / 1e6 << " MHz" << std::endl;
    }
    return true;
}

void rf_frequency_range(uint64_t& min_hz, uint64_t& max_hz) {
    if (downconverter.enabled.load()) {
        downconverter_rf_union_range(min_hz, max_hz);
    } else {
        min_hz = RTL_TUNER_MIN_HZ;
        max_hz = RTL_TUNER_MAX_HZ;
    }
}

bool rf_frequency_valid(uint64_t rf_hz) {
    uint64_t min_hz, max_hz;
    rf_frequency_range(min_hz, max_hz);
    return rf_hz >= min_hz && rf_hz <= max_hz;
}

bool update_sdr_settings(uint64_t frequency, int gain, const std::vector<std::unique_ptr<SDRDevice>>& devices,
                         SdrUpdateResult* result) {
    SdrUpdateResult local;
    SdrUpdateResult& res = result ? *result : local;
    res = SdrUpdateResult{};
    // every return: the settings in place now (read under settings_mutex
    // except on the first, unlocked return - no retune happened there)
    auto done = [&res](bool changed) {
        res.frequency = current_frequency.load();
        res.gain = current_gain.load();
        return changed;
    };

    if (frequency > 0 && !rf_frequency_valid(frequency)) {
        uint64_t min_hz, max_hz;
        rf_frequency_range(min_hz, max_hz);
        std::cerr << "SDR: rejecting frequency " << frequency / 1e6 << " MHz (tunable range "
                  << min_hz / 1e6 << " - " << max_hz / 1e6 << " MHz)" << std::endl;
        frequency = 0;
        res.frequency_out_of_range = true;
        if (gain == -999) return done(false);
    }

    std::lock_guard<std::mutex> lock(settings_mutex);
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);

    const uint64_t prev_frequency = current_frequency.load();
    const int prev_gain = current_gain.load();

    // The settings already in place: no-op - no hardware write (a PLL rewrite
    // can move a tuner's phase) and no recalibration. Any REAL change is
    // applied AND reported as changed: the old 1 kHz dead band retuned every
    // tuner (or, on the Wideband variant, switched antenna ring at a boundary)
    // without triggering the recalibration.
    // Independent mode: this sets EVERY tuner (each may differ from the
    // common value), so no shortcut there.
    const bool independent = operating_mode.load() == OperatingMode::INDEPENDENT;
    if (!independent) {
        if (frequency == prev_frequency) frequency = 0;
        if (gain == prev_gain) gain = -999;
    }
    // Sweep mode: the plan sets the tuners' frequencies (set_sweep); a gain
    // change sets every tuner (the common gain). Checked under
    // settings_mutex, which every mode change holds. The refusal is logged at
    // most every 10 s (a page may keep sending its frequency).
    const bool sweep = operating_mode.load() == OperatingMode::SWEEP;
    if (sweep && frequency > 0) {
        static int64_t last_log_ms = -100000;
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now_ms - last_log_ms >= 10000) {
            last_log_ms = now_ms;
            std::cerr << "SDR: retune to " << frequency / 1e6 << " MHz refused in sweep mode (set_sweep sets the "
                         "frequencies)" << std::endl;
        }
        frequency = 0;
        res.sweep_refused = true;
    }
    if (frequency == 0 && gain == -999) return done(false);
    if (sweep) sweep_note_tuner_change();  // the stream is invalid until the next settle + flush

    std::cout << "SDR: Updating settings - ";
    if (frequency > 0) std::cout << "Freq: " << frequency/1e6 << " MHz ";
    if (gain == -1) std::cout << "Gain: AUTO mode";
    else if (gain >= 0) std::cout << "Gain: " << gain/10.0 << " dB";
    std::cout << std::endl;

    // Wideband variant: a frequency change is an LO reprogram; the tuners stay
    // parked at the IF (no per-device retune, no PLL resettle). Gain changes
    // still go to the tuners below.
    const bool wb_variant = downconverter.enabled.load();
    if (wb_variant && frequency > 0 && !wideband_retune_rf(frequency, devices)) {
        std::cerr << "SDR: LO retune to " << frequency / 1e6 << " MHz failed - frequency unchanged" << std::endl;
        frequency = 0;
        res.lo_retune_failed = true;
        if (gain == -999) return done(false);
    }
    const bool tune_tuners = !wb_variant && frequency > 0;

    // A drag step takes the fast path (see FAST_TUNE_FLAGS). Decided and done
    // under device_io_mutex (held since the top), which is what keeps a
    // calibration off tuners still in the drag state: a recovery sets
    // recovery_in_progress before its set_bias_tee_all_devices(true), which
    // takes this mutex and finishes them first.
    bool fast = false;
#ifdef RTLSDR_TUNE_KEEP_AUTOTUNE
    if (tune_tuners && !independent) fast = drag_step(fast_retune_allowed());
#endif

    // Apply to every open tuner in parallel - each RTL-SDR has independent PLL
    // settling time, so this costs max(latency) rather than N*latency. Records
    // frequency and gain success per device (char, not vector<bool>: packed
    // bits would make the threads' writes race).
    auto apply_all = [&](uint64_t f, int g, bool fast_path, std::vector<char>& f_ok, std::vector<char>& g_ok) {
        f_ok.assign(devices.size(), 1);
        g_ok.assign(devices.size(), 1);
        for_each_tuner(devices.size(), [f, g, fast_path, &devices, &f_ok, &g_ok](size_t i) {
                if (!devices[i] || !devices[i]->dev) return;
                rtlsdr_dev_t* dev = devices[i]->dev;
                if (f > 0 && retune_tuner(dev, static_cast<uint32_t>(f), fast_path) < 0) f_ok[i] = 0;
                if (g == -999) return;
                bool ok = (g == -1) ? rtlsdr_set_tuner_gain_mode(dev, 0) >= 0
                                    : rtlsdr_set_tuner_gain_mode(dev, 1) >= 0 && rtlsdr_set_tuner_gain(dev, g) >= 0;
                if (set_fixed_if_vga(dev, g == -1) < 0) ok = false;
                g_ok[i] = ok;
        });
    };
    auto failed_channels = [&](const std::vector<char>& f_ok, const std::vector<char>& g_ok) {
        std::string list;
        for (size_t i = 0; i < devices.size(); i++) {
            if (devices[i] && devices[i]->dev && (!f_ok[i] || !g_ok[i])) {
                list += (list.empty() ? "" : ", ") + std::to_string(devices[i]->index);
            }
        }
        return list;
    };

    std::vector<char> f_ok, g_ok;
    apply_all(tune_tuners ? frequency : 0, gain, fast, f_ok, g_ok);
    if (sweep) sweep_note_tuner_change_done();   // the settle runs from the end of the writes
    if (operating_mode.load() != OperatingMode::COHERENT) {
        note_tuners_changed_outside_coherent();
        // (a frequency here sets every tuner: equal counts)
        if (tune_tuners)
            for (const auto& d : devices) if (d && d->dev) note_tuner_retuned(d->index);
    }

    // A partial failure used to be silent: the other tuners sat at the new
    // settings while the state (and the 8091 packets) reported the old ones,
    // and calibration then ran on the split array. Put every tuner back on the
    // previous settings instead, so the array stays coherent, and still report
    // a change so the caller recalibrates (the PLLs were rewritten).
    const std::string failed = failed_channels(f_ok, g_ok);
    res.failed_channels = failed;
    if (independent) {
        // No common array to keep together: record what each tuner took
        if (!failed.empty())
            std::cerr << "SDR: settings change failed on channel(s) " << failed << std::endl;
        for (size_t i = 0; i < devices.size(); i++) {
            if (!devices[i] || !devices[i]->dev) continue;
            const int idx = devices[i]->index;
            if (tune_tuners && f_ok[i]) wideband_config.set_tuner_frequency(idx, static_cast<uint32_t>(frequency));
            if (gain != -999 && g_ok[i]) wideband_config.tuner_gains[idx] = gain;
        }
        if (frequency > 0) current_frequency = frequency;
        if (gain != -999) current_gain = gain;
        settings::note_tuning(frequency > 0 ? current_frequency.load() : 0, gain);
        settings::note_mode();
    } else if (!failed.empty()) {
        std::cerr << "SDR: settings change failed on channel(s) " << failed
                  << " - restoring the previous settings on every tuner" << std::endl;
        std::vector<char> rf_ok, rg_ok;
        // (the full path: it also ends this step's drag state)
        apply_all(tune_tuners ? prev_frequency : 0, gain != -999 ? prev_gain : -999, false, rf_ok, rg_ok);
        if (sweep) sweep_note_tuner_change_done();
        const std::string still = failed_channels(rf_ok, rg_ok);
        res.rolled_back = still.empty();
        res.restore_failed = !still.empty();
        res.restore_failed_channels = still;
        if (!still.empty() && sweep) {
            // no coherence to recover in sweep mode (the tuners hop apart);
            // returning to coherent re-tunes and recalibrates every tuner
            std::cerr << "SDR: restoring the previous gain also failed on channel(s) " << still << std::endl;
        } else if (!still.empty()) {
            std::cerr << "SDR: restoring the previous settings also failed on channel(s) " << still
                      << " - tuners inconsistent, forcing a coherence recovery" << std::endl;
            signal_coherence_lost("retune rollback failed");
        }
        // The Wideband LO part (if any) did succeed - only the tuners were restored
        if (wb_variant && frequency > 0) current_frequency = frequency;
    } else {
        if (frequency > 0) current_frequency = frequency;
        if (gain != -999) current_gain = gain;
        // sweep mode: the 8091 header carries each tuner's gain (the sweep
        // sets it per hop) - every tuner took the common gain now (still
        // under the flag: _change_done above only restarted the settle)
        if (sweep && gain != -999)
            for (const auto& d : devices)
                if (d && d->dev) wideband_config.tuner_gains[d->index] = gain;
        settings::note_tuning(frequency > 0 ? current_frequency.load() : 0, gain);  // saved once stable
    }

    // Re-interpolate the S2P forward correction at the new center frequency so
    // the differential insertion phase tracks retunes. Cheap (a handful of
    // interpolations + atomic stores) and only when forward comp is enabled.
    if (current_frequency.load() != prev_frequency &&
        forward_comp.enabled.load(std::memory_order_relaxed)) {
        fwdcomp::recompute(static_cast<double>(current_frequency.load()));
    }

    return done(true);
}

void handle_settings_change() {
    // Wideband scan / independent: no phase calibration exists to redo (the
    // phase stages skip those modes), so switching the noise source on here
    // would leave it injected. Returning to coherent recalibrates anyway.
    if (operating_mode.load() != OperatingMode::COHERENT) return;

    // Discrete scanner hopping: a calibration can't converge across hops and
    // would inject the noise source into the scanned data - recalibrate once
    // the scan stops (begin_retune_cooldown has the same rule).
    if (discrete_scanner.enabled.load() && !kerberos_manual_cal_only()) {
        scanner_cal_deferred.store(true, std::memory_order_release);
        std::cout << "System: settings changed during a discrete scan - recalibration deferred" << std::endl;
        return;
    }

    // --kerberos: a settings change may not trigger the noise-source phase
    // recal (antennas are connected). Keep the current compensation applied -
    // approximately valid for small changes - and mark it STALE so both UIs
    // warn the user to recalibrate manually.
    if (kerberos_manual_cal_only()) {
        if (get_phase_compensation_state() == PhaseCompensatorState::CONVERGED) {
            kerberos_cal_stale.store(true, std::memory_order_release);
            std::cerr << "KerberosSDR: settings changed - calibration is STALE. "
                         "Disconnect antennas and press Recalibrate." << std::endl;
        }
        recovery_settings_changed("Settings change");  // a manual recal running
        return;
    }

    // If a full coherence recovery is in flight, skip the phase-only recal. It
    // assumes lag is still CONVERGED and jumps straight to MEASURING_INITIAL_PHASE
    // - but recovery has reset lag to MEASURING, so this would measure/apply phase
    // on un-lag-corrected data and could latch a bad calibration as "recovered".
    // The in-flight full recovery already recalibrates lag+phase at the current
    // frequency, so the settings change is covered.
    if (recovery_in_progress.load(std::memory_order_acquire)) {
        recovery_settings_changed("Settings change");
        return;
    }

    std::cout << "System: Settings changed - doing phase-only recalibration (skipping lag calibration)" << std::endl;

    // C5: phase recal starting - tighten the L2-raw cap (restored on CONVERGED).
    l2_raw_cap.store(L2_RAW_CAL_MAX, std::memory_order_relaxed);

    // Enable bias tee for phase calibration
    set_bias_tee_all_devices(true, devices);
    
    if (phase_compensation) {
        std::lock_guard<std::mutex> lock(phase_compensation->state_mutex);
        // Skip directly to phase measurement - lag calibration remains valid for settings
        // changes. The settle gate is anchored by set_bias_tee_all_devices(true) above.
        // Also drops the per-bin equalizer (must be re-measured for the new settings).
        reset_phase_state_locked(PhaseCompensatorState::MEASURING_INITIAL_PHASE);
    }

    // Keep device lag compensation states as CONVERGED - don't reset them for settings changes
    for (const auto& device : devices) {
        if (device) {
            std::lock_guard<std::mutex> lock(device->compensation_mutex);
            // Only reset initial calibration flag to allow bias tee disable after phase convergence
            device->compensation.initial_calibration_complete = false;
            // Keep lag state as CONVERGED - don't reset to MEASURING for settings changes
            if (device->compensation.state == LagCompensatorState::CONVERGED) {
                std::cout << "Keeping Channel " << device->index << " lag state as CONVERGED (settings change)" << std::endl;
            }
        }
    }
    
    clear_l2_buffer();
    
    {
        std::lock_guard<std::mutex> lock(fft_control.control_mutex);
        fft_control.fft_enabled = true;
        fft_control.auto_disabled = false;
        fft_control.user_override = false;
    }
}

// Wideband mode functions
// The calibration in force when the wideband scan started (guarded by
// settings_mutex, held by set_wideband_mode). Only --kerberos needs it: leaving
// the scan may not run the automatic noise-source recal there, so a manual
// calibration is put back instead of being thrown away.
static bool wb_entry_converged = false;
static bool wb_entry_per_bin = false;
static uint64_t wb_entry_freq = 0;
// A tuner was retuned or its gain changed since coherent mode was left: a
// PLL / gain rewrite can move a tuner's phase, so --kerberos must not put the
// manual calibration back as valid (it is restored STALE). Every
// non-coherent mode sets it: the wideband scan's spread, an independent
// tuner, a sweep hop, a gain change (note_tuners_changed_outside_coherent).
static std::atomic<bool> tuners_changed_outside_coherent{false};
// Sweep mode was used since coherent mode was left: its ~20 L1 flushes a
// second may have slipped a channel by a packet - the way back to coherent
// re-pairs the streams first (set_operating_mode)
static bool repair_after_sweep = false;
// The mode being left, for the log lines of the way back to coherent
static const char* leaving_mode_name = "wideband scan";

void note_tuners_changed_outside_coherent() {
    tuners_changed_outside_coherent.store(true, std::memory_order_release);
}

// PLL writes per tuner since coherent mode was left. Measured 2026-11-20
// (docs/dev/operating-modes.md, *Sweep mode*, finding 8): a full-path retune
// shifts that tuner's sample stream against the others' (~2 samples a
// retune), so after unequal counts the lags are unknown - the way back to
// coherent then re-acquires every channel's lag (the full recalibration)
// instead of the phase-only one. Not with a library that defines
// RTLSDR_NO_STREAM_SLIP (no retune drops a sample; the cause was the lock
// check's 3-register read, 2026-11-21): the counts are then only logged.
static std::atomic<uint32_t> retunes_outside_coherent[NUM_DEVICES];

void note_tuner_retuned(int tuner) {
    if (tuner >= 0 && tuner < NUM_DEVICES) retunes_outside_coherent[tuner].fetch_add(1, std::memory_order_relaxed);
    note_tuners_changed_outside_coherent();
}

// whether the open tuners were retuned unequally often since coherent mode was left
static bool retunes_unequal() {
    const int n = std::min(active_num_elements.load(), NUM_DEVICES);
    for (int i = 1; i < n; i++)
        if (retunes_outside_coherent[i].load() != retunes_outside_coherent[0].load()) return true;
    return false;
}

// Leaving coherent mode: park the calibration (settings_mutex held). Shared
// by the wideband scan and independent mode - no calibration runs in either.
static void park_calibration_locked(const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // No calibration runs during the scan: the steady-state L2-raw cushion
    // (C5) - one interrupted here kept the tight calibration cap for the
    // whole scan (more whole-set drops / 8091 gaps)
    l2_raw_cap.store(L2_RAW_MAX, std::memory_order_relaxed);
    // Reset phase calibration state to prevent eigenvalue calculations during wideband
    // This prevents race condition where calibration was in progress when wideband enabled.
    // Deliberately NOT reset_phase_state_locked(): this parks the machine but keeps the
    // applied compensation vector (and counters it doesn't list) as they were.
    if (phase_compensation) {
        std::lock_guard<std::mutex> ph_lock(phase_compensation->state_mutex);
        PhaseCompensatorState old_state = phase_compensation->state;
        wb_entry_converged = (old_state == PhaseCompensatorState::CONVERGED);
        wb_entry_per_bin = per_bin_cal.ready.load(std::memory_order_acquire);
        wb_entry_freq = current_frequency.load();
        tuners_changed_outside_coherent.store(false, std::memory_order_release);
        for (auto& c : retunes_outside_coherent) c.store(0, std::memory_order_relaxed);
        phase_compensation->state = PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION;
        phase_compensation->compensation_applied = false;
        phase_compensation->convergence_count = 0;
        phase_compensation->stable_nonzero_count = 0;
        // Stop applying the per-bin equalizer: it was designed for the
        // coherent tuning, and during the scan every tuner sits at a
        // different frequency. (It stayed applied to the scan data.)
        phase_compensation->per_bin_measured = false;
        phase_compensation->fold_after_eq = false;
        per_bin_cal.ready.store(false, std::memory_order_release);

        // If we interrupted active calibration, turn off bias tee
        // The scan never uses the noise source, and nothing turns it off
        // later (the phase stages, recovery and the periodic monitor all
        // stand down in scan mode). Switch it off whenever it is on -
        // including WAITING_FOR_LAG_COMPLETION (startup lag calibration,
        // coherence recovery, element-count recal) and a CONVERGED machine
        // mid periodic-check, which used to leave it injected for the whole
        // scan.
        if (bias_tee_enabled.load()) {
            std::cout << "Mode: noise source on when leaving coherent mode (phase state "
                      << static_cast<int>(old_state) << ") - switching it off" << std::endl;
            set_bias_tee_all_devices(false, devices);
        }
    }

    // Disable FFT processing during wideband mode
    {
        std::lock_guard<std::mutex> fft_lock(fft_control.control_mutex);
        fft_control.fft_enabled = false;
        fft_control.auto_disabled = true;
    }

    std::cout << "Mode: Phase calibration reset to idle state" << std::endl;
    std::cout << "Mode: FFT processing disabled" << std::endl;
}

// One tuner's gain (tenths of dB, -1 = AGC), as update_sdr_settings applies it
bool apply_tuner_gain(rtlsdr_dev_t* dev, int g) {
    bool ok = (g == -1) ? rtlsdr_set_tuner_gain_mode(dev, 0) >= 0
                        : rtlsdr_set_tuner_gain_mode(dev, 1) >= 0 && rtlsdr_set_tuner_gain(dev, g) >= 0;
    if (set_fixed_if_vga(dev, g == -1) < 0) ok = false;
    return ok;
}

// Leaving independent mode: every tuner back on the common gain (settings_mutex held)
static void restore_common_gain_locked(const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    const int g = current_gain.load();
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    for (const auto& device : devices) {
        if (!device || !device->dev) continue;
        if (wideband_config.get_tuner_gain(device->index) == g) continue;
        if (!apply_tuner_gain(device->dev, g))
            std::cerr << "Independent: channel " << device->index << " failed to return to the common gain" << std::endl;
        wideband_config.tuner_gains[device->index] = g;
    }
}

// Back to coherent mode: every tuner on current_frequency, then the phase
// recalibration (settings_mutex held). Returns true.
static bool return_to_coherent_locked(const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // Restore all tuners to the same frequency
    uint32_t coherent_freq = static_cast<uint32_t>(current_frequency.load());
    bool tuners_ok = true;
    {
        std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
        for (const auto& device : devices) {
            if (device && device->dev) {
                if (rtlsdr_set_center_freq(device->dev, coherent_freq) < 0 &&
                    rtlsdr_set_center_freq(device->dev, coherent_freq) < 0) {
                    std::cerr << "Mode: channel " << device->index << " failed to return to "
                              << coherent_freq / 1e6 << " MHz" << std::endl;
                    tuners_ok = false;
                }
                wideband_config.set_tuner_frequency(device->index, coherent_freq);
            }
        }
    }
    // The scan may have moved the center: the S2P forward correction must
    // follow it (it is frequency dependent)
    if (forward_comp.enabled.load(std::memory_order_relaxed)) {
        fwdcomp::recompute(static_cast<double>(current_frequency.load()));
    }

    // A tuner still at its scan frequency shares no band with the others:
    // the phase recal below could never converge. Hand it to the coherence
    // watchdog (flush + full recal, or uncalibrated idle with --kerberos),
    // which re-tunes nothing but at least won't latch a calibration.
    if (!tuners_ok) signal_coherence_lost("non-coherent mode exit: a tuner failed to return");

    // --kerberos (manual calibration only): never switch the noise source on
    // here - the antennas are connected. Put back the calibration from
    // before the scan (marked STALE if the frequency moved or the per-bin
    // equalizer was dropped), or return to the uncalibrated idle state.
    // This used to fall through to the automatic recal below.
    if (kerberos_manual_cal_only()) {
        if (wb_entry_converged && phase_compensation) {
            // (the tuners were retuned / their gain changed while away: the
            // sweep's hops, the scan's spread, an independent tuner - a PLL
            // rewrite moves a tuner's phase, as a coherent retune does)
            const bool moved = current_frequency.load() != wb_entry_freq ||
                               tuners_changed_outside_coherent.load(std::memory_order_acquire);
            // The per-bin equalizer was dropped on the way out; with the tuners
            // back where it was measured, it goes back with the calibration (its
            // taps are still in eq_coeff - no design runs outside coherent; a new
            // generation restarts the FIR history). Turned off meanwhile, or the
            // element count changed: the phasor holds the equalized stream's
            // band-average phase (fold_after_eq), so the calibration is STALE.
            bool eq_lost = false;
            {
                std::lock_guard<std::mutex> ph_lock(phase_compensation->state_mutex);
                phase_compensation->state = PhaseCompensatorState::CONVERGED;
                phase_compensation->compensation_applied = true;
                if (wb_entry_per_bin) {
                    eq_lost = !per_bin_cal.enabled.load(std::memory_order_acquire) ||
                              per_bin_cal.num_channels != active_num_elements.load();
                    if (!moved && !eq_lost) {
                        phase_compensation->per_bin_measured = true;
                        per_bin_cal.generation.fetch_add(1, std::memory_order_release);
                        per_bin_cal.ready.store(true, std::memory_order_release);
                    }
                }
            }
            if (moved || eq_lost) {
                kerberos_cal_stale.store(true, std::memory_order_release);
                std::cerr << "KerberosSDR: " << leaving_mode_name << " mode ended - calibration restored but STALE "
                             "(tuners retuned, frequency or per-bin EQ changed). Disconnect antennas and press "
                             "Recalibrate." << std::endl;
            } else {
                std::cout << "KerberosSDR: " << leaving_mode_name << " mode ended - manual calibration restored"
                          << std::endl;
            }
        } else {
            kerberos_enter_uncalibrated("non-coherent mode ended");
        }
        std::cout << "Mode: Returned to coherent mode (no automatic calibration: --kerberos)" << std::endl;
        return true;
    }

    // Re-enable phase calibration by resetting to wait for lag convergence state
    if (phase_compensation) {
        std::lock_guard<std::mutex> ph_lock(phase_compensation->state_mutex);
        // Identity vector, counters reset, per-bin equalizer dropped: the
        // re-convergence re-measures it (keeping per_bin_measured set used
        // to skip that, leaving a filter from before the scan applied).
        reset_phase_state_locked(PhaseCompensatorState::WAITING_FOR_LAG_COMPLETION);
    }

    // DO NOT reset lag compensation states when returning from wideband mode
    // This prevents the system from trying to recalibrate lag when the noise source
    // may not have fully activated yet. We only want to do phase compensation.
    // Keep devices in CONVERGED state with lag_compensation_locked = true
    std::cout << "Mode: Keeping lag compensation in locked/converged state" << std::endl;
    for (const auto& device : devices) {
        if (device) {
            std::lock_guard<std::mutex> comp_lock(device->compensation_mutex);
            // Ensure lag compensation stays locked and converged
            if (device->compensation.state == LagCompensatorState::CONVERGED) {
                device->compensation.lag_compensation_locked = true;
                device->compensation.initial_calibration_complete = true;
                std::cout << "Channel " << device->index << " lag state kept as CONVERGED (locked)" << std::endl;
            } else {
                // If for some reason it wasn't converged, keep it in current state
                std::cout << "Channel " << device->index << " lag state: "
                         << static_cast<int>(device->compensation.state) << " (unchanged)" << std::endl;
            }
        }
    }

    // Enable FFT processing
    {
        std::lock_guard<std::mutex> fft_lock(fft_control.control_mutex);
        fft_control.fft_enabled = true;
        fft_control.auto_disabled = false;
        fft_control.user_override = false;
    }

    // Enable bias tee for phase calibration
    std::cout << "Mode: Enabling bias tee for phase calibration" << std::endl;
    set_bias_tee_all_devices(true, devices);

    // Add delay to allow noise source to fully activate and stabilize
    // This prevents processing stale IQ data that doesn't see the noise source
    std::cout << "Mode: Waiting 500ms for noise source stabilization..." << std::endl;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Clear buffers AFTER delay to ensure we get fresh IQ data with noise source active
    clear_l2_buffer();
    std::cout << "Mode: Buffers cleared, ready for phase calibration with fresh data" << std::endl;

    std::cout << "Mode: Returned to coherent mode" << std::endl;
    std::cout << "Mode: Phase calibration re-enabled (lag compensation locked)" << std::endl;
    std::cout << "Mode: All tuners set to " << coherent_freq/1e6 << " MHz" << std::endl;

    return true;
}

const char* generic_mode_refusal(OperatingMode target) {
    if (!generic_rtlsdr()) return nullptr;
    if (target == OperatingMode::COHERENT)
        return "coherent mode needs a KrakenSDR / KerberosSDR - generic RTL-SDRs run as independent receivers";
    if (target == OperatingMode::WIDEBAND_SCAN && active_num_elements.load() < 2)
        return "wideband scan mode needs at least 2 tuners - only 1 generic RTL-SDR is open";
    return nullptr;
}

bool set_operating_mode(OperatingMode target, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // The tuner-spread scan and independent tuners need to retune individual
    // tuners, but the Wideband (downconverter) variant requires every tuner
    // parked at the IF - mutually exclusive.
    if (target != OperatingMode::COHERENT && downconverter.enabled.load()) {
        std::cerr << "System: " << operating_mode_name(target)
                  << " mode is unavailable in KrakenSDR Wideband (downconverter) mode" << std::endl;
        return false;
    }
    // Generic RTL-SDR mode: no array to calibrate (every entry point -
    // control port, the settings replay, wideband off - ends here). A client
    // may ask on every reconnect: logged at most every 10 s per mode.
    if (const char* why = generic_mode_refusal(target)) {
        static std::atomic<int64_t> last_log_ms[4] = {-100000, -100000, -100000, -100000};
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto& last = last_log_ms[std::clamp(static_cast<int>(target), 0, 3)];
        if (now_ms - last.exchange(now_ms) >= 10000) std::cerr << "System: " << why << std::endl;
        return false;
    }
    std::lock_guard<std::mutex> lock(settings_mutex);

    const OperatingMode cur = operating_mode.load();
    if (target == cur) return false;   // already in the requested mode
    // An element-count change between its 8092 precheck and its own
    // re-check under settings_mutex (the detached worker sets the flag a
    // moment after the reply): the devices are being closed / reopened
    if (reconfig_in_progress.load(std::memory_order_acquire)) {
        std::cerr << "System: " << operating_mode_name(target)
                  << " mode refused - an element-count reconfiguration is in progress" << std::endl;
        return false;
    }

    std::cout << "System: operating mode " << operating_mode_name(cur) << " -> "
              << operating_mode_name(target) << std::endl;

    // Sweep mode: the 8091 retuning flag goes on BEFORE the mode is stored
    // (a header that sees SWEEP then sees the flag; sweep.cpp)
    if (target == OperatingMode::SWEEP) {
        sweep_prepare_entry();
        repair_after_sweep = true;
    }
    leaving_mode_name = cur == OperatingMode::SWEEP ? "sweep" : cur == OperatingMode::INDEPENDENT ? "independent"
                                                                                                : "wideband scan";

    if (cur == OperatingMode::COHERENT) {
        // No calibration in any target mode. The tuners all sit at
        // current_frequency until told otherwise.
        for (int i = 0; i < NUM_DEVICES; i++) {
            wideband_config.set_tuner_frequency(i, static_cast<uint32_t>(current_frequency.load()));
            wideband_config.tuner_gains[i] = current_gain.load();
        }
        operating_mode = target;   // first: the phase / lag stages stand down
        wideband_config.enabled = (target == OperatingMode::WIDEBAND_SCAN);
        park_calibration_locked(devices);
    } else if (cur == OperatingMode::INDEPENDENT) {
        restore_common_gain_locked(devices);
    } else if (cur == OperatingMode::SWEEP) {
        // every tuner back at the common gain before anything else (the
        // return to coherent's flush and calibration follow)
        sweep_restore_common_gain();
    }
    // (leaving SWEEP: the sweep thread re-checks the mode under
    // settings_mutex, held here, before every retune - it can't retune over
    // the new mode's tuning; sweep_notify() below ends its waits)

    if (target == OperatingMode::COHERENT) {
        operating_mode = OperatingMode::COHERENT;
        wideband_config.enabled = false;
        // After a sweep: its gates drop each stream's packets on their own
        // (no quiet point), so the streams may be a whole packet apart -
        // beyond what the phase-only recalibration below (lag kept
        // CONVERGED) can repair. No sweep gate or flush runs after the
        // quiesce, which also ends the sweep's fast tunes
        // (rtlsdr_finish_tune); then flush once more and require the quiet
        // point (3 tries), else the coherence recovery (flush + full lag +
        // phase recalibration; --kerberos: uncalibrated).
        bool repaired = true;
        const bool after_sweep = repair_after_sweep;
        if (repair_after_sweep) {
            sweep_quiesce_flushes();
            repaired = false;
            for (int i = 0; i < 3 && !repaired; i++) repaired = clear_l1_buffer_paired();
            repair_after_sweep = false;
        }
        // The lags: after a sweep, or tuners retuned unequally often (an
        // independent tuner), they are unknown with a librtlsdr whose retunes
        // drop samples (2 per tune: every PLL lock check read 3 tuner
        // registers) - re-acquire every channel's lag together (the
        // coherence watchdog's full recalibration, as at startup: the servos
        // run in parallel) instead of keeping them CONVERGED and finding the
        // shifted channels one by one inside the phase recalibration (~25 s
        // each). Not counted as a coherence event. A library with
        // RTLSDR_NO_STREAM_SLIP drops none, so the lags are as they were
        // and the phase-only return does (seconds); its lag check
        // (check_lag_during_phase_recal: > 1 sample -> that channel's servo)
        // stays the net. --kerberos: no automatic calibration (its restore
        // is marked STALE below).
        const bool unequal = after_sweep || retunes_unequal();
#ifdef RTLSDR_NO_STREAM_SLIP
        const bool lags_unknown = false;
#else
        const bool lags_unknown = unequal;
#endif
        return_to_coherent_locked(devices);
        if (!repaired) {
            signal_coherence_lost("sweep mode exit: no quiet point to re-pair the streams");
        } else if (lags_unknown && !kerberos_manual_cal_only()) {
            std::cout << "Mode: tuners retuned " << (after_sweep ? "by the sweep" : "unequally often")
                      << " - full recalibration (every channel's lag, then the phase)" << std::endl;
            force_recalibration.store(true, std::memory_order_release);
        } else if (unequal && !kerberos_manual_cal_only()) {
            std::cout << "Mode: tuners retuned " << (after_sweep ? "by the sweep" : "unequally often")
                      << " - the library keeps the streams in step: phase recalibration" << std::endl;
        }
    } else if (target == OperatingMode::WIDEBAND_SCAN) {
        // The caller spreads the tuners (setup_wideband_frequencies)
        wideband_config.enabled = true;
        operating_mode = OperatingMode::WIDEBAND_SCAN;
    } else if (target == OperatingMode::SWEEP) {
        // The selected tuners hop (sweep_thread); the others stay where they
        // are. Every tuner on the common gain (restored above when leaving
        // independent mode).
        wideband_config.enabled = false;
        for (int i = 0; i < NUM_DEVICES; i++) wideband_config.tuner_gains[i] = current_gain.load();
        operating_mode = OperatingMode::SWEEP;
    } else {
        // Independent: every tuner stays where it is (all at the coherent
        // frequency, or the scan's spread) until set_independent_tuner
        wideband_config.enabled = false;
        for (int i = 0; i < NUM_DEVICES; i++) wideband_config.tuner_gains[i] = current_gain.load();
        operating_mode = OperatingMode::INDEPENDENT;
    }
    if (target == OperatingMode::SWEEP || cur == OperatingMode::SWEEP) sweep_notify();
    settings::note_mode();
    return true;
}

bool set_wideband_mode(bool enable, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    if (enable) return set_operating_mode(OperatingMode::WIDEBAND_SCAN, devices);
    // "wideband off" only leaves the scan - it doesn't end independent mode
    if (operating_mode.load() != OperatingMode::WIDEBAND_SCAN) return false;
    if (generic_rtlsdr()) {
        // No coherent mode to return to: the scan ends in independent mode,
        // where the discrete scanner isn't available - stop it first
        if (discrete_scanner.enabled.load()) {
            discrete_scanner.enabled = false;
            discrete_scanner.run_generation.fetch_add(1);  // wake the scan thread out of its dwell
            std::cout << "Scanner stopped (wideband scan ended in generic RTL-SDR mode)" << std::endl;
        }
        return set_operating_mode(OperatingMode::INDEPENDENT, devices);
    }
    return set_operating_mode(OperatingMode::COHERENT, devices);
}

bool set_independent_tuner(int tuner_index, uint64_t frequency, int gain,
                           const std::vector<std::unique_ptr<SDRDevice>>& devices, std::string* err) {
    auto fail = [&](const std::string& e) {
        if (err) *err = e;
        std::cerr << "Independent: " << e << std::endl;
        return false;
    };
    if (operating_mode.load() != OperatingMode::INDEPENDENT) return fail("not in independent mode");
    if (tuner_index < 0 || tuner_index >= active_num_elements.load() || tuner_index >= NUM_DEVICES)
        return fail("invalid tuner " + std::to_string(tuner_index));
    if (frequency > 0 && (frequency < RTL_TUNER_MIN_HZ || frequency > RTL_TUNER_MAX_HZ))
        return fail("frequency " + std::to_string(frequency) + " Hz is outside the tuner range");
    if (gain != -999 && gain != -1 && (gain < 0 || gain > 500))
        return fail("gain " + std::to_string(gain) + " out of range (tenths of dB 0-500, -1 = auto)");

    std::lock_guard<std::mutex> lock(settings_mutex);
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    if (operating_mode.load() != OperatingMode::INDEPENDENT) return fail("not in independent mode");
    rtlsdr_dev_t* dev = nullptr;
    for (const auto& device : devices)
        if (device && device->index == tuner_index && device->dev) dev = device->dev;
    if (!dev) return fail("tuner " + std::to_string(tuner_index) + " is not open");

    if (frequency > 0 && frequency != wideband_config.get_tuner_frequency(tuner_index)) {
        if (rtlsdr_set_center_freq(dev, static_cast<uint32_t>(frequency)) < 0)
            return fail("tuner " + std::to_string(tuner_index) + " failed to tune to " +
                        std::to_string(frequency) + " Hz");
        wideband_config.set_tuner_frequency(tuner_index, static_cast<uint32_t>(frequency));
        note_tuner_retuned(tuner_index);
    }
    if (gain != -999 && gain != wideband_config.get_tuner_gain(tuner_index)) {
        if (!apply_tuner_gain(dev, gain)) return fail("tuner " + std::to_string(tuner_index) + " gain change failed");
        wideband_config.tuner_gains[tuner_index] = gain;
    }
    note_tuners_changed_outside_coherent();
    std::cout << "Independent: tuner " << tuner_index << " at "
              << wideband_config.get_tuner_frequency(tuner_index) / 1e6 << " MHz, gain "
              << wideband_config.get_tuner_gain(tuner_index) / 10.0 << " dB" << std::endl;
    settings::note_mode();
    return true;
}

void restore_operating_mode(const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    if (generic_rtlsdr()) return;  // the saved mode is the KrakenSDR's (enter_generic_independent_mode)
    const int m = settings::persisted_mode.load();
    if (m == static_cast<int>(OperatingMode::WIDEBAND_SCAN)) {
        if (set_operating_mode(OperatingMode::WIDEBAND_SCAN, devices))
            setup_wideband_frequencies(current_frequency.load(), devices);
    } else if (m == static_cast<int>(OperatingMode::SWEEP)) {
        // the saved plan was loaded with the settings; the sweep thread
        // starts hopping once the pipeline runs
        set_operating_mode(OperatingMode::SWEEP, devices);
    } else if (m == static_cast<int>(OperatingMode::INDEPENDENT)) {
        // The saved per-tuner tuning first: set_operating_mode and every
        // set_independent_tuner refresh it from the live state (note_mode)
        uint32_t freq[NUM_DEVICES];
        int gain[NUM_DEVICES];
        for (int i = 0; i < NUM_DEVICES; i++) {
            freq[i] = settings::persisted_tuner_freq[i].load();
            gain[i] = settings::persisted_tuner_gain[i].load();
        }
        if (!set_operating_mode(OperatingMode::INDEPENDENT, devices)) return;
        for (int i = 0; i < std::min(active_num_elements.load(), NUM_DEVICES); i++) {
            if (freq[i] > 0 || gain[i] != -999) set_independent_tuner(i, freq[i], gain[i], devices, nullptr);
        }
    }
}

void enter_generic_independent_mode(const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    // The saved generic tuning first: set_operating_mode and every
    // set_independent_tuner refresh it from the live state (note_mode)
    uint32_t freq[NUM_DEVICES];
    int gain[NUM_DEVICES];
    for (int i = 0; i < NUM_DEVICES; i++) {
        freq[i] = settings::persisted_generic_tuner_freq[i].load();
        gain[i] = settings::persisted_generic_tuner_gain[i].load();
    }
    // From COHERENT: parks the (never started) calibration - phase machine
    // idle, FFT off; the noise source is off already. note_mode() leaves the
    // saved operating mode alone in generic mode.
    set_operating_mode(OperatingMode::INDEPENDENT, devices);
    for (int i = 0; i < std::min(active_num_elements.load(), NUM_DEVICES); i++) {
        if (freq[i] > 0 || gain[i] != -999) set_independent_tuner(i, freq[i], gain[i], devices, nullptr);
    }
    std::cout << "Generic RTL-SDR mode: " << active_num_elements.load()
              << " receiver(s) in independent mode (coherent mode and calibration unavailable)" << std::endl;
}

void setup_wideband_frequencies(uint64_t base_frequency, const std::vector<std::unique_ptr<SDRDevice>>& devices) {
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    if (operating_mode.load() != OperatingMode::WIDEBAND_SCAN) {
        std::cerr << "Wideband: Not in wideband scan mode" << std::endl;
        return;
    }

    // Use the edge clip setting for tuner spacing (matches client-side FFT stitching)
    const float edge_clip = wideband_config.edge_clip.load();

    std::cout << "Wideband: Setting up frequency plan with base " << base_frequency/1e6
              << " MHz, edge_clip=" << (edge_clip * 100.0f) << "%" << std::endl;

    // For 5 tuners with 2.4 MHz bandwidth, use edge_clip * bandwidth for spacing
    // This ensures tuner coverage matches the FFT stitching on the client
    const uint32_t usable_bandwidth = static_cast<uint32_t>(SAMPLE_RATE * edge_clip);

    // Center the array around the base frequency
    // Tuner 2 (middle) gets base_frequency
    // Tuner 0: base - 2*spacing
    // Tuner 1: base - spacing
    // Tuner 2: base
    // Tuner 3: base + spacing
    // Tuner 4: base + 2*spacing

    // Spread across the tuners actually open (runtime count, not the ceiling).
    // Calculate all target frequencies first (tuner domain, fits uint32)
    // devices holds one slot per EXPECTED serial (8 by default), not per open
    // dongle: spreading over the slots put the requested center on the top
    // open tuner, so the stitched spectrum (centered on the open tuners) sat
    // two spacings below every requested pan and snapped away from it.
    const int num_tuners = std::min(active_num_elements.load(), static_cast<int>(devices.size()));
    std::vector<uint32_t> target_freqs(num_tuners);
    for (int i = 0; i < num_tuners; i++) {
        int offset_from_center = i - (num_tuners / 2);  // e.g. -2..2 for 5 tuners
        target_freqs[i] = static_cast<uint32_t>(base_frequency + (offset_from_center * usable_bandwidth));
    }

    // A drag step takes the fast path, as a coherent drag does (see
    // FAST_TUNE_FLAGS; finished the same way - the coherence watchdog 400 ms
    // after the last step, or the noise-source switch-on of a calibration
    // after returning to coherent). Decided under device_io_mutex (held above)
    bool fast = false;
#ifdef RTLSDR_TUNE_KEEP_AUTOTUNE
    fast = drag_step(fast_wideband_allowed());
#endif

    // Tune all devices in PARALLEL - critical for responsive drag-to-tune
    // Each RTL-SDR has independent PLL, so parallel tuning reduces total time
    // from N*latency (~500ms) to max(latency) (~100ms)
    // (Windows: one by one, see for_each_tuner)
    std::vector<char> results(num_tuners, 0);  // char: see init_results
    std::vector<char> fell_back(num_tuners, 0);

    for_each_tuner(static_cast<size_t>(num_tuners), [&target_freqs, &devices, &results, &fell_back, fast](size_t ui) {
        const int i = static_cast<int>(ui);
        for (const auto& device : devices) {
            if (device && device->index == i && device->dev) {
                int rc = retune_tuner(device->dev, target_freqs[i], fast);
                // a failed drag step (PLL not locked / I/O): the full path once
                if (rc < 0 && fast) {
                    fell_back[i] = 1;
                    rc = rtlsdr_set_center_freq(device->dev, target_freqs[i]);
                }
                if (rc == 0) {
                    wideband_config.set_tuner_frequency(i, target_freqs[i]);
                    results[i] = true;
                }
                note_tuner_retuned(i);
                break;
            }
        }
    });
    for (int i = 0; i < num_tuners; i++)
        if (fell_back[i])
            std::cerr << "Wideband: channel " << i << " drag step to " << target_freqs[i] / 1e6 << " MHz failed - "
                      << (results[i] ? "retuned on the full path" : "full retune FAILED too") << std::endl;

    // Log results
    int success_count = 0;
    for (int i = 0; i < num_tuners; i++) {
        if (results[i]) success_count++;
    }

    std::cout << "Wideband: " << success_count << "/" << num_tuners << " tuners configured"
              << (fast ? " (drag step)" : "") << std::endl;
    std::cout << "Wideband: Total coverage = " << (num_tuners * usable_bandwidth) / 1e6 << " MHz" << std::endl;
}

#ifdef _WIN32
bool reopen_device_after_stream_loss(SDRDevice* sdr) {
    std::lock_guard<std::recursive_mutex> dev_lock(device_io_mutex);
    // A pipeline stop (element-count change, shutdown) owns the handles from
    // the moment it clears `running` - leave them to it
    if (!sdr->running.load() || !global_running.load()) return false;
    if (sdr->dev) {
        // its stream has ended (inactive, or dev_lost set by the fork's
        // error path): rtlsdr_close doesn't wait for it
        rtlsdr_close(sdr->dev);
        sdr->dev = nullptr;
        sdr->init_success = false;
    }
    // By serial: USB indices shift when a dongle re-enumerates (a replug).
    // Generic RTL-SDR mode: serials repeat ("00000001") or are blank - by
    // serial only if this one is unique among the dongles opened, else at the
    // USB index it was opened at (a dongle another program holds there
    // can't be opened: WinUSB is exclusive).
    int idx = -1;
    if (generic_rtlsdr()) {
        const auto same = std::count_if(devices.begin(), devices.end(), [sdr](const auto& d) {
            return d && d->serial_number == sdr->serial_number;
        });
        idx = (!sdr->serial_number.empty() && same == 1) ? rtlsdr_get_index_by_serial(sdr->serial_number.c_str())
                                                         : sdr->device_id;
    } else {
        idx = rtlsdr_get_index_by_serial(sdr->serial_number.c_str());
    }
    if (idx < 0) return false;
    sdr->device_id = idx;
    if (!init_rtlsdr_device(sdr)) {
        if (sdr->dev) {
            rtlsdr_close(sdr->dev);
            sdr->dev = nullptr;
        }
        return false;
    }

    // init_rtlsdr_device set it up like a startup open: the coherent tuning and
    // the noise source on for the startup calibration. Put it back in step with
    // the rest of the array. (The lag servo's clock correction is gone too; the
    // coherence recovery the caller triggers re-runs it from scratch.)
    const OperatingMode mode = operating_mode.load();
    if (mode != OperatingMode::COHERENT && sdr->index >= 0 && sdr->index < NUM_DEVICES) {
        // both other modes: the tuner's own frequency (the scan's spread / independent)
        bool ok = rtlsdr_set_center_freq(sdr->dev, wideband_config.get_tuner_frequency(sdr->index)) >= 0;
        // only independent mode has gains per tuner: the scan runs current_gain,
        // which init_rtlsdr_device applied (tuner_gains is stale there)
        if (mode == OperatingMode::INDEPENDENT)
            ok = apply_tuner_gain(sdr->dev, wideband_config.get_tuner_gain(sdr->index)) && ok;
        if (!ok) std::cerr << "Channel " << sdr->index << ": reopened, but restoring its own tuning failed" << std::endl;
    }
#if ENABLE_BIAS_TEE
    if (generic_rtlsdr()) return true;  // no GPIO is ever written there
    const bool ext = external_noise_mode.load(std::memory_order_relaxed);
    const bool noise = bias_tee_enabled.load();
    rtlsdr_set_bias_tee(sdr->dev, noise && !ext ? 1 : 0);
    if (sdr->index == 0) {
        // The channel-0 chip's other GPIOs (lost with a replug): the external
        // noise source, the Wideband RF switches, the antenna bias tees
        if (ext) set_external_noise_power(noise, devices);
        wideband_set_noise_path(noise, devices);   // no-op unless the Wideband variant
        if (const uint32_t mask = antenna_bias_tee_mask.load(std::memory_order_acquire); mask != 0)
            apply_antenna_bias_tees(mask, devices);
    }
#endif
    return true;
}
#endif