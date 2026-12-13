#include "redis/resp.hpp"
#include "redis/tcp_server.hpp"
#include "redis/types.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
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

namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;
void close_native(NativeSocket s) noexcept {
    if (s != INVALID_SOCKET) {
        ::shutdown(s, SD_BOTH);
        ::closesocket(s);
    }
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;
void close_native(NativeSocket s) noexcept {
    if (s >= 0) {
        ::shutdown(s, SHUT_RDWR);
        ::close(s);
    }
}
#endif

class ClientSocket {
public:
    explicit ClientSocket(NativeSocket s = kInvalidSock) noexcept : sock_(s) {}
    ~ClientSocket() { close_native(sock_); }
    ClientSocket(const ClientSocket&) = delete;
    ClientSocket& operator=(const ClientSocket&) = delete;

    [[nodiscard]] NativeSocket get() const noexcept { return sock_; }
    [[nodiscard]] explicit operator bool() const noexcept { return sock_ != kInvalidSock; }

private:
    NativeSocket sock_;
};

[[nodiscard]] bool send_all(NativeSocket sock, std::string_view payload) noexcept {
    std::size_t sent_total = 0;
    while (sent_total < payload.size()) {
#ifdef _WIN32
        const int chunk = static_cast<int>(std::min<std::size_t>(payload.size() - sent_total, 65536));
        const int n = ::send(sock, payload.data() + sent_total, chunk, 0);
#else
        const ssize_t n = ::send(sock, payload.data() + sent_total, payload.size() - sent_total, 0);
#endif
        if (n <= 0) return false;
        sent_total += static_cast<std::size_t>(n);
    }
    return true;
}

void print_usage(std::string_view prog) {
    std::cout
        << "Mini-Redis CLI Client (speaks standard RESP2)\n"
        << "Usage: " << prog << " [options]\n\n"
        << "Options:\n"
        << "  --host <ip>      Server address (default: 127.0.0.1)\n"
        << "  --port <port>    Server port (default: 6379)\n"
        << "  --help           Show this help message\n";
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

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    std::uint16_t port = 6379;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--host" && i + 1 < argc) {
            host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            const auto parsed = mini_redis::parse_int64_exact(argv[++i]);
            if (!parsed || *parsed <= 0 || *parsed > 65535) {
                std::cerr << "Error: invalid port number.\n";
                return 1;
            }
            port = static_cast<std::uint16_t>(*parsed);
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    mini_redis::SocketRuntime sock_runtime;
    ClientSocket sock(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!sock) {
        std::cerr << "Error: failed to create socket.\n";
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        std::cerr << "Error: invalid IPv4 host address '" << host << "'.\n";
        return 1;
    }

    if (::connect(sock.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::cerr << "Could not connect to Redis at " << host << ":" << port
                  << " (is redis_server running?)\n";
        return 1;
    }

    std::cout << "Connected to " << host << ":" << port
              << " (RESP2). Type commands or 'quit' to exit.\n";

    std::string recv_buf;
    std::array<char, 4096> chunk{};
    std::string line;

    while (true) {
        std::cout << host << ":" << port << "> " << std::flush;
        if (!std::getline(std::cin, line)) {
            break;
        }

        const auto tokens = mini_redis::tokenize_inline(line);
        if (!tokens) {
            std::cout << "(error) ERR unbalanced quotes in command\n";
            continue;
        }
        if (tokens->empty()) {
            continue;
        }

        const std::string wire = mini_redis::encode_resp_command(*tokens);
        if (!send_all(sock.get(), wire)) {
            std::cerr << "Connection lost while sending command.\n";
            break;
        }

        mini_redis::RespValue reply;
        std::string err_msg;
        while (true) {
            const auto st = mini_redis::parse_resp_value(recv_buf, reply, err_msg);
            if (st == mini_redis::ParseStatus::Ok) {
                break;
            }
            if (st == mini_redis::ParseStatus::Error) {
                std::cerr << "Protocol error from server: " << err_msg << "\n";
                return 1;
            }

#ifdef _WIN32
            const int n = ::recv(sock.get(), chunk.data(), static_cast<int>(chunk.size()), 0);
#else
            const ssize_t n = ::recv(sock.get(), chunk.data(), chunk.size(), 0);
#endif
            if (n <= 0) {
                std::cout << "Server closed the connection.\n";
                return 0;
            }
            recv_buf.append(chunk.data(), static_cast<std::size_t>(n));
        }

        std::cout << mini_redis::format_human(reply) << "\n";
        if (iequals_ascii((*tokens)[0], "QUIT") || iequals_ascii((*tokens)[0], "EXIT")) {
            break;
        }
    }

    return 0;
}
