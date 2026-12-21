#include "tcp_data_server.hpp"
#include "../core/config.hpp"
#include "../core/utils.hpp"
#include "../dsp/compensation.hpp"
#include "../sdr/sweep.hpp"
#include <iostream>
#include <algorithm>
#include <chrono>
#include <cstring>

namespace {
// Each client costs a send of every packet (~164 KB at 5 channels, ~40 per
// second) plus up to one packet tail buffered while it is behind. The DoA
// client and a GNU Radio source or two are the expected consumers; cap the
// rest so a LAN host opening connections can't exhaust memory or CPU.
constexpr size_t MAX_DATA_CLIENTS = 8;
}

extern std::atomic<bool> bias_tee_enabled;

TcpDataServer::TcpDataServer() : server_socket(-1) {}

TcpDataServer::~TcpDataServer() {
    stop();
}

bool TcpDataServer::start() {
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
    addr.sin_port = htons(TCP_DATA_PORT);
    
    if (sock_bind(server_socket, (sockaddr*)&addr, sizeof(addr)) < 0) {
        return fail();
    }
    
    if (sock_listen(server_socket, 5) < 0) {
        return fail();
    }
    
    server_thread = std::thread(&TcpDataServer::accept_loop, this);
    std::cout << "TCP Data Server listening on port " << TCP_DATA_PORT << std::endl;
    return true;
}

void TcpDataServer::stop() {
    running = false;
    if (server_socket >= 0) {
        sock_close(server_socket);
        server_socket = -1;
    }
    if (server_thread.joinable()) {
        server_thread.join();
    }
}

