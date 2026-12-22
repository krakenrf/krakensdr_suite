#pragma once

#include "../core/types.hpp"
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>

class RtlTcpServer {
private:
    // The listening socket: opened by start(), closed by stop() once the
    // server thread has ended (closed under a blocked accept(), its number
    // could be reused before the accept saw it).
    int server_socket = -1;
    // The one client's socket belongs to the server thread, which serves it
    // (serve_client) and closes it, once. client_mu keeps the number valid
    // for stop()'s shutdown(), which wakes a send or a wait without closing.
    std::mutex client_mu;
    int client_fd = -1;
    std::atomic<bool> client_up{false};   // has_client(), broadcast_data(): any thread
    std::thread server_thread;
    std::atomic<bool> running{true};
    // The streamed channel is the global rtl_tcp_channel (types.hpp): one
    // store, so every path that selects a channel (web UI, control port,
    // element-count change) reaches the stream. A private copy here was only
    // updated by some of them - the web UI's picker never took effect.
    
    // Simple linked list buffer structure (like original rtl_tcp.c)
    struct BufferNode {
        std::vector<uint8_t> data;
        BufferNode* next;
        explicit BufferNode(std::vector<uint8_t>&& buf);
    };
    
    BufferNode* buffer_head;
    BufferNode* buffer_tail;
    std::mutex buffer_mutex;
    std::condition_variable buffer_cv;
    std::atomic<int> buffer_count{0};
    static constexpr int MAX_BUFFER_COUNT = 500;
    
    void server_loop();
    void serve_client(int fd);
    // All of it, on the non-blocking socket. false = the client is gone,
    // took nothing for 10 s, or the server stops
    bool send_all(int fd, const uint8_t* p, size_t n);
    void add_to_buffer(std::vector<uint8_t>&& data);
    void clear_buffers();
    // Drain the client's 5-byte rtl_tcp commands. false = the client closed.
    bool read_client_commands(int fd);
    uint32_t ignored_cmds_logged = 0;  // command types already logged this connection
    uint8_t cmd_carry[5] = {};         // partial command carried to the next read
    size_t cmd_carry_len = 0;
    
public:
    RtlTcpServer(int channel = 0);
    ~RtlTcpServer();
    
    bool start();
    void stop();
    void set_source_channel(int channel);
    int get_source_channel() const;
    void broadcast_data(const std::vector<ComplexBuffer>& channel_data);

    // Whether a client is connected (single-client server): the status
    // dashboard; broadcast_data queues only then
    bool has_client() const { return client_up.load(std::memory_order_relaxed); }
};
