#include "redis/tcp_server.hpp"
#include "redis/resp.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace mini_redis {

namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;

void close_native_socket(NativeSocket s) noexcept {
    if (s != INVALID_SOCKET) {
        ::shutdown(s, SD_BOTH);
        ::closesocket(s);
    }
}

std::atomic<int> g_wsa_refcount{0};

void retain_wsa() noexcept {
    if (g_wsa_refcount.fetch_add(1, std::memory_order_acq_rel) == 0) {
        WSADATA wsa_data{};
        ::WSAStartup(MAKEWORD(2, 2), &wsa_data);
    }
}

void release_wsa() noexcept {
    if (g_wsa_refcount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        ::WSACleanup();
    }
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;

void close_native_socket(NativeSocket s) noexcept {
    if (s >= 0) {
        ::shutdown(s, SHUT_RDWR);
        ::close(s);
    }
}

void retain_wsa() noexcept {}
void release_wsa() noexcept {}
#endif

// Zero-overhead RAII owner for a native socket descriptor.
class UniqueSocket {
public:
    UniqueSocket() = default;
    explicit UniqueSocket(NativeSocket s) noexcept : sock_(s) {}
    ~UniqueSocket() { reset(); }

    UniqueSocket(const UniqueSocket&) = delete;
    UniqueSocket& operator=(const UniqueSocket&) = delete;

    UniqueSocket(UniqueSocket&& other) noexcept
        : sock_(std::exchange(other.sock_, kInvalidSock)) {}

    UniqueSocket& operator=(UniqueSocket&& other) noexcept {
        if (this != &other) {
            reset();
            sock_ = std::exchange(other.sock_, kInvalidSock);
        }
        return *this;
    }

    [[nodiscard]] NativeSocket get() const noexcept { return sock_; }
    [[nodiscard]] explicit operator bool() const noexcept { return sock_ != kInvalidSock; }

    [[nodiscard]] NativeSocket release() noexcept {
        return std::exchange(sock_, kInvalidSock);
    }

    void reset(NativeSocket next = kInvalidSock) noexcept {
        if (sock_ != kInvalidSock) {
            close_native_socket(sock_);
        }
        sock_ = next;
    }

private:
    NativeSocket sock_ = kInvalidSock;
};

[[nodiscard]] NativeSocket to_native(std::intptr_t fd) noexcept {
#ifdef _WIN32
    return (fd < 0) ? INVALID_SOCKET : static_cast<SOCKET>(fd);
#else
    return static_cast<int>(fd);
#endif
}

[[nodiscard]] std::intptr_t from_native(NativeSocket s) noexcept {
#ifdef _WIN32
    return (s == INVALID_SOCKET) ? -1 : static_cast<std::intptr_t>(s);
#else
    return static_cast<std::intptr_t>(s);
#endif
}

[[nodiscard]] bool send_all(NativeSocket sock, std::string_view data) noexcept {
    std::size_t total = 0;
    while (total < data.size()) {
#ifdef _WIN32
        const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - total, 65536));
        const int sent = ::send(sock, data.data() + total, chunk, 0);
#else
        const ssize_t sent = ::send(sock, data.data() + total, data.size() - total, 0);
#endif
        if (sent <= 0) {
            return false;
        }
        total += static_cast<std::size_t>(sent);
    }
    return true;
}

[[nodiscard]] bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) !=
            std::toupper(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

} // namespace

SocketRuntime::SocketRuntime() { retain_wsa(); }
SocketRuntime::~SocketRuntime() { release_wsa(); }

TcpServer::TcpServer(Database& db, std::string host, std::uint16_t port)
    : db_(db),
      dispatcher_(db),
      host_(std::move(host)),
      requested_port_(port) {}

TcpServer::~TcpServer() {
    stop();
}

bool TcpServer::start() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    retain_wsa();
    UniqueSocket srv(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!srv) {
        release_wsa();
        return false;
    }

    constexpr int kOpt = 1;
#ifdef _WIN32
    ::setsockopt(srv.get(), SOL_SOCKET, SO_REUSEADDR,
                 reinterpret_cast<const char*>(&kOpt), sizeof(kOpt));
