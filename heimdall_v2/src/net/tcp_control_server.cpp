#include "tcp_control_server.hpp"
#include "rtl_tcp_server.hpp"
#include "../sdr/sdr_init.hpp"
#include "../sdr/pipeline_control.hpp"
#include "../sdr/downconverter.hpp"
#include "../sdr/sdr_pipeline.hpp"
#include "../sdr/sweep.hpp"
#include "../dsp/compensation.hpp"
#include "../dsp/manual_calibration.hpp"
#include "../dsp/lag_shift.hpp"
#include "../core/config.hpp"
#include "../core/version_info.hpp"
#include "../core/station_identity.hpp"
#include "../core/settings.hpp"
#include "../core/restart.hpp"
#include <iostream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {

// A control client that stops reading must never stall a heimdall thread.
// The status broadcast is 2 Hz and nothing bounds how long a client can go
// without recv()ing, so output is queued and flushed non-blockingly; a client
// whose backlog passes this cap has a closed receive window and gets dropped.
constexpr size_t MAX_CONTROL_TX_BACKLOG = 256 * 1024;

// Bounded so a reconnect storm cannot exhaust fds, and so no client socket can
// reach select()'s FD_SETSIZE limit (on Windows: 16 + the listener stay well
// inside the 64 sockets a Winsock fd_set holds).
constexpr size_t MAX_CONTROL_CLIENTS = 16;
constexpr size_t MAX_RX_BUFFER = 65536;   // unprocessed bytes kept per client

// Push as much of the queued output as the socket will take right now. Assumes
// a non-blocking socket: a full send buffer is normal back-pressure (retry when
// select() reports writable), not a connection failure. sock_send sets errno
// from the Winsock error on Windows, so the EAGAIN test holds there too.
void flush_output(TcpClient* client) {
    while (!client->tx_buffer.empty()) {
        ssize_t sent = sock_send(client->socket, client->tx_buffer.data(),
                                 client->tx_buffer.size(), MSG_NOSIGNAL);
        if (sent > 0) {
            client->tx_buffer.erase(0, static_cast<size_t>(sent));
            continue;
        }
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        client->active = false;  // real socket error - reap on the next pass
        client->tx_buffer.clear();
        return;
    }

    if (client->tx_buffer.size() > MAX_CONTROL_TX_BACKLOG) {
        std::cerr << "TCP Control: client not reading (" << client->tx_buffer.size()
                  << " bytes queued) - dropping" << std::endl;
        client->active = false;
        client->tx_buffer.clear();
    }
}

void queue_output(TcpClient* client, const std::string& data) {
    client->tx_buffer.append(data);
    flush_output(client);
}

// The reply to a set_frequency / set_gain that update_sdr_settings did not
// apply as asked (!res.ok()): "error", why, and the setting the tuners are
// on now - a rolled-back retune used to reply "success" with the requested
// frequency while every tuner was back on the previous one.
std::string settings_error_reply(const SdrUpdateResult& res, bool is_frequency) {
    const char* what = is_frequency ? "Retune" : "Gain change";
    std::string msg;
    auto add = [&msg](const std::string& part) { msg += (msg.empty() ? "" : "; ") + part; };
    if (res.frequency_out_of_range) add("Frequency out of range - unchanged");
    if (res.lo_retune_failed) add("LO retune failed - frequency unchanged");
    if (res.sweep_refused) add("the sweep plan sets the frequencies in sweep mode (set_sweep) - unchanged");
    if (!res.failed_channels.empty()) {
        if (res.restore_failed)
            add(std::string(what) + " failed on channel(s) " + res.failed_channels +
                " and restoring the previous settings failed on channel(s) " + res.restore_failed_channels +
                " - tuners inconsistent, coherence recovery forced");
        else if (res.rolled_back)
            add(std::string(what) + " failed on channel(s) " + res.failed_channels + " - previous settings restored");
        else  // independent mode: recorded per tuner, no rollback
            add(std::string(what) + " failed on channel(s) " + res.failed_channels +
                " - the failed tuner(s) keep their previous settings, the others took the new ones");
    }
    std::ostringstream o;
    o << "{\"status\":\"error\",\"message\":\"" << msg << "\"";
    if (is_frequency) o << ",\"frequency\":" << res.frequency;
    else o << ",\"gain\":" << (res.gain < 0 ? -1.0 : res.gain / 10.0);
    if (!res.failed_channels.empty()) o << ",\"failed_channels\":[" << res.failed_channels << "]";
    o << "}";
    return o.str();
}

// The closing brace of the JSON object starting at buf[start] ('{'), npos
// while it is incomplete. Quote-aware, so braces inside string values don't
// count.
size_t json_object_end(const std::string& buf, size_t start) {
    int depth = 0;
    bool in_string = false, escaped = false;
    for (size_t i = start; i < buf.size(); i++) {
        const char c = buf[i];
        if (escaped)          { escaped = false; continue; }
        if (c == '\\')        { escaped = in_string; continue; }
        if (c == '"')         { in_string = !in_string; continue; }
        if (in_string)        continue;
        if (c == '{')         depth++;
        else if (c == '}' && --depth == 0) return i;
    }
    return std::string::npos;
}

// A command with the JSON whitespace outside string values removed, so
// {"command": "set_operating_mode", "mode": "coherent"} (Python's json.dumps,
// pretty-printed JSON) reads as {"command":"set_operating_mode","mode":"coherent"}:
// the handlers match "key":"value" / "key":<n> in that compact form. Text
// inside strings is kept byte for byte (escapes included: \" does not end one).
std::string compact_json(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool in_string = false, escaped = false;
    for (const char c : s) {
        if (in_string) {
            if (escaped)        escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"')  in_string = false;
        } else if (c == '"') {
            in_string = true;
        } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            continue;
        }
        out += c;
    }
    return out;
}

#ifdef _WIN32
// Windows: a retune took ~0.45 s with 00606c0's librtlsdr (every USB control
// transfer to the KrakenSDR costs ~4 ms on WinUSB, and the tuners are tuned
// one after the other - for_each_tuner; the fork's fewer transfers: ~0.11 s,
// a drag step ~0.07 s), while a page dragging the spectrum sends ~20
// set_frequency a second: run one by one, they kept the array retuning for
// seconds after the drag (1 s of dragging: the last frequency 7.7 s late).
// A command whose setting the NEXT queued command sets again is skipped
// (latest wins), still answered, so replies stay one per command, in order.

// The kind of a command as process_command dispatches it (its first
// matching key, in process_command's order); "" for kinds never skipped,
// and for a command its values would get refused (that one runs and
// answers its error, and never stands in for the one before it).
// set_independent_tuner: per tuner and per field set (frequency / gain).
std::string superseding_key(const std::string& cmd) {
    // "key":<finite number>, parsed as process_command's num_field does
    auto num = [&](const char* key, double& out) {
        const std::string k = std::string("\"") + key + "\":";
        size_t p = cmd.find(k);
        if (p == std::string::npos) return false;
        p += k.size();
        try { out = std::stod(cmd.substr(p, cmd.find_first_of(",}", p) - p)); } catch (...) { return false; }
        return std::isfinite(out);
    };
    // dB -> tenths as set_gain / set_independent_tuner convert it; -1 = auto
    auto gain_ok = [](double db) { return db < 0 || (db <= 1000.0 && std::lround(db * 10.0) <= 500); };
    // set_station_identity first: process_command dispatches it before
    // everything else (its callsign may be a command word), and it is never
    // skipped (rare and cheap)
    static const char* const order[] = {"set_station_identity", "get_status", "set_operating_mode", "set_independent_tuner",
        "set_num_elements", "set_frequency", "set_mixer_side", "set_array", "set_if_vga",
        "set_lo_current", "set_stability_delay", "set_gain"};
    for (const char* k : order) {
        const std::string kind = k;
        if (cmd.find("\"" + kind + "\"") == std::string::npos) continue;
        double v = 0;
        if (kind == "set_frequency")
            return num("frequency", v) && v > 0 && v < 1e12 &&
                   rf_frequency_valid(static_cast<uint64_t>(std::llround(v))) ? kind : "";
        if (kind == "set_gain") return num("gain", v) && gain_ok(v) ? kind : "";
        if (kind != "set_independent_tuner") return "";
        double ch = 0, f = 0, g = 0;
        if (operating_mode.load() != OperatingMode::INDEPENDENT || !num("channel", ch) || ch < 0 ||
            ch >= std::min(active_num_elements.load(), NUM_DEVICES) || ch != std::floor(ch))
            return "";
        const bool have_f = num("frequency", f), have_g = num("gain", g);
        if (!have_f && !have_g) return "";
        if (have_f && !(f >= RTL_TUNER_MIN_HZ && f <= RTL_TUNER_MAX_HZ)) return "";
        if (have_g && !gain_ok(g)) return "";
        return kind + ":" + std::to_string(static_cast<int>(ch)) + (have_f ? ":f" : "") + (have_g ? ":g" : "");
    }
    return "";
}

// Whether the complete command queued at rx[from...] sets again what cmd sets
bool superseded_by_next(const std::string& rx, size_t from, const std::string& cmd) {
    while (from < rx.size() && (rx[from] == '\n' || rx[from] == '\r' || rx[from] == ' ' || rx[from] == '\t')) from++;
    if (from >= rx.size() || rx[from] != '{') return false;
    const size_t end = json_object_end(rx, from);
    if (end == std::string::npos) return false;
    const std::string key = superseding_key(cmd);
    return !key.empty() && key == superseding_key(compact_json(rx.substr(from, end - from + 1)));
}

// Everything the client has sent so far into rx_buffer (to its cap), so the
// command after the one about to run is there to be seen
void read_available(TcpClient* client) {
    char buffer[4096];
    while (client->rx_buffer.size() < 65536) {
        const ssize_t n = sock_recv(client->socket, buffer, sizeof(buffer), 0);
        if (n <= 0) return;  // nothing waiting, or closed (the next select pass sees that)
        client->rx_buffer.append(buffer, static_cast<size_t>(n));
    }
}
#endif

} // namespace

TcpControlServer::TcpControlServer() : server_socket(-1) {}

TcpControlServer::~TcpControlServer() {
    stop();
}

bool TcpControlServer::start() {
    server_socket = sock_socket(AF_INET, SOCK_STREAM, 0);
    if (server_socket < 0) return false;
    
    // On a failure errno stays the error of the failed call (main's message
    // shows it on Windows - listen_error_detail), and the socket is closed
    // once: stop() (the destructor) must not close the number again.
    auto fail = [this]() {
        const int err = errno;
        sock_close(server_socket);
        server_socket = -1;
        errno = err;
        return false;
    };

    if (!set_socket_reuse(server_socket)) {
        return fail();
    }
    
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(TCP_CONTROL_PORT);
    
    if (sock_bind(server_socket, (sockaddr*)&addr, sizeof(addr)) < 0 || sock_listen(server_socket, 5) < 0) {
        return fail();
    }
    
    server_thread = std::thread(&TcpControlServer::control_loop, this);
    std::cout << "TCP Control Server listening on port " << TCP_CONTROL_PORT << std::endl;
    return true;
}

