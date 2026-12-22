#pragma once

// Decoder plugins (plugins/<id>/, see plugins/SDK.md): the registry of the
// plugins found on disk and the child process one digital decoder runs a
// plugin in. A plugin is an executable (plugins/<id>/build/decoder) speaking
// the binary protocol in plugins/sdk/kraken_plugin.hpp over its stdin/stdout,
// so a crashing or hanging plugin can't take kraken_doa down - the decoder
// reports it and restarts the process with a back-off.

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "utils/process.hpp"

namespace dig {

// A setting a plugin declares (kp::Option); choices "" = free text, else
// "value=Label|value=Label|..."; hidden = the panel draws no control for it
// (set by a table row click, kp::Option::hidden)
struct PluginOption {
    std::string key, label, def, choices, help;
    bool hidden = false;
    // kp::Option::secret: entries in the receiver's secret store
    // (decoder_secrets.hpp), never a value in the VFO's options
    bool secret = false;
    // kp::Option group / advanced / when (the panel's layout; "" / false = none):
    // passed to the page in the registry, nothing else in kraken_doa uses them
    std::string group;
    bool advanced = false;
    std::string when;
};
// The plugin's option key is a secret option (the registry's word; false for
// an unknown plugin or key)
bool is_secret_option(const std::string& plugin, const std::string& key);
// ... a declared option that is not secret
bool is_plain_option(const std::string& plugin, const std::string& key);

struct PluginInfo {
    std::string id, name, description, version, author;
    std::string category;         // kp::Info::category: the mode list's group ("" = Other)
    std::string exe;              // plugins/<id>/build/decoder (decoder.exe on Windows)
    double sample_rate = 48000;   // complex input rate the plugin wants (0 = the VFO's own)
    double min_vfo_rate = 12500;
    int64_t mtime = 0;            // of exe (ms) - a rebuild restarts running decoders
    bool auto_detect = true;      // runs in "Auto detect" - the user's choice (set_auto)
    bool map = false;             // sends map points (kp::Info::map)
    bool manual_only = false;     // never in Auto detect (kp::Info::manual_only)
    double fixed_freq_hz = 0;     // kp::Info::fixed_freq_hz (the web UI tunes the VFO there)
    bool lock_vfo = false;        // kp::Info::lock_vfo (the web UI locks the VFO on its tuner's centre)
    // kp::Info::lock_vfo_opt "key=value": the lock_vfo lock (with the whole 2.4 MHz) only while
    // the option key (one of the plugin's own) has that value on the VFO; "" = none. holds_vfo()
    std::string lock_opt_key, lock_opt_val;
    bool voice = false;           // decodes voice (kp::Info::voice): played with Demod Digital
    bool messages = false;        // sends text messages (kp::Info::messages): incident addresses
    bool talkers = false;         // reports who transmits (kp::Info::talkers): DoA per talker
    bool multichannel = false;    // takes every antenna of a coherent array (kp::Info::multichannel)
    // array plugin (kp::Info::array): every antenna's samples in bursts of
    // array_burst_s every array_period_s, spatial covariances back
    bool array = false;
    double array_burst_s = 0.25, array_period_s = 1.0;
    bool video = false;           // rebuilds a picture (kp::Info::video): the panel shows a video canvas
    bool tunes = false;           // kp::Info::tunes: may ask for retunes (kp::Host::tune)
    double squelch_hold_s = 0;    // kp::Info::squelch_hold_s: the Digital squelch's hold (0 = the host's)
    bool trunking = false;        // kp::Info::trunking: reports a trunked system (grants / calls); older plugins: false
    bool gaps = false;            // kp::Info::gaps: told of the samples the pipe dropped (W_GAP); older plugins: false
    // kp::Info::presence_only: valid() marks a signal's presence, not checked
    // frames - in Auto detect it yields to a checked plugin (auto_lead.hpp);
    // older plugins: false
    bool presence_only = false;
    std::vector<PluginOption> options;
    bool built = false;           // exe exists and answered --info
    bool stale = false;           // a source file is newer than exe
    std::string error;            // why it isn't usable
};

// The lock of a VFO whose decoder is this plugin (kraken_doa's one answer to
// "is this VFO locked" - the web UI's vfoLocked() is the same test):
// fixed_freq_hz (on that frequency) or lock_vfo always, lock_vfo_opt while the
// VFO's option has that value. opts = the VFO's decoder options
// (dig::Options::plugin, "<plugin id>.<key>" -> value; a key not there has the
// option's default); nullptr = the defaults (a VFO without options of its own)
bool holds_vfo(const PluginInfo& pi, const std::map<std::string, std::string>* opts);
// The same for a VFO's decoder by mode string ("PLUGIN:<id>"; anything else
// never holds a VFO); *out = the plugin when it does
bool decoder_holds_vfo(const std::string& mode, const std::map<std::string, std::string>* opts,
                       PluginInfo* out = nullptr);
// The VFO bandwidth a lock gives (Hz): the whole band (VFO_BW_MAX_HZ) for the
// option lock, else min_vfo_rate (the caller takes the narrowest efficient
// width at least that, as the web UI does)
double lock_bandwidth_hz(const PluginInfo& pi);

class PluginRegistry {
public:
    static PluginRegistry& instance();
    // KRAKEN_PLUGIN_DIR, else "plugins" (relative to the working directory)
    static std::string dir();
    static bool valid_id(const std::string& id);   // [a-z0-9_-]{1,32}, not sdk / lib
    // Re-reads plugins/*/ (runs `decoder --info` of every built plugin;
    // blocks - not for the uWS loop thread: use scan_async())
    void scan();
    // scan() on a worker thread, then done() (on that thread)
    void scan_async(std::function<void()> done);
    // Bumped by every scan that changed the list (decoders in Auto detect
    // mode rebuild their plugin set on a change)
    uint64_t generation() const { return generation_.load(); }
    bool get(const std::string& id, PluginInfo* out) const;
    std::vector<PluginInfo> list() const;
    std::string list_json() const;   // [{"id":..,"name":..,...},...]

