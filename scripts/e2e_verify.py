#!/usr/bin/env python3
"""
Mini-Redis End-to-End Verification Suite (Pure Python 3 Stdlib — Zero Pip Deps)

Tests a live Mini-Redis server over real TCP sockets using:
  1. Standard RESP2 wire protocol (just like official redis-cli / redis-py)
  2. Plain-text Inline ("easy worded") protocol
  3. Cross-protocol shared state (RESP2 client <-> Inline client)
  4. All 50+ commands across Strings, Lists, Hashes, Sets, Sorted Sets, TTL, Errors
  5. Binary payloads (embedded NUL & CRLF), 64 KB payloads, and RESP2 pipelining
  6. 8-thread concurrent TCP stress test
  7. Malformed protocol resilience
  8. Full server stop + restart SQLite3 WAL persistence check (auto-launch mode)

Usage:
  # Auto-launch mode (starts build/redis_server, tests everything including restart, cleans up):
  python scripts/e2e_verify.py

  # Live-server mode (tests a redis_server you already started manually):
  python scripts/e2e_verify.py --host 127.0.0.1 --port 6379
"""

from __future__ import annotations

import argparse
import os
import pathlib
import socket
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass
from typing import Any


# =============================================================================
# Minimal RESP2 Wire Protocol Client (Zero Dependencies)
# =============================================================================

@dataclass
class RespError:
    message: str


@dataclass
class SimpleString:
    value: str


def encode_resp_command(*args: str | bytes) -> bytes:
    parts = [f"*{len(args)}\r\n".encode("ascii")]
    for arg in args:
        raw = arg if isinstance(arg, bytes) else str(arg).encode("utf-8")
        parts.append(f"${len(raw)}\r\n".encode("ascii"))
        parts.append(raw)
        parts.append(b"\r\n")
    return b"".join(parts)


class RespClient:
    def __init__(self, host: str, port: int, timeout: float = 5.0) -> None:
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.buf = bytearray()

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def __enter__(self) -> RespClient:
        return self

    def __exit__(self, *_: Any) -> None:
        self.close()

    def _read_more(self) -> None:
        chunk = self.sock.recv(8192)
        if not chunk:
            raise ConnectionError("Server closed TCP connection unexpectedly")
        self.buf.extend(chunk)

    def _read_line(self) -> bytes:
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            self._read_more()

    def _read_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            self._read_more()
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def read_reply(self, decode_utf8: bool = True) -> Any:
        while not self.buf:
            self._read_more()
        prefix = bytes(self.buf[:1])
        del self.buf[:1]
        line = self._read_line()

        if prefix == b"+":
            return SimpleString(line.decode("utf-8"))
        if prefix == b"-":
            return RespError(line.decode("utf-8"))
        if prefix == b":":
            return int(line)
        if prefix == b"$":
            length = int(line)
            if length == -1:
                return None
            payload = self._read_exact(length)
            crlf = self._read_exact(2)
            if crlf != b"\r\n":
                raise ValueError(f"Expected CRLF after bulk payload, got {crlf!r}")
            return payload.decode("utf-8") if decode_utf8 else payload
        if prefix == b"*":
            count = int(line)
            if count == -1:
                return None
            return [self.read_reply(decode_utf8=decode_utf8) for _ in range(count)]
        raise ValueError(f"Unexpected RESP prefix byte: {prefix!r}")

    def cmd(self, *args: str | bytes, decode_utf8: bool = True) -> Any:
        self.sock.sendall(encode_resp_command(*args))
        return self.read_reply(decode_utf8=decode_utf8)

    def pipeline(self, commands: list[tuple[str | bytes, ...]], decode_utf8: bool = True) -> list[Any]:
        payload = b"".join(encode_resp_command(*c) for c in commands)
        self.sock.sendall(payload)
        return [self.read_reply(decode_utf8=decode_utf8) for _ in commands]


class InlineClient:
    """Sends human-typed plain-text commands ending with \\r\\n (easy worded mode)."""

    def __init__(self, host: str, port: int, timeout: float = 5.0) -> None:
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.file = self.sock.makefile("rwb", buffering=0)

    def close(self) -> None:
        try:
            self.file.close()
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass

    def __enter__(self) -> InlineClient:
        return self

    def __exit__(self, *_: Any) -> None:
        self.close()

    def send_line(self, line: str) -> str:
        self.sock.sendall((line + "\r\n").encode("utf-8"))
        return self.file.readline().decode("utf-8").rstrip("\r\n")


