# Mini-Redis (C++20 + SQLite3 + RESP2)

[![C++20 Build & GoogleTest CI](https://github.com/ashotpetrossian/REDIS/actions/workflows/ci.yml/badge.svg)](https://github.com/ashotpetrossian/REDIS/actions/workflows/ci.yml)
![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)
![SQLite3](https://img.shields.io/badge/Persistence-SQLite3%20WAL-003B57.svg)
![GoogleTest](https://img.shields.io/badge/Tests-GoogleTest%2027%2F27-brightgreen.svg)
![Platform](https://img.shields.io/badge/Platform-Windows%20%7C%20Linux-lightgrey.svg)

A modern, multi-client, thread-safe **Redis-compatible key-value server and CLI client** written in **C++20**.

Mini-Redis combines an ultra-fast **C++20 STL in-memory engine** (`std::unordered_map`, `std::deque`, `std::unordered_set`, `std::set`, `std::variant`) with an embedded **SQLite3 (WAL mode)** relational storage backend for ACID crash durability, **TTL key expiration** (lazy + background reaper), and a **dual-protocol TCP server** speaking both standard **RESP2** (compatible with official `redis-cli` and `redis-py`) and human-friendly **Inline** commands.

---

## Architecture

```mermaid
flowchart LR
    C1["Official redis-cli / redis-py<br/>(RESP2 Wire Protocol)"]
    C2["Included redis_client<br/>(Interactive RESP2 CLI)"]
    C3["Telnet / Netcat<br/>(Plain-Text Inline)"]

    subgraph Server["redis_server (Cross-Platform Winsock2 / POSIX TCP)"]
        P["Dual Protocol Parser<br/>(RESP2 + Inline)"]
        D["Command Dispatcher<br/>(50+ Case-Insensitive Commands)"]
        DB["Thread-Safe In-Memory Engine<br/>C++20 STL + std::shared_mutex"]
        TTL["TTL Expiration<br/>(Lazy Check + Background Reaper)"]
    end

    SQL[("Embedded SQLite3 Database<br/>WAL Mode · ACID Transactions<br/>6 Normalized Tables")]

    C1 <-->|TCP 6379| P
    C2 <-->|TCP 6379| P
    C3 <-->|TCP 6379| P
    P --> D --> DB
    TTL -.->|Reaps Expired Keys| DB
    DB <-->|Write-Through Sync & Startup Reload| SQL
```

---

## Key Features

- **Pure C++20 STL Data Engine:** Unified type-safe keyspace (`std::variant`) supporting all 5 core Redis data structures:
  - **Strings** (`std::string`)
  - **Lists** (`std::deque<std::string>`)
  - **Hashes** (`std::unordered_map<std::string, std::string>`)
  - **Sets** (`std::unordered_set<std::string>`)
  - **Sorted Sets / ZSets** (dual-index `std::unordered_map<std::string, double>` + `std::set<std::pair<double, std::string>>` for $O(\log N)$ ordered range queries and $O(1)$ score lookups)
- **Embedded SQLite3 Persistence (WAL Mode):** Automatically downloaded and compiled via CMake `FetchContent`. Every write syncs through prepared SQL statements inside ACID transactions across 6 normalized tables (`kv_meta`, `kv_strings`, `kv_lists`, `kv_hashes`, `kv_sets`, `kv_zsets`), while reads hit RAM directly at millions of ops/sec. Restarting the server automatically reloads all keys and active TTLs (and prunes already-expired keys).
- **Multi-Client Concurrency:** Unlimited concurrent TCP clients share a single database protected by `std::shared_mutex` (parallel concurrent readers, exclusive writers) with zero global buffers and no fixed message length limits.
- **RESP2 & Inline Wire Protocol:** Auto-detects standard RESP2 framing (`*3\r\n$3\r\nSET\r\n...`) and plain-text inline commands on every connection — connect with the included `redis_client`, official `redis-cli`, or standard Redis client libraries (e.g., Python `redis`).
- **TTL / Key Expiration:** Supports `EXPIRE`, `PEXPIRE`, `TTL`, `PTTL`, `PERSIST`, and `SET ... EX/PX`, combining instant lazy expiration on access with a periodic background reaper thread.
- **Zero-Setup Cross-Platform Build & Tests:** Single CMake build targeting Windows (Winsock2) and Linux (POSIX), with 14 GoogleTest suites (covering commands, edge cases, TTL, SQLite3 restart recovery, 16-thread stress concurrency, RESP framing, and live TCP end-to-end tests) plus GitHub Actions CI.

---

## Quick Start

### Prerequisites
- A C++20 compiler (**GCC 11+**, **Clang 14+**, or **MSVC 2022+**)
- **CMake 3.20+** (SQLite3 and GoogleTest are fetched automatically by CMake — no manual library installation required)

### Download, Build & Run Tests

Clone with Git (or click **Code -> Download ZIP** on GitHub and extract the folder):

```bash
# 1. Clone the repository
git clone https://github.com/ashotpetrossian/REDIS.git
cd REDIS

# 2. Configure and build (Release mode)
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel

# 3. Run the full GoogleTest suite
ctest --test-dir build -C Release --output-on-failure
```

> **Windows binary paths:** MinGW / Ninja builds place executables in `.\build\redis_server.exe` and `.\build\redis_client.exe`. Visual Studio (MSVC) multi-config builds place them in `.\build\Release\redis_server.exe` and `.\build\Release\redis_client.exe`.

### Start the Server (Terminal 1) — Modes & Persistence Options

Open **Terminal 1** to launch `redis_server` (keep it running while you connect from a second terminal). Mini-Redis supports multiple launch modes depending on whether you want **permanent disk durability** (via embedded SQLite3) or **maximum in-memory speed** (pure RAM):

| Mode | Command (Linux/macOS · PowerShell uses `.\build\redis_server.exe`) | How It Works & How Data Is Saved |
| :--- | :--- | :--- |
| **1. Default Persistent (SQLite3 WAL)** | `./build/redis_server` | Listens on `127.0.0.1:6379` (local PC only). Reads hit RAM at millions of ops/sec; every write is committed atomically to `redis_store.db` on your local HDD/SSD (with companion `-wal` / `-shm` journal files). All permanent keys and active TTLs automatically reload on restart. |
| **2. Custom Database File & Port** | `./build/redis_server --port 6380 --db mydata.db` | Same SQLite3 WAL durability, but lets you choose a custom port and a dedicated `.db` file path — ideal for running multiple isolated instances on the same machine (e.g., dev vs. test). |
| **3. Pure In-Memory (Volatile Cache)** | `./build/redis_server --no-persist` | Disables SQLite3 completely. Zero disk writes and maximum write throughput (~3M–8M ops/sec). All data lives strictly in RAM and is cleared when the server stops. |
| **4. LAN / Network-Accessible Server** | `./build/redis_server --host 0.0.0.0 --port 6379 --db prod.db` | Binds to all network interfaces so other machines/containers on your network can connect (instead of localhost-only `127.0.0.1`). Data is saved on the server machine's disk at `prod.db`. |

#### All Server CLI Flags

| Flag | Default | Description |
| :--- | :--- | :--- |
| `--host <ip>` | `127.0.0.1` | IPv4 bind address (`127.0.0.1` = local machine only, `0.0.0.0` = all interfaces) |
| `--port <port>` | `6379` | TCP port to listen on (`1`–`65535`) |
| `--db <path>` | `redis_store.db` | Local SQLite3 database file path (created automatically if it does not exist) |
| `--no-persist` | *(off)* | Disable SQLite3 disk persistence and run strictly in RAM |
| `--help` / `-h` | — | Print usage and flag reference |

> **How Persistence & TTL Interact:** Keys created without a TTL (`SET`, `HSET`, `RPUSH`, etc.) are saved permanently in SQLite3 across restarts and reboots until explicitly deleted (`DEL` / `FLUSHALL`). Keys with a TTL (`EX`/`PX`/`EXPIRE`/`PEXPIRE`) store their exact expiration timestamp in SQLite3 — if they expire while the server is running *or* while it is offline, they are automatically removed from both RAM and SQLite3.

### End-to-End Python Verification (Optional)

In addition to the C++ GoogleTest suite (`ctest`), two zero-dependency Python 3 test suites verify live TCP behavior across both **RESP2** and **Inline** protocols:

```bash
# Run all 130 declarative command & error checks (tests/commands.txt)
python scripts/run_command_file.py           # auto-launches & stops server
python scripts/run_command_file.py --verbose # also prints exact raw RESP2 vs. Inline bytes

# Run all 97 live stress, binary/64KB payload, concurrency & server-restart checks
python scripts/e2e_verify.py
```

### Connect with a Client (Terminal 2)

Open **Terminal 2** while `redis_server` is running in Terminal 1:

**Option 1 — Included interactive CLI (`redis_client`):**
```bash
# Linux / macOS:
./build/redis_client --host 127.0.0.1 --port 6379

# Windows PowerShell (MinGW/Ninja, or .\build\Release\redis_client.exe for MSVC):
.\build\redis_client.exe --host 127.0.0.1 --port 6379
```
```text
Connected to 127.0.0.1:6379 (RESP2). Type commands or 'quit' to exit.
127.0.0.1:6379> SET user:1 "Ashot" EX 60
OK
127.0.0.1:6379> GET user:1
"Ashot"
127.0.0.1:6379> TTL user:1
(integer) 56
127.0.0.1:6379> ZADD leaderboard 100 alice 250.5 bob 50 charlie
(integer) 3
127.0.0.1:6379> ZRANGE leaderboard 0 -1 WITHSCORES
1) "charlie"
2) "50"
3) "alice"
4) "100"
5) "bob"
6) "250.5"
```

**Option 2 — Official `redis-cli` or Python `redis`:**
```bash
redis-cli -p 6379 PING
# PONG
```
```python
import redis
r = redis.Redis(host="127.0.0.1", port=6379, decode_responses=True)
r.set("hello", "world")
print(r.get("hello"))  # world
```

---

## Supported Commands (50+)

All command names are case-insensitive and enforce Redis `WRONGTYPE` safety across data types.

| Category | Commands |
| :--- | :--- |
| **General & Connection** | `PING [msg]`, `ECHO <msg>`, `KEYS [pattern]` (`KEYS*` alias), `EXISTS <k...>`, `DEL <k...>`, `TYPE <k>`, `DBSIZE`, `FLUSHALL`, `COMMAND`, `QUIT` / `EXIT` |
| **TTL / Expiration** | `EXPIRE <k> <sec>`, `PEXPIRE <k> <ms>`, `TTL <k>`, `PTTL <k>`, `PERSIST <k>` |
| **Strings** | `SET <k> <v> [EX s \| PX ms] [NX \| XX]`, `GET <k>`, `GETRANGE <k> <start> <end>`, `INCR <k>`, `DECR <k>`, `INCRBY <k> <n>`, `DECRBY <k> <n>`, `APPEND <k> <v>`, `STRLEN <k>`, `MSET <k v ...>`, `MGET <k...>` |
| **Lists** | `LPUSH`, `RPUSH`, `LPUSHX`, `RPUSHX`, `LPOP [count]`, `RPOP [count]`, `LRANGE`, `LLEN`, `LSET`, `LINSERT <k> BEFORE\|AFTER <pivot> <v>`, `LINDEX`, `LREM`, `SORT <k> [ASC\|DESC] [ALPHA]` (`LSORT` alias) |
| **Hashes** | `HSET <k> <f v ...>`, `HGET`, `HGETALL`, `HKEYS`, `HVALS`, `HEXISTS`, `HLEN`, `HSTRLEN`, `HDEL <k> <f...>` |
| **Sets** | `SADD`, `SREM`, `SMEMBERS`, `SCARD`, `SISMEMBER`, `SDIFF`, `SINTER`, `SUNION`, `SPOP [count]` |
| **Sorted Sets (ZSets)** | `ZADD <k> <score member ...>`, `ZRANGE <k> <start> <stop> [WITHSCORES]`, `ZCARD`, `ZREM`, `ZSCORE` |

---

## Benchmark

Measured locally with `./build/redis_bench` (GCC 16.2.0 `-O3`, C++20, Windows x64):

### Pure In-Memory Engine (`--no-persist`)
| Operation | Iterations | Throughput | Avg Latency |
| :--- | ---: | ---: | ---: |
| `SET` (strings) | 100,000 | **2,933,394 ops/sec** | 0.34 µs/op |
| `GET` (strings) | 100,000 | **4,670,191 ops/sec** | 0.21 µs/op |
| `INCR` (atomic counter) | 100,000 | **8,166,599 ops/sec** | 0.12 µs/op |
| `LPUSH` (deque list) | 100,000 | **7,466,866 ops/sec** | 0.13 µs/op |
| `HSET` (hash table) | 100,000 | **3,162,765 ops/sec** | 0.32 µs/op |
| `ZADD` (dual-index sorted set) | 100,000 | **2,295,205 ops/sec** | 0.44 µs/op |

### SQLite3 WAL Write-Through Mode (ACID Durable, Cached Prepared Statements)
| Operation | Iterations | Throughput | Avg Latency |
| :--- | ---: | ---: | ---: |
| `SET` (SQLite3 WAL commit) | 2,000 | **18,605 ops/sec** | 53.75 µs/op |
| `HSET` (SQLite3 WAL commit) | 2,000 | **19,266 ops/sec** | 51.90 µs/op |
| `ZADD` (SQLite3 WAL commit) | 2,000 | **17,777 ops/sec** | 56.25 µs/op |
| `GET` (served from RAM cache) | 100,000 | **6,952,024 ops/sec** | 0.14 µs/op |

---

## Project Structure

```text
REDIS/
├── CMakeLists.txt                  # C++20 build + FetchContent (SQLite3 & GoogleTest)
├── .github/workflows/ci.yml        # Automated Ubuntu & Windows CI build/test matrix
├── include/redis/
│   ├── types.hpp                   # TransparentStringHash, Overloaded, EpochMs, from_chars/to_chars
│   ├── resp.hpp                    # Variant-based RespValue & RESP2/Inline wire APIs
│   ├── storage.hpp                 # IStorage interface & Pimpl SqliteStorage backend
│   ├── database.hpp                # Thread-safe STL engine + std::jthread TTL reaper
│   ├── command_dispatcher.hpp      # Zero-copy std::span 50+ command registry & router
│   └── tcp_server.hpp              # Cross-platform multi-client TCP server
├── src/
│   ├── resp.cpp                    # Streaming RESP2 + Inline parser/serializer
│   ├── storage_sqlite.cpp          # SQLite3 WAL schema, prepared statements, RAII guards
│   ├── database.cpp                # STL data operations, locking, lazy/active TTL
│   ├── command_dispatcher.cpp      # Command argument validation & dispatch
│   ├── tcp_server.cpp              # Winsock2 / POSIX accept & per-client session loop
│   ├── server_main.cpp             # redis_server CLI entrypoint & signal handling
│   └── client_main.cpp             # redis_client interactive RESP2 CLI
├── tests/
│   ├── redis_tests.cpp             # 27 exhaustive GoogleTest cases (50+ cmds, TTL, SQLite, concurrency, TCP)
│   └── commands.txt                # Editable declarative RESP2 & Inline command verification script
├── scripts/
│   ├── e2e_verify.py               # Standalone Python RESP2 + Inline live-server & restart verifier
│   └── run_command_file.py         # Runs & verifies tests/commands.txt in RESP2 and Inline modes
├── bench/
│   └── benchmark.cpp               # In-memory vs. SQLite3 WAL throughput benchmark
└── LICENSE
```

---

## License

MIT License — see [LICENSE](LICENSE) for details.