namespace {
// A frequency in Hz from a JSON number: finite, and within the tuners' RF
// range (rf_frequency_valid). The wideband-scan base frequency used to go
// straight through static_cast<uint32_t>(stod(..)) - undefined for negative
// or huge values, and never range-checked.
bool parse_rf_frequency(const std::string& s, uint64_t& out) {
    const double d = std::stod(s);
    if (!std::isfinite(d) || d <= 0 || d >= 1e12) return false;
    out = static_cast<uint64_t>(std::llround(d));
    return rf_frequency_valid(out);
}

std::string rf_range_error(const std::string& given) {
    uint64_t rf_min, rf_max;
    rf_frequency_range(rf_min, rf_max);
    std::string g;
    for (char c : given) if (std::isdigit(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == 'e') g += c;
    return "{\"status\":\"error\",\"message\":\"Frequency " + g.substr(0, 24) + " out of range (" +
           std::to_string(rf_min / 1000000) + "-" + std::to_string(rf_max / 1000000) + " MHz)\"}";
}

// The JSON number grammar exactly (stod alone takes "12abc", "0x10", "+5",
// "1e2x"): -?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)?
bool json_number_text(const std::string& v) {
    size_t i = 0;
    auto digits = [&]() { const size_t b = i; while (i < v.size() && v[i] >= '0' && v[i] <= '9') i++; return i > b; };
    if (i < v.size() && v[i] == '-') i++;
    if (i < v.size() && v[i] == '0') i++;
    else if (!digits()) return false;
    if (i < v.size() && v[i] == '.') { i++; if (!digits()) return false; }
    if (i < v.size() && (v[i] == 'e' || v[i] == 'E')) {
        i++;
        if (i < v.size() && (v[i] == '+' || v[i] == '-')) i++;
        if (!digits()) return false;
    }
    return i == v.size();
}

// "key":[n, n, ...] out of a command: true = present and a list of JSON
// numbers (out = them; [] = empty); false = absent or malformed (err says
// which, "" = absent)
bool json_number_list(const std::string& json, const char* key, std::vector<double>& out, std::string& err) {
    out.clear();
    err.clear();
    const std::string k = std::string("\"") + key + "\"";
    size_t p = json.find(k);
    if (p == std::string::npos) return false;
    p += k.size();
    auto ws = [&] { while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) p++; };
    ws();
    if (p >= json.size() || json[p] != ':') { err = std::string(key) + " must be a list of numbers"; return false; }
    p++;
    ws();
    const size_t close = json.find(']', p);
    if (p >= json.size() || json[p] != '[' || close == std::string::npos) {
        err = std::string(key) + " must be a list of numbers";
        return false;
    }
    std::stringstream ss(json.substr(p + 1, close - p - 1));
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        tok.erase(std::remove_if(tok.begin(), tok.end(), [](unsigned char c) { return std::isspace(c); }), tok.end());
        if (tok.empty()) {
            if (ss.eof() && out.empty()) break;   // "[]"
            err = std::string(key) + " must be a list of numbers";
            return false;
        }
        double d = NAN;
        if (json_number_text(tok)) {
            try { d = std::stod(tok); } catch (...) { d = NAN; }
        }
        if (!std::isfinite(d)) { err = std::string(key) + " must be a list of numbers"; return false; }
        out.push_back(d);
        if (out.size() > 4096) { err = std::string(key) + ": too many values"; return false; }
    }
    return true;
}

// Calibration commands in generic RTL-SDR mode (no array, no noise source)
const char* const GENERIC_NO_CALIBRATION_REPLY =
    "{\"status\":\"error\",\"message\":\"no calibration with generic RTL-SDRs - they run as independent "
    "receivers (coherent mode needs a KrakenSDR / KerberosSDR)\"}";
}  // namespace

void TcpControlServer::stop() {
    running = false;
    if (server_socket >= 0) {
        sock_close(server_socket);
        server_socket = -1;
    }
    if (server_thread.joinable()) {
        server_thread.join();
    }
}

// A setting that moves the hardware (frequency, mixer side, antenna ring) is
// about to change: enter the retune cooldown first, so no frame taken while it
// moves goes out flagged CONVERGED. Only from CONVERGED (the later retunes of a
// drag are in the cooldown already); not with manual calibration (STALE
// would be logged twice), during a recovery or a discrete scan (each call restarts /
// defers again). The caller still runs begin_retune_cooldown() after the
// change, which restarts the timer from the moment the hardware settled.
static void cooldown_before_change(const char* what) {
    if (manual_cal_only() || discrete_scanner.enabled.load() ||
        recovery_in_progress.load(std::memory_order_acquire) ||
        get_phase_compensation_state() != PhaseCompensatorState::CONVERGED)
        return;
    begin_retune_cooldown(what);
}

// The status object: broadcast at 2 Hz (as_reply = false) and returned by
// {"command":"get_status"} (as_reply = true, which adds "status":"success"
// like every other command reply - clients tell replies from broadcasts by
// that field). No trailing newline.
std::string TcpControlServer::build_status_json(bool as_reply) {
    // Build status JSON including RTL-TCP channel info and wideband mode
    std::stringstream status_json;
    status_json << "{"
               << (as_reply ? "\"status\":\"success\"," : "")
               << "\"settings\":{"
               << "\"center_freq\":" << current_frequency.load() << ","
               << "\"gain\":" << (current_gain.load() == -1 ? -1 : current_gain.load() / 10.0f) << ","
               << "\"sample_rate\":" << SAMPLE_RATE << ","
               << "\"rtl_tcp_channel\":" << rtl_tcp_channel.load()
               << "},"
               << "\"num_channels\":" << active_num_elements.load() << ","
               << "\"max_elements\":" << expected_serials.size() << ","
               << "\"reconfiguring\":" << (reconfig_in_progress.load(std::memory_order_acquire) ? "true" : "false") << ","
               << "\"operating_mode\":\"" << operating_mode_name(operating_mode.load()) << "\","
               << "\"wideband_enabled\":" << (wideband_config.enabled.load() ? "true" : "false");

    // KerberosSDR support mode: manual-calibration workflow state for client UIs.
    status_json << ",\"external_noise\":" << (external_noise_mode.load() ? "true" : "false");
    // generic RTL-SDRs, no KrakenSDR: no coherent mode, no calibration
    status_json << ",\"generic_rtlsdr\":" << (generic_rtlsdr() ? "true" : "false");
    // per-port antenna bias tees (set_antenna_bias_tees): switchable at all
    // (not with generic RTL-SDRs, not on the Wideband variant), the mask in
    // effect (bit N = channel N; 0 when not available) and the channels that
    // can't be switched (CH0 under --ext_noise, CH7) - a client draws its
    // switches from these and num_channels
    status_json << ",\"antenna_bias_tees_available\":" << (antenna_bias_tees_available() ? "true" : "false")
                << ",\"antenna_bias_tee_mask\":" << antenna_bias_tees_in_effect()
                << ",\"antenna_bias_tee_reserved\":" << antenna_bias_tee_reserved_mask();
    // a client's scan holds the calibration (hold_calibration)
    status_json << ",\"calibration_hold\":" << (calibration_held() ? "true" : "false");
    // the per-bin EQ (on by default): switched on, and its taps applied to the
    // stream now (false while it is measured, outside coherent mode, and when
    // a calibration was refused it)
    status_json << ",\"per_bin_eq\":" << (per_bin_cal.enabled.load(std::memory_order_relaxed) ? "true" : "false")
                << ",\"per_bin_eq_applied\":"
                << (per_bin_cal.enabled.load(std::memory_order_relaxed) &&
                    per_bin_cal.ready.load(std::memory_order_acquire) ? "true" : "false");
    if (kerberos_mode.load()) {
        status_json << ",\"kerberos_mode\":true"
                    << ",\"kerberos_sw\":" << (kerberos_sw_mode.load() ? "true" : "false");
    }
    // Manual calibration (plain --kerberos, calibration_mode manual): the
    // calibration state; the mode, the manual workflow's state and the
    // per-channel lag / measured phase always (docs/dev/manual-calibration.md)
    if (manual_cal_only())
        status_json << ",\"calibration_state\":\"" << manual_calibration_state() << "\"";
    status_json << manual_cal_status_fields();

    // KrakenSDR Wideband (downconverter) variant state. center_freq above is
    // the true RF; this reports the fixed IF, injection side and computed LO.
    if (downconverter.enabled.load()) {
        status_json << ",\"downconverter\":{"
                    << "\"enabled\":true,"
                    << "\"if_hz\":" << WB_VARIANT_IF_HZ << ","
                    << "\"side\":\"" << mixer_side_name(downconverter.side.load()) << "\","
                    << "\"lo_hz\":" << downconverter.lo_hz.load() << ","
                    << "\"array\":" << downconverter.array_select.load() << ","
                    << "\"lo_current\":" << downconverter.lo_current.load()
                    << downconverter_status_json_fields()   // board fw + telemetry
                    << "}";
    }

    // Add per-tuner frequencies outside coherent mode (wideband scan /
    // independent), and independent mode's per-tuner gains (dB, -1 = auto)
    int num_active = active_num_elements.load();
    if (operating_mode.load() != OperatingMode::COHERENT) {
        status_json << ",\"tuner_frequencies\":[";
        for (int i = 0; i < num_active; i++) {
            if (i > 0) status_json << ",";
            status_json << wideband_config.get_tuner_frequency(i);
        }
        status_json << "]";
    }
    if (operating_mode.load() == OperatingMode::INDEPENDENT) {
        status_json << ",\"tuner_gains\":[";
        for (int i = 0; i < num_active; i++) {
            const int g = wideband_config.get_tuner_gain(i);
            if (i > 0) status_json << ",";
            status_json << (g == -1 ? -1.0f : g / 10.0f);
        }
        status_json << "]";
    }

    // Add cooldown status for drag-to-scroll feature
    if (phase_compensation) {
        bool cooldown = phase_compensation->cooldown_active.load();
        int remaining_ms = 0;
        if (cooldown) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - phase_compensation->last_frequency_change).count();
            remaining_ms = std::max(0, phase_compensation->stability_delay_override_ms.load() - static_cast<int>(elapsed));
        }
        status_json << ",\"cooldown_active\":" << (cooldown ? "true" : "false")
                   << ",\"cooldown_remaining_ms\":" << remaining_ms;

        // Applied per-channel calibration (the live closed-loop compensation
        // vector from the noise-source cal): gain in dB and phase in degrees.
        // Identity (0 dB / 0°) until the first apply; the reference channel is
        // always identity. Lock-free reads, cold path (2 Hz broadcast). Lets
        // clients/operators see the measured tuner gain mismatch directly.
        status_json << ",\"channel_comp\":[";
        for (int i = 0; i < num_active; i++) {
            const Complex c = phase_compensation->compensation_vector.load(i);
            const float amp_db = 20.0f * std::log10(std::max(std::abs(c), 1e-6f));
            const float phase_deg = std::arg(c) * 180.0f / static_cast<float>(M_PI);
            if (i > 0) status_json << ",";
            status_json << "{\"amp_db\":" << amp_db << ",\"phase_deg\":" << phase_deg << "}";
        }
        status_json << "]";
    }

    // Coherence health: a running tally of detected desync events and whether a
    // recovery (flush + recalibration) is in progress, so the UI/operator can see
    // that coherence was lost and is being restored.
    status_json << ",\"coherence_events\":" << coherence_event_count.load()
               << ",\"recovering\":" << (recovery_in_progress.load() ? "true" : "false")
               // channels whose lag calibration finds no correlation peak
               // (stream skew beyond +-NUM_SAMPLES; config.h LAG_NO_PEAK_*)
               << ",\"lag_no_peak\":" << lag_no_peak_json()
               // whole sets dropped at L2-raw since the start (the conversion
               // couldn't keep up; each told to the 8091 clients in the stream)
               << ",\"raw_sets_dropped\":" << l2_raw_dropped_sets.load(std::memory_order_relaxed)
               // times the conversion took realtime priority to catch up
               << ",\"conversion_boosts\":" << convert_boosts.load(std::memory_order_relaxed)
               // the last calibration check and whether one runs (web STATE: same object)
               << ",\"cal_check\":" << cal_check_json();

    // Sweep mode's plan and progress (always present; sweep.hpp)
    status_json << ",\"sweep\":" << sweep_status_json();

    // the suite's version (core/version_info.hpp; kraken_doa shows it in its
    // sidebar's tooltip)
    status_json << ",\"version\":" << appver::json();

    // the station's identity (set_station_identity; core/station_identity.hpp)
    status_json << ",\"station\":" << station::json();

    status_json << "}";
    return status_json.str();
}

