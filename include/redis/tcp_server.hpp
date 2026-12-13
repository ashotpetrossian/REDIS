#pragma once

#include "redis/command_dispatcher.hpp"
#include "redis/database.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace mini_redis {

// Reference-counted cross-platform socket runtime (WSAStartup/WSACleanup on Windows, no-op on POSIX).
class SocketRuntime {
public:
    SocketRuntime();
    ~SocketRuntime();

    SocketRuntime(const SocketRuntime&) = delete;
    SocketRuntime& operator=(const SocketRuntime&) = delete;
};

// Cross-platform Winsock2 / POSIX multi-client TCP server.
// Supports unlimited concurrent clients sharing one thread-safe Database,
// automatic RESP2 + Inline protocol detection, pipelining, and bounded graceful shutdown.
class TcpServer {
public:
    TcpServer(Database& db, std::string host = "127.0.0.1", std::uint16_t port = 6379);
    ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    // Bind and start listening. If port == 0, OS assigns an ephemeral port (read via bound_port()).
    [[nodiscard]] bool start();

    // Blocking accept loop (returns cleanly after stop() is called).
    void run();

    // Stop accepting new connections, close active sockets, and wait for all client sessions to finish.
    void stop();

    [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_; }
    [[nodiscard]] bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t active_connections() const noexcept {
        return active_clients_.load(std::memory_order_acquire);
    }

private:
    Database& db_;
    CommandDispatcher dispatcher_;
    std::string host_;
    std::uint16_t requested_port_;
    std::uint16_t bound_port_ = 0;

    std::atomic<std::intptr_t> listen_fd_{-1};
    std::atomic<bool> running_{false};
    std::atomic<std::size_t> active_clients_{0};

    std::mutex clients_mtx_;
    std::condition_variable all_clients_done_cv_;
    std::vector<std::intptr_t> client_fds_;

    void handle_client(std::intptr_t client_fd);
    void register_client_fd(std::intptr_t fd);
    void unregister_client_fd(std::intptr_t fd);
};

} // namespace mini_redis