#else
    ::setsockopt(srv.get(), SOL_SOCKET, SO_REUSEADDR, &kOpt, sizeof(kOpt));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(requested_port_);
    if (host_.empty() || host_ == "0.0.0.0") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (::inet_pton(AF_INET, host_.c_str(), &addr.sin_addr) != 1) {
        srv.reset();
        release_wsa();
        return false;
    }

    if (::bind(srv.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(srv.get(), SOMAXCONN) != 0) {
        srv.reset();
        release_wsa();
        return false;
    }

    sockaddr_in bound{};
    socklen_t len = sizeof(bound);
    if (::getsockname(srv.get(), reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        bound_port_ = ntohs(bound.sin_port);
    } else {
        bound_port_ = requested_port_;
    }

    listen_fd_.store(from_native(srv.release()), std::memory_order_release);
    running_.store(true, std::memory_order_release);
    return true;
}

void TcpServer::run() {
    while (running_.load(std::memory_order_acquire)) {
        const std::intptr_t fd = listen_fd_.load(std::memory_order_acquire);
        const NativeSocket srv = to_native(fd);
        if (srv == kInvalidSock) {
            break;
        }

        sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        const NativeSocket client =
            ::accept(srv, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
        if (client == kInvalidSock) {
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        const std::intptr_t client_fd = from_native(client);
        register_client_fd(client_fd);

        // Detached per-connection worker tracked by active_clients_ & all_clients_done_cv_.
        // Avoids unbounded std::vector<std::thread> growth over long server lifetimes.
        std::thread(&TcpServer::handle_client, this, client_fd).detach();
    }
}

void TcpServer::stop() {
    const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    const std::intptr_t srv_fd = listen_fd_.exchange(-1, std::memory_order_acq_rel);

    if (srv_fd >= 0) {
        close_native_socket(to_native(srv_fd));
    }

    {
        std::lock_guard lock(clients_mtx_);
        for (const std::intptr_t fd : client_fds_) {
            close_native_socket(to_native(fd));
        }
    }

    // Wait cleanly until every active client handler finishes before returning / releasing WSA.
    {
        std::unique_lock lock(clients_mtx_);
        all_clients_done_cv_.wait(lock, [this] {
            return active_clients_.load(std::memory_order_acquire) == 0;
        });
    }

    if (was_running) {
        release_wsa();
    }
}

void TcpServer::register_client_fd(std::intptr_t fd) {
    std::lock_guard lock(clients_mtx_);
    client_fds_.push_back(fd);
    active_clients_.fetch_add(1, std::memory_order_acq_rel);
}

void TcpServer::unregister_client_fd(std::intptr_t fd) {
    bool last_client = false;
    {
        std::lock_guard lock(clients_mtx_);
        std::erase(client_fds_, fd);
        if (active_clients_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            last_client = true;
        }
    }
    if (last_client) {
        all_clients_done_cv_.notify_all();
    }
}

void TcpServer::handle_client(std::intptr_t client_fd) {
    UniqueSocket sock(to_native(client_fd));
    std::string recv_buffer;
    recv_buffer.reserve(4096);
    std::array<char, 4096> chunk{};

    bool keep_open = true;
    while (keep_open && running_.load(std::memory_order_acquire)) {
#ifdef _WIN32
        const int n = ::recv(sock.get(), chunk.data(), static_cast<int>(chunk.size()), 0);
#else
        const ssize_t n = ::recv(sock.get(), chunk.data(), chunk.size(), 0);
#endif
        if (n <= 0) {
            break;
        }
        recv_buffer.append(chunk.data(), static_cast<std::size_t>(n));

        // Batch all pipelined responses in recv_buffer into one write when possible.
        std::string out_batch;
        while (keep_open) {
            ParsedCommand cmd;
            std::string err_msg;
            const ParseStatus st = parse_request(recv_buffer, cmd, err_msg);
            if (st == ParseStatus::Incomplete) {
                break;
            }
            if (st == ParseStatus::Error) {
                const RespValue err_reply = RespValue::error(err_msg);
                out_batch.append(cmd.is_resp ? serialize_resp(err_reply)
                                             : (format_human(err_reply) + "\n"));
                recv_buffer.clear();
                break;
            }
            if (cmd.args.empty()) {
                continue;
            }

            const RespValue reply = dispatcher_.execute(cmd.args);
            out_batch.append(cmd.is_resp ? serialize_resp(reply)
                                         : (format_human(reply) + "\n"));

            if (iequals_ascii(cmd.args[0], "QUIT") || iequals_ascii(cmd.args[0], "EXIT")) {
                keep_open = false;
                break;
            }
        }

        if (!out_batch.empty() && !send_all(sock.get(), out_batch)) {
            break;
        }
    }

    sock.reset();
    unregister_client_fd(client_fd);
}

} // namespace mini_redis
