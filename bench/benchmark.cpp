#include "redis/command_dispatcher.hpp"
#include "redis/database.hpp"
#include "redis/storage.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace {

using Clock = std::chrono::steady_clock;

template <typename Fn>
void run_bench(std::string_view label, int iterations, Fn&& fn) {
    const auto t0 = Clock::now();
    for (int i = 0; i < iterations; ++i) {
        fn(i);
    }
    const auto t1 = Clock::now();
    const double elapsed_sec = std::chrono::duration<double>(t1 - t0).count();
    const double ops_per_sec = static_cast<double>(iterations) / elapsed_sec;
    const double us_per_op = (elapsed_sec * 1e6) / static_cast<double>(iterations);

    std::cout << std::left << std::setw(24) << label
              << std::right << std::setw(10) << iterations << " ops | "
              << std::fixed << std::setprecision(0) << std::setw(10) << ops_per_sec << " ops/sec | "
              << std::fixed << std::setprecision(2) << std::setw(7) << us_per_op << " us/op\n";
}

} // namespace

int main() {
    std::cout << "=====================================================================\n"
              << "  Mini-Redis Performance Benchmark (C++20 STL + SQLite3 WAL)\n"
              << "=====================================================================\n\n";

    // 1. Pure In-Memory Mode
    {
        std::cout << "[Mode 1] Pure In-Memory Engine (C++20 STL + Transparent Hash)\n"
                  << "---------------------------------------------------------------------\n";
        mini_redis::Database db;
        mini_redis::CommandDispatcher disp(db);

        constexpr int N = 100'000;
        run_bench("SET (strings)", N, [&](int i) {
            const std::array<std::string, 3> cmd{"SET", "k:" + std::to_string(i), "value_" + std::to_string(i)};
            (void)disp.execute(cmd);
        });
        run_bench("GET (strings)", N, [&](int i) {
            const std::array<std::string, 2> cmd{"GET", "k:" + std::to_string(i)};
            (void)disp.execute(cmd);
        });
        run_bench("INCR (atomic)", N, [&](int) {
            static const std::array<std::string, 2> cmd{"INCR", "bench_counter"};
            (void)disp.execute(cmd);
        });
        run_bench("LPUSH (list)", N, [&](int i) {
            const std::array<std::string, 3> cmd{"LPUSH", "bench_list", std::to_string(i)};
            (void)disp.execute(cmd);
        });
        run_bench("HSET (hash)", N, [&](int i) {
            const std::array<std::string, 4> cmd{"HSET", "bench_hash", "f:" + std::to_string(i), "v"};
            (void)disp.execute(cmd);
        });
        run_bench("ZADD (sorted set)", N, [&](int i) {
            const std::array<std::string, 4> cmd{"ZADD", "bench_zset", std::to_string(i), "m:" + std::to_string(i)};
            (void)disp.execute(cmd);
        });
        std::cout << "\n";
    }

    // 2. SQLite3 WAL Durable Mode (with cached prepared statements)
    {
        std::cout << "[Mode 2] SQLite3 WAL Write-Through (Cached Prepared Statements)\n"
                  << "---------------------------------------------------------------------\n";
        const auto db_path = std::filesystem::temp_directory_path() / "mini_redis_bench.db";
        const std::string p = db_path.string();
        std::error_code ec;
        std::filesystem::remove(p, ec);
        std::filesystem::remove(p + "-wal", ec);
        std::filesystem::remove(p + "-shm", ec);

        {
            mini_redis::Database db(std::make_unique<mini_redis::SqliteStorage>(p));
            mini_redis::CommandDispatcher disp(db);

            constexpr int W = 2000;
            constexpr int R = 100'000;
            run_bench("SET (SQLite3 WAL)", W, [&](int i) {
                const std::array<std::string, 3> cmd{"SET", "sk:" + std::to_string(i), "val_" + std::to_string(i)};
                (void)disp.execute(cmd);
            });
            run_bench("GET (RAM cache hit)", R, [&](int i) {
                const std::array<std::string, 2> cmd{"GET", "sk:" + std::to_string(i % W)};
                (void)disp.execute(cmd);
            });
            run_bench("HSET (SQLite3 WAL)", W, [&](int i) {
                const std::array<std::string, 4> cmd{"HSET", "sh", "f:" + std::to_string(i), "v"};
                (void)disp.execute(cmd);
            });
            run_bench("ZADD (SQLite3 WAL)", W, [&](int i) {
                const std::array<std::string, 4> cmd{"ZADD", "sz", std::to_string(i), "m:" + std::to_string(i)};
                (void)disp.execute(cmd);
            });
        }

        std::filesystem::remove(p, ec);
        std::filesystem::remove(p + "-wal", ec);
        std::filesystem::remove(p + "-shm", ec);
        std::cout << "\n";
    }

    return 0;
}