void TcpControlServer::broadcast_status() {
    std::lock_guard<std::mutex> lock(clients_mutex);

    // Remove inactive clients
    clients.erase(std::remove_if(clients.begin(), clients.end(),
        [](const auto& client) { return !client->active; }), clients.end());

    if (clients.empty()) return;

    const std::string status_str = build_status_json(false) + "\n";

    // Send to all connected clients. Queued, never blocking: this runs on the
    // status broadcaster thread while holding clients_mutex, so a blocking
    // send() here would freeze the control loop (no accepts, no commands) and
    // every other clients_mutex user for as long as the client stayed stuck.
    for (auto& client : clients) {
        if (client->active) {
            queue_output(client.get(), status_str);
        }
    }
}

void TcpControlServer::control_loop() {
    while (running) {
        fd_set read_fds, write_fds;
        FD_ZERO(&read_fds);
        FD_ZERO(&write_fds);
        FD_SET(server_socket, &read_fds);

        int max_fd = server_socket;

        // Add existing clients to read set
        {
            std::lock_guard<std::mutex> lock(clients_mutex);

            // Reap clients that went inactive since the last pass - the
            // TcpClient destructor closes the fd. Pruning used to happen only
            // in broadcast_status(), so a stalled broadcaster leaked one fd per
            // reconnect until accept() started failing.
            clients.erase(std::remove_if(clients.begin(), clients.end(),
                [](const auto& client) { return !client->active; }), clients.end());

            for (const auto& client : clients) {
                if (client->active) {
                    FD_SET(client->socket, &read_fds);
                    // Only watch for writability while output is pending -
                    // an idle socket is writable every pass and would spin.
                    if (!client->tx_buffer.empty()) {
                        FD_SET(client->socket, &write_fds);
                    }
                    max_fd = std::max(max_fd, client->socket);
                }
            }
        }

        timeval timeout{0, 100000}; // 100ms timeout
        int result = sock_select(max_fd + 1, &read_fds, &write_fds, nullptr, &timeout);
        if (result < 0) {
            // A failing select() returns at once: don't spin on it. (Windows
            // fails the whole call when broadcast_status() closed a reaped
            // client's socket after the sets were built.)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        if (result > 0) {
            // Check for new connections
            if (FD_ISSET(server_socket, &read_fds)) {
                sockaddr_in client_addr{};
                socklen_t addr_len = sizeof(client_addr);
                // sock_accept: on Windows also not inherited by child processes
                int client_socket = sock_accept(server_socket, (sockaddr*)&client_addr, &addr_len);
                
                if (client_socket >= 0) {
                    std::lock_guard<std::mutex> lock(clients_mutex);
                    // select() cannot watch an fd at or beyond FD_SETSIZE, and
                    // FD_SET on one corrupts memory - refuse rather than risk it.
                    // (Windows: an fd_set is a list of FD_SETSIZE sockets of any
                    // handle value - there it is the count that matters, the
                    // listener + the clients already in the set.)
                    if (!sock_fits_fd_set(client_socket, static_cast<int>(clients.size()) + 1) ||
                        clients.size() >= MAX_CONTROL_CLIENTS) {
                        std::cerr << "TCP Control: refusing connection (fd " << client_socket
                                  << ", " << clients.size() << " clients)" << std::endl;
                        sock_close(client_socket);
                    } else {
                        // Non-blocking: every write to this socket goes through
                        // flush_output(), which treats EAGAIN as back-pressure.
                        set_socket_nonblocking(client_socket);
                        // Small commands, each answered at once: no Nagle.
                        // A reply queued while the 2 Hz status broadcast is
                        // still unacknowledged otherwise waits for the
                        // client's delayed ACK - Windows' ~200 ms; on a Pi 5
                        // every ~10th drag reply came 40-47 ms after a
                        // broadcast that fell inside the step (Linux's 40 ms
                        // delayed ACK; ~12 ms late) while this was set on
                        // Windows only - with it on Linux too: 0 late replies
                        // in 4 Pi drag runs (2026-10-20). Not on 8091 / 1234:
                        // bulk sample streams, where Nagle only merges a
                        // block's tail.
                        const int nodelay = 1;
                        sock_setsockopt(client_socket, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                        clients.push_back(std::make_unique<TcpClient>(client_socket));
                        std::cout << "TCP Control: Client connected from " << inet_ntoa(client_addr.sin_addr) << std::endl;
                    }
                }
            }

            // Check existing clients for data
            std::lock_guard<std::mutex> lock(clients_mutex);
            for (auto& client : clients) {
                if (client->active && FD_ISSET(client->socket, &write_fds)) {
                    flush_output(client.get());
                }
                if (client->active && FD_ISSET(client->socket, &read_fds)) {
                    handle_client_data(client.get());
                }
            }
        }
    }
}

void TcpControlServer::handle_client_data(TcpClient* client) {
    char buffer[1024];
    ssize_t bytes_read = sock_recv(client->socket, buffer, sizeof(buffer), 0);

    if (bytes_read < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return;  // spurious readability on the non-blocking socket, not a drop
    }
    if (bytes_read <= 0) {
        client->active = false;
        return;
    }

    client->rx_buffer.append(buffer, static_cast<size_t>(bytes_read));

    // Extract every complete top-level JSON object from the stream and
    // process each one. The old line-splitting parser lost commands two
    // ways: several commands coalesced into one TCP segment (the DoA
    // client's startup settings replay - Nagle merges its back-to-back
    // sends) were handed to process_command() as ONE string, which matched
    // only the first command it searched for; and a command split across
    // recv() calls was parsed as two broken fragments. Quote-aware brace
    // matching so braces inside string values don't confuse the scan.
    size_t start = 0;
    while (true) {
        // Skip inter-command whitespace / newline framing
        while (start < client->rx_buffer.size() &&
               (client->rx_buffer[start] == '\n' || client->rx_buffer[start] == '\r' ||
                client->rx_buffer[start] == ' '  || client->rx_buffer[start] == '\t')) {
            start++;
        }
        if (start >= client->rx_buffer.size()) break;

        if (client->rx_buffer[start] != '{') {
            // Garbage before any object: drop up to the next newline
            size_t nl = client->rx_buffer.find('\n', start);
            if (nl == std::string::npos) {
                // ...of a sane length: an endless one is hung up on, not
                // dropped piece by piece - the "HTTP/" looked for below could
                // sit on a cut (a request line as long as the buffer)
                if (client->rx_buffer.size() - start > MAX_RX_BUFFER) {
                    client->rx_buffer.clear();
                    client->active = false;
                    return;
                }
                break;  // wait for more data
            }
            // ...but an HTTP request is a web page (fetch/form POST to this
            // port): its header lines would be dropped and a JSON body run as
            // a command - a cross-protocol attack around 8070's origin and
            // host checks. Real clients send only JSON: hang up.
            if (client->rx_buffer.substr(start, nl - start).find("HTTP/") != std::string::npos) {
                static auto last_log = std::chrono::steady_clock::time_point{};
                const auto now = std::chrono::steady_clock::now();
                if (now - last_log > std::chrono::seconds(10)) {  // a page may retry in a loop
                    last_log = now;
                    std::cerr << "Control port: HTTP request refused (web pages may not send commands)" << std::endl;
                }
                client->rx_buffer.clear();
                client->active = false;
                return;
            }
            start = nl + 1;
            continue;
        }

        const size_t end = json_object_end(client->rx_buffer, start);
        if (end == std::string::npos) break;  // incomplete - wait for more data

        // compact: the handlers match "key":"value" with no whitespace
        std::string command = compact_json(client->rx_buffer.substr(start, end - start + 1));
        start = end + 1;

#ifdef _WIN32
        // latest wins (see superseding_key); not during a reconfiguration,
        // which refuses the command anyway
        read_available(client);
        if (!reconfig_in_progress.load(std::memory_order_acquire) &&
            superseded_by_next(client->rx_buffer, start, command)) {
            queue_output(client, "{\"status\":\"success\",\"superseded\":true}\n");
            continue;
        }
#endif

        try {
            auto response = process_command(command);
            queue_output(client, response + "\n");
        } catch (const std::exception& e) {
            queue_output(client,
                         "{\"status\":\"error\",\"message\":\"" + std::string(e.what()) + "\"}\n");
        }
    }

    client->rx_buffer.erase(0, start);
    // A sender that never completes an object must not grow the buffer forever
    if (client->rx_buffer.size() > MAX_RX_BUFFER) client->rx_buffer.clear();
}

std::string TcpControlServer::process_command(const std::string& json_str) {
    // Station identity (docs/dev/station-identity.md): {"command":
    // "set_station_identity","callsign":"<text>","color":"<id>"} from
    // kraken_doa's Station Information. FIRST, before every other command -
    // get_status, restart and the element-count refusal too: the matchers
    // below look for their command word anywhere in the text, so a callsign
    // that is one ("restart", "get_status", "set_frequency") would run it.
    // Parsed as a real JSON object: only a top-level "command" of
    // set_station_identity is this command, and one that names it but is
    // malformed gets an error - it never reaches the substring matchers.
    // Touches no device, so it is answered during a reconfiguration too.
    if (json_str.find("set_station_identity") != std::string::npos) {
        std::string callsign, color, error;
        switch (station::parse_command(json_str, callsign, color, error)) {
            case station::CommandParse::OK:
                if (station::set(callsign, color)) {
                    settings::save();
                    std::cout << "Station identity: callsign \"" << callsign << "\", colour " << color << std::endl;
                }
                return "{\"status\":\"success\",\"station\":" + station::json() + "}";
            case station::CommandParse::BAD:
                return "{\"status\":\"error\",\"message\":\"" + station::json_escape(error) + "\"}";
            case station::CommandParse::NOT_THIS:
                break;   // the word is in some other command's value
        }
    }

    // While an element-count reconfiguration owns the devices, refuse every
    // command except get_status: most handlers touch device handles that are
    // being closed/reopened on another thread.
    if (reconfig_in_progress.load(std::memory_order_acquire) &&
        json_str.find("\"get_status\"") == std::string::npos) {
        return "{\"status\":\"error\",\"message\":\"Element-count reconfiguration in progress - retry shortly\"}";
    }

    // Current status on demand (same object the 2 Hz broadcast carries).
    // Documented in the READMEs/CLAUDE.md but used to fall through to
    // "Unknown command".
    if (json_str.find("\"get_status\"") != std::string::npos) {
        return build_status_json(true);
    }

    // Restart: {"command":"restart"} (kraken_doa's ↻ Restart software). The
    // normal shutdown (dongles released, noise source off), then exit with
    // KRAKEN_RESTART_EXIT - the status the supervisor that started heimdall
    // restarts it on (run.sh's supervisor / headless loop, Docker's restart
    // policy, krakensdr.exe set it). Without one nothing would start heimdall
    // again, so it is refused.
    // (core/restart.hpp, shared with the 8070 page's Restart button)
    if (json_str.find("\"restart\"") != std::string::npos) {
        if (!request_supervised_restart("control port"))
            return std::string("{\"status\":\"error\",\"message\":\"") + RESTART_REFUSED_REASON + "\"}";
        return "{\"status\":\"success\",\"message\":\"restarting\"}";
    }

    // A number field "key":<n> (false if absent / not a finite number)
    auto num_field = [&](const char* key, double& out) {
        const std::string k = std::string("\"") + key + "\":";
        size_t p = json_str.find(k);
        if (p == std::string::npos) return false;
        p += k.size();
        const std::string v = json_str.substr(p, json_str.find_first_of(",}", p) - p);
        try { out = std::stod(v); } catch (...) { return false; }
        return std::isfinite(out);
    };

    // Operating mode: {"command":"set_operating_mode","mode":"coherent|wideband|independent|sweep"}
    // wideband spreads the tuners around the current frequency; independent
    // keeps them where they are (then set_independent_tuner per tuner);
    // sweep hops the plan's tuners (set_sweep); coherent retunes all to the
    // current frequency and recalibrates.
    if (json_str.find("\"set_operating_mode\"") != std::string::npos) {
        OperatingMode target;
        if (json_str.find("\"mode\":\"independent\"") != std::string::npos) target = OperatingMode::INDEPENDENT;
        else if (json_str.find("\"mode\":\"wideband\"") != std::string::npos) target = OperatingMode::WIDEBAND_SCAN;
        else if (json_str.find("\"mode\":\"coherent\"") != std::string::npos) target = OperatingMode::COHERENT;
        else if (json_str.find("\"mode\":\"sweep\"") != std::string::npos) target = OperatingMode::SWEEP;
        else return "{\"status\":\"error\",\"message\":\"mode must be coherent, wideband, independent or sweep\"}";
        if (target != OperatingMode::COHERENT && discrete_scanner.enabled.load())
            return "{\"status\":\"error\",\"message\":\"stop the scanner first\"}";
        const bool changed = set_operating_mode(target, devices);
        if (changed && target == OperatingMode::WIDEBAND_SCAN)
            setup_wideband_frequencies(current_frequency.load(), devices);
        if (!changed && operating_mode.load() != target) {
            if (reconfig_in_progress.load(std::memory_order_acquire))
                return "{\"status\":\"error\",\"message\":\"Element-count reconfiguration in progress - retry shortly\"}";
            if (const char* why = generic_mode_refusal(target))
                return "{\"status\":\"error\",\"message\":\"" + std::string(why) + "\"}";
            return "{\"status\":\"error\",\"message\":\"" + std::string(operating_mode_name(target)) +
                   " mode refused (not available on this hardware)\"}";
        }
        return "{\"status\":\"success\",\"operating_mode\":\"" +
               std::string(operating_mode_name(operating_mode.load())) + "\"}";
    }

    // Independent mode, one tuner:
    // {"command":"set_independent_tuner","channel":N[,"frequency":Hz][,"gain":dB (-1 = auto)]}
    if (json_str.find("\"set_independent_tuner\"") != std::string::npos) {
        double ch_d, f_d = 0, g_d = 0;
        if (!num_field("channel", ch_d) || ch_d < 0 || ch_d >= NUM_DEVICES)
            return "{\"status\":\"error\",\"message\":\"channel required\"}";
        const bool have_f = num_field("frequency", f_d), have_g = num_field("gain", g_d);
        if (!have_f && !have_g) return "{\"status\":\"error\",\"message\":\"frequency and/or gain required\"}";
        const uint64_t f = (have_f && f_d > 0 && f_d < 1e12) ? static_cast<uint64_t>(std::llround(f_d)) : 0;
        if (have_f && f == 0) return "{\"status\":\"error\",\"message\":\"bad frequency\"}";
        // dB like set_gain (negative = auto), rounded: 49.6 * 10 is 495.99..
        const int g = !have_g ? -999 : (g_d < 0 ? -1 : static_cast<int>(std::lround(g_d * 10.0)));
        std::string err;
        if (!set_independent_tuner(static_cast<int>(ch_d), f, g, devices, &err))
            return "{\"status\":\"error\",\"message\":\"" + err + "\"}";
        const int ch = static_cast<int>(ch_d);
        const int tg = wideband_config.get_tuner_gain(ch);
        std::ostringstream o;
        o << "{\"status\":\"success\",\"channel\":" << ch << ",\"frequency\":" << wideband_config.get_tuner_frequency(ch)
          << ",\"gain\":" << (tg == -1 ? -1.0 : tg / 10.0) << "}";
        return o.str();
    }

    // Sweep mode's look on a held round (C1 of kraken_doa_v2/docs/dev/
    // signal-classifier.md; docs/dev/operating-modes.md, "Looks on a held round"):
    // {"command":"set_sweep_look","round":r,"packets":P} - ONE dwell on round
    // r lasts until P valid sets went out; "packets":0 cancels (the round then
    // ignored, may be left out). Only in sweep mode; anything else is an
    // error that changes nothing. Before set_sweep_gains / set_sweep (the
    // substring matchers: its name starts with theirs).
    if (json_str.find("\"set_sweep_look\"") != std::string::npos) {
        // every refusal starts "set_sweep_look: " - a client tells its own refusal from another
        // command's by it (Signal ID counts and logs it)
        auto error = [](const std::string& m) { return "{\"status\":\"error\",\"message\":\"set_sweep_look: " + m + "\"}"; };
        // "key": a JSON number (whitespace around the colon allowed):
        // 1 = out, 0 = absent, -1 = not a number
        auto number = [&](const char* key, double& out) -> int {
            const std::string k = std::string("\"") + key + "\"";
            size_t p = json_str.find(k);
            if (p == std::string::npos) return 0;
            p += k.size();
            while (p < json_str.size() && std::isspace(static_cast<unsigned char>(json_str[p]))) p++;
            if (p >= json_str.size() || json_str[p] != ':') return -1;
            p++;
            while (p < json_str.size() && std::isspace(static_cast<unsigned char>(json_str[p]))) p++;
            const std::string v = json_str.substr(p, json_str.find_first_of(",}] \t\r\n", p) - p);
            if (!json_number_text(v)) return -1;
            try { out = std::stod(v); } catch (...) { return -1; }
            return std::isfinite(out) ? 1 : -1;
        };
        double pk = 0, rd = 0;
        const int has_p = number("packets", pk);
        if (has_p == 0) return error("needs packets (0 cancels)");
        if (has_p < 0 || pk < 0 || pk != std::floor(pk) || pk > SWEEP_LOOK_PACKETS_MAX)
            return error("packets must be a whole number 0-" + std::to_string(SWEEP_LOOK_PACKETS_MAX));
        int64_t round = -1;
        if (pk > 0) {
            const int has_r = number("round", rd);
            if (has_r == 0) return error("needs round (0 - the plan's rounds - 1)");
            if (has_r < 0 || rd < 0 || rd != std::floor(rd) || rd > 1e9)
                return error("round must be a whole number (0 - the plan's rounds - 1)");
            round = static_cast<int64_t>(rd);
        }
        if (std::string e = apply_sweep_look(round, static_cast<uint32_t>(pk)); !e.empty()) return error(e);
        return "{\"status\":\"success\",\"look\":{\"round\":" + std::to_string(round) + ",\"packets\":" +
               std::to_string(static_cast<uint32_t>(pk)) + "}}";
    }

    // Sweep mode's gain by region (docs/dev/operating-modes.md, "Gain by region"):
    // {"command":"set_sweep_gains","points_hz":[f1,..,fn],"gains_db":[g0,..,gn]} -
    // n <= 64 points (whole Hz, strictly rising), n + 1 gains (dB, 0-50; not
    // the AGC); both [] = no table (the sweep takes the common gain again).
    // All or nothing; the reply carries the table as applied (each gain the
    // nearest of the tuners' list). Accepted in every mode, used in sweep mode
    // from the next hop on; not saved (the client sends it after every set_sweep)
    if (json_str.find("\"set_sweep_gains\"") != std::string::npos) {
        auto error = [](const std::string& m) { return "{\"status\":\"error\",\"message\":\"" + m + "\"}"; };
        std::vector<double> pts, gns;
        std::string err;
        if (!json_number_list(json_str, "points_hz", pts, err))
            return error(err.empty() ? "set_sweep_gains needs points_hz (a list, [] = no points)" : err);
        if (!json_number_list(json_str, "gains_db", gns, err))
            return error(err.empty() ? "set_sweep_gains needs gains_db (a list, [] with no points = no table)" : err);
        std::string applied;
        if (std::string e = apply_sweep_gains(pts, gns, applied); !e.empty()) return error(e);
        return "{\"status\":\"success\"," + applied + "}";
    }

    // Sweep mode's plan (kraken_doa_v2/docs/dev/sweep-mode.md, "The contract"):
    // {"command":"set_sweep"[,"first_center_hz":F0,"step_hz":S,"steps":H]
    //  [,"tuners":[i,j,..]][,"dwell_ms":D][,"settle_ms":T][,"run":true|false]}
    // Accepted in every mode, used in sweep mode, persisted. All or nothing:
    // a bad field changes nothing.
    if (json_str.find("\"set_sweep\"") != std::string::npos) {
        auto error = [](const std::string& m) { return "{\"status\":\"error\",\"message\":\"" + m + "\"}"; };
        // The value after "key" (whitespace allowed around the colon); npos if absent
        auto value_at = [&](const char* key) -> size_t {
            const std::string k = std::string("\"") + key + "\"";
            size_t p = json_str.find(k);
            if (p == std::string::npos) return p;
            p += k.size();
            while (p < json_str.size() && std::isspace(static_cast<unsigned char>(json_str[p]))) p++;
            if (p >= json_str.size() || json_str[p] != ':') return std::string::npos;
            p++;
            while (p < json_str.size() && std::isspace(static_cast<unsigned char>(json_str[p]))) p++;
            return p;
        };
        auto json_number = [](const std::string& v) { return json_number_text(v); };
        // A whole, non-negative JSON number no larger than `max`
        auto whole = [&](const char* key, uint64_t max, uint64_t& out, std::string& err) {
            const size_t p = value_at(key);
            if (p == std::string::npos) return false;
            const std::string v = json_str.substr(p, json_str.find_first_of(",}] \t\r\n", p) - p);
            double d = 0;
            if (json_number(v)) {
                try { d = std::stod(v); } catch (...) { d = NAN; }
            } else {
                d = NAN;
            }
            if (!std::isfinite(d) || d < 0 || d != std::floor(d) || d > static_cast<double>(max)) {
                err = std::string(key) + " must be a whole number 0-" + std::to_string(max);
                return false;
            }
            out = static_cast<uint64_t>(d);
            return true;
        };
        SweepRequest req;
        std::string err;
        uint64_t f0 = 0, step = 0, steps = 0, v = 0;
        const bool h_f0 = whole("first_center_hz", 10'000'000'000ULL, f0, err);
        if (!err.empty()) return error(err);
        const bool h_step = whole("step_hz", 10'000'000'000ULL, step, err);
        if (!err.empty()) return error(err);
        const bool h_steps = whole("steps", 1'000'000ULL, steps, err);
        if (!err.empty()) return error(err);
        if (h_f0 || h_step || h_steps) {
            if (!(h_f0 && h_step && h_steps))
                return error("first_center_hz, step_hz and steps go together");
            req.has_plan = true;
            req.first_center_hz = f0;
            req.step_hz = step;
            req.steps = static_cast<uint32_t>(steps);
        }
        if (whole("dwell_ms", 1'000'000ULL, v, err)) { req.has_dwell = true; req.dwell_ms = static_cast<uint32_t>(v); }
        if (!err.empty()) return error(err);
        if (whole("settle_ms", 1'000'000ULL, v, err)) { req.has_settle = true; req.settle_ms = static_cast<uint32_t>(v); }
        if (!err.empty()) return error(err);
        if (const size_t p = value_at("run"); p != std::string::npos) {
            // the literal and then a delimiter ("truex" is not true)
            auto literal = [&](const char* w) {
                const size_t n = std::strlen(w);
                return json_str.compare(p, n, w) == 0 &&
                       (p + n >= json_str.size() || std::strchr(",} \t\r\n", json_str[p + n]) != nullptr);
            };
            if (literal("true")) req.run = true;
            else if (literal("false")) req.run = false;
            else return error("run must be true or false");
            req.has_run = true;
        }
        if (const size_t p = value_at("tuners"); p != std::string::npos) {
            const size_t close = json_str.find(']', p);
            if (json_str[p] != '[' || close == std::string::npos) return error("tuners must be a list of tuner numbers");
            std::stringstream ss(json_str.substr(p + 1, close - p - 1));
            std::string tok;
            while (std::getline(ss, tok, ',')) {
                tok.erase(std::remove_if(tok.begin(), tok.end(), [](unsigned char c) { return std::isspace(c); }),
                          tok.end());
                if (tok.empty()) {
                    if (ss.eof() && req.tuners.empty()) break;  // "[]"
                    return error("tuners must be a list of tuner numbers");
                }
                double d = NAN;
                if (json_number(tok)) {
                    try { d = std::stod(tok); } catch (...) { d = NAN; }
                }
                if (!std::isfinite(d) || d != std::floor(d) || d < -1e6 || d > 1e6)
                    return error("tuners must be a list of tuner numbers");
                req.tuners.push_back(static_cast<int>(d));
            }
            req.has_tuners = true;
        }
        if (std::string e = apply_sweep_request(req); !e.empty()) return error(e);
        return "{\"status\":\"success\",\"sweep\":" + sweep_status_json() + "}";
    }

    // Runtime element-count change: {"command":"set_num_elements","num_elements":N}
    // Stops the pipeline, closes and reopens devices, restarts, then runs a
    // full recalibration. Runs on a detached worker (takes seconds); watch the
    // "reconfiguring" status field and phase_state for completion.
    if (json_str.find("\"set_num_elements\"") != std::string::npos) {
        size_t pos = json_str.find("\"num_elements\":");
        if (pos == std::string::npos) {
            return "{\"status\":\"error\",\"message\":\"Missing num_elements field\"}";
        }
        pos += 15;
        size_t end_pos = json_str.find_first_of(",}", pos);
        int n;
        try {
            n = std::stoi(json_str.substr(pos, end_pos - pos));
        } catch (...) {
            return "{\"status\":\"error\",\"message\":\"Invalid num_elements value\"}";
        }
        // Generic RTL-SDR mode: the count is what was opened at startup
        if (generic_rtlsdr()) {
            if (n == active_num_elements.load())
                return "{\"status\":\"success\",\"num_elements\":" + std::to_string(n) + ",\"message\":\"already active\"}";
            std::string err;
            reconfigure_num_elements_precheck(n, err);
            return "{\"status\":\"error\",\"message\":\"" + err + "\"}";
        }
        const int max_n = static_cast<int>(expected_serials.size());
        if (n < 2 || n > max_n) {
            return "{\"status\":\"error\",\"message\":\"num_elements must be 2-" + std::to_string(max_n) + "\"}";
        }
        // (Unless the pipeline is down after a failed reconfiguration: then
        // the same count is a retry that reopens the devices.)
        if (n == active_num_elements.load() && pipeline_running.load(std::memory_order_acquire)) {
            remember_num_elements(n);  // still an explicit choice: save it
            return "{\"status\":\"success\",\"num_elements\":" + std::to_string(n) + ",\"message\":\"already active\"}";
        }
        if (std::string err; !reconfigure_num_elements_precheck(n, err)) {
            return "{\"status\":\"error\",\"message\":\"" + err + "\"}";
        }
        std::thread([n]() {
            std::string err;
            if (!reconfigure_num_elements(n, err)) {
                std::cerr << "Element-count change to " << n << " failed: " << err << std::endl;
            }
        }).detach();
        return "{\"status\":\"success\",\"num_elements\":" + std::to_string(n) +
               (manual_cal_only() ? ",\"message\":\"reconfiguration started (devices reopen; manual calibration: uncalibrated after it)\"}"
                                  : ",\"message\":\"reconfiguration started (devices reopen + full recalibration)\"}");
    }

    // Per-port antenna bias tees (DC on the antenna ports, for active
    // antennas and LNAs): {"command":"set_antenna_bias_tees","mask":N}, bit N
    // = channel N - what heimdall's web page sends as ANT_BIAS_MASK, through
    // the same request_antenna_bias_tees() (checks, GPIO writes, saved). Only
    // the open channels take the new value; CH0 stays off under --ext_noise.
    // Every reply carries the mask in effect, an error reply too (as a failed
    // retune replies the frequency in effect).
    if (json_str.find("\"set_antenna_bias_tees\"") != std::string::npos) {
        constexpr uint32_t all_bits = NUM_DEVICES >= 32 ? ~0u : ((1u << (NUM_DEVICES % 32)) - 1);
        auto reply = [](const char* status, const std::string& message) {
            std::string r = std::string("{\"status\":\"") + status + "\"";
            if (!message.empty()) r += ",\"message\":\"" + message + "\"";
            return r + ",\"antenna_bias_tee_mask\":" + std::to_string(antenna_bias_tees_in_effect()) + "}";
        };
        double m = 0;
        if (!num_field("mask", m) || m < 0 || m > all_bits || m != std::floor(m))
            return reply("error", "mask must be a whole number 0-" + std::to_string(all_bits) + " (bit N = channel N)");
        const uint32_t requested = static_cast<uint32_t>(m);
        const std::string err = request_antenna_bias_tees(requested, devices);
        if (!err.empty()) return reply("error", err);
        if ((requested & 1u) && external_noise_mode.load())
            return reply("success", "CH0 is reserved for the external noise source (--ext_noise) - left off");
        return reply("success", "");
    }

    // Simple JSON parsing for command processing
    if (json_str.find("\"set_frequency\"") != std::string::npos) {
        size_t freq_pos = json_str.find("\"frequency\":");
        if (freq_pos != std::string::npos) {
            freq_pos += 12; // Skip "frequency":
            size_t end_pos = json_str.find_first_of(",}", freq_pos);
            if (end_pos != std::string::npos) {
                std::string freq_str = json_str.substr(freq_pos, end_pos - freq_pos);
                // Range-check the double before the cast: a negative or huge
                // value would make the conversion undefined.
                const double freq_d = std::stod(freq_str);
                const uint64_t frequency = (freq_d > 0 && freq_d < 1e12) ? static_cast<uint64_t>(std::llround(freq_d)) : 0;  // rounded, not truncated

                // Valid RF range: tuner limits normally; in the wideband
                // variant the union of all three injection sides' spans -
                // the retune auto-switches side (and antenna ring) as needed.
                uint64_t rf_min, rf_max;
                rf_frequency_range(rf_min, rf_max);

                if (frequency >= rf_min && frequency <= rf_max) {
                    // Sweep mode: the plan sets the frequencies
                    if (operating_mode.load() == OperatingMode::SWEEP) {
                        return "{\"status\":\"error\",\"message\":\"the sweep plan sets the frequencies in sweep "
                               "mode (set_sweep)\",\"frequency\":" + std::to_string(current_frequency.load()) + "}";
                    }
                    // In wideband mode, SKIP update_sdr_settings (which sets all tuners to same freq)
                    // and ONLY call setup_wideband_frequencies (which sets each tuner to its spread freq)
                    // This prevents a race condition where packets briefly show all tuners at same frequency
                    if (operating_mode.load() == OperatingMode::WIDEBAND_SCAN) {
                        std::lock_guard<std::mutex> lock(settings_mutex);
                        // Update base frequency tracking
                        current_frequency = frequency;
                        // Directly set spread frequencies - no cooldown needed in wideband mode
                        setup_wideband_frequencies(frequency, devices);
                        std::cout << "Wideband frequency changed to " << (frequency / 1e6) << " MHz" << std::endl;
                        return "{\"status\":\"success\",\"frequency\":" + std::to_string(frequency) + "}";
                    }

                    // Enter the cooldown BEFORE the hardware moves, so clients
                    // see WAITING_FOR_STABILITY (and hold DoA) for every frame
                    // taken while it moves, not only once it is done:
                    //  - Windows retunes the tuners one after the other (the
                    //    array is split across two frequencies meanwhile);
                    //  - the wideband board's LO write takes tens of ms on any
                    //    OS, and until this ran first every retune sent 3-13
                    //    frames (up to 0.44 s) flagged CONVERGED with the old
                    //    calibration on the new LO - phase off by anything up
                    //    to 180 degrees.
#ifdef _WIN32
                    const bool cooldown_first = true;
#else
                    const bool cooldown_first = downconverter.enabled.load();
#endif
                    if (cooldown_first && frequency != current_frequency.load())
                        cooldown_before_change("Frequency changing");
                    // Coherent mode: update all tuners to same frequency
                    SdrUpdateResult res;
                    bool changed = update_sdr_settings(frequency, -999, devices, &res);
                    // Skip the cooldown override during a coherence recovery: the
                    // hardware is already retuned and the recovery recalibrates
                    // lag+phase at the new frequency; clobbering its state / killing
                    // the noise source here would wedge phase calibration.
                    // (begin_retune_cooldown restarts a running recovery's phase
                    // measurement instead - see recovery_settings_changed)
                    if (changed) {
                        // Coherent mode: start the cooldown instead of an immediate
                        // calibration, so rapid frequency scrolling doesn't trigger one
                        // (--kerberos: marks the calibration STALE instead)
                        begin_retune_cooldown("Frequency changed");
                    }
                    if (!res.ok()) return settings_error_reply(res, true);
                    return "{\"status\":\"success\",\"frequency\":" + std::to_string(frequency) + "}";
                } else {
                    return "{\"status\":\"error\",\"message\":\"Frequency out of range (" +
                           std::to_string(rf_min / 1000000) + "-" +
                           std::to_string(rf_max / 1000000) + " MHz)\"}";
                }
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid frequency format\"}";
    }

    // Wideband variant: manual mixer-side override. High (LO = IF + RF)
    // covers 24-4132 MHz with an inverted spectrum (corrected in software);
    // low (LO = IF - RF) is upright but caps the RF below the IF; below
    // (LO = RF - IF) is upright and the only side past 4132 MHz (up to
    // 6668 MHz). The side normally follows the frequency automatically
    // (wideband_retune_rf: high below WB_SIDE_CROSSOVER_HZ, below from it up,
    // re-applied when a retune crosses that frequency); this override only
    // accepts sides that can reach
    // the CURRENT RF - the client UI greys the others out.
    if (json_str.find("\"set_mixer_side\"") != std::string::npos) {
        if (!downconverter.enabled.load()) {
            return "{\"status\":\"error\",\"message\":\"Not in wideband variant mode (start with --wideband)\"}";
        }

        MixerSide side;
        if (json_str.find("\"side\":\"high\"") != std::string::npos) {
            side = MixerSide::HIGH;
        } else if (json_str.find("\"side\":\"low\"") != std::string::npos) {
            side = MixerSide::LOW;
        } else if (json_str.find("\"side\":\"below\"") != std::string::npos) {
            side = MixerSide::BELOW;
        } else {
            return "{\"status\":\"error\",\"message\":\"side must be \\\"high\\\", \\\"low\\\" or \\\"below\\\"\"}";
        }

        std::string side_json = std::string("\"side\":\"") + mixer_side_name(side) + "\"";

        // The side is about to move the LO and flip the spectrum: cooldown
        // first, as for a frequency change (only when the request will do
        // something - checked again under the lock below).
        if (side != downconverter.side.load() && downconverter_rf_valid(current_frequency.load(), side))
            cooldown_before_change("Mixer side changing");

        // RF read, checks and LO programming all under settings_mutex (every
        // retune path holds it): read before the lock, a retune landing in
        // between left the LO programmed for the previous frequency.
        uint64_t rf;
        {
            std::lock_guard<std::mutex> lock(settings_mutex);
            rf = current_frequency.load();

            if (side == downconverter.side.load()) {
                return "{\"status\":\"success\"," + side_json +
                       ",\"lo_hz\":" + std::to_string(downconverter.lo_hz.load()) + "}";
            }

            if (!downconverter_rf_valid(rf, side)) {
                uint64_t min_hz, max_hz;
                downconverter_rf_range(side, min_hz, max_hz);
                return "{\"status\":\"error\",\"message\":\"" +
                       std::string(mixer_side_name(side)) + " side cannot reach RF " +
                       std::to_string(rf / 1000000) + " MHz (covers " +
                       std::to_string(min_hz / 1000000) + "-" + std::to_string(max_hz / 1000000) +
                       " MHz)\"}";
            }

            if (!downconverter_set_side(side, rf)) {
                return "{\"status\":\"error\",\"message\":\"Failed to program downconverter LO\"}";
            }
        }
        std::cout << "Downconverter: mixer side set to " << mixer_side_name(side)
                  << " at RF " << rf / 1e6 << " MHz (spectral inversion "
                  << (side == MixerSide::HIGH ? "corrected in software" : "off")
                  << ")" << std::endl;

        // The LO moved AND the spectral orientation flipped, so the existing
        // phase calibration is invalid. Run the same cooldown -> phase-recal
        // flow a frequency change uses (skip during a coherence recovery,
        // which will recalibrate at the current settings anyway).
        begin_retune_cooldown("Mixer side changed");  // (restarts a running recovery's phase stage)

        return "{\"status\":\"success\"," + side_json +
               ",\"frequency\":" + std::to_string(rf) +
               ",\"lo_hz\":" + std::to_string(downconverter.lo_hz.load()) + "}";
    }

    // Wideband variant: select the antenna ring (0 = outer, 1 = center,
    // 2 = inner). Throws the on-board RF switches on the channel-0 chip.
    if (json_str.find("\"set_array\"") != std::string::npos) {
        if (!downconverter.enabled.load()) {
            return "{\"status\":\"error\",\"message\":\"Not in wideband variant mode (start with --wideband)\"}";
        }

        size_t pos = json_str.find("\"array\":");
        if (pos == std::string::npos) {
            return "{\"status\":\"error\",\"message\":\"Missing array field (0=outer, 1=center, 2=inner)\"}";
        }
        pos += 8;
        size_t end_pos = json_str.find_first_of(",}", pos);
        int array;
        try {
            array = std::stoi(json_str.substr(pos, end_pos - pos));
        } catch (...) {
            return "{\"status\":\"error\",\"message\":\"Invalid array value\"}";
        }
        if (array < 0 || array > 2) {
            return "{\"status\":\"error\",\"message\":\"array must be 0 (outer), 1 (center) or 2 (inner)\"}";
        }

        if (array == downconverter.array_select.load()) {
            return "{\"status\":\"success\",\"array\":" + std::to_string(array) + "}";
        }

        cooldown_before_change("Array changing");  // before the RF switches move, as for a frequency change

        downconverter.array_select.store(array);
        // Re-throw the switches for the new ring on whichever path (noise /
        // antennas) is currently routed.
        wideband_set_noise_path(bias_tee_enabled.load(), devices);
        std::cout << "Wideband: antenna array set to " << array
                  << " (0=outer, 1=center, 2=inner)" << std::endl;

        // A different ring means different cable/switch path lengths, so the
        // existing phase calibration is invalid. Run the same cooldown ->
        // phase-recal flow a frequency change uses (skip during a coherence
        // recovery, which recalibrates at current settings anyway).
        begin_retune_cooldown("Array changed");  // (restarts a running recovery's phase stage)

        return "{\"status\":\"success\",\"array\":" + std::to_string(array) + "}";
    }

    // Wideband variant: LO synthesizer output drive current (0-7). The LO is
    // shared by all mixers, so a drive change is common-mode across channels
    // and does not invalidate the phase calibration - no recal is triggered.
    // Diagnostic: fix the R820T IF VGA step on all tuners,
    // {"command":"set_if_vga","index":0-15}. Not persisted; the next gain
    // change re-applies the configured step (R820T_IF_VGA_* in config.h).
    if (json_str.find("\"set_if_vga\"") != std::string::npos) {
        size_t pos = json_str.find("\"index\":");
        if (pos == std::string::npos) {
            return "{\"status\":\"error\",\"message\":\"Missing index field (0-15)\"}";
        }
        pos += 8;
        int index;
        try {
            index = std::stoi(json_str.substr(pos, json_str.find_first_of(",}", pos) - pos));
        } catch (...) {
            return "{\"status\":\"error\",\"message\":\"Invalid index value\"}";
        }
        if (index < 0 || index > 15) {
            return "{\"status\":\"error\",\"message\":\"index must be 0-15\"}";
        }
        if (!set_if_vga_all(index, devices)) {
            return "{\"status\":\"error\",\"message\":\"Failed to set the IF VGA on some tuners\"}";
        }
        return "{\"status\":\"success\",\"if_vga_index\":" + std::to_string(index) + "}";
    }

    if (json_str.find("\"set_lo_current\"") != std::string::npos) {
        if (!downconverter.enabled.load()) {
            return "{\"status\":\"error\",\"message\":\"Not in wideband variant mode (start with --wideband)\"}";
        }

        size_t pos = json_str.find("\"current\":");
        if (pos == std::string::npos) {
            return "{\"status\":\"error\",\"message\":\"Missing current field (0-7)\"}";
        }
        pos += 10;
        size_t end_pos = json_str.find_first_of(",}", pos);
        int current;
        try {
            current = std::stoi(json_str.substr(pos, end_pos - pos));
        } catch (...) {
            return "{\"status\":\"error\",\"message\":\"Invalid current value\"}";
        }
        if (current < 0 || current > 7) {
            return "{\"status\":\"error\",\"message\":\"current must be 0-7\"}";
        }

        if (!downconverter_set_current(current)) {
            return "{\"status\":\"error\",\"message\":\"Failed to program LO current\"}";
        }
        return "{\"status\":\"success\",\"lo_current\":" + std::to_string(current) + "}";
    }

    if (json_str.find("\"set_stability_delay\"") != std::string::npos) {
        size_t pos = json_str.find("\"delay_ms\":");
        if (pos != std::string::npos) {
            pos += 11;
            size_t end_pos = json_str.find_first_of(",}", pos);
            if (end_pos != std::string::npos) {
                int delay_ms = std::stoi(json_str.substr(pos, end_pos - pos));
                if (delay_ms >= 100 && delay_ms <= 10000) {
                    if (phase_compensation) {
                        phase_compensation->stability_delay_override_ms = delay_ms;
                        std::cout << "Stability delay set to " << delay_ms << "ms" << std::endl;
                    }
                    return "{\"status\":\"success\",\"stability_delay_ms\":" + std::to_string(delay_ms) + "}";
                }
                return "{\"status\":\"error\",\"message\":\"Delay out of range (100-10000 ms)\"}";
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid delay format\"}";
    }

    // Calibration hold (the DoA client's saved-frequency scan while it
    // searches): {"command":"hold_calibration","hold_ms":N} - N > 0 holds
    // for N ms from now (a lease the client renews), 0 releases it and starts
    // a pending calibration at once. compensation.hpp
    if (json_str.find("\"hold_calibration\"") != std::string::npos) {
        size_t pos = json_str.find("\"hold_ms\":");
        if (pos != std::string::npos) {
            pos += 10;
            size_t end_pos = json_str.find_first_of(",}", pos);
            if (end_pos != std::string::npos) {
                const int hold_ms = std::stoi(json_str.substr(pos, end_pos - pos));
                if (hold_ms >= 0 && hold_ms <= 30000) {
                    set_calibration_hold(hold_ms);
                    return "{\"status\":\"success\",\"hold_ms\":" + std::to_string(hold_ms) + "}";
                }
                return "{\"status\":\"error\",\"message\":\"hold_ms out of range (0-30000)\"}";
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid hold_ms format\"}";
    }

    if (json_str.find("\"set_gain\"") != std::string::npos) {
        size_t gain_pos = json_str.find("\"gain\":");
        if (gain_pos != std::string::npos) {
            gain_pos += 7; // Skip "gain":
            size_t end_pos = json_str.find_first_of(",}", gain_pos);
            if (end_pos != std::string::npos) {
                std::string gain_str = json_str.substr(gain_pos, end_pos - gain_pos);
                const double gain_db = std::stod(gain_str);
                if (!std::isfinite(gain_db) || gain_db > 1000.0) {
                    return "{\"status\":\"error\",\"message\":\"Gain out of range (0-50 dB or auto)\"}";
                }
                // Round, don't truncate: 49.6 * 10 is 495.99.. in binary, so
                // the cast stored 495 (49.5 dB) instead of the tuner's 496.
                // Negative = auto.
                int gain = (gain_db < 0) ? -1 : static_cast<int>(std::lround(gain_db * 10.0));

                if (gain == -1 || (gain >= 0 && gain <= 500)) {
                    SdrUpdateResult res;
                    bool changed = update_sdr_settings(0, gain, devices, &res);
                    if (changed) {
                        // In wideband mode, skip cooldown - phase calibration is disabled anyway
                        if (operating_mode.load() != OperatingMode::COHERENT) {
                            std::cout << operating_mode_name(operating_mode.load()) << " gain changed to " << gain_db << " dB" << std::endl;
                        } else {
                            // (during a recovery this restarts its phase stage instead)
                            // Coherent mode: start the cooldown instead of an immediate
                            // calibration, so rapid gain adjustments don't trigger one
                            begin_retune_cooldown("Gain changed");
                        }
                    }
                    if (!res.ok()) return settings_error_reply(res, false);
                    std::ostringstream applied;
                    applied << (gain < 0 ? -1.0 : gain / 10.0);
                    return "{\"status\":\"success\",\"gain\":" + applied.str() + "}";
                } else {
                    return "{\"status\":\"error\",\"message\":\"Gain out of range (0-50 dB or auto)\"}";
                }
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid gain format\"}";
    }
    
    // RTL-TCP channel selection
    if (json_str.find("\"set_rtl_tcp_channel\"") != std::string::npos) {
        size_t channel_pos = json_str.find("\"channel\":");
        if (channel_pos != std::string::npos) {
            channel_pos += 10; // Skip "channel":
            size_t end_pos = json_str.find_first_of(",}", channel_pos);
            if (end_pos != std::string::npos) {
                std::string channel_str = json_str.substr(channel_pos, end_pos - channel_pos);
                int channel = std::stoi(channel_str);
                
                if (channel >= 0 && channel < active_num_elements.load()) {
                    // The server streams rtl_tcp_channel; its setter logs the change
                    if (rtl_tcp_server_ref) rtl_tcp_server_ref->set_source_channel(channel);
                    else rtl_tcp_channel = channel;
                    return "{\"status\":\"success\",\"rtl_tcp_channel\":" + std::to_string(channel) + "}";
                } else {
                    return "{\"status\":\"error\",\"message\":\"Channel out of range (0-" + std::to_string(active_num_elements.load() - 1) + ")\"}";
                }
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid channel format\"}";
    }

    // Wideband mode control
    if (json_str.find("\"set_wideband_mode\"") != std::string::npos) {
        size_t enable_pos = json_str.find("\"enable\":");
        if (enable_pos != std::string::npos) {
            enable_pos += 9; // Skip "enable":
            size_t end_pos = json_str.find_first_of(",}", enable_pos);
            if (end_pos != std::string::npos) {
                std::string enable_str = json_str.substr(enable_pos, end_pos - enable_pos);
                // Remove whitespace and quotes
                enable_str.erase(std::remove_if(enable_str.begin(), enable_str.end(), ::isspace), enable_str.end());
                bool enable = (enable_str.find("true") != std::string::npos);

                // Validate the optional base_frequency BEFORE switching mode,
                // so a bad value is refused without entering the scan.
                bool have_base = false;
                uint64_t base_freq = 0;
                if (size_t freq_pos = json_str.find("\"base_frequency\":"); enable && freq_pos != std::string::npos) {
                    freq_pos += 17; // Skip "base_frequency":
                    const std::string freq_str = json_str.substr(freq_pos, json_str.find_first_of(",}", freq_pos) - freq_pos);
                    if (!parse_rf_frequency(freq_str, base_freq)) return rf_range_error(freq_str);
                    have_base = true;
                }

                bool changed = set_wideband_mode(enable, devices);

                // CRITICAL FIX: Always apply base_frequency if provided, even if mode didn't change
                // This is essential for the discrete scanner which needs to retune while already in wideband mode
                if (enable && operating_mode.load() == OperatingMode::WIDEBAND_SCAN) {
                    if (have_base) {
                        setup_wideband_frequencies(base_freq, devices);
                        std::cout << "Wideband: Applied base_frequency " << base_freq/1e6 << " MHz" << std::endl;
                    } else if (changed) {
                        // Only use current frequency as default if mode just changed
                        setup_wideband_frequencies(current_frequency.load(), devices);
                    }
                }

                if (changed) {
                    return "{\"status\":\"success\",\"wideband_enabled\":" + std::string(enable ? "true" : "false") + "}";
                } else if (enable != (operating_mode.load() == OperatingMode::WIDEBAND_SCAN)) {
                    // Not already there: refused (Wideband variant, scanner, ...)
                    if (const char* why = generic_mode_refusal(OperatingMode::WIDEBAND_SCAN); enable && why)
                        return "{\"status\":\"error\",\"message\":\"" + std::string(why) + "\"}";
                    return "{\"status\":\"error\",\"message\":\"Wideband scan mode change refused\"}";
                } else {
                    return "{\"status\":\"success\",\"message\":\"Already in requested mode\"}";
                }
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid enable format\"}";
    }

    // Set wideband frequencies
    if (json_str.find("\"set_wideband_frequencies\"") != std::string::npos) {
        size_t freq_pos = json_str.find("\"base_frequency\":");
        if (freq_pos != std::string::npos) {
            freq_pos += 17; // Skip "base_frequency":
            size_t end_pos = json_str.find_first_of(",}", freq_pos);
            if (end_pos != std::string::npos) {
                std::string freq_str = json_str.substr(freq_pos, end_pos - freq_pos);
                uint64_t base_freq = 0;
                if (!parse_rf_frequency(freq_str, base_freq)) {
                    return rf_range_error(freq_str);
                }

                if (operating_mode.load() != OperatingMode::WIDEBAND_SCAN) {
                    return "{\"status\":\"error\",\"message\":\"Not in wideband scan mode\"}";
                }

                setup_wideband_frequencies(base_freq, devices);
                return "{\"status\":\"success\",\"base_frequency\":" + std::to_string(base_freq) + "}";
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid frequency format\"}";
    }

    // Set wideband edge clip
    if (json_str.find("\"set_wideband_edge_clip\"") != std::string::npos) {
        size_t clip_pos = json_str.find("\"edge_clip\":");
        if (clip_pos != std::string::npos) {
            clip_pos += 12; // Skip "edge_clip":
            size_t end_pos = json_str.find_first_of(",}", clip_pos);
            if (end_pos != std::string::npos) {
                std::string clip_str = json_str.substr(clip_pos, end_pos - clip_pos);
                float edge_clip = std::stof(clip_str);
                // NaN passes both clamps below (every comparison is false)
                if (!std::isfinite(edge_clip)) {
                    return "{\"status\":\"error\",\"message\":\"Invalid edge_clip value\"}";
                }

                // Clamp to valid range
                if (edge_clip < 0.1f) edge_clip = 0.1f;
                if (edge_clip > 1.0f) edge_clip = 1.0f;

                float old_clip = wideband_config.edge_clip.exchange(edge_clip);

                std::cout << "Wideband edge clip changed: " << (old_clip * 100.0f)
                          << "% -> " << (edge_clip * 100.0f) << "%" << std::endl;

                // If in wideband mode, reconfigure tuner spacing with new edge clip
                if (operating_mode.load() == OperatingMode::WIDEBAND_SCAN) {
                    setup_wideband_frequencies(current_frequency.load(), devices);
                }

                return "{\"status\":\"success\",\"edge_clip\":" + std::to_string(edge_clip) + "}";
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid edge_clip format\"}";
    }

    // Get wideband status
    if (json_str.find("\"get_wideband_status\"") != std::string::npos) {
        std::stringstream response;
        response << "{\"status\":\"success\","
                 << "\"operating_mode\":\"" << (operating_mode.load() == OperatingMode::WIDEBAND_SCAN ? "wideband" : "coherent") << "\","
                 << "\"wideband_enabled\":" << (wideband_config.enabled.load() ? "true" : "false");

        if (wideband_config.enabled.load()) {
            const int num_tuners = active_num_elements.load();
            response << ",\"tuner_frequencies\":[";
            for (int i = 0; i < num_tuners; i++) {
                if (i > 0) response << ",";
                response << wideband_config.get_tuner_frequency(i);
            }
            response << "]";

            // Calculate total coverage using current edge clip
            const float edge_clip = wideband_config.edge_clip.load();
            const uint32_t usable_bandwidth = static_cast<uint32_t>(SAMPLE_RATE * edge_clip);
            response << ",\"usable_bandwidth_per_tuner\":" << usable_bandwidth
                     << ",\"total_coverage\":" << (num_tuners * usable_bandwidth)
                     << ",\"edge_clip\":" << edge_clip;
        }

        response << "}";
        return response.str();
    }

    // ---- Manual calibration (docs/dev/manual-calibration.md). Each answers
    // at once: started / done, or refused with the reason; a step's progress
    // and outcome are in the status (manual_calibration). Names checked
    // against the substring matching: none contains, or is contained in,
    // another command's name.
    //   {"command":"set_calibration_mode","mode":"auto"|"manual"}
    //   {"command":"set_noise_source","enable":true|false}
    //   {"command":"calibration_step","step":"lag"|"measure"|"phase"|"full"}
    //   {"command":"apply_calibration"}   {"command":"clear_calibration"}
    //   {"command":"shift_lags","samples":[0,s1,..],"ppm":50}   (lag_shift.hpp)
    //   {"command":"scramble_lags","max_samples":100}   ("ppm": by the distance)
    //   {"command":"cancel_lag_shift"}
    {
        auto manual_reply = [](const std::string& why, const std::string& msg) {
            if (!why.empty())
                return "{\"status\":\"error\",\"message\":\"" + station::json_escape(why) + "\"}";
            return "{\"status\":\"success\",\"message\":\"" + station::json_escape(msg) +
                   "\",\"calibration_mode\":\"" + (manual_cal_only() ? "manual" : "auto") + "\"}";
        };
        auto word_value = [&](const char* key) -> std::string {
            // "key":"word" (whitespace tolerated around the colon)
            const std::string k = std::string("\"") + key + "\"";
            size_t p = json_str.find(k);
            if (p == std::string::npos) return "";
            p = json_str.find(':', p + k.size());
            if (p == std::string::npos) return "";
            p = json_str.find_first_not_of(" \t", p + 1);
            if (p == std::string::npos) return "";
            if (json_str[p] != '"') {
                const size_t e = json_str.find_first_of(",} \t", p);
                return json_str.substr(p, e == std::string::npos ? std::string::npos : e - p);
            }
            const size_t e = json_str.find('"', p + 1);
            return e == std::string::npos ? "" : json_str.substr(p + 1, e - p - 1);
        };
        std::string msg;
        if (json_str.find("\"set_calibration_mode\"") != std::string::npos) {
            const std::string m = word_value("mode");
            if (m != "auto" && m != "manual")
                return "{\"status\":\"error\",\"message\":\"mode must be \\\"auto\\\" or \\\"manual\\\"\"}";
            const std::string why = manual_cal_set_mode(m == "manual", msg);
            return manual_reply(why, msg);
        }
        if (json_str.find("\"set_noise_source\"") != std::string::npos) {
            const std::string v = word_value("enable");
            if (v != "true" && v != "false")
                return "{\"status\":\"error\",\"message\":\"enable must be true or false\"}";
            const std::string why = manual_cal_set_noise(v == "true", msg);
            return manual_reply(why, msg);
        }
        if (json_str.find("\"calibration_step\"") != std::string::npos) {
            const std::string v = word_value("step");
            const ManualStep st = v == "lag" ? ManualStep::LAG : v == "phase" ? ManualStep::PHASE
                                : v == "full" ? ManualStep::FULL : v == "measure" ? ManualStep::MEASURE : ManualStep::NONE;
            if (st == ManualStep::NONE)
                return "{\"status\":\"error\",\"message\":\"step must be \\\"lag\\\", \\\"measure\\\", \\\"phase\\\" or \\\"full\\\"\"}";
            const std::string why = manual_cal_start_step(st, msg);
            return manual_reply(why, msg);
        }
        if (json_str.find("\"apply_calibration\"") != std::string::npos)
            return manual_reply(manual_cal_apply(msg), msg);
        if (json_str.find("\"clear_calibration\"") != std::string::npos)
            return manual_reply(manual_cal_clear(msg), msg);

        // Lag shift / scramble: the reply adds samples (as applied), seconds
        // (the longest span) and ppm (register-quantised)
        auto shift_reply = [&](const std::string& why, const std::string& fields) {
            std::string r = manual_reply(why, msg);
            if (why.empty()) r.insert(r.size() - 1, fields);
            return r;
        };
        // an optional positive number field: absent -> def; present and not a number -> NaN
        auto opt_num = [&](const char* key, double def) {
            if (json_str.find(std::string("\"") + key + "\":") == std::string::npos) return def;
            double v = NAN;
            return num_field(key, v) ? v : static_cast<double>(NAN);
        };
        if (json_str.find("\"shift_lags\"") != std::string::npos) {
            std::vector<double> samples;
            std::string perr, fields;
            if (!json_number_list(json_str, "samples", samples, perr))
                return "{\"status\":\"error\",\"message\":\"" +
                       station::json_escape(perr.empty() ? "samples must be a list of numbers ([0, s1, ...], per channel)" : perr) + "\"}";
            const std::string why = manual_cal_shift_lags(samples, opt_num("ppm", LAG_SHIFT_DEFAULT_PPM), msg, fields);
            return shift_reply(why, fields);
        }
        if (json_str.find("\"scramble_lags\"") != std::string::npos) {
            std::string fields;
            double ppm = opt_num("ppm", -1.0);
            if (ppm == 0) ppm = NAN;               // (a 0 asked for is not a rate)
            else if (ppm == -1.0) ppm = 0;         // not given: by the distance
            const std::string why = manual_cal_scramble_lags(opt_num("max_samples", 100.0), ppm, msg, fields);
            return shift_reply(why, fields);
        }
        if (json_str.find("\"cancel_lag_shift\"") != std::string::npos)
            return manual_reply(manual_cal_cancel_lag_shift(msg), msg);
    }

    // On-demand calibration check (the web UI's "Check Calibration"): the
    // periodic monitor measures the residual lag/phase at its next tick and
    // recalibrates only if drifted. Result in the web STATE (cal_check).
    if (json_str.find("\"check_calibration\"") != std::string::npos) {
        if (generic_rtlsdr()) return GENERIC_NO_CALIBRATION_REPLY;
        if (kerberos_manual_cal_only()) {
            return "{\"status\":\"error\",\"message\":\"not available in KerberosSDR manual mode\"}";
        }
        // manual calibration mode: measures and reports only, never recalibrates
        if (manual_calibration_mode() && manual_step_running() != ManualStep::NONE)
            return "{\"status\":\"error\",\"message\":\"a calibration step is running\"}";
        if (lag_shift_active())
            return "{\"status\":\"error\",\"message\":\"a lag shift is running - wait for it to end or cancel it (cancel_lag_shift)\"}";
        calibration_check_requested.store(true, std::memory_order_release);
        return std::string("{\"status\":\"success\",\"message\":\"calibration check requested") +
               (manual_calibration_mode() ? " (manual mode: report only)" : "") + "\"}";
    }

    // Reset lag compensation
    // Same as the web "Full Recalibration" button: re-measuring lag needs the noise
    // source on and the machines running, and a new lag lock needs a phase
    // calibration after it. A bare reset_lag_compensation_all_channels() did
    // neither once calibrated (FFT auto-off idles the machines): the sub-sample
    // trim just vanished, and mid-VERIFYING it could latch a false CONVERGED.
    if (json_str.find("\"reset_lag_compensation\"") != std::string::npos) {
        if (generic_rtlsdr()) return GENERIC_NO_CALIBRATION_REPLY;
        if (manual_calibration_mode()) {   // manual mode: the full step, answered now
            std::string msg;
            const std::string why = manual_cal_start_step(ManualStep::FULL, msg);
            if (!why.empty()) return "{\"status\":\"error\",\"message\":\"" + station::json_escape(why) + "\"}";
            return "{\"status\":\"success\",\"message\":\"" + station::json_escape(msg) + "\"}";
        }
        force_recalibration.store(true, std::memory_order_release);
        std::cout << "Lag reset requested via control port (full recalibration)" << std::endl;
        return "{\"status\":\"success\",\"message\":\"Full recalibration (lag + phase) started\"}";
    }

    // Configure discrete scanner
    if (json_str.find("\"configure_scanner\"") != std::string::npos) {
        // Parse frequency groups array
        size_t freq_array_pos = json_str.find("\"frequency_groups\":");
        size_t dwell_pos = json_str.find("\"dwell_time_ms\":");

        if (freq_array_pos != std::string::npos && dwell_pos != std::string::npos) {
            // Parse dwell time
            dwell_pos += 16; // Skip "dwell_time_ms":
            size_t dwell_end = json_str.find_first_of(",}", dwell_pos);
            if (dwell_end != std::string::npos) {
                std::string dwell_str = json_str.substr(dwell_pos, dwell_end - dwell_pos);
                // stoul wraps "-5" to ~4e9 (and the uint32 cast truncated
                // larger values) - parse signed and bound it instead.
                const long long dwell_ll = std::stoll(dwell_str);
                constexpr long long MAX_DWELL_TIME_MS = 3600000;  // 1 hour
                if (dwell_ll < 0 || dwell_ll > MAX_DWELL_TIME_MS) {
                    return "{\"status\":\"error\",\"message\":\"dwell_time_ms must be 0-3600000\"}";
                }
                uint32_t dwell_time = static_cast<uint32_t>(dwell_ll);

                // Enforce minimum dwell time of 500ms (settling time + processing overhead)
                constexpr uint32_t MIN_DWELL_TIME_MS = 500;
                if (dwell_time < MIN_DWELL_TIME_MS) {
                    std::cout << "Scanner: Requested dwell time " << dwell_time
                              << "ms is below minimum, clamping to " << MIN_DWELL_TIME_MS << "ms" << std::endl;
                    dwell_time = MIN_DWELL_TIME_MS;
                }

                // Parse frequency array
                size_t array_start = json_str.find("[", freq_array_pos);
                size_t array_end = json_str.find("]", array_start);
                if (array_start != std::string::npos && array_end != std::string::npos) {
                    std::string array_str = json_str.substr(array_start + 1, array_end - array_start - 1);

                    std::vector<uint64_t> frequencies;
                    std::stringstream ss(array_str);
                    std::string token;
                    while (std::getline(ss, token, ',')) {
                        token.erase(std::remove_if(token.begin(), token.end(), ::isspace), token.end());
                        if (!token.empty()) {
                            // stoull wraps "-5" to a huge value, which the range check rejects
                            const uint64_t f = std::stoull(token);
                            if (!rf_frequency_valid(f)) {
                                uint64_t rf_min, rf_max;
                                rf_frequency_range(rf_min, rf_max);
                                return "{\"status\":\"error\",\"message\":\"Frequency " + std::to_string(f) +
                                       " out of range (" + std::to_string(rf_min / 1000000) + "-" +
                                       std::to_string(rf_max / 1000000) + " MHz)\"}";
                            }
                            frequencies.push_back(f);
                        }
                    }

                    if (frequencies.empty()) {
                        return "{\"status\":\"error\",\"message\":\"No valid frequencies provided\"}";
                    }

                    // Configure the scanner: list + dwell installed BEFORE the
                    // generation bump, so a scan thread that sees the new
                    // generation also sees the new list; then the bump and the
                    // index reset together (see the scan thread's index
                    // advance): restart at group 0 now
                    discrete_scanner.set_frequency_groups(frequencies);
                    discrete_scanner.dwell_time_ms = dwell_time;
                    {
                        std::lock_guard<std::mutex> cl(discrete_scanner.config_mutex);
                        discrete_scanner.run_generation.fetch_add(1);
                        discrete_scanner.current_group_index = 0;
                    }

                    std::cout << "Scanner configured: " << frequencies.size() << " groups, "
                             << dwell_time << " ms dwell" << std::endl;

                    return "{\"status\":\"success\",\"num_groups\":" + std::to_string(frequencies.size())
                           + ",\"dwell_time_ms\":" + std::to_string(dwell_time) + "}";
                }
            }
        }
        return "{\"status\":\"error\",\"message\":\"Invalid scanner configuration format\"}";
    }

    // Start discrete scanner
    if (json_str.find("\"start_scanner\"") != std::string::npos) {
        if (operating_mode.load() == OperatingMode::INDEPENDENT || operating_mode.load() == OperatingMode::SWEEP) {
            return "{\"status\":\"error\",\"message\":\"The scanner is not available in " +
                   std::string(operating_mode_name(operating_mode.load())) + " mode\"}";
        }
        if (discrete_scanner.get_num_groups() == 0) {
            return "{\"status\":\"error\",\"message\":\"Scanner not configured. Use configure_scanner first.\"}";
        }

        // New run: generation first (ends a previous run's dwell; see the
        // scan thread's index advance), then the index - both before enabled,
        // which the scan thread acts on
        {
            std::lock_guard<std::mutex> cl(discrete_scanner.config_mutex);
            discrete_scanner.run_generation.fetch_add(1);
            discrete_scanner.current_group_index = 0;
        }
        discrete_scanner.frequency_change_counter = 0;

        // A calibration in flight (noise source on, phase machine not
        // CONVERGED: startup, recovery, retune recal) can't converge across
        // hops and would inject the noise into the scanned data. Stand it down
        // and recalibrate once the scan stops. Under state_mutex so one can't
        // start in between. (A periodic check in flight - CONVERGED - stands
        // itself down; a pending cooldown waits for the scan to stop.)
        // (manual calibration: nothing to defer - a manual step running is
        // cancelled by its supervisor, with the noise source as before it)
        if (phase_compensation && !manual_cal_only()) {
            std::lock_guard<std::mutex> sl(phase_compensation->state_mutex);
            if (phase_compensation->state != PhaseCompensatorState::CONVERGED &&
                bias_tee_enabled.load(std::memory_order_acquire)) {
                set_bias_tee_all_devices(false, devices);
                scanner_cal_deferred.store(true, std::memory_order_release);
                std::cerr << "Scanner: calibration in progress - stood down until the scan stops" << std::endl;
                l2_raw_cap.store(L2_RAW_MAX, std::memory_order_relaxed);  // no calibration during the scan
            }
            discrete_scanner.enabled = true;   // under the lock: no calibration starts after the check
        }
        discrete_scanner.enabled = true;

        std::cout << "Scanner started with " << discrete_scanner.get_num_groups() << " frequency groups" << std::endl;
        return "{\"status\":\"success\",\"message\":\"Scanner started\"}";
    }

    // Stop discrete scanner
    if (json_str.find("\"stop_scanner\"") != std::string::npos) {
        discrete_scanner.enabled = false;
        discrete_scanner.run_generation.fetch_add(1);  // wake the scan thread out of its dwell
        std::cout << "Scanner stopped" << std::endl;
        return "{\"status\":\"success\",\"message\":\"Scanner stopped\"}";
    }

    // Get scanner status
    if (json_str.find("\"get_scanner_status\"") != std::string::npos) {
        std::stringstream response;
        response << "{\"status\":\"success\","
                 << "\"enabled\":" << (discrete_scanner.enabled.load() ? "true" : "false") << ","
                 << "\"num_groups\":" << discrete_scanner.get_num_groups() << ","
                 << "\"current_group_index\":" << discrete_scanner.current_group_index.load() << ","
                 << "\"frequency_change_counter\":" << discrete_scanner.frequency_change_counter.load() << ","
                 << "\"dwell_time_ms\":" << discrete_scanner.dwell_time_ms.load();

        if (discrete_scanner.get_num_groups() > 0) {
            response << ",\"current_frequency\":" << discrete_scanner.get_frequency(discrete_scanner.current_group_index.load());
        }

        response << "}";
        return response.str();
    }

    return "{\"status\":\"error\",\"message\":\"Unknown command\"}";
}