# =============================================================================
# Assertion Harness
# =============================================================================

class Verifier:
    def __init__(self) -> None:
        self.passed = 0
        self.failed = 0

    def section(self, title: str) -> None:
        print(f"\n=== {title} ===")

    def check(self, name: str, actual: Any, expected: Any) -> None:
        if actual == expected:
            self.passed += 1
            print(f"  [PASS] {name}")
        else:
            self.failed += 1
            print(f"  [FAIL] {name}\n         expected: {expected!r}\n         actual  : {actual!r}")

    def check_true(self, name: str, condition: bool, detail: str = "") -> None:
        if condition:
            self.passed += 1
            print(f"  [PASS] {name}")
        else:
            self.failed += 1
            print(f"  [FAIL] {name} ({detail})")

    def check_error(self, name: str, actual: Any, substring: str = "") -> None:
        ok = isinstance(actual, RespError) and (substring in actual.message)
        self.check_true(name, ok, f"got {actual!r}, expected RespError containing {substring!r}")


# =============================================================================
# Verification Suites
# =============================================================================

def run_protocol_and_command_suite(v: Verifier, host: str, port: int) -> None:
    with RespClient(host, port) as c:
        v.section("1. General Commands & Case-Insensitivity (RESP2)")
        v.check("FLUSHALL clean slate", c.cmd("FLUSHALL"), SimpleString("OK"))
        v.check("PING", c.cmd("ping"), SimpleString("PONG"))
        v.check("PING custom", c.cmd("PING", "hello mini-redis"), "hello mini-redis")
        v.check("ECHO", c.cmd("eChO", "resp2 works"), "resp2 works")
        v.check("COMMAND handshake", c.cmd("COMMAND"), [])
        v.check_error("Unknown command error", c.cmd("DOESNOTEXIST"), "unknown command")

        v.section("2. String Commands, Options, Binary & Large Payloads (RESP2)")
        v.check("SET basic", c.cmd("SET", "user:1", "Ashot"), SimpleString("OK"))
        v.check("GET basic", c.cmd("GET", "user:1"), "Ashot")
        v.check("GET missing -> nil", c.cmd("GET", "missing"), None)
        v.check("SET NX existing -> nil", c.cmd("SET", "user:1", "Other", "NX"), None)
        v.check("SET XX existing -> OK", c.cmd("SET", "user:1", "Ashot P.", "XX"), SimpleString("OK"))
        v.check("STRLEN", c.cmd("STRLEN", "user:1"), 8)
        v.check("APPEND", c.cmd("APPEND", "user:1", "!"), 9)
        v.check("GETRANGE negative", c.cmd("GETRANGE", "user:1", "-3", "-1"), "P.!")
        v.check("MSET", c.cmd("MSET", "a", "10", "b", "20"), SimpleString("OK"))
        v.check("MGET", c.cmd("MGET", "a", "missing", "b"), ["10", None, "20"])
        v.check("INCR", c.cmd("INCR", "counter"), 1)
        v.check("INCRBY +10", c.cmd("INCRBY", "counter", "10"), 11)
        v.check("DECR (bug-fix check!)", c.cmd("DECR", "counter"), 10)
        v.check("DECRBY -4", c.cmd("DECRBY", "counter", "4"), 6)
        v.check_error("SET EX 0 error", c.cmd("SET", "badttl", "x", "EX", "0"), "invalid expire")

        # Binary payload with embedded NUL + CRLF
        raw_bin = b"bin\x00data\r\nend"
        v.check("SET binary payload", c.cmd("SET", "bin_key", raw_bin), SimpleString("OK"))
        v.check("GET binary payload exact", c.cmd("GET", "bin_key", decode_utf8=False), raw_bin)

        # 64 KB payload (far above legacy 255-byte cap)
        big_str = "R" * 65536
        v.check("SET 64KB payload", c.cmd("SET", "big_key", big_str), SimpleString("OK"))
        v.check("GET 64KB payload", c.cmd("GET", "big_key"), big_str)

        v.section("3. List Commands (RESP2)")
        v.check("LPUSHX missing -> 0", c.cmd("LPUSHX", "tasks", "x"), 0)
        v.check("RPUSH multi", c.cmd("RPUSH", "tasks", "t2", "t3"), 2)
        v.check("LPUSH multi", c.cmd("LPUSH", "tasks", "t1", "t0"), 4)
        v.check("LRANGE full", c.cmd("LRANGE", "tasks", "0", "-1"), ["t0", "t1", "t2", "t3"])
        v.check("LINDEX -1", c.cmd("LINDEX", "tasks", "-1"), "t3")
        v.check("LSET 0", c.cmd("LSET", "tasks", "0", "start"), SimpleString("OK"))
        v.check("LINSERT BEFORE", c.cmd("LINSERT", "tasks", "BEFORE", "t2", "mid"), 5)
        v.check("LPOP single", c.cmd("LPOP", "tasks"), "start")
        v.check("RPOP count=2", c.cmd("RPOP", "tasks", "2"), ["t3", "t2"])
        v.check("LLEN", c.cmd("LLEN", "tasks"), 2)
        v.check("RPUSH nums", c.cmd("RPUSH", "nums", "30", "4", "100", "2"), 4)
        v.check("SORT numeric ASC", c.cmd("SORT", "nums"), ["2", "4", "30", "100"])
        v.check("SORT numeric DESC", c.cmd("SORT", "nums", "DESC"), ["100", "30", "4", "2"])
        v.check("LSORT alpha", c.cmd("LSORT", "nums"), ["100", "2", "30", "4"])

        v.section("4. Hash Commands (RESP2)")
        v.check("HSET multi", c.cmd("HSET", "profile", "name", "Ashot", "lang", "C++20"), 2)
        v.check("HSET update -> 0 new", c.cmd("HSET", "profile", "lang", "C++20/STL"), 0)
        v.check("HGET", c.cmd("HGET", "profile", "lang"), "C++20/STL")
        v.check("HEXISTS", c.cmd("HEXISTS", "profile", "name"), 1)
        v.check("HLEN", c.cmd("HLEN", "profile"), 2)
        v.check("HSTRLEN", c.cmd("HSTRLEN", "profile", "name"), 5)
        v.check("HKEYS", c.cmd("HKEYS", "profile"), ["lang", "name"])
        v.check("HVALS", c.cmd("HVALS", "profile"), ["C++20/STL", "Ashot"])
        v.check("HGETALL", c.cmd("HGETALL", "profile"), ["lang", "C++20/STL", "name", "Ashot"])
        v.check("HDEL", c.cmd("HDEL", "profile", "lang"), 1)

        v.section("5. Set Commands & Algebra (RESP2)")
        v.check("SADD s1", c.cmd("SADD", "s1", "a", "b", "c", "a"), 3)
        v.check("SADD s2", c.cmd("SADD", "s2", "b", "c", "d"), 3)
        v.check("SCARD", c.cmd("SCARD", "s1"), 3)
        v.check("SISMEMBER", c.cmd("SISMEMBER", "s1", "b"), 1)
        v.check("SDIFF", c.cmd("SDIFF", "s1", "s2"), ["a"])
        v.check("SINTER", c.cmd("SINTER", "s1", "s2"), ["b", "c"])
        v.check("SUNION", c.cmd("SUNION", "s1", "s2"), ["a", "b", "c", "d"])
        popped = c.cmd("SPOP", "s2")
        v.check_true("SPOP returns member from s2", popped in {"b", "c", "d"}, f"got {popped!r}")

        v.section("6. Sorted Set (ZSet) Commands (RESP2)")
        v.check("ZADD multi", c.cmd("ZADD", "lb", "100", "alice", "50", "charlie", "250.5", "bob"), 3)
        v.check("ZADD update score", c.cmd("ZADD", "lb", "300", "alice"), 0)
        v.check("ZCARD", c.cmd("ZCARD", "lb"), 3)
        v.check("ZSCORE", c.cmd("ZSCORE", "lb", "bob"), "250.5")
        v.check(
            "ZRANGE WITHSCORES",
            c.cmd("ZRANGE", "lb", "0", "-1", "WITHSCORES"),
            ["charlie", "50", "bob", "250.5", "alice", "300"],
        )
        v.check("ZREM", c.cmd("ZREM", "lb", "bob"), 1)

        v.section("7. WRONGTYPE Safety, KEYS Glob, EXISTS, DEL, TTL / Expiration")
        v.check_error("WRONGTYPE LPUSH on string", c.cmd("LPUSH", "user:1", "x"), "WRONGTYPE")
        v.check_error("WRONGTYPE GET on zset", c.cmd("GET", "lb"), "WRONGTYPE")
        v.check("TYPE string", c.cmd("TYPE", "user:1"), SimpleString("string"))
        v.check("TYPE zset", c.cmd("TYPE", "lb"), SimpleString("zset"))
        v.check("KEYS user:*", c.cmd("KEYS", "user:*"), ["user:1"])
        v.check("EXISTS across types", c.cmd("EXISTS", "user:1", "tasks", "profile", "s1", "lb", "nope"), 5)

        v.check("SET with PX 120ms", c.cmd("SET", "ephemeral", "soon_gone", "PX", "120"), SimpleString("OK"))
        v.check("GET before expiry", c.cmd("GET", "ephemeral"), "soon_gone")
        time.sleep(0.18)
        v.check("GET after expiry -> nil", c.cmd("GET", "ephemeral"), None)
        v.check("TTL after expiry -> -2", c.cmd("TTL", "ephemeral"), -2)

        v.check("EXPIRE + PERSIST", c.cmd("EXPIRE", "user:1", "120"), 1)
        v.check_true("TTL > 60", c.cmd("TTL", "user:1") > 60, "expected TTL > 60")
        v.check("PERSIST", c.cmd("PERSIST", "user:1"), 1)
        v.check("TTL after PERSIST -> -1", c.cmd("TTL", "user:1"), -1)

        v.section("8. RESP2 Pipelining (Multiple Commands in One TCP Packet)")
        pipe_res = c.pipeline([
            ("SET", "p1", "one"),
            ("SET", "p2", "two"),
            ("MGET", "p1", "p2"),
            ("DEL", "p1", "p2"),
        ])
        v.check("Pipelined batch results", pipe_res, [SimpleString("OK"), SimpleString("OK"), ["one", "two"], 2])

    v.section("9. Plain-Text Inline ('Easy Worded') Protocol & Shared DB")
    with InlineClient(host, port) as ic, RespClient(host, port) as rc:
        v.check("Inline PING", ic.send_line("PING"), "PONG")
        v.check("Inline SET quoted", ic.send_line('SET easy_msg "hello from inline"'), "OK")
        v.check("RESP2 reads Inline's key!", rc.cmd("GET", "easy_msg"), "hello from inline")
        v.check("Inline reads RESP2's key!", ic.send_line("GET user:1"), '"Ashot P.!"')
        v.check("Inline INCR", ic.send_line("INCR inline_cnt"), "(integer) 1")
        v.check("Inline QUIT", ic.send_line("QUIT"), "OK")

    v.section("10. Concurrent Multi-Client TCP Stress (8 Threads x 50 Ops)")
    with RespClient(host, port) as c:
        c.cmd("DEL", "py_conc_cnt", "py_conc_list")

    errors: list[Exception] = []

    def worker(tid: int) -> None:
        try:
            with RespClient(host, port) as wc:
                for i in range(50):
                    wc.cmd("INCR", "py_conc_cnt")
                    wc.cmd("RPUSH", "py_conc_list", f"{tid}:{i}")
        except Exception as exc:  # noqa: BLE001
            errors.append(exc)

    threads = [threading.Thread(target=worker, args=(t,)) for t in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    v.check("Zero thread socket errors", len(errors), 0)
    with RespClient(host, port) as c:
        v.check("Exact concurrent INCR total (400)", c.cmd("GET", "py_conc_cnt"), "400")
        v.check("Exact concurrent RPUSH length (400)", c.cmd("LLEN", "py_conc_list"), 400)

    v.section("11. Malformed Protocol Resilience")
    bad_sock = socket.create_connection((host, port), timeout=3.0)
    try:
        bad_sock.sendall(b"*invalid_len\r\n")
        resp = bad_sock.recv(256).decode("utf-8", errors="replace")
        v.check_true(
            "Server replies with RESP2 protocol error",
            resp.startswith("-ERR Protocol error") and resp.endswith("\r\n"),
            f"got {resp!r}",
        )
    finally:
        bad_sock.close()

    with RespClient(host, port) as healthy:
        v.check("Healthy client still works after bad frame", healthy.cmd("PING"), SimpleString("PONG"))


def wait_for_server(host: str, port: int, timeout_s: float = 5.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            with RespClient(host, port, timeout=0.5) as c:
                if c.cmd("PING") == SimpleString("PONG"):
                    return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"Timed out waiting for redis_server on {host}:{port}")


def run_auto_with_restart(v: Verifier, server_bin: pathlib.Path, port: int) -> None:
    host = "127.0.0.1"
    with tempfile.TemporaryDirectory(prefix="mini_redis_e2e_") as tmpdir:
        db_path = pathlib.Path(tmpdir) / "e2e_store.db"

        # Launch #1
        print(f"Starting {server_bin.name} on {host}:{port} (SQLite3: {db_path.name})...")
        proc1 = subprocess.Popen(
            [str(server_bin), "--host", host, "--port", str(port), "--db", str(db_path)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        try:
            wait_for_server(host, port)
            run_protocol_and_command_suite(v, host, port)

            # Write durable sentinel keys across all 5 types + TTL before restarting
            with RespClient(host, port) as c:
                c.cmd("SET", "restart:str", "survived_restart")
                c.cmd("SET", "restart:ttl_alive", "still_here", "EX", "300")
                c.cmd("SET", "restart:ttl_dead", "should_expire", "PX", "60")
                c.cmd("RPUSH", "restart:list", "first", "second")
                c.cmd("HSET", "restart:hash", "author", "Ashot")
                c.cmd("SADD", "restart:set", "cpp20", "sqlite3")
                c.cmd("ZADD", "restart:zset", "10", "low", "99.5", "high")
        finally:
            proc1.terminate()
            proc1.wait(timeout=5)

        time.sleep(0.12)

        # Launch #2 on the exact same SQLite3 file
        v.section("12. Full Process Stop & Restart Persistence (SQLite3 WAL)")
        proc2 = subprocess.Popen(
            [str(server_bin), "--host", host, "--port", str(port), "--db", str(db_path)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        try:
            wait_for_server(host, port)
            with RespClient(host, port) as c:
                v.check("String survived restart", c.cmd("GET", "restart:str"), "survived_restart")
                v.check("Live TTL survived restart", c.cmd("GET", "restart:ttl_alive"), "still_here")
                v.check_true("TTL still active (>200s)", c.cmd("TTL", "restart:ttl_alive") > 200)
                v.check("Expired key pruned on restart", c.cmd("GET", "restart:ttl_dead"), None)
                v.check("List survived restart", c.cmd("LRANGE", "restart:list", "0", "-1"), ["first", "second"])
                v.check("Hash survived restart", c.cmd("HGET", "restart:hash", "author"), "Ashot")
                v.check("Set survived restart", c.cmd("SMEMBERS", "restart:set"), ["cpp20", "sqlite3"])
                v.check(
                    "ZSet survived restart",
                    c.cmd("ZRANGE", "restart:zset", "0", "-1", "WITHSCORES"),
                    ["low", "10", "high", "99.5"],
                )
        finally:
            proc2.terminate()
            proc2.wait(timeout=5)


def main() -> int:
    parser = argparse.ArgumentParser(description="Mini-Redis end-to-end Python verifier (RESP2 + Inline)")
    parser.add_argument("--host", default="127.0.0.1", help="Target host (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=0, help="Connect to an already-running server on this port")
    parser.add_argument("--server-bin", default="", help="Path to redis_server executable (auto mode)")
    args = parser.parse_args()

    v = Verifier()
    if args.port > 0:
        print(f"Connecting to live Mini-Redis server at {args.host}:{args.port}...")
        run_protocol_and_command_suite(v, args.host, args.port)
    else:
        repo_root = pathlib.Path(__file__).resolve().parent.parent
        exe_name = "redis_server.exe" if os.name == "nt" else "redis_server"
        server_bin = pathlib.Path(args.server_bin) if args.server_bin else (repo_root / "build" / exe_name)
        if not server_bin.exists():
            print(f"Error: server binary not found at {server_bin}. Build the project first.", file=sys.stderr)
            return 2
        run_auto_with_restart(v, server_bin, port=6399)

    print("\n" + "=" * 54)
    print(f"  PYTHON E2E VERIFICATION SUMMARY: {v.passed} PASSED, {v.failed} FAILED")
    print("=" * 54)
    return 0 if v.failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