    // Which plugins run in "Auto detect": all, except the ones the user
    // unticked (sidebar plugin list; persisted as AUTO_DETECT_OFF:id,id).
    // A change bumps generation(), so decoders in Auto detect pick it up.
    bool set_auto(const std::string& id, bool on);          // true if it changed
    void set_auto_off(const std::string& comma_list);
    std::string auto_off_list() const;                      // "id,id" (sorted)
private:
    mutable std::mutex mu_;
    std::vector<PluginInfo> plugins_;
    bool scanned_ = false;
    std::atomic<uint64_t> generation_{0};
    std::set<std::string> auto_off_;   // mu_
    std::mutex scan_mu_;   // one scan at a time
};

// Digital voice codecs as the decoder plugins find them (runs
// plugins/lib/build/codecs; blocks ~ms - call it off the uWS thread):
// {"codecs":{"checked":true,"imbe_ok":..,"imbe":"..","ambe_ok":..,"ambe":"..","acelp_ok":..,"acelp":"..",
//            "aac_ok":..,"aac":".."}}   (aac: the dab plugin's AAC library, DAB+; only when the
//                                        codec check was built with plugins/dab/ there)
std::string codec_status_message();

// Runs argv (argv[0] = path; a bare name with search_path), returns its
// stdout; false on failure/timeout (kproc::run_capture)
bool run_and_capture(const std::vector<std::string>& argv, int timeout_ms, std::string* out,
                     kproc::ExitStatus* exit_status = nullptr, bool search_path = false);

class PluginProcess {
public:
    PluginProcess() = default;
    ~PluginProcess() { stop(); }
    PluginProcess(const PluginProcess&) = delete;
    PluginProcess& operator=(const PluginProcess&) = delete;

    bool start(const std::string& exe, std::string* err);   // exe --serve
    // any command line (argv[0] = the executable) - the Voice to Text helper
    bool start(const std::vector<std::string>& argv, std::string* err);
    // Close its stdin (the plugin exits on EOF) without waiting: call it on
    // every process first, then stop() each, so they exit in parallel
    void request_stop();
    void stop();
    bool running() const { return proc_.started() && !reaped_; }
    // false once the process has exited; *status = how it ended
    bool alive(kproc::ExitStatus* status);
    // Queue a message. max_backlog > 0 (samples): dropped (false) while more
    // than max_backlog bytes are still unwritten - the plugin reads slower
    // than they come; 0 = always queued (control messages).
    bool send(uint32_t type, const void* data, size_t len, size_t max_backlog) {
        return send(type, nullptr, 0, data, len, max_backlog);
    }
    // The same for a payload in two parts (head, then data): one message,
    // without joining them in a buffer first
    bool send(uint32_t type, const void* head, size_t head_len, const void* data, size_t len, size_t max_backlog);
    // Reads whatever the plugin sent; on_msg(type, payload, len) per message
    template <typename F>
    void poll(F&& on_msg) {
        flush();
        read_stderr();
        for (;;) {
            if (!read_stdout()) break;
        }
        size_t p = 0;
        while (rbuf_.size() - p >= 8) {
            uint32_t type, len;
            memcpy_u32(&type, rbuf_.data() + p);
            memcpy_u32(&len, rbuf_.data() + p + 4);
            if (len > (1u << 20)) { proto_error_ = true; rbuf_.clear(); return; }
            if (rbuf_.size() - p - 8 < len) break;
            on_msg(type, rbuf_.data() + p + 8, static_cast<size_t>(len));
            p += 8 + len;
        }
        rbuf_.erase(rbuf_.begin(), rbuf_.begin() + static_cast<long>(p));
    }
    bool protocol_error() const { return proto_error_; }
    // Offline (synchronous) use: write everything queued, reading replies
    // meanwhile so neither side blocks. false on timeout / a dead plugin.
    template <typename F>
    bool flush_blocking(F&& on_msg, int timeout_ms) {
        for (int i = 0; i < timeout_ms && !wbuf_.empty(); i++) {
            poll(on_msg);
            if (wbuf_.empty()) break;
            if (!alive(nullptr)) return false;
            wait_io(1);
        }
        poll(on_msg);
        return wbuf_.empty();
    }
    bool pending_writes() const { return !wbuf_.empty(); }
    void wait_io(int ms);   // until a pipe is ready or ms passed
    std::vector<std::string> stderr_tail() const;

private:
    kproc::Process proc_;          // stdin / stdout / stderr pipes, non-blocking on our side
    bool reaped_ = false;
    kproc::ExitStatus exit_status_;   // once reaped
    std::string wbuf_;
    size_t wpos_ = 0;           // wbuf_[0, wpos_) is written (flush())
    std::vector<char> rbuf_;
    std::string ebuf_;
    mutable std::mutex tail_mu_;
    std::deque<std::string> tail_;
    bool proto_error_ = false;
    void flush();
    bool read_stdout();
    void read_stderr();
    static void memcpy_u32(uint32_t* d, const char* s);
};

}  // namespace dig
