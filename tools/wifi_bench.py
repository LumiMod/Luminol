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
import socket
import struct
import sys
import time

S5_BENCH_REQ_MAGIC = 0x4D423553  # "S5BM"
S5_BENCH_RSP_MAGIC = 0x52423553  # "S5BR"
MODE_RX = 1  # PC -> Camera (RTOS end-to-end)
MODE_TX = 2  # Camera -> PC (RTOS end-to-end)
MODE_PING = 3
MODE_CPU3_RX = 11  # PC -> CPU3 Linux only (bypasses RTOS SHM/poll)
MODE_CPU3_TX = 12  # CPU3 Linux -> PC only (bypasses RTOS SHM/poll)
MODE_CPU3_PING = 13


def parse_size(s: str) -> int:
    t = s.strip().upper()
    mult = 1
    if t.endswith("M") or t.endswith("MB"):
        mult = 1024 * 1024
        t = t.rstrip("MB")
    elif t.endswith("K") or t.endswith("KB"):
        mult = 1024
        t = t.rstrip("KB")
    val = int(float(t) * mult)
    if val <= 0 or val > 256 * 1024 * 1024:
        raise argparse.ArgumentTypeError("size must be between 1 B and 256M")
    return val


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


def run_ping(host: str, port: int, count: int, timeout: float, cpu3: bool = False) -> float:
    rtts: list[float] = []
    mode = MODE_CPU3_PING if cpu3 else MODE_PING
    tag = "[CPU3 RTT]" if cpu3 else "[RTT]     "
    with connect_cam(host, port, timeout) as s:
        hdr = struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, mode, 0, 0, count * 16)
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
    avg = sum(rtts) / len(rtts)
    print(
        f"{tag} {len(rtts)} probes: "
        f"min={min(rtts):.2f} ms  avg={avg:.2f} ms  max={max(rtts):.2f} ms"
    )
    return avg


def run_upload(host: str, port: int, total_bytes: int, chunk_size: int, timeout: float, cpu3: bool = False) -> float:
    """Measure PC -> Camera upload throughput (RTOS ZC RX or pure CPU3 Linux sink)."""
    chunk = bytes((i & 0xFF) for i in range(chunk_size))
    mode = MODE_CPU3_RX if cpu3 else MODE_RX
    lbl = "PC->CPU3" if cpu3 else "PC->Cam"
    up_tag = "[CPU3 UP]  " if cpu3 else "[UP]       "
    cam_tag = "Camera CPU3   " if cpu3 else "Camera RTOS   "
    pkt_lbl = "reads" if cpu3 else "ZC RX pkts"
    with connect_cam(host, port, timeout) as s:
        hdr = struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, mode, 0, 0, total_bytes)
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
                    f"\r[{lbl}] {pct:5.1f}%  {sent/(1024*1024):6.2f}/{total_bytes/(1024*1024):.2f} MiB  "
                    f"{fmt_speed(sent, now - t0)}"
                )
                sys.stdout.flush()
                last_print = now

        rsp = recv_exact(s, 16)
        t1 = time.perf_counter()
        sys.stdout.write("\n")

    pc_dt = t1 - t0
    print(f"{up_tag} PC wall-clock : {fmt_speed(total_bytes, pc_dt)}  ({total_bytes:,} B in {pc_dt:.3f} s)")
    if len(rsp) == 16:
        magic, cam_bytes, cam_ms, zc_pkts = struct.unpack("<IIII", rsp)
        if magic == S5_BENCH_RSP_MAGIC:
            cam_dt = max(cam_ms, 1) / 1000.0
            print(
                f"{up_tag} {cam_tag}: {fmt_speed(cam_bytes, cam_dt)}  "
                f"({cam_bytes:,} B in {cam_ms} ms, {zc_pkts:,} {pkt_lbl})"
            )
            if cam_bytes != total_bytes:
                print(f"[WARN] Camera received {cam_bytes:,} B != {total_bytes:,} B sent")
    return total_bytes / (1024.0 * 1024.0) / max(pc_dt, 1e-6)


def run_download(host: str, port: int, total_bytes: int, chunk_size: int, timeout: float, cpu3: bool = False) -> float:
    """Measure Camera -> PC download throughput (RTOS SEND_PHYS/ZC TX or pure CPU3 Linux blast)."""
    mode = MODE_CPU3_TX if cpu3 else MODE_TX
    lbl = "CPU3->PC" if cpu3 else "Cam->PC"
    dn_tag = "[CPU3 DOWN]" if cpu3 else "[DOWN]     "
    with connect_cam(host, port, timeout) as s:
        hdr = struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, mode, 0, 0, total_bytes)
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
                    f"\r[{lbl}] {pct:5.1f}%  {got/(1024*1024):6.2f}/{total_bytes/(1024*1024):.2f} MiB  "
                    f"{fmt_speed(got, now - t0)}"
                )
                sys.stdout.flush()
                last_print = now
        t1 = time.perf_counter()
        sys.stdout.write("\n")

    dt = t1 - t0
    print(f"{dn_tag} PC wall-clock : {fmt_speed(got, dt)}  ({got:,} B in {dt:.3f} s)")
    if got != total_bytes:
        print(f"[WARN] Received {got:,} B < requested {total_bytes:,} B")
    return got / (1024.0 * 1024.0) / max(dt, 1e-6)


