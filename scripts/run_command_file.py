#!/usr/bin/env python3
"""
Mini-Redis Command-File Test Runner (Pure Python 3 Stdlib — Zero Pip Deps)

Reads human-readable command files like tests/commands.txt, sends each command
to redis_server in either RESP2 wire mode or plain-text Inline ("easy worded")
mode, compares the server's response to the expected output, and reports results.

Usage:
  # Standalone (auto-launches build/redis_server.exe on port 6398):
  python scripts/run_command_file.py

  # Against your own running redis_server.exe on port 6379:
  python scripts/run_command_file.py --port 6379

  # Show exact raw bytes sent over TCP (RESP2 vs Inline):
  python scripts/run_command_file.py --verbose
"""

from __future__ import annotations

import argparse
import os
import pathlib
import shlex
import socket
import subprocess
import sys
import tempfile
import time
from typing import Any

# Reuse the zero-dependency RESP2 codec from scripts/e2e_verify.py
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from e2e_verify import RespClient, RespError, SimpleString, encode_resp_command, wait_for_server


def format_resp_human(val: Any) -> str:
    """Format decoded RESP2 values identically to redis_client / redis-cli."""
    if isinstance(val, SimpleString):
        return val.value
    if isinstance(val, RespError):
        return f"(error) {val.message}"
    if isinstance(val, int):
        return f"(integer) {val}"
    if val is None:
        return "(nil)"
    if isinstance(val, str):
        return f'"{val}"'
    if isinstance(val, list):
        if not val:
            return "(empty array)"
        return "\n".join(f"{i + 1}) {format_resp_human(item)}" for i, item in enumerate(val))
    return str(val)


def send_inline_command(sock: socket.socket, line: str, verbose: bool) -> str:
    wire = (line + "\r\n").encode("utf-8")
    if verbose:
        print(f"    [INLINE WIRE ->] {wire!r}")
    sock.sendall(wire)

    # Read response (single line or multi-line numbered array)
    sock.settimeout(0.3)
    chunks: list[bytes] = []
    first = sock.recv(8192)
    if not first:
        raise ConnectionError("Server closed connection")
    chunks.append(first)
    # Drain any remaining bytes already buffered for multi-line inline arrays
    while True:
        try:
            sock.settimeout(0.02)
            more = sock.recv(8192)
            if not more:
                break
            chunks.append(more)
        except TimeoutError:
            break
    sock.settimeout(5.0)
    raw = b"".join(chunks).decode("utf-8")
    if verbose:
        print(f"    [INLINE WIRE <-] {raw!r}")
    return raw.rstrip("\r\n")


def run_file(file_path: pathlib.Path, host: str, port: int, verbose: bool) -> tuple[int, int]:
    passed = 0
    failed = 0
    mode = "RESP2"

    resp_client = RespClient(host, port)
    inline_sock = socket.create_connection((host, port), timeout=5.0)

    try:
        for lineno, raw_line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), start=1):
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue

            if line.startswith("@MODE "):
                mode = line.split(None, 1)[1].strip().upper()
                print(f"\n--- Switched protocol mode to: {mode} ---")
                continue

            if line.startswith("@SLEEP "):
                secs = float(line.split(None, 1)[1].strip())
                if verbose:
                    print(f"  [SLEEP] {secs}s")
                time.sleep(secs)
                continue

            contains_mode = False
            if line.startswith("@CONTAINS "):
                contains_mode = True
                line = line[len("@CONTAINS "):].strip()

            if "=>" not in line:
                print(f"  [WARN] Line {lineno}: missing '=>' separator, skipping: {line}")
                continue

            cmd_str, expected_raw = [p.strip() for p in line.split("=>", 1)]
            expected = expected_raw.replace("\\n", "\n")

            if mode == "RESP2":
                tokens = shlex.split(cmd_str)
                if verbose:
                    print(f"    [RESP2  WIRE ->] {encode_resp_command(*tokens)!r}")
                reply = resp_client.cmd(*tokens)
                actual = format_resp_human(reply)
                if verbose:
                    print(f"    [RESP2  VAL  <-] {actual!r}")
            elif mode == "INLINE":
                actual = send_inline_command(inline_sock, cmd_str, verbose)
            else:
                raise ValueError(f"Unknown @MODE '{mode}' at line {lineno}")

            ok = (expected in actual) if contains_mode else (actual == expected)
            if ok:
                passed += 1
                print(f"  [PASS] [{mode:6}] {cmd_str}")
            else:
                failed += 1
                print(
                    f"  [FAIL] [{mode:6}] Line {lineno}: {cmd_str}\n"
                    f"         expected: {expected!r}\n"
                    f"         actual  : {actual!r}"
                )
    finally:
        resp_client.close()
        inline_sock.close()

    return passed, failed


def main() -> int:
    repo_root = pathlib.Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description="Run a declarative Mini-Redis command file (RESP2 + Inline)")
    parser.add_argument(
        "file",
        nargs="?",
        default=str(repo_root / "tests" / "commands.txt"),
        help="Path to command file (default: tests/commands.txt)",
    )
    parser.add_argument("--host", default="127.0.0.1", help="Server host (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=0, help="Connect to an already-running server on this port")
    parser.add_argument("--verbose", "-v", action="store_true", help="Print exact wire bytes sent & received")
    args = parser.parse_args()

    cmd_file = pathlib.Path(args.file)
    if not cmd_file.exists():
        print(f"Error: command file not found: {cmd_file}", file=sys.stderr)
        return 2

    if args.port > 0:
        print(f"Running {cmd_file.name} against live server {args.host}:{args.port}...")
        passed, failed = run_file(cmd_file, args.host, args.port, args.verbose)
    else:
        exe_name = "redis_server.exe" if os.name == "nt" else "redis_server"
        server_bin = repo_root / "build" / exe_name
        if not server_bin.exists():
            print(f"Error: server binary not found at {server_bin}", file=sys.stderr)
            return 2
        auto_port = 6398
        with tempfile.TemporaryDirectory(prefix="mini_redis_cmdfile_") as tmpdir:
            db_path = pathlib.Path(tmpdir) / "cmdfile.db"
            print(f"Auto-starting {server_bin.name} on {args.host}:{auto_port} to run {cmd_file.name}...")
            proc = subprocess.Popen(
                [str(server_bin), "--host", args.host, "--port", str(auto_port), "--db", str(db_path)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            try:
                wait_for_server(args.host, auto_port)
                passed, failed = run_file(cmd_file, args.host, auto_port, args.verbose)
            finally:
                proc.terminate()
                proc.wait(timeout=5)

    print("\n" + "=" * 54)
    print(f"  COMMAND FILE SUMMARY ({cmd_file.name}): {passed} PASSED, {failed} FAILED")
    print("=" * 54)
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
