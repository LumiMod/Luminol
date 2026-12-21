#!/usr/bin/env python3
"""Luminol DC-S5 Wi-Fi Throughput & Latency Benchmark Tool (Zero-Dependency).

Connects to the built-in Luminol Core Benchmark Server (Network -> Benchmark -> ON,
TCP port 2224) to measure true end-to-end Wi-Fi + Cross-CPU Zero-Copy throughput:
  - PC -> Camera Upload   (mode 1: ZC RX sink on CPU0 RTOS)
  - Camera -> PC Download (mode 2: ZC TX blast from CPU0 RTOS)
  - RTT / Latency         (mode 3: TCP echo probe)

Examples:
  # Default: RTT + 16 MiB PC -> Camera upload benchmark
  python tools/wifi_bench.py --host 192.168.1.42

  # Full bidirectional benchmark (32 MiB upload + 32 MiB download + RTT)
  python tools/wifi_bench.py --host 192.168.1.42 --both --size 32M

  # Download-only benchmark (Camera -> PC)
  python tools/wifi_bench.py --host 192.168.1.42 --download --size 16M
"""

from __future__ import annotations

import argparse
import math
import socket
import struct
import sys
import time

S5_BENCH_REQ_MAGIC = 0x4D423553  # "S5BM"
S5_BENCH_RSP_MAGIC = 0x52423553  # "S5BR"
MODE_RX = 1  # PC -> Camera
MODE_TX = 2  # Camera -> PC
MODE_PING = 3


def parse_size(s: str) -> int:
    t = s.strip().upper()
    mult = 1
    for suffix, factor in (("MIB", 1024 * 1024), ("MB", 1024 * 1024), ("M", 1024 * 1024),
                           ("KIB", 1024), ("KB", 1024), ("K", 1024), ("B", 1)):
        if t.endswith(suffix):
            mult = factor
            t = t[:-len(suffix)].strip()
            break
    try:
        num = float(t)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"invalid size: {s!r}") from exc
    if not math.isfinite(num):
        raise argparse.ArgumentTypeError(f"non-finite size: {s!r}")
    val = int(num * mult)
    if val <= 0 or val > 256 * 1024 * 1024:
        raise argparse.ArgumentTypeError("size must be between 1 B and 256M")
    return val


def parse_positive_int(s: str) -> int:
    try:
        v = int(s)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"invalid integer: {s!r}") from exc
    if v <= 0:
        raise argparse.ArgumentTypeError("value must be > 0")
    return v


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            break
        buf.extend(chunk)
    return bytes(buf)


def connect_cam(host: str, port: int, timeout: float) -> socket.socket:
    sock = socket.create_connection((host, port), timeout=timeout)
    sock.settimeout(timeout)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 262144)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 262144)
    except OSError:
        pass
    return sock


def fmt_speed(nbytes: int, sec: float) -> str:
    if sec <= 0.0:
        sec = 1e-6
    mbs = nbytes / (1024.0 * 1024.0) / sec
    mbps = (nbytes * 8.0) / 1_000_000.0 / sec
    return f"{mbs:6.2f} MiB/s ({mbps:6.1f} Mbps)"


def run_ping(host: str, port: int, count: int, timeout: float) -> None:
    if count <= 0 or count > 1_000_000:
        raise ValueError(f"ping count out of range: {count}")
    rtts: list[float] = []
    with connect_cam(host, port, timeout) as s:
        hdr = struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, MODE_PING, 0, 0, count * 16)
        s.sendall(hdr)
        for i in range(count):
            payload = struct.pack("<QQ", i, time.perf_counter_ns())
            t0 = time.perf_counter()
            s.sendall(payload)
            echo = recv_exact(s, len(payload))
            t1 = time.perf_counter()
            if echo != payload:
                raise RuntimeError(f"Ping #{i} payload mismatch (got {len(echo)} B)")
            rtts.append((t1 - t0) * 1000.0)
    print(
        f"[RTT]  {len(rtts)} probes: "
        f"min={min(rtts):.2f} ms  avg={sum(rtts)/len(rtts):.2f} ms  max={max(rtts):.2f} ms"
    )


