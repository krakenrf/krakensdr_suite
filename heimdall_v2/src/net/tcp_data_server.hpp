#pragma once

#include "../core/types.hpp"
#include "tcp_common.hpp"
#include <vector>
#include <memory>
#include <thread>
#include <atomic>
#include <mutex>

class TcpDataServer {
private:
    int server_socket;
    std::vector<std::unique_ptr<TcpClient>> clients;
    std::mutex clients_mutex;
    std::thread server_thread;
    std::atomic<bool> running{true};
    
    std::vector<uint8_t> packet_buf;   // the TCP clients' packet, reused (broadcast_data)

    void accept_loop();
    void accept_client();
    void shm_handshake(TcpClient* client);   // a message from it (accept thread)
    void shm_expire();                       // offers nobody answered
    
public:
    TcpDataServer();
    ~TcpDataServer();
    
    bool start();
    void stop();
    // dropped_before: whole sets that never went out (dropped at L2-raw or by
    // a downstream flush) between the last set broadcast and this one - told
    // in the header's phase_state bits
    // 16-31, with what this client itself missed (packets skipped while it
    // was behind)
    // noise: the set's noise flag as the drain stamped it (RawSet::noise)
    void broadcast_data(const std::vector<ComplexBuffer>& channel_data, uint64_t dropped_before = 0,
                        bool noise = false);

    // Live connected-client count for the status dashboard.
    size_t client_count() { std::lock_guard<std::mutex> lk(clients_mutex); return clients.size(); }
    // ... those of them that read the samples from shared memory
    size_t shm_client_count() {
        std::lock_guard<std::mutex> lk(clients_mutex);
        return static_cast<size_t>(std::count_if(clients.begin(), clients.end(), [](const auto& c) { return c->active && c->shm_active; }));
    }
};