def main() -> int:
    ap = argparse.ArgumentParser(description="Luminol DC-S5 Wi-Fi Throughput Benchmark (port 2224)")
    ap.add_argument("--host", required=True, help="Camera IPv4 address (shown in Luminol Network -> Benchmark)")
    ap.add_argument("--port", type=int, default=2224, help="Benchmark TCP port (default: 2224)")
    ap.add_argument("--size", type=parse_size, default=16 * 1024 * 1024, help="Transfer size, e.g. 8M, 16M, 32M (default: 16M)")
    ap.add_argument("--chunk", type=int, default=65536, help="Socket chunk size in bytes (default: 65536)")
    ap.add_argument("--ping", type=int, default=10, help="Number of RTT ping probes (0 to skip, default: 10)")
    ap.add_argument("--download", action="store_true", help="Run Camera -> PC download benchmark only")
    ap.add_argument("--both", action="store_true", help="Run both PC -> Camera upload and Camera -> PC download")
    ap.add_argument("--cpu3", action="store_true", help="Run pure CPU3 Linux benchmark (bypasses RTOS SHM/poll)")
    ap.add_argument("--compare", action="store_true", help="Run both RTOS end-to-end and pure CPU3 Linux back-to-back")
    ap.add_argument("--repeat", type=int, default=1, help="Number of benchmark iterations (default: 1)")
    ap.add_argument("--timeout", type=float, default=30.0, help="Socket timeout in seconds (default: 30)")
    ap.add_argument("--ssh-auto", action="store_true", help="Auto-start/stop camera bench server via SSH Wire v2.0 (:2222)")
    ap.add_argument("--ssh-port", type=int, default=2222, help="SSH Wire v2.0 port for --ssh-auto (default: 2222)")
    ap.add_argument("--ssh-pass", default="lumixs5", help="SSH Wire v2.0 password for --ssh-auto (default: lumixs5)")
    args = ap.parse_args()

    do_up = (not args.download) or args.both
    do_down = args.download or args.both

    ssh_started_bench = False
    if args.ssh_auto:
        try:
            from s5_ssh_dev import S5WireClient  # type: ignore
            with S5WireClient(args.host, args.ssh_port, args.ssh_pass, timeout=10.0) as cli:
                rc_st, out_st, _ = cli.exec_cmd("bench status")
                was_on = (rc_st == 0 and b"bench: on" in out_st)
                if not was_on:
                    rc_on, out_on, err_on = cli.exec_cmd("bench on")
                    if rc_on != 0:
                        msg = (err_on or out_on).decode("utf-8", errors="replace").strip()
                        print(f"[ERROR] SSH 'bench on' failed: {msg}", file=sys.stderr)
                        return 1
                    ssh_started_bench = True
                    time.sleep(0.25)
        except Exception as exc:
            print(f"[ERROR] --ssh-auto failed via {args.host}:{args.ssh_port}: {exc}", file=sys.stderr)
            return 1

    mode_str = "compare (RTOS + CPU3)" if args.compare else ("CPU3 Linux only" if args.cpu3 else "RTOS end-to-end")
    print(f"Luminol Wi-Fi Benchmark -> {args.host}:{args.port} (size={args.size/(1024*1024):.2f} MiB, mode={mode_str})")
    try:
        phases = [False, True] if args.compare else [args.cpu3]
        summary: dict[bool, dict[str, float]] = {}
        for is_cpu3 in phases:
            if args.compare:
                print(f"\n=== {'Pure CPU3 Linux (no RTOS SHM)' if is_cpu3 else 'RTOS End-to-End (SHM + 60Hz poll)'} ===")
            res: dict[str, float] = {}
            if args.ping > 0:
                res["rtt"] = run_ping(args.host, args.port, args.ping, args.timeout, cpu3=is_cpu3)
            for r in range(1, args.repeat + 1):
                if args.repeat > 1:
                    print(f"--- Run {r}/{args.repeat} ---")
                if do_up:
                    res["up"] = run_upload(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=is_cpu3)
                if do_down:
                    res["down"] = run_download(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=is_cpu3)
            summary[is_cpu3] = res
        if args.compare and False in summary and True in summary:
            rt, c3 = summary[False], summary[True]
            print("\n=== Summary (RTOS vs Pure CPU3 Linux) ===")
            if "rtt" in rt and "rtt" in c3:
                print(f"  RTT  : RTOS={rt['rtt']:.2f} ms   vs  CPU3={c3['rtt']:.2f} ms")
            if "up" in rt and "up" in c3:
                print(f"  UP   : RTOS={rt['up']:.2f} MiB/s vs  CPU3={c3['up']:.2f} MiB/s")
            if "down" in rt and "down" in c3:
                print(f"  DOWN : RTOS={rt['down']:.2f} MiB/s vs  CPU3={c3['down']:.2f} MiB/s")
    except OSError as exc:
        print(f"[ERROR] Connection failed to {args.host}:{args.port}: {exc}", file=sys.stderr)
        print("        Ensure camera is connected to Wi-Fi and 'Network -> Benchmark -> Bench Server' is ON (or pass --ssh-auto).", file=sys.stderr)
        return 1
    finally:
        if ssh_started_bench:
            try:
                from s5_ssh_dev import S5WireClient  # type: ignore
                with S5WireClient(args.host, args.ssh_port, args.ssh_pass, timeout=5.0) as cli:
                    cli.exec_cmd("bench off")
            except Exception:
                pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
