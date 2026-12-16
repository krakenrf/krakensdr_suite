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
    
    void accept_loop();
    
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
    void broadcast_data(const std::vector<ComplexBuffer>& channel_data, uint64_t dropped_before = 0);

    // Live connected-client count for the status dashboard.
    size_t client_count() { std::lock_guard<std::mutex> lk(clients_mutex); return clients.size(); }
};