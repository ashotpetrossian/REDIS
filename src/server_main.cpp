#include "redis/database.hpp"
#include "redis/storage.hpp"
#include "redis/tcp_server.hpp"
#include "redis/types.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace {

mini_redis::TcpServer* g_server = nullptr;
std::atomic<bool> g_shutdown_requested{false};

void handle_signal(int /*sig*/) {
    if (!g_shutdown_requested.exchange(true, std::memory_order_acq_rel) && g_server != nullptr) {
        g_server->stop();
    }
}

void print_usage(std::string_view prog) {
    std::cout
        << "Mini-Redis Server (C++20 STL + SQLite3 + RESP2/Inline)\n"
        << "Usage: " << prog << " [options]\n\n"
        << "Options:\n"
        << "  --host <ip>      Bind address (default: 127.0.0.1)\n"
        << "  --port <port>    TCP port (default: 6379)\n"
        << "  --db <path>      SQLite3 database file (default: redis_store.db)\n"
        << "  --no-persist     Run in pure in-memory mode (no SQLite disk writes)\n"
        << "  --help           Show this help message\n";
}

} // namespace

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    std::uint16_t port = 6379;
    std::string db_path = "redis_store.db";
    bool persist = true;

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
        } else if (arg == "--db" && i + 1 < argc) {
            db_path = argv[++i];
        } else if (arg == "--no-persist") {
            persist = false;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    try {
        mini_redis::SocketRuntime sock_runtime;

        std::unique_ptr<mini_redis::IStorage> storage;
        if (persist) {
            storage = std::make_unique<mini_redis::SqliteStorage>(db_path);
        }

        mini_redis::Database db(std::move(storage));
        mini_redis::TcpServer server(db, host, port);
        g_server = &server;

        std::signal(SIGINT, handle_signal);
#ifdef SIGTERM
        std::signal(SIGTERM, handle_signal);
#endif

        if (!server.start()) {
            std::cerr << "Failed to bind/listen on " << host << ":" << port << "\n";
            return 1;
        }

        std::cout << "==============================================\n"
                  << "  Mini-Redis Server (C++20 + SQLite3 + RESP2)\n"
                  << "==============================================\n"
                  << "  Listening on : " << host << ":" << server.bound_port() << "\n"
                  << "  Persistence  : "
                  << (persist ? ("SQLite3 WAL (" + db_path + ")") : "In-Memory Only") << "\n"
                  << "  Loaded Keys  : " << db.dbsize() << "\n"
                  << "  Protocols    : RESP2 (redis-cli compatible) & Inline\n"
                  << "  Press Ctrl+C to stop gracefully.\n"
                  << "==============================================\n" << std::flush;

        server.run();
        g_server = nullptr;
        std::cout << "\nServer stopped cleanly.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Fatal error: " << ex.what() << "\n";
        return 1;
    }
}