def run_upload(host: str, port: int, total_bytes: int, chunk_size: int, timeout: float) -> None:
    """Measure PC -> Camera upload throughput (ZC RX sink on RTOS)."""
    chunk = bytes((i & 0xFF) for i in range(chunk_size))
    with connect_cam(host, port, timeout) as s:
        hdr = struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, MODE_RX, 0, 0, total_bytes)
        t0 = time.perf_counter()
        s.sendall(hdr)

        sent = 0
        last_print = t0
        while sent < total_bytes:
            n = min(chunk_size, total_bytes - sent)
            s.sendall(chunk if n == chunk_size else chunk[:n])
            sent += n
            now = time.perf_counter()
            if now - last_print >= 0.35 or sent == total_bytes:
                pct = sent * 100.0 / total_bytes
                sys.stdout.write(
                    f"\r[PC->Cam] {pct:5.1f}%  {sent/(1024*1024):6.2f}/{total_bytes/(1024*1024):.2f} MiB  "
                    f"{fmt_speed(sent, now - t0)}"
                )
                sys.stdout.flush()
                last_print = now

        rsp = recv_exact(s, 16)
        t1 = time.perf_counter()
        sys.stdout.write("\n")

    pc_dt = t1 - t0
    print(f"[UP]   PC wall-clock : {fmt_speed(total_bytes, pc_dt)}  ({total_bytes:,} B in {pc_dt:.3f} s)")
    if len(rsp) != 16:
        raise RuntimeError(f"Upload response truncated (got {len(rsp)} B, expected 16 B)")
    magic, cam_bytes, cam_ms, zc_pkts = struct.unpack("<IIII", rsp)
    if magic != S5_BENCH_RSP_MAGIC:
        raise RuntimeError(f"Bad upload response magic: 0x{magic:08X} != 0x{S5_BENCH_RSP_MAGIC:08X}")
    cam_dt = max(cam_ms, 1) / 1000.0
    print(
        f"[UP]   Camera RTOS   : {fmt_speed(cam_bytes, cam_dt)}  "
        f"({cam_bytes:,} B in {cam_ms} ms, {zc_pkts:,} ZC RX pkts)"
    )
    if cam_bytes != total_bytes:
        raise RuntimeError(f"Camera received {cam_bytes:,} B != {total_bytes:,} B sent")


def run_download(host: str, port: int, total_bytes: int, chunk_size: int, timeout: float) -> None:
    """Measure Camera -> PC download throughput (ZC TX blast from RTOS)."""
    with connect_cam(host, port, timeout) as s:
        hdr = struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, MODE_TX, 0, 0, total_bytes)
        t0 = time.perf_counter()
        s.sendall(hdr)

        got = 0
        last_print = t0
        while got < total_bytes:
            data = s.recv(min(chunk_size, total_bytes - got))
            if not data:
                break
            got += len(data)
            now = time.perf_counter()
            if now - last_print >= 0.35 or got == total_bytes:
                pct = got * 100.0 / total_bytes
                sys.stdout.write(
                    f"\r[Cam->PC] {pct:5.1f}%  {got/(1024*1024):6.2f}/{total_bytes/(1024*1024):.2f} MiB  "
                    f"{fmt_speed(got, now - t0)}"
                )
                sys.stdout.flush()
                last_print = now
        t1 = time.perf_counter()
        sys.stdout.write("\n")

    dt = t1 - t0
    print(f"[DOWN] PC wall-clock : {fmt_speed(got, dt)}  ({got:,} B in {dt:.3f} s)")
    if got != total_bytes:
        raise RuntimeError(f"Download truncated: received {got:,} B < requested {total_bytes:,} B")


def main() -> int:
    ap = argparse.ArgumentParser(description="Luminol DC-S5 Wi-Fi Throughput Benchmark (port 2224)")
    ap.add_argument("--host", required=True, help="Camera IPv4 address (shown in Luminol Network -> Benchmark)")
    ap.add_argument("--port", type=parse_positive_int, default=2224, help="Benchmark TCP port (default: 2224)")
    ap.add_argument("--size", type=parse_size, default=16 * 1024 * 1024, help="Transfer size, e.g. 8M, 16M, 32M (default: 16M)")
    ap.add_argument("--chunk", type=parse_positive_int, default=65536, help="Socket chunk size in bytes (default: 65536)")
    ap.add_argument("--ping", type=int, default=10, help="Number of RTT ping probes (0 to skip, default: 10)")
    ap.add_argument("--download", action="store_true", help="Run Camera -> PC download benchmark only")
    ap.add_argument("--both", action="store_true", help="Run both PC -> Camera upload and Camera -> PC download")
    ap.add_argument("--repeat", type=parse_positive_int, default=1, help="Number of benchmark iterations (default: 1)")
    ap.add_argument("--timeout", type=float, default=30.0, help="Socket timeout in seconds (default: 30)")
    args = ap.parse_args()
    if args.ping < 0 or args.ping > 1_000_000:
        ap.error("--ping must be between 0 and 1000000")
    if args.timeout <= 0.0:
        ap.error("--timeout must be > 0")

    do_up = (not args.download) or args.both
    do_down = args.download or args.both

    print(f"Luminol Wi-Fi Benchmark -> {args.host}:{args.port} (size={args.size/(1024*1024):.2f} MiB)")
    try:
        if args.ping > 0:
            run_ping(args.host, args.port, args.ping, args.timeout)
        for r in range(1, args.repeat + 1):
            if args.repeat > 1:
                print(f"--- Run {r}/{args.repeat} ---")
            if do_up:
                run_upload(args.host, args.port, args.size, args.chunk, args.timeout)
            if do_down:
                run_download(args.host, args.port, args.size, args.chunk, args.timeout)
    except (OSError, RuntimeError, struct.error, ValueError) as exc:
        print(f"[ERROR] Benchmark failed ({args.host}:{args.port}): {exc}", file=sys.stderr)
        print("        Ensure camera is connected to Wi-Fi and 'Network -> Benchmark -> Bench Server' is ON.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