void TcpDataServer::broadcast_data(const std::vector<ComplexBuffer>& channel_data, uint64_t dropped_before, bool noise) {
    if (channel_data.empty()) return;
    
    std::lock_guard<std::mutex> lock(clients_mutex);
    
    // Remove inactive clients
    clients.erase(std::remove_if(clients.begin(), clients.end(),
        [](const auto& client) { return !client->active; }), clients.end());
    
    if (clients.empty()) return;
    
    static bool first_broadcast = true;
    static int broadcast_counter = 0;
    
    // Validate all channels have the same number of samples. Throttled: this
    // runs per broadcast (~150/s), so a persistent mismatch must not flood the
    // errors-only logfile.
    static std::chrono::steady_clock::time_point last_size_warn{};
    size_t expected_samples = channel_data[0].size();
    for (size_t ch = 1; ch < channel_data.size(); ch++) {
        if (channel_data[ch].size() != expected_samples &&
            std::chrono::steady_clock::now() - last_size_warn > std::chrono::seconds(5)) {
            last_size_warn = std::chrono::steady_clock::now();
            std::cerr << "WARNING: Channel " << ch << " has " << channel_data[ch].size()
                 << " samples, expected " << expected_samples << std::endl;
        }
    }
    
    // Build data packet with per-channel header
    uint32_t num_channels = static_cast<uint32_t>(channel_data.size());
    uint32_t num_samples = static_cast<uint32_t>(expected_samples);
    // Header: magic(4) + channels(4) + samples(4) + phase_state(4) + noise_source(4) +
    //         freq_change_counter(4) + current_group_index(4) + retuning_in_progress(4) + per-channel(8*N)
    size_t header_size = 32 + (num_channels * 8);  // Basic header + status + scanner fields + retuning flag + per-channel freq/gain

    std::vector<uint8_t> packet;
    packet.reserve(header_size + channel_data.size() * expected_samples * 2);

    // Basic Header: magic, num_channels, num_samples
    uint32_t magic = TCP_MAGIC;

    // Get gain from global state (same for all channels)
    float gain_db = (current_gain.load() == -1) ? -1.0f : (current_gain.load() / 10.0f);

    // Outside coherent mode (wideband scan / independent / sweep) every tuner
    // reports its own frequency; independent mode also its own gain
    const OperatingMode mode = operating_mode.load();
    const bool is_wideband = mode != OperatingMode::COHERENT;
    const bool independent = mode == OperatingMode::INDEPENDENT;
    const bool sweep = mode == OperatingMode::SWEEP;

    // The per-channel frequencies FIRST, the retuning flag after them (below):
    // a retune sets the flag before any tuner moves and stores a tuner's new
    // frequency only once it took it, so a header that holds a new frequency
    // also holds the flag that covers it (the sweep's guarantee, sweep.cpp;
    // the discrete scanner's hops are ordered the same way)
    // The per-tuner gains with them (independent / sweep mode): sweep mode
    // writes a hop's gain with its retune and stores it after the tuner took
    // it, like the frequency - so the header's gain is the one this packet's
    // samples were taken with
    float ch_frequency_hz[NUM_DEVICES];
    int ch_tuner_gain[NUM_DEVICES];
    for (uint32_t ch = 0; ch < num_channels && ch < NUM_DEVICES; ch++) {
        ch_frequency_hz[ch] = is_wideband ? static_cast<float>(wideband_config.get_tuner_frequency(ch))
                                          : static_cast<float>(current_frequency.load());
        ch_tuner_gain[ch] = wideband_config.get_tuner_gain(static_cast<int>(ch));
    }

    if (first_broadcast) {
        std::cout << "TCP Data Format: " << num_channels << " channels, "
             << num_samples << " samples/channel" << std::endl;
        std::cout << "Per-Channel Header: Magic(4) + Channels(4) + Samples(4) + " << num_channels
             << " * [Freq(4) + Gain(4)] = " << header_size << " bytes" << std::endl;

        if (is_wideband) {
            std::cout << "Wideband mode: Using per-tuner frequencies" << std::endl;
            for (uint32_t ch = 0; ch < num_channels; ch++) {
                float ch_freq = wideband_config.get_tuner_frequency(ch) / 1e6f;
                std::cout << "  Ch" << ch << ": " << ch_freq << " MHz" << std::endl;
            }
        } else {
            float frequency_hz = static_cast<float>(current_frequency.load());
            std::cout << "Coherent mode: All channels at " << (frequency_hz / 1e6f) << " MHz, "
                 << (gain_db < 0 ? "Auto gain" : std::to_string(gain_db) + " dB") << std::endl;
        }

        std::cout << "Packet structure: [Per-Channel Header " << header_size << " bytes][Ch0: " << num_samples*2
             << " bytes][Ch1: " << num_samples*2 << " bytes]..." << std::endl;
        std::cout << "Total packet size: " << (header_size + num_channels * num_samples * 2) << " bytes" << std::endl;
        first_broadcast = false;
    }

    if (++broadcast_counter % 1000 == 0) {
        if (is_wideband) {
            std::cout << "TCP broadcast #" << broadcast_counter << " (Wideband: ";
            for (uint32_t ch = 0; ch < num_channels; ch++) {
                if (ch > 0) std::cout << ", ";
                std::cout << (wideband_config.get_tuner_frequency(ch) / 1e6f) << "MHz";
            }
            std::cout << ")" << std::endl;
        } else {
            float frequency_hz = static_cast<float>(current_frequency.load());
            std::cout << "TCP broadcast #" << broadcast_counter << " (Coherent: "
                 << (frequency_hz / 1e6f) << " MHz, "
                 << (gain_db < 0 ? "Auto" : std::to_string(gain_db) + " dB") << ")" << std::endl;
        }
    }

    // Build basic header
    append_big_endian(packet, magic);
    append_big_endian(packet, num_channels);
    append_big_endian(packet, num_samples);

    // Add phase compensation state and noise source status
    // This allows client to know when calibration is in progress.
    // High bits piggyback the KerberosSDR support state without changing the
    // wire layout (consumers must mask the low byte for the state enum):
    //   bit 8 (0x100) = kerberos MANUAL-calibration mode active
    //   bit 9 (0x200) = calibration STALE (settings changed since calibrating)
    //   bit 10 (0x400) = wideband scan mode (tuners spread, no calibration)
    //   bit 11 (0x800) = independent mode (every tuner its own receiver)
    //   bit 12 (0x1000) = generic RTL-SDRs: no coherent array, coherent mode
    //                     unavailable (set on every frame, with 0x800 / 0x400)
    //   bit 14 (0x4000) = manual calibration mode (calibration_mode manual):
    //                     heimdall calibrates only when the user asks; never
    //                     with 0x100 (plain --kerberos keeps its own bit)
    //   bits 16-31 = sets missing immediately before this packet on this
    //                connection (dropped at L2-raw or by a downstream flush,
    //                or skipped while the client was behind), saturating at
    //                0xFFFF; 0 otherwise.
    //                Written per client just before its send (below).
    // --kerberos_sw is intentionally NOT flagged: calibration is automatic
    // there, so the client should behave exactly as with a KrakenSDR.
    auto phase_state = get_phase_compensation_state_nonblocking();
    uint32_t phase_state_value = phase_state ? static_cast<uint32_t>(*phase_state) : 0;
    if (kerberos_manual_cal_only()) phase_state_value |= 0x100u;
    else if (manual_calibration_mode()) phase_state_value |= 0x4000u;
    if (manual_cal_only() && manual_cal_stale.load(std::memory_order_relaxed)) phase_state_value |= 0x200u;
    if (mode == OperatingMode::WIDEBAND_SCAN) phase_state_value |= 0x400u;
    // bit 13 (0x2000) = sweep mode, always with 0x800: a client that doesn't
    // know sweep mode takes the stream for independent tuners
    if (independent || sweep) phase_state_value |= 0x800u;
    if (sweep) phase_state_value |= 0x2000u;
    if (generic_rtlsdr()) phase_state_value |= 0x1000u;
    // the noise flag of THIS set, stamped when its samples were collected
    // (RawSet::noise): never 0 on a set holding noise-source samples
    uint32_t noise_source_active = noise ? 1 : 0;

    append_big_endian(packet, phase_state_value);
    append_big_endian(packet, noise_source_active);

    // Add discrete scanner fields (server-side scanner implementation)
    // These values come from the global discrete_scanner state
    // Sweep mode: + 1 per round, the round the tuners are on, the hop's
    // retuning flag (read after the frequencies above)
    uint32_t frequency_change_counter = sweep ? sweep_state.frequency_change_counter.load()
                                              : discrete_scanner.frequency_change_counter.load(std::memory_order_acquire);
    uint32_t current_group_index = sweep ? sweep_state.round.load()
                                         : discrete_scanner.current_group_index.load(std::memory_order_acquire);
    uint32_t retuning_in_progress = (sweep ? sweep_state.retuning_in_progress.load()
                                           : discrete_scanner.retuning_in_progress.load(std::memory_order_acquire)) ? 1 : 0;

    append_big_endian(packet, frequency_change_counter);
    append_big_endian(packet, current_group_index);
    append_big_endian(packet, retuning_in_progress);

    // Add per-channel frequency and gain
    // In wideband mode, each tuner has a different frequency
    // In coherent mode, all tuners share the same frequency
    for (uint32_t ch = 0; ch < num_channels; ch++) {
        const float f_hz = ch < NUM_DEVICES ? ch_frequency_hz[ch] : 0.0f;
        packet.insert(packet.end(), reinterpret_cast<const uint8_t*>(&f_hz),
                      reinterpret_cast<const uint8_t*>(&f_hz) + sizeof(float));
        float ch_gain_db = gain_db;
        if ((independent || sweep) && ch < NUM_DEVICES) {
            const int g = ch_tuner_gain[ch];
            ch_gain_db = (g == -1) ? -1.0f : g / 10.0f;
        }
        packet.insert(packet.end(), reinterpret_cast<const uint8_t*>(&ch_gain_db),
                      reinterpret_cast<const uint8_t*>(&ch_gain_db) + sizeof(float));
    }
    
    // Convert complex samples back to interleaved uint8 IQ
    // Data layout: [All Ch0 samples][All Ch1 samples][All Ch2 samples]...
    for (uint32_t ch = 0; ch < num_channels; ch++) {
        if (ch < channel_data.size() && channel_data[ch].size() == expected_samples) {
            // Channel has correct data.
            // Convert float (-1 to +1) back to uint8 with the exact inverse
            // of every decoder (heimdall's iq_lut, the DoA client, the GR
            // source: (u - 127.5) / 127.5), so a code round-trips unchanged.
            // (x*127 + 128 mapped zero to 128 = +0.5 LSB: an identical DC
            // term on every channel, and merged codes 127/128.)
            // I and Q alike over the interleaved floats, into space sized once
            // (a push_back per byte + roundf kept it scalar: 4x slower). The
            // rounding is roundf's, half away from zero, for v >= 0 (below 0
            // clamps to 0 either way) - the same byte as
            // clamp(roundf(v), 0, 255) for every non-NaN float (checked).
            const size_t at = packet.size();
            packet.resize(at + 2 * expected_samples);
            const float* __restrict src = reinterpret_cast<const float*>(channel_data[ch].data());
            uint8_t* __restrict dst = packet.data() + at;
            for (size_t k = 0; k < 2 * expected_samples; k++) {
                const float v = src[k] * 127.5f + 127.5f;
                const float t = std::trunc(v);
                const float r = (v - t >= 0.5f) ? t + 1.0f : t;
                dst[k] = static_cast<uint8_t>(static_cast<int>(clamp(r, 0.0f, 255.0f)));
            }
        } else {
            // Channel data is missing or wrong size - send zeros (reuses the
            // 5s warn throttle above: same root cause, same per-broadcast rate)
            if (std::chrono::steady_clock::now() - last_size_warn > std::chrono::seconds(5)) {
                last_size_warn = std::chrono::steady_clock::now();
                std::cerr << "ERROR: Channel " << ch << " has invalid data, sending zeros" << std::endl;
            }
            for (uint32_t s = 0; s < num_samples; s++) {
                packet.push_back(128);  // Zero I
                packet.push_back(128);  // Zero Q
            }
        }
    }
    
    // Verify packet size
    size_t expected_size = header_size + num_channels * num_samples * 2;  // Dynamic header size + data
    if (packet.size() != expected_size) {
        std::cerr << "ERROR: Packet size mismatch! Expected " << expected_size 
             << " got " << packet.size() << std::endl;
    }
    
    // Send to all connected clients. The sockets are non-blocking and a packet
    // (~164 KB at 5 channels) is larger than a socket send buffer usually
    // holds, so a short write is normal back-pressure, not an error - over
    // Ethernet the first packet alone typically goes out in pieces. Clients
    // parse a byte stream, so a packet is never cut: its unsent tail waits in
    // tx_buffer and is finished first on the next broadcast, and while a
    // client is behind, NEW packets are dropped whole (a data gap, but the
    // framing stays intact and memory is bounded to one tail per client).
    static std::chrono::steady_clock::time_point last_drop_warn{};
    static uint64_t dropped_since_warn = 0;
    auto send_some = [](TcpClient& c, const uint8_t* data, size_t len) -> ssize_t {
        // sock_send: errno from the Winsock error on Windows (WSAEWOULDBLOCK
        // = EAGAIN), so a full send buffer stays back-pressure there too
        ssize_t n = sock_send(c.socket, data, len, MSG_NOSIGNAL);
        if (n >= 0) return n;
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        const int err = errno;
        // the drops not reported yet go out now, before the disconnect: a client
        // stops reading a second or two before its socket closes (a kraken_doa
        // shutting down), and with no client left nothing reports them until the
        // next one connects - they then read as that new client's, never told
        if (dropped_since_warn > 0) {
            last_drop_warn = std::chrono::steady_clock::now();
            std::cerr << "TCP Data: slow client(s), dropped " << dropped_since_warn
                      << " packet(s) since the last report (a client that disconnects is never told its own)"
                      << std::endl;
            dropped_since_warn = 0;
        }
        std::cerr << "TCP Data: client disconnected (" << strerror(err) << ")" << std::endl;
        c.active = false;
        return -1;
    };
    // The gap signal (phase_state bits 16-31, the bytes at +12 / +13): what
    // THIS client misses before this packet - the sets that never went out plus
    // the packets it was skipped. Written per client before its send; a
    // skipped packet's count waits for the client's next one, so a hole is
    // told exactly once, in the first packet the client gets after it.
    auto tell_gap = [&packet](uint64_t sets) {
        const uint32_t g = static_cast<uint32_t>(std::min<uint64_t>(sets, 0xFFFFu));
        packet[12] = static_cast<uint8_t>(g >> 8);
        packet[13] = static_cast<uint8_t>(g);
    };
    for (auto& client : clients) {
        if (!client->active) continue;

        // Finish the in-flight packet first.
        if (!client->tx_buffer.empty()) {
            ssize_t n = send_some(*client, reinterpret_cast<const uint8_t*>(client->tx_buffer.data()),
                                  client->tx_buffer.size());
            if (n < 0) continue;
            client->tx_buffer.erase(0, static_cast<size_t>(n));
            if (!client->tx_buffer.empty()) {
                dropped_since_warn++;  // still behind: skip this packet whole
                client->untold_sets += dropped_before + 1;
                continue;
            }
        }

        // a client that has had nothing yet misses nothing: its first packet tells 0 (the
        // hole before it - dropped_before, packets skipped before its first byte - happened
        // before its stream began)
        tell_gap(client->sent_any ? client->untold_sets + dropped_before : 0);
        ssize_t n = send_some(*client, packet.data(), packet.size());
        if (n < 0) continue;
        if (n == 0) {
            // nothing of it went out: drop it whole (before the client's first
            // byte not even a drop: its stream has not begun - neither told nor counted)
            if (client->sent_any) {
                dropped_since_warn++;
                client->untold_sets += dropped_before + 1;
            }
        } else {
            client->sent_any = true;
            client->untold_sets = 0;
        }
        if (n > 0 && static_cast<size_t>(n) < packet.size()) {
            client->tx_buffer.assign(reinterpret_cast<const char*>(packet.data()) + n,
                                     packet.size() - static_cast<size_t>(n));
        }
    }
    if (dropped_since_warn > 0 &&
        std::chrono::steady_clock::now() - last_drop_warn > std::chrono::seconds(5)) {
        last_drop_warn = std::chrono::steady_clock::now();
        std::cerr << "TCP Data: slow client(s), dropped " << dropped_since_warn
                  << " packet(s) since the last report (told to the client in its next header)" << std::endl;
        dropped_since_warn = 0;
    }
}

void TcpDataServer::accept_loop() {
    while (running) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(server_socket, &read_fds);
        
        timeval timeout{0, 100000}; // 100ms timeout
        int result = sock_select(server_socket + 1, &read_fds, nullptr, nullptr, &timeout);
        if (result < 0) {
            // a failing select() returns at once: don't spin on it
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        
        if (result > 0 && FD_ISSET(server_socket, &read_fds)) {
            sockaddr_in client_addr{};
            socklen_t addr_len = sizeof(client_addr);
            // sock_accept: on Windows also not inherited by child processes
            int client_socket = sock_accept(server_socket, (sockaddr*)&client_addr, &addr_len);
            
            if (client_socket >= 0) {
                std::lock_guard<std::mutex> lock(clients_mutex);
                clients.erase(std::remove_if(clients.begin(), clients.end(),
                    [](const auto& client) { return !client->active; }), clients.end());
                if (clients.size() >= MAX_DATA_CLIENTS) {
                    std::cerr << "TCP Data: refusing connection from " << inet_ntoa(client_addr.sin_addr)
                              << " (" << clients.size() << " clients connected)" << std::endl;
                    sock_close(client_socket);
                    continue;
                }
                // Set non-blocking mode
                set_socket_nonblocking(client_socket);

                clients.push_back(std::make_unique<TcpClient>(client_socket));
                std::cout << "TCP Data: FFT Viewer connected from " << inet_ntoa(client_addr.sin_addr) 
                     << ":" << ntohs(client_addr.sin_port) << std::endl;
                std::cout << "TCP Data: Now streaming " << active_num_elements.load() << " channels with per-channel frequency/gain info" << std::endl;
            }
        }
    }
}